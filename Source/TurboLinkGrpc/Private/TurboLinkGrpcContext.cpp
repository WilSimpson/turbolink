// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcContext.h"
#include "TurboLinkGrpcService.h"
#include "TurboLinkGrpcManager.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcConfig.h"
#include "TurboLinkGrpcStatusDetails.h"
#include "TurboLinkGrpcTracing.h"

GrpcContext::GrpcContext(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
	: Service(_Service)
	, Client(_Client)
	, Handle(_Handle)
	, ContextState(EGrpcContextState::Ready)
{
	check(IsInGameThread());
	if (_Service != nullptr && _Service->TurboLinkManager != nullptr)
	{
		Runtime = _Service->TurboLinkManager->GetRuntime();
	}
	WeakClient = _Client;
	UE_LOG(LogTurboLink, VeryVerbose, TEXT("Construct GrpcContext"));
}

GrpcContext::~GrpcContext()
{
	UE_LOG(LogTurboLink, VeryVerbose, TEXT("Destruct GrpcContext"));
}

void GrpcContext::PostToGameThread(TUniqueFunction<void()>&& Task)
{
	if (Runtime.IsValid())
	{
		Runtime->PostToGameThread(MoveTemp(Task));
	}
}

void GrpcContext::UpdateState(EGrpcContextState NewState)
{
	if (GetState() == NewState) return;

	ContextState.store(NewState, std::memory_order_release);
	if (NewState == EGrpcContextState::Initialing)
	{
		check(Runtime.IsValid());
		TSharedRef<GrpcContext, ESPMode::ThreadSafe> Self = AsShared();
		InitialTag = Runtime->RegisterTag(Self);
		WriteTag = Runtime->RegisterTag(Self);
		ReadTag = Runtime->RegisterTag(Self);
		FinishTag = Runtime->RegisterTag(Self);

		// Correlation headers (traceparent / x-request-id). The channel interceptor adds any that are
		// missing for calls made outside a GrpcContext; here the request id is also kept for FGrpcResult.
		if (RpcContext)
		{
			RequestId = TurboLinkTracing::NewRequestId();
			RpcContext->AddMetadata(TurboLinkTracing::RequestIdHeader, (const char*)StringCast<UTF8CHAR>(*RequestId).Get());
			const FString TraceParent = TurboLinkTracing::MakeTraceParentForCurrentScope();
			if (!TraceParent.IsEmpty())
			{
				RpcContext->AddMetadata(TurboLinkTracing::TraceParentHeader, (const char*)StringCast<UTF8CHAR>(*TraceParent).Get());
			}
		}
	}
	else if (NewState == EGrpcContextState::Done)
	{
		if (Runtime.IsValid())
		{
			Runtime->UnregisterTag(InitialTag);
			Runtime->UnregisterTag(WriteTag);
			Runtime->UnregisterTag(ReadTag);
			Runtime->UnregisterTag(FinishTag);
		}
	}

	// OnContextStateChange and the native finish handler are game-thread only. Posted events keep
	// their order: a stream's last messages are delivered before its Done.
	auto NotifyOnGameThread = [](const TSharedRef<GrpcContext, ESPMode::ThreadSafe>& Self, EGrpcContextState State)
	{
		if (UGrpcClient* GrpcClient = Self->WeakClient.Get())
		{
			if (GrpcClient->OnContextStateChange.IsBound())
			{
				GrpcClient->OnContextStateChange.Broadcast(Self->GetHandle(), State);
			}
		}
		if (State == EGrpcContextState::Done && Self->NativeFinishHandler)
		{
			FGrpcNativeFinishHandler Finish = MoveTemp(Self->NativeFinishHandler);
			Self->NativeFinishHandler = nullptr;
			Finish();
		}
	};

	TSharedRef<GrpcContext, ESPMode::ThreadSafe> Self = AsShared();
	if (IsInGameThread())
	{
		NotifyOnGameThread(Self, NewState);
	}
	else
	{
		PostToGameThread([Self, NewState, NotifyOnGameThread]()
		{
			NotifyOnGameThread(Self, NewState);
		});
	}
}

void GrpcContext::DispatchRpcEvent(bool Ok, const void* EventTag)
{
	FScopeLock Lock(&CallLock);
	if (GetState() == EGrpcContextState::Done)
	{
		return;
	}
	OnRpcEvent(Ok, EventTag);
}

void GrpcContext::MarkDoneWithoutCall()
{
	FScopeLock Lock(&CallLock);
	if (GetState() == EGrpcContextState::Ready)
	{
		ContextState.store(EGrpcContextState::Done, std::memory_order_release);
	}
}

void GrpcContext::TryCancel()
{
	const EGrpcContextState State = GetState();
	if (State == EGrpcContextState::Ready || State == EGrpcContextState::Done)
	{
		return;
	}

	bCancelRequested.store(true, std::memory_order_release);
	if (RpcContext)
	{
		RpcContext->TryCancel();
	}
}

void GrpcContext::ApplyDefaultUnaryDeadline()
{
	if (!RpcContext)
	{
		return;
	}

	const UTurboLinkGrpcConfig* config = GetDefault<UTurboLinkGrpcConfig>();

	// Queue the call while the channel connects or reconnects instead of failing it at once with
	// UNAVAILABLE; the deadline below still bounds the wait.
	if (config->bWaitForReady)
	{
		RpcContext->set_wait_for_ready(true);
	}

	// The caller (or the generated client, from its DeadLineSeconds argument) already set one.
	const gpr_timespec current = RpcContext->raw_deadline();
	if (gpr_time_cmp(current, gpr_inf_future(current.clock_type)) != 0)
	{
		return;
	}

	const float seconds = config->DefaultUnaryDeadlineSeconds;
	if (seconds <= 0.f)
	{
		return;
	}

	RpcContext->set_deadline(std::chrono::system_clock::now()
		+ std::chrono::milliseconds((int64)(1000.0 * (double)seconds)));
}

FGrpcResult GrpcContext::MakeResult() const
{
	FGrpcResult result = MakeGrpcResult(RpcStatus);
	result.RequestId = RequestId;
	return result;
}

EGrpcResultCode GrpcContext::ConvertStatusCode(const grpc::Status& RpcStatus)
{
	grpc::StatusCode errorCode = RpcStatus.error_code();
	switch (errorCode)
	{
	case grpc::StatusCode::OK:
		return EGrpcResultCode::Ok;

	case grpc::StatusCode::CANCELLED:
		return EGrpcResultCode::Cancelled;

	case grpc::StatusCode::UNKNOWN:
		return EGrpcResultCode::Unknown;

	case grpc::StatusCode::INVALID_ARGUMENT:
		return EGrpcResultCode::InvalidArgument;

	case grpc::StatusCode::DEADLINE_EXCEEDED:
		return EGrpcResultCode::DeadlineExceeded;

	case grpc::StatusCode::NOT_FOUND:
		return EGrpcResultCode::NotFound;
		
	case grpc::StatusCode::ALREADY_EXISTS:
		return EGrpcResultCode::AlreadyExists;

	case grpc::StatusCode::PERMISSION_DENIED:
		return EGrpcResultCode::PermissionDenied;

	case grpc::StatusCode::UNAUTHENTICATED:
		return EGrpcResultCode::Unauthenticated;

	case grpc::StatusCode::RESOURCE_EXHAUSTED:
		return EGrpcResultCode::ResourceExhausted;

	case grpc::StatusCode::FAILED_PRECONDITION:
		return EGrpcResultCode::FailedPrecondition;

	case grpc::StatusCode::ABORTED:
		return EGrpcResultCode::Aborted;

	case grpc::StatusCode::OUT_OF_RANGE:
		return EGrpcResultCode::OutOfRange;

	case grpc::StatusCode::UNIMPLEMENTED:
		return EGrpcResultCode::Unimplemented;

	case grpc::StatusCode::INTERNAL:
		return EGrpcResultCode::Internal;

	case grpc::StatusCode::UNAVAILABLE:
		return EGrpcResultCode::Unavailable;

	case grpc::StatusCode::DATA_LOSS:
		return EGrpcResultCode::DataLoss;

	default:
		return EGrpcResultCode::NotDefined;
	}
}

FGrpcResult GrpcContext::MakeGrpcResult(const grpc::Status& RpcStatus)
{
	EGrpcResultCode errorCode = ConvertStatusCode(RpcStatus);
	FString message = StringCast<TCHAR>((const UTF8CHAR*)RpcStatus.error_message().c_str()).Get();

	FGrpcResult result(errorCode, message);
	if (!RpcStatus.ok())
	{
		// grpc-status-details-bin: a serialized google.rpc.Status with ErrorInfo / RetryInfo.
		const std::string details = RpcStatus.error_details();
		if (!details.empty())
		{
			TurboLinkStatusDetails::Parse((const uint8*)details.data(), details.size(), result);
		}
		if (const FString* correlationId = result.Metadata.Find(TEXT("correlation_id")))
		{
			result.CorrelationId = *correlationId;
		}
	}
	return result;
}