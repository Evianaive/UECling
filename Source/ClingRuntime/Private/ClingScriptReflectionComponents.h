#pragma once

#include "ClingScriptReflectionProperty.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Math/Vector.h"

class FObjectInitializer;
class FObjectProperty;
class UClass;

namespace ClingScriptReflection
{
struct FDefaultComponent
{
    FName Name;
    FName AttachParent;
    UClass* Class;
    FObjectProperty* Property;
    FVector RelativeLocation;
    bool bRoot;
};

bool PlanDefaultComponents(UClass& Owner, const UECling::ScriptCache::FReflectedTypeDescriptor& Definition,
    TConstArrayView<FDefaultComponent> Inherited, FResolveType ResolveType,
    TArray<FDefaultComponent>& OutComponents, FString& Error);

void ConstructDefaultComponents(const FObjectInitializer& Initializer, TConstArrayView<FDefaultComponent> Components);
}
