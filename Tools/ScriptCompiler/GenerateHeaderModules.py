"""Generate a candidate Clang module map for a sampled UE target."""
import argparse
from collections import deque
from functools import lru_cache
from graphlib import CycleError, TopologicalSorter
import hashlib
import json
from pathlib import Path
import re


MSVC_WINDOWS = Path(__file__).resolve().with_name("Preambles") / "MsvcCoreWindows.h"

# Shared with the private Editor surface TU. File-script maps can also be
# adopted by Editor clients, which may enter through any of these headers.
EDITOR_HEADERS = (
    ("Core", "CoreMinimal.h"),
    ("CoreUObject", "UObject/Object.h"),
    ("Engine", "Engine/World.h"),
    ("Engine", "GameFramework/Actor.h"),
    ("SlateCore", "Widgets/SWidget.h"),
    ("UMG", "Blueprint/UserWidget.h"),
)


@lru_cache(maxsize=2048)
def _library_layout(dll_path, name):
    """Cache path arithmetic only. The target and its ShortName can change on disk."""
    dll = Path(dll_path)
    win64 = next((p for p in dll.parents if p.name.casefold() == "win64"
                  and p.parent.name.casefold() == "binaries"), None)
    if win64 is None or ".." in dll.parts or not name or name in (".", "..") or Path(name).name != name:
        raise ValueError(f"Unexpected Win64 module DLL for {name}: {dll}")
    base = win64.parent.parent / "Intermediate/Build/Win64/x64/UnrealEditor/Development"
    folder = base / dll.parent.relative_to(win64)
    filename = dll.with_suffix(".lib").name
    normal = folder / name / filename
    return folder, filename, normal


def import_library_path(dll, name, *, search=None):
    """Use the target DLL's own engine or plugin root, including UBT's BinariesSubFolder."""
    folder, filename, normal = _library_layout(str(dll), name)
    if normal.is_file() or not folder.is_dir():
        return normal

    # UBT's JSON export omits ModuleRules.ShortName. It changes just the
    # intermediate directory. Match the exact filename and target, without
    # interpreting Build.cs or searching other plugins and configurations.
    candidates = search.library_candidates(folder, filename) if search is not None else None
    if candidates is None:
        candidates = sorted(p / filename for p in folder.iterdir() if (p / filename).is_file())
    if not candidates:
        return normal
    if len(candidates) != 1:
        raise ValueError(f"Ambiguous import library for {name}: " + ", ".join(map(str, candidates)))
    library, = candidates
    contents = library.read_bytes()
    if not contents.startswith(b"!<arch>\n") or dll.name.encode("utf-8") + b"\0" not in contents:
        raise ValueError(f"Import library does not identify {dll.name}: {library}")
    return library


def _core_imports_win32(contents):
    # Use the target import library, not the compiler running this script.
    # The two branches in MinimalWindowsApi.cpp cover the whole API family.
    return (contents.startswith(b"!<arch>\n") and b"__IMPORT_DESCRIPTOR_" in contents
            and b"__imp_?GetCurrentThreadId@Windows@@" not in contents)


@lru_cache(maxsize=4)
def _cached_win32_imports(library, digest):
    contents = library.read_bytes()
    if hashlib.sha256(contents).hexdigest() != digest:
        raise ValueError(f"Core import library changed during discovery: {library}")
    return _core_imports_win32(contents)


def uses_win32_imports(target, build=None):
    """A Clang-built Core can provide the real wrappers even on Win64."""
    core = target["Modules"].get("Core")
    if not core or target.get("Platform") != "Win64" or target.get("Configuration") != "Development":
        return False
    if not (Path(core["Directory"]) / "Public/Microsoft/MinimalWindowsApi.h").is_file():
        return False
    dll = next((Path(b["File"]) for b in target.get("Binaries", [])
                if b["Type"] == "DynamicLinkLibrary" and "Core" in b["Modules"]), None)
    if not dll or dll.parent.name != "Win64" or not dll.is_file():
        return False
    library = import_library_path(dll, "Core")
    if not library.is_file():
        return False
    if build is None:
        return _core_imports_win32(library.read_bytes())
    build.binary_paths.add(library)
    return _cached_win32_imports(library, build.file_hash(library))


def textual_reason(path, *, extensions=(".h",)):
    name = path.name
    if path.suffix.lower() not in extensions or name.endswith(".generated.h"):
        return "implementation or generated include"
    if re.match(r"^(Allow|Hide|PreWindows|PostWindows|Push|Pop)", name):
        return "preprocessor state"
    source = path.read_text(encoding="utf-8-sig", errors="replace")
    if "HEADER_UNIT_" in source and re.search(r"\bHEADER_UNIT_(SKIP|UNSUPPORTED)\b", source):
        return "header unit marker"
    if not re.search(r"^\s*#\s*pragma\s+once\b", source, re.M):
        return "no pragma once"
    return None


def public_dependencies(modules, names):
    pending = deque(names)
    seen = set()
    while pending:
        name = pending.popleft()
        if name not in seen:
            seen.add(name)
            yield name
            pending.extend(modules[name]["PublicDependencyModules"])


def trace_includes(trace):
    yield from parse_includes(trace.read_text(encoding="utf-8", errors="replace"))


def parse_includes(text, *, resolve_parents=False):
    # A -H trace also lists skipped inclusions, often thousands of repeats.
    # Preserve every edge and its exact spelling. Never cache a filesystem
    # resolution through "..", which may traverse a junction.
    paths = {}
    for line in text.splitlines():
        match = re.fullmatch(r"(\.+) (.+)", line)
        if match:
            spelling = match[2]
            path = paths.get(spelling)
            if path is not None:
                yield len(match[1]), path
                continue
            path = Path(spelling)
            # A successful Clang script scan may retain relative includes
            # such as Widgets/../Base.h. Resolve only real absolute inputs.
            # Do not relax module-map traces or unresolved include lookup.
            resolve = resolve_parents and ".." in path.parts
            if resolve and path.is_absolute():
                path = path.resolve(strict=True)
            if not path.is_absolute() or ".." in path.parts:
                raise ValueError(f"Use absolute, normalized include paths: {path}")
            if not resolve and len(paths) < 8192:
                paths[spelling] = path
            yield len(match[1]), path


PROPERTY_FALLBACK = "delegate or weak pointer instantiation in PropertyEditor"
PROPERTY_HEADERS = {"API": "PropertyEditorModule.h", "Helpers": "PropertyCustomizationHelpers.h"}


def property_preambles(project):
    """Keep the spelling stable for project and out-of-tree drivers."""
    base = Path(__file__).resolve().with_name("ModuleHeaders")
    installed = project / "Plugins/UECling/Tools/ScriptCompiler/ModuleHeaders"
    result = {}
    for sub in PROPERTY_HEADERS:
        file = base / f"PropertyEditor{sub}.h"
        if not file.is_file():
            return {}
        other = installed / file.name
        if other.is_file() and other.read_bytes() == file.read_bytes():
            file = other.resolve(strict=True)
        result[sub] = file
    return result


def property_boundary(target, direct, entries, original, includes, preambles):
    """Return the two explicit entries only for the observed toolkit boundary."""
    peers = {"Core", "CoreUObject", "Engine", "WidgetRegistration", "UnrealEd"}
    if (not preambles or not peers <= entries.keys() or "SlateCore" in entries
            or target["Platform"] != "Win64" or not target["Name"].endswith("Editor")):
        return {}

    def public(name, file):
        return Path(target["Modules"][name]["Directory"]) / "Public" / file

    api, helpers = [public("PropertyEditor", file) for file in PROPERTY_HEADERS.values()]
    view = public("PropertyEditor", "IDetailsView.h")
    material = public("Engine", "Materials/MaterialInterface.h")
    toolkit = public("UnrealEd", "Toolkits/BaseToolkit.h")
    builder = public("WidgetRegistration", "ToolkitBuilder.h")
    # The toolkit must already supply the details-view definitions. Do not
    # claim that header again, or add a new implicit dependency on the toolkit.
    if (material.as_posix() not in entries["Engine"]
            or toolkit.as_posix() not in entries["UnrealEd"]
            or builder.as_posix() not in entries["WidgetRegistration"]
            or view not in includes.get(builder, ())
            or view not in includes.get(api, ())
            or not {toolkit, api, helpers} <= set(direct)
            or set(map(Path, original)) - {api, helpers, view}
            or any(original.get(h.as_posix()) != ["<TU>"] for h in (api, helpers))
            or any(h in direct and direct.index(h) < direct.index(toolkit) for h in (api, helpers, view))):
        return {}

    # Do not make Engine visible to scripts that had not already imported
    # it before the first property-editor include.
    first_property = next(i for i, h in enumerate(direct) if h in (api, helpers, view))
    if not any(h.as_posix() in entries["Engine"] for h in direct[:first_property]):
        return {}

    def reachable(roots):
        pending = list(roots)
        seen = set(pending)
        while pending:
            for child in includes.get(pending.pop(), ()):
                if child not in seen:
                    seen.add(child)
                    pending.append(child)
        return seen

    if builder not in reachable([toolkit]) or material not in reachable([helpers]):
        return {}
    # Adding either pre-import must not create a cycle or change the imports
    # of a previously independent PCM through a chain of textual headers.
    if {api, helpers} & reachable(Path(h) for paths in entries.values() for h in paths):
        return {}
    return {sub: [preambles[sub].as_posix(), public("PropertyEditor", file).as_posix()]
            for sub, file in PROPERTY_HEADERS.items()}


def select_textual_modules(target, entries, includes):
    """Select textual boundaries from the actual includes of this translation unit."""
    omitted = {}
    editor_widget = False
    if target.get("Platform") == "Win64":
        def observed(module, header):
            entry = target["Modules"].get(module)
            return entry and Path(entry["Directory"]) / "Public" / header in includes

        # In the Win64 UE 5.9 / Clang 22 combination, these instantiations
        # cannot see a definition in a third PCM. Keep the responsible
        # boundary textual only when the affected headers are actually used.
        # Slate can include Events.h textually even when the translation unit
        # does not own a separate SlateCore PCM.
        if ("InputCore" in entries and ("SlateCore" in entries or "Slate" in entries)
                and observed("SlateCore", "Input/Events.h")):
            omitted["InputCore"] = "FKey in SlateCore's TSet<FKey>"
        # FSpline's inline special members instantiate Core's TDefaultDelete.
        # In a separately imported GeometryCore PCM Clang cannot reach
        # TSplineInterface at that point. Keep the definition in the Engine
        # translation unit only on the actual cross-module include edge.
        if "Engine" in entries and "GeometryCore" in entries:
            spline = Path(target["Modules"]["Engine"]["Directory"]) / "Classes/Curves/Spline.h"
            interface = Path(target["Modules"]["GeometryCore"]["Directory"]) / "Public/Splines/SplineInterfaces.h"
            if interface in includes.get(spline, ()):
                omitted["GeometryCore"] = "TSplineInterface in FSpline's TUniquePtr"
        # UIAction executes a Core TDelegate returning ECheckBoxState.
        # Building the Slate and SlateCore PCMs separately makes the enum
        # unreachable at that instantiation even without PropertyEditor.
        if "Slate" in entries and "SlateCore" in entries:
            action = Path(target["Modules"]["Slate"]["Directory"]) / "Public/Framework/Commands/UIAction.h"
            check_state = Path(target["Modules"]["SlateCore"]["Directory"]) / "Public/Styling/SlateTypes.h"
            if check_state in includes.get(action, ()):
                omitted["SlateCore"] = "ECheckBoxState in Slate's FGetActionCheckState"
        if "PropertyEditor" in entries and (
                ("SlateCore" in entries and observed("Slate", "Framework/Commands/UIAction.h")) or
                ("CoreUObject" in entries and observed("SlateCore", "Types/ReflectionMetadata.h"))):
            omitted["PropertyEditor"] = PROPERTY_FALLBACK
        # PropertyEditor can stay textual while UIAction still imports an
        # independent SlateCore PCM. In that PCM ReflectionMetadata constructs
        # TWeakObjectPtr<UClass> without visibility of the weak pointer definition.
        if "CoreUObject" in entries and observed("SlateCore", "Types/ReflectionMetadata.h"):
            # Editor mode registration can reach the same metadata without
            # PropertyEditor. If SlateCore is already textual, a standalone
            # SWidgetSwitcher can become the site of the instantiation.
            mode = observed("UnrealEd", "EdMode.h")
            if "SlateCore" in entries and (mode or observed("PropertyEditor", "PropertyEditorModule.h")):
                omitted["SlateCore"] = "FWeakObjectPtr in SlateCore's FReflectionMetaData"
            if mode and "Slate" in entries:
                public = Path(target["Modules"]["Slate"]["Directory"]) / "Public"
                editor_widget = (public / "Widgets/Layout/SWidgetSwitcher.h").as_posix() in entries["Slate"]
        for name in omitted:
            del entries[name]

    # UBT dependencies alone miss reverse includes. Find cycles among
    # mapped headers even when a textual or generated file is in between.
    while True:
        owners = {Path(path): name for name, headers in entries.items() for path in headers}
        graph = {}
        for name, headers in entries.items():
            imports = set()
            pending = list(map(Path, headers))
            seen = set(pending)
            while pending:
                for child in includes.get(pending.pop(), ()):
                    if child in seen:
                        continue
                    seen.add(child)
                    owner = owners.get(child)
                    if owner is None:
                        pending.append(child)  # follow generated or otherwise textual intermediaries
                    elif owner != name:
                        imports.add(owner)
            graph[name] = sorted(imports)
        try:
            TopologicalSorter(graph).prepare()
            # Even in a larger Slate PCM containing UIAction, the switcher
            # can instantiate a weak pointer from textual SlateCore. Do this
            # after resolving cycles: if CoreUObject is now textual too, the
            # definition is reachable and we can still reuse Slate.
            if editor_widget and "Slate" in entries and "CoreUObject" in entries:
                omitted["Slate"] = "FWeakObjectPtr in SWidgetSwitcher's FReflectionMetaData"
                del entries["Slate"]
                continue
            return omitted
        except CycleError as error:
            # graphlib follows dependents. Report the actual include order.
            cycle = list(reversed(error.args[1]))

        def priority(name):
            # Preserve the Core Windows linkage and CoreUObject reflection
            # preludes, then prefer the headers the script explicitly included.
            direct = sum("<TU>" in parents for parents in entries[name].values())
            return name == "Core", name == "CoreUObject", direct, len(entries[name]), name

        discard = min(cycle[:-1], key=priority)
        omitted[discard] = "include cycle: " + " -> ".join(cycle)
        del entries[discard]
        # Re-evaluate after each removal. Its headers now transmit includes
        # textually, possibly connecting two remaining modules.


def windows_preamble(project, source=MSVC_WINDOWS):
    """Use the project's stable spelling only for byte-identical compatibility headers."""
    installed = project / "Plugins/UECling/Tools/ScriptCompiler/Preambles" / source.name
    if installed == source or not installed.is_file():
        return source
    installed = installed.resolve(strict=True)
    if installed == source:
        return source
    data = source.read_bytes()
    if installed.read_bytes() != data:
        return source
    # Quoted includes search the preamble's own directory before -I paths.
    # Do not redirect even identical bytes if the local lookup can diverge.
    for spelling in re.findall(rb'^\s*#\s*include\s*"([^"]+)"', data, re.M):
        name = spelling.decode("utf-8")
        if any((path.parent / name).exists() for path in (source, installed)):
            return source
    return installed


def render_map(entries, deps, *, header_sizes, explicit=None):
    def declaration(path):
        # Byte sizes for lazy lookup never replace content checks.
        attr = f" {{ size {Path(path).stat().st_size} }}" if header_sizes else ""
        return f'header "{path}"{attr}'

    lines = []
    for name, headers in entries.items():
        lines.append(f"module UE{name} {{")
        if explicit and name in explicit:
            for sub, files in explicit[name].items():
                lines.append(f"  explicit module {sub} {{")
                lines.extend("    " + declaration(path) for path in files)
                lines.extend(["    export *", "  }"])
        else:
            lines.extend(f"  use UE{other}" for other in deps[name])
            lines.extend("  " + declaration(path) for path in headers)
            lines.append("  export *")
        lines.append("}")
    return "\n".join(lines) + "\n"


def add_required_headers(target, selected, roots, candidates, *, with_ue_reflection=None, win32_imports=None,
                         preamble=MSVC_WINDOWS):
    """Apply the existing ABI and reflection preambles to any discovery policy."""
    if win32_imports is None:
        win32_imports = uses_win32_imports(target)
    if win32_imports and "Core" in selected:
        public = Path(selected["Core"]["Directory"]) / "Public"
        # An implicit PCM has its own preprocessor. The compatibility header
        # must come before *any* Core entry that could include Windows headers.
        # Claim both public spellings so a later direct include imports the
        # very same declarations instead of parsing them again as text.
        original = public / "Microsoft/MinimalWindowsApi.h"
        redirect = public / "Windows/MinimalWindowsApi.h"
        ordered = [preamble, original]
        if redirect.is_file():
            ordered.append(redirect)
        first = {path: {"<Win64 Core>"} for path in ordered}
        for path, parents in candidates["Core"].items():
            first.setdefault(path, set()).update(parents)
        candidates["Core"] = first

    if with_ue_reflection is None:
        with_ue_reflection = "CoreUObject" in selected
    if with_ue_reflection:
        # A trace of handwritten sources alone can leave TextProperty.h
        # outside the PCM that owns Class.h. On the MS ABI a later textual
        # UStruct redeclaration can then lack the member-pointer ABI attribute.
        public = next((root for root, name in roots.items()
                       if name == "CoreUObject" and root.name == "Public"), None)
        if public is None:
            raise ValueError("UE reflection requires CoreUObject with a Public include root")
        # The single-class defaults path also instantiates templates from
        # these headers. Keep the actual registration prelude in the same
        # module as Class.h, including on projects that never include UMG.
        # GeneratedCppIncludes also sees Object.h. Claim it explicitly so that
        # a consumer reached through private dependencies (e.g. EditorSubsystem)
        # imports the same declaration instead of textually redeclaring UObject.
        for filename in ("GeneratedCppIncludes.h", "Object.h", "GarbageCollection.h", "Reload.h",
                         "PropertyAccessUtil.h", "UObjectHash.h"):
            header = public / "UObject" / filename
            if filename != "GeneratedCppIncludes.h" and not header.is_file():
                continue
            if not header.is_file() or textual_reason(header):
                raise ValueError(f"Missing or ineligible UE reflection header: {header}")
            candidates["CoreUObject"].setdefault(header, set()).add("<UE reflection>")


def generate(target, modules, traces, *, with_ue_reflection=None, transitive=False, win32_imports=None,
             automatic=False, header_sizes=True, preamble=MSVC_WINDOWS, property_headers=None):
    """Use Clang -H -fshow-skipped-includes from a textual compile, without PCH."""
    selected = {}
    roots = {}
    for name in modules:
        if not re.fullmatch(r"[A-Za-z_]\w*", name) or name in selected:
            raise ValueError(f"Invalid or duplicate module {name}")
        entry = target["Modules"][name]
        if entry["Type"] != "CPlusPlus":
            raise ValueError(f"Expected C++ module {name}")
        directory = Path(entry["Directory"])
        for root in map(Path, entry["PublicIncludePaths"]):
            if root.parent == directory and root.name in {"Public", "Classes"}:
                if root in roots:
                    raise ValueError(f"Ambiguous ownership of {root}")
                roots[root] = name
        selected[name] = entry

    deps = {}
    for name, entry in selected.items():
        # A public header may include a module that is only reachable through
        # another public dependency. Do not expose the private search paths.
        allowed = (public_dependencies(target["Modules"], [name]) if transitive
                   else entry["PublicDependencyModules"])
        deps[name] = sorted((set(allowed) & selected.keys()) - {name})
    # Ownership depends on the nearest public root in this selection. A
    # directory can have a different owner in the next generated map.
    @lru_cache(maxsize=4096)
    def owner_for(directory):
        if directory in roots:
            return roots[directory]
        return next((roots[p] for p in directory.parents if p in roots), None)

    candidates = {name: {} for name in selected}
    includes = {}
    direct = []
    editor_entries = {root / spelling: name for name, spelling in EDITOR_HEADERS
                      for root, module in roots.items() if module == name} if automatic else {}
    nested_entries = {}
    for trace in traces:
        stack = [None]
        files = [None]
        for depth, path in trace_includes(trace):
            if depth > len(stack):
                raise ValueError(f"Missing include parent in {trace} at depth {depth} for {path}")
            del stack[depth:]
            if automatic:
                del files[depth:]
                if files[-1] is not None:
                    includes.setdefault(files[-1], set()).add(path)
                else:
                    direct.append(path)
                files.append(path)
            parent = stack[-1]
            owner = owner_for(path.parent)
            # Keep the consumer through intermediary generated and unmapped headers.
            stack.append(owner or parent)
            if owner and (not parent or owner in deps[parent]):
                candidates[owner].setdefault(path, set()).add(parent or "<TU>")
            elif owner and owner == parent and editor_entries.get(path) == owner:
                nested_entries[path] = owner

    # Entering a transitive header as text can import its own PCM half way
    # through (e.g. World.h), duplicating the generated declarations. Keep
    # original entry order and promote only observed same-module edges. Never
    # claim another module's inputs or introduce unobserved headers.
    for path, owner in nested_entries.items():
        if candidates[owner]:
            candidates[owner].setdefault(path, {"<Editor surface>"})

    add_required_headers(target, selected, roots, candidates, with_ue_reflection=with_ue_reflection,
                         win32_imports=win32_imports, preamble=preamble)

    entries = {}
    excluded = {}
    for name, paths in candidates.items():
        entries[name] = {}
        for path, parents in paths.items():
            reason = textual_reason(path)
            if reason:
                excluded[path.as_posix()] = reason
                continue
            entries[name][path.as_posix()] = sorted(parents)
        if not entries[name]:
            raise ValueError(f"No eligible public includes for {name}")
    original = entries.get("PropertyEditor", {})
    omitted = select_textual_modules(target, entries, includes) if automatic else {}
    explicit = {}
    if omitted.get("PropertyEditor") == PROPERTY_FALLBACK and property_headers:
        parts = property_boundary(target, direct, entries, original, includes, property_headers)
        if parts:
            omitted.pop("PropertyEditor")
            explicit["PropertyEditor"] = parts
            entries["PropertyEditor"] = {h: original.get(h, ["<module import>"])
                                         for pair in parts.values() for h in pair}
            for path in original.keys() - entries["PropertyEditor"].keys():
                excluded[path] = "toolkit details view remains textual"
    for name, reason in omitted.items():
        for path in candidates[name]:
            excluded.setdefault(path.as_posix(), reason)
    deps = {name: [d for d in deps[name] if d in entries] for name in entries}
    if explicit:
        # Existing modules do not gain imports of the new explicit submodules.
        for name in deps:
            deps[name] = [dep for dep in deps[name] if dep not in explicit]
        deps["PropertyEditor"] = ["Engine", "WidgetRegistration"]
    plain = render_map(entries, deps, header_sizes=False, explicit=explicit)
    mapping = render_map(entries, deps, header_sizes=True, explicit=explicit) if header_sizes else plain
    info = dict(target=target["Name"], platform=target["Platform"],
                configuration=target["Configuration"], public_dependencies=deps,
                header_sizes=header_sizes, declarations_sha256=hashlib.sha256(plain.encode("utf-8")).hexdigest(),
                entries=entries, textual=excluded, textual_modules=omitted)
    if explicit:
        info["explicit_submodules"] = explicit
    return mapping, info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ubt", type=Path, required=True, help="UBT JsonExport target file")
    parser.add_argument("--modules", nargs="+", required=True)
    parser.add_argument("--traces", type=Path, nargs="+", required=True)
    parser.add_argument("--transitive", action="store_true",
                        help="Also consider observed includes of transitively public modules")
    reflection = parser.add_mutually_exclusive_group()
    reflection.add_argument("--with-ue-reflection", action="store_true", default=None,
                            help="Require CoreUObject and its reflection header (automatic with CoreUObject)")
    reflection.add_argument("--without-ue-reflection", dest="with_ue_reflection", action="store_false",
                            help="Use only observed entries for module boundary experiments")
    parser.add_argument("--header-sizes", action=argparse.BooleanOptionalAction, default=True,
                        help="Provide byte sizes for lazy Clang header lookup (default: enabled)")
    parser.add_argument("--output", type=Path, required=True, help="module.modulemap")
    args = parser.parse_args()
    target = json.loads(args.ubt.read_text(encoding="utf-8-sig"))
    mapping, report = generate(target, args.modules, args.traces,
                               with_ue_reflection=args.with_ue_reflection, transitive=args.transitive,
                               header_sizes=args.header_sizes)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    for path, content in [(args.output, mapping),
                          (args.output.with_suffix(".owners.json"), json.dumps(report, indent=2) + "\n")]:
        data = content.encode("utf-8")
        if not path.exists() or path.read_bytes() != data:
            tmp = path.with_suffix(path.suffix + ".tmp")
            tmp.write_bytes(data)
            tmp.replace(path)


if __name__ == "__main__":
    main()
