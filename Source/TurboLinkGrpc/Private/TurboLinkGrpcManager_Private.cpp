// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcManager_Private.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcRootCerts.h"

#include <functional>
#include <string>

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

std::shared_ptr<UTurboLinkGrpcManager::Private::ServiceChannel> UTurboLinkGrpcManager::Private::CreateServiceChannel(const char* EndPoint, UGrpcService* AttachedService)
{
	//get config instance
	FTurboLinkGrpcModule* turboLinkModule = FModuleManager::GetModulePtr<FTurboLinkGrpcModule>("TurboLinkGrpc");
	const UTurboLinkGrpcConfig* config = turboLinkModule->GetTurboLinkGrpcConfig();

	// A channel is shared by every service on the same endpoint with the same transport security.
	// The endpoint and TLS settings can change while the process runs (editor environment switch),
	// so a plaintext channel must never be reused for a TLS endpoint of the same name, or the reverse.
	std::string pinnedRoots;
	if (config->EnableServerSideTLS)
	{
		pinnedRoots = (const char*)StringCast<UTF8CHAR>(*(config->GetServerRootCerts())).Get();
	}
	std::string channelKey = config->EnableServerSideTLS ? "tls|" : "plain|";
	channelKey += EndPoint;
	if (!pinnedRoots.empty())
	{
		channelKey += "|pinned:" + std::to_string(std::hash<std::string>{}(pinnedRoots));
	}

	auto itServiceChannel = ChannelMap.find(channelKey);
	if (itServiceChannel != ChannelMap.end())
	{
		itServiceChannel->second->AttachedServices.insert(AttachedService);
		return itServiceChannel->second;
	}

	std::shared_ptr<ServiceChannel> channel = std::make_shared<ServiceChannel>();

	//apply channel arguments
	grpc::ChannelArguments args;
	args.SetInt(GRPC_ARG_ENABLE_RETRIES, config->EnableRetries ? 1: 0);
	args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, config->KeepAliveTime);
	args.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, config->KeepAliveTimeOut);
	args.SetInt(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, config->KeepAlivePermitWithoutCalls ? 1 : 0);
	args.SetInt(GRPC_ARG_HTTP2_MAX_PINGS_WITHOUT_DATA, config->Http2MaxPingsWithoutData);

	//is server-side tls mode?
	if (config->EnableServerSideTLS)
	{
		grpc::SslCredentialsOptions ssl_opts;
		// Pinned roots when configured; otherwise the system trust store, so certificates from
		// public CAs verify (gRPC does not read the Windows store by itself).
		ssl_opts.pem_root_certs = pinnedRoots.empty() ? TurboLinkRootCerts::GetDefaultRootsPem() : pinnedRoots;
		channel->RpcChannel = grpc::CreateCustomChannel(EndPoint, grpc::SslCredentials(ssl_opts), args);
	}
	else
	{
		//Insecure mode
		channel->RpcChannel = grpc::CreateCustomChannel(EndPoint, grpc::InsecureChannelCredentials(), args);
	}

	UE_LOG(LogTurboLink, Log, TEXT("Created gRPC channel to %s (%s)"),
		StringCast<TCHAR>((const UTF8CHAR*)EndPoint).Get(),
		config->EnableServerSideTLS ? (pinnedRoots.empty() ? TEXT("TLS, system roots") : TEXT("TLS, pinned roots")) : TEXT("plaintext"));

	channel->EndPoint = EndPoint;
	channel->Key = channelKey;
	channel->AttachedServices.insert(AttachedService);
	channel->ChannelState = channel->RpcChannel->GetState(false);
	ChannelMap.insert(std::make_pair(channelKey, channel));
	return channel;
}

void UTurboLinkGrpcManager::Private::RemoveServiceChannel(std::shared_ptr<ServiceChannel> Channel, UGrpcService* AttachedService)
{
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
	Channel->RpcChannel = nullptr;
}

std::unique_ptr<grpc::ClientContext> UTurboLinkGrpcManager::Private::CreateRpcClientContext(void)
{
    std::unique_ptr<grpc::ClientContext> context = std::make_unique<grpc::ClientContext>();
    return context;
}

void UTurboLinkGrpcManager::Private::ShutdownCompletionQueue()
{
	if (CompletionQueue == nullptr) return;

	//Shutdown!
	CompletionQueue->Shutdown();

	//Remove all event
	void* got_tag;
	bool ok;

	gpr_timespec deadline;
	deadline.clock_type = GPR_CLOCK_MONOTONIC;
	deadline.tv_nsec = 1;
	deadline.tv_sec = 0;
	auto result = CompletionQueue->AsyncNext(&got_tag, &ok, deadline);

	while (result != grpc::CompletionQueue::NextStatus::SHUTDOWN)
	{
		result = CompletionQueue->AsyncNext(&got_tag, &ok, deadline);
	}
}

