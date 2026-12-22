// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcClient.h"
#include "TurboLinkGrpcContext.h"
#include "TurboLinkGrpcModule.h"
#include "Misc/StringBuilder.h"

UGrpcClient::UGrpcClient()
	: Service(nullptr)
{
	UE_LOG(LogTurboLink, VeryVerbose, TEXT("Construct GrpcClient"));
}

UGrpcClient::~UGrpcClient()
{
	UE_LOG(LogTurboLink, VeryVerbose, TEXT("Destruct GrpcClient"));
}

void UGrpcClient::AddContext(TSharedPtr<GrpcContext> Context)
{
	check(IsInGameThread());
	ContextMap.Add(Context->GetHandle(), Context);
}

void UGrpcClient::RemoveContext(FGrpcContextHandle Handle)
{
	check(IsInGameThread());
	ContextMap.Remove(Handle);
}

TSharedPtr<GrpcContext>* UGrpcClient::GetContext(FGrpcContextHandle Handle)
{
	check(IsInGameThread());
	TSharedPtr<GrpcContext>* context = ContextMap.Find(Handle);
	return context;
}

EGrpcContextState UGrpcClient::GetContextState(FGrpcContextHandle Handle) const
{
	const TSharedPtr<GrpcContext>* context = ContextMap.Find(Handle);
	if (context == nullptr) return EGrpcContextState::Done;

	return (*context)->GetState();
}

void UGrpcClient::TryCancelContext(FGrpcContextHandle Handle)
{
	const TSharedPtr<GrpcContext>* context = ContextMap.Find(Handle);
	if (context == nullptr) return;

	(*context)->TryCancel();
}

int32 UGrpcClient::GetPendingSendCount(FGrpcContextHandle Handle) const
{
	const TSharedPtr<GrpcContext>* context = ContextMap.Find(Handle);
	return context ? (*context)->GetPendingSendCount() : 0;
}

bool UGrpcClient::IsSendBackpressured(FGrpcContextHandle Handle) const
{
	const TSharedPtr<GrpcContext>* context = ContextMap.Find(Handle);
	return context ? (*context)->IsSendBackpressured() : false;
}

bool UGrpcClient::SetNativeResponseHandler(FGrpcContextHandle Handle, FGrpcNativeResponseHandler Handler)
{
	TSharedPtr<GrpcContext>* context = GetContext(Handle);
	if (context == nullptr)
	{
		return false;
	}
	(*context)->SetNativeResponseHandler(MoveTemp(Handler));
	return true;
}

bool UGrpcClient::SetNativeFinishHandler(FGrpcContextHandle Handle, FGrpcNativeFinishHandler Handler)
{
	TSharedPtr<GrpcContext>* context = GetContext(Handle);
	if (context == nullptr)
	{
		return false;
	}
	(*context)->SetNativeFinishHandler(MoveTemp(Handler));
	return true;
}

void UGrpcClient::Tick(float DeltaTime)
{
	// Contexts finish on the completion thread; the map is only touched here, on the game thread.
	for (auto It = ContextMap.CreateIterator(); It; ++It)
	{
		if (It.Value()->GetState() == EGrpcContextState::Done)
		{
			It.RemoveCurrent();
		}
	}
}

void UGrpcClient::Shutdown()
{
	//already in shutdown progress?
	if (bIsShutdowning) return;

	OnContextStateChange.Clear();
	// Cancel every running call. Their completions still arrive (CANCELLED), so native handlers of
	// unary calls are always called back once.
	for (auto& contextIter : ContextMap)
	{
		const TSharedPtr<GrpcContext>& context = contextIter.Value;
		if (context->GetState() == EGrpcContextState::Busy || context->GetState() == EGrpcContextState::Initialing)
		{
			context->TryCancel();
		}
		else if (context->GetState() == EGrpcContextState::Ready)
		{
			// Never started: nothing will complete it, so it is done now.
			context->MarkDoneWithoutCall();
		}
	}
	bIsShutdowning = true;
}

FString FGrpcResult::GetCodeString() const
{
	int preFixLen = FString(TEXT("EGrpcResultCode::")).Len();
	return UEnum::GetValueAsString(Code).RightChop(preFixLen);
}

FString FGrpcResult::GetMessageString() const
{
	return FString::Printf(TEXT("%s:%s"), *GetCodeString(), *Message);
}

FString FGrpcResult::GetDiagnosticString() const
{
	TStringBuilder<512> Out;
	Out << GetCodeString() << TEXT(": ") << Message;
	if (!Reason.IsEmpty()) { Out << TEXT(" reason=") << Reason; }
	if (!Domain.IsEmpty()) { Out << TEXT(" domain=") << Domain; }
	if (!RequestId.IsEmpty()) { Out << TEXT(" request_id=") << RequestId; }
	if (!CorrelationId.IsEmpty()) { Out << TEXT(" correlation_id=") << CorrelationId; }
	return FString(Out.ToString());
}
