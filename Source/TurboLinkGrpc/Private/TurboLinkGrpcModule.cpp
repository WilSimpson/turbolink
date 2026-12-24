// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcManager.h"

#include "UObject/UObjectGlobals.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Char.h"
#include "HAL/ExceptionHandling.h"
#include "Logging/LogMacros.h"
#include "Logging/LogVerbosity.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

#if PLATFORM_WINDOWS
#include "Windows/PreWindowsApi.h"
#endif

#include "grpc/grpc.h"
#include "grpc/support/log.h"
#include "google/protobuf/descriptor_database.h"

#if PLATFORM_WINDOWS
#include "Windows/PostWindowsApi.h"
#endif

#define LOCTEXT_NAMESPACE "FTurboLinkGrpcModule"

DEFINE_LOG_CATEGORY(LogTurboLink);

static void GrpcLogEntry(gpr_log_func_args* args)
{
#if !NO_LOGGING	// a Shipping build without logs has no log category to ask
	// gRPC calls this from its own threads; format only what the log category will keep.
	ELogVerbosity::Type verbosity = ELogVerbosity::Log;
	switch (args->severity)
	{
	case GPR_LOG_SEVERITY_DEBUG:
		verbosity = ELogVerbosity::Verbose;
		break;
	case GPR_LOG_SEVERITY_INFO:
		verbosity = ELogVerbosity::Log;
		break;
	case GPR_LOG_SEVERITY_ERROR:
	default:
		verbosity = ELogVerbosity::Error;
		break;
	}
	if (LogTurboLink.IsSuppressed(verbosity))
	{
		return;
	}

	const FString logMessage = FString::Printf(TEXT("grpc:(%s:%d)%s"),
		StringCast<TCHAR>((const UTF8CHAR*)(args->file)).Get(),
		args->line, 
		StringCast<TCHAR>((const UTF8CHAR*)(args->message)).Get());

	switch (verbosity)
	{
	case ELogVerbosity::Verbose:
		UE_LOG(LogTurboLink, Verbose, TEXT("%s"), *logMessage);
		break;
	case ELogVerbosity::Log:
		UE_LOG(LogTurboLink, Log, TEXT("%s"), *logMessage);
		break;
	default:
		UE_LOG(LogTurboLink, Error, TEXT("%s"), *logMessage);
		break;
	}
#endif
}

static gpr_log_severity GetConfiguredGrpcLogSeverity(const UTurboLinkGrpcConfig* Config)
{
	int32 level = Config ? Config->GrpcCoreLogLevel : 0;
#if !UE_BUILD_SHIPPING
	FString fromCommandLine;
	if (FParse::Value(FCommandLine::Get(), TEXT("TurboLinkGrpcLog="), fromCommandLine))
	{
		level = fromCommandLine.Equals(TEXT("debug"), ESearchCase::IgnoreCase) ? 2
			: fromCommandLine.Equals(TEXT("info"), ESearchCase::IgnoreCase) ? 1 : 0;
	}
#endif
	switch (level)
	{
	case 2: return GPR_LOG_SEVERITY_DEBUG;
	case 1: return GPR_LOG_SEVERITY_INFO;
	default: return GPR_LOG_SEVERITY_ERROR;
	}
}

FTurboLinkGrpcModule::FTurboLinkGrpcModule()
	: CachedSettings(nullptr)
{
}

FTurboLinkGrpcModule::~FTurboLinkGrpcModule()
{
}

void FTurboLinkGrpcModule::StartupModule()
{
	UE_LOG(LogTurboLink, Log, TEXT("Startup TurboLinkGrpcModule"));

	//Access config via 'class default object'
	const UTurboLinkGrpcConfig* config = GetTurboLinkGrpcConfig();

	// ERROR by default: DEBUG logs every frame of every call and costs real time.
	gpr_set_log_verbosity(GetConfiguredGrpcLogSeverity(config));
	gpr_set_log_function(GrpcLogEntry);

#if WITH_EDITOR
	//register grpc message script struct
	this->RegisterAllGrpcMessageScriptStruct();
#endif
}

#if WITH_EDITOR
const TMap<FName, UScriptStruct*>& FTurboLinkGrpcModule::GetMessageStructMap()
{
	return GrpcMessageStructMap;
}

void FTurboLinkGrpcModule::RegisterAllGrpcMessageScriptStruct()
{
	google::protobuf::DescriptorDatabase* protobufDataBase = google::protobuf::DescriptorPool::internal_generated_database();
	if (protobufDataBase == nullptr) return;

	std::vector<std::string> msgNames;
	protobufDataBase->FindAllMessageNames(&msgNames);
	for (size_t i = 0; i < msgNames.size(); i++)
	{
		FString rpcMessageName(StringCast<TCHAR>((const UTF8CHAR*)msgNames[i].c_str()).Get());

		TArray<FString> subNames;
		rpcMessageName.ParseIntoArray(subNames, TEXT("."), true);

		FString grpcMessageName = "Grpc";
		for (int32 index = 0; index < subNames.Num(); index++)
		{
			FString subName = subNames[index];
			grpcMessageName += TChar<FString::ElementType>::ToUpper(subName[0]);
			grpcMessageName += subName.RightChop(1);
		}

		//add message script struct to map
#if (ENGINE_MAJOR_VERSION==5 && ENGINE_MINOR_VERSION>=1) || ENGINE_MAJOR_VERSION>5
		UScriptStruct* scriptStruct = FindFirstObject<UScriptStruct>(*grpcMessageName);
#else
		UScriptStruct* scriptStruct = FindObject<UScriptStruct>(ANY_PACKAGE, *grpcMessageName, true);
#endif
		if (scriptStruct)
		{
			FName grpcMessageTagName = FName(*(scriptStruct->GetDisplayNameText().ToString()));
			GrpcMessageStructMap.Add(grpcMessageTagName, scriptStruct);
		}
	}
}
#endif

void FTurboLinkGrpcModule::ShutdownModule()
{
	UE_LOG(LogTurboLink, Log, TEXT("Shutdown TurboLinkGrpcModule"));
}

const UTurboLinkGrpcConfig* FTurboLinkGrpcModule::GetTurboLinkGrpcConfig() const
{
	if (!CachedSettings)
	{
		CachedSettings = GetDefault<UTurboLinkGrpcConfig>();
	}
	return CachedSettings;
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FTurboLinkGrpcModule, TurboLinkGrpc)
