# UECling script assets on Win64

## Start in a built project

1. Install the matching source plugin under `Plugins/UECling` in a UE 5.9 C++ project. Keep the matching Win64 compiler, clone worker, CppInterOp DLL and SDK together. The optional [UECppEditor](https://github.com/Evianaive/UECppEditor/releases/latest) can be added later. Build that plugin once against the same engine and restart the Editor. UECling discovers `UECppEditor.Hosted.v1` at runtime.
2. Build the project's **Win64 Development Editor** target. UBT and the plugin's UHT extension provide `ModuleBuildInfos.json`, generated header paths, the target manifest, generated C++20 definitions and shared response file. The prototype expects a conventional project module named after the project. Rebuild the target after changing the engine, SDK, enabled native modules or target configuration. The exporter runs UnrealBuildTool.dll with the engine's bundled dotnet. If UHT reports a UECling JsonExport failure, check the UBT output above it and rebuild the target before using the script cache.
3. Create **Miscellaneous → UECling Typed Script** in the Content Browser. Open the asset. Existing project scripts are discovered automatically. If there are none, choose **Create UObject Draft** or **Create Actor Draft**, review the two tabs and choose **Save and Build**. Draft creation alone leaves the source directory unchanged. The [counter example](AuthoringTypedScript.md) illustrates the supported declarations.
4. Check the status and diagnostics below the editor. A failed compile leaves the previous compatible generation active. Click a diagnostic to jump to the line. **Build Log** opens the per-job log. External saves in the watched source directories also request builds.

The plugin needs Python 3.11 or later. It checks versioned and unversioned Win64 Python directories in the engine, then PATH, skipping Microsoft Store app-execution aliases. Set `UECLING_PYTHON` to the absolute path of an interpreter before starting the Editor to override discovery. A custom file profile's `python` field has priority. Explicit paths never silently switch interpreters.

A new service has about five seconds to accept its first job, with a ten-second search budget across automatic candidates. The Editor can withdraw an unclaimed request to try another candidate. Once the driver claims the job, only the normal compilation timeout applies. Check `UECling Python` in the Output Log for the selected executable or a startup failure.

The Editor owns the build service. It derives the automatic profile from current project inputs and writes it to `Saved/UECling/FileScripts/UEClingTypedScripts.json`. Script authors only maintain their sources and assets. No script Build.cs, manually listed import libraries or standalone setup command is needed.

## Editing and language service

See [ActorAndNative](examples/ActorAndNative/README.zh-CN.md) for an Actor, an owned component, a reflected struct and a plain C++ class in a single package. The automatic asset editor's **Files** menu opens helper headers, `.inl` files and additional implementations under `Scripts/`. Opening a helper leaves the saved asset paths unchanged. A `.cpp` is a separate translation unit. To restrict template implementation edits to one unit, include the definition only from the `.cpp` that explicitly instantiates the supported types.

The optional project-local UECppEditor supplies the Slate C++ document view. Use its installer with `-WithClice` to enable language features. `-Clice=` or the `UECPPEDITOR_CLICE` environment variable overrides the installed server. The asset owns the open files, dirty state, conflict handling and build request. Without the compatible plugin, the Editor uses the built-in highlighted source view. `-UEClingBasicEditor` selects that view for a session.

| Action | Shortcut |
| --- | --- |
| Save all modified source tabs | Ctrl+S |
| Save and build, or build again when clean | F7 |
| Find, replace, go to line | Ctrl+F, Ctrl+H, Ctrl+G |
| Next or previous match | F3, Shift+F3 |
| Go to definition, return, go forward with clice | F12, Alt+Left, Alt+Right |
| Request completion with clice | Ctrl+Space |

A clean tab follows external edits. A dirty tab keeps the draft and rejects a stale save. Copy any edits you want to keep before choosing **Reload This File**. **Reload All** asks before discarding edits. Use UTF-8 source files. The writer preserves the UTF-8 BOM and existing line breaks on a line-for-line edit.

To use an existing language server, pass `-Clice="D:/Tools/clice/bin/clice.exe"` with the path to your installed clice binary. The last successful build supplies `Saved/UECling/FileScripts/compile_commands.json` with the actual include order, import macros and generated declarations for the implementation and its header. Editor analysis does not own the compiler's PCM cache. A binary-only custom PCH cannot be replayed by the language service. Supply its original headers as PCH layers if needed.

## Compilation, execution and debugging

Automatic Win64 profiles read the target's layout settings from the UBT shared response file. They translate `/ZpN` to `-fpack-struct=N` for Clang and preserve an explicit `_DISABLE_EXTENDED_ALIGNED_STORAGE` or `_ENABLE_EXTENDED_ALIGNED_STORAGE` definition for the MSVC standard library. These settings apply to module generation, reflection, registration and adopted Notebook and console sessions. Older module profiles that still reference `*.Shared.rsp` are checked at build time. Conflicting flags fail before a new script is adopted. For custom commands with no response file, match the target ABI explicitly. Rebuild the Editor target on upgrade to update the fallback PCH arguments and the allocator import library.

- The active target's exports supply the module index. Resolution follows actual includes, checks ownership and ambiguity, expands public dependencies and chooses import libraries. The compiler builds a **subset** of native headers as Clang modules. Headers with unsuitable preprocessing semantics remain textual. Ordinary scripts remain .h/.cpp files. Include UE headers such as `#include "Blueprint/UserWidget.h"` directly.
- The original generator checks simple declarations in a batched Clang AST pass. Multiple headers and richer declarations use the actual engine UHT with a temporary write target. Both paths compile registration separately from the authored translation units. The Editor receives the linked script DLL and matching PDB. It does not compile the authored C++ in the game thread.
- A warm file compiler parent can create a fresh child per authored translation unit. Children consume verified PCMs read-only. The ordinary external compiler builds missing PCMs and registration objects. The service reuses unchanged actions and a persistent linker for automatic profiles. A change to a method body typically needs just its object and a new DLL/PDB. A cold build also pays for discovery, native module compilation and reflection.
- Automatic profiles default to **Fast Script Debug Info** (`-gmodules` with CodeView). Some UE type information can be absent from a standalone PDB. For fuller type information, turn that setting off and restart, or launch with `-UEClingFullDebug`. This switch overrides `-UEClingFastDebug`. **Tools → UECling → Reload Scripts for Debugger** requests a fresh DLL/PDB pair and can reuse valid objects. The active script's source breakpoints use the DLL path. In-memory Notebook delivery has separate debug support.
- Compilation failures are isolated in external processes. Loaded native script code, constructors and callbacks execute inside UE and must be trusted. Notebook uses a separate incremental session. Its experimental `-UEClingExperimentalMemoryLink` option transfers a COFF object over shared memory and links it in the Editor. Ordinary DLL delivery is the default. Neither path restores a full compiler process image.

### Module header lookup

Automatic file scripts enable **Lazy Module Header Lookup** in Project Settings. The generated map supplies byte sizes so Clang can defer looking up unused headers. A change queues another build for active automatic scripts. A new mode can require a cold PCM build. The Win64 Development Editor cache uses a `pcm/Win64_Editor-<digest>/` directory per compatible configuration. This setting preserves the selected modules and header validation. It does not enable every engine header.

Manual profiles that opt into automatic header modules can set `win64_ue_modules.header_sizes` to a JSON boolean. The manual default stays false. Explicit module map files remain unchanged.

For custom profiles, put search paths in `include_dirs` or `system_include_dirs`. Raw file options and searches outside these roots may require fresh compilation even when an earlier build succeeded. Automatic profiles need no additional setup.

## Scope and maintenance

An automatic package may consist of a single USTRUCT header. A fully inline class also needs no authored implementation file. UECling writes the compiler's internal translation unit under `Saved/UECling/HeaderUnits/` when needed. Each reflected header still ends its include list with its own `.generated.h`. Keep header stems unique across the package.

Use **Script Build Status** to compare the version used by assets with the latest reflected definitions. From a host module that depends on `ClingRuntime`, include `ClingFileScriptWorkspace.h`. On the game thread, call `ClingFileScripts::FindLatestClass` or `FindLatestStruct` with the declared path, for example `/Script/PlainGameScripts.ScriptPoint`. Subscribe to `OnReflectionChanged()` to refresh entries from `GetLatestReflection()`. Unsubscribe before destroying the listener. A notification indicates that definitions are available. Owners of external storage decide how to migrate it.

The automatic Editor driver uses up to four independent discovery processes. Each Clang request has a fresh preprocessor. The persistent UHT host uses a fresh session with verified native parse results and reads the current script headers. With verified read-only PCMs, the Editor can compile the package entry alongside up to three authored files or per-header registration units. Cached objects consume no compiler slots. A newly required PCM goes through a serialized writer. See the [build service switches](README.md) for the joined registration and full parsing options. Keep the matching file Worker and Python drivers together so each typed file compiles as a real main file.

The registration cache tracks the native headers submitted to the successful UHT pass, including a full-target retry. The bundled UHT host verifies the manifest and header bytes it read. If UECling falls back to the one-shot UBT command, it holds those inputs open for reading during that pass on Win64. Retry after concurrent writes finish. The dependency index describes the last native target build. Rebuild that target after changing its exported types, module graph or compile settings.

Volumes without a usable NTFS journal still receive full content checks. Projects can span multiple drives. UECling rechecks all public include candidates on untracked drives and can still reuse verified engine lookups and native UHT headers on other drives. The plugin works without changing volume settings. On a failed edit the previous script generation stays available. The next attempt rechecks changes since the last successful directory inventory. See [Editor comparison switches](README.md#editor-comparison-switches) for one-shot scan verification and serial execution.

Automatic profiles track implementation work separately from the declarations already loaded in UE. Adding a plain helper .cpp or editing a template used only by implementations rebuilds affected objects and relinks the script DLL. A helper can include the reflected header using the same generated declarations. The registration check includes the actual declaration dependencies, compiler options, native module map contents, generated interface and reflection glue. Hand-authored profiles retain the conservative whole-profile check and the earlier, limited single-implementation migration rule.

For an automatically managed profile, a failed body-compatibility check can use a separate property migration plan. Edit the UPROPERTY declarations of **one existing script class per save**, with a single class in its header and stable package, base, non-property declarations, native inputs and ABI. Separate implementation files and immutable sibling types are allowed. Registration runs on the Editor game thread at a safe point. The engine can replace objects and classes. Reacquire references and field descriptors after the update. Native descendants, custom constructors and untracked storage restrict this path.

When live migration is unsafe, `migration_required` means that the new UClass and UScriptStruct definitions have been installed in a transient `/Script/UEClingSession_<ID>` package. Existing assets and objects still use the canonical definitions. Keep transient type paths out of saved assets. Each session image has its own registration records and may have separate global, function-local static and thread-local state. Registered images are retained for the lifetime of the process. Always destroy old values using their original type.

Migrate or reset affected overrides and retry. Resolve name collisions in loaded child Blueprints and edit any loaded variable nodes referencing a removed or retyped field first. Removing a field with live overrides or changing its type is blocked unless the supported int32/float conversion is exact for those values. Renaming is removal plus addition. This check cannot inspect unloaded assets. A `blueprint_errors` result means the new native class is installed and dependent Blueprints need attention. An unconfirmed, partially entered native registration reports `registration_incomplete` and restricts subsequent registrations to isolated session packages.

The experimental `UEClingSchemaOnly` USTRUCT marker is a declaration by the author that **no persistent value instances exist**. It is only for column definitions. It permits adding numeric or bool properties that grow the schema. Loaded reflected uses by value veto the change. Raw storage and opaque instances are not discoverable. See [the authoring guide](ScriptClasses.zh-CN.md) for the optional actor callback and restrictions.

Automatic discovery assembles a single script package under `Scripts`. Use one or more headers containing UCLASS or USTRUCT definitions. If the package has no authored .cpp, the service creates a private translation unit under Saved/UECling/HeaderUnits. Each reflected header needs its own final `.generated.h` include and a unique stem. Multiple such headers use a single UHT session. Give each .cpp file a distinct stem. See the [cross-header example](examples/NativeReflection/Widgets/ScriptBoard.h). Keep the project and reflected class names stable. The automatic package is `/Script/<ProjectName>Scripts`. The UE 5.9 service uses the target’s UHT for declarations beyond the original int32/float subset. See the [native example](examples/NativeReflection/ScriptRich.h) for containers, structs, delegates, events, and multi-argument methods. See the authoring guide for supported specifiers and migration examples. Arbitrary unreflected member state cannot be migrated generically.

The examples use the default `Scripts` folder. **Project Settings → Plugins → Cling → Script Files → Script Source Directory** changes automatic discovery, editor drafts, mirrors and native staging. Set a project-relative folder in `Config/DefaultCling.ini` under `[/Script/ClingRuntime.ClingSetting]`, for example `ScriptSourceDirectory=Gameplay/Abilities`. Move existing sources and update path-based assets separately, then restart the Editor. The reflected package name stays the same. The Editor sends its effective folder to the build service. Standalone tools read that project INI, and `CreateTypedProfile.py --scripts` takes precedence for that invocation.

An existing `Config/UEClingTypedScripts.json` is an explicit override. Its flags and watch roots win. The service never overwrites it. For maintainers who need to select a package manually, run the following from this tools directory with a matching worker.

```powershell
python CreateTypedProfile.py D:/Game/Game.uproject --worker D:/Host/bin/UEClingScriptCompiler.exe --scripts Scripts/MyPackage
```

Use `--header Scripts/Score.h` and optional repeated `--source` arguments for explicit selection, with the matching implementation first. `--module` keeps an existing reflected package name. The CLI defaults to fast debug information and accepts `--full-debug`. Use `--replace` only to refresh a generated override. Manually authored profiles keep their explicitly selected build flags and may use the standalone compiler/linker paths.

The build service stores the job profile, progress, log and structured result under `Saved/UECling/FileScripts/<job-id>`. The dependency graph and native caches live under `Saved/UECling/TypedActions-<Module>`. An automatic Win64 build may store `native-search-v1.bin` there so a new Editor can validate search results from the last successful build. Use `UECLING_PERSISTENT_SEARCH=off` to force fresh directory checks in a new process. Keep caches local to a project. A lost NTFS journal interval or an unverified directory forces fresh validation. An offline edit can invalidate a header even if its size and timestamp were restored.

```powershell
python BuildTypedScripts.py D:/Game/Saved/UECling/FileScripts/UEClingTypedScripts.json --affected Scripts/Score.cpp
python BuildTypedScripts.py D:/Game/Saved/UECling/FileScripts/UEClingTypedScripts.json --dependencies
```

These queries read the last successful graph. Failed builds keep it available. Header probes and include discovery have separate action logs. For the actual imported PCM set, inspect the successful job's module context and compiler dependency list.
