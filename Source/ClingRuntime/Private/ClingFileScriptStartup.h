#pragma once

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "CoreMinimal.h"

class FJsonObject;

namespace ClingFileScripts::Startup
{
/** Only a successfully installed canonical generation may issue a receipt. */
void Remember(const FString& JobId, const FString& Profile, const FString& ResultText, const FJsonObject& Candidate);
TSharedPtr<FJsonObject> Restore(const FString& JobRoot, FString& Profile);
FName PackageName();
bool HasReceipt();
}
#endif
