# UECling Win64 script compiler

See [自动生成 Clang 头模块图](HeaderModuleGraph.zh-CN.md) for the dependency analyzer, background Script Blueprint imports and opt-in native Editor graph modes.

Script Blueprint methods and external Notebook sessions on the default profile can request native Editor PCMs without an authored script package. Build the Win64 Development Editor target first. A compatible, adopted file environment takes priority. Otherwise the first request prepares an Editor surface and the next Editor process validates it from disk. The automatic TypedScript service shares the project's native map and PCM store for identical inputs. See [the environment indicators and fallback options](ScriptBlueprint.zh-CN.md).

The optional [method compiler](MethodIncremental/README.md) builds one class-scoped baseline and can emit only the changed methods in later requests. Use `--project` for a verified native Editor environment or `--flags` for an existing read-only file profile. The managed file service accepts one explicit `UECLING_METHOD_SOURCE` path. An eligible build links the base image once and keeps a complete code-only delta for edits and restart. The host owns publication and retirement. See [缓存分层与适用范围](CacheLayers.zh-CN.md) for the independent Script Blueprint dispatch path.

In an inline Script Blueprint, choose **Compile Timeline** next to **Compile C++** to follow this asset. Drag the tab below the source to watch a build while editing. To inspect all builds, clear **This script only** or open **Tools** in the main Level Editor and choose **Compile Timeline** in the **UECling** section. See [编译时间线](CompileTimeline.zh-CN.md) for timing conventions and the on-disk format.

The automatic Win64 Editor workflow supports header-only USTRUCTs. It reports successful type registration separately from migration of existing objects. See [accessing the latest types](TypedProfile.md#scope-and-maintenance) and [the Chinese authoring guide](ScriptClasses.zh-CN.md#取得刚编译的类和结构体) for the lookup API, lifetime rules and session-only paths.

For C++ script assets start with [the Editor workflow](TypedProfile.md) and [an example](AuthoringTypedScript.md). The Win64 Editor discovers the sources and native dependencies, owns a serialized build service and adopts compatible script DLLs. A project with a built target needs no handwritten script build manifest.

Build the tools with matching Win64 LLVM, Clang and LLD 22.1.1 packages and the paired `CPPINTEROP_ARTIFACT_ROOT`. For Clang 22.1.1, apply the [failed-input cleanup fix](patches/llvm22-using-directive-cleanup.patch) and the [Microsoft inheritance fix](patches/llvm22-ms-inheritance-redecl.patch) at the LLVM source root. Rebuild clangSema and clangInterpreter. Link CppInterOp and all three compiler executables against those libraries. The interop DLL also runs the standalone compile path. Updating the script executable alone leaves that path unchanged. Keep the import library, headers, Clang resource directory and adjacent CppInterOp DLL from the matching SDK. The script compiler, clone worker and optional in-memory linker belong to one build.

## UE allocation on Win64

After updating the plugin and its SDK, rebuild the project's Win64 Development Editor target with the Editor closed. UBT emits UE's allocation operators in `ClingLoadModule`. The plugin exports the 24 x64 replacements for scalar, array, sized, aligned and `nothrow` operations. File scripts and Notebook DLLs put the module's import library before CRT archives. The Editor checks the loaded exports and the DLL link paths check the import library. If the library or an overload is missing, rebuild the plugin before loading scripts.

The experimental `-UEClingExperimentalMemoryLink` path requires `UEClingMemoryLink.dll` reporting `UEClingMemoryLinkVersion() >= 3`. The V2 entry point binds UE allocation operators in ORC before resolving symbols from previous cells or the process. V1 remains available for standalone tools. Both reserve one contiguous block per object and check the loaded section span against the AMD64 REL32 limit before publishing a cell. Normal DLL linking does not load the experimental linker. The standalone build driver keeps its original CRT policy for plans without an Editor allocator or a UBT target containing `ClingLoadModule`.

Match each ownership convention. Pair `new[]` with `delete[]`, keep custom allocation and destruction routines together, and let UE manage `UObject` lifetimes. The replacement operators do not redirect `malloc`, third-party allocators or class-specific operators. Avoid passing STL containers or owning callbacks across incompatible runtimes or script generations.

For the native regression tests, set `UECLING_TEST_WORKER`, `UECLING_TEST_CLONE_WORKER` and `UECLING_TEST_MEMORY_LINK` to the three matching tool binaries. Run `python -m unittest discover -s Tools/ScriptCompiler/tests` from the plugin root.

The UE 5.9 Script Assets preview's file clone worker also supports the include trace and PCM companion tests. Set `UECLING_TEST_TRACE_WORKER` and `UECLING_TEST_PCM_WORKER` to the same executable as `UECLING_TEST_CLONE_WORKER` to run those two cases.

For first-use Editor automation, use a separate disposable C++ project per scenario. Run with `-Unattended -NullRHI -NoSound` and `-ExecCmds="Automation RunTests <test>"`. Start without a `Scripts` directory, a manual script profile or a previous script cache. These opt-in tests write files or change the console session.

| Test | Extra command line | Check |
| --- | --- | --- |
| `UECling.FileScripts.FirstUse` | `-ClingFirstUse -ClingLooseFilesFirst` | Creating files outside the Editor triggers a build only after the first reflected header arrives. |
| `UECling.TypedScriptAssets.Starter` | `-UEClingTestStarter -UEClingTestColdModules -UEClingTestSaveDuringPcm` | A save during module preparation supersedes the first request. The same instance returns 17 and then 42. |
| `UECling.Integration.ConsoleIncludes` | `-UEClingTestConsole -UEClingTestConsoleCancel` | The Editor keeps ticking while queued commands compile. Check the log for the UMG result 42 and the Slate offset. Reset must prevent both pending commands from executing. |

For Win64 UE module plans, the driver checks explicit `WITH_LIVE_CODING` flags when the target's CoreUObject `Definitions.h` is available. This macro changes the offset of `UFunction::Func`. If the installed engine was built with `WITH_LIVE_CODING=1`, remove `-NoLiveCoding` from the UBT build command. Live Coding can stay disabled at runtime.

## Standalone build plans

The lower-level API also supports `UEClingScriptCompiler --compile <response> [...] --link <response>`. To test explicitly partitioned headers, run `python Tools/ScriptCompiler/BuildIncremental.py D:/Path/To/BuildPlan.json` with Python 3.11 or newer and a worker built from this directory.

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

## Optional Win64 release CRT and Clang header modules

The following settings are independent and opt-in. Existing version 1 plans keep their prior behavior.

To use the dynamic release CRT throughout a plan, set the top-level `win64_dynamic_crt` field and remove explicit CRT libraries and flags from the individual build actions. The directories must match the active toolchain.

```json
{
  "win64_dynamic_crt": {
    "vc_lib_dir": "D:/Toolchain/VC/lib/x64",
    "ucrt_lib_dir": "D:/Toolchain/SDK/Lib/10.0.22621.0/ucrt/x64"
  }
}
```

This adds `-fms-runtime-lib=dll` to all PCH and object compilations and adds `msvcprt.lib`, `msvcrt.lib`, `vcruntime.lib` and `ucrt.lib` to each link. Keep Windows and UE import libraries in the plan. Check the OBJ runtime directives and final DLL imports when switching profiles. Keep STL allocations and their destructors in the same DLL unless the boundary has been verified separately.

To derive a candidate module map, start with the target's UBT JsonExport file. Collect Clang `-H -fshow-skipped-includes` output from successful textual compilations of representative translation units with absolute include directories, the intended runtime and no PCH or modules. Use separate traces for different include orders and individual module consumers.

```powershell
python Tools/ScriptCompiler/GenerateHeaderModules.py --ubt ModuleBuildInfos.json --modules Core CoreUObject SlateCore --traces ab.log ba.log object.log --output Generated/module.modulemap
```

Generated maps include byte sizes by default, allowing Clang to defer header lookups. Regenerate the map when a listed header changes. Use `--no-header-sizes` for plain declarations and `--header-sizes` to explicitly enable the hints. Automatic file scripts have a [live Editor setting](TypedProfile.md#module-header-lookup).

Selecting `CoreUObject` automatically adds the engine's `UObject/GeneratedCppIncludes.h` entry. Regenerate old maps to pick up this default. It covers the `UStruct` declaration in `TextProperty.h` alongside the definition in `Class.h`. With a partial map, MS ABI name mangling for `&UStruct::SuperStruct` can otherwise see a later declaration without its inheritance attribute and crash. Keep `--with-ue-reflection` to require CoreUObject explicitly. Use `--without-ue-reflection` only to compare trace-derived maps. Check additional declarations introduced by your own headers separately.

On Win64 Development Editor targets, the generator checks the target Core import library for the `Windows::GetCurrentThreadId` wrapper. UE 5.9 builds all the MinimalWindowsApi wrappers under the same compiler guard. When the library lacks the wrapper, `UECore` starts with `Preambles/MsvcCoreWindows.h` and owns both public spellings of the header. This keeps Clang enabled for Core types and imports the Win32 functions directly. Keep the SDK's `kernel32.lib` on the link line. If Core provides the wrappers, the generator preserves UE's Clang declarations. Missing or unrecognized import libraries do not enable the workaround.

Automatic maps include the compatibility header in their cache inputs. Restart the Editor after updating these tools so the next file build can prepare a fresh module context. The per-object `ue_modules` report records `windows_api` as `win32` or `core` when a Core PCM is selected. Regenerate manually maintained maps when changing the Core toolchain. A previously serialized PCM already contains the linkage of the declarations.

Use the same generated map for the authored and registration objects. Keep the script's `.generated.h` and `.generated.cpp` outside the PCM. A body-only edit can then reuse the registration object. Regenerate reflection code on declaration changes and let the build driver check the registration dependencies before reuse.

The generator selects public headers at observed module boundaries and derives `use` edges from the selected modules' public UBT dependencies. The probe's `module.owners.json` lists entries and exclusions. The generator leaves stateful wrappers, implementation includes and header-unit exclusions as textual inputs. This is sample coverage. Review the exclusions, compile the generated map and verify the import graph. Regenerate after changes to target settings, public dependencies or relevant include patterns.

On Win64 Editor the automatic map can put `PropertyEditorModule.h` and `PropertyCustomizationHelpers.h` in two explicit submodules of one `UEPropertyEditor` PCM. The probe must see an earlier BaseToolkit include, its WidgetRegistration → IDetailsView dependency, the required Engine imports and no incoming dependency from the existing PCM graph. Each include retains its own visibility. `IDetailsView.h` stays on its original include path. Other contexts keep the previous compatibility rules. Ship `ModuleHeaders/PropertyEditorAPI.h` and `ModuleHeaders/PropertyEditorHelpers.h` with the driver. Explicit profiles can set `win64_ue_modules.property_editor_submodules` to `false` to revert to the previous rules.

Automatic probes store their generated map under `ue-maps/<sha256>/module.modulemap` in the build cache. A new UBT/UHT export still triggers discovery. Identical map bytes keep their path and timestamp, so a metadata-only change can reuse the previous PCM, OBJ and DLL. Compiler flags, ordered search roots, directory inventories, actual header inputs and module files are still checked. An explicit `header_module_map` keeps its original path because relative headers depend on that directory.

Set `"header_module_map": "Generated/module.modulemap"` on each participating object. Keep its usual `include_dirs`, `system_include_dirs`, flags and source. Use standalone objects without a PCH or manual module flags. Put the cache outside include roots and use a separate cache per machine and target. The Worker builds missing PCMs on demand. The driver inspects new PCM input lists with `-module-file-info`, retains textual dependencies and verifies content before reusing a generation. A native input change can rotate the whole group. Ordinary script headers stay on the object dependency path unless they are actually compiled into a PCM.

### Reusing a Win64 file compiler

Standalone file plans use one-shot Workers by default. To reuse a native preamble for selected PCM objects, add the following top-level field and use the clone worker from your own build. The automatic Editor profile already selects eligible implementations.

The managed Win64 Editor uses `--main-file-v1` for typed scripts. The parent resolves the installed MSVC target and Clang options once per compatible set of flags. Every child opens the real CPP as its main file with a fresh frontend. This matters for `__BASE_FILE__`, `__INCLUDE_LEVEL__`, diagnostics and debug line tables. An older companion that rejects this mode falls back to ordinary file compilation. Install the matching `UEClingFileCompileCloneWorker.exe` with the Python drivers.

The file Worker has inline shared buffers for 8 MiB of OBJ data and 1 MiB of dependencies. Each result that exceeds its own buffer goes to a new `.part` file in the private job directory during the same compile. The parent checks the child status and staged length before exposing the file. Only its final successful eight-field `clone-result` allows the driver to validate the OBJ and dependencies. A failed transfer keeps the ordinary compiler fallback. The optional `clone-transfer` report gives both actual sizes and limits in bytes, identifies `obj`, `deps` or `both`, and records whether staging succeeded. The child time includes any staging writes. Older Workers still have the hard limits and can return code 22 without sizes.

The Editor can run one package registration and up to three other translation units concurrently. An object cache hit consumes no compiler slot. A changed header gives its registration unit and matching implementation an earlier place in the queue. Every file still goes through dependency and object validation. Parallel clones require verified, explicit read-only PCMs. Missing modules go through an ordinary compiler under the cache lock. Each submitted clone is drained even if a sibling fails.

With automatic header modules and multiple reflected headers, the Editor compiles the package entry and each header's deferred UHT registrar separately. The entry checks the original per-file tables and installs the files in declaration order. The build still links one DLL. Each object has its own dependencies and can share the package's native header map when the compiler arguments agree and the map probe covers all its native headers. A header change can also invalidate any other file that consumed it. Single-header and hand-authored profiles keep their existing registration path.

For a recognized UE 5.9 class package, each registration unit supplies its class sizes, alignment, constructor and vtable helper through a private binding. The package entry can then call these accessors without including the script headers. The two UHT package version values live in a small, headerless translation unit. The linker binds the reusable entry object to the current registrations and version data on each DLL build. A change to the class roster, the registration interfaces or the entry's own inputs can still rebuild the entry. The optimization preserves the host's checks for replacing properties and does not patch earlier DLLs. Incompatible UHT version formats keep the original package entry.

The persistent UHT host can restore native parse results within one project service. It keeps one set of compressed archives in memory. UHT reads verified copies from a private temporary directory for the duration of each request. A new UHT session rereads the script headers on each generation and reports which native headers it restored. The first generation pays for the archive write. A changed native closure or damaged archive triggers a fresh parse. The full-target and one-shot UBT fallbacks use source inputs.

The explicit `win64_clone` example below retains the older include-only preamble workflow. In that mode the incremental interpreter includes the source from an input buffer. Use a one-shot plan for files that depend on main-file semantics.

```json
{
  "win64_clone": {
    "worker": "Toolchain/UEClingFileCompileCloneWorker.exe",
    "header": "native.h",
    "objects": ["Counter", "Registration"]
  }
}
```

Use an include-only native header that can safely precede every selected source. Its macros and declarations will be visible to each translation unit. The fallback compiler also gets this header via `-include`. Leave user code, generated declarations and registration definitions outside this header. Configure the registration CPP as its own object using the same module map and compiler options as the implementation. Regenerate script reflection inputs before the build when their declarations change. This driver consumes generated sources.

Start `python -B Tools/ScriptCompiler/BuildIncremental.py --file-server` and send one JSON line such as `{"plan":"D:/Example/plan.json"}` per build on stdin. Read a single JSON response on stdout and publish the DLL only when `success` is true. The server serializes builds, rechecks dependencies on each request and keeps one compatible parent. On a cache miss each selected object gets a fresh child. The log records parent and child PIDs, clone times and any fallback. The link step still uses the plan's one-shot Worker. Close stdin to stop the server. The file parent also exits after 120 idle seconds. With a positional plan instead of the server, the parent lasts for that build only.

The existing Notebook server has a separate session lifecycle. File clones cannot be selected for Notebook cells, PCH objects or objects with explicit forced includes.

### Optional NTFS digest reuse

Script Blueprint validates its Editor environment before checking a saved DLL. With the Editor's USN cache enabled, supplemental PCMs use a separate checkpoint under `Win64_Editor/ImportChecks/<token>` beside the published `Imports` tree. The first successful check populates it. Later sessions can reuse matching binary digests and eligible native header digests. Look for `SBP binary USN hits` and `SBP header journal hits` in the environment log. If the checkpoint is busy or unavailable the service validates the inputs directly. The module graph, root inventories and include search order still participate in validation.

The public header resolver searches independent include names concurrently for large requests. Each name still follows the compiler's path order. After adding module roots the resolver checks the final search order again, so a newly visible earlier header can invalidate a result.

The Script Blueprint Worker has a separate check for the DLL's actual compile and link inputs. When a local NTFS journal is readable, a new `.sbp-inputs` receipt can carry optional file stamps for `.pcm` and `.lib` inputs. Publication still checks all bytes. The Worker verifies the receipt digest, environment and link order before consulting its stamps. It reuses a digest only for a matching volume, journal, file ID, valid file USN, size, write time and path identity. Old receipts and missing or changed stamps take the full content path. The Worker always checks header contents, directories and previously missing includes.

Set `UECLING_NO_SBP_INPUT_USN=1` before launching the Editor to force full Worker checks for comparison. This leaves the environment service's caches enabled. The `check_script_inputs` reply includes `binary_usn_hits`. In the Editor log, `prepare_ms` measures service work, `check_ms` includes reading the receipt and verifying inputs, and `load_ms` measures loading the accepted DLL. Only the last two are reported on the DLL hit line.

Set `"win64_usn_cache": true` at plan level to reuse previously computed SHA-256 digests of the Worker, paired CppInterOp DLL, link libraries and driver-managed PCMs. The private cache records the volume GUID, journal ID, file ID, last file USN, size and modification time. The driver opens each candidate with write sharing denied. It reads the current file USN directly and falls back to content hashing when the journal cannot be accessed, the record is unsupported or the identity differs. It never creates or clears the journal.

The Editor's managed file-build service can also reuse results **within that service** on a local NTFS drive without readable USN. It requests [read-handle oplocks](https://learn.microsoft.com/en-us/windows/win32/fileio/types-of-opportunistic-locks) for the compiler, file-clone worker, paired DLL and managed PCMs of at least 4 MiB. A hit requires the same file identity and an uninterrupted notification. Breaks, denials or an unsupported filesystem cause a new digest. The cache holds at most 24 notifications and drops them after two minutes of inactivity. It never persists these entries or covers authored files. The `binary session` log reports hits, bytes reused and fresh hashes.

The service checks public-header candidates separately on each drive. Drives without continuous journal history are searched again. Matches from every drive participate in the ambiguity check. For generated Script Struct implementations, the include scanner can reuse a simple include prefix when only the body and its checksum changed. Object compilation still checks the complete source.

For managed UHT profiles the driver probes native includes in the real script environment first. When native headers do not consume script headers, a dedicated Clang translation unit builds the UE modules without the private generated-header directory and the quoted Scripts directory. The script and registration TUs bind the verified PCMs read-only. Adding a reflected script header can then reuse the same UE modules while UHT, discovery and object checks still see the new header set. A native probe that sees a script header, an incompatible module set or a failed native preparation keeps the script-specific cache path. This is local to the project's build cache. A different module map, compiler environment or native input can still require cold compilation.

To reuse native header digests, independently select stable directories already declared in `include_dirs` or `system_include_dirs`. For example, the following plan field selects two engine include roots.

```json
{
  "win64_header_usn_roots": [
    "D:/UE_5.9/Engine/Source/Runtime/Core/Public",
    "D:/UE_5.9/Engine/Source/Runtime/CoreUObject/Public"
  ]
}
```

Leave script and generated script directories outside the selected roots. Roots containing plan sources or the cache are rejected. Only regular files found by the include scan with a header suffix or no extension are eligible. Directory membership is enumerated on each build so that adding a higher-priority header also invalidates the lookup. Other inputs continue to use the existing validation path.

The first successful build records native headers in `header-usn-v1.json`. By default, subsequent requests share a volume journal query within one build and open each dependency to check its own identity and USN. Omit `win64_header_usn_roots` or set it to an empty list to return to full header hashing.

Set `"win64_header_journal": true` alongside the selected roots to skip opening unchanged native headers in the driver. Each successful build records a cursor per volume, parent directory identities and the header index fingerprint in `header-journal-v1.json`. The next build reads the interval up to the start of the current request, including any changes made while the driver was offline. It checks file IDs, directory changes and the size and time seen during the ordinary directory scan. The cursor advances only after a successful build. A change during compilation remains in the next interval.

If a volume has a new journal, an unreadable interval, more than 4 MiB of changes or an unrecognized record format, the driver reverts to per-file checks for that volume. A changed file or replaced directory also takes the per-file path. Unusable file identities fall back to hashing the actual bytes. `header journal hits` counts dependencies that avoided an open, `covered` counts volumes with valid deltas, and `per_file` counts individual checks. The following `header USN hits` line counts hits from those individual checks only. This optimization leaves Clang's own validation enabled.

The cache assumes a trusted local disk with ordinary NTFS writes. Discard the cache after a volume rollback or an offline disk image restore. Do not distribute a cache built with `-march=native` to another machine.

Run `python -B -m unittest discover -s Tools/ScriptCompiler/tests -v` on Win64. Set `UECLING_TEST_WORKER` and `UECLING_TEST_CLONE_WORKER` to the absolute Worker EXE paths to include the native compiler, offline edit and file clone tests.

For the Win64 file Worker used in the [native reload workflow](NativeReload.zh-CN.md), set `UECLING_CLANG_SOURCE` to the matching Clang 22.1.1 source directory and enable `UECLING_BUILD_SCRIPT_RELOAD=ON`, `UECLING_BUILD_FILE_PREFIX=ON` and `UECLING_BUILD_PCM_COMPANIONS=ON` in a static LLVM/Clang build. The reload hook modifies a private build-tree copy of CodeGenAction.cpp. CMake rejects an unrecognized insertion point. Deploy the new Worker and drivers together, then rebuild the Editor target. End users of a matching binary package do not need the Clang source tree.

Set `UECLING_TEST_RELOAD_WORKER` and `UECLING_TEST_PCM_WORKER` to that file Worker and `UECLING_TEST_FILE_PREFIX=1` to exercise the optional native tests. Keep a separate writable cache on an NTFS volume with a working journal for the prefix test. Check the test log for skipped cases.

## Native Editor PCM for interactive sessions

In the Win64 Editor, choose **Tools → UECling → Prebuild Editor PCM** to prepare common UE header modules in the background. This uses the same service as a normal request. A missing cache triggers one non-blocking offer per Editor session. **Later** defers the work until needed. Manual preparation always reports a result. Automatic checks stay quiet on a quick hit.

The notification shows elapsed time, modules being written when known, and a count of completed writes. Validation still follows. A file-script build can require a different module graph and has its own notification. Open **Compile Timeline** for the individual stages. The Editor does not ship or prebuild a PCM for every possible project configuration.

The default on Win64 requires a built Editor target with current UBT module metadata, Python and a matching UECling SDK. A Default or unnamed external Worker session for Notebook or a Script Blueprint method first tries the published file-script environment. If it is absent or incomplete, an independent service prepares a read-only set of UE header modules on demand. A project without scripts needs no placeholder files. Opening an empty project or previewing the selected compiler does not warm the cache.

For interactive code that needs only the common Editor surface, launch with `-UEClingPreferNativePCM` to prefer it over a compatible file package, including a package adopted during preparation. This can avoid importing the file package's entire Engine header set. The first request may build a separate cache. The session keeps the active generated declarations but does not borrow the file map, project-specific flags or extra libraries. Omit this option for code that needs those inputs. A missing target export or `-UEClingLegacyPCH` disables independent preparation. This option does not change file compilation or explicit profiles.

The service caches inputs under `Saved/UECling/NativeEditor/Win64_Editor`. The first compile may wait for a cold build. Later requests validate the target, toolchain, search paths and inputs. A rejected request reports the error and can be retried. Missing target exports and the explicit `-UEClingLegacyPCH` switch keep the previous fallback. Once native preparation starts, failures are reported without silently rebuilding a PCH. Named PCH profiles, embedded sessions, standalone plans and UBT's own compile settings are unchanged.

For a standalone check, use `python NativeEditorEnvironment.py --project PATH_TO_UPROJECT --engine-dir PATH_TO_ENGINE --worker PATH_TO_UECLINGSCRIPTCOMPILER_EXE --lazy-headers`. Match the project's debug and header lookup settings. The command prints the compiler inputs and module bindings as JSON. Keep the source includes explicit. A module binding alone does not import its declarations.

## Standalone Notebook cells

On a Win64 Editor project, enable **Standalone Worker** on a Notebook cell and select **Build and Run**. The cell is a complete C++ translation unit. Its DLL must export a synchronous `extern "C" int UEClingNotebookRun()` entry point. The Notebook calls it on the game thread and shows the return value and the build log. The DLL is unloaded when the call returns, so the entry point must release its objects and callbacks before returning.

Create `Config/UEClingNotebookWorker.json`. Set `engine_changelist` to the current UE build, `python` to the absolute path of Python 3.11 or newer, and `plan` to the project-relative or absolute build plan path.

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

### Experimental Win64 UE module discovery for file scripts

An internal file plan can opt in by supplying two files from the same Win64 Development Editor target. The host supplies these paths. A script only needs its normal C++ includes.

```json
{
  "win64_ue_modules": {
    "ubt": "D:/Project/Plugins/UECling/ModuleBuildInfos.json",
    "uht": "D:/Project/Intermediate/Build/Win64/ExampleEditor/ExampleEditor.uhtmanifest"
  }
}
```

The first file is a UBT JsonExport target. Keep the base compiler, defines and CRT configuration. The driver obtains a Clang dependency scan or a validated discovery cache hit for each standalone source before checking the object cache. It resolves active missing includes against public module paths and uses the UHT manifest to identify reflected headers and generated include roots. It adds the public compile environment and adds each selected module's import library to links containing that object. Inspect `ue_modules` in the result and `module-discovery` in the cache. Ambiguous or unknown headers and unavailable module libraries fail the build.

With the two paths alone the driver discovers missing includes only. A host can supply an existing `header_module_map` on a standalone object, or set `"header_modules": true` inside `win64_ue_modules` for automatic discovery and PCM generation. Choose one map source. The original plan remains unchanged on disk.

* Automatic mode also checks the first native Public or Classes header on each active include branch. It uses the actual Clang path for a visible header, even if the import library is missing from the base plan. Headers beneath that boundary do not each add a link input.
* The Win64 search environment includes UBT's global `Engine/Source` root. Modules reached through `PublicIncludePathModules` contribute public definitions and API macros. They do not introduce link dependencies. If a nested public include is still missing, automatic PCM discovery can add its unique owner's public compile environment and rescan. See `ue_modules.<id>.header_dependencies`. Ambiguous owners and unresolved headers fail the build.
* Some public UE headers include an SDK through `PrivateDependencyModules` or `PrivateIncludePathModules`. The driver can consult the declared External module's public system roots when a header in the actual input contains the missing literal include. The match must be unique. No private engine directory or additional DLL is selected by this rule. It does not make arbitrary SDK headers valid script entry points.
* Import library lookup follows the DLL's own UE or plugin root and Win64 subdirectory. If a UBT short name changed the intermediate directory, the resolver checks for a single matching import archive within that target and configuration.
* In a typed build result, each entry under `ue_modules` lists direct modules under `modules` and eligible native module names under `pcm_candidates`. When Clang reports dependencies using verified read-only bindings, `depfile_pcm_modules` lists the modules found in the actual compile dependency file before expansion of PCM inputs. A missing field means the evidence was unavailable, including for older cached objects. Additional providers found from undefined C++ imports appear under `import_dependencies`. Reading a PCM alone never adds a library. A body edit can add a DLL import while every dependency path stays the same.
* Managed Editor builds run independent native header probes on the same bounded scan pool as script discovery. They share identical requests within a build. Nested missing headers are resolved in object order before publishing the affected map. Only previously validated native roots are eligible for resident file reads. Use `UECLING_DEPENDENCY_SCAN=verify` to compare both kinds of probe against fresh processes, `off` to retain serial native probes, or `UECLING_SERIAL_BUILD=1` to serialize the build.
* A separate native-only probe traces the resolved entry headers and their dependencies. Eligible native entries and their immediate public includes are candidates. A cross-module header can be reachable through an intermediate UBT public dependency. The standalone map generator also accepts `--transitive` to reproduce that policy. Private include directories are never added by this rule. The generated map includes the reflection entry for CoreUObject. Clang builds PCMs on demand. Check `ue_modules.<id>.pcm_candidates`, `header_module_map`, the adjacent owners JSON and the actual PCM files to distinguish selection from import.
* The cache keeps the native map separate from script bodies. Discovery uses a full Clang preprocessing pass with `-M -MG -H`. A hit checks flags, tools, search inventories and previous headers. A change before a later include can affect it through macro expansion or `__COUNTER__`. By default the source prefix through the last supported include or condition must be byte-identical. Generated registration sources use their full contents. Keep the cache outside all search roots.
* On the managed path a bounded `.witness.json` beside the `.d` and include log records facts from preprocessing. For simple decimal edits only, the prefix may differ if Clang saw every changed position as a final token spelled directly in the main file and all other bytes match. A numeric lookup key alone cannot validate a hit. Macro arguments, inactive branches and quoted digits provide no such evidence. Some complete statements after an unchanged prefix can also change if they avoid macro names. Ambiguous edits and unsupported lookups go back to Clang. An edit still invalidates the affected object. A discovery hit never certifies ABI or authorizes a reload.
* A simple declaration or function appended on a fresh line can also reuse discovery. The complete previous file must match. A final semicolon or closing brace must be directly observed by Clang, with only whitespace after it. The added text must avoid active macros, directives, imports, pragmas, comments, quoted strings and unsupported tokens. A header's temporary definition, such as the UE Windows header's `static` macro, may be gone at end of file. Only appends use that end state. Changes in the original body still check the full macro history.
* Both statement edits and appends check the names Clang marked with `#pragma GCC poison`, even after `#undef`. An older companion that lacks this information may still prove a decimal edit. With no token evidence, including a one-shot fallback, only byte-identical sources can reuse discovery. A successful discovery hit never by itself licenses reuse of the OBJ.
* Automatic Win64 Editor builds keep a local `native-search-v1.bin` in the package action cache. It stores directory inventories and results of unresolved public include lookups. A restart checks the tool sources, project and target exports, then validates a continuous NTFS journal interval for each reused lookup, including its competing paths. A missing or damaged file, an unsupported volume, a target change or a journal gap sends the affected lookups through normal discovery. The checkpoint has a 16 MiB limit and does not replace checks of header contents.
* Public header searches can reuse part of a lookup. For example, an engine volume with a continuous journal can supply either a match or proof that none of its roots matched. UECling still searches every project root on a volume without a usable journal, including after a restart. A second match still reports an ambiguous include. The build log distinguishes `partial_owner_hits` from `owner_hits`. UHT verifies its native header groups independently for each volume and reads any untracked files again.
* While matching unresolved includes from the completed script scans, an automatic Editor build with two or more slots can split at least 256 unchecked public roots between the caller and one helper. Both use the same file checks. This still checks all competing roots on each lookup and reports duplicate owners. Journal decisions and result publication stay on the owner thread. Smaller sets and serial builds keep the single-threaded search.
* When a managed discovery key includes the compiler, its paired CppInterOp library and the scan worker, the owner thread first checks their individual USN records. Independent full-file SHA-256 fallback reads may run together within the configured job limit. By default, the tool hashes live in the current request only unless a valid USN record permits reuse. Serial builds use the ordinary sequential check.
* Up to four disposable scan processes each create a new frontend per request. Each process may retain up to 64 MiB of native file contents and 32,768 cached paths. Only inventoried native roots with continuous journal coverage can contribute. Lost coverage or relevant changes clear the affected snapshot. Without a readable journal the driver can collect evidence against the real filesystem with no retained native paths. After a failed job, the service restores the previous successful directory inventories and journal cursors together, then discards uncertain compiler-side observations.
* Use this experiment for stable, independently includable native headers. A fresh discovery scan cannot transfer script-local macro state into a compiled module. Keep macro-sensitive inputs on the textual path and validate additional module families before rollout. The switch does not enable `-gmodules`. That flag can omit native type definitions from the script PDB.

This mode targets modular Win64 x64 Development Editor binaries, matching import libraries and ordinary file objects. It cannot infer headers hidden behind an inactive `__has_include` branch, or every link dependency of inline code. It does not load dynamic modules or evaluate arbitrary UBT rules. Discovery is incompatible with manual `win64_clone` plans, PCH layers and Notebook cells. The managed service can use file clones after discovery and PCM preparation.

### Search paths and optional headers

Declare directories with `include_dirs` and `system_include_dirs`. The automatic Editor profile already does this. Paths hidden in raw arguments such as `--include-directory`, a response file or `--config` can introduce new headers without changing the old dependency list. Unknown driver options still go to Clang. For these actions the compiler avoids cached discovery, native maps, object/PCH results, PCM generations and warm frontends. Keep optional project headers under a declared root when possible.

A successful dependency list omits negative probes such as a false `__has_include`. Reusing typed Clang metadata, an object or a PCM also checks the previous headers and the actual search inventory. Parent paths, indirect project probes and quoted searches beside an untracked header can require fresh work. The lookup check is saved with verified inputs to avoid re-reading unchanged headers at Editor startup. A validated older index can be upgraded without rewriting the object or PCM. A newly tracked wrapper or script header directory can cause a one-time rebuild. For both a single class and a multi-header UHT registration, header directories are watched for sibling lookups without adding compiler search paths. The lexical checks are conservative for macro-heavy headers. Native SDKs should use ordinary search paths, with optional headers inside their declared directories.

### Editing a reflected header in a warm Editor

The service keeps the 16 most recent file compilation recipes in memory. If a later batch reused a parent, one idle slot per edit can prepare the previous file frontend while scans run. This uses the same worker, verified inputs and explicit PCM bindings. Active requests for warm parents have priority. No extra parent is kept alive. The final comparison uses the original discovery plan, captured before the linker adds import and PCM observations to the report.

When a script declaration changes, the service can send a previous translation unit to its warm parent while Clang rediscovers includes. This is limited to read-only native PCMs. The child writes its object and real compiler dependency file to a private temporary directory. The normal build still decides the module set, ordered flags, search inventory and object cache hits. An actual miss can use that object only when its inputs, environment and dependency set agree. A new include, different flags or a diagnostic can cause a retry on the ordinary path. If the compiler's text inputs change during the request, the candidate is rejected. Rebuild with the latest sources. The independent scan still covers missing files and module discovery. This does not change object migration or reload policy.

On Win64 the overlap budget samples CPU idle time during reflection and available physical and commit memory. It allows at most six simultaneous scans and provisional compilations combined, leaves two logical CPUs and 4 GiB of headroom in the estimate, and keeps the original four-slot ceiling when samples are unavailable. Busy machines can skip provisional work entirely. The four-worker limits for normal compilation and the scan pool are unchanged. This setting does not change UBT.

Optional resident UHT support targets the exact Win64 UE 5.9 CL 61469031 assembly and matching C# sources. On first use it builds a private helper in the project cache with the engine's .NET SDK. That step can take several seconds. It never writes to the engine or loads the helper into UE. A separate process keeps parsed native types and makes a new script session for each generation. The first generation per native input set also runs stock UHT and compares every output byte. The stock result wins. Later runs still verify the recorded inputs. Incompatible installations, unsupported manifests, full-target passes and disabled native input caching use the stock path. A script diagnostic is checked in stock UHT and invalidates the session. A comparison failure disables the helper for that tool configuration in the current service.

### Registration work during a warm edit

When a split UHT package has read-only clones in flight, the Editor service can compile the two version constants in `PackageVersion.cpp` on one slot freed by the scans. It checks the ordinary OBJ cache on the build thread, leaving pending objects until last. The first ordinary cache miss waits for all outstanding workers and confirms discovery before any new compiler or PCM writer can start. A version cache hit skips that worker. Even an all-hit batch drains the pending replies. Link order, source checks and debug flags are unchanged. Look for `package version overlap` and `early clones ready` in the compiler log. The worker time can overlap other stages.

The private registration fragments pass UHT's native function array and its compile-time count to `MakeConstArrayView`. This avoids instantiating the generic range overload. Stock UHT output stays intact. The service also reuses parsed path strings across requests. It still checks actual filesystem state, header contents and the UHT receipt.

### Editor comparison switches

Under **Project Settings → Plugins → Cling → Script Files**, the Editor enables verified resident UHT, compile-based dependency reuse and PCM debug type reuse by default. PCM math methods are optional. The two PCM options require fast debug mode. The service key includes these options so a prior process cannot silently keep a different configuration. Set the variables below before starting the Editor to override those settings for diagnosis. Direct Python callers without the corresponding command-line switches still opt in explicitly. Notebook and manual file-server plans keep their own scheduling.

| Variable | Effect |
| --- | --- |
| `UECLING_DEPENDENCY_SCAN=verify` | Repeat discovery with the one-shot compiler and compare the dependency list and include log, including for cache hits. Use the reference results on disagreement. |
| `UECLING_DEPENDENCY_SCAN=off` | Disable the persistent scan processes. Only identical sources can reuse disk discovery actions. |
| `UECLING_PERSISTENT_SEARCH=off` | Turn off reading and saving directory inventories across Editor restarts. In-process caching and other action caches remain active. |
| `UECLING_UHT_INPUT_CACHE=off` | Parse native headers from source on each UHT invocation. Full generation hits can still skip UHT. |
| `UECLING_RESIDENT_UHT=on` | Retain native types after a successful byte comparison. Use `off` for stock UHT. |
| `UECLING_UHT_PREWARM=off` | Skip the isolated startup comparison on a restored, cached job. A later generation must still verify a new native environment before reuse. |
| `UECLING_RESIDENT_UHT=verify` | Compare both UHT implementations on each actual generation and publish stock output. Full cache hits still skip generation. |
| `UECLING_REQUEST_WAKE=poll` | Disable the Win64 file service's queue notification. The service checks for requests on its normal 15 ms timeout. |
| `UECLING_RESULT_WAKE=poll` | Disable the Win64 Editor's per-job directory notification. Progress and completion checks still run on the game thread. |
| `UECLING_EARLY_CLONES=off` | Wait for discovery before compiling. Early compilation is enabled by default on eligible builds. Serial builds and dependency scan modes `off` and `verify` also exclude it. |
| `UECLING_FILE_PREFIX=1` | Try one background main-file header prefix in the managed Win64 file service. Requires a Worker built with `UECLING_BUILD_FILE_PREFIX=ON`. Both switches default to off. |
| `UECLING_DEEP_PREFIX=1` | With file prefix enabled, try to resume at a later definition recorded by Clang after a previous successful compile. A changed prefix falls back to the ordinary parent. |
| `UECLING_FUNCTION_RELOAD=1` | Enable stable function entries and code-only updates for eligible unoptimized, no-exception Win64 file scripts. Requires the matching Worker and runtime. Disabled by default. |
| `UECLING_FUNCTION_RELOAD=struct` | Limit stable entries to verified Script Struct method files under `UEClingGenerated`. Both the method file and its generated `Game/` header must match their editor checksums and share an asset ID. Ordinary file scripts retain their flags. See [the reload guide](NativeReload.zh-CN.md). |
| `UECLING_SCRIPT_LAYOUT=0` | Disable layout receipts and function entries for troubleshooting. This leaves the existing UE reflection and compatibility checks in place. |
| `UECLING_RESTORE_RECIPES=off` | Skip restoring early compile plans on Editor restart. Normal in-session plans and OBJ reuse remain active. Restoration needs a verified OBJ hit, matching PCM and flags, and an include trace from the same successful build. Older caches without this evidence keep using regular discovery until a new compile records it. |
| `UECLING_TRACE_INCLUDES=1` | Request a local `compile-includes.json` next to each newly compiled typed clone OBJ. Requires a trace-capable clone Worker. |
| `UECLING_COMPILE_DISCOVERY=verify` | Compare the current clone's observations with its last complete compile and repeat the normal scan for eligible edits. Always use the normal scan. |
| `UECLING_COMPILE_DISCOVERY=trial` | Reuse a prior ordered scan for narrow property edits after checking fresh compile observations. Use `off` for ordinary scanning. |
| `UECLING_PCM_TYPES=1` | Reuse CodeView type objects for eligible UE PCM specializations. Use `0` to disable. |
| `UECLING_PCM_METHODS=1` | Opt into reuse of three verified unoptimized UECore math methods. |
| `UECLING_OVERLAP_LIMIT=4` | Limit combined scans and provisional clones to four. Values 4, 5 and 6 are supported. The default maximum is 6 and never forces a launch. |
| `UECLING_SPLIT_REGISTRATION=off` | Compile the generated registrars and package entry together as one object. |
| `UECLING_PACKAGE_DISPATCH=off` | Keep per-header registrars, but include every script declaration and both package version values in the entry. The default separates these inputs when the UHT output supports it. |
| `UECLING_REGISTRATION_CLONE=off` | Keep the ordinary registration compiler alongside the authored pool. |
| `UECLING_PARALLEL_CLONES=off` | Keep one authored parent. Ordinary registration can still run alongside it. |
| `UECLING_BYTE_CACHE_MIB=384` | Optionally retain up to 384 MiB of file contents for exact comparisons when a journal check is unavailable. See below. |
| `UECLING_SERIAL_BUILD=1` | Serialize file discovery and object scheduling. Keep validation enabled. |

### Editing one typed C++ file on Win64

A warm automatic build can reuse the include graph for a change to a simple statement. A name like `X` in `Values.X` sometimes also appears in macro history. A current scan Worker reports whether the identifier was directly spelled and had no active macro at that location. This extra rule requires the same line and identifier sequence. A final `#undef` alone is insufficient. Missing evidence, a different include or a changed macro context takes the normal scan path. Reusing the graph still requires compiling the edited source.

For a changed script implementation the service can start one provisional clone while it checks dependencies. The last successful source digest only helps choose which file to start. The object stays private until input bytes, includes, modules, compiler settings and the normal action checks agree. Incomplete evidence or a diagnostic can cause a second compile. A concurrent edit that invalidates discovery cancels the candidate. This shares the existing scan and clone budget and works independently of the experimental PCM providers.

Both single-file and batched requests check the provisional result on an actual OBJ miss before dispatching another child. `early clones ready` counts candidates after the dependency comparison. Look for `early clone accepted` to confirm reuse. A rejection names the changed inputs or reports a diagnostic. An `early clone unused` line can also mean that the ordinary OBJ cache already had the answer. The scheduler fix works with the older Worker. Large-result staging needs the updated executable.

For a body edit the updated Worker can also return the actual inputs of a failed parse in `clone-error.d`. A single error pointing to the edited main file can be reported immediately when the dependency set and the normal compile checks agree. Look for `early diagnostic accepted`. The service keeps the source location in the build log and publishes no failed OBJ or cache entry. An older Worker, missing evidence, a header error or a changed dependency set still requires the ordinary compile path.

After a failed request the service restores the last verified native UHT header groups together with their own NTFS journal cursors. The next request checks changes since those cursors, including the failed request's interval. A journal gap or a changed group requires verification from disk. A failed request never advances the saved cursors.

The service watches its session queue and the Editor watches the current job directory. Notifications only trigger earlier checks. Timeouts preserve progress if a signal is missed. The job ID, completion protocol and current inputs still determine which result can be installed. The Editor reuses the accepted result text for its startup receipt and checks disk contents again on restart. Set the overrides above before launching the Editor.

When measuring a structural change in the Actor property automation, `PROPERTY_FIRST_ACTIVE` records the first test observation of the active generation. `PROPERTY_LIVE` includes additional frames for the stability check. Neither timestamp alone proves that existing objects called the new code.

### Experimental main-file header reuse

Use matching static LLVM and Clang 22.1.1 sources when configuring the file Worker. Pass `-DUECLING_BUILD_FILE_PREFIX=ON`, `-DUECLING_CLANG_SOURCE=<clang>` and `-DUECLING_LLVM_SOURCE=<llvm>`. The Worker links private build-directory copies of SourceManager, Lexer and CodeViewDebug. The shared SDK remains unchanged. Use the matching Python driver files. Start a disposable Editor with `UECLING_FILE_PREFIX=1` in its process environment. Use the same Worker binary for the off and on runs. Replacing the Worker itself changes a registration compatibility input and may require a clean initial script registration in your test project.

After the service publishes a successful result with a single eligible authored CPP miss, it can prepare one low-priority parent. A full OBJ hit schedules no preparation. The parent parses the real main file through its leading literal includes and the first identifier, then waits before the parser consumes that declaration. The child reads the current main file into private memory and checks it against the digest approved by the driver. It finishes the complete translation unit and emits a normal OBJ, dependencies, CodeView data and any PCM companion receipt. It shares the existing early-clone and formal compilation paths. The ordinary action cache remains authoritative.

An opening `#if WITH_EDITOR` may precede the leading includes or follow an initial group of includes. This requires one explicit `WITH_EDITOR=1` driver definition, at least one literal include inside the branch, and confirmation of the first declaration by the live Clang lexer. The driver preserves the original conditional and does not choose a deeper method cut inside it. Nested or compound conditions before the cut use ordinary compilation.

The first version requires the managed parallel file service, local journal coverage, an explicit read-only PCM set and CodeView. Changes before the cut, growth beyond 64 KiB of reserve, a different companion request, new header candidates and invalid dependency evidence retire the prefix. Ambiguous directives, remapped debug paths, embedded source, expired parents and unsupported builds use the normal path. A change detected while a child is running rejects the job so the last installed generation remains available. Keep native toolchains and engine installations stable during a session. The guard checks project inputs for open writers and watches header and directory identities in the NTFS journal. It cannot provide a transactional filesystem snapshot.

Compare `file prefix ready` (one-time preparation), `file prefix dispatched`, the child PID and `early clone accepted` or `file clone` in the per-job compiler log. The Editor log reports activation separately. The prefix has a 120-second idle timeout. Notebook execution, implicit module writers, generated registration and PCM provider builds retain their usual compilation paths.

### Reusing native PCM debug types and selected math code on Win64

Fast debug builds use verified type objects by default. Math methods remain experimental and disabled by default. Both settings are independent of resident UHT and compile discovery. They do not affect Notebook, manual plans or packaged games.

* `UECLING_PCM_TYPES=1` records complete implicit template specializations actually seen by CodeView. An idle clone compiles a small helper against the same explicit PCMs. The driver checks the size, alignment, offsets and nested by-value records, then keeps only the `.debug$T` section. The first link can include these definitions too. A later compile may refer to the complete definitions in that OBJ. Locals, line tables and script types remain in each translation unit.
* `UECLING_PCM_METHODS=1` additionally permits a separate code OBJ at `-O0`. The only candidates are the three-double `TVector<double>` constructor, the translation-vector `TTransform<double>` constructor and `GetTranslation() const`. The full compile must produce all three eligible COMDATs. Each context has to prove that the machine code, relocations and referenced constants match. A matching module name alone cannot authorize reuse. Other functions, including `ScaleTranslation`, follow normal code generation.
* Both paths need the managed `-g2 -gmodules -gcodeview` profile with explicit read-only PCMs and a capable `UEClingFileCompileCloneWorker.exe`. Build the clone target with the matching static Clang 22.1.1 source and build trees. Set `UECLING_CLANG_SOURCE` to the corresponding `clang` directory if necessary. CMake builds the hooks by default when that source is available with static MSVC libraries. It generates and compiles two private CodeGen translation units for this executable. Neither LLVM sources nor installed libraries are modified. Use `-DUECLING_BUILD_PCM_COMPANIONS=OFF` for an ordinary worker. An older worker without the capability marker keeps emitting self-contained objects.
* Look for `PCM provider warm`, `used`, `skipped` and `PCM providers linked` in the job's `compiler.log`. Bindings live in `pcm-companions/1` under the project action cache. The per-OBJ `pcm-dependencies.json` and the action record identify the providers actually needed at link time. Providers are hashed, deduplicated and checked again before accepting the link. A lost provider triggers a retry with ordinary objects. Clearing both variables and restarting the service selects the ordinary action keys. No copied PCMs or hand-written template instantiation lists are needed from script authors.

With `UECLING_COMPILE_DISCOVERY=trial` a simple property edit can reuse the last ordered scan only after current compiler evidence agrees. If scanners occupy some or all of the available slots, the remaining eligible clones can start after scanning finishes. They still need a matching trace, module set, inputs and final compile settings. A missing proof or changed include takes the normal scan path. The first unverified compile and the first provider build can cost more than a warm edit.

### Content checks when a volume has no journal

The default is to read and hash untracked files. The service can batch small header reads on a volume already known to lack a usable journal. It rechecks the bytes on the next job. Reusing parsed dependency metadata also requires matching index bytes and lookup context. On a machine with spare memory, set `UECLING_BYTE_CACHE_MIB=384` before starting the Editor to try exact byte comparisons for recurring compiler binaries and PCM files. Use a decimal integer from 1 to 1024 to set the retained file data limit in MiB per service. Zero, invalid values and an unset variable disable this option. Leave it off on systems with a usable NTFS journal or limited memory.

* Normal journal checks run first. In the automatic parallel file-build service, a batch that needs full reads can retain files of at least 256 KiB in memory. Each subsequent hit still reopens and reads the whole file. It checks every byte and the end of file before reusing a SHA-256 digest. Length and timestamps alone never qualify.
* A mismatch recomputes SHA-256. An unavailable comparison handle, a failed comparison or insufficient cache space uses the normal full read. Files outside these batches keep their usual checks. Headers and source files do not use this option. Manual plans, serial builds and Notebook cells keep their existing behavior.
* The limit covers retained file contents. Allow extra memory for the compiler, temporary reads and Python. The service retires unused entries between builds and drops cached contents after two minutes without a job. Nothing is added to the disk cache. The `binary byte checks` log gives the number of exact matches and the retained bytes. A larger limit can help when the same PCM collection is checked often. It does not reduce disk traffic on a match.

### Observing UE header discovery during compilation

Build `UEClingFileCompileCloneWorker` from the same checkout and install it with the matching toolchain. Both discovery modes request traces automatically. The service needs early clones and at least one normal scan and successful typed compile in its process. Older Workers, ordinary cold module writers and jobs without a proven recipe keep the existing path. Setting these options does not invalidate OBJ hits or force an Editor restart to apply a script edit.

The observer records the requesting file and line, expanded include name, chosen file, search root, direct Clang module imports and `__has_include` results. It lists failed VFS operations separately. A search cache can answer without a filesystem access. The log can contain absolute paths. Keep it local. A partial trace cannot seed a recipe. To run the native observer test, set `UECLING_TEST_WORKER` and point `UECLING_TEST_TRACE_WORKER` at the rebuilt companion.

The trial considers simple two-line `UPROPERTY` declarations in a top-level `Scripts/Name.h`, its unchanged `Name.cpp` and the matching UHT registrar. It preserves the initial scan's order, since bootstrap discovery can resolve missing UE headers later than the fully configured compile. It checks the target, include search inventories, directives, other file contents, PCM inputs, actual header and lookup events, and final compile plan. The candidate must supply the real OBJ. A disagreement discards the plan and triggers one normal build before linking. No provisional scan is published to the disk cache. The linker still examines the new OBJ imports, which can change without an include edit.

Use `compile discovery verify` for comparisons and `compile discovery confirmed` together with `early clone accepted` for a trial hit. Measure the whole edit. Module preparation overlaps the compilation, so `scan_wall_ms` alone cannot predict the reduction in user wait time.

Clang invokes `PPCallbacks` on the child compiling the real translation unit. For example, with `#define H "GameFramework/Actor.h"` followed by `#include H`, `InclusionDirective` sees the expanded name and the winning path. Check `imported` before treating the suggested module as an import. An inactive `#if 0` include produces no request. A failed `__has_include` can matter even when the compile succeeds. The callbacks do not replay preprocessing inside a previously built PCM or supply missing options before a first compile. Use the compiler dependency file for the consumed PCM set and the object imports for link decisions.

### Warm Worker and on-disk checkpoints

To use the warm path, set `"notebook_warm": true` in the standalone build plan and set the `notebook_cell` object's `pch` field to its final PCH layer. For the engine/project example above, use `"pch": "project"` and keep that layer's compiler flags compatible with the cell's flags.

The build driver keeps one compatible Win64 compiler parent ready per Editor. It prepares the parent from the cached incremental PCH chain. Each eligible edited cell compiles in a separate clone, and the regular linker combines that object's COFF with the plan's cached objects. Notebook output identifies when a parent is prepared and when a clone produced an object. Consecutive edits reuse the parent until a toolchain, compiler option or PCH change requires a new generation.

After reopening the Editor, the next edit prepares a new parent from the same verified PCH files and reuses the cached common COFF objects. Cells that read additional files, need global initialization, or encounter a clone error use the full translation-unit compiler. The same fallback supports machines where self-cloning is unavailable. Ordinary Notebook cells continue to hold their native state in the live Editor session.

## Check an installed Win64 target

Run the optional audit from your project directory after the first automatic script build. Use a trusted local profile, a new output file and an LLVM tools directory containing `llvm-readobj.exe` and `llvm-nm.exe`. The script invokes the compiler listed in the profile. It never loads the test images.

```powershell
python Plugins/UECling/Tools/ScriptCompiler/AuditUeImports.py Saved/UECling/FileScripts/UEClingTypedScripts.json --llvm-bin "C:/Program Files/LLVM/bin" --out Saved/UECling/imports.json --jobs 2
```

Append `--module Engine --module UMG` for a narrower check. The report identifies modules without a separate target DLL, verifies each library against DLL exports and forces all named imports into a link-only DLL. A failure returns a nonzero exit code. Exports with no corresponding library entry are reported separately. This test cannot detect a C++ declaration missing from both binaries. Validate sensitive APIs with a C++ consumer and an Editor call as well.
