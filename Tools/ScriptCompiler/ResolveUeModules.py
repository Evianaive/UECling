"""Opt-in module discovery for standalone Win64 file builds with UBT JsonExport."""
import hashlib
import json
import re
import time
from collections import OrderedDict
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
from functools import lru_cache
from pathlib import Path

from GenerateHeaderModules import (MSVC_WINDOWS, generate, import_library_path, parse_includes,
                                   public_dependencies, textual_reason, trace_includes, uses_win32_imports)


class MissingPublicHeader(ValueError):
    """A valid relative spelling without a C++ public header match."""


class ModuleIndex:
    def __init__(self, target, manifest):
        if target["Platform"] != "Win64" or target["Configuration"] != "Development":
            raise ValueError("Automatic UE modules require a Win64 Development export")
        if target["Name"] != manifest["TargetName"] or not target["Name"].endswith("Editor"):
            raise ValueError("Expected UBT and UHT exports for the same Editor target")
        self.target = target
        self.modules = target["Modules"]
        self.scan_reports = OrderedDict()
        self.generated = {}
        self.headers = {}
        for entry in manifest["Modules"]:
            name = entry["Name"]
            if name not in self.modules:
                continue
            if Path(entry["BaseDirectory"]) != Path(self.modules[name]["Directory"]):
                raise ValueError(f"UBT and UHT disagree on the root for {name}")
            self.generated[name] = entry["OutputDirectory"]
            for key in ("PublicHeaders", "ClassesHeaders"):
                for header in entry.get(key, []):
                    self.headers[Path(header)] = name
        self.roots = {}
        self.native_roots = {}
        for name, module in self.modules.items():
            if module["Type"] == "CPlusPlus":
                for root in module["PublicIncludePaths"]:
                    root = Path(root)
                    self.roots.setdefault(root, set()).add(name)
                    if root.name in {"Public", "Classes"} and root.parent == Path(module["Directory"]):
                        self.native_roots.setdefault(root, set()).add(name)
        self.binaries = {}
        for binary in target["Binaries"]:
            if binary["Type"] == "DynamicLinkLibrary":
                for name in binary["Modules"]:
                    self.binaries[name] = Path(binary["File"])

    def owner(self, spelling):
        """Never choose between two public headers by incidental JSON order."""
        path = Path(spelling)
        if path.anchor or ".." in path.parts:
            raise ValueError(f"Unresolved non-module include: {spelling}")
        hits = {}
        for root, names in self.roots.items():
            file = root / path
            if not file.is_file():
                continue
            actual = self.headers.get(file)
            for name in names:
                if actual is None or actual == name:
                    hits[name, file] = actual is not None
        if not hits:
            raise MissingPublicHeader(f"No UE public header for {spelling} in this UBT target")
        if len(hits) != 1:
            detail = ", ".join(f"{name}: {file}" for name, file in sorted(hits))
            raise ValueError(f"Ambiguous UE include {spelling}: {detail}")
        (name, file), reflected = next(iter(hits.items()))
        return dict(include=spelling.replace("\\", "/"), module=name, header=str(file), uht=reflected)

    def nested_system_module(self, spelling, modules, inputs):
        """Allow an SDK header requested by a public native header in the probe.

        An engine module can consume an External module privately yet include
        its SDK from a public header. Only look at the external module's public
        system roots. Do not make it a script entry point or link dependency.
        """
        path = Path(spelling)
        if path.anchor or ".." in path.parts or not path.name:
            return None
        providers = {}
        for module in self.compile_modules(sorted(modules)):
            # UBT can also expose an External SDK solely for header lookup.
            # Require the same public include site for both kinds of edges.
            owner = self.modules[module]
            candidates = dict.fromkeys([*owner.get("PrivateDependencyModules", []),
                                        *owner.get("PrivateIncludePathModules", [])])
            for name in candidates:
                sdk = self.modules.get(name)
                if not sdk or sdk["Type"] != "External":
                    continue
                for value in sdk.get("PublicSystemIncludePaths", []):
                    root = Path(value)
                    header = root / path
                    if root.is_absolute() and header.is_file() and header.resolve().is_relative_to(root.resolve()):
                        providers.setdefault(module, set()).add((name, header))
        if not providers:
            return None
        # Check the include site in an actual input, not just the presence
        # of an SDK with a similarly named file somewhere in the target.
        pattern = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*[<"]([^>"]+)[>"]', re.M)
        hits = set()
        for item in inputs():
            native = self.native_header(item)
            if native and native["module"] in providers:
                names = pattern.findall(item.read_bytes())
                if any(Path(inc.decode("utf-8", "replace")) == path for inc in names):
                    hits.update(providers[native["module"]])
        if len(hits) > 1:
            detail = ", ".join(f"{name}: {file}" for name, file in sorted(hits))
            raise ValueError(f"Ambiguous nested UE system include {spelling}: {detail}")
        return next(iter(hits))[0] if hits else None

    def library(self, name):
        dll = self.binaries.get(name)
        if not dll or not dll.is_file() or dll.suffix.lower() != ".dll":
            raise ValueError(f"No Win64 module DLL for {name}: {dll}")
        lib = import_library_path(dll, name)
        if not lib.is_file():
            raise ValueError(f"No matching import library for {name}: {lib}")
        return str(lib)

    def public_dependencies(self, names):
        return public_dependencies(self.modules, names)

    def add_engine_source(self, node):
        # UEBuildTarget supplies Engine/Source globally. Public headers such
        # as UObject/CoreRedirects.h use paths starting with Runtime/. Keep
        # this in the regular search inventory, including the initial -MG scan.
        core = self.modules.get("Core")
        if not core:
            return
        directory = Path(core["Directory"])
        root = directory.parent.parent
        if (root.name == "Source" and directory == root / "Runtime/Core" and
                root not in map(Path, node.get("include_dirs", []))):
            node.setdefault("include_dirs", []).append(str(root))

    def native_header(self, path):
        for root in path.parents:
            owners = self.native_roots.get(root)
            if owners:
                if len(owners) != 1:
                    raise ValueError(f"Ambiguous module ownership for {path}")
                name = next(iter(owners))
                if self.headers.get(path, name) != name:
                    raise ValueError(f"UBT and UHT disagree on {path}")
                return dict(include=path.relative_to(root).as_posix(), module=name,
                            header=str(path), uht=path in self.headers)

    def visible_entries(self, trace):
        for entry in self.entries_for_trace(trace.read_bytes()):
            yield entry.copy()

    def entries_for_trace(self, data):
        # Stop at the first native header on each branch. Its descendants
        # are compilation inputs, not necessarily script link dependencies.
        native_depth = None
        entries = []
        for depth, path in parse_includes(data.decode("utf-8", errors="replace"), resolve_parents=True):
            if native_depth and depth > native_depth:
                continue
            native_depth = None
            item = self.native_header(path)
            if item:
                native_depth = depth
                entries.append(item)
        return tuple(entries)

    def scan_report(self, build, scan, dependency_names):
        # The action has already validated both output hashes. Retain just
        # the short list of visible UE entries and unresolved spellings for
        # this UBT/UHT snapshot, never entire traces or lookup results.
        trace, depfile = scan["trace"], scan["dependencies"]
        key = build.file_hash(trace), build.file_hash(depfile)
        report = self.scan_reports.get(key)
        if report is None:
            data = trace.read_bytes()
            missing = unresolved_names(dependency_names(depfile))
            report = self.entries_for_trace(data), missing
            # Parent components may traverse a different junction next time.
            if not re.search(rb'[/\\]\.\.[/\\]', data):
                self.scan_reports[key] = report
                if len(self.scan_reports) > 256:
                    self.scan_reports.popitem(last=False)
        else:
            self.scan_reports.move_to_end(key)
        entries, missing = report
        return [item.copy() for item in entries], missing

    def pcm_candidates(self, trace):
        # Bound automatic promotion to native entry headers and their first
        # level of includes. Clang will still parse their transitive inputs.
        selected = set()
        allowed = set()
        for depth, path in trace_includes(trace):
            if depth > 2:
                continue
            item = self.native_header(path)
            if depth == 1:
                allowed = set(self.public_dependencies([item["module"]])) if item else set()
            if item and item["module"] in allowed and not textual_reason(path):
                selected.add(item["module"])
        return sorted(selected)

    def compile_modules(self, names):
        # UBT visits PublicIncludePathModules without walking their link
        # dependencies. AddModuleToCompileEnvironment still supplies their
        # public definitions and API macros to every consumer.
        search = list(self.public_dependencies(names))
        seen = set(search)
        for name in search:
            for child in self.modules[name].get("PublicIncludePathModules", []):
                if child not in seen:
                    seen.add(child)
                    search.append(child)
        return search

    def expand(self, node, names, *, native_search=None, cache=None):
        args = node.setdefault("arguments", [])
        defined = {arg[2:].split("=")[0] for arg in args if arg.startswith(("-D", "-U"))}
        paths = {Path(p) for key in ("include_dirs", "system_include_dirs") for p in node.get(key, [])}
        for name in self.compile_modules(names):
            module = self.modules[name]
            roots = list(module["PublicIncludePaths"])
            if self.generated.get(name):
                roots.append(self.generated[name])
            for key, values in (("include_dirs", roots),
                                ("system_include_dirs", module.get("PublicSystemIncludePaths", []))):
                for value in values:
                    path = Path(value)
                    if path in paths:
                        continue
                    # Only skip is_dir() for a canonical root whose directory
                    # and ancestors are covered by this build's journal delta.
                    if ((native_search and native_search.resolved_directory(path, cache)) or path.is_dir()):
                        paths.add(path)
                        node.setdefault(key, []).append(value)
            defs = list(module["PublicDefinitions"])
            if module["Type"] == "CPlusPlus":
                defs.extend(name.upper() + end + "=DLLIMPORT" for end in ("_API", "_NON_ATTRIBUTED_API"))
            for definition in defs:
                macro = definition.split("=")[0]
                if macro not in defined:
                    args.append("-D" + definition)
                    defined.add(macro)


def scan_args(node, resolve):
    # The incremental parser keeps accepting new buffers at EOF. Dependency
    # preprocessing needs the normal finite-input mode, not that parser.
    args = ["clang", "--no-default-config", "-nostdinc"]
    for flag in node.get("arguments", []):
        if flag == "-fincremental-extensions":
            if args[-1] == "-Xclang":
                args.pop()
        else:
            args.append(flag)
    for key, flag in (("include_dirs", "-I"), ("system_include_dirs", "-isystem")):
        for path in node.get(key, []):
            args.extend([flag, resolve(path).as_posix()])
    return args


@lru_cache(maxsize=1)
def load_index(ubt, uht):
    # The file server can reuse the parsed index only for identical exports.
    return ModuleIndex(json.loads(ubt), json.loads(uht))


@lru_cache(maxsize=2)
def export_digest(contents):
    # Key by the two full byte strings, never by a timestamp or a path.
    # Equal-length edits with restored timestamps must invalidate the index.
    return hashlib.sha256(contents).hexdigest()


def target_index(build, config):
    snapshots = getattr(build, "target_exports", {})

    def read(name):
        path = build.path(config[name])
        return snapshots[str(path)] if str(path) in snapshots else path.read_bytes()

    return load_index(read("ubt"), read("uht"))


_PREFIX_TOKEN = re.compile(
    rb'(?P<header>#[ \t]*include[ \t]*(?:"[\w./-]+"|<[\w./-]+>)[ \t]*(?://[^\r\n]*)?\r?\n)'
    rb'|[ \t\r\n]+|//[^\r\n]*|/\*.*?\*/', re.S)


_BODY_GUARD = re.compile(
    rb'[ \t]*#[ \t]*(?:(if|elif)[ \t]+!?[ \t]*[A-Za-z_]\w*'
    rb'|(ifdef|ifndef)[ \t]+[A-Za-z_]\w*|(else|endif))[ \t]*(?://[^#\r\n]*)?')


def code_guards_only(body):
    """A conditional in code after the last include need not rerun Clang -M."""
    if b"#" not in body:
        return True
    # Never interpret macro values. Only balanced guards over ordinary
    # identifiers are eligible. Reject every other '#' even in disabled code.
    # The caller already rejects splices, digraphs and trigraphs.
    seen_else = []
    for line in body.splitlines():
        if b"#" not in line:
            continue
        match = _BODY_GUARD.fullmatch(line)
        if not match:
            return False
        token = match[1] or match[2] or match[3]
        if token in (b"if", b"ifdef", b"ifndef"):
            seen_else.append(False)
        elif not seen_else:
            return False
        elif token == b"endif":
            seen_else.pop()
        elif seen_else[-1]:
            return False
        elif token == b"else":
            seen_else[-1] = True
    return not seen_else


def plain_prefix(source):
    """Conservative cache eligibility only. Clang still resolves every include."""
    data = source.read_bytes().removeprefix(b"\xef\xbb\xbf")
    # Ordinary string escapes (e.g. JSON text) don't splice physical lines.
    # Reject splices even in comments, digraphs and possible trigraphs.
    if re.search(rb'%:|\?\?|\\[ \t\v\f]*(?:[\r\n]|\Z)', data):
        return None
    pos = end = 0
    while match := _PREFIX_TOKEN.match(data, pos):
        pos = match.end()
        if match.lastgroup == "header":
            end = pos
    if end and code_guards_only(data[end:]):
        try:
            return data[:end].decode("utf-8")
        except UnicodeDecodeError:
            return None


def scan_identity(source, registration_directory):
    # Generated UHT code has interleaved directives. Only the driver's
    # immutable registration output can opt into a full-file scan key.
    # Its actual dependencies, flags and search order are checked below.
    if source.parent == registration_directory:
        return "registration:" + hashlib.sha256(source.read_bytes()).hexdigest()
    return plain_prefix(source)


def unresolved_names(names):
    # Pure lexical filtering of one Clang dependency list. Only cache the
    # spelling, never the selected UE file or whether it still exists.
    return tuple(dict.fromkeys(n for n in names if not Path(n).is_absolute()))


def scan_entries(build, node, work, automatic, write_response, dependency_names, pool=None):
    name = node["id"]
    source = build.path(node["source"])
    registration_directory = getattr(build, "registration_directory", None)
    prefix = scan_identity(source, registration_directory) if automatic else None
    args = scan_args(node, build.path)
    if automatic:
        args.extend(["-H", "-fshow-skipped-includes"])

    def scan(folder):
        response, depfile = folder / f"{name}.rsp", folder / f"{name}.d"
        trace = folder / f"{name}.log"
        depfile.unlink(missing_ok=True)
        write_response(response, args + [
            "-x", "c++", "-M", "-MG", "-MV", "-MT", "UEClingDependencies",
            "-MF", depfile.as_posix(), source.as_posix()])
        outputs = {"dependencies": depfile, "trace": trace}
        if pool is None:
            build.run_worker("--compile-only", response, trace)
            return outputs
        pending = build.submit_dependency_scan(pool, response, trace)

        def finish():
            pending.result()
            return outputs
        return finish

    if not prefix:
        return scan(work)
    # Keep the scan distinct from the OBJ. Function edits can reuse the scan,
    # but new earlier search hits, header edits and changed flags invalidate it.
    roots = [source.parent, *(build.path(p) for k in ("include_dirs", "system_include_dirs")
                              for p in node.get(k, []))]
    key = dict(source=str(source), directory=str(build.directory), prefix=prefix, args=args,
               search={str(r): build.inventory(r) for r in roots},
               compiler=build.snapshot([*build.global_inputs, Path(__file__).resolve()]))

    def checked(files):
        paths = {Path(s) for s in dependency_names(files["dependencies"]) if Path(s).is_absolute()}
        if source not in paths or scan_identity(source, registration_directory) != prefix:
            raise ValueError(f"Unstable discovery input: {source}")
        return files, (paths - {source}).union(build.global_inputs)

    action = "include-scan-" + name
    if pool is None:
        return build.action(action, key, lambda folder: checked(scan(folder)))
    cached, destination, publish = build.prepare_action(action, key)
    if cached is not None:
        return cached
    finish = scan(destination)
    return lambda: publish(*checked(finish()))


def scan_nodes(build, index, nodes, work, automatic, write_response, dependency_names):
    # A -M -MG job writes only its own trace and depfile. No PCM is built at
    # this stage. Keep inventory, USN, diagnostics and cache commits ordered.
    concurrency = min(4, len(nodes), getattr(build, "scan_jobs", 1)) if automatic else 1
    pending = []
    with (ThreadPoolExecutor(max_workers=concurrency) if concurrency > 1 else nullcontext()) as pool:
        for node in nodes:
            if node.get("pch") or (automatic and node.get("header_module_map")):
                raise ValueError(f"Expected a standalone file object: {node['id']}")
            index.add_engine_source(node)
            pending.append(scan_entries(build, node, work, automatic, write_response, dependency_names, pool))
        return [item() if callable(item) else item for item in pending]


def check_ufunction_layout(index, nodes):
    """Check explicit UBT macros against the CoreUObject binary's own build."""
    dll = index.binaries.get("CoreUObject")
    if not dll or dll.parent.name != "Win64" or len(dll.parents) < 3:
        return
    header = import_library_path(dll, "CoreUObject").with_name("Definitions.h")
    if not header.is_file():
        return
    # In UE 5.9, WITH_LIVE_CODING adds SingletonPtr immediately before
    # UFunction::Func. Runtime Live Coding settings do not affect this layout.
    match = re.search(r"^#define[ \t]+WITH_LIVE_CODING[ \t]+([01])\b",
                      header.read_text(encoding="utf-8-sig"), re.M)
    if not match:
        return
    expected = match.group(1)
    for node in nodes:
        actual = None
        args = iter(node.get("arguments", []))
        for arg in args:
            if arg in ("-D", "/D", "-U", "/U"):
                arg += next(args, "")
            flag = re.fullmatch(r"[-/]([DU])WITH_LIVE_CODING(?:=([01]))?", arg)
            if flag:
                actual = "0" if flag.group(1) == "U" else flag.group(2) or "1"
        if actual is not None and actual != expected:
            raise ValueError(f"UFunction layout mismatch for {node['id']}: WITH_LIVE_CODING={actual}, "
                             f"CoreUObject requires {expected} ({header}). Rebuild the Editor target "
                             "with matching UBT settings. Live Coding can stay disabled at runtime.")


def resolve_modules(build, plan, write_response, dependency_names):
    config = plan["win64_ue_modules"]
    if not isinstance(config, dict) or not all(isinstance(config.get(k), str) for k in ("ubt", "uht")):
        raise ValueError("win64_ue_modules requires ubt and uht manifest paths")
    automatic = config.get("header_modules", False)
    if not isinstance(automatic, bool):
        raise ValueError("win64_ue_modules.header_modules must be a boolean")
    if plan.get("pch_layers") or plan.get("win64_clone"):
        raise ValueError("Automatic UE modules currently require standalone file objects")
    index = target_index(build, config)
    # ModuleIndex has validated the Win64 Development export and matching
    # Editor manifest. Keep the complete compiler/search identity as well.
    build.pcm_target = "Win64_Editor"
    check_ufunction_layout(index, plan["objects"])
    textual_win32 = not automatic and uses_win32_imports(index.target, build)
    summary = {}
    libraries = {}
    work = build.cache / "module-discovery"
    work.mkdir(exist_ok=True)
    start = time.perf_counter()
    scans = scan_nodes(build, index, plan["objects"], work, automatic, write_response, dependency_names)
    if automatic and hasattr(build, "scan_jobs"):
        build.report(f"include scans jobs={min(len(scans), build.scan_jobs)} "
                     f"scan_wall_ms={(time.perf_counter()-start)*1000:.3f}")
    for node, scan in zip(plan["objects"], scans):
        key = node["id"]
        # -MG keeps missing includes as written, including those in local headers.
        # Source and search paths above are absolute. A relative name here is
        # unresolved even when an unrelated file exists in the worker's cwd.
        if automatic:
            items, missing = index.scan_report(build, scan, dependency_names)
        else:
            items, missing = [], unresolved_names(dependency_names(scan["dependencies"]))
        search = getattr(build, "native_search", None)
        items.extend(search.owner(index, n) if search else index.owner(n) for n in missing)
        items = list({Path(item["header"]): item for item in items}.values())
        selected = list(dict.fromkeys(item["module"] for item in items))
        index.expand(node, selected, native_search=search, cache=build.cache)
        if textual_win32 and Path(index.modules["Core"]["Directory"]) / "Public" in {
                build.path(p) for p in node.get("include_dirs", [])}:
            node.setdefault("arguments", []).extend(["-include", MSVC_WINDOWS.as_posix()])
        for name in selected:
            if name not in libraries:
                libraries[name] = index.library(name)
        summary[key] = dict(matches=items, modules=selected, libraries=[libraries[name] for name in selected])
        for item in items:
            build.report(f"UE include {item['include']} -> {item['module']} ({key})")
    for link in plan.get("links", []):
        libs = link.setdefault("libraries", [])
        seen = {build.path(lib) for lib in libs}
        for key in link["objects"]:
            for lib in summary[key]["libraries"]:
                if Path(lib) not in seen:
                    seen.add(Path(lib))
                    libs.append(lib)
    return summary, index


def native_probe_headers(record, owner=None, registration_headers=()):
    # An implementation can start referring to its script class after its
    # first build. Use the declaration TU's UObject prelude for consumers
    # already using CoreUObject, so this edit doesn't reshuffle an otherwise
    # identical native map. Never sort arbitrary UE headers, add a dependency
    # to a plain TU or change the order of the actual script's includes.
    headers = []
    if owner and "CoreUObject" in record["modules"]:
        base = {"UObject/Object.h", "UObject/UObjectGlobals.h",
                "UObject/ObjectMacros.h", "UObject/ReflectedTypeAccessors.h", "UObject/ScriptMacros.h"}
        headers.extend(Path(item["header"]) for item in owner["matches"]
                       if item["module"] == "CoreUObject" and item["include"] in base)
        if registration_headers and "Core" in record["modules"]:
            # These headers are already part of the reflection map. Trace
            # their dependencies in the same order even with just one script
            # header, before registration grows its own dependency scan.
            headers.extend(Path(item["header"]) for item in owner["matches"]
                           if item["module"] == "Core" and item["include"] == "CoreTypes.h")
            headers.extend(registration_headers)
    headers.extend(Path(item["header"]) for item in record["matches"])
    return list(dict.fromkeys(headers))


def prepare_header_modules(build, plan, index, summary, write_response, read_dependencies, *, reflection_owner=None):
    """Cache a native-only probe independently of script bodies and paths."""
    config = plan["win64_ue_modules"]
    header_sizes = config.get("header_sizes", build.use_header_sizes)
    if not isinstance(header_sizes, bool):
        raise ValueError("win64_ue_modules.header_sizes must be a boolean")
    tools = [Path(__file__).resolve(), Path(__file__).with_name("GenerateHeaderModules.py").resolve()]
    win32_imports = uses_win32_imports(index.target, build)
    if win32_imports:
        tools.append(MSVC_WINDOWS)
        windows_header = Path(index.modules["Core"]["Directory"]) / "Public/Microsoft/MinimalWindowsApi.h"
    inputs = [*build.global_inputs, *tools, build.path(config["ubt"]), build.path(config["uht"])]
    generated_root = getattr(build, "script_header_root", None)
    registration_headers = []
    if generated_root and reflection_owner and "CoreUObject" in index.modules:
        public = Path(index.modules["CoreUObject"]["Directory"]) / "Public" / "UObject"
        for name in ("GarbageCollection.h", "Reload.h", "GeneratedCppIncludes.h"):
            if (public / name).is_file():
                registration_headers.append(public / name)
    for node in plan["objects"]:
        record = summary[node["id"]]
        headers = native_probe_headers(record, summary.get(reflection_owner), registration_headers)
        if not headers:
            continue
        def probe(folder):
            source = folder / "entries.cpp"
            source.write_text("".join(f'#include "{h.as_posix()}"\n' for h in headers), encoding="utf-8")
            depfile, trace, rsp = folder / "entries.d", folder / "includes.log", folder / "entries.rsp"
            write_response(rsp, args + ["-x", "c++", "-M", "-MG", "-MV", "-H", "-fshow-skipped-includes",
                                        "-MT", "UEClingDependencies", "-MF", depfile.as_posix(), source.as_posix()])
            build.run_worker("--compile-only", rsp, trace)
            missing = []
            dependencies = read_dependencies(depfile, build.directory, build.regular_files, missing=missing)
            if not set(headers) <= dependencies or not trace.stat().st_size:
                raise ValueError(f"Incomplete native include trace: {trace}")
            if missing:
                # Cache spellings only. Ownership can change outside the
                # current search paths, including a newly ambiguous include.
                unresolved = folder / "missing.json"
                unresolved.write_text(json.dumps(list(dict.fromkeys(missing))), encoding="utf-8")
                return {"missing": unresolved, "depfile": depfile}, dependencies
            modules = index.pcm_candidates(trace)
            # A deep transitive Core include may be outside the normal
            # two-level module promotion window. Keep the ABI in one PCM.
            if win32_imports and windows_header in dependencies and "Core" not in modules:
                modules.insert(0, "Core")
            mapping, owners = generate(index.target, modules, [trace], transitive=True,
                                       win32_imports=win32_imports, automatic=True, header_sizes=header_sizes)
            # Extra reflection and compatibility headers may not occur in the
            # sampled trace. Recreate the map if any of its header inputs change.
            dependencies.update(Path(path) for entries in owners["entries"].values() for path in entries)
            if generated_root:
                # A native probe that read a script-generated file needs the
                # original include namespace, even for a positive __has_include.
                owners["script_headers_read"] = any(path.is_relative_to(generated_root) for path in dependencies)
            output = build.publish_generated_map(folder, mapping)
            report = folder / "module.owners.json"
            report.write_text(json.dumps(owners, indent=2) + "\n", encoding="utf-8")
            return {"map": output, "owners": report}, dependencies

        # Some public UE headers include other public headers outside their
        # module's public dependency list. Expand only unambiguous owners
        # reached by the preprocessor. Do not import private search paths or
        # turn implementation details into direct script link dependencies.
        expanded = set(record["modules"])
        while True:
            args = scan_args(node, build.path)
            roots = [build.path(p) for k in ("include_dirs", "system_include_dirs") for p in node.get(k, [])]
            key = dict(headers=list(map(str, headers)), header_sizes=header_sizes,
                       args=args, directory=str(build.directory),
                       inputs=build.snapshot(inputs), search={str(r): build.inventory(r) for r in roots})
            identity = hashlib.sha256(json.dumps(key, sort_keys=True).encode()).hexdigest()[:24]
            result = build.action("native-map-" + identity, key, probe)
            if "missing" not in result:
                break
            missing = json.loads(result["missing"].read_text(encoding="utf-8"))
            search = getattr(build, "native_search", None)
            @lru_cache(maxsize=1)
            def observed_inputs():
                return read_dependencies(result["depfile"], build.directory, build.regular_files, missing=[])

            extra = []
            for spelling in missing:
                try:
                    item = search.owner(index, spelling) if search else index.owner(spelling)
                    name = item["module"]
                except MissingPublicHeader:
                    name = index.nested_system_module(spelling, expanded, observed_inputs)
                    if name is None:
                        raise
                if name not in expanded and name not in extra:
                    extra.append(name)
            if not extra:
                raise ValueError("Unresolved nested UE includes: " + ", ".join(missing))
            index.expand(node, extra, native_search=search, cache=build.cache)
            expanded.update(extra)
            record.setdefault("header_dependencies", []).extend(extra)
            build.report(f"UE header dependencies ({node['id']}): " + ", ".join(extra))
        owners = json.loads(result["owners"].read_text(encoding="utf-8"))
        if owners.get("textual_modules"):
            record["textual_modules"] = owners["textual_modules"]
            for name, reason in owners["textual_modules"].items():
                build.report(f"UE headers ({node['id']}): {name} kept textual for {reason}")
        record["pcm_candidates"] = list(owners["entries"])
        if record["pcm_candidates"]:
            node["header_module_map"] = record["header_module_map"] = str(result["map"])
            build.generated_map_declarations[str(result["map"])] = owners["declarations_sha256"]
            if generated_root:
                module_map = build.path(result["map"])
                # A shared map is eligible only if every probe agrees.
                if owners.get("script_headers_read") is False:
                    build.native_module_sets.setdefault(module_map, tuple("UE" + name for name in owners["entries"]))
                else:
                    build.native_module_sets[module_map] = ()
            record["header_sizes"] = owners["header_sizes"]
            record["pcm_target"] = build.pcm_target
            if "Core" in record["pcm_candidates"]:
                record["windows_api"] = "win32" if win32_imports else "core"
