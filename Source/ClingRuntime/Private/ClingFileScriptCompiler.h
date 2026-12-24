#pragma once

#include "CoreMinimal.h"

namespace ClingFileScripts
{
#if WITH_EDITOR && PLATFORM_WINDOWS
struct FNotebookEnvironment
{
	FString Identity;
	TArray<FString> Arguments;
	TArray<FString> Libraries;
	TArray<FString> Modules;
};

/** Read a copy of the last adopted file environment. Sessions never borrow compiler pointers. */
bool GetNotebookEnvironment(FNotebookEnvironment& Out, FString* OutPhase = nullptr);
#endif
void StartWatching();
void StopWatching();
bool HasBuildWork();
bool HasInstalledClass();
}
