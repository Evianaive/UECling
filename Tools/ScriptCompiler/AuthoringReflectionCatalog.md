# Author reflected UECling script classes

A Win64 script DLL can export a V4 class catalog from `ClingScriptReflectionAbi.h`. The catalog describes UE types. The DLL implements behavior in synchronous C++ functions and borrows the live UObject and linked property storage for each call.

The Editor registers script classes under `/Script/UEClingCachedScripts`. A class named `BudgetTracker` has the UE object path `/Script/UEClingCachedScripts.BudgetTracker`. A parent, field constraint, or implemented interface can name another class in the generation, including a class declared later in the catalog. An external class uses its full UE object path. A Blueprint parent path points to its generated class export ending in `_C`.

## C++ type identity

`BudgetTracker` is a name in the runtime reflection registry. V4 creates its `UBlueprintGeneratedClass` and links its instance fields as `FProperty` objects. From C++, resolve its `UClass*` and pass it to `NewObject<UObject>(Outer, Class)`, or to `SpawnActor<AActor>()` for an Actor-derived class. A caller can also use a known native base as the template parameter.

`NewObject<UBudgetTracker>(Outer)`, `UBudgetTracker::StaticClass()`, and direct C++ member access require a complete C++ class declaration and matching UE registration. This catalog supplies runtime reflection only. For a typed C++ implementation, the C++ compiler's object layout, the UE constructor, and the reflected field offsets must all describe the same object.

## A class and a reflected function

```cpp
#include "ClingScriptReflectionAbi.h"

namespace
{
using namespace UECling::ScriptCache;

constexpr FReflectedPropertyType Int32{EReflectedPropertyKind::Int32, nullptr, nullptr, nullptr};
constexpr uint32_t Parm = static_cast<uint32_t>(EReflectedPropertyFlags::Parameter);
constexpr uint32_t Return = static_cast<uint32_t>(EReflectedPropertyFlags::Return);

void AddBudget(const FReflectedCall& Call)
{
    const int32_t Input = *static_cast<const int32_t*>(Call.Arguments[0]);
    *static_cast<int32_t*>(Call.Result) = Input + 7;
}

constexpr FReflectedPropertyDescriptor Parameters[]{
    {"Input", &Int32, Parm, nullptr},
    {"ReturnValue", &Int32, Parm | Return, nullptr}
};
constexpr FReflectedFunctionDescriptor Functions[]{
    {"AddBudget", static_cast<uint32_t>(EReflectedFunctionFlags::Callable), 2, Parameters, &AddBudget}
};
constexpr FReflectedPropertyDescriptor Properties[]{
    {"InitialAmount", &Int32, static_cast<uint32_t>(EReflectedPropertyFlags::Editable), "10"}
};
constexpr FReflectedTypeDescriptor Classes[]{
    {"BudgetTracker", "/Script/CoreUObject.Object",
        static_cast<uint32_t>(EReflectedClassFlags::BlueprintType) |
        static_cast<uint32_t>(EReflectedClassFlags::Blueprintable),
        1, Properties, 1, Functions, 0, nullptr, 0, nullptr}
};
constexpr FCatalogV4 Catalog{CatalogWithReflectionVersion, 1, Classes};
}

extern "C" __declspec(dllexport) const UECling::ScriptCache::FCatalog* UEClingGetScriptCatalog()
{
    return reinterpret_cast<const UECling::ScriptCache::FCatalog*>(&Catalog);
}
```

Use the actual UE property type when reading non-primitive arguments. For instance, a reflected name uses `FName`, an Unreal array uses `TArray`, and an interface value uses `FScriptInterface`. Out and mutable reference entries use the `Out` flag. Set `Reference` as well for an in/out reference. A return entry comes last. The host passes its address separately in `Result`.

Declare a reflected interface with the `Interface` class flag and a parent of `/Script/CoreUObject.Interface` or another reflected interface. Its Blueprint event entries have null handlers. The implementing class lists that interface and supplies matching entries with `Override`. Native C++ interface vtables still belong to native C++ classes. The script implementation is dispatched through reflection as with a Blueprint implementation.

UE owns the storage of linked member fields, default initialization, reference collection and serialization. Use a strong, weak or soft object descriptor to express the intended ownership. A default actor component can bind to an object property of a compatible type. List attachment parents before their children in each class. Component declarations can attach to earlier inherited components or named native default subobjects.

## Publish and edit

Compile and link the DLL with the pinned Win64 worker. Use `PublishScriptCache.ps1` with the project, engine `Build.version`, generation ID and DLL. Mark a generation `-RetireOnIdle` when all of its script entry points finish synchronously and no callback, borrowed pointer or native state can remain in use after their return.

Use `-StageOnly` to prepare a replacement for a running Editor. Run `UECling.ScriptCache.Adopt <generation>` for a body-only update. The host retains class, function and CDO identities, checks the linked signature and dependencies, then replaces the bindings. Failed candidates leave the current bindings callable.

For a changed layout, start the Editor with `-UEClingExperimentalScriptReinstance` and use `UECling.ScriptCache.Reinstance <generation>`. The Editor prepares linked replacements, computes affected class dependencies, migrates objects through the UE reinstancer and checks the published class and CDO paths before writing the startup index. Run structural operations in the normal Editor outside PIE, an Editor transaction, package load/save, GC or another reload. The legacy no-argument form reads the published index.

For changes to an imported Blueprint's reflected layout or CDO identity, pass the currently installed generation to the same command. The dependency stamp compares that evidence with what was loaded when the script class was linked. Direct in-place edits to the same imported CDO fall outside this check. Live structural updates require the same class names and native bases, and a Blueprint between a changed script class and a further script subclass requires restarting with the newly published catalog.

See [the script compiler README](README.md) for worker inputs and [the V3 Actor catalog](AuthoringActorCatalog.md) for the older fixed descriptor.
