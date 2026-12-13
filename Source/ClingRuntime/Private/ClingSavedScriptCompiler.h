#pragma once

#include "Containers/UnrealString.h"

namespace ClingSavedScriptCompiler
{
void Submit(const FString& PackageName, const FString& Source, const FString& SavedFilename);
void Shutdown();
bool HasBuildWork();
}
