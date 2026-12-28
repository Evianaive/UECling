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
	// Active file-package declarations are independent of native Editor inputs.
	TArray<FString> ScriptHeaderArguments;
};

/** Read a copy of the last adopted file environment. Sessions never borrow compiler pointers. */
bool GetNotebookEnvironment(FNotebookEnvironment& Out, FString* OutPhase = nullptr);

/** Called only for an actual external session request, never by a preview. */
bool PrepareNativeEditorEnvironment(FNotebookEnvironment& InOut, FString& OutError);
#endif
void StartWatching();
void StopWatching();
bool HasBuildWork();
bool HasInstalledClass();
}
