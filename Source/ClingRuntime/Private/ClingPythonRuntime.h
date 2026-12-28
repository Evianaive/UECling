#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
namespace ClingPython
{
constexpr double StartupSeconds = 5.0;
constexpr double SearchSeconds = 10.0;

// A configured interpreter is authoritative. Do not silently switch SDKs.
FString ConfiguredPath(const FString& Profile = {});
TArray<FString> Candidates(const FString& Configured, const FString& Engine, const FString& SearchPath);
bool IsExecutable(const FString& Path);
FString Failure(const FString& Path, bool bTimeout, const FString& Log = {});
}
#endif
