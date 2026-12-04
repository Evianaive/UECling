#pragma once

#include "Containers/UnrealString.h"
#include "UObject/NameTypes.h"

namespace ClingScriptClassBrowser
{
void Startup();
void Shutdown();

// Verify enumeration through the active Content Browser without opening an IDE.
bool FindClassItem(const FString& ClassPath, FName& OutVirtualPath, FString& OutSourceFile, int32& OutSourceLine);
}
