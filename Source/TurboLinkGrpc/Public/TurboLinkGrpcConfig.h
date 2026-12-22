// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "TurboLinkGrpcConfig.generated.h"

/** What a client/bidi stream does when its bounded send queue is full. */
UENUM(BlueprintType)
enum class EGrpcSendOverflowPolicy : uint8
{
	// Refuse the message and cancel the stream: it ends with RESOURCE_EXHAUSTED /
	// CLIENT_SEND_QUEUE_OVERFLOW and its owner reopens and resynchronizes. Nothing is lost silently.
	FailStream = 0,
	// Refuse (drop) the message and keep the stream. Only for streams whose messages are droppable.
	DropNewest = 1,
};

/** Load-balancing policy of a channel (gRPC service config "loadBalancingConfig"). */
UENUM(BlueprintType)
enum class EGrpcLoadBalancingPolicy : uint8
{
	// One connection to the first address that works. Right behind an L7 gateway / Envoy that
	// balances per request.
	PickFirst = 0,
	// One connection to every resolved address, requests spread over them. Right for headless
	// in-cluster services (DNS returns every pod).
	RoundRobin = 1,
};

/** Retry policy for one group of methods, applied through the gRPC service config. */
USTRUCT(BlueprintType)
struct TURBOLINKGRPC_API FTurboLinkRetryPolicy
{
	GENERATED_BODY()

	// Total attempts including the first (gRPC caps this at 5). 1 disables retries.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Retry", meta = (ClampMin = "1", ClampMax = "5"))
	int32 MaxAttempts = 3;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Retry", meta = (ClampMin = "0.01"))
	float InitialBackoffSeconds = 0.25f;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Retry", meta = (ClampMin = "0.01"))
	float MaxBackoffSeconds = 4.0f;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Retry", meta = (ClampMin = "1.0"))
	float BackoffMultiplier = 2.0f;

	// gRPC status names retried, e.g. "UNAVAILABLE". Only codes that mean "not processed" belong here
	// (API STANDARDS section 5: UNAVAILABLE; ABORTED needs a reread and is left to the caller).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Retry")
	TArray<FString> RetryableStatusCodes = { TEXT("UNAVAILABLE") };
};

/** Per-service channel settings. Keyed by the TurboLink service name (e.g. "InventoryGameServerService"). */
USTRUCT(BlueprintType)
struct TURBOLINKGRPC_API FTurboLinkServiceChannelConfig
{
	GENERATED_BODY()

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Service")
	EGrpcLoadBalancingPolicy LoadBalancing = EGrpcLoadBalancingPolicy::PickFirst;

	// Methods (short names, e.g. "GetInventory") that are safe to retry on top of the ones matched by
	// UTurboLinkGrpcConfig::IdempotentMethodPrefixes.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Service")
	TArray<FString> ExtraIdempotentMethods;

	// Methods never retried even when a prefix matches.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Service")
	TArray<FString> NonIdempotentMethods;

	// 0 = UTurboLinkGrpcConfig::ServerChannelPoolSize / ClientChannelPoolSize.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Service", meta = (ClampMin = "0", ClampMax = "16"))
	int32 ChannelPoolSize = 0;
};

UCLASS(config = Game, DefaultConfig) // DefaultConfig means 'Save object config only to Default INIs, never to local INIs.'
class TURBOLINKGRPC_API UTurboLinkGrpcConfig : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	//Enables retry functionality.
	// When enabled, calls to idempotent unary methods are retried per RetryPolicy through the service
	// config built for every channel (see IdempotentMethodPrefixes and ServiceChannelConfigs).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	bool EnableRetries = true;

	// Retry policy for idempotent unary methods (UNAVAILABLE only by default).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (EditCondition = "EnableRetries"))
	FTurboLinkRetryPolicy RetryPolicy;

	// Unary methods whose name starts with one of these are idempotent (AIP-131/132 reads) and are
	// retried. Creates and custom mutations carry a request_id and are retried by their callers.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (EditCondition = "EnableRetries"))
	TArray<FString> IdempotentMethodPrefixes = { TEXT("Get"), TEXT("List"), TEXT("BatchGet"), TEXT("Search"), TEXT("Lookup"), TEXT("Check") };

	// Per-service overrides (load balancing, retry lists, pool size). Key: TurboLink service name.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	TMap<FString, FTurboLinkServiceChannelConfig> ServiceChannelConfigs;

	// Ignore service configs published through DNS: the one built here is the one that applies.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	bool bDisableServiceConfigLookup = true;

	// Channels per endpoint on a dedicated server. Services are spread over them (least attached
	// first), so one zone server does not funnel every stream through one HTTP/2 connection.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "1", ClampMax = "16"))
	int32 ServerChannelPoolSize = 4;

	// Channels per endpoint on a client.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "1", ClampMax = "16"))
	int32 ClientChannelPoolSize = 1;

	// After a duration of this time the client pings its peer to see if the transport is still
	// alive (milliseconds). Must be at or above the gateway's keepalive enforcement minimum
	// (Docs/api/grpc-channel-policy.md): too frequent pings get the connection closed with
	// GOAWAY too_many_pings. 0 disables keepalive pings.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	int KeepAliveTime = 120000;

	// Keepalive time used by dedicated servers, whose long-lived bidi streams need dead connections
	// detected sooner (milliseconds). 0 = KeepAliveTime.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	int ServerKeepAliveTime = 60000;

	// After waiting for a duration of this time, if the keepalive ping sender does
	// not receive the ping ack, it will close the transport.Int valued, milliseconds.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	int KeepAliveTimeOut=20000;

	//How many pings can we send before needing to send a
	// data / header frame ? (0 indicates that an infinite number of
	// pings can be sent without sending a data frame or header frame)
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	int Http2MaxPingsWithoutData = 2;

	//Is it permissible to send keepalive pings without any outstanding streams.
	// Off: idle connections are not pinged (gateways treat that as abuse).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	bool KeepAlivePermitWithoutCalls = false;

	// Reconnect backoff (milliseconds). gRPC adds +-20% jitter; TurboLink also spreads the initial
	// backoff of each process over [Initial, Initial + InitialReconnectJitterMs] so a backend deploy
	// does not get every client back in the same second.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "100"))
	int InitialReconnectBackoffMs = 1000;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "0"))
	int InitialReconnectJitterMs = 2000;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "100"))
	int MinReconnectBackoffMs = 1000;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "1000"))
	int MaxReconnectBackoffMs = 30000;

	// Deadline given to a unary call whose caller passed none (DeadLineSeconds == 0), in seconds.
	// 0 disables it: such calls then wait forever on a stalled connection. Streams never get it.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config", meta = (ClampMin = "0.0"))
	float DefaultUnaryDeadlineSeconds = 10.0f;

	// Unary calls wait for the channel to connect (bounded by their deadline) instead of failing at
	// once with UNAVAILABLE while it is IDLE, CONNECTING or in TRANSIENT_FAILURE.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Channel Config")
	bool bWaitForReady = true;

	// Hard limit of queued writes per client/bidi stream.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Streams", meta = (ClampMin = "1"))
	int32 MaxPendingStreamWrites = 256;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Streams")
	EGrpcSendOverflowPolicy SendQueueOverflowPolicy = EGrpcSendOverflowPolicy::FailStream;

	// Completed calls handed to the game thread per frame are processed until this budget (ms) is
	// spent; the rest wait for the next frame. 0 = no budget (all of them).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Threading", meta = (ClampMin = "0.0"))
	float GameThreadDispatchBudgetMs = 4.0f;

	// Adds traceparent (W3C trace context) to every call; x-request-id is always sent.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Diagnostics")
	bool bInjectTraceContext = true;

	// gRPC core's own log level: 0 = ERROR, 1 = INFO, 2 = DEBUG. DEBUG is very chatty and costly.
	// The -TurboLinkGrpcLog=debug|info|error command line overrides it (non-Shipping only).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Diagnostics", meta = (ClampMin = "0", ClampMax = "2"))
	int32 GrpcCoreLogLevel = 0;

	//Enable server-side tls connection type. Only sever needs to provide it's certificate to client.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Connection Config")
	bool EnableServerSideTLS = false;

	// The buffer containing the PEM encoding of the server root certificates.
	// Empty = the operating system's trust store (public CAs).
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Connection Config",
		DisplayName="PEM encoding server root certs(\\n to separate lines)",
		meta = (EditCondition = "EnableServerSideTLS", EditConditionHides))
	FString ServerRootCerts;

	// Project-relative path of a PEM bundle with the API's CA certificates (staged with the game).
	// Used when ServerRootCerts is empty. In Shipping a TLS channel without pinned roots
	// (ServerRootCerts or this file) is refused unless bAllowSystemRootsInShipping is set.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Connection Config",
		meta = (EditCondition = "EnableServerSideTLS", EditConditionHides))
	FString PinnedRootCertsFile;

	// Lets a Shipping build fall back to the operating system's trust store. Off: Shipping trusts only
	// the pinned API CA, so a certificate from a CA the user (or malware) added does not verify.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Connection Config")
	bool bAllowSystemRootsInShipping = false;

	// Admin services a Shipping client may use (in-game GM tools, staff token required by the API).
	// Every other *AdminService / *OpsService is refused in Shipping, and *GameServerService is
	// refused in every Shipping client, before any channel is opened.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Services Config")
	TArray<FString> ShippingClientAdminServices = { TEXT("ModerationAdminService") };

	//Default grpc services endpoint.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Services Config")
	FString DefaultEndPoint;

	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Services Config")
	TMap<FString, FString> ServiceEndPoint;

	//After waiting for a duration of this times(seconds),
	// the gRPC service object will be deleted if no other object references it.
	UPROPERTY(Config, EditAnywhere, BlueprintReadOnly, Category = "Services Config")
	int KeepServiceAliveWithoutRefrenceSeconds = 60;

public:
	UFUNCTION(BlueprintCallable, Category = TurboLink)
	FString GetServiceEndPoint(const FString& ServiceName) const;

	UFUNCTION(BlueprintCallable, Category = TurboLink)
	FString GetServerRootCerts() const;

	// ServerRootCerts, else the contents of PinnedRootCertsFile; empty when neither is set.
	FString GetPinnedRootCerts() const;

	const FTurboLinkServiceChannelConfig* FindServiceChannelConfig(const FString& ServiceName) const
	{
		return ServiceChannelConfigs.Find(ServiceName);
	}

public:
	UTurboLinkGrpcConfig();
};
