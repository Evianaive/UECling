#pragma once

#include "ClingScriptReflectionAbi.h"
#include "CoreMinimal.h"
#include "UObject/Field.h"

class FProperty;

namespace ClingScriptReflection
{
using FResolveType = TFunctionRef<UObject*(const FString&)>;

// The resolver must return the class, struct or enum for the requested path.
// A local script class can be resolved before its properties are linked.
bool ValidateProperty(const UECling::ScriptCache::FReflectedPropertyDescriptor& Descriptor,
    FResolveType ResolveType, FString& Error);

// The caller owns the returned property until it adds it to the encompassing
// class or function. Containers own the nested FProperty instances.
FProperty* CreateProperty(FFieldVariant Owner, FName Name,
    const UECling::ScriptCache::FReflectedPropertyDescriptor& Descriptor,
    FResolveType ResolveType, FString& Error);
}
