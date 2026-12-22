// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcManager.h"
#include "TurboLinkGrpcManager_Private.h"
#include "TurboLinkGrpcContext.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkMethodTable.h"
#include "Misc/CoreMisc.h"
#include "Stats/Stats.h"
#include "UObject/UObjectHash.h"

DECLARE_STATS_GROUP(TEXT("TurboLink"), STATGROUP_TurboLink, STATCAT_Advanced);
DECLARE_CYCLE_STAT(TEXT("TurboLink Manager Tick"), STAT_TurboLinkManagerTick, STATGROUP_TurboLink);
DECLARE_DWORD_COUNTER_STAT(TEXT("Completed calls dispatched"), STAT_TurboLinkDispatched, STATGROUP_TurboLink);

ETurboLinkServiceAudience TurboLinkMethodTable::GetServiceAudience(const FString& TurboLinkServiceName)
{
	if (TurboLinkServiceName.EndsWith(TEXT("GameServerService"), ESearchCase::CaseSensitive))
	{
		return ETurboLinkServiceAudience::GameServer;
	}
	if (TurboLinkServiceName.EndsWith(TEXT("AdminService"), ESearchCase::CaseSensitive) || TurboLinkServiceName.EndsWith(TEXT("OpsService"), ESearchCase::CaseSensitive))
	{
		return ETurboLinkServiceAudience::Admin;
	}
	return ETurboLinkServiceAudience::Player;
}

namespace TurboLinkManagerPolicy
{
	// Shipping builds only use the services meant for them: a shipping client never opens a
	// game-server service, a shipping server never an admin one, and a shipping client only the
	// admin services on the allow-list (in-game GM tools). The backend enforces the same through
	// token policy and network placement; this keeps a modified client from even trying.
	static bool IsServiceAllowedInThisBuild(const FString& ServiceName)
	{
#if UE_BUILD_SHIPPING
		const ETurboLinkServiceAudience Audience = TurboLinkMethodTable::GetServiceAudience(ServiceName);
		const bool bServer = IsRunningDedicatedServer();
		if (Audience == ETurboLinkServiceAudience::GameServer && !bServer)
		{
			return false;
		}
		if (Audience == ETurboLinkServiceAudience::Admin)
		{
			return !bServer && GetDefault<UTurboLinkGrpcConfig>()->ShippingClientAdminServices.Contains(ServiceName);
		}
#endif
		return true;
	}
}

UTurboLinkGrpcManager::UTurboLinkGrpcManager()
	: SharedPrivate(MakeShared<UTurboLinkGrpcManager::Private, ESPMode::ThreadSafe>())
	, d(SharedPrivate.Get())
{
}

UTurboLinkGrpcManager::~UTurboLinkGrpcManager()
{
	// Deinitialize did the work; UObjects are never touched from a destructor.
}

ETickableTickType UTurboLinkGrpcManager::GetTickableTickType() const
{
	return HasAnyFlags(RF_ClassDefaultObject) ? ETickableTickType::Never : ETickableTickType::Conditional;
}

TStatId UTurboLinkGrpcManager::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UTurboLinkGrpcManager, STATGROUP_Tickables);
}

void UTurboLinkGrpcManager::Initialize(FSubsystemCollectionBase& Collection)
{
	bIsShutdowning = false;
	if (bIsInitialized) return;
	UE_LOG(LogTurboLink, Log, TEXT("Initialize TurboLinkGrpcManager"));

	//Registe All Service Classes
	TArray<UClass*> seriviceClasses;
	GetDerivedClasses(UGrpcService::StaticClass(), seriviceClasses, false);

	for (int32 i = 0; i < seriviceClasses.Num(); i++)
	{
		UClass* serviceClass = seriviceClasses[i];
		ServiceClassMap.Add(serviceClass->GetName(), serviceClass);
	}

	// Completion queue and its thread.
	d->Start();
	bIsInitialized = true;
}

void UTurboLinkGrpcManager::Deinitialize()
{
	if (bIsShutdowning) return;
	bIsShutdowning = true;
	UE_LOG(LogTurboLink, Log, TEXT("Deinitialize TurboLinkGrpcManager"));

	//Shutdown all service: cancels their running calls.
	for (auto& element : WorkingService)
	{
		element.Value->Shutdown();
	}

	// Cancel anything left, drain the completion queue and stop its thread.
	d->ShutdownCompletionQueue();

	// Deliver what completed (CANCELLED for the cancelled calls): native handlers of unary calls are
	// always called back once.
	d->DrainGameThreadQueue(0.0);

	WorkingService.Empty();
	ShutingDownService.Empty();
	d->ChannelMap.clear();

	//clean class map
	ServiceClassMap.Empty();
	bIsInitialized = false;
}

int32 UTurboLinkGrpcManager::DispatchCompletedCalls(double BudgetSeconds)
{
	return d->DrainGameThreadQueue(BudgetSeconds);
}

void UTurboLinkGrpcManager::Tick(float DeltaTime)
{
	SCOPE_CYCLE_COUNTER(STAT_TurboLinkManagerTick);
	if (bIsShutdowning || !bIsInitialized) return;

	const UTurboLinkGrpcConfig* config = GetDefault<UTurboLinkGrpcConfig>();

	// 1. Completed calls: converted on the completion thread, delivered here.
	const int32 dispatched = d->DrainGameThreadQueue(config->GameThreadDispatchBudgetMs > 0.f ? config->GameThreadDispatchBudgetMs / 1000.0 : 0.0);
	INC_DWORD_STAT_BY(STAT_TurboLinkDispatched, dispatched);

	// 2. Channel state (GetState(false) is a cheap atomic read).
	for (auto& channelElement : d->ChannelMap)
	{
		std::shared_ptr<Private::ServiceChannel> serviceChannel = channelElement.second;
		if (serviceChannel->RpcChannel && serviceChannel->UpdateState())
		{
			EGrpcServiceState newState = Private::GrpcStateToServiceState(serviceChannel->ChannelState);
			for (auto& serviceElement : serviceChannel->AttachedServices)
			{
				serviceElement->OnServiceStateChanged.Broadcast(newState);
			}
		}
	}

	const int keepServiceAliveWithoutRefrenceSeconds = config->KeepServiceAliveWithoutRefrenceSeconds;

	// 3. Working services: finished contexts, unreferenced services.
	for (auto it = WorkingService.CreateIterator(); it; ++it)
	{
		UGrpcService* service = it.Value();
		service->Tick(DeltaTime);

		//pending shutdown?
		if (service->RefrenceCounts <= 0 && service->StartPendingShutdown > 0.0 && keepServiceAliveWithoutRefrenceSeconds > 0)
		{
			double secondsNow = FPlatformTime::Seconds();
			if (secondsNow - service->StartPendingShutdown > keepServiceAliveWithoutRefrenceSeconds)
			{
				//remove from working map and add to shutingdown set
				it.RemoveCurrent();
				ShutingDownService.Add(service);

				//call real shutdown function
				service->StartPendingShutdown = 0.0;
				service->Shutdown();

				UE_LOG(LogTurboLink, Log, TEXT("Shutdown service[%s]"), *(service->GetName()));
			}
		}
	}

	//Tick shuting down service
	for (auto it = ShutingDownService.CreateIterator(); it; ++it)
	{
		UGrpcService* service = *it;
		service->Tick(DeltaTime);

		if (service->bIsShutingDown && service->ClientSet.Num() == 0)
		{
			//Remove shutdowned service
			it.RemoveCurrent();
		}
	}
}

UGrpcService* UTurboLinkGrpcManager::MakeService(const FString& ServiceName)
{
	if (!bIsInitialized || bIsShutdowning)
	{
		UE_LOG(LogTurboLink, Warning, TEXT("MakeService[%s] while the manager is not running."), *ServiceName);
		return nullptr;
	}

	if (!TurboLinkManagerPolicy::IsServiceAllowedInThisBuild(ServiceName))
	{
		UE_LOG(LogTurboLink, Error, TEXT("Service[%s] is not available in this build (audience policy)."), *ServiceName);
		return nullptr;
	}

	TObjectPtr<UGrpcService>* workingService = WorkingService.Find(ServiceName);

	//find existent working service
	if (workingService != nullptr)
	{
		//add refrence
		(*workingService)->RefrenceCounts += 1;
		(*workingService)->StartPendingShutdown = 0.0;

		UE_LOG(LogTurboLink, Verbose, TEXT("MakeService service[%s], RefrenceCounts=[%d]"), *ServiceName, (*workingService)->RefrenceCounts);
		return *workingService;
	}

	//create new service object
	UClass** serviceClass = ServiceClassMap.Find(ServiceName);
	if (serviceClass == nullptr)
	{
		UE_LOG(LogTurboLink, Error, TEXT("Can't find service class[%s]"), *ServiceName);
		return nullptr;
	}

	UGrpcService* service = NewObject<UGrpcService>(this, *serviceClass);
	service->TurboLinkManager = this;
	service->RefrenceCounts = 1;
	WorkingService.Add(ServiceName, service);
	UE_LOG(LogTurboLink, Verbose, TEXT("MakeService service[%s] created"), *ServiceName);
	return service;
}

void UTurboLinkGrpcManager::ReleaseService(UGrpcService* Service)
{
	if (Service == nullptr || Service->bIsShutingDown)
	{
		return;
	}
	if (Service->RefrenceCounts <= 0)
	{
		UE_LOG(LogTurboLink, Warning, TEXT("ReleaseService service[%s] released more often than made."), *(Service->GetName()));
		return;
	}

	//release refrence
	if (Service->RefrenceCounts > 1)
	{
		Service->RefrenceCounts -= 1;
		UE_LOG(LogTurboLink, Verbose, TEXT("ReleaseService service[%s], RefrenceCounts=[%d]"), *(Service->GetName()), Service->RefrenceCounts);
		return;
	}

	//pending to shutdown
	Service->RefrenceCounts = 0;
	Service->StartPendingShutdown = FPlatformTime::Seconds();

	UE_LOG(LogTurboLink, Verbose, TEXT("ReleaseService service[%s], StartPendingShutdown..."), *(Service->GetName()));
}

EGrpcServiceState UTurboLinkGrpcManager::GetServiceState(UGrpcService* Service)
{
	if (Service == nullptr)
	{
		return EGrpcServiceState::NotCreate;
	}
	return Service->GetServiceState();
}

void* UTurboLinkGrpcManager::GetNextTag(TSharedPtr<GrpcContext> Context)
{
	check(Context.IsValid());
	return d->RegisterTag(Context.ToSharedRef());
}

void UTurboLinkGrpcManager::RemoveTag(void* Tag)
{
	d->UnregisterTag(Tag);
}

FGrpcContextHandle UTurboLinkGrpcManager::GetNextContextHandle()
{
	FGrpcContextHandle nextHandle(NextContextHandle.fetch_add(1) + 1);
	return nextHandle;
}
