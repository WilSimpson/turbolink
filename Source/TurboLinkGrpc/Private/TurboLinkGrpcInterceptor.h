// Channel interceptor: correlation headers on every call and one log line per failed call.
#pragma once

#include <grpcpp/grpcpp.h>
#include <grpcpp/support/client_interceptor.h>

#include <memory>
#include <vector>

namespace TurboLinkInterceptors
{
	/**
	 * The interceptor factories every TurboLink channel is created with:
	 *  - adds x-request-id and traceparent when the call does not carry them yet (GrpcContext sets
	 *    both on its calls; this covers anything else on the channel),
	 *  - logs each failed call once, with method, code, ErrorInfo reason/domain, request id and the
	 *    correlation_id the API returns with INTERNAL. CANCELLED is logged at Verbose.
	 * Runs on gRPC's threads; it only logs and touches no UObject.
	 */
	std::vector<std::unique_ptr<grpc::experimental::ClientInterceptorFactoryInterface>> MakeDefaultInterceptors();
}
