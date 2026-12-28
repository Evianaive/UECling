#pragma once

#include "CoreMinimal.h"
#include "ClingNativePcm.h"

namespace ClingFileScripts
{
#if WITH_EDITOR && PLATFORM_WINDOWS
using FNotebookEnvironment = ClingNativePcm::FEnvironment;

/** Read a copy of the last adopted file environment. Sessions never borrow compiler pointers. */
bool GetNotebookEnvironment(FNotebookEnvironment& Out, FString* OutPhase = nullptr);

/** Called only for an actual external session request, never by a preview. */
bool PrepareNativeEditorEnvironment(FNotebookEnvironment& Out, FString& OutError);
#endif
void StartWatching();
void StopWatching();
bool HasBuildWork();
bool HasInstalledClass();
}
