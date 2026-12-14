#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
namespace ClingAllocation
{
// Memory linking resolves the exports directly and needs no import library.
bool Resolve(FString& Library, FString& OutError, bool bMemoryLink = false);
void Prepend(TArray<FString>& Arguments, const FString& Library, int32 FirstLibrary = 0);
}
#endif
