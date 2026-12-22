// The table of every generated gRPC method, emitted by Tools/postprocess_generated.py into
// Private/SMmoApiManifest/TurboLinkMethodTable.cpp. Used to build per-service service configs
// (retry policy for idempotent methods) and to enforce service audiences at run time.
#pragma once

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"

enum class ETurboLinkMethodKind : uint8
{
	Unary,
	ServerStream,
	ClientStream,
	BidiStream,
};

// Who a service is for (API STANDARDS section 2).
enum class ETurboLinkServiceAudience : uint8
{
	Player,      // <X>Service
	GameServer,  // <X>GameServerService
	Admin,       // <X>AdminService / <X>OpsService
};

struct FTurboLinkMethodInfo
{
	const char* ProtoService;      // "mmo.inventory.v1.InventoryService"
	const char* TurboLinkService;  // "InventoryService" (the UGrpcService class name without U)
	const char* Method;            // "GetInventory"
	ETurboLinkMethodKind Kind;
	ETurboLinkServiceAudience Audience;
};

namespace TurboLinkMethodTable
{
	// Every generated method (defined in the generated SMmoApiManifest/TurboLinkMethodTable.cpp).
	TArrayView<const FTurboLinkMethodInfo> GetMethods();

	// The audience of a TurboLink service name; Player when unknown.
	ETurboLinkServiceAudience GetServiceAudience(const FString& TurboLinkServiceName);
}
