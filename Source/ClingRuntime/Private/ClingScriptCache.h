#pragma once

#include "Containers/Map.h"
#include "Templates/Function.h"

class UClass;
struct FMD5Hash;

namespace ClingScriptCache
{
bool HasActiveIndex();
bool HasInstalledTypes();
FString GetInstalledGeneration();
void Install();
bool StageAndAdopt(const FString& Id, const FString& Dll, const FString& Pdb,
    const FString& ExpectedGeneration, const FString& SavedFilename, const FMD5Hash& SavedHash, FString& Error);
bool ReinstanceCurrentGeneration(TFunctionRef<bool(const TMap<UClass*, UClass*>&)> ReinstanceClasses,
    const FString& StagedGeneration);
}
