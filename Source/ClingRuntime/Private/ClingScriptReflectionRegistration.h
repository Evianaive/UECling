#pragma once

#include "ClingScriptReflectionAbi.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "UObject/NameTypes.h"

namespace ClingScriptReflection
{
struct FClassDeclaration
{
    const UECling::ScriptCache::FReflectedTypeDescriptor* Descriptor;
    FName Name;
    // A local index addresses the input array, independently of linking order.
    int32 ParentIndex = INDEX_NONE;
    FString ExternalParentPath;
};

struct FClassRegistrationPlan
{
    TArray<FClassDeclaration> Classes;
    TArray<int32> LinkOrder;
};

bool PlanClassRegistration(
    TConstArrayView<const UECling::ScriptCache::FReflectedTypeDescriptor*> Descriptors,
    FClassRegistrationPlan& OutPlan, FString& Error);
}
