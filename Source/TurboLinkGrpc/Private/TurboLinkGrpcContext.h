// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "Misc/ScopeLock.h"
#include "Templates/Function.h"
#include "UObject/WeakObjectPtr.h"
#include "TurboLinkGrpcClient.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcManager_Private.h"
#include "grpcpp/impl/codegen/async_unary_call.h"
#include <grpcpp/grpcpp.h>

#include <atomic>
#include <deque>

class UGrpcService;
class UGrpcClient;

/**
 * One gRPC call.
 *
 * Threading model (see Docs/api/ADR-001-grpc-threading.md):
 *  - The call is created and started on the game thread (generated Init/Call, under CallLock).
 *  - Completion-queue events are delivered on TurboLink's completion thread (FTurboLinkCompletionWorker),
 *    which runs OnRpcEvent under CallLock: the state machine, proto -> USTRUCT marshaling and the next
 *    Read/Write all happen there, never on the game thread.
 *  - Everything that touches UObjects (dynamic delegates, native handlers, OnContextStateChange) is
 *    posted to the game thread with PostToGameThread and runs in UTurboLinkGrpcManager::Tick.
 */
class GrpcContext : public TSharedFromThis<GrpcContext, ESPMode::ThreadSafe>
{
	friend class UTurboLinkGrpcManager;
	friend class UGrpcClient;
public:
    FGrpcContextHandle GetHandle() const
    {
        return Handle;
    }

    EGrpcContextState GetState() const
    {
        return ContextState.load(std::memory_order_acquire);
    }

    // Thread-safe: grpc::ClientContext::TryCancel may be called from any thread.
    void TryCancel();

    // True once TryCancel() was called on a running call: the caller asked for the end, so a
    // CANCELLED status is not an error to report.
    bool IsCancelRequested() const
    {
        return bCancelRequested.load(std::memory_order_acquire);
    }

    // Client/bidi streams override these.
    virtual int32 GetPendingSendCount() const { return 0; }
    virtual bool IsSendBackpressured() const { return false; }

    // Game thread, before the call starts.
    void SetNativeResponseHandler(FGrpcNativeResponseHandler Handler)
    {
        check(IsInGameThread());
        NativeResponseHandler = MoveTemp(Handler);
    }

    // Game thread, before the call starts.
    void SetNativeFinishHandler(FGrpcNativeFinishHandler Handler)
    {
        check(IsInGameThread());
        NativeFinishHandler = MoveTemp(Handler);
    }

    // The x-request-id sent with this call (set when the call starts).
    const FString& GetRequestId() const { return RequestId; }

    // Held by the game thread while it starts/writes the call and by the completion thread while it
    // handles an event. Recursive.
    mutable FCriticalSection CallLock;

public:
    UGrpcService* const Service;
    UGrpcClient* const Client;

    // Context for the client. It could be used to convey extra information to the server and/or tweak certain RPC behaviors.
    std::unique_ptr<grpc::ClientContext> RpcContext;
    // Storage for the status of the RPC upon completion.
    grpc::Status RpcStatus;

	// Convert grpc status code to EGrpcResultCode
	static EGrpcResultCode ConvertStatusCode(const grpc::Status& RpcStatus);

	// Build grpc Result (code, message, status details). No request id: prefer MakeResult().
	static FGrpcResult MakeGrpcResult(const grpc::Status& RpcStatus);

	// MakeGrpcResult(RpcStatus) plus this call's request id and the correlation id.
	FGrpcResult MakeResult() const;

    //async tag
    void* InitialTag = nullptr;
    void* WriteTag = nullptr;
    void* ReadTag = nullptr;
    // Used by the streaming contexts for Finish(), so the final status has its own event and is
    // never confused with a read that shares ReadTag.
    void* FinishTag = nullptr;

protected:
    void UpdateState(EGrpcContextState NewState);
	virtual void OnRpcEvent(bool Ok, const void* EventTag) = 0;

	// Completion thread entry point: runs OnRpcEvent under CallLock unless the call is done.
	void DispatchRpcEvent(bool Ok, const void* EventTag);

	// A context that was made but never started is finished without a call (client shutdown).
	void MarkDoneWithoutCall();

	// Gives a unary call UTurboLinkGrpcConfig::DefaultUnaryDeadlineSeconds when the caller set no
	// deadline, and wait_for_ready when configured. Must run before the call is started on the stub.
	void ApplyDefaultUnaryDeadline();

	// Queues Task for the game thread (UTurboLinkGrpcManager::Tick). Any thread.
	void PostToGameThread(TUniqueFunction<void()>&& Task);

	// Posts a response (already converted to its USTRUCT on this thread) to the game thread, where
	// the native handler (if any) and then the client's dynamic delegate get it.
	template<typename TClient, typename TResponse, typename TBroadcast>
	void PostResponse(const FGrpcResult& Result, const TSharedRef<TResponse, ESPMode::ThreadSafe>& Response, TBroadcast&& Broadcast)
	{
		TSharedRef<GrpcContext, ESPMode::ThreadSafe> Self = AsShared();
		PostToGameThread([Self, Result, Response, Broadcast = Forward<TBroadcast>(Broadcast)]() mutable
		{
			if (Self->NativeResponseHandler)
			{
				Self->NativeResponseHandler(Result, &Response.Get());
			}
			if (TClient* GrpcClient = Cast<TClient>(Self->WeakClient.Get()))
			{
				Broadcast(GrpcClient, Self->GetHandle(), Result, Response.Get());
			}
		});
	}

	// Posts a client event without a payload (WriteComplete) to the game thread.
	template<typename TClient, typename TBroadcast>
	void PostClientEvent(TBroadcast&& Broadcast)
	{
		TSharedRef<GrpcContext, ESPMode::ThreadSafe> Self = AsShared();
		PostToGameThread([Self, Broadcast = Forward<TBroadcast>(Broadcast)]() mutable
		{
			if (TClient* GrpcClient = Cast<TClient>(Self->WeakClient.Get()))
			{
				Broadcast(GrpcClient, Self->GetHandle());
			}
		});
	}

	// The shared runtime (completion queue, tag map, game-thread queue). Outlives the manager while
	// a context holds it.
	TSharedPtr<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe> Runtime;

	// Game-thread view of the client, for posted callbacks.
	TWeakObjectPtr<UGrpcClient> WeakClient;

	FGrpcNativeResponseHandler NativeResponseHandler;
	FGrpcNativeFinishHandler NativeFinishHandler;

	FString RequestId;

protected:
    FGrpcContextHandle Handle;
    std::atomic<EGrpcContextState> ContextState;
    std::atomic<bool> bCancelRequested{ false };

public:
	GrpcContext(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client);
    virtual ~GrpcContext();
};

template<typename T, typename R>
class TGrpcContext : public GrpcContext
{
public:
	typedef std::function<void(const FGrpcResult&, R*)> FRpcCallbackFunc;

	//Reader and Writer
	std::unique_ptr<T> RpcReaderWriter;
	//Response Message
	R RpcResponse;

public:
	TGrpcContext(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: GrpcContext(_Handle, _Service, _Client)
	{
	}
};

/** Unary call. */
template<typename T, typename R>
class GrpcContext_Ping_Pong : public TGrpcContext<T, R>
{
	typedef TGrpcContext<T, R> Super;

protected:
	// Hides GrpcContext::UpdateState for the generated unary contexts, whose Call() does
	// UpdateState(Initialing) right before it starts the call on the stub. That is the one place
	// shared by every unary call, so the default deadline is applied here: no generated code changes,
	// and streaming contexts (other templates) never get a default deadline.
	void UpdateState(EGrpcContextState NewState)
	{
		if (NewState == EGrpcContextState::Initialing && Super::GetState() == EGrpcContextState::Ready)
		{
			Super::ApplyDefaultUnaryDeadline();
		}
		GrpcContext::UpdateState(NewState);
	}

	// Called by the generated Call() right after the stub started the call: asks for the response
	// and the status in one completion. No ReadInitialMetadata round trip: a unary call completes
	// with a single completion-queue event.
	void StartUnaryCall()
	{
		Super::RpcReaderWriter->Finish(&(Super::RpcResponse), &(Super::RpcStatus), Super::ReadTag);
		GrpcContext::UpdateState(EGrpcContextState::Busy);
	}

	void OnRpcEventInternal(bool Ok, const void* EventTag, typename Super::FRpcCallbackFunc RpcCallbackFunc)
	{
		// Legacy path (code generated before StartUnaryCall existed): the initial metadata arrived.
		if (Super::GetState() == EGrpcContextState::Initialing && EventTag == Super::InitialTag)
		{
			Super::RpcReaderWriter->Finish(&(Super::RpcResponse), &(Super::RpcStatus), Super::ReadTag);
			GrpcContext::UpdateState(EGrpcContextState::Busy);
			return;
		}

		// Finish() always completes with ok == true; RpcStatus says how the call ended.
		const FGrpcResult result = Super::MakeResult();
		if (RpcCallbackFunc)
		{
			RpcCallbackFunc(result, (Ok && Super::RpcStatus.ok()) ? &(Super::RpcResponse) : nullptr);
		}
		GrpcContext::UpdateState(EGrpcContextState::Done);
	}

public:
	GrpcContext_Ping_Pong(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
	}
};

/** Server stream. */
template<typename T, typename R>
class GrpcContext_Ping_Stream : public TGrpcContext<T, R>
{
	typedef TGrpcContext<T, R> Super;
protected:
	// Set once Finish() was asked for: the FinishTag event carries the final status of the stream.
	bool bFinishRequested = false;

	void OnRpcEventInternal(bool Ok, const void* EventTag, typename Super::FRpcCallbackFunc RpcCallbackFunc)
	{
		if (EventTag == Super::FinishTag)
		{
			// The stream is over and RpcStatus holds why. A status that is not OK is reported
			// (it carries the reason: STREAM_ROTATE, TOKEN_EXPIRED, ACCOUNT_SUSPENDED, ...), except a
			// cancellation the caller asked for. A clean end is signalled by the Done state alone.
			const bool bCancelledByCaller = Super::IsCancelRequested()
				&& Super::RpcStatus.error_code() == grpc::StatusCode::CANCELLED;
			if (!Super::RpcStatus.ok() && !bCancelledByCaller)
			{
				const FGrpcResult endResult = Super::MakeResult();
				UE_LOG(LogTurboLink, Verbose, TEXT("Stream ended: %s"), *endResult.GetDiagnosticString());
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(endResult, nullptr);
				}
			}
			GrpcContext::UpdateState(EGrpcContextState::Done);
			return;
		}

		if (!Ok)
		{
			// The call could not start, or the last read found the stream closed: ask for the status once.
			if (!bFinishRequested)
			{
				bFinishRequested = true;
				Super::RpcReaderWriter->Finish(&(Super::RpcStatus), Super::FinishTag);
			}
			return;
		}

		// Nothing else is started on a call that is finishing.
		if (bFinishRequested)
		{
			return;
		}

		if (Super::GetState() == EGrpcContextState::Initialing)
		{
			check(EventTag == Super::InitialTag);

			Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
			GrpcContext::UpdateState(EGrpcContextState::Busy);
		}
		else
		{
			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(FGrpcResult(EGrpcResultCode::Ok, FString()), &(Super::RpcResponse));
			}
			Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
		}
	}
public:
	GrpcContext_Ping_Stream(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
	}
};

/**
 * Bounded send queue shared by client and bidi streams. The queue is a deque (O(1) pop_front) with a
 * hard limit (UTurboLinkGrpcConfig::MaxPendingStreamWrites) and a high-water mark at 75% of it that
 * callers poll through UGrpcClient::IsSendBackpressured().
 */
template<typename S>
class TGrpcSendQueue
{
public:
	std::deque<S> Queue;
	int32 MaxPending = 256;
	int32 HighWaterMark = 192;
	int32 PeakPending = 0;
	bool bOverflowed = false;
	EGrpcSendOverflowPolicy OverflowPolicy = EGrpcSendOverflowPolicy::FailStream;

	void Configure()
	{
		const UTurboLinkGrpcConfig* Config = GetDefault<UTurboLinkGrpcConfig>();
		MaxPending = FMath::Max(1, Config->MaxPendingStreamWrites);
		HighWaterMark = FMath::Max(1, (MaxPending * 3) / 4);
		OverflowPolicy = Config->SendQueueOverflowPolicy;
	}
};

/** Client stream (no generated service uses it today; kept for completeness). */
template<typename T, typename R, typename S>
class GrpcContext_Stream_Pong : public TGrpcContext<T, R>
{
	typedef TGrpcContext<T, R> Super;
	typedef std::function<void()> FSendCompleteCallbackFunc;

protected:
	TGrpcSendQueue<S> Sends;
	bool bCanSend = false;
	bool bWritesDone = false;

	// Writes now when nothing is in flight, else queues. False when the message was refused (the
	// queue is full, or the call is over).
	bool SendOrQueue(const S& Message)
	{
		FScopeLock Lock(&(Super::CallLock));
		if (Super::GetState() == EGrpcContextState::Done || bWritesDone)
		{
			return false;
		}
		if (bCanSend)
		{
			Super::RpcReaderWriter->Write(Message, Super::WriteTag);
			bCanSend = false;
			return true;
		}
		if ((int32)Sends.Queue.size() >= Sends.MaxPending)
		{
			UE_LOG(LogTurboLink, Error, TEXT("Client stream send queue full (%d); message refused (request_id=%s)."), Sends.MaxPending, *Super::GetRequestId());
			return false;
		}
		Sends.Queue.push_back(Message);
		Sends.PeakPending = FMath::Max(Sends.PeakPending, (int32)Sends.Queue.size());
		return true;
	}

	void OnRpcEventInternal(bool Ok, const void* EventTag,
		typename Super::FRpcCallbackFunc RpcCallbackFunc, FSendCompleteCallbackFunc SendCompleteCallbackFunc)
	{
		if (!Ok)
		{
			Super::RpcReaderWriter->Finish(&(Super::RpcStatus), Super::ReadTag);
			return;
		}

		const FGrpcResult result = Super::MakeResult();
		if (Super::RpcStatus.ok())
		{
			if (Super::GetState() == EGrpcContextState::Initialing)
			{
				check(EventTag == Super::InitialTag);

				if (Sends.Queue.empty())
				{
					bCanSend = true;
				}
				else
				{
					Super::RpcReaderWriter->Write(Sends.Queue.front(), Super::WriteTag);
					Sends.Queue.pop_front();
				}

				// Register a handler to be called when the server has sent a reply and final status.
				Super::RpcReaderWriter->Finish(&(Super::RpcStatus), Super::ReadTag);
				GrpcContext::UpdateState(EGrpcContextState::Busy);
			}
			else
			{
				if (EventTag == Super::ReadTag)
				{
					if (RpcCallbackFunc)
					{
						RpcCallbackFunc(result, &(Super::RpcResponse));
					}
					GrpcContext::UpdateState(EGrpcContextState::Done);
				}
				else if (EventTag == Super::WriteTag)
				{
					if (Sends.Queue.empty())
					{
						bCanSend = true;
						if (SendCompleteCallbackFunc && !bWritesDone)
						{
							SendCompleteCallbackFunc();
						}
					}
					else if (!bWritesDone)
					{
						Super::RpcReaderWriter->Write(Sends.Queue.front(), Super::WriteTag);
						Sends.Queue.pop_front();
					}
				}
			}
		}
		else
		{
			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(result, nullptr);
			}
			GrpcContext::UpdateState(EGrpcContextState::Done);
			return;
		}
	}

public:
	virtual int32 GetPendingSendCount() const override
	{
		FScopeLock Lock(&(Super::CallLock));
		return (int32)Sends.Queue.size();
	}
	virtual bool IsSendBackpressured() const override
	{
		FScopeLock Lock(&(Super::CallLock));
		return (int32)Sends.Queue.size() >= Sends.HighWaterMark;
	}

	GrpcContext_Stream_Pong(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
		Sends.Configure();
	}
};

/** Bidi stream (game servers: OpenInventorySession). */
template<typename T, typename R, typename S>
class GrpcContext_Stream_Stream : public TGrpcContext<T, R>
{
	typedef TGrpcContext<T, R> Super;
	typedef std::function<void()> FSendCompleteCallbackFunc;

protected:
	TGrpcSendQueue<S> Sends;
	bool bCanSend = false;
	// Set once Finish() was asked for: the FinishTag event carries the final status.
	bool bFinishRequested = false;

	// Writes now when nothing is in flight, else queues (bounded). Returns false when the message
	// was refused: the call is over, or the queue is full. With the FailStream policy a full queue
	// also cancels the stream, which then ends with RESOURCE_EXHAUSTED / CLIENT_SEND_QUEUE_OVERFLOW:
	// the owner reopens and resynchronizes instead of silently losing a message.
	bool SendOrQueue(const S& Message)
	{
		FScopeLock Lock(&(Super::CallLock));
		if (Super::GetState() == EGrpcContextState::Done || bFinishRequested || Sends.bOverflowed)
		{
			return false;
		}
		if (bCanSend)
		{
			Super::RpcReaderWriter->Write(Message, Super::WriteTag);
			bCanSend = false;
			return true;
		}
		if ((int32)Sends.Queue.size() >= Sends.MaxPending)
		{
			if (Sends.OverflowPolicy == EGrpcSendOverflowPolicy::FailStream)
			{
				UE_LOG(LogTurboLink, Error, TEXT("Bidi stream send queue full (%d messages); cancelling the stream (request_id=%s)."),
					Sends.MaxPending, *Super::GetRequestId());
				Sends.bOverflowed = true;
				Super::RpcContext->TryCancel();
			}
			else
			{
				UE_LOG(LogTurboLink, Warning, TEXT("Bidi stream send queue full (%d messages); message dropped (request_id=%s)."),
					Sends.MaxPending, *Super::GetRequestId());
			}
			return false;
		}
		Sends.Queue.push_back(Message);
		const int32 Pending = (int32)Sends.Queue.size();
		if (Pending == Sends.HighWaterMark)
		{
			UE_LOG(LogTurboLink, Verbose, TEXT("Bidi stream send queue reached its high-water mark (%d) (request_id=%s)."),
				Pending, *Super::GetRequestId());
		}
		Sends.PeakPending = FMath::Max(Sends.PeakPending, Pending);
		return true;
	}

	void WriteNextQueued()
	{
		Super::RpcReaderWriter->Write(Sends.Queue.front(), Super::WriteTag);
		Sends.Queue.pop_front();
	}

	void OnRpcEventInternal(bool Ok, const void* EventTag,
		typename Super::FRpcCallbackFunc RpcCallbackFunc, FSendCompleteCallbackFunc SendCompleteCallbackFunc)
	{
		if (EventTag == Super::FinishTag)
		{
			// The stream is over and RpcStatus holds why. A stream the server closed with OK is
			// over, not a message; anything else is reported with its reason.
			if (Sends.bOverflowed)
			{
				FGrpcResult overflow = Super::MakeResult();
				overflow.Code = EGrpcResultCode::ResourceExhausted;
				overflow.Reason = TEXT("CLIENT_SEND_QUEUE_OVERFLOW");
				overflow.Message = TEXT("The client's stream send queue overflowed; the stream was cancelled.");
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(overflow, nullptr);
				}
			}
			else if (!Super::RpcStatus.ok())
			{
				// Reported even when the caller cancelled: the bidi owners key their reconnect logic on it.
				const FGrpcResult endResult = Super::MakeResult();
				UE_LOG(LogTurboLink, Verbose, TEXT("Stream ended: %s"), *endResult.GetDiagnosticString());
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(endResult, nullptr);
				}
			}
			Sends.Queue.clear();
			GrpcContext::UpdateState(EGrpcContextState::Done);
			return;
		}

		if (!Ok)
		{
			// A failed start, read or write: the call is over. A failed write is usually followed
			// by a failed read; ask for the status once.
			if (!bFinishRequested)
			{
				bFinishRequested = true;
				Super::RpcReaderWriter->Finish(&(Super::RpcStatus), Super::FinishTag);
			}
			return;
		}

		if (bFinishRequested)
		{
			// A read that completed before the call ended still carries a message; deliver it, but
			// start nothing new on a call that is finishing.
			if (EventTag == Super::ReadTag && RpcCallbackFunc)
			{
				RpcCallbackFunc(FGrpcResult(EGrpcResultCode::Ok, FString()), &(Super::RpcResponse));
			}
			return;
		}

		if (Super::GetState() == EGrpcContextState::Initialing)
		{
			check(EventTag == Super::InitialTag);

			if (Sends.Queue.empty())
			{
				bCanSend = true;
			}
			else
			{
				WriteNextQueued();
			}
			Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
			GrpcContext::UpdateState(EGrpcContextState::Busy);
			return;
		}

		if (EventTag == Super::ReadTag)
		{
			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(FGrpcResult(EGrpcResultCode::Ok, FString()), &(Super::RpcResponse));
			}
			Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
		}
		else if (EventTag == Super::WriteTag)
		{
			if (Sends.Queue.empty())
			{
				bCanSend = true;
				if (SendCompleteCallbackFunc)
				{
					SendCompleteCallbackFunc();
				}
			}
			else
			{
				WriteNextQueued();
			}
		}
	}

public:
	virtual int32 GetPendingSendCount() const override
	{
		FScopeLock Lock(&(Super::CallLock));
		return (int32)Sends.Queue.size();
	}
	virtual bool IsSendBackpressured() const override
	{
		FScopeLock Lock(&(Super::CallLock));
		return (int32)Sends.Queue.size() >= Sends.HighWaterMark;
	}

	GrpcContext_Stream_Stream(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
		Sends.Configure();
	}
};
