// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "TurboLinkGrpcService.h"
#include "TurboLinkGrpcClient.generated.h"

// --- THE PERMANENT WIN32 MACRO SHIELD ---
// Unreal Engine's deep Windows.h includes will attempt to redefine these gRPC methods.
// We undefine them here at the root so all Turbolink classes are protected.
#ifdef SendMessage
#undef SendMessage
#endif
// ----------------------------------------

class UGrpcService;
class GrpcContext;

UENUM(BlueprintType)
enum class EGrpcContextState : uint8
{
	Ready = 0,
	Initialing = 1,
	Busy = 2,
	Done = 3
};

UENUM(BlueprintType)
enum class EGrpcResultCode : uint8
{
	Ok = 0,
	Cancelled = 1,
	Unknown = 2,
	InvalidArgument = 3,
	DeadlineExceeded = 4,
	NotFound = 5,
	AlreadyExists = 6,
	PermissionDenied = 7,
	ResourceExhausted = 8,
	FailedPrecondition = 9,
	Aborted = 10,
	OutOfRange = 11,
	Unimplemented = 12,
	Internal = 13,
	Unavailable = 14,
	DataLoss = 15,
	Unauthenticated = 16,

	ConnectionFailed = 100,

	NotDefined = 0xFF,
};

USTRUCT(BlueprintType)
struct TURBOLINKGRPC_API FGrpcResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	EGrpcResultCode Code;
	
	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	FString Message;

	// google.rpc.ErrorInfo.reason from the status details (e.g. "LEASE_SUPERSEDED"). Empty when the
	// server sent none. Callers decide on this, not on Code alone: one code covers several reasons.
	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	FString Reason;

	// google.rpc.ErrorInfo.domain (e.g. "session.mmo.forever.dev").
	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	FString Domain;

	// google.rpc.ErrorInfo.metadata.
	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	TMap<FString, FString> Metadata;

	// google.rpc.RetryInfo.retry_delay in seconds; 0 when the server sent none.
	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	float RetryAfterSeconds = 0.0f;

	// The x-request-id this client sent with the call (TurboLink sets one on every call). Quote it,
	// with CorrelationId, when reporting a failure: the backend logs both.
	UPROPERTY(BlueprintReadOnly, Category = TurboLink)
	FString RequestId;

	// ErrorInfo.metadata["correlation_id"] (the API sends it with INTERNAL). Empty when absent.
	UPROPERTY(BlueprintReadOnly, Category = TurboLink)
	FString CorrelationId;

	FString GetCodeString() const;
	FString GetMessageString() const;

	// Code, message, reason, domain, request id and correlation id on one line, for logs.
	FString GetDiagnosticString() const;

	FGrpcResult() : Code(EGrpcResultCode::NotDefined), Message(TEXT("")) { }
	FGrpcResult(EGrpcResultCode _Code, const FString& _Message) : Code(_Code), Message(_Message) { }
};

USTRUCT(BlueprintType)
struct FGrpcContextHandle
{
	GENERATED_BODY()

	uint32 Value;

	operator uint32() const { return Value; }
	FGrpcContextHandle() { this->Value = 0; }
	FGrpcContextHandle(const uint32& _Value) { this->Value = _Value; }
};

FORCEINLINE uint32 GetTypeHash(const FGrpcContextHandle& GrpcContextHandle)
{
	return GrpcContextHandle.Value;
}

USTRUCT(BlueprintType)
struct TURBOLINKGRPC_API FGrpcMetaData
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadWrite, Category = TurboLink)
	TMap<FString, FString> MetaData;
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FOnContextStateChange, FGrpcContextHandle, Handle, EGrpcContextState, NewState);

/**
 * Native completion handler of one call: the generated Call<Method>() lambda API stores it on the
 * call's context. Runs on the game thread, exactly once for a unary call (response, error, or
 * CANCELLED when the call is cancelled or TurboLink shuts down), once per message for a stream.
 * ResponseStruct points at the call's response USTRUCT (a default one on error).
 */
typedef TFunction<void(const FGrpcResult& /*Result*/, const void* /*ResponseStruct*/)> FGrpcNativeResponseHandler;

/** Native end-of-call handler (streams): game thread, once, when the call reaches Done. */
typedef TFunction<void()> FGrpcNativeFinishHandler;

UCLASS(ClassGroup = TurboLink, BlueprintType, Abstract)
class TURBOLINKGRPC_API UGrpcClient : public UObject
{
	GENERATED_BODY()
	friend class UGrpcService;
	friend class GrpcContext;

public:
	UPROPERTY(BlueprintAssignable, Category = TurboLink)
	FOnContextStateChange OnContextStateChange;

	UFUNCTION(BlueprintCallable, Category = TurboLink)
	EGrpcContextState GetContextState(FGrpcContextHandle Handle) const;

	UFUNCTION(BlueprintCallable, Category = TurboLink)
	void TryCancelContext(FGrpcContextHandle Handle);

	// Messages written to a client/bidi stream that are queued behind the one in flight.
	UFUNCTION(BlueprintCallable, Category = TurboLink)
	int32 GetPendingSendCount(FGrpcContextHandle Handle) const;

	// True when a stream's send queue is above its high-water mark: stop producing until it drains
	// (the WriteComplete event fires when the queue is empty). Writes beyond the hard limit
	// (UTurboLinkGrpcConfig::MaxPendingStreamWrites) are refused, see SendQueueOverflowPolicy.
	UFUNCTION(BlueprintCallable, Category = TurboLink)
	bool IsSendBackpressured(FGrpcContextHandle Handle) const;

	UFUNCTION(BlueprintCallable, Category = TurboLink)
	virtual void Shutdown();

	// Stores a native completion handler on a context made with Init<Method>() and not started yet.
	// Used by the generated Call<Method>() API; returns false for an unknown handle.
	bool SetNativeResponseHandler(FGrpcContextHandle Handle, FGrpcNativeResponseHandler Handler);

	// Stores a native handler called once on the game thread when the call is over (Done).
	bool SetNativeFinishHandler(FGrpcContextHandle Handle, FGrpcNativeFinishHandler Handler);

protected:
	UGrpcService* Service;
	TMap<FGrpcContextHandle, TSharedPtr<GrpcContext>> ContextMap;
	bool bIsShutdowning=false;

	template<typename T>
	TSharedPtr<T> MakeContext(FGrpcContextHandle handle)
	{
		auto context = MakeShared<T>(handle, Service, this);
		AddContext(context);
		return context;
	}

	void AddContext(TSharedPtr<GrpcContext> Context);
	TSharedPtr<GrpcContext>* GetContext(FGrpcContextHandle Handle);
	void RemoveContext(FGrpcContextHandle Handle);

	void Tick(float DeltaTime);

public:
	UGrpcClient();
	virtual ~UGrpcClient();
};
