#include "TurboLinkGrpcRootCerts.h"

#include "CoreMinimal.h"
#include "HAL/PlatformMisc.h"
#include "Misc/Base64.h"
#include "Misc/FileHelper.h"
#include "TurboLinkGrpcModule.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
THIRD_PARTY_INCLUDES_START
#include <wincrypt.h>
THIRD_PARTY_INCLUDES_END
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace
{
#if PLATFORM_WINDOWS
	void AppendPemCertificate(std::string& Out, const uint8* Der, uint32 DerSize)
	{
		const FString Encoded = FBase64::Encode(Der, DerSize);
		const FTCHARToUTF8 Utf8(*Encoded);
		const char* Chars = Utf8.Get();
		const int32 Length = Utf8.Length();

		Out.append("-----BEGIN CERTIFICATE-----\n");
		for (int32 Offset = 0; Offset < Length; Offset += 64)
		{
			Out.append(Chars + Offset, (size_t)FMath::Min(64, Length - Offset));
			Out.push_back('\n');
		}
		Out.append("-----END CERTIFICATE-----\n");
	}

	// The current user's view of the ROOT store, which includes the machine and enterprise roots.
	std::string ExportWindowsRootStore()
	{
		std::string Pem;
		int32 Count = 0;

		HCERTSTORE Store = ::CertOpenSystemStoreW(0, L"ROOT");
		if (Store == nullptr)
		{
			UE_LOG(LogTurboLink, Error, TEXT("Could not open the Windows ROOT certificate store (error %u)."), (uint32)::GetLastError());
			return Pem;
		}

		PCCERT_CONTEXT Cert = nullptr;
		while ((Cert = ::CertEnumCertificatesInStore(Store, Cert)) != nullptr)
		{
			if ((Cert->dwCertEncodingType & X509_ASN_ENCODING) != 0 && Cert->pbCertEncoded != nullptr && Cert->cbCertEncoded > 0)
			{
				AppendPemCertificate(Pem, Cert->pbCertEncoded, Cert->cbCertEncoded);
				++Count;
			}
		}
		::CertCloseStore(Store, 0);

		UE_LOG(LogTurboLink, Log, TEXT("Loaded %d root certificates from the Windows ROOT store."), Count);
		return Pem;
	}
#endif

	std::string LoadDefaultRoots()
	{
		// gRPC reads this variable itself when no roots are passed.
		if (!FPlatformMisc::GetEnvironmentVariable(TEXT("GRPC_DEFAULT_SSL_ROOTS_FILE_PATH")).IsEmpty())
		{
			return std::string();
		}

		const FString CertFile = FPlatformMisc::GetEnvironmentVariable(TEXT("SSL_CERT_FILE"));
		if (!CertFile.IsEmpty())
		{
			FString Contents;
			if (FFileHelper::LoadFileToString(Contents, *CertFile) && !Contents.IsEmpty())
			{
				UE_LOG(LogTurboLink, Log, TEXT("Using root certificates from SSL_CERT_FILE."));
				const FTCHARToUTF8 Utf8(*Contents);
				return std::string(Utf8.Get(), (size_t)Utf8.Length());
			}
			UE_LOG(LogTurboLink, Warning, TEXT("SSL_CERT_FILE is set but could not be read; falling back to the system roots."));
		}

#if PLATFORM_WINDOWS
		return ExportWindowsRootStore();
#else
		return std::string();
#endif
	}
}

const std::string& TurboLinkRootCerts::GetDefaultRootsPem()
{
	static const std::string Roots = LoadDefaultRoots();
	return Roots;
}
