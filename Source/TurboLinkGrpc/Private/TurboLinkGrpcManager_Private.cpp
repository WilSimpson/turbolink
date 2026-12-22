// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcManager_Private.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcRootCerts.h"
#include "TurboLinkGrpcContext.h"
#include "TurboLinkGrpcInterceptor.h"
#include "TurboLinkGrpcService.h"
#include "TurboLinkMethodTable.h"

#include "HAL/Event.h"
#include "HAL/PlatformProcess.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CoreMisc.h"
#include "Misc/StringBuilder.h"

#include <grpcpp/create_channel.h>
#include <functional>
#include <limits>
#include <string>

// ---------------------------------------------------------------------------------------------
// Completion thread
// ---------------------------------------------------------------------------------------------

class UTurboLinkGrpcManager::Private::FCompletionWorker final : public FRunnable
{
public:
	FCompletionWorker(TSharedRef<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe> InRuntime, FEvent* InFinished)
		: Runtime(InRuntime)
		, Finished(InFinished)
	{
	}

	virtual uint32 Run() override
	{
		grpc::CompletionQueue* Queue = Runtime->CompletionQueue.get();
		void* Tag = nullptr;
		bool bOk = false;

		// Next() blocks until an event arrives; it returns false once the queue was shut down and
		// every pending event has been delivered.
		while (Queue->Next(&Tag, &bOk))
		{
			if (TSharedPtr<GrpcContext, ESPMode::ThreadSafe> Context = Runtime->FindContext(Tag))
			{
				Context->DispatchRpcEvent(bOk, Tag);
			}
		}

		if (Finished)
		{
			Finished->Trigger();
		}
		return 0;
	}

	virtual void Exit() override
	{
		// Drops this thread's hold on the runtime; it may be the last one.
		Runtime.Reset();
	}

private:
	TSharedPtr<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe> Runtime;
	FEvent* Finished;
};

UTurboLinkGrpcManager::Private::Private()
{
}

UTurboLinkGrpcManager::Private::~Private()
{
	// The completion thread holds a shared reference until it exits, so by now it is gone.
	if (WorkerFinished)
	{
		FPlatformProcess::ReturnSynchEventToPool(WorkerFinished);
		WorkerFinished = nullptr;
	}
}

void UTurboLinkGrpcManager::Private::Start()
{
	if (bRunning.load())
	{
		return;
	}

	// Fixed per process, different across processes: spreads mass reconnects.
	ReconnectJitterMs = FMath::RandRange(0, FMath::Max(0, GetDefault<UTurboLinkGrpcConfig>()->InitialReconnectJitterMs));

	CompletionQueue = std::make_unique<grpc::CompletionQueue>();
	WorkerFinished = FPlatformProcess::GetSynchEventFromPool(/*bIsManualReset=*/true);
	Worker = new FCompletionWorker(AsShared(), WorkerFinished);
	bRunning.store(true);

	// Without real threads (-nothreading, some commandlets) nothing could drain the queue.
	checkf(FPlatformProcess::SupportsMultithreading(), TEXT("TurboLink needs multithreading for its completion thread."));
	WorkerThread = FRunnableThread::Create(Worker, TEXT("TurboLinkGrpcCompletion"), 0, TPri_AboveNormal);
	UE_LOG(LogTurboLink, Log, TEXT("TurboLink completion thread started."));
}

void UTurboLinkGrpcManager::Private::ShutdownCompletionQueue()
{
	if (!bRunning.exchange(false))
	{
		return;
	}

	// Cancel what is still in flight so every pending operation completes and Next() can drain.
	TArray<TSharedPtr<GrpcContext, ESPMode::ThreadSafe>> Pending;
	{
		FScopeLock Lock(&TagLock);
		TagMap.GenerateValueArray(Pending);
	}
	for (const TSharedPtr<GrpcContext, ESPMode::ThreadSafe>& Context : Pending)
	{
		if (Context.IsValid())
		{
			Context->TryCancel();
		}
	}
	Pending.Reset();

	CompletionQueue->Shutdown();

	// Bounded wait: a call the library cannot cancel must not hang the game's shutdown.
	const bool bDrained = WorkerFinished == nullptr || WorkerFinished->Wait(FTimespan::FromSeconds(5.0));
	if (bDrained)
	{
		if (WorkerThread)
		{
			WorkerThread->WaitForCompletion();
			delete WorkerThread;
			WorkerThread = nullptr;
		}
		delete Worker;
		Worker = nullptr;
	}
	else
	{
		// The thread keeps its shared reference to this runtime, so nothing it uses is freed; the
		// thread and its runnable are leaked on purpose.
		UE_LOG(LogTurboLink, Error, TEXT("The gRPC completion queue did not drain within 5 s; leaving its thread behind."));
		WorkerThread = nullptr;
		Worker = nullptr;
	}

	{
		FScopeLock Lock(&TagLock);
		TagMap.Empty();
	}
}

void* UTurboLinkGrpcManager::Private::RegisterTag(const TSharedRef<GrpcContext, ESPMode::ThreadSafe>& Context)
{
	FScopeLock Lock(&TagLock);
	void* Tag = reinterpret_cast<void*>(static_cast<UPTRINT>(++NextTag));
	TagMap.Add(Tag, Context);
	return Tag;
}

void UTurboLinkGrpcManager::Private::UnregisterTag(void* Tag)
{
	if (Tag == nullptr)
	{
		return;
	}
	FScopeLock Lock(&TagLock);
	TagMap.Remove(Tag);
}

TSharedPtr<GrpcContext, ESPMode::ThreadSafe> UTurboLinkGrpcManager::Private::FindContext(void* Tag) const
{
	FScopeLock Lock(&TagLock);
	const TSharedPtr<GrpcContext, ESPMode::ThreadSafe>* Found = TagMap.Find(Tag);
	return Found ? *Found : TSharedPtr<GrpcContext, ESPMode::ThreadSafe>();
}

void UTurboLinkGrpcManager::Private::PostToGameThread(TUniqueFunction<void()>&& Task)
{
	if (!Task)
	{
		return;
	}
	PendingGameThreadTasks.fetch_add(1, std::memory_order_relaxed);
	GameThreadQueue.Enqueue(MoveTemp(Task));
}

int32 UTurboLinkGrpcManager::Private::DrainGameThreadQueue(double BudgetSeconds)
{
	check(IsInGameThread());

	const double Start = FPlatformTime::Seconds();
	int32 Ran = 0;
	TUniqueFunction<void()> Task;
	while (GameThreadQueue.Dequeue(Task))
	{
		PendingGameThreadTasks.fetch_sub(1, std::memory_order_relaxed);
		if (Task)
		{
			Task();
		}
		Task = nullptr;
		++Ran;

		if (BudgetSeconds > 0.0 && (FPlatformTime::Seconds() - Start) >= BudgetSeconds)
		{
			break;
		}
	}
	return Ran;
}

// ---------------------------------------------------------------------------------------------
// Channels
// ---------------------------------------------------------------------------------------------

EGrpcServiceState UTurboLinkGrpcManager::Private::GrpcStateToServiceState(grpc_connectivity_state State)
{
	switch (State)
	{
	case GRPC_CHANNEL_IDLE:
		return EGrpcServiceState::Idle;

	case GRPC_CHANNEL_CONNECTING:
		return EGrpcServiceState::Connecting;

	case GRPC_CHANNEL_READY:
		return EGrpcServiceState::Ready;

	case GRPC_CHANNEL_TRANSIENT_FAILURE:
		return EGrpcServiceState::TransientFailure;

	case GRPC_CHANNEL_SHUTDOWN:
		return EGrpcServiceState::Shutdown;
	}

	return EGrpcServiceState::NotCreate;
}

namespace TurboLinkChannelPolicy
{
	static FString ServiceNameOf(const UGrpcService* Service)
	{
		// UInventoryService -> "InventoryService" (the name used in configs and the method table).
		return Service ? Service->GetClass()->GetName() : FString();
	}

	static bool IsIdempotent(const FString& Method, const UTurboLinkGrpcConfig* Config, const FTurboLinkServiceChannelConfig* ServiceConfig)
	{
		if (ServiceConfig)
		{
			if (ServiceConfig->NonIdempotentMethods.Contains(Method))
			{
				return false;
			}
			if (ServiceConfig->ExtraIdempotentMethods.Contains(Method))
			{
				return true;
			}
		}
		for (const FString& Prefix : Config->IdempotentMethodPrefixes)
		{
			// "Get" matches "GetInventory" but not "Getaway": the next character starts a new word.
			if (!Prefix.IsEmpty() && Method.StartsWith(Prefix, ESearchCase::CaseSensitive)
				&& (Method.Len() == Prefix.Len() || FChar::IsUpper(Method[Prefix.Len()])))
			{
				return true;
			}
		}
		return false;
	}

	static void AppendSeconds(FString& Json, float Seconds)
	{
		Json += FString::Printf(TEXT("\"%.3fs\""), FMath::Max(0.001f, Seconds));
	}
}

std::string UTurboLinkGrpcManager::Private::BuildServiceConfigJson(const FString& ServiceName) const
{
	const UTurboLinkGrpcConfig* Config = GetDefault<UTurboLinkGrpcConfig>();
	const FTurboLinkServiceChannelConfig* ServiceConfig = Config->FindServiceChannelConfig(ServiceName);
	const EGrpcLoadBalancingPolicy Lb = ServiceConfig ? ServiceConfig->LoadBalancing : EGrpcLoadBalancingPolicy::PickFirst;

	FString Json = TEXT("{\"loadBalancingConfig\":[{");
	Json += Lb == EGrpcLoadBalancingPolicy::RoundRobin ? TEXT("\"round_robin\":{}") : TEXT("\"pick_first\":{}");
	Json += TEXT("}]");

	if (Config->EnableRetries && Config->RetryPolicy.MaxAttempts > 1)
	{
		// One methodConfig naming every idempotent unary method of every generated service. A
		// channel may be shared by several services, and names are fully qualified, so listing all
		// of them is correct for any channel.
		FString Names;
		for (const FTurboLinkMethodInfo& Method : TurboLinkMethodTable::GetMethods())
		{
			if (Method.Kind != ETurboLinkMethodKind::Unary)
			{
				continue;
			}
			const FString TurboLinkService(UTF8_TO_TCHAR(Method.TurboLinkService));
			const FString MethodName(UTF8_TO_TCHAR(Method.Method));
			if (!TurboLinkChannelPolicy::IsIdempotent(MethodName, Config, Config->FindServiceChannelConfig(TurboLinkService)))
			{
				continue;
			}
			if (!Names.IsEmpty())
			{
				Names += TEXT(",");
			}
			Names += FString::Printf(TEXT("{\"service\":\"%s\",\"method\":\"%s\"}"), UTF8_TO_TCHAR(Method.ProtoService), *MethodName);
		}

		if (!Names.IsEmpty())
		{
			const FTurboLinkRetryPolicy& Retry = Config->RetryPolicy;
			FString Codes;
			for (const FString& Code : Retry.RetryableStatusCodes)
			{
				if (!Codes.IsEmpty())
				{
					Codes += TEXT(",");
				}
				Codes += FString::Printf(TEXT("\"%s\""), *Code.ToUpper());
			}
			if (Codes.IsEmpty())
			{
				Codes = TEXT("\"UNAVAILABLE\"");
			}

			Json += TEXT(",\"methodConfig\":[{\"name\":[") + Names + TEXT("],\"retryPolicy\":{");
			Json += FString::Printf(TEXT("\"maxAttempts\":%d,"), FMath::Clamp(Retry.MaxAttempts, 2, 5));
			Json += TEXT("\"initialBackoff\":");
			TurboLinkChannelPolicy::AppendSeconds(Json, Retry.InitialBackoffSeconds);
			Json += TEXT(",\"maxBackoff\":");
			TurboLinkChannelPolicy::AppendSeconds(Json, FMath::Max(Retry.MaxBackoffSeconds, Retry.InitialBackoffSeconds));
			Json += FString::Printf(TEXT(",\"backoffMultiplier\":%.2f,"), FMath::Max(1.0f, Retry.BackoffMultiplier));
			Json += TEXT("\"retryableStatusCodes\":[") + Codes + TEXT("]}}]");
			// Retries never amplify an outage: each channel may spend at most 10% extra calls on them.
			Json += TEXT(",\"retryThrottling\":{\"maxTokens\":100,\"tokenRatio\":0.1}");
		}
	}

	Json += TEXT("}");
	return std::string((const char*)StringCast<UTF8CHAR>(*Json).Get());
}

grpc::ChannelArguments UTurboLinkGrpcManager::Private::MakeChannelArguments(const FString& ServiceName, const std::string& PoolKey, int32 PoolIndex) const
{
	const UTurboLinkGrpcConfig* config = GetDefault<UTurboLinkGrpcConfig>();
	const bool bIsServer = IsRunningDedicatedServer();

	grpc::ChannelArguments args;
	args.SetInt(GRPC_ARG_ENABLE_RETRIES, config->EnableRetries ? 1 : 0);

	// Keepalive: pings only while calls are active, at or above the gateway's enforcement minimum.
	const int32 keepAliveMs = (bIsServer && config->ServerKeepAliveTime > 0) ? config->ServerKeepAliveTime : config->KeepAliveTime;
	if (keepAliveMs > 0)
	{
		args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, keepAliveMs);
		args.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, config->KeepAliveTimeOut);
		args.SetInt(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, config->KeepAlivePermitWithoutCalls ? 1 : 0);
		args.SetInt(GRPC_ARG_HTTP2_MAX_PINGS_WITHOUT_DATA, config->Http2MaxPingsWithoutData);
	}

	// Reconnect backoff with a per-process random start, so a backend deploy is not hit by every
	// client reconnecting in the same second.
	args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, FMath::Max(100, config->InitialReconnectBackoffMs + ReconnectJitterMs));
	args.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, FMath::Max(100, config->MinReconnectBackoffMs));
	args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, FMath::Max(1000, config->MaxReconnectBackoffMs));

	// Every channel of a pool must have its own connection: without a local subchannel pool gRPC
	// would share one subchannel (one HTTP/2 connection) between channels with equal arguments.
	args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
	args.SetString("grpc.turbolink.pool_key", PoolKey);
	args.SetInt("grpc.turbolink.pool_index", PoolIndex);

	if (config->bDisableServiceConfigLookup)
	{
		args.SetInt(GRPC_ARG_SERVICE_CONFIG_DISABLE_RESOLUTION, 1);
	}
	args.SetServiceConfigJSON(BuildServiceConfigJson(ServiceName));
	return args;
}

std::shared_ptr<UTurboLinkGrpcManager::Private::ServiceChannel> UTurboLinkGrpcManager::Private::CreateServiceChannel(const char* EndPoint, UGrpcService* AttachedService)
{
	check(IsInGameThread());
	const UTurboLinkGrpcConfig* config = GetDefault<UTurboLinkGrpcConfig>();
	const FString serviceName = TurboLinkChannelPolicy::ServiceNameOf(AttachedService);
	const FTurboLinkServiceChannelConfig* serviceConfig = config->FindServiceChannelConfig(serviceName);

	// A channel is shared by every service on the same endpoint with the same transport security
	// and load balancing. The endpoint and TLS settings can change while the process runs (editor
	// environment switch), so a plaintext channel must never be reused for a TLS endpoint of the
	// same name, or the reverse.
	std::string pinnedRoots;
	bool bUseSystemRoots = false;
	if (config->EnableServerSideTLS)
	{
		pinnedRoots = (const char*)StringCast<UTF8CHAR>(*(config->GetPinnedRootCerts())).Get();
		if (pinnedRoots.empty())
		{
#if UE_BUILD_SHIPPING
			if (!config->bAllowSystemRootsInShipping)
			{
				UE_LOG(LogTurboLink, Error, TEXT("No pinned API CA (ServerRootCerts / PinnedRootCertsFile) in a Shipping build; refusing to open a channel to %s."),
					StringCast<TCHAR>((const UTF8CHAR*)EndPoint).Get());
				return nullptr;
			}
#endif
			bUseSystemRoots = true;
		}
	}

	const EGrpcLoadBalancingPolicy lb = serviceConfig ? serviceConfig->LoadBalancing : EGrpcLoadBalancingPolicy::PickFirst;
	std::string poolKey = config->EnableServerSideTLS ? "tls|" : "plain|";
	poolKey += EndPoint;
	poolKey += lb == EGrpcLoadBalancingPolicy::RoundRobin ? "|rr" : "|pf";
	if (!pinnedRoots.empty())
	{
		poolKey += "|pinned:" + std::to_string(std::hash<std::string>{}(pinnedRoots));
	}

	int32 poolSize = IsRunningDedicatedServer() ? config->ServerChannelPoolSize : config->ClientChannelPoolSize;
	if (serviceConfig && serviceConfig->ChannelPoolSize > 0)
	{
		poolSize = serviceConfig->ChannelPoolSize;
	}
	poolSize = FMath::Clamp(poolSize, 1, 16);

	// Least-attached slot of the pool; an empty slot (no channel yet) wins.
	int32 bestIndex = 0;
	size_t bestCount = std::numeric_limits<size_t>::max();
	for (int32 index = 0; index < poolSize; ++index)
	{
		auto it = ChannelMap.find(poolKey + "|" + std::to_string(index));
		const size_t count = (it == ChannelMap.end()) ? 0 : it->second->AttachedServices.size();
		if (count < bestCount)
		{
			bestCount = count;
			bestIndex = index;
		}
	}
	const std::string channelKey = poolKey + "|" + std::to_string(bestIndex);

	auto itServiceChannel = ChannelMap.find(channelKey);
	if (itServiceChannel != ChannelMap.end())
	{
		itServiceChannel->second->AttachedServices.insert(AttachedService);
		return itServiceChannel->second;
	}

	std::shared_ptr<ServiceChannel> channel = std::make_shared<ServiceChannel>();
	grpc::ChannelArguments args = MakeChannelArguments(serviceName, poolKey, bestIndex);

	std::shared_ptr<grpc::ChannelCredentials> credentials;
	if (config->EnableServerSideTLS)
	{
		grpc::SslCredentialsOptions ssl_opts;
		// Pinned roots when configured; otherwise the system trust store, so certificates from
		// public CAs verify (gRPC does not read the Windows store by itself).
		ssl_opts.pem_root_certs = bUseSystemRoots ? TurboLinkRootCerts::GetDefaultRootsPem() : pinnedRoots;
		credentials = grpc::SslCredentials(ssl_opts);
	}
	else
	{
		credentials = grpc::InsecureChannelCredentials();
	}
	channel->RpcChannel = grpc::experimental::CreateCustomChannelWithInterceptors(
		EndPoint, credentials, args, TurboLinkInterceptors::MakeDefaultInterceptors());

	UE_LOG(LogTurboLink, Log, TEXT("Created gRPC channel %d/%d to %s (%s, %s) for %s"),
		bestIndex + 1, poolSize,
		StringCast<TCHAR>((const UTF8CHAR*)EndPoint).Get(),
		config->EnableServerSideTLS ? (bUseSystemRoots ? TEXT("TLS, system roots") : TEXT("TLS, pinned roots")) : TEXT("plaintext"),
		lb == EGrpcLoadBalancingPolicy::RoundRobin ? TEXT("round_robin") : TEXT("pick_first"),
		*serviceName);

	channel->EndPoint = EndPoint;
	channel->Key = channelKey;
	channel->PoolKey = poolKey;
	channel->PoolIndex = bestIndex;
	channel->AttachedServices.insert(AttachedService);
	channel->ChannelState = channel->RpcChannel->GetState(false);
	ChannelMap.insert(std::make_pair(channelKey, channel));
	return channel;
}

void UTurboLinkGrpcManager::Private::RemoveServiceChannel(std::shared_ptr<ServiceChannel> Channel, UGrpcService* AttachedService)
{
	if (!Channel)
	{
		return;
	}

	//Detach GrpcService
	Channel->AttachedServices.erase(AttachedService);

	//Still another GrpcService working
	if (!(Channel->AttachedServices.empty())) return;

	//Empty Channel, shutdown
	auto itServiceChannel = ChannelMap.find(Channel->Key);
	if (itServiceChannel != ChannelMap.end() && itServiceChannel->second == Channel)
	{
		ChannelMap.erase(itServiceChannel);
	}
	// Calls still in flight keep the channel alive through their stubs' shared pointer.
	Channel->RpcChannel = nullptr;
}

std::unique_ptr<grpc::ClientContext> UTurboLinkGrpcManager::Private::CreateRpcClientContext(void)
{
    std::unique_ptr<grpc::ClientContext> context = std::make_unique<grpc::ClientContext>();
    return context;
}
