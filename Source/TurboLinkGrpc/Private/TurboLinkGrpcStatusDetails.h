// Decodes the google.rpc.Status a server attaches to a failed call (grpc-status-details-bin).
#pragma once

#include "CoreMinimal.h"
#include "TurboLinkGrpcClient.h"

namespace TurboLinkStatusDetails
{
	/**
	 * Reads a serialized google.rpc.Status and fills Reason, Domain and Metadata from its first
	 * google.rpc.ErrorInfo and RetryAfterSeconds from its google.rpc.RetryInfo.
	 *
	 * The bundled protobuf has no generated google.rpc types, so this reads the wire format directly.
	 * It is bounds-checked and tolerant: unknown fields and detail types are skipped, and malformed
	 * input leaves the fields it could not read untouched. Returns false when the bytes are malformed.
	 */
	bool Parse(const uint8* Data, size_t Size, FGrpcResult& OutResult);
}
