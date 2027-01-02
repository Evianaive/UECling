"""Prepare a read-only Win64 Editor PCM environment without a file-script package."""

import argparse
from contextlib import contextmanager
import json
import os
import subprocess
from functools import lru_cache
from pathlib import Path
import sys
import time

from BuildIncremental import (
    configure_dynamic_crt, configure_resolved_headers, configure_ue_layout, initialize_caches, locked_cache,
    notebook_context, prepare_resolved_inputs, save_caches, write_json,
)
from CreateTypedProfile import editor_inputs
from NativeEditorPCM import HEADERS as SURFACE, EditorSurfaceBuild, editor_headers, validate_environment, verify_target
from NativeSearch import NativeSearch
from EditorSurfaceCache import SurfaceCache
from ResolveUeModules import check_ufunction_layout
import SearchSnapshot
import ScriptModuleImports


# Keep this in sync with ClingInterpreterWorker.cpp. A library or an API macro
# can be needed even when the initial surface doesn't import one of its headers.
EDITOR_IMPORTS = (
    "Core", "CoreUObject", "Engine", "SlateCore", "Slate", "UMG", "ApplicationCore",
    "InputCore", "RenderCore", "RHI", "UnrealEd", "Projects", "DeveloperSettings", "Json",
)
SOURCE = "".join(f'#include "{name}"\n' for _, name in SURFACE).encode("ascii")


def graph_mode():
    value = os.environ.get("UECLING_EDITOR_PCM_GRAPH", "").strip().lower()
    if value in ("", "off"):
        return None
    if value not in ("direct", "observed"):
        raise ValueError("UECLING_EDITOR_PCM_GRAPH expects off, direct or observed")
    return value


class GraphUnavailable(RuntimeError):
    """A requested alternate layout failed while constructing the common surface."""


@contextmanager
def graph_stage(scope):
    # Never retry script errors, adopted packages, target changes, I/O errors
    # or timeouts as a different graph. Only mark graph-dependent work.
    try:
        yield
    except (ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        if not scope:
            raise
        # run_worker adds the response/log path to launch errors and
        # timeouts by wrapping them in ValueError. Retrying those would
        # spend another full Worker timeout on the same unavailable tool.
        cause = exc.__cause__
        while cause is not None:
            if isinstance(cause, (OSError, subprocess.TimeoutExpired)):
                raise
            cause = cause.__cause__
        raise GraphUnavailable(f"{scope}: {exc}") from exc


def resolve_surface(build, node, index):
    """Only this fixed include list can bypass discovery. Still run the normal map and input checks."""
    source = build.path(node["source"])
    if source.read_bytes() != SOURCE:
        raise ValueError("Editor PCM surface changed during preparation")
    found = editor_headers(index, node, source)
    owners = list(dict.fromkeys(entry["module"] for entry in found))
    return {node["id"]: dict(matches=found, modules=owners, libraries=[index.library(m) for m in owners])}


@lru_cache(maxsize=4)
def _public_names(roots):
    return frozenset(path.parent.name for path in map(Path, roots) if path.name == "Public")


def validate_context(context):
    if not context or not context.get("identity") or not context.get("pcm"):
        raise ValueError("No native Editor PCM was produced")
    validate_environment(context, EDITOR_IMPORTS)
    args = context["arguments"]
    public = _public_names(tuple(v for k, v in zip(args, args[1:]) if k == "-I"))
    for module in EDITOR_IMPORTS:
        if module not in public or f"-D{module.upper()}_API=DLLIMPORT" not in args:
            raise ValueError(f"Incomplete Editor inputs for {module}")


def prepare(project, worker, *, engine_dir=None, cache_root=None, fast_debug=True, lazy_headers=False,
            report=lambda message: None, search=None, binaries=None, method_codegen=False, progress=None, script=None,
            promotions=None, reuse=None, standard_only=False):
    project = project.resolve(strict=True)
    directory = (cache_root or project.parent / "Saved/UECling/NativeEditor/Win64_Editor").resolve()
    plan, node, index, _ = editor_inputs(project, worker, engine_dir=engine_dir)
    headers = {}
    if script and "adopted" in script:
        # UE has already checked these file-package bindings. Do not build a
        # second map or combine it with the independent native generation.
        search = search or NativeSearch()
        search.begin()
        context = ScriptModuleImports.bind(script["adopted"], script, index, search, EDITOR_IMPORTS, report,
                                           resolved_headers=headers)
        verify_target(plan)
        return promotions.apply(context, script, headers, index, plan, search, report) if promotions else context
    # An alternate module graph must not repurpose either the default
    # surface's cache or a file package already adopted above.
    scope = None if standard_only else graph_mode()
    if scope:
        directory = directory / ("Graph-" + scope)
    if method_codegen:
        # The stable-entry compiler cannot unwind through an active version
        # gate. Request its own compatible generation, never retag normal PCMs.
        plan["win64_editor_pcm_cache"] = str(directory / "cache")
        directory = directory / "Methods"
    if fast_debug:
        node["arguments"].append("-gmodules")
    source = directory / "input" / "EditorSurface.cpp"
    node.update(id="EditorSurface", source=str(source))
    plan.update(directory=str(project.parent), cache=str(directory / "cache"), objects=[node], links=[])
    build = EditorSurfaceBuild(directory / "profile.json", plan, None, report)
    build.editor_graph_scope = scope
    build.pcm_progress = progress
    build.binary_session = binaries
    build.track_resolved_native_headers = True
    build.pcm_target = "Win64_Editor"
    build.use_header_sizes = lazy_headers

    with locked_cache(build.cache, wait_seconds=180):
        source.parent.mkdir(parents=True, exist_ok=True)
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
        # Expand public inputs only after the target and journal checkpoint
        # are known. Untracked, missing or changed roots still go to disk.
        # Keep the same argument order and validate flags supplied by modules.
        index.expand(node, EDITOR_IMPORTS, native_search=build.native_search, cache=build.cache)
        configure_dynamic_crt(plan)
        if method_codegen:
            if set(node["arguments"]) & {"-fexceptions", "-fcxx-exceptions"}:
                raise ValueError("Method compilation requires a no-exceptions profile")
            node["arguments"].append("-fno-exceptions")
        configure_ue_layout(build, plan)
        check_ufunction_layout(index, [node])
        index.add_engine_source(node)
        summary = resolve_surface(build, node, index)
        key = reuse.begin(build, plan, summary) if reuse else None
        grouped = reuse and reuse.ready(key)
        if not grouped:
            build.configure_header_cache(plan, before_discovery=True)
            if reuse:
                configure_resolved_headers(build, plan)
        context = reuse.read(key, build) if reuse else None
        hit = context is not None
        if hit:
            report("Reused validated native Editor surface")
        else:
            if grouped:
                build.configure_header_cache(plan, before_discovery=True)
            with graph_stage(scope):
                prepare_resolved_inputs(build, plan, summary, index)
                # A separate map owns the entire surface, including its macros
                # and module order. Never splice two cache generations.
                selected = summary[node["id"]]
                names = (tuple(selected["physical_modules"]) if scope else
                         tuple("UE" + name for name in selected["pcm_candidates"]))
                if not names:
                    raise ValueError("No Editor PCM candidates")
                build.native_module_sets[build.path(node["header_module_map"])] = names
                build.objects([node], {})
            libs = [index.library(name) for name in EDITOR_IMPORTS] + summary[node["id"]]["libraries"]
            context = notebook_context(build, [node], dict(libraries=list(dict.fromkeys(libs))))
        if not hit or not script:
            # Only cache a validated environment. For hits with script-specific
            # imports the final context and target are checked after binding.
            with graph_stage(scope):
                validate_context(context)
            verify_target(plan)
        if method_codegen:
            context["method_inputs"] = list(dict.fromkeys([*plan["target_inputs"], *map(str, build.global_inputs)]))
        if not hit and sorted(Path(p).stem.split("-")[0] for p in context["pcm"]) != sorted(names):
            with graph_stage(scope):
                raise ValueError("Incomplete native Editor module set")
        if source.read_bytes() != SOURCE:
            raise ValueError("Editor PCM surface changed during preparation")
        save_caches(build)
        # Save the common surface before looking up asset-specific headers.
        # A different SBP must not rewrite the whole Editor search inventory.
        SearchSnapshot.save(build, modules)
        if reuse and not hit:
            reuse.remember(key, build, context)
        report(f"Editor inventories reused={build.native_search.roots} scanned={build.native_search.scans}")
    if script:
        context = ScriptModuleImports.bind(context, script, index, build.native_search, EDITOR_IMPORTS, report,
                                           resolved_headers=headers, cache=build.cache)
        validate_context(context)
        verify_target(plan)
    if promotions and script:
        return promotions.apply(context, script, headers, index, plan, build.native_search, report, build)
    return context


def editor_worker():
    return Path(__file__).resolve().parents[2] / "Source/ThirdParty/ClingLibrary/LLVM/bin/RelWithDebInfo/UEClingScriptCompiler.exe"


def prime_editor_index(project, engine_dir, search, *, standard_only=False):
    """Warm the byte-keyed target index and decode an existing directory snapshot only."""
    directory = project.parent / "Saved/UECling/NativeEditor/Win64_Editor"
    scope = None if standard_only else graph_mode()
    if scope:
        directory = directory / ("Graph-" + scope)
    plan, _, _, _ = editor_inputs(project, editor_worker(), engine_dir=engine_dir)
    plan.update(directory=str(project.parent), cache=str(directory / "cache"))
    build = EditorSurfaceBuild(directory / "profile.json", plan, None, lambda _: None)
    modules = plan["win64_ue_modules"]
    build.check_target(plan, modules)
    return SearchSnapshot.prefetch(build, modules, search)


def run_editor_job(project, session, job, *, engine_dir, fast_debug, lazy_headers, search, binaries, progress=None,
                   promotions=None, reuse=None, standard_only=False):
    """The Editor owns a separate serial queue. No shared script-state updates or UHT execution."""
    start = time.perf_counter()
    epoch, previous = search.epoch, binaries.bytes_reused
    messages = []
    worker = editor_worker()

    def restore():
        if reuse:
            reuse.close()
        if search.epoch != epoch:
            search.rollback()

    try:
        inputs = session.parent / f"{job}.imports.json"
        script = json.loads(inputs.read_bytes()) if inputs.is_file() else None
        options = dict(engine_dir=engine_dir, fast_debug=fast_debug, lazy_headers=lazy_headers, report=messages.append,
                       search=search, binaries=binaries, progress=progress, script=script, promotions=promotions, reuse=reuse)
        try:
            response = prepare(project, worker, **options, standard_only=standard_only)
        except GraphUnavailable as graph_error:
            if standard_only or (script and "adopted" in script):
                raise
            restore()
            epoch = search.epoch
            messages.append(f"Alternate Editor PCM layout rejected ({str(graph_error)[:320]}). Retrying Standard.")
            try:
                response = prepare(project, worker, **options, standard_only=True)
            except Exception as retry_error:
                raise RuntimeError(f"Alternate Editor PCM failed ({str(graph_error)[:320]}). Standard: {retry_error}") from retry_error
            # Pin the fallback only after successful verification and only
            # in this service. The next Editor startup may retry the layout.
            standard_only = True
        if standard_only and not (script and "adopted" in script):
            response = dict(response, editor_graph_fallback=True)
    except Exception as error:
        restore()
        response = {"error": str(error)[-3000:]}
    elapsed = (time.perf_counter() - start) * 1000
    if progress is not None and progress.markers:
        response["progress"] = progress.markers
    response.update(job=job, summary=f"prepare_ms={elapsed:.2f} bytes_reused={binaries.bytes_reused-previous} "
                    + " ".join(messages))
    write_json(session / f"{job}.json", response, compact=True)
    return standard_only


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
