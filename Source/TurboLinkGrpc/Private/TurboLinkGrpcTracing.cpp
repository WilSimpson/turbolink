#include "TurboLinkGrpcTracing.h"

#include "Misc/Guid.h"
#include "TurboLinkGrpcConfig.h"

namespace TurboLinkTracingDetail
{
	thread_local FGrpcTraceScope* GInnermostTraceScope = nullptr;

	FString NewHex(int32 NumHexDigits)
	{
		// FGuid::NewGuid is thread-safe and random (v4 on all platforms TurboLink supports).
		FString Hex = FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower();
		while (Hex.Len() < NumHexDigits)
		{
			Hex += FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower();
		}
		return Hex.Left(NumHexDigits);
	}

	bool IsValidTraceId(const FString& TraceId)
	{
		if (TraceId.Len() != 32 || TraceId == TEXT("00000000000000000000000000000000"))
		{
			return false;
		}
		for (const TCHAR C : TraceId)
		{
			if (!FChar::IsHexDigit(C))
			{
				return false;
			}
		}
		return true;
	}
}


FString TurboLinkTracing::NewRequestId()
{
	return TurboLinkTracingDetail::NewHex(32);
}

FString TurboLinkTracing::GetCurrentTraceId()
{
	return TurboLinkTracingDetail::GInnermostTraceScope ? TurboLinkTracingDetail::GInnermostTraceScope->GetTraceId() : FString();
}

FString TurboLinkTracing::MakeTraceParentForCurrentScope()
{
	if (!GetDefault<UTurboLinkGrpcConfig>()->bInjectTraceContext)
	{
		return FString();
	}
	const FString TraceId = TurboLinkTracingDetail::GInnermostTraceScope ? TurboLinkTracingDetail::GInnermostTraceScope->GetTraceId() : TurboLinkTracingDetail::NewHex(32);
	return FString::Printf(TEXT("00-%s-%s-01"), *TraceId, *TurboLinkTracingDetail::NewHex(16));
}

FGrpcTraceScope::FGrpcTraceScope()
	: TraceId(TurboLinkTracingDetail::NewHex(32))
	, Outer(TurboLinkTracingDetail::GInnermostTraceScope)
{
	TurboLinkTracingDetail::GInnermostTraceScope = this;
}

FGrpcTraceScope::FGrpcTraceScope(const FString& ExistingTraceId)
	: TraceId(TurboLinkTracingDetail::IsValidTraceId(ExistingTraceId) ? ExistingTraceId.ToLower() : TurboLinkTracingDetail::NewHex(32))
	, Outer(TurboLinkTracingDetail::GInnermostTraceScope)
{
	TurboLinkTracingDetail::GInnermostTraceScope = this;
}

FGrpcTraceScope::~FGrpcTraceScope()
{
	TurboLinkTracingDetail::GInnermostTraceScope = Outer;
}
