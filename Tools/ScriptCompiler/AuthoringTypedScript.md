# Author a typed C++ script class

The UE 5.9 Win64 prototype compiles the original C++ class and the generated registration in the same script DLL. UE constructs the compiled C++ object. The registered `FProperty` stores the offset of its actual C++ member.

```cpp
#pragma once

#include "UObject/Object.h"
#include "UObject/UObjectGlobals.h"
#include "ScoreCounter.generated.h"

UCLASS(BlueprintType, Blueprintable)
class UScoreCounter : public UObject
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Score")
    int32 Score = 17;

    UFUNCTION(BlueprintCallable, Category = "Score")
    int32 AddToScore(int32 Input) { return Score + Input; }
};
```

Another C++ script in the same DLL can use the ordinary header, template and member syntax once the class is registered.

```cpp
#include "ScoreCounter.h"

int32 ReadScoreWithBonus(UObject* Outer)
{
    UScoreCounter* Counter = NewObject<UScoreCounter>(Outer);
    Counter->Score = 20;
    return Counter->AddToScore(5);
}
```

## Save a typed script from an external IDE

Create `Config/UEClingTypedScripts.json` once for the project. Start with the [incremental build plan](README.md) and set `directory` to `..`. List each authored `.cpp` in `objects`, then add one `typed_headers` entry. Its `id` names the generated registration object. Put both the authored objects and the registration object in a single `links` entry.

```json
{
  "directory": "..",
  "source_roots": ["Scripts"],
  "python": "D:/Tools/Python313/python.exe",
  "typed_headers": [
    {
      "id": "score_registration",
      "header": "Scripts/ScoreCounter.h",
      "module": "UEClingScore",
      "objects": ["score"]
    }
  ]
}
```

This fragment adds to the build plan. The plan provides the Worker, Clang flags, include roots and link libraries for the project's UE build. The Python field can use a project-relative path or an absolute executable path. Set it to Python 3.12 or newer if the first Python on `PATH` is older. Keep the authored and cache directories separate.

Open **Tools → UECling → Open Script Workspace**. With clangd installed, VS Code reads the compilation database emitted by the first successful build. Accepting an include completion writes a normal `#include`. The project configures the directories to watch with `source_roots`. You can set `watch` to `false` and use **Build Scripts** to build on demand.

After the class is active, find it in the Content Browser under the project's **C++ Classes → Script Classes** folder or search for its name. Double-click the class to open the authored header at its declaration in the selected source editor. Enable **Show C++ Classes** if the class tree is hidden.

**Script Build Status** shows the active class, active and candidate generations, rebuilt actions and loaded Blueprint assets that use the active class. A failed compile leaves the active generation in use. **Open First Script Diagnostic** opens the reported file and line, and **Open Script Build Log** opens the complete output.

For live iteration, define reflected methods out of line in `.cpp`. A compatible function-body edit updates reflected calls on existing objects, including Blueprint instances. For a reflected `int32` initialized by a signed decimal literal, you can also change the literal in the header. New objects and loaded values that still match their inherited defaults receive the new value. Existing values that differ from their archetype keep their overrides. Already compiled direct C++ calls keep their original machine code. Other changes to declarations or build inputs require restarting the Editor. Script DLLs must avoid running UObject creation or other persistent work from C++ static initializers. The current managed profile supports one direct `UObject` subclass and one DLL.

## Compile a typed script DLL manually

Run `GenerateTypedReflection.py` with `--worker`, `--arguments`, `--header`, `--module` and `--output`. `--arguments` points to a JSON array of individual Clang driver flags for the target profile. Include the UE header search paths and defines needed by the original header. Use a separate output directory and keep the `.generated.h` include last in the original header.

The generator bootstraps the header's macro slots and runs the script compiler Worker in Clang AST discovery mode. It validates the selected class and annotated members against that AST, then emits the actual `.generated.h` and `.generated.cpp`. Compile the registration source along with each authored implementation and consumer translation unit using the ordinary Worker. Add the generated directory to their include paths and link their objects against the matching UE import libraries.

On load, the generated startup registrars enter the class and package in UE's compiled-in registry. Use a loaded module with UE's normal registration processing, or an explicit host registration probe on the game thread. The DLL must stay loaded for the lifetime of its native classes. This prototype uses a cold load. The V4 dynamic script-cache publisher has its own admission and retirement contract.

The current generator accepts one public, direct `UObject` subclass per generated module, using the generated default constructor. It supports public reflected `int32` fields and non-static, non-virtual `int32` methods with zero or one named `int32` parameter. The supported marks cover `BlueprintType`, `Blueprintable`, `BlueprintCallable`, `BlueprintPure`, `EditAnywhere`, `BlueprintReadOnly`, `BlueprintReadWrite` and field or method `Category`. Declaration discovery reports unsupported reflected inputs with source locations.
