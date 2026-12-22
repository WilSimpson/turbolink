// Maps a proto enum value onto its generated UENUM without trusting the wire.
#pragma once

#include "CoreMinimal.h"
#include "UObject/Class.h"
#include "TurboLinkGrpcModule.h"
#include <type_traits>

/**
 * Proto3 enums are open: a newer server can send a value this build does not know, and a plain cast
 * into a uint8 UENUM would produce an invalid enumerator (or wrap around for values > 255). Unknown
 * values map to 0, which every mmo-api enum defines as <NAME>_UNSPECIFIED (API STANDARDS section 5),
 * so callers see "unspecified" instead of garbage.
 *
 * Thread-safe: reads the UEnum's immutable name table (called on the completion thread).
 */
template<typename TEnum>
TEnum TurboLinkEnumCast(int64 Value)
{
	static_assert(std::is_enum<TEnum>::value, "TurboLinkEnumCast expects a UENUM");
	using TUnderlying = std::underlying_type_t<TEnum>;

	if (Value >= (int64)TNumericLimits<TUnderlying>::Min() && Value <= (int64)TNumericLimits<TUnderlying>::Max())
	{
		if (const UEnum* Enum = StaticEnum<TEnum>())
		{
			// IsValidEnumValue also accepts the hidden _MAX entry; it is never a real proto value.
			if (Enum->IsValidEnumValue(Value) && Value != Enum->GetMaxEnumValue())
			{
				return static_cast<TEnum>(Value);
			}
		}
	}

	UE_LOG(LogTurboLink, Verbose, TEXT("TurboLinkEnumCast: unknown value %lld mapped to 0 (UNSPECIFIED)."), Value);
	return static_cast<TEnum>(0);
}
