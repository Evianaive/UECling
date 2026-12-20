"""Generate the Win64 typed asset profile from a built Editor target and its plugin export."""

import argparse
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import re
import sys

from BuildIncremental import digest, ue_layout_options, write_json
from ResolveUeModules import export_digest, load_index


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
    kinds = {p: {t.text for t in _tokens(p.read_text(encoding="utf-8-sig"))
                 if t.kind == "identifier" and t.text in ("UCLASS", "USTRUCT")} for p in headers}
    # A generated companion must not change the primary class of a user's
    # installed script package merely because its path sorts earlier.
    library = directory / "UEClingGenerated/ClingScriptStructLibrary.h"
    owners = [p for p in headers if "UCLASS" in kinds[p] and p.with_suffix(".cpp").is_file()]
    owner = next((p for p in owners if p != library), library if library in owners else None)
    if owner is None and not any("UCLASS" in values for values in kinds.values()):
        owner = next((p for p in headers if "USTRUCT" in kinds[p]), None)
    if owner is None:
        if len(headers) == 1:
            header, sources = _single_header(directory, headers)
            return header, sources, []
        raise ValueError(f"Expected a UCLASS header and matching .cpp in {directory}")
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


def sdk_paths(response, *, contents=None):
    if contents is None:
        contents = response.read_text(encoding="utf-8-sig")
    paths = [Path(p) for p in re.findall(r'^/external:I\s+"([^"]+)"\s*$',
                                        contents, re.M) if Path(p).is_absolute()]
    vc, = [p for p in paths if p.name.lower() == "include" and p.parent.parent.name.lower() == "msvc"]
    ucrt, = [p for p in paths if p.name.lower() == "ucrt" and p.parent.parent.name.lower() == "include"]
    windows = ucrt.parents[2] / "Lib" / ucrt.parent.name
    system = [vc, *(ucrt.parent / name for name in ("ucrt", "shared", "um", "winrt"))]
    crt = dict(vc_lib_dir=str(vc.parent / "lib/x64"), ucrt_lib_dir=str(windows / "ucrt/x64"))
    return system, crt, windows / "um/x64/kernel32.lib"


@lru_cache(maxsize=1)
def editor_target(export):
    target = json.loads(export)
    return Path(target["ProjectFile"]), target["Name"]


def create(project_file, worker, header, sources, *, module=None, fast=True, additional_headers=()):
    project_file = project_file.resolve(strict=True)
    project = project_file.parent
    plugin = project / "Plugins/UECling"
    ubt = plugin / "ModuleBuildInfos.json"
    export = ubt.read_bytes()
    exported_project, name = editor_target(export)
    if exported_project != project_file:
        raise ValueError(f"Regenerate the UBT export for {project_file}")
    if not re.fullmatch(r"\w+Editor", name):
        raise ValueError("Expected an Editor target name")
    build = project / "Intermediate/Build/Win64"
    uht = build / name / f"{name}.uhtmanifest"
    manifest = uht.read_bytes()
    index = load_index(export, manifest)
    definitions = build / f"x64/{name}/Development/Engine/SharedDefinitions.Engine.Cpp20.h"
    response = build / "x64/UnrealEditor/Development" / project_file.stem / (project_file.stem + ".Shared.rsp")
    resource, = [p for p in (plugin / "Source/ThirdParty/ClingLibrary/LLVM/lib/clang").iterdir()
                 if (p / "include").is_dir()]
    response_bytes = response.read_bytes()
    settings = response_bytes.decode("utf-8-sig")
    system, crt, kernel = sdk_paths(response, contents=settings)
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
    # Content-backed Script Structs expose "Game/Folder/Name.h" from any TU.
    # Quoted includes only. Do not add every asset directory to the UE search path.
    if (project / "Scripts/Game").is_dir() or (project / "Scripts/UEClingStructs").is_dir():
        arguments.extend(["-iquote", (project / "Scripts").as_posix()])
    if fast:
        arguments.append("-gmodules")
    module = module or project_file.stem + "Scripts"
    if not re.fullmatch(r"[A-Za-z_]\w*", module):
        raise ValueError("Invalid script package name")
    header = (project / header).resolve(strict=True).relative_to(project)
    anchor = None
    if not (project / header).with_suffix(".cpp").is_file():
        from TypedReflectionDiscovery import _tokens
        kinds = {t.text for t in _tokens((project / header).read_text(encoding="utf-8-sig")) if t.kind == "identifier"}
        if "USTRUCT" in kinds and "UCLASS" not in kinds:
            anchor, content = header_unit(project, module, header)
            anchor.parent.mkdir(parents=True, exist_ok=True)
            if not anchor.exists() or anchor.read_bytes() != content:
                anchor.write_bytes(content)
            sources = [anchor, *(sources or [])]
    objects = []
    for path in sources or [header.with_suffix(".cpp")]:
        path = (project / path).resolve(strict=True).relative_to(project)
        objects.append(dict(id=path.stem, source=path.as_posix(), arguments=list(arguments),
                            include_dirs=list(map(str, roots)), system_include_dirs=list(map(str, system))))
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
        version=1, directory="..", python=sys.executable, worker=str(worker.resolve()),
        cache=f"Saved/UECling/TypedActions-{module}", watch=True, source_roots=[v.as_posix() for v in watched],
        inputs=[str(definitions), str(response)], objects=objects,
        typed_headers=[registration],
        links=[dict(id=module, objects=[*ids, "registration"], arguments=["/OPT:REF", "/OPT:NOICF", "/threads:1"],
                    libraries=[index.library("Core"), index.library("CoreUObject"), str(kernel)])],
        win64_dynamic_crt=crt, win64_usn_cache=True, win64_header_journal=True,
        win64_header_usn_roots=list(map(str, roots + system)),
        win64_ue_modules=dict(ubt=str(ubt), uht=str(uht), header_modules=True),
        target_inputs={str(ubt): export_digest(export), str(uht): export_digest(manifest),
                       str(definitions): digest(definitions), str(response): hashlib.sha256(response_bytes).hexdigest()},
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("project", type=Path)
    parser.add_argument("--worker", type=Path, required=True)
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument("--header", type=Path, help="choose a project-relative UCLASS or USTRUCT header")
    inputs.add_argument("--scripts", type=Path, default=Path("Scripts"), help="discover a script package in this folder")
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
    if not args.header:
        directory = (args.project.resolve().parent / args.scripts).resolve(strict=True)
        directory.relative_to(args.project.resolve().parent)
        args.header, args.source, additional = discover_package(directory)
    profile = create(args.project, args.worker, args.header, args.source, module=args.module, fast=args.fast_debug,
                     additional_headers=additional)
    path.parent.mkdir(parents=True, exist_ok=True)
    write_json(path, profile)
    print(path)


if __name__ == "__main__":
    main()
