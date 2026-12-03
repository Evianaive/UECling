# UECling Win64 script compiler

The ordinary asset-save path invokes `UEClingScriptCompiler --compile <response> [...] --link <response>`. For builds with explicitly partitioned headers, run `python Tools/ScriptCompiler/BuildIncremental.py D:/Path/To/BuildPlan.json` with Python 3.12 or newer and a worker built from this directory.

Build the worker with matching Win64 LLVM, Clang and LLD CMake packages and the paired `CPPINTEROP_ARTIFACT_ROOT`. Copy the resulting `UEClingScriptCompiler.exe` and its paired `clangCppInterOp.dll` together.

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

## Standalone Notebook cells

On a Win64 Editor project, enable **Standalone Worker** on a Notebook cell and select **Build and Run**. The cell is a complete C++ translation unit. Its DLL must export a synchronous `extern "C" int UEClingNotebookRun()` entry point. The Notebook calls it on the game thread and shows the return value and the build log. The DLL is unloaded when the call returns, so the entry point must release its objects and callbacks before returning.

Create `Config/UEClingNotebookWorker.json`. Set `engine_changelist` to the current UE build, `python` to the absolute path of Python 3.12 or newer, and `plan` to the project-relative or absolute build plan path.

```json
{
  "version": 1,
  "engine_changelist": 60738873,
  "python": "C:/Python312/python.exe",
  "plan": "Config/NotebookWorkerPlan.json"
}
```

A minimal `Config/NotebookWorkerPlan.json` for a plugin installed in the project's `Plugins/UECling` directory is:

```json
{
  "version": 1,
  "directory": "..",
  "worker": "Plugins/UECling/Source/ThirdParty/ClingLibrary/LLVM/bin/UEClingScriptCompiler.exe",
  "objects": [
    {
      "id": "notebook_cell",
      "arguments": ["--target=x86_64-pc-windows-msvc", "-std=c++17", "-g", "-gcodeview"]
    }
  ],
  "links": [
    { "id": "notebook", "objects": ["notebook_cell"], "arguments": ["/NOENTRY"] }
  ]
}
```

Use the path to the installed Worker executable. An in-tree build can put it under `bin/RelWithDebInfo` instead of `bin`.

```cpp
extern "C" __declspec(dllexport) int UEClingNotebookRun()
{
    return 42;
}
```

The Notebook supplies an immutable source snapshot for `notebook_cell` and gives each cell its own object and link entries under `Saved/UECling/NotebookWorker/Cache`. Add the plan's engine and project PCH layers, explicit import libraries, and optional shared objects for cells which use them. The shared layers and objects are reused across cells. Re-running a cell reuses valid outputs and still invokes the entry point. A failed build leaves the previous DLL on disk and shows the error without invoking that DLL.

Standalone cells run individually. Ordinary **Run To Here** skips them and continues to use the Notebook's live interpreter for the remaining cells.

### Warm Worker and on-disk checkpoints

To use the warm path, set `"notebook_warm": true` in the standalone build plan and set the `notebook_cell` object's `pch` field to its final PCH layer. For the engine/project example above, use `"pch": "project"` and keep that layer's compiler flags compatible with the cell's flags.

The build driver keeps one compatible Win64 compiler parent ready per Editor. It prepares the parent from the cached incremental PCH chain. Each eligible edited cell compiles in a separate clone, and the regular linker combines that object's COFF with the plan's cached objects. Notebook output identifies when a parent is prepared and when a clone produced an object. Consecutive edits reuse the parent until a toolchain, compiler option or PCH change requires a new generation.

After reopening the Editor, the next edit prepares a new parent from the same verified PCH files and reuses the cached common COFF objects. Cells that read additional files, need global initialization, or encounter a clone error use the full translation-unit compiler. The same fallback supports machines where self-cloning is unavailable. Ordinary Notebook cells continue to hold their native state in the live Editor session.
