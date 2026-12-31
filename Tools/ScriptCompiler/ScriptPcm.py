"""Background header modules for optional Script Blueprint imports.

One validated Editor context remains the immutable parent. Only this producer
can write new PCMs. Editor consumers may observe a complete generation or use
the very same headers textually while it is missing, stale or unsuitable.
"""
from concurrent.futures import ThreadPoolExecutor
from functools import lru_cache
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import time
import uuid

from BuildIncremental import (Build, canonical_json, covered_queries, initialize_caches, locked_cache, lookup_proof,
                              read_dependencies, readonly_module_args, save_caches, write_json, write_response)
from NativeEditorPCM import validate_environment, verify_target
from GenerateHeaderModules import textual_reason
from HeaderModuleGraph import IncludeGraph, imports_from_graph, make_plan, render
from NativeSearch import NativeSearch
import SearchSnapshot
from ScriptModuleImports import includes


def _key(value):
    return sha256(canonical_json(value).encode()).hexdigest()


@lru_cache(maxsize=8)
def _covered_headers(pins, maps):
    """Read the header union of this exact, already validated base generation.

    A PCM can contain more than its module map's explicit headers and much
    less than the UE module's public directory. Never consult another
    generation or run Clang on the interactive thread.
    """
    if not pins or not maps:
        return None
    generation = pins[0].parent.parent
    if (not re.fullmatch(r"[a-f0-9]{32}", generation.name)
            or any(p.parent.parent != generation for p in pins)):
        return None
    record = json.loads((generation.parent / "current.json").read_bytes())
    inputs = record["inputs"]
    if (record["generation"] != generation.name or not isinstance(inputs, dict)
            or {Path(p) for p in inputs if p.endswith(".pcm")} != set(pins)
            or any(str(m) not in inputs for m in maps)):
        return None
    covered = {os.path.normcase(p) for p in inputs}
    # A map can own a header even if no TU has pulled it into a PCM yet.
    for module_map in maps:
        text = module_map.read_text(encoding="utf-8")
        for header in re.findall(r'(?m)^\s*(?:\w+\s+)*header\s+"([^"]+)"', text):
            covered.add(os.path.normcase(os.path.normpath(module_map.parent / header)))
    return frozenset(covered)


def _surface(request, headers, index, arguments):
    # A limited, literal include prefix is reproducible outside the user's TU.
    # Never make a partial map of conditional includes or macro-configured headers.
    prefix = request["includes"]
    plain = re.sub(r'/\*.*?\*/|//[^\n]*', '', prefix, flags=re.S)
    if (not headers or "\\" in plain or
            any(not re.fullmatch(r'\s*#\s*include\s*(?:"[^"\r\n]+"|<[^>\r\n]+>)\s*', line)
                for line in plain.splitlines() if line.strip())):
        return None
    available = dict.fromkeys(includes(plain))
    result = {}
    pins = {}
    maps = []
    for arg in arguments:
        if arg.startswith("-fmodule-file="):
            name, _, file = arg.removeprefix("-fmodule-file=").partition("=")
            pins[name] = Path(file)
        elif arg.startswith("-fmodule-map-file="):
            maps.append(Path(arg.removeprefix("-fmodule-map-file=")))
    try:
        covered = _covered_headers(tuple(pins.values()), tuple(maps))
    except (OSError, KeyError, TypeError, ValueError):
        # Older, incomplete or concurrently replaced indexes retain the
        # conservative policy for pinned modules. Other imports still work.
        covered = None
    # Linking a standard import library doesn't mean the base map owns a
    # corresponding PCM. Start from actual header ownership, not new libs.
    for module in sorted({owner for owner, _ in headers.values()}):
        if (not re.fullmatch(r'[a-zA-Z_]\w*', module) or "UESBP" + module in pins
                or (covered is None and "UE" + module in pins)):
            continue
        details = index.modules[module]
        directory = Path(details["Directory"])
        public = [directory / "Classes", directory / "Public"]
        public.extend(p for p in map(Path, details.get("PublicIncludePaths", ()))
                      if p != directory and p.is_relative_to(directory))
        selected = []
        for spelling in available:
            if spelling not in headers or headers[spelling][0] != module:
                continue
            path = headers[spelling][1]
            if covered is not None and os.path.normcase(path) in covered:
                continue
            # bind() has already validated a reflected wizard-created parent
            # directly under Source/<Module>. Never expose its Private tree.
            root_parent = path.parent == directory and any(
                Path(b["header"]).as_posix() == spelling and b["class"].startswith("/Script/" + module + ".")
                for b in request["bases"])
            if (path.is_relative_to(directory / "Private") or
                    not (root_parent or any(path.is_relative_to(area) for area in public))
                    or path.name.lower().endswith(".inl.h")
                    or textual_reason(path, extensions=(".h", ".hpp", ".hh", ".hxx"))):
                return None
            selected.append(path.as_posix())
        if selected:
            result["SBP" + module] = list(dict.fromkeys(selected))
    if not result:
        return None
    return ["UE" + name for name in result], result, '#include "CoreMinimal.h"\n#include "UObject/Object.h"\n' + plain.strip() + '\n'


def _visible_pins(entries, pins, trace):
    """Record only the pins visible before each first supplemental header.

    Clang builds each PCM in isolation. A previous include can already have
    imported the base in the original TU. Do not infer visibility from all
    loaded PCMs, including imports made inside a different PCM.
    """
    def key(path):
        return os.path.normcase(os.path.normpath(path))

    owners = {key(path): name for name, paths in entries.items() for path in paths}
    visible, earlier = {}, {}
    for line in trace.splitlines():
        header = re.fullmatch(r'\.+ (.+)', line)
        if header:
            name = owners.get(key(header[1]))
            if name and name not in earlier:
                earlier[name] = tuple(visible)
            continue
        direct = re.search(r": remark: importing module '(\w+)' from '(.+)' \[-Rmodule-import\]$", line)
        if direct and direct[1] in pins and key(direct[2]) == key(pins[direct[1]]):
            visible[direct[1]] = None
    return earlier


def _prior_imports(visible, hidden):
    replay = {}
    for name, earlier in visible.items():
        own = "UE" + name.removeprefix("SBP")
        needed = [p for p in earlier if p == own or p in hidden.get(name, {})]
        if needed:
            replay[name] = needed
    return replay


def _roots(args):
    # Includes are already in target search order. Track even currently empty
    # directories: a new file there can shadow a previously resolved header.
    return list(dict.fromkeys(Path(v) for k, v in zip(args, args[1:]) if k in ("-I", "-isystem", "-iquote")))


def _inventory(build, roots):
    return {str(path): build.inventory(path) if path.exists() else None for path in roots}


def _build(project, cache, plan, search=None):
    build = Build(project, dict(version=1, worker=plan["worker"], cache=str(cache)), None, lambda _: None)
    build.native_search = search
    return build


def _adopted_reader(project, cache, plan, search):
    """File-script service state belongs to another process. Use the optional
    producer's own checkpoint and recheck the journal before consulting it."""
    build = _build(project, cache, plan, search)
    search.begin()
    if search.epoch == 1 and plan["target_inputs"]:
        config = plan["win64_ue_modules"]
        build.check_target(plan, config)
        with locked_cache(cache):
            SearchSnapshot.resume(build, config)
    return build


def _unchanged(project, folder, plan, build, record, report):
    """Verify the supplemental inputs without changing the shared surface's checkpoint."""
    inputs = record["inputs"]
    if plan.get("win64_usn_cache") is not True:
        return build.unchanged(inputs)
    generation = record["generation"]
    if not re.fullmatch(r"[a-f0-9]{32}", generation):
        return False
    # Only the files of this published generation are additional binary
    # candidates. Keep mutable validation data outside the read-only Imports
    # tree. Never take the producer lock or wait for another consumer.
    pins = folder / generation / "pcm"
    checks = folder.parent.parent / "ImportChecks" / folder.name
    try:
        with locked_cache(checks):
            check = _build(project, checks, plan, build.native_search)
            check.report = lambda message: report("SBP " + message)
            check.binary_session = getattr(build, "binary_session", None)
            initialize_caches(check, plan)
            check.binary_paths.update(p for name in inputs if name.endswith(".pcm")
                                      and (p := Path(name)).is_relative_to(pins) and ".." not in p.parts)
            # Preserve the exact native header eligibility rules. A recovered
            # inventory proves names only, not the contents of a header.
            check.hashes.update(build.hashes)
            if build.header_cache and build.header_prefixes:
                from BinaryUsn import BinaryUsnCache
                check.regular_files = build.regular_files
                check.header_prefixes = build.header_prefixes
                check.header_cache = BinaryUsnCache(checks / "header-usn-v1.json", batch_volumes=True)
                if build.header_journal:
                    from HeaderJournal import HeaderJournal
                    check.header_journal = HeaderJournal(check.header_cache, map(Path, check.header_prefixes))
            if not check.unchanged(inputs):
                return False
            try:
                save_caches(check)
            except (OSError, ValueError):
                report("SBP input checkpoint not saved")
            return True
    except (OSError, ValueError):
        report("SBP input checkpoint unavailable, verifying inputs directly")
        return build.unchanged(inputs)


def _bind(context, folder, names, record):
    generation = record["generation"]
    if not re.fullmatch(r"[a-f0-9]{32}", generation):
        raise ValueError("Bad SBP generation")
    out = folder / generation
    module_map = out / "module.modulemap"
    inputs = record["inputs"]
    pcms = sorted(str(p) for p in (out / "pcm").rglob("*.pcm"))
    # A cycle is one physical PCM but its UE libraries are still independent.
    # Recompute the expected pin names from the full logical partition.
    expected = make_plan({n.removeprefix("UE"): None for n in names}, record["groups"], "UE",
                         group_prefix="UESBP")
    if (str(module_map) not in inputs or not all(p in inputs for p in pcms) or
            sorted(Path(p).stem.split("-")[0] for p in pcms) != sorted(expected["modules"])):
        raise ValueError("Incomplete SBP generation")
    args = readonly_module_args([*context["arguments"], "-fmodule-map-file=" + module_map.as_posix()], pcms)
    result = dict(context, arguments=args, pcm=[*context["pcm"], *pcms],
                  identity=_key([context["identity"], generation, [inputs[p] for p in pcms]]))
    validate_environment(result, [name.removeprefix("UESBP") for name in names])
    return result


def _compile(build, folder, label, arguments):
    response = folder / (label + ".rsp")
    log = folder / (label + ".log")
    write_response(response, ["clang", *arguments])
    build.run_worker("--compile-only", response, log)
    return log.read_text(encoding="utf-8", errors="replace")


def _generate_map(build, out, entries, pins, trace):
    # Reuse the existing, pinned text/macro probe. Include skipped visits so
    # the return edge of a #pragma once cycle is not silently discarded.
    graph = IncludeGraph()
    graph.add(trace, "text.log")
    missing = [path for paths in entries.values() for path in paths if Path(path) not in graph.files]
    if missing:
        raise ValueError(f"Unobserved SBP header: {missing[0]}")
    # ClingNativePcm::ExtendsFile only accepts supplemental UESBP pins.
    plan = graph.plan(entries, group_prefix="UESBP")
    imports = imports_from_graph(plan)
    visible = _visible_pins(entries, pins, trace)
    required = sorted({pin for names in visible.values() for pin in names})
    providers = {pin: build.module_inputs(Path(pins[pin]), inspection=out) for pin in required}
    hidden = graph.pinned_dependencies(entries, visible, providers)
    for name, earlier in _prior_imports(visible, hidden).items():
        imports[name] = earlier + imports.get(name, [])
    code, files = render(entries, plan, out, header_sizes=False, imports=imports)
    files[out / "module.modulemap"] = code
    files[out / "graph.json"] = json.dumps(dict(**plan, imports=imports, pinned_edges=hidden),
                                           indent=2, ensure_ascii=False) + "\n"
    for path, text in files.items():
        path.write_text(text, encoding="utf-8")
    return plan["modules"], set(files)


def _produce(project, folder, plan, context, surface, token, cache, search):
    names, entries, prefix = surface
    adopted = cache == folder.parent
    if adopted:
        build = _adopted_reader(project, cache, plan, search)
    else:
        search.begin()
        build = _build(project, cache, plan, search)
    args = context["arguments"]
    roots = _roots(args)
    with locked_cache(folder):
        out = folder / uuid.uuid4().hex
        out.mkdir()
        module_map, use = out / "module.modulemap", out / "Use.cpp"
        use.write_text(prefix, encoding="utf-8")
        before = _inventory(build, roots)
        dep, macros = out / "text.d", out / "text.macros"
        # Match read_dependencies() and the main compile. Clang's default
        # makefile escaping splits paths such as "Program Files" in our reader.
        pins = dict(a.removeprefix("-fmodule-file=").split("=", 1)
                    for a in args if a.startswith("-fmodule-file=UE") and a.count("=") >= 2)
        trace = ["-H", "-fshow-skipped-includes", "-Rmodule-import"]
        log = _compile(build, out, "text", [*args, *trace, "-E", "-dM", "-MD", "-MV", "-MT", "UEClingDependencies",
                                            "-MF", dep.as_posix(), "-o", macros.as_posix(), use.as_posix()])
        deps = read_dependencies(dep, build.directory, build.regular_files) - {use, *map(Path, context["pcm"])}
        modules, generated = _generate_map(build, out, entries, pins, log)
        initial = build.snapshot(deps | generated)
        producer = [a for a in args if a != "-fno-implicit-modules"]
        _compile(build, out, "produce", [*producer, "-fmodule-map-file=" + module_map.as_posix(),
                                         "-fmodules-cache-path=" + (out / "pcm").as_posix(),
                                         "-Werror=undefined-inline", "-fsyntax-only", use.as_posix()])
        paths = deps | generated
        for pcm in (out / "pcm").rglob("*.pcm"):
            paths.update(build.module_inputs(pcm))
            paths.add(pcm)
        check = _build(project, folder, plan)
        if not check.unchanged(initial):
            raise ValueError("SBP input changed during PCM build")
        inputs = check.snapshot(paths)
        record = dict(token=token, generation=out.name, inputs=inputs, inventory=before, groups=list(modules.values()))
        pinned = _bind(context, folder, names, record)
        # Clang -dM omits macros exported by modules. Ask the preprocessor about
        # actual visibility, including UE's generated macros, on a read-only run.
        defines = re.findall(r"^#define ([a-zA-Z_]\w*)", macros.read_text(encoding="utf-8", errors="replace"), re.M)
        use.write_text(prefix + "".join(f"#ifndef {n}\n#error Missing {n}\n#endif\n" for n in defines), encoding="utf-8")
        log = _compile(check, out, "verify", [*pinned["arguments"], "-Werror=undefined-inline",
                                              "-fsyntax-only", "-Rmodule-import", use.as_posix()])
        if any("importing module '" + name + "'" not in log for name in modules):
            raise ValueError("Consumer did not import all SBP modules")
        native = tuple(os.path.join(str(root), "") for root in roots)
        if not covered_queries(record, token, before, (), native):
            raise ValueError("Untracked header lookup")
        verify_target(plan)
        search.begin()
        fresh = _build(project, cache, plan, search)
        if not fresh.unchanged(inputs) or before != _inventory(fresh, roots):
            raise ValueError("SBP header search changed during PCM build")
        if adopted and plan["target_inputs"]:
            config = plan["win64_ue_modules"]
            fresh.check_target(plan, config)
            with locked_cache(cache):
                SearchSnapshot.save(fresh, config)
        # Consumers never touch the producer lock or an in-progress map.
        write_json(folder / "current.json", record, compact=True)


class Pool:
    """One optional producer per resident Editor service. Only the request
    thread touches the queue, cache of failures or foreground Build objects.
    """
    def __init__(self, project, session):
        self.project = project
        self.session = session
        self.cache = session.parent / "Win64_Editor" / "Imports"
        self.file_search = NativeSearch()  # Used only on the single producer thread.
        self.file_reader = NativeSearch()  # Owned by the foreground request thread.
        self.jobs = {}
        self.executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="SBP-PCM")

    def close(self):
        self.executor.shutdown(wait=False, cancel_futures=True)

    def _run(self, folder, plan, context, surface, token, job, cache, reader):
        start = time.monotonic()
        try:
            if shutil.disk_usage(self.session).free < 256 * 1024 ** 2:
                raise ValueError("Low disk space")
            _produce(self.project, folder, plan, context, surface, token, cache, reader or self.file_search)
            result = dict(ok=True)
        except Exception as error:
            if reader is None:
                self.file_search = NativeSearch()
            result = dict(ok=False, error=str(error)[-1800:])
        result.update(seconds=round(time.monotonic() - start, 3), modules=surface[0])
        write_json(self.session / (job + ".imports.result.json"), result)
        checkpoint = self.file_search.fork_inventories(cache) if result["ok"] and reader is None else None
        return (0 if result["ok"] else time.monotonic() + 60), checkpoint

    def apply(self, context, request, headers, index, plan, search, report, build=None):
        if not request or not headers or not request.get("warm", True):
            return context
        try:
            # The external Worker appends the project's script directory after
            # native includes, even when the folder has not been created yet.
            base = context
            if search:
                search.retain_owners(index)
            extra = request.get("generated_arguments")
            if extra:
                if (len(extra) != 4 or extra[0] != "-iquote" or "adopted" in request or
                        not Path(extra[1]).resolve().is_relative_to(self.project.parent / "Saved" / "UECling") or
                        not all(re.fullmatch(r"-D\w+_API=", d) for d in extra[2:])):
                    return base
                context = dict(context, arguments=[*context["arguments"], *extra])
            script_dir = request.get("script_directory")
            if script_dir and script_dir not in context["arguments"]:
                directory = Path(script_dir).resolve()
                if directory == self.project.parent or not directory.is_relative_to(self.project.parent):
                    return context
                context = dict(context, arguments=[*context["arguments"], "-I", script_dir])
            surface = _surface(request, headers, index, context["arguments"])
            if surface is None:
                return base
            names = surface[0]
            token = _key([4, context["identity"], context["arguments"], context["pcm"],
                          plan["target_inputs"], surface])
            folder = self.cache / token[:24]
            state = dict(script_pcm_modules=",".join(n.removeprefix("UESBP") for n in names))
            for key, (job, task) in list(self.jobs.items()):
                if task.done():
                    retry, checkpoint = (0, None) if task.exception() else task.result()
                    if checkpoint:
                        self.file_reader = checkpoint
                    if time.monotonic() >= retry:
                        del self.jobs[key]
            if token in self.jobs:
                job, task = self.jobs[token]
                if task.done():
                    report("SBP PCM cooldown " + job)
                    return dict(base, script_pcm="cooldown", **state)
                return dict(base, script_pcm="pending", script_pcm_job=job, **state)

            cache = build.cache if build else self.cache
            path = folder / "current.json"
            if path.is_file():
                try:
                    record = json.loads(path.read_bytes())
                    if build is None:
                        build = _adopted_reader(self.project, cache, plan, self.file_reader)
                    roots = _roots(context["arguments"])
                    native = tuple(os.path.join(str(p), "") for p in roots)
                    if (record["token"] == token and record["inventory"] == _inventory(build, roots)
                            and record.get("lookup_proof") == lookup_proof(token, native, record["inputs"])
                            and _unchanged(self.project, folder, plan, build, record, report)):
                        pinned = _bind(context, folder, names, record)
                        if pinned["identity"] in request.get("rejected", ()):
                            report("SBP PCM rejected by consumer, keeping text")
                            return dict(base, script_pcm="rejected", **state)
                        report("SBP PCM hit " + state["script_pcm_modules"] +
                               f" scanned={build.native_search.scans if build.native_search else 0}")
                        return dict(pinned, script_pcm="hit", **state)
                    report("SBP PCM stale")
                except (KeyError, TypeError, OSError, ValueError) as error:
                    report("SBP PCM invalid: " + str(error)[:160])
            if sum(not t.done() for _, t in self.jobs.values()) >= 8:
                report("SBP PCM queue full, using text")
                return base
            job = uuid.uuid4().hex
            reader = search.fork_inventories(cache) if search and cache != self.cache else None
            task = self.executor.submit(self._run, folder, plan, context, surface, token, job, cache, reader)
            self.jobs[token] = job, task
            report("SBP PCM queued " + state["script_pcm_modules"] + " " + job)
            return dict(base, script_pcm="queued", script_pcm_job=job, **state)
        except Exception as error:
            report("SBP optional PCM unavailable: " + str(error)[:180])
            return base
