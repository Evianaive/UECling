#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Hash/xxhash.h"
#include "UObject/WeakObjectPtrTemplates.h"

class UObject;

namespace ClingScriptReflection
{
// A process-local witness for a linked external type. Capture on the game
// thread once its reflected shape is ready. IsCurrent inspects loaded objects
// and compares metadata plus observed CDO identities without constructing CDOs.
// Object/class field constraints track type identity. Embedded structs, enums,
// signatures, class ancestors and implemented interfaces also track layout.
// This does not include authored default values or Blueprint bytecode.
struct FExternalTypeStamp
{
    static FExternalTypeStamp Capture(const FString& Path, UObject& Resolved);
    bool IsCurrent() const;

private:
    FString Path;
    TWeakObjectPtr<const UObject> Type;
    TArray<TWeakObjectPtr<const UObject>> LinkedObjects;
    TArray<TWeakObjectPtr<const UObject>> ObservedDefaults;
    FXxHash128 Layout{};
    bool bValid = false;
};
}
