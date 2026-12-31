# Author and publish a script Actor

A Win64 script DLL can define cached Actor types using `ClingScriptActorCatalog.h` from the ClingRuntime public include directory. The C++17 helper emits the V3 cache catalog and passes the live Actor to the script's typed evaluator.

```cpp
#include "ClingScriptActorCatalog.h"

using namespace UECling::ScriptCache;

struct Patrol : FActorCatalogDefaults
{
    inline static constexpr char Name[] = "CachedPatrol";
    inline static constexpr std::array Properties{FIntPropertyDescriptor{"PatrolSpeed", 3}};
    inline static constexpr std::array Components{
        FSceneComponentDescriptor{"ScriptRoot", -1, 0.0, 0.0, 0.0},
        FSceneComponentDescriptor{"ScriptSensor", 0, 1.0, 2.0, 3.0}
    };

    static int32_t Evaluate(AActor*, int32_t Input)
    {
        return Input + 3;
    }
};

extern "C" __declspec(dllexport) const FCatalog* UEClingGetScriptCatalog()
{
    return TActorCatalog<Patrol>::Get();
}
```

Place the export in one translation unit. Include additional Actor types in `TActorCatalog`, and keep type and member names stable across cache generations. The root component has parent index `-1`. Each child attaches to an earlier component by its zero-based index.

For a Script Blueprint using the saved-script compiler profile, use this catalog as its source and save the asset. For an externally compiled DLL, publish it with `Tools/PublishScriptCache.ps1` and use `UEClingGetScriptCatalog` as the manifest export. UE validates the catalog, including property and function names inherited from the native Actor, before adopting it.

The helper supports Actor types, integer properties and default scene components. The evaluator borrows its Actor for the duration of a synchronous call.
