#pragma once

#include "CoreMinimal.h"
#include "ClingNativePcm.h"

namespace ClingFileScripts
{
#if WITH_EDITOR && PLATFORM_WINDOWS
using FNotebookEnvironment = ClingNativePcm::FEnvironment;

/** Read a copy of the last adopted file environment. Sessions never borrow compiler pointers. */
bool GetNotebookEnvironment(FNotebookEnvironment& Out, FString* OutPhase = nullptr);
#endif
void StartWatching();
void StopWatching();
bool HasBuildWork();
bool HasInstalledClass();
}
