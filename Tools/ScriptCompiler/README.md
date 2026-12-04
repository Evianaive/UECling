# UECling Win64 script compiler

The ordinary asset-save path invokes `UEClingScriptCompiler --compile <response> [...] --link <response>`. For builds with explicitly partitioned headers, run `python Tools/ScriptCompiler/BuildIncremental.py D:/Path/To/BuildPlan.json` with Python 3.12 or newer and a worker built from this directory.

See [the V4 reflection catalog](AuthoringReflectionCatalog.md) to publish a script DLL with reflected UObject classes, typed functions, interfaces and components. See [the V3 Actor catalog](AuthoringActorCatalog.md) for the fixed Actor and component descriptor.

See [typed C++ script classes](AuthoringTypedScript.md) for the UE 5.9 prototype that compiles the original class and generates native UE registration through the Worker.

The plan supplies the same Win64 target flags for all layers in a chain. Use separate directories for engine, shared template and project headers so that their include search paths can be scoped independently.

```json
{
  "version": 1,
  "directory": ".",
  "worker": "Toolchain/UEClingScriptCompiler.exe",
  "cache": "Saved/UECling/IncrementalBuild",
  "pch_layers": [
    {
      "id": "engine",
      "source": "Include/Engine/SharedEngine.h",
      "arguments": ["-std=c++20", "--target=x86_64-pc-windows-msvc", "-fpch-instantiate-templates"],
      "include_dirs": ["Include/Engine", "D:/UE/Engine/Source/Runtime/Core/Public"],
      "system_include_dirs": ["Toolchain/ClangResource/include", "Toolchain/MSVC/include", "Toolchain/SDK/include"]
    },
    {
      "id": "project",
      "parent": "engine",
      "source": "Include/Project/Project.h",
      "arguments": ["-std=c++20", "--target=x86_64-pc-windows-msvc", "-fpch-instantiate-templates"],
      "include_dirs": ["Include/Project", "Generated/Project", "Include/Engine", "D:/UE/Engine/Source/Runtime/Core/Public"],
      "system_include_dirs": ["Toolchain/ClangResource/include", "Toolchain/MSVC/include", "Toolchain/SDK/include"]
    }
  ]
}
```

Paths are relative to `directory`, which is relative to the plan. The worker expects its matching `clangCppInterOp.dll` beside it. List layers in dependency order. Additional `inputs` files can be specified for the whole plan or any layer to track generated defines and other fixed toolchain inputs. Use `include_dirs` and `system_include_dirs` for all include search roots, including roots used by quoted relative includes, so adding or removing a header invalidates the correct layer. Supply other Clang flags as individual `arguments`. Use deterministic flags and avoid implicit configuration, nested response files and inputs that vary during a build.

Each run hashes the worker, compiler DLL, explicit inputs, the preceding PCH, Clang's actual dependencies and the cached artifact. The driver tracks entries in the declared search directories to detect additions, removals, and renamed headers. Header contents are checked independently of timestamps. Keep mutable project-only inputs out of the engine layer search paths to retain engine reuse.

## Compile and link multiple translation units

To use the same plan for COFF generation, add `objects` and `links` entries. Each object uses the same argument and include fields as a PCH layer. Set its optional `pch` field to the layer compatible with that object.

```json
{
  "objects": [
    {
      "id": "gameplay",
      "source": "Scripts/Gameplay.cpp",
      "pch": "project",
      "arguments": ["-std=c++20", "--target=x86_64-pc-windows-msvc"],
      "include_dirs": ["Include/Project", "Generated/Project", "Include/Engine"],
      "system_include_dirs": ["Toolchain/ClangResource/include", "Toolchain/MSVC/include", "Toolchain/SDK/include"]
    },
    {
      "id": "catalog",
      "source": "Scripts/Catalog.cpp",
      "arguments": ["-std=c++20", "--target=x86_64-pc-windows-msvc"]
    }
  ],
  "links": [
    {
      "id": "Scripts",
      "objects": ["gameplay", "catalog"],
      "libraries": ["Libraries/UnrealEditor-Core.lib", "Libraries/libcmt.lib", "Libraries/kernel32.lib"],
      "arguments": ["/OPT:REF", "/OPT:NOICF"]
    }
  ]
}
```

The linker uses the given object and library order. Specify every required static or import library, including CRT and Windows SDK libraries, with its concrete path. Use `inputs` to track files referenced by linker options, such as a module definition file. Omitting a required library produces an ordinary linker error. Adding or changing the contents of an input rebuilds its dependent actions. An already cached COFF object can be reused with multiple link targets.

The driver returns paths without publishing the DLL to UE. Builds using the same cache are serialized with a process-held file lock. On success stdout contains JSON with absolute layer, object, DLL and PDB paths. Logs and response files are kept with each artifact. Failed actions leave the preceding cache entry in place. Artifacts are written under generation directories to keep parent paths stable. Clear the cache only when no build or consumer is using it.

## Query build dependencies

After a successful build, the driver saves that plan's dependency graph in its cache. The graph records each compilation and link action's inputs and outputs, and indexes which actions consume each file. Compilation inputs include the files Clang reported through direct and transitive includes, plus PCH and explicit build inputs. Reused actions contribute their cached inputs. A failed build leaves the plan's preceding graph available.

```powershell
python Tools/ScriptCompiler/BuildIncremental.py D:/Path/To/BuildPlan.json --dependencies
python Tools/ScriptCompiler/BuildIncremental.py D:/Path/To/BuildPlan.json --affected Include/Project/Base.h
```

Both queries read the saved graph without launching the compiler. `--affected` accepts absolute paths or paths relative to the build directory and can be repeated. It lists affected actions and one input path leading to each action, following generated PCH and object files through linking. The query describes the last successful build's relationships. Run the build plan to discover new dependencies and check include search changes, such as adding a shadowing header. Symbol references and Blueprint assets are outside this graph.
