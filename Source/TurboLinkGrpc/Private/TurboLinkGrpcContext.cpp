// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcContext.h"
#include "TurboLinkGrpcService.h"
#include "TurboLinkGrpcManager.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcConfig.h"
#include "TurboLinkGrpcStatusDetails.h"

GrpcContext::GrpcContext(FGrpcContextHandle _Handle, UGrpcService* _Service, UGrpcClient* _Client)
	: Service(_Service)
	, Client(_Client)
	, Handle(_Handle)
	, ContextState(EGrpcContextState::Ready)
{
	UE_LOG(LogTurboLink, Verbose, TEXT("Construct GrpcContext"));
}

GrpcContext::~GrpcContext()
{
	UE_LOG(LogTurboLink, Verbose, TEXT("Destruct GrpcContext"));
}

void GrpcContext::UpdateState(EGrpcContextState NewState)
{
	if (GetState() == NewState) return;

	ContextState = NewState;
	if (ContextState == EGrpcContextState::Initialing)
	{
		InitialTag = Service->TurboLinkManager->GetNextTag(AsShared());
		WriteTag = Service->TurboLinkManager->GetNextTag(AsShared());
		ReadTag = Service->TurboLinkManager->GetNextTag(AsShared());
		FinishTag = Service->TurboLinkManager->GetNextTag(AsShared());
	}
	else if (ContextState == EGrpcContextState::Done)
	{
		Service->TurboLinkManager->RemoveTag(InitialTag);
		Service->TurboLinkManager->RemoveTag(WriteTag);
		Service->TurboLinkManager->RemoveTag(ReadTag);
		Service->TurboLinkManager->RemoveTag(FinishTag);
	}

	if (Client->OnContextStateChange.IsBound())
	{
		Client->OnContextStateChange.Broadcast(Handle, NewState);
	}
}

void GrpcContext::TryCancel()
{
	if (GetState() == EGrpcContextState::Ready || GetState() == EGrpcContextState::Done)
	{
		return;
	}

	bCancelRequested = true;
	RpcContext->TryCancel();
}

void GrpcContext::ApplyDefaultUnaryDeadline()
{
	if (!RpcContext)
	{
		return;
	}

	// The caller (or the generated client, from its DeadLineSeconds argument) already set one.
	const gpr_timespec current = RpcContext->raw_deadline();
	if (gpr_time_cmp(current, gpr_inf_future(current.clock_type)) != 0)
	{
		return;
	}

	const FTurboLinkGrpcModule* turboLinkModule = FModuleManager::GetModulePtr<FTurboLinkGrpcModule>("TurboLinkGrpc");
	const UTurboLinkGrpcConfig* config = turboLinkModule ? turboLinkModule->GetTurboLinkGrpcConfig() : nullptr;
	const float seconds = config ? config->DefaultUnaryDeadlineSeconds : 0.f;
	if (seconds <= 0.f)
	{
		return;
	}

	RpcContext->set_deadline(std::chrono::system_clock::now()
		+ std::chrono::milliseconds((int64)(1000.0 * (double)seconds)));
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
	}
	return result;
}