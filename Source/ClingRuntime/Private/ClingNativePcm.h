#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
namespace ClingNativePcm
{
// Owned value. Consumers bind a single validated generation, never a writable module cache.
struct FEnvironment
{
	FString Identity;
	TArray<FString> Arguments;
	TArray<FString> Libraries;
	TArray<FString> Modules;
	// Only the currently adopted script package can supply these declarations.
	TArray<FString> ScriptHeaderArguments;
};

FString FindPython(const FString& Configured);
bool UseFastDebugInfo();

// A preview never creates a file, takes the build lock or launches a Worker.
bool CanBuild(FString& Reason);
// Verify a single immutable binding set before creating a Worker. The file
// service and the on-demand service publish the same read-only representation.
bool IsUsable(const FEnvironment& Environment, FString& Reason, bool bNative = false);
}
#endif
