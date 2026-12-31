"""Generate the Win64 typed asset profile from a built Editor target and its plugin export."""

import argparse
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import re
import sys

from BuildIncremental import digest, ue_layout_options, write_json
from EditorTargetPaths import engine_move, read_manifest
from ResolveUeModules import export_digest, load_index
from ScriptSourceRoot import source_folder
from Win64Toolchain import resolve_sdk_paths, sdk_paths


def _reflected_headers(directory):
    headers = []
    for header in sorted(directory.rglob("*.h")):
        if header.name.casefold().endswith(".generated.h"):
            continue
        # UHT accepts both include delimiters and compares the generated filename ignoring case.
        generated = re.escape(header.stem) + r'\.generated\.h'
        pattern = rf'^[ \t]*#[ \t]*include[ \t]*(?i:"{generated}"|<[ \t]*{generated}[ \t]*>)'
        if re.search(pattern, header.read_text(encoding="utf-8-sig"), re.M):
            headers.append(header)
    return headers


def discover_sources(directory):
    """Keep the legacy single-header API unambiguous."""
    return _single_header(directory, _reflected_headers(directory))


def _single_header(directory, headers):
    if len(headers) != 1:
        raise ValueError(f"Expected one typed header in {directory}, found {len(headers)}. Select --header explicitly")
    header, = headers
    first = header.with_suffix(".cpp")
    if not first.is_file():
        raise ValueError(f"No matching implementation for {header}. Select --header and --source explicitly")
    return header, [first, *(p for p in sorted(directory.rglob("*.cpp"))
                             if p != first and not p.name.endswith(".generated.cpp"))]


def discover_package(directory):
    """One DLL and registration unit, potentially several UHT headers."""
    headers = _reflected_headers(directory)
    if not headers:
        header, sources = _single_header(directory, headers)
        return header, sources, []
    from NativeUht import validate_header_names
    validate_header_names(headers)
    from TypedReflectionDiscovery import _tokens
    # Prefer a real implementation TU. A struct-only package has no entry
    # UClass, and an entirely header-only package needs no authored .cpp.
    kinds = {p: {t.text for t in _tokens(p.read_text(encoding="utf-8-sig"))
                 if t.kind == "identifier" and t.text in ("UCLASS", "USTRUCT")} for p in headers}
    # A generated Blueprint function library must never displace a user's
    # primary class, including one declared entirely in a header.
    library = directory / "UEClingGenerated/ClingScriptStructLibrary.h"

    def priority(path):
        kind = 0 if "UCLASS" in kinds[path] else 1 if "USTRUCT" in kinds[path] else 2
        return kind, path == library, not path.with_suffix(".cpp").is_file()

    owner = min(headers, key=priority)
    first = owner.with_suffix(".cpp")
    sources = [p for p in sorted(directory.rglob("*.cpp")) if not p.name.endswith(".generated.cpp")]
    if first in sources:
        sources.remove(first)
        sources.insert(0, first)
    return owner, sources, [p for p in headers if p != owner]


def header_unit(project, module, header):
    """The registration action needs an owner even in a project with no implementation files."""
    path = project / "Saved" / "UECling" / "HeaderUnits" / module / "UEClingHeaderUnit.cpp"
    return path, f'#include "{(project / header).as_posix()}"\n'.encode("utf-8")


def shared_defines(path, base_modules):
    # Only replay object-like UBT definitions. Includes, conditionals, token
    # pasting, line continuations etc. cannot be translated safely to -D.
    args = []
    for number, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("//") or line == "#pragma once":
            continue
        match = re.fullmatch(r"#define\s+([A-Za-z_]\w*)\s+(\S+)", line)
        if not match or line.endswith("\\") or "//" in line or "/*" in line:
            raise ValueError(f"Unsupported shared definition at {path}:{number}")
        macro, value = match.groups()
        if value == "DLLIMPORT" and macro.endswith("_API"):
            continue  # Reconstruct import macros for the selected public closure only.
        args.append(f"-D{macro}={value}")
    for name in base_modules:
        args.extend(f"-D{name.upper()}{suffix}=DLLIMPORT" for suffix in ("_API", "_NON_ATTRIBUTED_API"))
    return args


@lru_cache(maxsize=1)
def editor_target(export):
    target = json.loads(export)
    return Path(target["ProjectFile"]), target["Name"], target["Modules"]["Core"]["Directory"]


def editor_inputs(project_file, worker, *, engine_dir=None):
    """Read one built Win64 Editor target without requiring or creating script files."""
    project_file = project_file.resolve(strict=True)
    project = project_file.parent
    plugin = project / "Plugins/UECling"
    ubt = plugin / "ModuleBuildInfos.json"
    export = ubt.read_bytes()
    exported_project, name, core = editor_target(export)
    if exported_project != project_file:
        raise ValueError(f"Regenerate the UBT export for {project_file}")
    if not re.fullmatch(r"\w+Editor", name):
        raise ValueError("Expected an Editor target name")
    build = project / "Intermediate/Build/Win64"
    uht = build / name / f"{name}.uhtmanifest"
    manifest = uht.read_bytes()
    move, identities = engine_move(project, plugin, core, read_manifest(manifest), engine_dir)
    modules = dict(ubt=str(ubt), uht=str(uht), header_modules=True)
    if move:
        modules["engine_move"] = list(move)
    index = load_index(export, manifest, move) if move else load_index(export, manifest)
    definitions = build / f"x64/{name}/Development/Engine/SharedDefinitions.Engine.Cpp20.h"
    response = build / "x64/UnrealEditor/Development" / project_file.stem / (project_file.stem + ".Shared.rsp")
    resource, = [p for p in (plugin / "Source/ThirdParty/ClingLibrary/LLVM/lib/clang").iterdir()
                 if (p / "include").is_dir()]
    response_bytes = response.read_bytes()
    settings = response_bytes.decode("utf-8-sig")
    system, crt, kernel = resolve_sdk_paths(response, settings, plugin)
    system.insert(0, resource / "include")
    # Bootstrap only what the UObject generator itself needs.
    native = ["Launch", "Core", "AutoRTFM", "TraceLog", "CoreUObject"]
    roots = [Path(p) for n in native[:-1] for p in index.modules[n]["PublicIncludePaths"]]
    roots += [Path(p) for n in ("AtomicQueue", "BLAKE3", "xxhash") for p in index.modules[n]["PublicSystemIncludePaths"]]
    roots += [Path(p) for p in index.modules["CoreUObject"]["PublicIncludePaths"]]
    roots.append(Path(index.generated["CoreUObject"]))
    for path in [*roots, *system, *map(Path, crt.values())]:
        if not path.is_dir():
            raise ValueError(f"Missing target search directory: {path}")
    for path in [worker, worker.with_name("clangCppInterOp.dll"), kernel]:
        if not path.is_file():
            raise ValueError(f"Missing build input: {path}")
    arguments = [
        "-std=c++20", "-march=native", "-Wno-invalid-constexpr", "-Wno-inconsistent-missing-override",
        "-Wno-invalid-offsetof", "-Wno-deprecated-enum-enum-conversion", "-Wno-switch",
        "-Wno-tautological-undefined-compare", "-Wno-gnu-string-literal-operator-template",
        "-Wno-unused-value", "-Wno-missing-template-arg-list-after-template-kw",
        "-fms-compatibility", "-fms-extensions", "-fno-threadsafe-statics", "-gcodeview", "-g2",
        "-resource-dir", resource.as_posix(), "-Xclang", "-fincremental-extensions",
        *shared_defines(definitions, native), "-fno-lto", "-fno-delayed-template-parsing",
    ]
    arguments.extend(ue_layout_options(settings))
    plan = dict(
        version=1, directory="..", python=sys.executable, worker=str(worker.resolve()),
        inputs=[str(definitions), str(response)],
        win64_dynamic_crt=crt, win64_usn_cache=True, win64_header_journal=True,
        win64_header_usn_roots=list(map(str, roots + system)),
        win64_ue_modules=modules,
        target_inputs={str(ubt): export_digest(export), str(uht): export_digest(manifest),
                       **{str(path): hashlib.sha256(data).hexdigest() for path, data in identities.items()},
                       str(definitions): digest(definitions), str(response): hashlib.sha256(response_bytes).hexdigest()},
    )
    node = dict(arguments=arguments, include_dirs=list(map(str, roots)), system_include_dirs=list(map(str, system)))
    return plan, node, index, kernel


def create(project_file, worker, header, sources, *, module=None, fast=True, additional_headers=(), automatic=False,
           engine_dir=None, script_root=Path("Scripts")):
    project_file = project_file.resolve(strict=True)
    project = project_file.parent
    plan, node, index, kernel = editor_inputs(project_file, worker, engine_dir=engine_dir)
    arguments = node["arguments"]
    # Content-backed Script Structs expose "Game/Folder/Name.h" from any TU.
    # Quoted includes only. Do not add every asset directory to the UE search path.
    # A managed package may acquire its first mirror while the Editor is open.
    # Keep the quoted lookup order stable across that transition.
    if automatic or (project / script_root / "Game").is_dir() or (project / script_root / "UEClingStructs").is_dir():
        arguments.extend(["-iquote", (project / script_root).as_posix()])
    if fast:
        arguments.append("-gmodules")
    module = module or project_file.stem + "Scripts"
    if not re.fullmatch(r"[A-Za-z_]\w*", module):
        raise ValueError("Invalid script package name")
    header = (project / header).resolve(strict=True).relative_to(project)
    anchor = None
    if (automatic or not sources) and not (project / header).with_suffix(".cpp").is_file():
        # Only the driver owns this TU. Do not create, alter or watch a file
        # in Scripts for a declaration that has no implementation file.
        anchor, content = header_unit(project, module, header)
        anchor.parent.mkdir(parents=True, exist_ok=True)
        if not anchor.exists() or anchor.read_bytes() != content:
            anchor.write_bytes(content)
        sources = [anchor, *(sources or ())]
    objects = []
    for path in sources or [header.with_suffix(".cpp")]:
        path = (project / path).resolve(strict=True).relative_to(project)
        objects.append(dict(id=path.stem, source=path.as_posix(), arguments=list(arguments),
                            include_dirs=list(node["include_dirs"]), system_include_dirs=list(node["system_include_dirs"])))
    ids = [node["id"] for node in objects]
    if (len({s.lower() for s in [*ids, "registration"]}) != len(ids) + 1
            or not all(re.fullmatch(r"[A-Za-z0-9_-]+", s) for s in ids)):
        raise ValueError("Expected unique source stems suitable for object IDs")
    additional = [(project / p).resolve(strict=True).relative_to(project) for p in additional_headers]
    registration = dict(id="registration", module=module, header=header.as_posix(), objects=[ids[0]])
    if additional:
        registration["additional_headers"] = [p.as_posix() for p in additional]
    watched = dict.fromkeys([header.parent, *(p.parent for p in additional),
                             *(Path(n["source"]).parent for n in objects if project / n["source"] != anchor)])
    return dict(
        **plan,
        **({"win64_editor_pcm_cache": "Saved/UECling/NativeEditor/Win64_Editor/cache"} if automatic else {}),
        **({"script_root": script_root.as_posix()} if script_root.as_posix() != "Scripts" else {}),
        cache=f"Saved/UECling/TypedActions-{module}", watch=True, source_roots=[v.as_posix() for v in watched],
        objects=objects,
        typed_headers=[registration],
        links=[dict(id=module, objects=[*ids, "registration"], arguments=["/OPT:REF", "/OPT:NOICF", "/threads:1"],
                    libraries=[index.library("Core"), index.library("CoreUObject"), str(kernel)])],
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("project", type=Path)
    parser.add_argument("--worker", type=Path, required=True)
    parser.add_argument("--engine-dir", type=Path, help="active Engine folder for a relocated installed build")
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument("--header", type=Path, help="choose a project-relative UCLASS or USTRUCT header")
    inputs.add_argument("--scripts", type=Path, help="override the project's Script Source Directory")
    parser.add_argument("--source", type=Path, action="append", help="implementation first, then optional extra sources")
    parser.add_argument("--module", help="script package name, defaults to <Project>Scripts")
    debug = parser.add_mutually_exclusive_group()
    debug.add_argument("--fast-debug", action="store_true", default=True,
                       help="use -gmodules to keep script builds small (default)")
    debug.add_argument("--full-debug", dest="fast_debug", action="store_false",
                       help="include standalone type details for UE types in the PDB")
    parser.add_argument("--replace", action="store_true", help="replace an existing generated profile")
    args = parser.parse_args()
    path = args.project.resolve().parent / "Config/UEClingTypedScripts.json"
    if path.exists() and (not args.replace or "target_inputs" not in json.loads(path.read_text(encoding="utf-8-sig"))):
        parser.error(f"Refusing to replace {path} without --replace and a generated profile")
    if args.source and not args.header:
        parser.error("--source requires --header")
    additional = []
    automatic = not args.header
    root = args.project.resolve().parent
    if args.scripts and args.scripts.is_absolute():
        args.scripts = args.scripts.relative_to(root)
    relative = source_folder(root, args.scripts)
    if automatic:
        directory = (root / relative).resolve(strict=True)
        args.header, args.source, additional = discover_package(directory)
    profile = create(args.project, args.worker, args.header, args.source, module=args.module, fast=args.fast_debug,
                     additional_headers=additional, automatic=automatic, engine_dir=args.engine_dir, script_root=relative)
    path.parent.mkdir(parents=True, exist_ok=True)
    write_json(path, profile)
    print(path)


if __name__ == "__main__":
    main()
