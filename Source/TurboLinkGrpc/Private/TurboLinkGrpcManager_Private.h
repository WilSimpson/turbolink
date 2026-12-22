// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#pragma once

#include "TurboLinkGrpcManager.h"
#include "Containers/MpscQueue.h"
#include "HAL/CriticalSection.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Templates/Function.h"

#include <grpcpp/grpcpp.h>
#include <atomic>
#include <map>
#include <set>

class GrpcContext;

/**
 * The runtime shared by the manager, its services and every in-flight call: completion queue,
 * completion thread, tag map, game-thread hand-off queue and channels.
 *
 * Held through a thread-safe shared pointer (UTurboLinkGrpcManager::GetRuntime) so the completion
 * thread and calls that are still finishing never see it destroyed under them.
 */
class UTurboLinkGrpcManager::Private : public TSharedFromThis<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe>
{
public:
	struct ServiceChannel
	{
		std::shared_ptr<grpc::Channel> RpcChannel;
		grpc_connectivity_state ChannelState;
		std::string EndPoint;
		// ChannelMap key: endpoint, transport security, load balancing and pool slot.
		std::string Key;
		// Key without the pool slot: the channels of one pool share it.
		std::string PoolKey;
		int32 PoolIndex = 0;
		std::set<UGrpcService*> AttachedServices;

		bool UpdateState()
		{
			grpc_connectivity_state newState = RpcChannel->GetState(false);
			if (newState == ChannelState) return false;

			ChannelState = newState;
			return true;
		}
	};

public:
	Private();
	~Private();

	static EGrpcServiceState GrpcStateToServiceState(grpc_connectivity_state State);

	// Game thread. Picks (or creates) the least-used channel of the pool for this endpoint and
	// service; the service is attached to it. ServiceName is the TurboLink service name.
	std::shared_ptr<ServiceChannel> CreateServiceChannel(const char* EndPoint, UGrpcService* AttachedService);
	void RemoveServiceChannel(std::shared_ptr<ServiceChannel> Channel, UGrpcService* AttachedService);

	static std::unique_ptr<grpc::ClientContext> CreateRpcClientContext();

	// ---- completion thread ---------------------------------------------------------------------

	// Creates the completion queue and starts the completion thread, which keeps this runtime
	// alive until it has drained the queue. Game thread.
	void Start();

	// Cancels every call still registered, shuts the completion queue down and waits (bounded) for
	// the completion thread to drain it. Game thread. Safe to call twice.
	void ShutdownCompletionQueue();

	// Tag bookkeeping. Any thread.
	void* RegisterTag(const TSharedRef<GrpcContext, ESPMode::ThreadSafe>& Context);
	void UnregisterTag(void* Tag);
	TSharedPtr<GrpcContext, ESPMode::ThreadSafe> FindContext(void* Tag) const;

	// Hand-off to the game thread. Any thread.
	void PostToGameThread(TUniqueFunction<void()>&& Task);

	// Runs posted tasks on the game thread until the queue is empty or the budget is spent
	// (BudgetSeconds <= 0: no budget). Returns how many ran.
	int32 DrainGameThreadQueue(double BudgetSeconds);

	bool IsRunning() const { return bRunning.load(std::memory_order_acquire); }

	// Number of tasks posted and not yet run (diagnostics).
	int32 GetPendingGameThreadTasks() const { return PendingGameThreadTasks.load(std::memory_order_relaxed); }

public:
	std::map<std::string, std::shared_ptr<ServiceChannel>> ChannelMap;
	std::unique_ptr<grpc::CompletionQueue> CompletionQueue;

private:
	class FCompletionWorker;

	grpc::ChannelArguments MakeChannelArguments(const FString& ServiceName, const std::string& PoolKey, int32 PoolIndex) const;

public:
	// The gRPC service config JSON (load balancing, retry policy of the idempotent unary methods,
	// retry throttling) for a channel opened for ServiceName. Public for MMO.Api.TurboLink tests.
	std::string BuildServiceConfigJson(const FString& ServiceName) const;

private:

	mutable FCriticalSection TagLock;
	TMap<void*, TSharedPtr<GrpcContext, ESPMode::ThreadSafe>> TagMap;
	uint64 NextTag = 0;

	TMpscQueue<TUniqueFunction<void()>> GameThreadQueue;
	std::atomic<int32> PendingGameThreadTasks{ 0 };

	FCompletionWorker* Worker = nullptr;
	FRunnableThread* WorkerThread = nullptr;
	FEvent* WorkerFinished = nullptr;
	std::atomic<bool> bRunning{ false };

	// Per-process random part of the initial reconnect backoff, fixed at startup.
	int32 ReconnectJitterMs = 0;
};
