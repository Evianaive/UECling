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

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Score")
    float Multiplier = 1.25f;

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

## Native UnrealHeaderTool reflection

The plugin-owned UE 5.9 profile selects the original generator for its simple UObject subset. Richer signatures, specifiers and other base classes use the engine's UHT in a separate process. A custom plan with `win64_ue_modules` can set `typed_headers[0].reflection` to `auto` (default), `uht` or `typed`. The latter retains the original restrictions described at the end of this page.

See [ScriptRich.h](examples/NativeReflection/ScriptRich.h) and [ScriptRich.cpp](examples/NativeReflection/ScriptRich.cpp). Use the pair in an empty project Scripts directory. Add the matching [Widgets](examples/NativeReflection/Widgets) folder to include a subclass with its own reflection header, implementation file and UMG dependency. Never copy generated files into that directory. The service reads declarations from the saved header, writes generated code under the project Saved directory, and reuses it when only a method body changes. Automatic discovery also supports header-only classes and packages containing only reflected structs. See the [script class guide](ScriptClasses.zh-CN.md).

## Configure the script source and module

Use the [Win64 Editor workflow](TypedProfile.md) for a built project. The plugin derives the target environment from UBT and UHT. Include public UE headers using ordinary C++ includes and keep your script files in the project’s Scripts directory.

For maintainers inspecting a legacy [incremental build plan](README.md), the fragment below shows how the authored objects, typed header and generated registration share one link target.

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

This fragment adds to the build plan. The plan provides the Worker, Clang flags, include roots and link libraries for the project's UE build. The Python field can use a project-relative path or an absolute executable path. Use Python 3.11 or newer. Setting this field overrides `UECLING_PYTHON` and the automatic engine and PATH search for file scripts. Keep the authored and cache directories separate.

Use `Scripts/` as a project source directory or choose another directory through the profile. The profile explicitly selects the header and implementations. The asset stores its configured project-relative paths, so its location under `/Game` can be organized independently. `typed_headers[].module` is a project-unique identifier. It defines the `/Script/<Module>` package and should stay stable once classes are referenced. For example, `UScoreCounter` and `UScoreRules` in the same header register as `/Script/UEClingScore.ScoreCounter` and `/Script/UEClingScore.ScoreRules`. Moving a source file requires updating the source paths while keeping the module identifier and reflected class names.

## Edit from the Content Browser

Create a **UECling Typed Script** asset under **Miscellaneous** in the Content Browser. Open it to see a discovered header and its implementations. In an empty project, choose **Create UObject Draft** or **Create Actor Draft** to preview a working class and its implementation. **Save and Build** writes both files and queues one build. The asset remains available while a build is pending or has failed. Clicking a diagnostic takes you to the relevant source. If a file changes externally, a clean tab refreshes and a modified tab shows a conflict. Copy edits you want to keep before choosing **Reload This File**.

## Edit from an external IDE

Open **Tools → UECling → Open Script Workspace**. With clangd installed, VS Code reads the compilation database emitted by the first successful build. Accepting an include completion writes a normal `#include`. The project configures the directories to watch with `source_roots`. You can set `watch` to `false` and use **Build Scripts** to build on demand.

After the class is active, find it in the Content Browser under the project's **C++ Classes → Script Classes** folder or search for its name. Double-click the class to open the authored header at its declaration in the selected source editor. Enable **Show C++ Classes** if the class tree is hidden.

**Script Build Status** shows the active classes, active and candidate generations, rebuilt actions and loaded Blueprint assets that use the active classes. A failed compile leaves the active generation in use. **Open First Script Diagnostic** opens the reported file and line, and **Open Script Build Log** opens the complete output.

For live iteration, define reflected methods out of line in `.cpp`. A compatible function-body edit updates reflected calls on existing objects, including Blueprint instances. In a single-class module, you can also change the header initializer of a reflected `int32` that uses a signed decimal literal. New objects and loaded values that still match their inherited defaults receive the new value. Existing values that differ from their archetype keep their overrides. Already compiled direct C++ calls keep their original machine code.

For example, a script DLL with one reflected class and one authored `.cpp` can append a public reflected `int32` with a decimal default after the existing reflected fields. Keep the existing declarations, build inputs, and native base compatible. This path supports classes whose instance fields are reflected and whose loaded descendants are Blueprint classes. UE reinstantiates the class and migrates reflected references when the Editor is idle.

For changes such as two simultaneous class layout edits, check **Script Build Status**. The status `migration_required` means the new types have registered in a transient session package. Use `ClingFileScripts::FindLatestClass` and `FindLatestStruct` with the original paths on the game thread. Existing assets keep the previous types. Never persist a session path or reinterpret an old instance as a new layout. Script DLLs must avoid creating UObjects or starting persistent work in C++ static initializers.

## Compile a typed script DLL manually

Run `GenerateTypedReflection.py` with `--worker`, `--arguments`, `--header`, `--module` and `--output`. `--arguments` points to a JSON array of individual Clang driver flags for the target profile. Include the UE header search paths and defines needed by the original header. Use a separate output directory and keep the `.generated.h` include last in the original header.

The generator bootstraps the header's macro slots and runs the script compiler Worker in Clang AST discovery mode. It validates the annotated classes and their members against the AST, then emits the actual `.generated.h` and `.generated.cpp`. Compile the registration source along with each authored implementation and consumer translation unit using the ordinary Worker. Add the generated directory to their include paths and link their objects against the matching UE import libraries.

On load, the generated startup registrars enter the class and package in UE's compiled-in registry. Use a loaded module with UE's normal registration processing, or an explicit host registration probe on the game thread. The DLL must stay loaded for the lifetime of its native classes. This prototype uses a cold load. The V4 dynamic script-cache publisher has its own admission and retirement contract.

### Original typed generator limits

The original typed generator accepts multiple public `UObject`-derived C++ classes in its typed header. Each parent must be a loaded native UE class with a C++ declaration and an accessible `FObjectInitializer` constructor. Include the parent's header and link the matching import library. Blueprint classes can derive from the script classes. The generator supports public reflected `int32` and `float` fields and non-static, non-virtual `int32` methods with zero or one named `int32` parameter. The supported marks cover `BlueprintType`, `Blueprintable`, `BlueprintCallable`, `BlueprintPure`, `EditAnywhere`, `BlueprintReadOnly`, `BlueprintReadWrite` and field or method `Category`. Declaration discovery reports unsupported reflected inputs with source locations.

Float fields use `FFloatProperty` and retain their values across compatible method-body updates. The original typed generator's live default-value and additive layout protocols cover integer fields only. For other layout changes, use the latest reflection query and check whether the active class migrated.
