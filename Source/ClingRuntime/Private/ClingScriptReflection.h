#pragma once

#include "ClingFileScriptWorkspace.h"

namespace ClingFileScripts::Reflection
{
#if WITH_EDITOR && PLATFORM_WINDOWS
/** Keep registration separate from migration and the active script environment. */
bool Validate(const FReflection& Definitions);
void Publish(FReflection&& Definitions);
bool InstallSession(const FString& Dll, FReflection Definitions, FString& Detail);
#endif
}
