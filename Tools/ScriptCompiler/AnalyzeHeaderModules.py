"""Generate an inspectable candidate map from a UBT target and successful Clang
-H -fshow-skipped-includes traces collected without PCMs or PCH. No implicit
compilation, installation or mutation of the active Editor environment.
"""
import argparse
from collections import defaultdict
from functools import lru_cache
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess

from GenerateHeaderModules import MSVC_WINDOWS, add_required_headers, textual_reason
from HeaderModuleGraph import IncludeGraph, header_name, identifier, imports_from_graph, render


def scan_arguments(arguments):
    """Make a dependency-only probe from a UECling syntax-only Worker request.

    Drop only known PCM bindings and the paired incremental frontend option.
    Keep target defines, packing, forced includes and search order. This mode
    rejects PCH and output actions; a failed scan never publishes a map.
    """
    if (not arguments or arguments[0] != "clang" or "-fsyntax-only" not in arguments
            or not all(isinstance(a, str) for a in arguments)):
        raise ValueError("Expected a clang -fsyntax-only Worker request")
    source = Path(arguments[-1])
    if not source.is_absolute() or not source.is_file():
        raise ValueError(f"Missing absolute source input {source}")
    prefix = []
    for arg in arguments[:-1]:
        if (arg.startswith(("-include-pch", "-include-pth", "-emit-", "@", "-save-temps"))
                or arg in ("-c", "-o", "-S", "-E", "-M", "-MD", "-MMD", "-MF", "-MT",
                           "-MJ", "-MG", "-dependency-file")):
            raise ValueError(f"Unsupported source request option {arg}")
        if arg == "-fincremental-extensions" and prefix and prefix[-1] == "-Xclang":
            prefix.pop()
            continue
        if arg in ("-fsyntax-only", "-fmodules", "-fcxx-modules", "-fno-implicit-module-maps",
                   "-fno-implicit-modules", "-gmodules", "-fpch-validate-input-files-content",
                   "-Rmodule-import", "-Rmodule-build", "-H", "-fshow-skipped-includes"):
            continue
        if not arg.startswith(("-fmodule-map-file=", "-fmodule-file=", "-fmodules-cache-path=")):
            prefix.append(arg)
    return prefix, source


def scan(worker, requests, out):
    from BuildIncremental import write_response
    if not worker.is_file():
        raise ValueError(f"Missing Worker {worker}")
    traces = []
    inputs = {}
    config = None
    for i, request in enumerate(requests):
        data = request.read_bytes()
        flags, source = scan_arguments([json.loads(s) for s in data.decode("utf-8-sig").splitlines() if s])
        if config is not None and flags != config:
            raise ValueError("Different compile environments require separate analyses")
        config = flags
        trace, response, dep = (out / f"scan-{i}.{ext}" for ext in ("log", "rsp", "d"))
        inputs[request.as_posix()] = sha256(data).hexdigest()
        before = sha256(source.read_bytes()).hexdigest()
        write_response(response, [*flags, "-x", "c++", "-M", "-MV", "-H", "-fshow-skipped-includes",
                                  "-MT", "UEClingDependencies", "-MF", dep.as_posix(), source.as_posix()])
        with trace.open("wb") as log:
            result = subprocess.run([worker, "--compile-only", response], cwd=out, stdout=log,
                                    stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=180)
        if result.returncode or not dep.is_file() or not dep.stat().st_size:
            raise ValueError(f"Dependency scan failed ({result.returncode}). See {trace}")
        if before != sha256(source.read_bytes()).hexdigest():
            raise ValueError(f"Source changed during scan: {source}")
        inputs[source.as_posix()] = before
        traces.append(trace)
    return traces, inputs


def public_roots(target):
    """Never expose a search path belonging to a different module or Private."""
    roots = {}
    for name, info in target["Modules"].items():
        if info["Type"] != "CPlusPlus":
            continue
        directory = Path(info["Directory"])
        for root in map(Path, info.get("PublicIncludePaths", ())):
            if root.parent != directory or root.name not in ("Public", "Classes"):
                continue
            if not root.is_absolute() or ".." in root.parts:
                raise ValueError(f"Invalid public root {root}")
            if roots.setdefault(root, name) != name:
                raise ValueError(f"Ambiguous ownership of {root}")
    return roots


def candidates(target, graph, roots, *, win32_imports=None, preamble=MSVC_WINDOWS):
    @lru_cache(maxsize=None)
    def owner(directory):
        if directory in roots:
            return roots[directory]
        return next((roots[p] for p in directory.parents if p in roots), None)

    owners = {p: n for p in graph.files if (n := owner(p.parent))}
    boundaries = graph.boundaries(owners)
    excluded, entries = {}, {}
    for name, paths in boundaries.items():
        selected = {}
        for path in paths:
            reason = textual_reason(path)
            if reason:
                excluded[path.as_posix()] = reason
            else:
                selected[path] = set()
        if selected:
            entries[name] = selected
    if not entries:
        raise ValueError("The traces contain no eligible public UE headers")
    selected = {n: target["Modules"][n] for n in entries}
    add_required_headers(target, selected, roots, entries, win32_imports=win32_imports, preamble=preamble)
    return {n: list(v) for n, v in entries.items()}, excluded, owners


def catalog_text(roots, claimed):
    """Index every other public header as textual, never auto-build an
    unobserved header, and do not walk nested links into other source trees.
    """
    is_junction = getattr(os.path, "isjunction", lambda path: False)
    by_name = defaultdict(set)
    for root, name in roots.items():
        if not root.is_dir():
            continue
        def onerror(exc):
            raise exc
        for directory, folders, files in os.walk(root, onerror=onerror):
            base = Path(directory)
            folders[:] = [f for f in folders if f.casefold() not in ("private", "internal")
                          and not (base / f).is_symlink() and not is_junction(base / f)
                          and base / f not in roots]
            for filename in files:
                if not filename.lower().endswith((".h", ".hpp", ".hh", ".hxx")):
                    continue
                if filename.lower().endswith((".generated.h", ".inl.h")):
                    continue
                path = base / filename
                if path not in claimed and not path.is_symlink():
                    by_name[name].add(path)
    # Separate namespace from the physical PCMs so an observed owner can
    # keep private textual dependencies unmodified when the catalog changes.
    lines = []
    for name, paths in sorted(by_name.items()):
        lines.append(f'module Catalog_{identifier(name)} {{')
        # Header sizes activate Clang's lazy module-map lookup. They never
        # replace content validation in the producer's input manifest.
        lines.extend(f'  textual header "{header_name(p)}" {{ size {p.stat().st_size} }}'
                     for p in sorted(paths))
        lines.append('}')
    return '\n'.join(lines) + '\n', {k: len(v) for k, v in sorted(by_name.items())}


def generate(target, graph, folder, *, scope="direct", select=None, catalog=False,
             style="flat", preimport=True, header_sizes=True, win32_imports=None, preamble=MSVC_WINDOWS):
    roots = public_roots(target)
    all_entries, excluded, owners = candidates(target, graph, roots, win32_imports=win32_imports, preamble=preamble)
    analysis = graph.plan(all_entries)
    direct = {owners[p] for p in graph.roots if p in owners}
    if select is not None:
        requested = set(select)
        missing = requested - set(all_entries)
        if missing:
            raise ValueError(f"No observed eligible entry for {sorted(missing)}")
    elif scope == "direct":
        requested = direct
    elif scope == "observed":
        requested = set(all_entries)
    else:
        raise ValueError(f"Unknown scope {scope!r}")
    # A selection always retains its entire strongly connected component.
    # Recompute edges across the remaining textual modules after pruning.
    enabled = {n for group in analysis['modules'].values() if requested.intersection(group) for n in group}
    if not enabled:
        raise ValueError("No observed module in this selection")
    entries = {n: v for n, v in all_entries.items() if n in enabled}
    selected = graph.plan(entries)
    imports = imports_from_graph(selected) if preimport else {}
    code, files = render(entries, selected, folder, style=style, imports=imports, header_sizes=header_sizes)
    catalog_owners = {}
    if catalog:
        text, catalog_owners = catalog_text(roots, {p for v in entries.values() for p in v})
        code += text
    info = dict(schema=1, target=target["Name"], configuration=target["Configuration"],
                platform=target["Platform"], scope="selected" if select else scope,
                layout=style, target_modules=len(target["Modules"]), public_roots=len(roots),
                analysis=analysis, active=selected, direct=sorted(direct), imports=imports,
                entries={k: [h.as_posix() for h in v] for k, v in entries.items()},
                textual=excluded, catalog=catalog_owners,
                observed_headers=len(owners), observed_entries=sum(map(len, all_entries.values())))
    return code, files, info


def editor_bundle(target, trace, folder, *, scope, header_sizes, win32_imports, preamble):
    """Produce the map and all wrappers inside one unpublished Editor action.

    Never put a relative wrapper into the shared plain-map directory. It must
    be fingerprinted with its neighbors and revalidated on the next cache hit.
    """
    graph = IncludeGraph()
    graph.add(trace.read_text(encoding="utf-8-sig"), trace.name)
    bundle = folder / "graph"
    code, files, info = generate(target, graph, bundle, scope=scope, header_sizes=header_sizes,
                                 win32_imports=win32_imports, preamble=preamble)
    bundle.mkdir()
    module_map = bundle / "module.modulemap"
    files[module_map] = code
    outputs = {}
    declaration = sha256()
    for path, text in sorted(files.items()):
        data = text.encode("utf-8")
        declaration.update(path.name.encode("utf-8") + b"\0" + sha256(data).digest())
        path.write_bytes(data)
        outputs["map" if path == module_map else path.name] = path
    info["header_sizes"] = header_sizes
    info["declarations_sha256"] = declaration.hexdigest()
    info["physical_modules"] = list(info["active"]["modules"])
    return outputs, info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ubt", type=Path, required=True, help="UBT JsonExport target")
    sources = parser.add_mutually_exclusive_group(required=True)
    sources.add_argument("--traces", type=Path, nargs="+",
                         help="Successful text-mode -H -fshow-skipped-includes logs for the SAME target")
    sources.add_argument("--responses", type=Path, nargs="+", help="Trusted absolute UECling syntax-only .rsp inputs")
    parser.add_argument("--worker", type=Path, help="Matching UEClingScriptCompiler.exe for --responses")
    choice = parser.add_mutually_exclusive_group()
    choice.add_argument("--scope", choices=("direct", "observed"), default="direct")
    choice.add_argument("--select", nargs="+", help="Keep these observed owners and all members of their cycles")
    parser.add_argument("--catalog", action="store_true", help="Also index other public headers as textual")
    parser.add_argument("--layout", choices=("flat", "submodules", "explicit"), default="flat")
    parser.add_argument("--no-preimport", action="store_true", help="Leave DAG imports to the headers")
    parser.add_argument("--output", type=Path, required=True, help="New candidate directory")
    args = parser.parse_args()
    graph = IncludeGraph()
    hashes = {}
    if bool(args.responses) != bool(args.worker):
        parser.error("--responses and --worker must be used together")
    data = args.ubt.read_bytes()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    traces, sources = scan(args.worker.resolve(), args.responses, out) if args.responses else (args.traces, {})
    for trace in traces:
        contents = trace.read_bytes()
        graph.add(contents.decode("utf-8-sig"), trace.as_posix())
        hashes[trace.as_posix()] = sha256(contents).hexdigest()
    code, files, info = generate(json.loads(data), graph, out, scope=args.scope, select=args.select,
                                 catalog=args.catalog, style=args.layout, preimport=not args.no_preimport)
    if args.ubt.read_bytes() != data:
        raise ValueError("UBT target changed during analysis")
    info.update(ubt_sha256=sha256(data).hexdigest(), traces=hashes, sources=sources)
    files[out / "module.modulemap"] = code
    info["outputs"] = {p.name: sha256(s.encode("utf-8")).hexdigest() for p, s in files.items()}
    # Atomic publication is the responsibility of the validated producer.
    # This stand-alone tool never overwrites an existing generation.
    for path, text in files.items():
        path.write_text(text, encoding="utf-8", newline="\n")
    (out / "graph.json").write_text(json.dumps(info, indent=2, ensure_ascii=False) + "\n",
                                     encoding="utf-8", newline="\n")
    print(json.dumps(dict(observed=len(info["analysis"]["owner_to_pcm"]), cycles=info["analysis"]["cycles"],
                          active=len(info["entries"]), modules=len(info["active"]["modules"]),
                          catalog_headers=sum(info["catalog"].values()))))


if __name__ == "__main__":
    main()
