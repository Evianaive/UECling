#pragma once

#include "CoreMinimal.h"

// Immutable after ClingRuntime startup. Background compilation must not
// inspect editable UObject settings or independently interpret overrides.
struct CLINGRUNTIME_API FClingScriptCompileOptions
{
	int32 CheckJobs = 1;
	bool bPreloadModules = false;
	bool bPrewarmTemplates = false;
	bool bPrepareContainers = false;
	bool bReuseConstructor = false;
	bool bBatchDLLs = false;
	FString EditorGraph = TEXT("off");
	FString EditorCacheDirectory() const;
	static int32 EditParentLimit(uint64 FreePhysical, uint64 FreeCommit);

	static const FClingScriptCompileOptions& Get();
	static FClingScriptCompileOptions Resolve(const class UClingSetting& Settings, const TCHAR* Args, int32 Cores,
		FString EnvironmentGraph = {});
};
