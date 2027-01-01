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
from GenerateHeaderModules import parse_includes, textual_reason
from HeaderModuleGraph import IncludeGraph, imports_from_graph, make_plan, render
from NativeSearch import NativeSearch, prove_headers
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
    # Only the generated include probe is canonicalized. Editor buffers
    # and disk files can differ by CRLF expansion. Keep order, duplicates,
    # quote style and the original script (including its line numbers).
    plain = "\n".join(line for line in plain.splitlines() if line.strip())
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


def _visible_pins(entries, pins, trace, *, late=None):
    """Record the pins visible before the first supplemental header.

    A direct import inside that header can also duplicate definitions read
    as text earlier in the same include tree. Keep that evidence separate:
    never replay a future import based on its presence in the TU alone.
    """
    def key(path):
        return os.path.normcase(os.path.normpath(path))

    owners = {key(path): name for name, paths in entries.items() for path in paths}
    visible, earlier = {}, {}
    stack, visited = [], {}
    for line in trace.splitlines():
        header = re.fullmatch(r'(\.+) (.+)', line)
        if header:
            depth, path = len(header[1]), key(header[2])
            del stack[depth - 1:]
            if not stack:
                visited.clear()
            elif late is not None:
                # A nested include proves its parent was opened. A visit
                # logged only by -fshow-skipped-includes is insufficient.
                visited[stack[-1]] = None
            stack.append(path)
            name = owners.get(path)
            if name and name not in earlier:
                earlier[name] = tuple(visible)
            continue
        direct = re.fullmatch(r"(.+):\d+:\d+: remark: importing module '(\w+)' from '(.+)' \[-Rmodule-import\]", line)
        if not direct or direct[2] not in pins or key(direct[3]) != key(pins[direct[2]]):
            continue
        pin, caller = direct[2], key(direct[1])
        if late is not None and visited and caller in stack and pin not in visible:
            name = owners.get(stack[0])
            if name and not any(h in owners and owners[h] != name for h in stack[1:]):
                late.setdefault(name, {})[pin] = tuple(visited)
        visible[pin] = None
    return earlier


def _overlapping_pins(late, providers):
    """Move a direct pin forward only for a confirmed double definition source."""
    by_name = {}
    for name, imports in late.items():
        for pin, preceding in imports.items():
            proven = {os.path.normcase(os.path.normpath(h)) for h in providers.get(pin, ())}
            witness = next((h for h in preceding if h in proven), None)
            if witness:
                by_name.setdefault(name, {})[pin] = Path(witness).as_posix()
    return by_name


def _sibling_headers(entries, pins, trace):
    """Find public, non-entry headers shared by two supplemental imports.

    A skipped include alone is not proof of ownership. Require an opened
    subtree in the earlier module, within its own public root. Never pull a
    later module forward, or infer ownership for a partial base PCM.
    """
    roots = {Path(h): name for name, paths in entries.items() for h in paths}
    public = {}
    for h, name in roots.items():
        owner = name.removeprefix("SBP")
        if "UE" + owner not in pins:
            public.setdefault(name, set()).update(
                p for p in h.parents if p.name in ("Public", "Classes") and p.parent.name == owner)
    first, seen, opened, shared = {}, {}, {}, {}
    stack = []
    for i, (depth, h) in enumerate(parse_includes(trace, resolve_parents=True)):
        del stack[depth - 1:]
        via = roots.get(h, stack[-1][0] if stack else None)
        if stack:
            name, parent = stack[-1]
            if name in public and parent not in roots and seen[parent][0] == name:
                opened.setdefault(parent, name)
        stack.append((via, h))
        seen.setdefault(h, (via, i))
        if via is None:
            continue
        first.setdefault(via, i)
        source = opened.get(h)
        if (source and source != via and seen[h][1] < first[via]
                and any(h.is_relative_to(root) for root in public[source])):
            shared.setdefault(source, {}).setdefault(h.as_posix(), None)
    return {k: list(v) for k, v in shared.items()}


def _prior_imports(visible, hidden):
    replay = {}
    for name, earlier in visible.items():
        own = "UE" + name.removeprefix("SBP")
        needed = [p for p in earlier if p == own or p in hidden.get(name, {})]
        if needed:
            replay[name] = needed
    return replay


@lru_cache(maxsize=4)
def _root_paths(ordered):
    return tuple(dict.fromkeys(map(Path, ordered)))


def _roots(args):
    # Includes are already in target search order. Track even currently empty
    # directories: a new file there can shadow a previously resolved header.
    return list(_root_paths(tuple(v for k, v in zip(args, args[1:]) if k in ("-I", "-isystem", "-iquote"))))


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


def _unchanged(project, folder, plan, build, record, report, headers=None):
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
            elif headers:
                # A grouped Editor surface deliberately skips the per-file
                # header cache. Its proof does not cover the extra imports.
                # Give those headers a separate cursor and require the exact
                # published digests. Keep binaries and control files on the
                # normal verifier, including the first hit after a rebuild.
                for path, expected in headers.items():
                    check.hashes.setdefault(path, expected)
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
    public_names = [name.removeprefix("UESBP") for name in names]
    validate_environment(result, public_names)
    result["script_pcm_modules"] = ",".join(public_names)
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
    # The additional boundaries are graph evidence, not new public entry
    # points. Keep the include order and run SCC condensation on all edges.
    siblings = _sibling_headers(entries, pins, trace)
    boundaries = {name: [*paths, *siblings.get(name, ())] for name, paths in entries.items()}
    plan = graph.plan(boundaries, group_prefix="UESBP")
    imports = imports_from_graph(plan)
    late = {}
    visible = _visible_pins(entries, pins, trace, late=late)
    required = sorted({pin for names in (*visible.values(), *late.values()) for pin in names})
    providers = {pin: build.module_inputs(Path(pins[pin]), inspection=out) for pin in required}
    hidden = graph.pinned_dependencies(entries, visible, providers)
    overlaps = _overlapping_pins(late, providers)
    prior = _prior_imports(visible, hidden)
    for name in sorted(set(prior) | set(overlaps)):
        imports[name] = [*prior.get(name, ()), *overlaps.get(name, ()), *imports.get(name, ())]
    code, files = render(entries, plan, out, header_sizes=False, imports=imports)
    files[out / "module.modulemap"] = code
    details = dict(**plan, imports=imports, pinned_edges=hidden, overlaps=overlaps, sibling_headers=siblings)
    files[out / "graph.json"] = json.dumps(details, indent=2, ensure_ascii=False) + "\n"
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
        return pinned, record


# A template overlay never owns the native headers. It imports a fixed set of
# already verified modules and serializes only operations on UE core types.
# In particular never paste arbitrary user expressions, overloads, classes or
# specializations from the previous translation unit into this module.
_TEMPLATE_MODULE = "UESBPContainerTemplates"
_CORE_IMPORT = "#pragma clang module import UECore\n"
_KEYS = frozenset("int8 int16 int32 int64 uint8 uint16 uint32 uint64 FName FString FGuid "
                  "FIntPoint FIntVector FIntVector2 FIntVector3".split())
_VALUES = _KEYS | frozenset("float double bool FVector FVector2D FColor FLinearColor FQuat FTransform".split())


def _template_header(hints, *, companion=False, lifetime=False):
    if not isinstance(hints, list) or not 0 < len(hints) <= 8:
        return ""
    # The carrier must be emitted, but must never become an external symbol
    # shared by two SBP groups or conflict with an inline PCM seed function.
    func = "static __attribute__((used)) void Anchor" if companion else "inline void Use"
    ops = {}
    for text in hints:
        if not isinstance(text, str) or len(text) > 128:
            continue
        key = re.fullmatch(r"TSet<([A-Za-z0-9]+)>", text)
        if key and key[1] in _KEYS:
            op = f"{func}(::{text}& S, const ::{key[1]}& K) {{ "
            if companion:
                op += (f"auto C = &::{text}::Contains; "
                       f"auto A = static_cast<::FSetElementId (::{text}::*)(const ::{key[1]}&, bool*)>(&::{text}::Add); "
                       "(void)(S.*C)(K); (S.*A)(K, nullptr); }")
            else:
                op += "(void)S.Contains(K); S.Add(K); }"
            ops[text] = op
            continue
        match = re.fullmatch(r"TMap<([A-Za-z0-9]+),(TArray<([A-Za-z0-9]+)>|[A-Za-z0-9]+)>", text)
        if not match or match[1] not in _KEYS or (match[3] or match[2]) not in _VALUES:
            continue
        op = f"{func}(::{text}& M, const ::{match[1]}& K"
        if match[3]:
            op += f", const {match[3]}& V"
        op += ") { "
        # A by-reference seed alone does not exercise creation or destruction.
        # Keep one local in both the PCM and its independently checked object.
        if lifetime and match[3]:
            op += f"::{text} Local; (void)Local; "
        op += "(void)M.Find(K); "
        if companion:
            # UE_FORCEINLINE_HINT may inline the call and leave no COMDAT in
            # the companion. Give Clang a real address use for those overloads.
            value_type = match[2] if match[2] in {"bool", "float", "double"} else "::" + match[2]
            op += (f"auto F = static_cast<{value_type}& (::{text}::*)(const ::{match[1]}&)>"
                   f"(&::{text}::FindOrAdd); ")
            if match[3]:
                op += (f"auto A = static_cast<::{match[2]}::SizeType (::{match[2]}::*)(const ::{match[3]}&)>"
                       f"(&::{match[2]}::Add); ((M.*F)(K).*A)(V); }}")
            else:
                op += "(M.*F)(K); }"
        else:
            op += "M.FindOrAdd(K)" + (".Add(V); }" if match[3] else "; }")
        ops[text] = op
    if not ops:
        return ""
    return "namespace UEClingContainerSeed {\n" + "\n".join(ops[k] for k in sorted(ops)) + "\n}\n"


def _template_binding(pinned, folder, record):
    generation, inputs = record["generation"], record["inputs"]
    if not re.fullmatch(r"[a-f0-9]{32}", generation):
        raise ValueError("Invalid template generation")
    out = folder / generation
    header, module_map, obj = out / "Containers.h", out / "module.modulemap", out / "Containers.obj"
    files = list((out / "pcm").rglob("*.pcm"))
    if (len(files) != 1 or files[0].stem.split("-")[0] != _TEMPLATE_MODULE or
            set(inputs) != {str(header), str(module_map), str(files[0]), str(obj)}):
        raise ValueError("Incomplete template generation")
    args = readonly_module_args([*pinned["arguments"], "-fmodule-map-file=" + module_map.as_posix(),
                                 "-DUECLING_SBP_CONTAINER_PCM=1"], [str(files[0])])
    env = dict(pinned, arguments=args, pcm=[*pinned["pcm"], str(files[0])], libraries=[*pinned["libraries"], str(obj)],
               identity=_key([pinned["identity"], generation, inputs]), template_pcm="hit")
    validate_environment(env, pinned["script_pcm_modules"].split(","))
    return env


def _container_object(build, out, args, header):
    # A PCM may deserialize a specialization as a declaration. Compile the
    # matching definitions once, from UECore only. Never instantiate editor
    # headers here: some contain global registration and static constructors.
    from PcmCoff import headers
    src, obj = out / "Containers.cpp", out / "Containers.obj"
    src.write_text(_CORE_IMPORT + header, encoding="utf-8")
    _compile(build, out, "companion", [*args, "-ffunction-sections", "-c", src.as_posix(), "-o", obj.as_posix()])
    data = obj.read_bytes()
    sections, _, _ = headers(data)
    if not any(name == b".text" and size for name, size, *_ in sections):
        raise ValueError("Empty container implementation")
    for name, size, start, _, _, flags in sections:
        if not size:
            continue
        if (flags & 0x80000000 or name not in {b".text", b".xdata", b".pdata", b".rdata", b".debug$S",
                                               b".debug$T", b".drectve", b".llvm_addrsig"} or
                (name == b".drectve" and b"/export:" in data[start:start + size].lower())):
            raise ValueError("Stateful container implementation")
    return obj


def _produce_templates(project, folder, plan, pinned, prefix, header, companion, token, parent):
    # No implicit discovery in the consumer. If the overlay pulls in any
    # additional files outside the validated include graph, discard it.
    with locked_cache(folder):
        out = folder / uuid.uuid4().hex
        out.mkdir()
        build = _build(project, folder, plan)
        h, mod, use = out / "Containers.h", out / "module.modulemap", out / "Use.cpp"
        # Keep the seed and its object in the same scope. Importing all
        # script headers into the seed would also serialize unrelated editor
        # types and make them reachable twice. Verify the full prefix below.
        h.write_text(_CORE_IMPORT + header, encoding="utf-8")
        mod.write_text('module ' + _TEMPLATE_MODULE + ' { header "Containers.h" }\n', encoding="utf-8")
        text = prefix + "#pragma clang module import " + _TEMPLATE_MODULE + "\n"
        use.write_text(text, encoding="utf-8")
        args = [a for a in pinned["arguments"] if a != "-fno-implicit-modules"]
        _compile(build, out, "produce", [*args, "-fmodule-map-file=" + mod.as_posix(),
                                         "-fmodules-cache-path=" + (out / "pcm").as_posix(),
                                         "-Werror=undefined-inline", "-fsyntax-only", use.as_posix()])
        pcm, = (out / "pcm").rglob("*.pcm")
        known = {h, mod, *map(Path, parent["inputs"]), *map(Path, pinned["pcm"])}
        known.update(Path(a.split("=", 1)[1]) for a in args if a.startswith("-fmodule-map-file="))
        extra = build.module_inputs(pcm) - known
        if extra:
            raise ValueError("New template header dependency: " + str(next(iter(extra))))
        obj = _container_object(build, out, pinned["arguments"], companion)
        record = dict(token=token, generation=out.name, inputs=build.snapshot({h, mod, pcm, obj}))
        bound = _template_binding(pinned, folder, record)
        log = _compile(build, out, "verify", [*bound["arguments"], "-Werror=undefined-inline",
                                              "-fsyntax-only", "-Rmodule-import", use.as_posix()])
        if "importing module '" + _TEMPLATE_MODULE + "'" not in log:
            raise ValueError("Template PCM not imported")
        verify_target(plan)
        check = _build(project, folder, plan)
        if not check.unchanged(parent["inputs"]) or not check.unchanged(record["inputs"]):
            raise ValueError("Inputs changed during template preparation")
        write_json(folder / "current.json", record, compact=True)


def _template_seed(request):
    if request.get("adopted") or request.get("generated_arguments"):
        return None
    lifetime = request.get("warm_container_lifetime") is True
    header = _template_header(request.get("containers"), lifetime=lifetime)
    if not header:
        return None
    return header, _template_header(request["containers"], companion=True, lifetime=lifetime)


def _template_token(pinned, prefix, seed):
    return _key(["containers-4", _CORE_IMPORT, pinned["identity"], pinned["arguments"], prefix, *seed])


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
        self.header_proof = None
        self.executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="SBP-PCM")

    def close(self):
        self.executor.shutdown(wait=False, cancel_futures=True)

    def _run(self, folder, plan, context, surface, token, job, cache, reader):
        start = time.monotonic()
        try:
            if shutil.disk_usage(self.session).free < 256 * 1024 ** 2:
                raise ValueError("Low disk space")
            published = _produce(self.project, folder, plan, context, surface, token, cache, reader or self.file_search)
            result = dict(ok=True)
        except Exception as error:
            if reader is None:
                self.file_search = NativeSearch()
            result = dict(ok=False, error=str(error)[-1800:])
        result.update(seconds=round(time.monotonic() - start, 3), modules=surface[0])
        write_json(self.session / (job + ".imports.result.json"), result)
        checkpoint = self.file_search.fork_inventories(cache) if result["ok"] and reader is None else None
        return (0, checkpoint, published) if result["ok"] else (time.monotonic() + 60, None, None)

    def _verified_inputs(self, folder, plan, build, record, report):
        # One bounded, opportunistic proof per service. Only the foreground
        # consumes it, and only after the producer has verified the bytes
        # against this exact generation and published its journal cursors.
        if plan.get("win64_usn_cache") is not True or len(record["inputs"]) < 96:
            return _unchanged(self.project, folder, plan, build, record, report)
        headers = {p: h for p, h in record["inputs"].items()
                   if p.endswith((".h", ".hpp", ".inl", ".inc"))}
        key = (folder, record["generation"], headers)
        verified = None
        if self.header_proof is not None:
            old, task = self.header_proof
            if key != old:
                task.cancel()
                self.header_proof = None
            elif task.done() and not build.header_cache:
                try:
                    proof = task.result()
                    if proof is not None:
                        if proof.reusable() == headers:
                            verified = headers
                        else:
                            self.header_proof = None
                except Exception:
                    # A failed optional job cannot authorize reuse. Do not
                    # queue it again on every edit of the same generation.
                    pass
        if not _unchanged(self.project, folder, plan, build, record, report, verified):
            return False
        if verified is not None:
            report(f"SBP headers verified as a group={len(verified)}")
        if self.header_proof is None and len(headers) >= 96:
            try:
                self.header_proof = key, self.executor.submit(prove_headers, headers)
            except (OSError, RuntimeError):
                pass  # Thread creation failed or service is shutting down.
        return True

    def _run_templates(self, job, plan, prefix, seed, *, published=None, preceding=None):
        start = time.monotonic()
        try:
            if preceding is not None:
                # Both tasks use the same single-producer queue. Never wait
                # on the Editor thread and never read an unverified pointer
                # to "current" from another producer.
                published = preceding.result()[2]
                if not published:
                    raise ValueError("Supplemental PCM build did not publish an environment")
            pinned, parent = published
            if shutil.disk_usage(self.session).free < 256 * 1024 ** 2:
                raise ValueError("Low disk space")
            token = _template_token(pinned, prefix, seed)
            _produce_templates(self.project, self.cache / token[:24], plan, pinned,
                               prefix, *seed, token, parent)
            result = dict(ok=True)
        except Exception as error:
            result = dict(ok=False, error=str(error)[-1800:])
        result.update(seconds=round(time.monotonic() - start, 3), modules=[_TEMPLATE_MODULE])
        write_json(self.session / (job + ".imports.result.json"), result)
        return (0 if result["ok"] else time.monotonic() + 60), None, None

    def _templates(self, pinned, prefix, request, plan, parent, build, report):
        seed = _template_seed(request)
        if not seed:
            return pinned
        token = _template_token(pinned, prefix, seed)
        folder = self.cache / token[:24]
        if token in self.jobs:
            job, task = self.jobs[token]
            return dict(pinned, template_pcm="cooldown" if task.done() else "pending", template_job=job)
        path = folder / "current.json"
        if path.is_file():
            try:
                record = json.loads(path.read_bytes())
                if record["token"] == token:
                    bound = _template_binding(pinned, folder, record)
                    if bound["identity"] in request.get("rejected", ()):
                        return pinned
                    if build.unchanged(record["inputs"]):
                        report("SBP template PCM hit " + token[:12])
                        return bound
            except (KeyError, TypeError, OSError, ValueError) as error:
                report("SBP template PCM invalid: " + str(error)[:160])
        # The speculative job key only coalesces scheduling. Reuse must
        # pass the exact generation token and input checks above.
        follow = self.jobs.get((parent["token"], seed))
        if follow:
            job, task = follow
            return dict(pinned, template_pcm="cooldown" if task.done() else "pending", template_job=job)
        if sum(not t.done() for _, t in self.jobs.values()) >= 8:
            return pinned
        job = uuid.uuid4().hex
        self.jobs[token] = job, self.executor.submit(self._run_templates, job, plan, prefix, seed,
                                                     published=(pinned, parent))
        report("SBP template PCM queued " + token[:12] + " " + job)
        return dict(pinned, template_pcm="queued", template_job=job)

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
            token = _key([5, context["identity"], context["arguments"], context["pcm"],
                          plan["target_inputs"], surface])
            folder = self.cache / token[:24]
            state = dict(script_pcm_modules=",".join(n.removeprefix("UESBP") for n in names))
            for key, (job, task) in list(self.jobs.items()):
                if task.done():
                    retry, checkpoint, _ = (0, None, None) if task.exception() else task.result()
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
                            and self._verified_inputs(folder, plan, build, record, report)):
                        pinned = _bind(context, folder, names, record)
                        if pinned["identity"] in request.get("rejected", ()):
                            report("SBP PCM rejected by consumer, keeping text")
                            return dict(base, script_pcm="rejected", **state)
                        report("SBP PCM hit " + state["script_pcm_modules"] +
                               f" scanned={build.native_search.scans if build.native_search else 0}")
                        pinned = dict(pinned, script_pcm="hit", **state)
                        return self._templates(pinned, surface[2], request, plan, record, build, report)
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
            # Queue the known container work now. The parent can be used
            # while it runs and a bad template never poisons its parent.
            if request.get("warm_container_lifetime") is True and not request.get("rejected"):
                seed = _template_seed(request)
                if (seed and (token, seed) not in self.jobs and
                        sum(not t.done() for _, t in self.jobs.values()) < 8):
                    follow = uuid.uuid4().hex
                    try:
                        future = self.executor.submit(self._run_templates, follow, plan, surface[2],
                                                      seed, preceding=task)
                    except (OSError, RuntimeError):
                        pass  # Normal on-demand scheduling remains available.
                    else:
                        self.jobs[token, seed] = follow, future
                        state.update(template_pcm="queued", template_job=follow)
                        report("SBP template PCM queued after imports " + follow)
            return dict(base, script_pcm="queued", script_pcm_job=job, **state)
        except Exception as error:
            report("SBP optional PCM unavailable: " + str(error)[:180])
            return base
