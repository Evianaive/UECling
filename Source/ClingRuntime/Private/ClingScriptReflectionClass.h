#pragma once

#include "ClingScriptReflectionProperty.h"
#include "UObject/Script.h"

class UBlueprintGeneratedClass;
class UClass;

namespace ClingScriptReflection
{
// Populate a fresh, unpublished class shell. Its superclass must already be
// linked. The caller owns failure cleanup and constructs CDOs in parent order.
bool LinkClass(UBlueprintGeneratedClass& Type, UClass& Parent,
    const UECling::ScriptCache::FReflectedTypeDescriptor& Definition, FNativeFuncPtr HostThunk,
    FResolveType ResolveType, FString& Error);

// Apply defaults declared by this class after its CDO has been constructed.
// Defaults on an unpublished candidate may fail without modifying active types.
bool ApplyClassDefaults(UBlueprintGeneratedClass& Type,
    const UECling::ScriptCache::FReflectedTypeDescriptor& Definition, FString& Error);
}
