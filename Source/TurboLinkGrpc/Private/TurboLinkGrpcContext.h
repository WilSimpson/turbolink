// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "TurboLinkGrpcClient.h"
#include "TurboLinkGrpcModule.h"
#include "grpcpp/impl/codegen/async_unary_call.h"
#include <grpcpp/grpcpp.h>

class UGrpcService;
class UGrpcClient;

class GrpcContext : public TSharedFromThis<GrpcContext>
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
        return ContextState;
    }

    void TryCancel();

    // True once TryCancel() was called on a running call: the caller asked for the end, so a
    // CANCELLED status is not an error to report.
    bool IsCancelRequested() const
    {
        return bCancelRequested;
    }

public:
    UGrpcService* const Service;
    UGrpcClient* const Client;

    // Context for the client. It could be used to convey extra information to the server and/or tweak certain RPC behaviors.
    std::unique_ptr<grpc::ClientContext> RpcContext;
    // Storage for the status of the RPC upon completion.
    grpc::Status RpcStatus;

	// Convert grpc status code to EGrpcResultCode
	static EGrpcResultCode ConvertStatusCode(const grpc::Status& RpcStatus);

	// Build grpc Result
	static FGrpcResult MakeGrpcResult(const grpc::Status& RpcStatus);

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

	// Gives a unary call UTurboLinkGrpcConfig::DefaultUnaryDeadlineSeconds when the caller set no
	// deadline. Must run before the call is started on the stub.
	void ApplyDefaultUnaryDeadline();

protected:
    FGrpcContextHandle Handle;
    EGrpcContextState ContextState;
    bool bCancelRequested = false;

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

	void OnRpcEventInternal(bool Ok, const void* EventTag, typename Super::FRpcCallbackFunc RpcCallbackFunc)
	{
		if (!Ok)
		{
			Super::RpcReaderWriter->Finish(&(Super::RpcResponse), &(Super::RpcStatus), Super::ReadTag);
			return;
		}

		FGrpcResult result = GrpcContext::MakeGrpcResult(Super::RpcStatus);
		if (Super::RpcStatus.ok())
		{
			if (Super::GetState() == EGrpcContextState::Initialing)
			{
				check(EventTag == Super::InitialTag);

				Super::RpcReaderWriter->Finish(&(Super::RpcResponse), &(Super::RpcStatus), Super::ReadTag);
				Super::UpdateState(EGrpcContextState::Busy);
			}
			else
			{
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(result, &(Super::RpcResponse));
				}
				Super::UpdateState(EGrpcContextState::Done);
				return;
			}
		}
		else
		{
			UE_LOG(LogTurboLink, Error, TEXT("CallRpcError: %s"), *result.GetMessageString());

			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(result, nullptr);
			}
			Super::UpdateState(EGrpcContextState::Done);
			return;
		}
	}

public:
	GrpcContext_Ping_Pong(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
	}
};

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
				FGrpcResult endResult = GrpcContext::MakeGrpcResult(Super::RpcStatus);
				UE_LOG(LogTurboLink, Warning, TEXT("StreamEnded: %s"), *endResult.GetMessageString());
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(endResult, nullptr);
				}
			}
			Super::UpdateState(EGrpcContextState::Done);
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

		FGrpcResult result = GrpcContext::MakeGrpcResult(Super::RpcStatus);
		if (Super::RpcStatus.ok())
		{
			if (Super::GetState() == EGrpcContextState::Initialing)
			{
				check(EventTag == Super::InitialTag);

				Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
				Super::UpdateState(EGrpcContextState::Busy);
			}
			else
			{
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(result, &(Super::RpcResponse));
				}
				Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
			}
		}
		else
		{
			UE_LOG(LogTurboLink, Error, TEXT("CallRpcError: %s"), *result.GetMessageString());

			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(result, nullptr);
			}
			Super::UpdateState(EGrpcContextState::Done);
			return;
		}
	}
public:
	GrpcContext_Ping_Stream(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
	}
};

template<typename T, typename R, typename S>
class GrpcContext_Stream_Pong : public TGrpcContext<T, R>
{
	typedef TGrpcContext<T, R> Super;
	typedef std::function<void()> FSendCompleteCallbackFunc;

protected:
	std::vector<S> SendQueue;
	bool bCanSend = false;
	bool bWritesDone = false;

protected:
	void OnRpcEventInternal(bool Ok, const void* EventTag, 
		typename Super::FRpcCallbackFunc RpcCallbackFunc, FSendCompleteCallbackFunc SendCompleteCallbackFunc)
	{
		if (!Ok)
		{
			Super::RpcReaderWriter->Finish(&(Super::RpcStatus), Super::ReadTag);
			return;
		}

		FGrpcResult result = GrpcContext::MakeGrpcResult(Super::RpcStatus);
		if (Super::RpcStatus.ok())
		{
			if (Super::GetState() == EGrpcContextState::Initialing)
			{
				check(EventTag == Super::InitialTag);

				if (SendQueue.empty())
				{
					bCanSend = true;
				}
				else
				{
					Super::RpcReaderWriter->Write(SendQueue.front(), Super::WriteTag);
					SendQueue.erase(SendQueue.begin());
				}

				// Register a handler to be called when the server has sent a reply and final status.
				Super::RpcReaderWriter->Finish(&(Super::RpcStatus), Super::ReadTag);
				Super::UpdateState(EGrpcContextState::Busy);
			}
			else
			{
				if (EventTag == Super::ReadTag)
				{
					if (RpcCallbackFunc)
					{
						RpcCallbackFunc(result, &(Super::RpcResponse));
					}
					Super::UpdateState(EGrpcContextState::Done);
				}
				else if (EventTag == Super::WriteTag)
				{
					if (SendQueue.empty())
					{
						bCanSend = true;
						if (SendCompleteCallbackFunc && !bWritesDone)
						{
							SendCompleteCallbackFunc();
						}
					}
					else
					{
						if (!bWritesDone)
						{
							Super::RpcReaderWriter->Write(SendQueue.front(), Super::WriteTag);
							SendQueue.erase(SendQueue.begin());
						}
					}
				}
			}
		}
		else
		{
			UE_LOG(LogTurboLink, Error, TEXT("CallRpcError: %s"), *result.GetMessageString());

			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(result, nullptr);
			}
			Super::UpdateState(EGrpcContextState::Done);
			return;
		}
	}

public:
	GrpcContext_Stream_Pong(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
	}
};

template<typename T, typename R, typename S>
class GrpcContext_Stream_Stream : public TGrpcContext<T, R>
{
	typedef TGrpcContext<T, R> Super;
	typedef std::function<void()> FSendCompleteCallbackFunc;

protected:
	std::vector<S> SendQueue;
	bool bCanSend = false;
	// Set once Finish() was asked for: the FinishTag event carries the final status.
	bool bFinishRequested = false;

protected:
	void OnRpcEventInternal(bool Ok, const void* EventTag, 
		typename Super::FRpcCallbackFunc RpcCallbackFunc, FSendCompleteCallbackFunc SendCompleteCallbackFunc)
	{
		if (EventTag == Super::FinishTag)
		{
			// The stream is over and RpcStatus holds why. A stream the server closed with OK is
			// over, not a message; anything else is reported with its reason.
			if (!Super::RpcStatus.ok())
			{
				FGrpcResult endResult = GrpcContext::MakeGrpcResult(Super::RpcStatus);
				UE_LOG(LogTurboLink, Warning, TEXT("StreamEnded: %s"), *endResult.GetMessageString());
				if (RpcCallbackFunc)
				{
					RpcCallbackFunc(endResult, &(Super::RpcResponse));
				}
			}
			Super::UpdateState(EGrpcContextState::Done);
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
				RpcCallbackFunc(FGrpcResult(EGrpcResultCode::Ok, TEXT("")), &(Super::RpcResponse));
			}
			return;
		}

		FGrpcResult result = GrpcContext::MakeGrpcResult(Super::RpcStatus);
		if (Super::RpcStatus.ok())
		{
			if (Super::GetState() == EGrpcContextState::Initialing)
			{
				check(EventTag == Super::InitialTag);

				if (SendQueue.empty())
				{
					bCanSend = true;
				}
				else
				{
					Super::RpcReaderWriter->Write(SendQueue.front(), Super::WriteTag);
					SendQueue.erase(SendQueue.begin());
				}
				Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
				Super::UpdateState(EGrpcContextState::Busy);
			}
			else
			{
				if (EventTag == Super::ReadTag)
				{
					if (RpcCallbackFunc)
					{
						RpcCallbackFunc(result, &(Super::RpcResponse));
					}
					Super::RpcReaderWriter->Read(&(Super::RpcResponse), Super::ReadTag);
				}
				else if (EventTag == Super::WriteTag)
				{
					if (SendQueue.empty())
					{
						bCanSend = true;
						if (SendCompleteCallbackFunc)
						{
							SendCompleteCallbackFunc();
						}
					}
					else
					{
						Super::RpcReaderWriter->Write(SendQueue.front(), Super::WriteTag);
						SendQueue.erase(SendQueue.begin());
					}
				}
			}
		}
		else
		{
			UE_LOG(LogTurboLink, Error, TEXT("CallRpcError: %s"), *result.GetMessageString());

			if (RpcCallbackFunc)
			{
				RpcCallbackFunc(result, &(Super::RpcResponse));
			}
			Super::UpdateState(EGrpcContextState::Done);
			return;
		}
	}

public:
	GrpcContext_Stream_Stream(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
		: Super(_Handle, _Service, _Client)
	{
	}
};
