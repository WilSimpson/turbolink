#include "TurboLinkGrpcInterceptor.h"

#include "CoreMinimal.h"
#include "TurboLinkGrpcClient.h"
#include "TurboLinkGrpcContext.h"
#include "TurboLinkGrpcModule.h"
#include "TurboLinkGrpcStatusDetails.h"
#include "TurboLinkGrpcTracing.h"

#include <string>

namespace TurboLinkInterceptorDetail
{
	FString ToFString(const std::string& In)
	{
		// The converted text has no terminating zero, because its length is given.
		const FUTF8ToTCHAR Converted((const ANSICHAR*)In.data(), (int32)In.size());
		return FString::ConstructFromPtrSize(Converted.Get(), Converted.Length());
	}

	class FTurboLinkCorrelationInterceptor final : public grpc::experimental::Interceptor
	{
	public:
		explicit FTurboLinkCorrelationInterceptor(grpc::experimental::ClientRpcInfo* InInfo)
			: Method(InInfo && InInfo->method() ? InInfo->method() : "")
		{
		}

		virtual void Intercept(grpc::experimental::InterceptorBatchMethods* Methods) override
		{
			using grpc::experimental::InterceptionHookPoints;

			if (Methods->QueryInterceptionHookPoint(InterceptionHookPoints::PRE_SEND_INITIAL_METADATA))
			{
				std::multimap<std::string, std::string>* Metadata = Methods->GetSendInitialMetadata();
				if (Metadata != nullptr)
				{
					auto RequestIt = Metadata->find(TurboLinkTracing::RequestIdHeader);
					if (RequestIt == Metadata->end())
					{
						RequestId = (const char*)StringCast<UTF8CHAR>(*TurboLinkTracing::NewRequestId()).Get();
						Metadata->emplace(TurboLinkTracing::RequestIdHeader, RequestId);
					}
					else
					{
						RequestId = RequestIt->second;
					}

					if (Metadata->find(TurboLinkTracing::TraceParentHeader) == Metadata->end())
					{
						const FString TraceParent = TurboLinkTracing::MakeTraceParentForCurrentScope();
						if (!TraceParent.IsEmpty())
						{
							Metadata->emplace(TurboLinkTracing::TraceParentHeader, (const char*)StringCast<UTF8CHAR>(*TraceParent).Get());
						}
					}
				}
			}

			if (Methods->QueryInterceptionHookPoint(InterceptionHookPoints::POST_RECV_STATUS))
			{
				const grpc::Status* Status = Methods->GetRecvStatus();
				if (Status != nullptr && !Status->ok())
				{
					FGrpcResult Result = GrpcContext::MakeGrpcResult(*Status);
					Result.RequestId = ToFString(RequestId);
					if (Status->error_code() == grpc::StatusCode::CANCELLED)
					{
						UE_LOG(LogTurboLink, Verbose, TEXT("%s: %s"), *ToFString(Method), *Result.GetDiagnosticString());
					}
					else
					{
						UE_LOG(LogTurboLink, Warning, TEXT("%s: %s"), *ToFString(Method), *Result.GetDiagnosticString());
					}
				}
			}

			Methods->Proceed();
		}

	private:
		std::string Method;
		std::string RequestId;
	};

	class FTurboLinkCorrelationInterceptorFactory final : public grpc::experimental::ClientInterceptorFactoryInterface
	{
	public:
		virtual grpc::experimental::Interceptor* CreateClientInterceptor(grpc::experimental::ClientRpcInfo* Info) override
		{
			return new FTurboLinkCorrelationInterceptor(Info);
		}
	};
}

std::vector<std::unique_ptr<grpc::experimental::ClientInterceptorFactoryInterface>> TurboLinkInterceptors::MakeDefaultInterceptors()
{
	using namespace TurboLinkInterceptorDetail;
	std::vector<std::unique_ptr<grpc::experimental::ClientInterceptorFactoryInterface>> Factories;
	Factories.push_back(std::make_unique<FTurboLinkCorrelationInterceptorFactory>());
	return Factories;
}
