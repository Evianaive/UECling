#pragma once

#include "ClingScriptCacheAbi.h"

#include <stddef.h>

namespace UECling::ScriptCache
{
inline constexpr uint32_t CatalogWithReflectionVersion = 4;

enum class EReflectedPropertyKind : uint32_t
{
    Bool = 1,
    Int32 = 2,
    Int64 = 3,
    Float = 4,
    Double = 5,
    String = 6,
    Name = 7,
    Object = 8,
    Class = 9,
    WeakObject = 10,
    SoftObject = 11,
    SoftClass = 12,
    Struct = 13,
    Enum = 14,
    Array = 15,
    Set = 16,
    Map = 17,
    Interface = 18
};

// These bit assignments belong to the catalog ABI. They are independent of
// the numeric values of the engine's EPropertyFlags and other native enums.
enum class EReflectedPropertyFlags : uint32_t
{
    None = 0,
    Editable = 1u << 0,
    BlueprintReadOnly = 1u << 1,
    Transient = 1u << 2,
    SaveGame = 1u << 3,
    Instanced = 1u << 4,
    BlueprintVisible = 1u << 5,
    Parameter = 1u << 6,
    Out = 1u << 7,
    Reference = 1u << 8,
    Const = 1u << 9,
    Return = 1u << 10
};

enum class EReflectedFunctionFlags : uint32_t
{
    None = 0,
    Callable = 1u << 0,
    Pure = 1u << 1,
    Event = 1u << 2,
    Static = 1u << 3,
    Override = 1u << 4
};

enum class EReflectedClassFlags : uint32_t
{
    None = 0,
    BlueprintType = 1u << 0,
    Blueprintable = 1u << 1,
    Abstract = 1u << 2,
    Interface = 1u << 3
};

enum class EReflectedComponentFlags : uint32_t
{
    None = 0,
    Root = 1u << 0
};

struct FReflectedPropertyType
{
    EReflectedPropertyKind Kind;
    // Full UE object path for object, class, struct and enum types. An object
    // or class constraint may also name a class in this catalog.
    const char* TypePath;
    // Array and Set use Element. Map uses Key and Element (its value type).
    // All other kinds leave both pointers null. Type trees must be acyclic.
    const FReflectedPropertyType* Element;
    const FReflectedPropertyType* Key;
};

struct FReflectedPropertyDescriptor
{
    const char* Name;
    const FReflectedPropertyType* Type;
    uint32_t Flags;
    // Optional UTF-8 text in the owning engine property's ImportText format.
    // A null pointer leaves the engine-initialized value in place. The empty
    // string is an explicit default value. Function parameters leave this null.
    const char* DefaultValue;
};

struct FReflectedCall
{
    // Object points to the live receiver, or is null for a static function.
    // Result points to initialized storage for the return value, or is null
    // for void. Arguments hold initialized property-value addresses in
    // declaration order, excluding the return property. Out and reference
    // parameters point to the storage UE expects the caller to observe.
    void* Object;
    void* Result;
    uint32_t ArgumentCount;
    void* const* Arguments;
};

// A handler runs synchronously and borrows the receiver and property-value
// storage only until it returns. It assigns into initialized storage using the
// type in the descriptor. Exceptions, deferred access to call storage, and
// DLL callbacks that outlive the generation are outside the ABI contract.
using FReflectedInvoke = void (*)(const FReflectedCall&);

struct FReflectedFunctionDescriptor
{
    const char* Name;
    uint32_t Flags;
    // In parameter order. A return property, when present, is last and has
    // both Parameter and Return flags. The call separates it from Arguments.
    uint32_t ParameterCount;
    const FReflectedPropertyDescriptor* Parameters;
    // Null for an interface declaration. The implementing class supplies
    // its own handler for the same reflected signature.
    FReflectedInvoke Invoke;
};

struct FReflectedComponentDescriptor
{
    const char* Name;
    const char* ClassPath;
    // Name of a default scene component in this class or an ancestor.
    const char* AttachParent;
    // Optional name of a reflected object property that receives the component.
    const char* PropertyName;
    uint32_t Flags;
    double RelativeX;
    double RelativeY;
    double RelativeZ;
};

struct FReflectedMetadata
{
    const char* Key;
    const char* Value;
};

struct FReflectedTypeDescriptor
{
    const char* Name;
    // A local class name from this catalog or a full UE class object path.
    const char* Parent;
    uint32_t Flags;
    uint32_t PropertyCount;
    const FReflectedPropertyDescriptor* Properties;
    uint32_t FunctionCount;
    const FReflectedFunctionDescriptor* Functions;
    uint32_t ComponentCount;
    const FReflectedComponentDescriptor* Components;
    uint32_t InterfaceCount;
    // Local interface names or full UE interface class object paths.
    const char* const* Interfaces;
    uint32_t MetadataCount = 0;
    const FReflectedMetadata* Metadata = nullptr;
};

// Export with C linkage using the same entry point as earlier versions
// (FGetCatalog). Read Version before interpreting the catalog prefix.
// Both sides use the same target ABI and use only the fields declared here
// across the DLL boundary. Strings are NUL-terminated UTF-8. Catalog storage,
// nested descriptors and handlers remain valid and immutable while loaded.
// A nonzero count requires the corresponding pointer to an array of that size.
struct FCatalogV4
{
    uint32_t Version;
    uint32_t Count;
    const FReflectedTypeDescriptor* Types;
};

static_assert(offsetof(FCatalogV4, Version) == offsetof(FCatalog, Version));
static_assert(offsetof(FCatalogV4, Count) == offsetof(FCatalog, Count));
static_assert(offsetof(FCatalogV4, Types) == offsetof(FCatalog, Types));
}
