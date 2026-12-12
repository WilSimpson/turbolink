// Root certificates for TLS channels that have no pinned PEM configured.
#pragma once

#include <string>

namespace TurboLinkRootCerts
{
	/**
	 * PEM roots to hand to gRPC when UTurboLinkGrpcConfig::ServerRootCerts is empty.
	 *
	 * - If GRPC_DEFAULT_SSL_ROOTS_FILE_PATH is set: empty (gRPC loads that file itself).
	 * - Else if SSL_CERT_FILE names a readable file: its contents.
	 * - Else on Windows: the operating system's ROOT store exported to PEM (gRPC does not read the
	 *   Windows store by itself, so public CAs would not verify).
	 * - Else: empty, and gRPC uses the system locations it knows (Linux, macOS).
	 *
	 * Computed once per process; game thread only.
	 */
	const std::string& GetDefaultRootsPem();
}
