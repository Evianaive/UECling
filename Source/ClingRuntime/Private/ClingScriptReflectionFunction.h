#pragma once

#include "ClingScriptReflectionProperty.h"
#include "UObject/CoreNative.h"

namespace ClingScriptReflection
{
// Validates and links the function before inserting it into Owner's function
// and native lookup maps. The owner must have its parent and interfaces set.
UFunction* CreateFunction(UClass* Owner, const UECling::ScriptCache::FReflectedFunctionDescriptor& Descriptor,
    FNativeFuncPtr HostThunk, FResolveType ResolveType, FString& Error);

// The host owns call admission and keeps the chosen handler's generation
// alive. A null handler still consumes a valid bytecode invocation.
void InvokeFunction(UObject* Context, UFunction& Function, FFrame& Stack, void* Result,
    UECling::ScriptCache::FReflectedInvoke Invoke);
}
