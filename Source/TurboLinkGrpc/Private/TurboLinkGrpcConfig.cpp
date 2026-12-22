// Copyright (C) Developed by Neo Jin. All Rights Reserved.
#include "TurboLinkGrpcConfig.h"

#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "TurboLinkGrpcModule.h"

UTurboLinkGrpcConfig::UTurboLinkGrpcConfig()
{

}

FString UTurboLinkGrpcConfig::GetServiceEndPoint(const FString& ServiceName) const
{
    const FString* serviceEndPoint = ServiceEndPoint.Find(ServiceName);
    if (serviceEndPoint) {
        return *serviceEndPoint;
    }
    return DefaultEndPoint;
}

FString UTurboLinkGrpcConfig::GetServerRootCerts() const
{
    return ServerRootCerts.Replace(TEXT("\\n"), TEXT("\n"));
}

FString UTurboLinkGrpcConfig::GetPinnedRootCerts() const
{
    const FString Inline = GetServerRootCerts().TrimStartAndEnd();
    if (!Inline.IsEmpty())
    {
        return Inline;
    }

    const FString RelativeFile = PinnedRootCertsFile.TrimStartAndEnd();
    if (RelativeFile.IsEmpty())
    {
        return FString();
    }

    const FString FullPath = FPaths::IsRelative(RelativeFile)
        ? FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectDir(), RelativeFile))
        : RelativeFile;
    FString Pem;
    if (!FFileHelper::LoadFileToString(Pem, *FullPath) || !Pem.Contains(TEXT("-----BEGIN CERTIFICATE-----")))
    {
        UE_LOG(LogTurboLink, Error, TEXT("PinnedRootCertsFile '%s' could not be read or holds no PEM certificate."), *FullPath);
        return FString();
    }
    return Pem;
}
