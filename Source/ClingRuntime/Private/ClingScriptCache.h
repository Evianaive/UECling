#pragma once

#include "Containers/Map.h"
#include "Templates/Function.h"

class UClass;

namespace ClingScriptCache
{
bool HasActiveIndex();
bool HasInstalledTypes();
void Install();
bool ReinstanceCurrentGeneration(TFunctionRef<void(const TMap<UClass*, UClass*>&)> ReinstanceClasses);
}
