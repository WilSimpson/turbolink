// Request correlation for gRPC calls: W3C trace context (traceparent) and x-request-id.
#pragma once

#include "CoreMinimal.h"

namespace TurboLinkTracing
{
	inline constexpr const char* RequestIdHeader = "x-request-id";
	inline constexpr const char* TraceParentHeader = "traceparent";

	/** A new request id: 32 lower-case hex digits. Any thread. */
	TURBOLINKGRPC_API FString NewRequestId();

	/**
	 * A traceparent value ("00-<trace-id>-<span-id>-01") for a call started now on this thread: the
	 * trace id of the innermost FGrpcTraceScope of this thread, or a new trace when there is none.
	 * Empty when trace injection is turned off (UTurboLinkGrpcConfig::bInjectTraceContext).
	 */
	TURBOLINKGRPC_API FString MakeTraceParentForCurrentScope();

	/** The trace id of the innermost FGrpcTraceScope of this thread; empty outside a scope. */
	TURBOLINKGRPC_API FString GetCurrentTraceId();
}

/**
 * Every gRPC call started on this thread while the scope lives shares one trace id, so a flow
 * (sign-in, join, a trade) can be followed across services in the backend's traces and logs.
 *
 *   {
 *       FGrpcTraceScope Trace;                 // new trace
 *       Service->CallClaimReservation(...);    // traceparent 00-<trace>-<span1>-01
 *       Service->CallGetCharacter(...);        // traceparent 00-<trace>-<span2>-01
 *   }
 *
 * Scopes nest; the innermost wins. Pass an existing 32-hex trace id to join a trace started elsewhere
 * (for example one the server received from the client).
 */
class TURBOLINKGRPC_API FGrpcTraceScope
{
public:
	FGrpcTraceScope();
	explicit FGrpcTraceScope(const FString& ExistingTraceId);
	~FGrpcTraceScope();

	const FString& GetTraceId() const { return TraceId; }

	FGrpcTraceScope(const FGrpcTraceScope&) = delete;
	FGrpcTraceScope& operator=(const FGrpcTraceScope&) = delete;

private:
	FString TraceId;
	FGrpcTraceScope* Outer = nullptr;
};
