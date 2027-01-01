"""Opt-in module discovery for standalone Win64 file builds with UBT JsonExport."""
import hashlib
import json
import os
import re
import time
from collections import OrderedDict
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
from functools import lru_cache
from pathlib import Path

import DiscoveryProof
from EditorTargetPaths import localize, read_manifest
from GenerateHeaderModules import (MSVC_WINDOWS, PROPERTY_HEADERS, generate, import_library_path,
                                   parse_includes, property_preambles, public_dependencies, textual_reason,
                                   trace_includes, uses_win32_imports, windows_preamble)


class MissingPublicHeader(ValueError):
    """A valid relative spelling without a C++ public header match."""


_PARALLEL_ROOTS = 256


def _existing_headers(roots, path):
    return [(root, header) for root in roots if (header := root / path).is_file()]


def _public_files(roots, path, reader):
    if reader is not None:
        roots = tuple(roots)
        if len(roots) >= _PARALLEL_ROOTS:
            # Check both halves even when the first contains a match. Process
            # results on the caller in root order, including any exceptions.
            middle = len(roots) // 2
            try:
                second = reader.submit(_existing_headers, roots[middle:], path)
            except RuntimeError:
                pass  # The extra thread is optional. Use the caller below.
            else:
                yield from _existing_headers(roots[:middle], path)
                yield from second.result()
                return
    for root in roots:
        header = root / path
        if header.is_file():
            yield root, header


def _module_owners(index, missing, search, slots):
    if not search:
        return [index.owner(name) for name in missing]
    if slots <= 1 or len(index.roots) < _PARALLEL_ROOTS:
        return [search.owner(index, name) for name in missing]
    # scan_nodes has joined every compiler. The search owns all journal
    # updates. Its helper can only read paths and is lazy on a journal hit.
    with ThreadPoolExecutor(max_workers=1) as reader:
        return [search.owner(index, name, reader=reader) for name in missing]


class ModuleIndex:
    def __init__(self, target, manifest):
        if target["Platform"] != "Win64" or target["Configuration"] != "Development":
            raise ValueError("Automatic UE modules require a Win64 Development export")
        if target["Name"] != manifest["TargetName"] or not target["Name"].endswith("Editor"):
            raise ValueError("Expected UBT and UHT exports for the same Editor target")
        self.target = target
        self.manifest = manifest
        self.modules = target["Modules"]
        self.scan_reports = OrderedDict()
        # A public include root can recur in every TU. Cache only lexical
        # Path parsing, never the directory check or its resolution.
        self._include_path = lru_cache(maxsize=4096)(Path)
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
        self.root_volumes = {}
        for root in self.roots:
            self.root_volumes.setdefault(root.drive, []).append(root)
        self.binaries = {}
        for binary in target["Binaries"]:
            if binary["Type"] == "DynamicLinkLibrary":
                for name in binary["Modules"]:
                    self.binaries[name] = Path(binary["File"])

    def owner(self, spelling, *, checked=(), match=None, reader=None):
        """Never choose between two public headers by incidental JSON order."""
        path = Path(spelling)
        if path.anchor or ".." in path.parts:
            raise ValueError(f"Unresolved non-module include: {spelling}")
        hits = {}
        if match:
            hits[match["module"], Path(match["header"])] = match["uht"]
        # A cached hit (or miss) covers only the drives whose complete
        # interval was validated. Search *all* remaining roots for conflicts.
        roots = self.roots if not checked else (
            root for drive, paths in self.root_volumes.items() if drive not in checked for root in paths)
        for root, file in _public_files(roots, path, reader):
            names = self.roots[root]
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

    def library(self, name, *, search=None):
        dll = self.binaries.get(name)
        if not dll or not dll.is_file() or dll.suffix.lower() != ".dll":
            raise ValueError(f"No Win64 module DLL for {name}: {dll}")
        lib = import_library_path(dll, name, search=search)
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
        # Only share a complete ordered suffix within this request. Public
        # macros are filtered separately for each TU so a local -U or -D wins.
        names = tuple(names)
        start = tuple(node.get("include_dirs", ())), tuple(node.get("system_include_dirs", ()))
        identity = self, cache, names, start
        expansion = native_search.expansions.get(identity) if native_search else None
        if expansion is None:
            dirs, definitions, guarded = self._expand_public(names, start, native_search, cache)
            if guarded:
                native_search.expansions[identity] = dirs, definitions
        else:
            dirs, definitions = expansion
            native_search.expansion_hits += 1
            native_search.expansion_roots += sum(map(len, dirs.values()))
        for key, values in dirs.items():
            node.setdefault(key, []).extend(values)
        for macro, flag in definitions:
            if macro not in defined:
                args.append(flag)
                defined.add(macro)

    def _expand_public(self, names, start, search, cache):
        paths = {self._include_path(p) for group in start for p in group}
        dirs, definitions = {}, []
        guarded = bool(search)
        for name in self.compile_modules(names):
            module = self.modules[name]
            roots = list(module["PublicIncludePaths"])
            if self.generated.get(name):
                roots.append(self.generated[name])
            for key, values in (("include_dirs", roots),
                                ("system_include_dirs", module.get("PublicSystemIncludePaths", []))):
                for value in values:
                    path = self._include_path(value)
                    if path in paths:
                        continue
                    # Only skip is_dir() for a canonical root whose directory
                    # and ancestors are covered by this build's journal delta.
                    if not (search and search.resolved_directory(path, cache)):
                        # Even a *missing* untracked directory can appear
                        # before the next TU. Keep probing those roots.
                        guarded = False
                        if not path.is_dir():
                            continue
                    paths.add(path)
                    dirs.setdefault(key, []).append(value)
            defs = list(module["PublicDefinitions"])
            if module["Type"] == "CPlusPlus":
                defs.extend(name.upper() + end + "=DLLIMPORT" for end in ("_API", "_NON_ATTRIBUTED_API"))
            for definition in defs:
                definitions.append((definition.split("=", 1)[0], "-D" + definition))
        return dirs, definitions, guarded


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
def load_index(ubt, uht, move=None):
    # The file server can reuse the parsed index only for identical exports.
    target = json.loads(ubt)
    if not move:
        return ModuleIndex(target, read_manifest(uht))
    manifest = json.loads(uht)
    localize(target, manifest, move)
    return ModuleIndex(target, manifest)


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

    if move := config.get("engine_move"):
        return load_index(read("ubt"), read("uht"), tuple(move))
    return load_index(read("ubt"), read("uht"))


_PREFIX_TOKEN = re.compile(
    rb'(?P<header>#[ \t]*include[ \t]*(?:"[\w./-]+"|<[\w./-]+>)[ \t]*(?://[^\r\n]*)?\r?\n)'
    rb'|[ \t\r\n]+|//[^\r\n]*|/\*.*?\*/', re.S)


_LOCAL_SWITCH = re.compile(
    rb'#[ \t]*(?:define[ \t]+(?P<define>[A-Za-z_]\w*)(?:[ \t]+[0-9]+)?'
    rb'|undef[ \t]+(?P<undef>[A-Za-z_]\w*))[ \t]*(?://[^\r\n]*)?\r?\n')


_DEFINED_TERM = rb'!?[ \t]*defined[ \t]*\([ \t]*[A-Za-z_]\w*[ \t]*\)'
_BODY_GUARD = re.compile(
    rb'[ \t]*#[ \t]*(?:(if|elif)[ \t]+(?:!?[ \t]*[A-Za-z_]\w*|'
    + _DEFINED_TERM + rb'(?:[ \t]*(?:&&|\|\|)[ \t]*' + _DEFINED_TERM + rb')*)'
    rb'|(ifdef|ifndef)[ \t]+[A-Za-z_]\w*|(else|endif))[ \t]*(?://[^#\r\n]*)?')
_GUARDED_ERROR = re.compile(rb'[ \t]*#[ \t]*error[ \t]+[A-Za-z_][\w \t]*')


def code_guards_only(body):
    """Accept balanced simple guards. Their inputs still belong in the key."""
    if b"#" not in body:
        return True
    # Never interpret macro values. Only balanced guards over ordinary
    # identifiers and defined(NAME) tests are eligible. The whole region,
    # including inactive #error messages, stays in the exact prefix.
    # The caller already rejects splices, digraphs and trigraphs.
    seen_else = []
    for line in body.splitlines():
        if b"#" not in line:
            continue
        if seen_else and _GUARDED_ERROR.fullmatch(line):
            # An active #error fails the scan and can never publish.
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


def discovery_end(data, end):
    """Keep *all bytes* preceding the last possible dependency decision."""
    body = data[end:]
    if b"#" in body:
        # Even '#if CHECK' can expand to __has_include. Earlier ordinary
        # code can consume __COUNTER__ and change a subsequent test. Never
        # hash just the list of directives or just the include spellings.
        guards = code_guards_only(body)
        offset = end
        for line in body.splitlines(keepends=True):
            offset += len(line)
            if b"#" not in line:
                continue
            if not guards:
                # Also allow interleaved literal includes, e.g. a <new>
                # after a function. Reject mixed or computed directives.
                match = _PREFIX_TOKEN.fullmatch(line.lstrip(b" \t"))
                if not match or match.lastgroup != "header":
                    return None
            end = offset
    # Imports and pragmas can run without '#'. Also leave leading C++20
    # module declarations to Clang. "module" alone is a contextual keyword.
    if re.search(rb"\b(?:import|_Pragma|__pragma)\b|^[ \t]*(?:export[ \t]+)?module\b", data[end:], re.M):
        return None
    return end


def plain_prefix(source):
    """Conservative cache eligibility only. Clang still resolves every include."""
    return _discovery_input(source.read_bytes(), allow_whole_file=False)


def _discovery_input(contents, *, allow_whole_file):
    data = contents.removeprefix(b"\xef\xbb\xbf")
    # Ordinary string escapes (e.g. JSON text) don't splice physical lines.
    # Reject splices even in comments, digraphs and possible trigraphs.
    if re.search(rb'%:|\?\?|\\[ \t\v\f]*(?:[\r\n]|\Z)', data):
        return None
    if allow_whole_file and b"#" not in data:
        # These TUs used to launch Clang on every unrelated edit. Key on the
        # entire source, never assume that the absence of '#' means no inputs.
        if discovery_end(data, 0) is not None:
            return "source:" + hashlib.sha256(contents).hexdigest()
        return None
    # Local switches are part of the exact key. Never substitute a projected
    # list of include names for the original bytes or inspect header bodies here.
    pos = end = 0
    active = {}
    headers = 0
    while True:
        if match := _PREFIX_TOKEN.match(data, pos):
            pos = match.end()
            if match.lastgroup == "header":
                headers += 1
                end = pos
        elif switch := _LOCAL_SWITCH.match(data, pos):
            pos = switch.end()
            if name := switch["define"]:
                if name in active:
                    return None
                active[name] = headers
            else:
                previous = active.pop(switch["undef"], None)
                if previous is None or previous == headers:
                    return None
                end = pos
        else:
            break
    if end and not active and (end := discovery_end(data, end)):
        try:
            return data[:end].decode("utf-8")
        except UnicodeDecodeError:
            return None


def scan_identity(source, registration_directory, *, content=None):
    # Generated UHT code has interleaved directives. Only the driver's
    # immutable registration output can opt into a full-file scan key.
    # Its actual dependencies, flags and search order are checked below.
    if content is None:
        content = source.read_bytes()
    if source.parent == registration_directory:
        return "registration:" + hashlib.sha256(content).hexdigest()
    return _discovery_input(DiscoveryProof.discovery_bytes(source, content), allow_whole_file=True)


def guarded_source_key(content):
    """Only for a resident Clang scan with closed file-query evidence.

    Editor-only CPPs often put their includes inside #if WITH_EDITOR.
    Do not try to predict which branches run or reuse an edited body. The
    complete input, including inactive code, is part of this separate key.
    """
    if (not content or b"#" not in content or
            re.search(rb'%:|\?\?|\\[ \t\v\f]*(?:[\r\n]|\Z)|##|__has_|__DATE__|__TIME|'
                      rb'\b(?:import|module|_Pragma|__pragma|include_alias)\b', content)):
        return None
    guarded = header = False
    for line in content.removeprefix(b"\xef\xbb\xbf").splitlines(keepends=True):
        if b"#" not in line:
            continue
        line = line.lstrip(b" \t")
        match = _PREFIX_TOKEN.fullmatch(line)
        if match and match.lastgroup == "header":
            if b".." in line or re.search(rb'["<]/', line):
                return None
            header = True
        elif re.fullmatch(rb"#[ \t]*(?:if|ifdef|ifndef|elif)\s+[^#\r\n]+[\r\n]*", line):
            guarded = True
        elif not re.fullmatch(rb"#[ \t]*(?:else|endif|define|undef)\b[^#\r\n]*[\r\n]*", line):
            return None
    if guarded and header:
        return "source:closed-guards:" + hashlib.sha256(content).hexdigest()


def has_untracked_search(node, *, quote_roots=()):
    from BuildIncremental import untracked_file_arguments
    return untracked_file_arguments(node.get("arguments", ()), quote_roots=quote_roots)


def tracked_queries(path, digest, observed_native):
    # A stable SDK may define a macro expanded for the first time on the
    # next edit. Only the Clang witness permits the relaxed SDK rule here.
    from BuildIncremental import lookup_supported
    return lookup_supported(str(path), digest, observed_native, False, discovery=True)


def unresolved_names(names):
    # Pure lexical filtering of one Clang dependency list. Only cache the
    # spelling, never the selected UE file or whether it still exists.
    return tuple(dict.fromkeys(n for n in names if not Path(n).is_absolute()))


def scan_entries(build, node, work, automatic, write_response, dependency_names, pool=None):
    name = node["id"]
    source = build.path(node["source"])
    registration_directory = getattr(build, "registration_directory", None)
    quotes = build.script_quote_roots(node.get("arguments", ())) if getattr(build, "script_header_root", None) else []
    structured = automatic and not has_untracked_search(node, quote_roots=quotes)
    content = source.read_bytes() if structured else None
    prefix = scan_identity(source, registration_directory, content=content) if structured else None
    guarded = False
    if (structured and not prefix and pool is not None and getattr(build, "scan_pool", None) is not None
            and source.suffix.lower() == ".cpp" and not source.name.endswith(".generated.cpp")):
        prefix = guarded_source_key(content)
        guarded = prefix is not None
    proof = {}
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
        if getattr(build, "scan_pool", None) is not None:
            pending = build.submit_dependency_scan(pool, response, trace, proof=proof if prefix else None,
                                                   one_shot=not structured)
        else:
            pending = build.submit_dependency_scan(pool, response, trace)

        def finish():
            message = pending.result()
            if message:
                build.report(message)
            return outputs
        return finish

    if not prefix:
        return scan(work)
    # Keep the scan distinct from the OBJ. Function edits can reuse the scan,
    # but new earlier search hits, header edits and changed flags invalidate it.
    roots = [source.parent, *quotes, *(build.path(p) for k in ("include_dirs", "system_include_dirs")
                              for p in node.get(k, []))]
    if source.parent == registration_directory:
        roots.extend(getattr(build, "registration_header_roots", ()))
    compiler = [*build.global_inputs, Path(__file__).resolve(), Path(DiscoveryProof.__file__).resolve(),
                Path(__file__).with_name("BuildIncremental.py").resolve()]
    if getattr(build, "scan_pool", None) is not None:
        compiler.extend((build.scan_executable, Path(__file__).with_name("ScanService.py").resolve()))
    lookup = DiscoveryProof.lookup_prefix(prefix) if getattr(build, "scan_pool", None) is not None else prefix
    key = dict(source=str(source), directory=str(build.directory), prefix=lookup, args=args,
               search={str(r): build.inventory(r) for r in roots}, native=sorted(build.header_prefixes),
               compiler=build.snapshot(compiler))

    action = "include-scan-" + name
    discovery = getattr(getattr(build, "early_clones", None), "discovery", None)
    if discovery and not guarded:
        proposed = discovery.propose(build, name, source, content, key)
        if proposed:
            return proposed

    def accept(paths):
        # Only these keys already cover the entire source. All other hits
        # need an exact digest or evidence for the specific body edit.
        if prefix.startswith(("source:", "registration:")):
            return True
        return DiscoveryProof.accept_witness(paths, source)

    cached, destination, publish = build.prepare_action(action, key, accept_outputs=accept)
    if cached is not None:
        if discovery and discovery.verify and name in discovery.proposals:
            # Compare against newly observed -M/-H output even if reverting
            # the header would also satisfy a previous disk cache entry.
            return scan(work)
        if pool is not None and build.environment.get("UECLING_DEPENDENCY_SCAN") == "verify":
            # Verify hot .d hits as well as cold session results. The job's
            # workspace is distinct from the immutable action directory.
            fresh = scan(work)

            def verify():
                observed = fresh()
                if all(cached[k].read_bytes() == observed[k].read_bytes() for k in ("dependencies", "trace")):
                    build.report(f"verified {action}")
                    return cached
                # We hold the cache lock. Drop only the bad lookup record.
                (build.cache / action / "current.json").unlink(missing_ok=True)
                build.report(f"mismatch {action}, using full scan")
                return observed

            return verify
        return cached

    def checked(files):
        names = {Path(s) for s in dependency_names(files["dependencies"])}
        paths = {p for p in names if p.is_absolute()}
        # Do not describe a different edit with tokens from an in-flight scan.
        if source not in paths or source.read_bytes() != content:
            raise ValueError(f"Unstable discovery input: {source}")
        # An existing or missing ../path can select a file outside every
        # enumerated directory. Keep the result for this build only.
        prefixes = tuple(str(r) + os.sep for r in roots)
        observed = proof.get("closed") is True
        if (((guarded or proof or lookup != prefix) and not observed) or any(".." in p.parts for p in names)
                or any(not str(p).startswith(prefixes) for p in paths)
                or any(not tracked_queries(p, build.file_hash(p), observed and str(p).startswith(build.header_prefixes))
                       for p in paths)):
            build.report(f"uncached {action}: untracked lookup")
            return files
        if not prefix.startswith(("source:", "registration:")):
            files["witness"] = destination / f"{name}.witness.json"
            DiscoveryProof.write_witness(files["witness"], source, prefix, proof if observed else None,
                                         content=content)
        return publish(files, (paths - {source}).union(build.global_inputs))

    result = scan(destination)
    return (lambda: checked(result())) if pool is not None else checked(result)


def submission_priority(build, node):
    """Advisory only. All actions still check their actual inputs."""
    changed = getattr(build, "changed_script_stems", None)
    if not changed:
        return 0
    source = Path(node["source"])
    generated = source.parent == getattr(build, "registration_directory", None)
    if generated and node["id"] == "registration":
        # In a split package the changing code lives in the per-header TU.
        # Let those misses start before walking the stable package inputs.
        return 3 if getattr(build, "registration_parts", None) else 0
    if source.stem.casefold().removesuffix(".generated") in changed:
        return 1 if generated else 2
    return 3


def scan_nodes(build, index, nodes, work, automatic, write_response, dependency_names):
    # A -M -MG job writes only its own trace and depfile. No PCM is built at
    # this stage. Keep inventory, USN, diagnostics and cache commits ordered.
    early = getattr(build, "early_clones", None)
    discovery = getattr(early, "discovery", None) if automatic else None
    if discovery:
        discovery.start(build, index, nodes)
    if automatic and early is not None:
        early.start_body(build, nodes)
    concurrency = min(4, len(nodes), getattr(build, "scan_jobs", 1)) if automatic else 1
    pending = [None] * len(nodes)
    asynchronous = concurrency > 1 or (automatic and getattr(build, "scan_pool", None) is not None)
    for node in nodes:
        if node.get("pch") or (automatic and node.get("header_module_map")):
            raise ValueError(f"Expected a standalone file object: {node['id']}")
        index.add_engine_source(node)
    order = range(len(nodes))
    changed = getattr(build, "changed_script_stems", None)
    if asynchronous and changed:
        # Launch the expensive registration and plausible misses before
        # checking sibling hits. Keep publication and link order unchanged.
        order = sorted(order, key=lambda i: submission_priority(build, nodes[i]))
    with (ThreadPoolExecutor(max_workers=concurrency) if asynchronous else nullcontext()) as pool:
        for i in order:
            pending[i] = scan_entries(build, nodes[i], work, automatic, write_response, dependency_names, pool)
        if automatic and asynchronous and early is not None and not (discovery and (early.pending or early.deferred)):
            early.start(build, [nodes[i] for i in order if callable(pending[i])])
        results = [item() if callable(item) else item for item in pending]
    if discovery:
        discovery.scans = {node["id"]: result for node, result in zip(nodes, results)}
    if automatic and getattr(build, "scan_pool", None) is not None:
        build.scan_pool.advance(build)
    return results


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
        if missing:
            slots = getattr(build, "scan_jobs", 1) if automatic else 1
            items.extend(_module_owners(index, missing, search, slots))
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
        # For generated UHT probes, GeneratedCppIncludes already imports
        # Object.h. Give this one shared entry a fixed position even when the
        # registration owner switches from a generated library to a UCLASS.
        # Do not sort the trace, the user's includes, or arbitrary map headers.
        if "Core" in record["modules"]:
            headers.extend(path for path in registration_headers if path.name == "Object.h")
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
    property_enabled = config.get("property_editor_submodules", True)
    if not isinstance(property_enabled, bool):
        raise ValueError("win64_ue_modules.property_editor_submodules must be a boolean")
    tools = [Path(__file__).resolve(), Path(__file__).with_name("GenerateHeaderModules.py").resolve()]
    graph_scope = getattr(build, "editor_graph_scope", None)
    if graph_scope:
        from AnalyzeHeaderModules import editor_bundle
        tools.extend(Path(__file__).with_name(f).resolve()
                     for f in ("AnalyzeHeaderModules.py", "HeaderModuleGraph.py"))
    managed = getattr(build, "scan_pool", None) is not None
    if managed:
        tools.extend((build.scan_executable, Path(__file__).with_name("ScanService.py").resolve()))
    win32_imports = uses_win32_imports(index.target, build)
    preamble = windows_preamble(build.directory) if win32_imports else MSVC_WINDOWS
    if win32_imports:
        tools.append(preamble)
        windows_header = Path(index.modules["Core"]["Directory"]) / "Public/Microsoft/MinimalWindowsApi.h"
    inputs = [*build.global_inputs, *tools, build.path(config["ubt"]), build.path(config["uht"])]
    generated_root = getattr(build, "script_header_root", None)
    registration_headers = []
    if generated_root and reflection_owner and "CoreUObject" in index.modules:
        public = Path(index.modules["CoreUObject"]["Directory"]) / "Public" / "UObject"
        for name in ("GarbageCollection.h", "Reload.h", "GeneratedCppIncludes.h"):
            if (public / name).is_file():
                registration_headers.append(public / name)
        if (public / "GeneratedCppIncludes.h") in registration_headers and (public / "Object.h").is_file():
            registration_headers.insert(0, public / "Object.h")

    # Only launch independent clang invocations concurrently. Join equivalent
    # probes (including a second pass after a missing header) before publishing.
    # All reads and writes of the action cache remain on the build thread.
    pending = {}

    def request(node, headers):
        args = scan_args(node, build.path)
        quotes = build.script_quote_roots(node.get("arguments", ())) if generated_root else []
        roots = [*quotes, *(build.path(p) for k in ("include_dirs", "system_include_dirs") for p in node.get(k, []))]
        # Generated compatibility wrappers are selected by absolute path.
        # Track their sibling names without appending a new -I search path.
        if win32_imports:
            roots.append(preamble.parent)
        property_headers = {}
        if property_enabled and {"BaseToolkit.h", *PROPERTY_HEADERS.values()} <= {h.name for h in headers}:
            property_headers = property_preambles(build.directory)
            roots.extend(path.parent for path in property_headers.values())
        key = dict(headers=list(map(str, headers)), header_sizes=header_sizes,
                   args=args, directory=str(build.directory),
                   inputs=build.snapshot([*inputs, *property_headers.values()]),
                   search={str(r): build.inventory(r) for r in dict.fromkeys(roots)})
        if graph_scope:
            key["editor_graph_scope"] = graph_scope
        untracked = has_untracked_search(node, quote_roots=quotes)
        if untracked:
            key["untracked_search"] = True
        identity = hashlib.sha256(json.dumps(key, sort_keys=True).encode()).hexdigest()
        if identity in pending:
            return pending[identity]
        cached, folder, publish = build.prepare_action("native-map-" + identity[:24], key)
        if cached is not None:
            # A package and its individual registrations can have the same
            # probe. Validate a hot action once, just as we join a cold probe.
            pending[identity] = lambda: cached
            return pending[identity]

        source = folder / "entries.cpp"
        source.write_text("".join(f'#include "{h.as_posix()}"\n' for h in headers), encoding="utf-8")
        depfile, trace, rsp = folder / "entries.d", folder / "includes.log", folder / "entries.rsp"
        write_response(rsp, args + ["-x", "c++", "-M", "-MG", "-MV", "-H", "-fshow-skipped-includes",
                                    "-MT", "UEClingDependencies", "-MF", depfile.as_posix(), source.as_posix()])
        if pool is None:
            build.run_worker("--compile-only", rsp, trace)
            task = None
        else:
            task = build.submit_dependency_scan(pool, rsp, trace, one_shot=untracked)

        def collect():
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
            if graph_scope:
                outputs, owners = editor_bundle(index.target, trace, folder, scope=graph_scope,
                                                header_sizes=header_sizes, win32_imports=win32_imports,
                                                preamble=preamble)
            else:
                modules = index.pcm_candidates(trace)
                # A deep transitive Core include may be outside the normal
                # two-level module promotion window. Keep the ABI in one PCM.
                if win32_imports and windows_header in dependencies and "Core" not in modules:
                    modules.insert(0, "Core")
                mapping, owners = generate(index.target, modules, [trace], transitive=True,
                                           win32_imports=win32_imports, automatic=True, header_sizes=header_sizes,
                                           preamble=preamble, property_headers=property_headers)
                outputs = {"map": build.publish_generated_map(folder, mapping)}
            # Extra reflection and compatibility headers may not occur in the
            # sampled trace. Recreate the map if any of its header inputs change.
            dependencies.update(Path(path) for entries in owners["entries"].values() for path in entries)
            if generated_root:
                # A native probe that read a script-generated file needs the
                # original include namespace, even for a positive __has_include.
                owners["script_headers_read"] = any(path.is_relative_to(root) for path in dependencies
                                                    for root in [generated_root, *quotes])
            report = folder / "module.owners.json"
            report.write_text(json.dumps(owners, indent=2) + "\n", encoding="utf-8")
            return {**outputs, "owners": report}, dependencies

        @lru_cache(maxsize=1)
        def finish():
            if task is not None:
                message = task.result()
                if message:
                    build.report("native map " + message)
            return publish(*collect())

        pending[identity] = finish
        return finish

    def requests():
        # Generated files used to share a single TU. Keep the package map
        # when it covers every probed header and the compiler options agree.
        # Actual .d files, search validation and object keys remain per TU.
        parts = {part["id"] for part in getattr(build, "registration_parts", ())}
        shared = None
        for node in plan["objects"]:
            record = summary[node["id"]]
            headers = native_probe_headers(record, summary.get(reflection_owner), registration_headers)
            if headers:
                if parts and node["id"] == "registration":
                    shared = headers, set(headers), scan_args(node, build.path)
                elif (node["id"] in parts and shared and shared[1].issuperset(headers)
                      and scan_args(node, build.path) == shared[2]):
                    headers = shared[0]
                yield node, record, headers, request(node, headers)

    def resolve(node, record, headers, result):
        # Some public UE headers include other public headers outside their
        # module's public dependency list. Expand only unambiguous owners
        # reached by the preprocessor. Do not import private search paths or
        # turn implementation details into direct script link dependencies.
        expanded = set(record["modules"])
        while "missing" in result:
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
            result = request(node, headers)()
        owners = json.loads(result["owners"].read_text(encoding="utf-8"))
        if owners.get("textual_modules"):
            record["textual_modules"] = owners["textual_modules"]
            for name, reason in owners["textual_modules"].items():
                build.report(f"UE headers ({node['id']}): {name} kept textual for {reason}")
        record["pcm_candidates"] = list(owners["entries"])
        if record["pcm_candidates"]:
            node["header_module_map"] = record["header_module_map"] = str(result["map"])
            build.generated_map_declarations[str(result["map"])] = owners["declarations_sha256"]
            roots = [preamble.parent] if win32_imports and "Core" in owners["entries"] else []
            if graph_scope:
                record["physical_modules"] = owners["physical_modules"]
                # The wrappers only include absolute files. Fingerprint them
                # as inputs without making the action cache a search root.
                node.setdefault("inputs", []).extend(str(path) for k, path in result.items() if k.endswith(".h"))
                build.report(f"Editor PCM graph scope={graph_scope} logical={len(owners['entries'])} "
                             f"physical={len(owners['physical_modules'])} cycles={owners['active']['cycles']}")
            if "PropertyEditor" in owners.get("explicit_submodules", {}):
                sections = owners["explicit_submodules"]["PropertyEditor"]
                roots.extend(Path(paths[0]).parent for paths in sections.values())
                record["explicit_submodules"] = owners["explicit_submodules"]
                build.report(f"UE headers ({node['id']}): explicit PropertyEditor API and Helpers")
            if roots:
                build.module_header_roots[build.path(result["map"])] = tuple(dict.fromkeys(roots))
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

    jobs = min(4, len(plan["objects"]), getattr(build, "scan_jobs", 1)) if managed else 0
    with (ThreadPoolExecutor(max_workers=jobs) if jobs else nullcontext()) as pool:
        # Explicit profiles and serial builds still finish each node immediately.
        probes = list(requests()) if pool else requests()
        for node, record, headers, ready in probes:
            resolve(node, record, headers, ready())
