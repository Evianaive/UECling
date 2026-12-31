#pragma once

#include "CoreMinimal.h"
#include "ClingNativePcm.h"

class FClingCompileTrace;

namespace ClingFileScripts
{
#if WITH_EDITOR && PLATFORM_WINDOWS
using FNotebookEnvironment = ClingNativePcm::FEnvironment;

/** Read a copy of the last adopted file environment. Sessions never borrow compiler pointers. */
bool GetNotebookEnvironment(FNotebookEnvironment& Out, FString* OutPhase = nullptr);

/** Background hint for a previously used native Editor environment. Does not submit a build. */
void PrimeNativeEditorIndex();

/** Called for an external session or explicit prebuild, never by a preview. */
bool PrepareNativeEditorEnvironment(FNotebookEnvironment& Out, FString& OutError,
	FClingCompileTrace* Trace = nullptr, bool bExplicit = false, const FString& ScriptRequest = {}, bool bAdopted = false);
#endif
void StartWatching();
void StopWatching();
bool HasBuildWork();
bool HasInstalledClass();
}
