// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "TurboLinkGrpcClient.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "Tickable.h"
#include <atomic>
#include "TurboLinkGrpcManager.generated.h"

class UGrpcService;
class GrpcContext;

/**
 * Owns the gRPC runtime of one game instance: services, channels, the completion queue and the
 * completion thread.
 *
 * Completion-queue events are handled on a dedicated thread ("TurboLinkGrpcCompletion"), where the
 * proto <-> USTRUCT conversion also runs. Results reach the game thread through a lock-free queue
 * that Tick() drains once per frame (within GameThreadDispatchBudgetMs), also while the game is
 * paused. A unary call completes with a single completion-queue event.
 */
UCLASS(ClassGroup=TurboLink, meta = (DisplayName = " TurboLink gRPC Manager"))
class TURBOLINKGRPC_API UTurboLinkGrpcManager : public UGameInstanceSubsystem, public FTickableGameObject
{
	GENERATED_BODY()

public:
	//override function from UGameInstanceSubsystem
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	//override from FTickableGameObject
	virtual ETickableTickType GetTickableTickType() const override;
	virtual bool IsTickable() const override { return bIsInitialized && !bIsShutdowning; }
	virtual bool IsTickableWhenPaused() const override { return true; }
	virtual bool IsTickableInEditor() const override { return true; }
	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override;

	// Thread-safe. Kept for generated code written against the old API.
	void* GetNextTag(TSharedPtr<GrpcContext> Context);
	void RemoveTag(void* Tag);

	FGrpcContextHandle GetNextContextHandle();

	// Runs completed-call callbacks queued for the game thread now. Game thread. Returns how many ran.
	int32 DispatchCompletedCalls(double BudgetSeconds = 0.0);

public:
	class Private;

	// The shared runtime; contexts hold it so it outlives the manager while calls finish.
	TSharedPtr<Private, ESPMode::ThreadSafe> GetRuntime() const { return SharedPrivate; }

private:
	// Declared before d: d points into it.
	TSharedPtr<Private, ESPMode::ThreadSafe> SharedPrivate;

public:
	// Raw view of SharedPrivate, used by the generated services (d->CompletionQueue, d->CreateServiceChannel).
	Private* const d=nullptr;

public:
	UFUNCTION(BlueprintCallable, Category = TurboLink)
	UGrpcService* MakeService(const FString& ServiceName);

	UFUNCTION(BlueprintCallable, Category = TurboLink)
	void ReleaseService(UGrpcService* Service);

	UFUNCTION(BlueprintCallable, Category = TurboLink)
	EGrpcServiceState GetServiceState(UGrpcService* Service);

protected:
	UPROPERTY()
	TMap<FString, TObjectPtr<UGrpcService>> WorkingService;

	UPROPERTY()
	TSet<TObjectPtr<UGrpcService>> ShutingDownService;

private:
	TMap<FString, UClass*> ServiceClassMap;

	std::atomic<uint32> NextContextHandle{ 0 };

	bool bIsInitialized = false;
	bool bIsShutdowning = false;

public:
	UTurboLinkGrpcManager();
	virtual ~UTurboLinkGrpcManager();
};
