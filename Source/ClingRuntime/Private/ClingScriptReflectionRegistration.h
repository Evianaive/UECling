#pragma once

#include "ClingScriptReflectionAbi.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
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

// Both top-level declarations have passed planning. Function entry addresses
// are behavior and are deliberately excluded from the layout comparison.
bool HasSameClassLayout(const UECling::ScriptCache::FReflectedTypeDescriptor& Current,
    const UECling::ScriptCache::FReflectedTypeDescriptor& Candidate);

// Replacing a class also replaces any class with a linked superclass, field,
// function signature, subobject or interface that addresses the old UClass.
void ExpandClassReplacementSet(const FClassRegistrationPlan& Plan, TSet<FName>& Replaced);
}
