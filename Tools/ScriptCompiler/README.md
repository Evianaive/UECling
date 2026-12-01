# UECling Win64 script compiler

The ordinary asset-save path invokes `UEClingScriptCompiler --compile <response> [...] --link <response>`. For builds with explicitly partitioned headers, run `python Tools/ScriptCompiler/BuildIncremental.py D:/Path/To/BuildPlan.json` with Python 3.12 or newer and a worker built from this directory.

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

Builds using the same cache are serialized with a process-held file lock. Stdout contains a JSON map of absolute PCH paths. Logs and the Clang dependency and response files are kept with each artifact. Failed actions leave the preceding cache entry in place. Artifacts are written under generation directories to keep parent paths stable. Clear the cache only when no build or consumer is using it.
