"""Prepare a read-only Win64 Editor PCM environment without a file-script package."""

import argparse
import json
from pathlib import Path
import sys
import time

from BuildIncremental import (
    Build, configure_dynamic_crt, configure_ue_layout, digest, initialize_caches, locked_cache,
    notebook_context, prepare_resolved_inputs, save_caches, write_json,
)
from CreateTypedProfile import editor_inputs
from NativeSearch import NativeSearch
from ResolveUeModules import check_ufunction_layout
import SearchSnapshot


# Keep this in sync with ClingInterpreterWorker.cpp. A library or an API macro
# can be needed even when the initial surface doesn't import one of its headers.
EDITOR_IMPORTS = (
    "Core", "CoreUObject", "Engine", "SlateCore", "Slate", "UMG", "ApplicationCore",
    "InputCore", "RenderCore", "RHI", "UnrealEd", "Projects", "DeveloperSettings", "Json",
)
SURFACE = (
    ("Core", "CoreMinimal.h"),
    ("CoreUObject", "UObject/Object.h"),
    ("Engine", "Engine/World.h"),
    ("SlateCore", "Widgets/SWidget.h"),
    ("UMG", "Blueprint/UserWidget.h"),
)
SOURCE = "".join(f'#include "{name}"\n' for _, name in SURFACE).encode("ascii")


def resolve_surface(build, node, index):
    """Only this fixed include list can bypass discovery. Still run the normal map and input checks."""
    source = build.path(node["source"])
    if source.read_bytes() != SOURCE:
        raise ValueError("Editor PCM surface changed during preparation")
    roots = [source.parent, *(build.path(value) for key in ("include_dirs", "system_include_dirs")
                             for value in node[key])]
    found = []
    for owner, spelling in SURFACE:
        path = next((root / spelling for root in roots if (root / spelling).is_file()), None)
        path = path.resolve(strict=True) if path else None
        entry = index.native_header(path) if path else None
        if (not entry or entry["module"] != owner or entry["include"] != spelling
                or not path.is_relative_to(build.path(index.modules[owner]["Directory"]))):
            raise ValueError(f"Missing or shadowed Editor header: {spelling} ({owner})")
        found.append(entry)
    owners = [entry["module"] for entry in found]
    return {node["id"]: dict(matches=found, modules=owners, libraries=[index.library(m) for m in owners])}


def validate_context(context):
    if not context or not context.get("identity") or not context.get("pcm"):
        raise ValueError("No native Editor PCM was produced")
    args = context["arguments"]
    if ("-fno-implicit-modules" not in args or "-fno-implicit-module-maps" not in args
            or any(a.startswith(("-include-pch", "-fmodules-cache-path=", "-fimplicit-modules")) for a in args)):
        raise ValueError("Editor PCM arguments must be read-only and independent of PCH")
    public = {Path(v).parent.name for k, v in zip(args, args[1:]) if k == "-I" and Path(v).name == "Public"}
    libraries = {Path(lib).name.casefold() for lib in context["libraries"] if Path(lib).is_file()}
    for module in EDITOR_IMPORTS:
        if (module not in public or f"-D{module.upper()}_API=DLLIMPORT" not in args
                or f"unrealeditor-{module}.lib".casefold() not in libraries):
            raise ValueError(f"Incomplete Editor inputs for {module}")
    for file in context["pcm"]:
        path = Path(file)
        name = path.stem.split("-")[0]
        if (path.suffix != ".pcm" or not path.is_file()
                or f"-fmodule-file={name}={path}" not in args):
            raise ValueError(f"Unbound or missing native PCM: {file}")


def prepare(project, worker, *, engine_dir=None, cache_root=None, fast_debug=True, lazy_headers=False,
            report=lambda message: None, search=None, binaries=None):
    project = project.resolve(strict=True)
    directory = (cache_root or project.parent / "Saved/UECling/NativeEditor/Win64_Editor").resolve()
    plan, node, index, _ = editor_inputs(project, worker, engine_dir=engine_dir)
    if fast_debug:
        node["arguments"].append("-gmodules")
    index.expand(node, EDITOR_IMPORTS)
    source = directory / "EditorSurface.cpp"
    node.update(id="EditorSurface", source=str(source))
    plan.update(directory=str(project.parent), cache=str(directory / "cache"), objects=[node], links=[])
    configure_dynamic_crt(plan)
    build = Build(directory / "profile.json", plan, None, report)
    build.binary_session = binaries
    build.track_resolved_native_headers = True
    build.pcm_target = "Win64_Editor"
    build.use_header_sizes = lazy_headers
    configure_ue_layout(build, plan)

    with locked_cache(build.cache):
        if not source.exists():
            with source.open("xb") as stream:
                stream.write(SOURCE)
        modules = plan["win64_ue_modules"]
        build.check_target(plan, modules)
        initialize_caches(build, plan)
        # This driver can exit between sessions. Recheck the journal on all
        # participating volumes before using any saved directory inventory.
        build.native_search = search or NativeSearch()
        build.native_search.begin()
        SearchSnapshot.resume(build, modules)
        build.configure_header_cache(plan, before_discovery=True)
        check_ufunction_layout(index, [node])
        index.add_engine_source(node)
        summary = resolve_surface(build, node, index)
        prepare_resolved_inputs(build, plan, summary, index)
        build.objects([node], {})
        libs = [index.library(name) for name in EDITOR_IMPORTS] + summary[node["id"]]["libraries"]
        context = notebook_context(build, [node], dict(libraries=list(dict.fromkeys(libs))))
        validate_context(context)
        # Never hand out a result for a target that was rebuilt while its PCMs
        # were being generated. Re-read the inputs, bypassing the per-build memo.
        for name, expected in plan["target_inputs"].items():
            if digest(Path(name)) != expected:
                raise ValueError(f"Editor target changed during PCM preparation: {name}")
        if source.read_bytes() != SOURCE:
            raise ValueError("Editor PCM surface changed during preparation")
        save_caches(build)
        SearchSnapshot.save(build, modules)
        report(f"Editor inventories reused={build.native_search.roots} scanned={build.native_search.scans}")
    return context


def run_editor_job(project, session, job, *, engine_dir, fast_debug, lazy_headers, search, binaries):
    """The Editor owns a separate serial queue. No shared script-state updates or UHT execution."""
    start = time.perf_counter()
    epoch, previous = search.epoch, binaries.bytes_reused
    messages = []
    worker = Path(__file__).resolve().parents[2] / "Source/ThirdParty/ClingLibrary/LLVM/bin/RelWithDebInfo/UEClingScriptCompiler.exe"
    try:
        response = prepare(project, worker, engine_dir=engine_dir, fast_debug=fast_debug,
                           lazy_headers=lazy_headers, report=messages.append, search=search, binaries=binaries)
    except Exception as error:
        if search.epoch != epoch:
            search.rollback()
        response = {"error": str(error)[-3000:]}
    elapsed = (time.perf_counter() - start) * 1000
    response.update(job=job, summary=f"prepare_ms={elapsed:.2f} bytes_reused={binaries.bytes_reused-previous} "
                    + " ".join(messages))
    write_json(session / f"{job}.json", response, compact=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, required=True)
    parser.add_argument("--worker", type=Path, required=True)
    parser.add_argument("--engine-dir", type=Path)
    parser.add_argument("--cache-root", type=Path)
    parser.add_argument("--full-debug", action="store_true")
    parser.add_argument("--lazy-headers", action="store_true")
    args = parser.parse_args()
    try:
        result = prepare(args.project, args.worker, engine_dir=args.engine_dir, cache_root=args.cache_root,
                         fast_debug=not args.full_debug, lazy_headers=args.lazy_headers,
                         report=lambda message: print(message, file=sys.stderr, flush=True))
    except (OSError, ValueError, RuntimeError) as error:
        parser.exit(1, f"Editor PCM preparation failed: {error}\n")
    # Direct CLI users receive the same read-only context as the Editor.
    print(json.dumps(result, ensure_ascii=True, separators=(",", ":")))


if __name__ == "__main__":
    main()
