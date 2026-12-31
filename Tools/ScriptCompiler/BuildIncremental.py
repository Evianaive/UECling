"""Build a plan with the Win64 UEClingScriptCompiler and a private local cache."""

import argparse
from collections import defaultdict, deque
from contextlib import contextmanager, nullcontext
from functools import lru_cache
import hashlib
import json
import msvcrt
import os
from pathlib import Path
from queue import Empty, Queue
import re
import subprocess
import sys
from threading import Thread
import time
import uuid

from ScriptSourceRoot import is_junction


DEP_TARGET = "UEClingDependencies:"
GRAPH_FORMAT = 1
CACHE_FORMAT = 1
NAME_PATTERN = re.compile(r"[a-zA-Z0-9_-]+")
DEP_TOKEN = re.compile(r'\s*(?:"([^"\n]+)"|([^\s"]+))(?=\s|$)')


# With -nostdinc, these options do not add external files to a managed
# compilation. Everything else still goes to Clang, but without a cache hit.
# Checking for -I alone misses --include-directory, --config and other ways
# to add a previously absent header without changing an existing input.
_FILELESS_FLAGS = frozenset({
    "-fms-compatibility", "-fms-extensions", "-fdeclspec", "-fdelayed-template-parsing",
    "-fno-delayed-template-parsing", "-fthreadsafe-statics", "-fno-threadsafe-statics",
    "-fno-lto", "-frtti", "-fno-rtti", "-fexceptions", "-fno-exceptions",
    "-fcxx-exceptions", "-fno-cxx-exceptions", "-fno-inline", "-fno-inline-functions",
    "-g", "-g0", "-g1", "-g2", "-g3", "-gcodeview", "-gmodules", "-gline-tables-only",
    "-fincremental-extensions", "-nostdinc", "-nostdinc++", "-w", "-pedantic", "-pedantic-errors",
})
_FILELESS_VALUE = re.compile(
    r"-(?:std=(?:gnu|c)\+\+[0-9a-z]+|march=[A-Za-z0-9_+.-]+|W[A-Za-z0-9=_-]+|O[0-3sgz]|"
    r"fpack-struct=[0-9]+|fms-runtime-lib=(?:dll|static)(?:_dbg)?|fms-compatibility-version=[0-9.]+)"
)


def untracked_file_arguments(arguments, *, quote_roots=()):
    """An unknown driver option can change both the include graph and the produced code."""
    args = iter(arguments)
    for arg in args:
        if arg in _FILELESS_FLAGS or _FILELESS_VALUE.fullmatch(arg):
            continue
        if arg == "-Xclang" and next(args, None) == "-fincremental-extensions":
            continue
        if arg == "-iquote":
            # Only accept the managed search directory included in the key.
            if Path(next(args, "")) not in quote_roots:
                return True
            continue
        if arg == "-resource-dir":
            # The managed driver has an explicit resource directory but
            # disables automatic builtin/system includes with -nostdinc.
            if not Path(next(args, "")).is_absolute():
                return True
            continue
        if arg.startswith(("-D", "-U")):
            value = arg[2:] or next(args, "")
            if (not value or value.startswith(("@", "-")) or "\n" in value or "\r" in value
                    or "__has_" in value or "include_alias" in value
                    or re.search(r"\.\.[/\\]|##|%:%:|\?\?[=/]|\b(?:import|_Pragma|__pragma)\b", value)):
                return True
            continue
        return True
    return False


_FILE_QUERY = re.compile(rb"__has_(?:include(?:_next)?|embed)\b")
_LOCAL_QUERY = re.compile(rb'[ \t]*\([ \t]*(?:<[\w./-]+>|"[\w./-]+")[ \t]*\)')
_SPLICE = re.compile(rb"\\[ \t\v\f]*(?:\r\n|\n\r|[\r\n])")
_INDIRECT = re.compile(rb"##|%:%:|\?\?[=/]|\b(?:import|_Pragma|__pragma)\b")
# Only a direct absolute or angle include can skip the including file's directory.
_LOCAL_INCLUDE = re.compile(rb'(?:#|%:)\s*(?:include(?:_next)?|import|embed)\b'
                            rb'(?![ \t]*(?:<|"(?:[A-Za-z]:[/\\]|[/\\])))')
# Include spellings and macro definitions may contain spaces. A
# component-by-component whitelist can miss "A B/../../new.h".
_PARENT_PATH = re.compile(rb'(?:#|%:)[^\r\n]*\.\.[/\\]')
_ABSOLUTE_PROBE = re.compile(rb'(?:#|%:)\s*(?:(?:if|elif)\b[^\r\n]*["<](?:[A-Za-z]:)?[/\\]'
                             rb'|define\s+\w+\s+["<](?:[A-Za-z]:[/\\]|/|\\\\))')


@lru_cache(maxsize=16384)
def lookup_supported(name, expected, native, outside, *, discovery=False):
    """Check lookups a .d file cannot record, including optional files absent in a PCM."""
    data = Path(name).read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"Unstable discovery input: {name}")
    if b"\\" in data:
        data = _SPLICE.sub(b"", data)
    # Project headers can synthesize __has_include by token pasting. Even
    # an SDK macro might be invoked with a path outside the inventoried roots.
    if (b"include_alias" in data or b"??/" in data or b"??=" in data
            or b".." in data and _PARENT_PATH.search(data)
            or (b':/' in data or b':\\' in data or b'"/' in data or b'"\\' in data)
            and _ABSOLUTE_PROBE.search(data)
            or not native and (b"##" in data or b"%:%:" in data
                               or discovery and _INDIRECT.search(data))):
        return False
    if outside and _LOCAL_INCLUDE.search(data):
        return False
    if b"__has_" in data:
        for query in _FILE_QUERY.finditer(data):
            arg = _LOCAL_QUERY.match(data, query.end())
            if (not arg or b".." in arg[0] or re.search(rb'["<]/', arg[0])
                    or outside and b'"' in arg[0]):
                return False
    return True


def lookup_proof(identity, native, inputs):
    return hashlib.sha256(canonical_json([2, identity, sorted(native), inputs]).encode()).hexdigest()


@lru_cache(maxsize=64)
def _parse_index(data, identity, native):
    # Memoize only pure computations. The key includes every byte from disk,
    # the complete action identity and the native roots used by lookup_proof.
    record = json.loads(data)
    verified = (isinstance(record, dict) and isinstance(record.get("inputs"), dict)
                and bool(record.get("lookup_proof"))
                and record["lookup_proof"] == lookup_proof(identity, native, record["inputs"]))
    return record, verified


def read_index(path, identity, native):
    try:
        data = path.read_bytes()
        if not 16384 <= len(data) <= 256 * 1024:
            return json.loads(data), False
        record, verified = _parse_index(data, identity, tuple(native))
        if not isinstance(record, dict):
            return record, False
        # Never expose the cached dictionaries to a caller that may upgrade
        # a proof or attach the record to a mutable graph.
        return {k: v.copy() if isinstance(v, dict) else v for k, v in record.items()}, verified
    except (FileNotFoundError, json.JSONDecodeError, UnicodeDecodeError):
        return {}, False


def covered_queries(record, identity, roots, excluded, native):
    """Use only after all file digests and the exact directory inventories match.

    Persist the decision with the action to avoid reading thousands of
    journal-verified headers again when the Editor reopens. A new context,
    missing proof or old record must pass the checks before it can be reused.
    """
    inputs = record["inputs"]
    proof = lookup_proof(identity, native, inputs)
    if record.get("lookup_proof") == proof:
        return True
    prefixes = tuple(os.path.join(str(root), "") for root in roots)
    for name, checksum in inputs.items():
        if name.endswith((".pcm", ".pch")):
            continue
        if name in excluded and name.lower().endswith((".exe", ".dll", ".rsp", ".json", ".uhtmanifest", ".py")):
            continue
        outside = not name.startswith(prefixes)
        if not lookup_supported(name, checksum, not outside and name.startswith(native), outside):
            return False
    record["lookup_proof"] = proof
    return True


@lru_cache(maxsize=16384)
def _input_path(name):
    # Cache only pathlib's immutable parsing work, never file state or bytes.
    return Path(name)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def bind_pcm_paths(dependencies, module_inputs, logical_root, physical_root):
    """Keep the cache's verified PCM names when Clang resolves a junction."""
    if physical_root == logical_root:
        return
    for path in tuple(dependencies):
        if path.suffix != ".pcm" or not path.is_relative_to(physical_root):
            continue
        candidate = logical_root / path.relative_to(physical_root)
        # Only fold the exact file from the validated generation. Leave
        # unrelated external modules and all ordinary source paths untouched.
        if str(candidate) in module_inputs and candidate.samefile(path):
            dependencies.remove(path)
            dependencies.add(candidate)


def observed_module_names(arguments, module_inputs, discovered):
    """Match Clang's .d to the exact, read-only module bindings of this job."""
    if "-fno-implicit-modules" not in arguments:
        return None
    bindings = {}
    for arg in arguments:
        if arg.startswith("-fmodule-file="):
            name, sep, path = arg[len("-fmodule-file="):].partition("=")
            if (not sep or not name or path not in module_inputs or not path.endswith(".pcm")
                    or path in bindings or name in bindings.values()):
                return None
            bindings[path] = name
    # Unbound / external PCMs and a missing witness must not be confused
    # with reading zero PCMs. Never guess a module from the file's basename.
    paths = {str(p) for p in discovered if p.suffix == ".pcm"}
    if bindings and paths.issubset(bindings):
        return sorted(bindings[p] for p in paths)


def canonical_json(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def write_json(path, value, *, compact=False):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=None if compact else 2) + "\n", encoding="utf-8")
    replace_file(temporary, path)


def replace_file(temporary, path):
    # Readers of a cache or profile can briefly deny replacement on Windows.
    # Only retry sharing violations, never other I/O failures.
    for attempt in range(6):
        try:
            temporary.replace(path)
            return
        except PermissionError as error:
            if attempt == 5 or getattr(error, "winerror", None) not in (32, 33):
                raise
            time.sleep(.005 * (attempt + 1))


def clang_argument(value):
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def write_response(path, arguments):
    path.write_text("\n".join(map(clang_argument, arguments)) + "\n", encoding="utf-8")


def write_clone_response(path, arguments):
    # FileCompileCloneWorker uses LLVM's TokenizeWindowsCommandLine.
    # GNU response escaping doubles ordinary backslashes in that parser.
    path.write_text(subprocess.list2cmdline(arguments) + "\n", encoding="utf-8")


def ue_packing_option(text):
    """Translate only UBT's explicit MSVC member packing option for the Clang driver."""
    values = set()
    for line in text.splitlines():
        flag = line.strip().strip('"')
        if flag.startswith(("/Zp", "-Zp")):
            values.add(flag[3:] or "1")  # The bare /Zp switch means /Zp1.
    if len(values) > 1 or not values.issubset({"1", "2", "4", "8", "16"}):
        raise ValueError(f"Invalid or conflicting UBT member packing options: {sorted(values)}")
    return "-fpack-struct=" + values.pop() if values else None


def _storage_option(arg):
    flag = re.fullmatch(r'[-/]([DU])\s*"?(_(?:ENABLE|DISABLE)_EXTENDED_ALIGNED_STORAGE)(?:=(\w+))?"?',
                        arg.strip().strip('"'))
    if flag:
        return f"-{flag[1]}{flag[2]}={flag[3] or '1'}"
    return None


def ue_layout_options(text):
    """Only forward known layout settings. UBT also has module-private /D flags."""
    packing = ue_packing_option(text)
    storage = {flag for line in text.splitlines() if (flag := _storage_option(line)) and flag.startswith("-D")}
    if len(storage) > 1:
        raise ValueError(f"Conflicting UBT aligned storage definitions: {sorted(storage)}")
    return tuple(filter(None, (packing, *storage)))


def configure_ue_layout(build, plan):
    # Also handle profiles generated before packing was part of the arguments.
    # Do not infer an ABI from the machine running the compiler.
    if "win64_ue_modules" not in plan:
        return
    responses = {build.path(p) for p in [*plan.get("inputs", ()), *plan.get("target_inputs", ())]
                 if p.lower().endswith(".shared.rsp")}
    if not responses:
        return
    layouts = {ue_layout_options(path.read_text(encoding="utf-8-sig")) for path in responses}
    if len(layouts) != 1:
        raise ValueError("UBT response files disagree on member packing or aligned storage")
    options = layouts.pop()
    if not options:
        return
    packing = next((v for v in options if v.startswith("-fpack-struct=")), None)
    storage = next((v for v in options if v.startswith("-D")), None)
    for node in [*plan.get("pch_layers", ()), *plan.get("objects", ())]:
        args = node.setdefault("arguments", [])
        pending = list(options)
        flags = iter(args)
        for arg in flags:
            if arg in ("-D", "-U", "/D", "/U"):
                arg += next(flags, "")
            if packing and arg.startswith(("-fpack-struct", "-fno-pack-struct", "-Zp", "/Zp")):
                if arg != packing:
                    raise ValueError(f'Conflicting member packing option for {node["id"]}: {arg}. Expected {packing}')
            elif storage and (definition := _storage_option(arg)):
                if definition != storage:
                    raise ValueError(f'Conflicting aligned storage option for {node["id"]}: {arg}. Expected {storage}')
                arg = definition
            if arg in pending:
                pending.remove(arg)
        args.extend(pending)


def configure_dynamic_crt(plan):
    """Opt in for the entire Win64 release plan, including PCH and generated TUs."""
    if "win64_dynamic_crt" not in plan:
        return
    config = plan["win64_dynamic_crt"]
    vc, ucrt = Path(config["vc_lib_dir"]), Path(config["ucrt_lib_dir"])
    libraries = [vc / name for name in ("msvcprt.lib", "msvcrt.lib", "vcruntime.lib")]
    libraries.append(ucrt / "ucrt.lib")
    for node in [*plan.get("pch_layers", []), *plan.get("objects", [])]:
        args = node.setdefault("arguments", [])
        if any(re.match(r"^(?:-fms-runtime-lib=|[-/]M[TD]d?$|[-/][DU](_DLL|_MT|_DEBUG)(=|$))", a)
               for a in args):
            raise ValueError(f'Conflicting runtime option for {node["id"]}')
        args.append("-fms-runtime-lib=dll")
    for node in plan.get("links", []):
        libs = node.setdefault("libraries", [])
        for lib in libs:
            if re.fullmatch(r"(?:libcp?mt|msvcp?rt|(?:lib)?(?:ucrt|vcruntime))d?\.lib",
                            Path(lib).name, re.I):
                raise ValueError(f"Remove explicit CRT library when using win64_dynamic_crt: {lib}")
        libs.extend(str(lib) for lib in libraries)


def dependency_names(path):
    line = path.read_text(encoding="utf-8").replace("\\\n", " ").strip()
    if not line.startswith(DEP_TARGET):
        raise ValueError(f"Unexpected Clang dependency target in {path}")
    position = len(DEP_TARGET)
    while position < len(line):
        match = DEP_TOKEN.match(line, position)
        if not match:
            raise ValueError(f"Malformed Clang dependency list in {path}")
        yield (match[1] or match[2]).replace("/", os.sep)
        position = match.end()


def read_dependencies(path, directory, regular_files=(), *, missing=None):
    paths = set()
    for name in dependency_names(path):
        # Only the -MG probe uses absolute source and include paths and
        # explicitly asks for the remaining relative spellings.
        if missing is not None and not Path(name).is_absolute():
            missing.append(name)
            continue
        # Exact matches came from this build's scan below a resolved root.
        # Relative paths, aliases and reparse points still need resolution.
        paths.add(_input_path(name) if name in regular_files else (directory / name).resolve())
    return paths


@contextmanager
def locked_cache(cache, *, wait_seconds=0):
    cache.mkdir(parents=True, exist_ok=True)
    with (cache / "build.lock").open("a+b") as stream:
        stream.seek(0)
        deadline = time.monotonic() + wait_seconds
        while True:
            try:
                msvcrt.locking(stream.fileno(), msvcrt.LK_NBLCK, 1)
                break
            except OSError as error:
                if time.monotonic() >= deadline or not isinstance(error, PermissionError):
                    raise ValueError(f"Another process is building in {cache}") from error
                time.sleep(.1)
        try:
            yield
        finally:
            stream.seek(0)
            msvcrt.locking(stream.fileno(), msvcrt.LK_UNLCK, 1)


class WarmCompiler:
    """One prepared Clang parent for the current Notebook toolchain and PCH generation."""

    def __init__(self):
        self.process = None
        self.reader = None
        self.key = None
        self.unavailable = None

    def close(self):
        if self.process is None:
            return
        try:
            self.process.stdin.close()
        except OSError:
            pass
        try:
            self.process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.reader.join(timeout=2)
        self.process.stdout.close()
        self.process = self.reader = self.key = None

    def receive(self):
        try:
            line = self.lines.get(timeout=70)
        except Empty as error:
            raise ValueError("warm compiler did not respond within 70 seconds") from error
        if line is None:
            raise ValueError("warm compiler exited")
        return line.strip().split("\t")

    def start(self, build, identity, arguments, pch):
        directory = build.cache / "warm" / identity
        directory.mkdir(parents=True, exist_ok=True)
        anchor = directory / "Anchor.cpp"
        if not anchor.exists():
            anchor.write_bytes(b"")
        rsp = directory / "warm.rsp"
        write_response(rsp, arguments)
        logfile = directory / f"parent-{uuid.uuid4().hex}.log"
        with logfile.open("wb") as log:
            self.process = subprocess.Popen(
                [str(build.worker), "--notebook-warm-worker", str(rsp), str(anchor)],
                cwd=build.directory, env=build.environment, stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=log, creationflags=subprocess.CREATE_NO_WINDOW,
                encoding="utf-8",
            )
        self.lines = Queue()
        self.reader = Thread(target=self.read_lines, args=(self.process.stdout, self.lines), daemon=True)
        self.reader.start()
        try:
            ready, pid, elapsed = self.receive()
            if ready != "READY" or int(pid) != self.process.pid:
                raise ValueError("unexpected warm compiler startup response")
        except ValueError as error:
            raise ValueError(f"{error}. See {logfile}") from error
        self.key = identity
        build.report(f"warm parent ready pid={pid} startup_ms={elapsed} checkpoint={pch}")

    @staticmethod
    def read_lines(stream, lines):
        try:
            for line in stream:
                lines.put(line)
        finally:
            lines.put(None)

    def compile(self, build, args, pch, source, output, inputs):
        identity = hashlib.sha256(canonical_json({
            "arguments": args, "directory": str(build.directory), "inputs": inputs,
        }).encode("utf-8")).hexdigest()[:32]
        if identity == self.unavailable:
            return False
        if self.key != identity or self.process.poll() is not None:
            self.close()
            try:
                self.start(build, identity, args, pch)
            except (OSError, ValueError) as error:
                build.report(f"warm parent unavailable: {error}")
                self.close()
                self.unavailable = identity
                return False
        try:
            self.process.stdin.write(f"{source.as_posix()}\t{output.as_posix()}\n")
            self.process.stdin.flush()
            done, code, parent, child = self.receive()
            if done != "DONE" or int(parent) != self.process.pid:
                raise ValueError("unexpected warm compiler response")
            if code == "0" and int(child) > 0 and child != parent and output.is_file():
                build.report(f"warm clone parent={parent} child={child}")
                return True
            if code == "1":
                build.report(f"warm clone parent={parent} child={child} using full translation unit")
                return False
            raise ValueError(f"cloned compiler failed ({code})")
        except (OSError, ValueError) as error:
            build.report(f"warm clone unavailable: {error}")
            self.close()
            output.unlink(missing_ok=True)
            return False


def pcm_root(build):
    # Explicit plans without a project-wide store retain their private cache.
    return getattr(build, "module_cache", build.cache) / "pcm"


class Build:
    def __init__(self, plan_path, plan, warm, report):
        if plan["version"] != 1:
            raise ValueError("Expected build plan version 1")
        self.directory = (plan_path.parent / plan.get("directory", ".")).resolve(strict=True)
        self.script_root = self.directory / plan.get("script_root", "Scripts")
        self.resolved = {}
        self.native_search = None
        self.script_header_root = None
        self.force_link = False
        self.versioned_images = False
        self.cache = self.path(plan["cache"])
        self.module_cache = self.path(plan["win64_editor_pcm_cache"]) if plan.get("win64_editor_pcm_cache") else self.cache
        if self.directory.is_relative_to(self.cache) or self.directory.is_relative_to(self.module_cache):
            raise ValueError("The cache cannot contain the build directory")
        plan_id = hashlib.sha256(os.path.normcase(str(plan_path)).encode("utf-8")).hexdigest()
        self.graph_path = self.cache / "graphs" / f"{plan_id}.json"
        self.actions = {}
        self.worker = self.path(plan["worker"])
        self.global_inputs = [self.worker, self.worker.with_name("clangCppInterOp.dll")]
        self.global_inputs.extend(self.path(path) for path in plan.get("inputs", []))
        self.hashes = {}
        self.target_exports = {}
        self.inventories = {}
        self.regular_files = set()
        self.binary_cache = None
        self.binary_paths = set()
        self.header_cache = None
        self.header_journal = None
        self.header_prefixes = ()
        self.track_resolved_native_headers = False
        self.pcm_target = None
        self.generated_map_declarations = {}
        self.native_module_sets = {}
        self.module_header_roots = {}
        self.extra_lookup_prefixes = ()
        self.use_header_sizes = False  # Explicit profiles keep their existing policy.
        self.warm = warm
        self.file_parent = None
        self.file_contexts = {}
        self.clone_objects = set()
        if "win64_clone" in plan:
            config = plan["win64_clone"]
            selected = config["objects"]
            if not isinstance(selected, list) or not selected or not all(isinstance(s, str) for s in selected):
                raise ValueError("win64_clone needs an explicit list of object IDs")
            self.clone_objects = set(selected)
            nodes = {o["id"]: o for o in plan.get("objects", [])}
            if len(selected) != len(self.clone_objects) or not self.clone_objects <= nodes.keys():
                raise ValueError("Unknown or duplicate win64_clone object ID")
            for name in selected:
                node = nodes[name]
                if (node.get("pch") or node.get("_notebook_warm") or not node.get("header_module_map")
                        or any(a.startswith(("-include", "/FI")) for a in node.get("arguments", []))):
                    raise ValueError(f"win64_clone requires a standalone PCM object without forced includes: {name}")
            self.clone_worker = self.path(config["worker"])
            self.clone_header = self.path(config["header"])
            self.binary_paths.add(self.clone_worker)
        self.checkpoint = None
        self.report = report
        self.environment = os.environ.copy()
        for variable in (
            "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
            "INCLUDE", "LIB", "LIBPATH", "CL", "_CL_",
            "CPPINTEROP_EXPERIMENT_TRACE_DIR", "CPPINTEROP_EXTRA_INTERPRETER_ARGS",
        ):
            self.environment.pop(variable, None)

    def path(self, name):
        # A single build traverses the same search roots for the scanner,
        # registration, compiler and compile_commands. A previous canonical
        # search root can be reused only after its whole namespace is checked.
        if name not in self.resolved:
            candidate = self.directory / name
            checked = self.native_search.resolved_directory(candidate, self.cache) if self.native_search else None
            self.resolved[name] = checked or candidate.resolve()
        return self.resolved[name]

    def check_target(self, profile, modules):
        """Use the exact UBT and UHT bytes that were checked to interpret search inventories."""
        from ResolveUeModules import export_digest
        exports = {self.path(modules[k]) for k in ("ubt", "uht")} if modules else set()
        for name, expected in profile.get("target_inputs", {}).items():
            path = self.path(name)
            if path in exports:
                contents = path.read_bytes()
                self.target_exports[str(path)] = contents
                self.hashes[str(path)] = export_digest(contents)
            if self.file_hash(path) != expected:
                raise ValueError(f"Target input changed. Regenerate the typed profile: {name}")

    def configure_header_cache(self, plan, *, before_discovery=False):
        roots = plan.get("win64_header_usn_roots", [])
        if not isinstance(roots, list) or not all(isinstance(p, str) and p for p in roots):
            raise ValueError("win64_header_usn_roots must be a list of native include directories")
        if not roots:
            return
        from BinaryUsn import BinaryUsnCache
        nodes = [*plan.get("objects", []), *plan.get("pch_layers", [])]
        includes = {self.path(p) for node in nodes for key in ("include_dirs", "system_include_dirs")
                    for p in node.get(key, [])}
        native = {self.path(p) for p in roots}
        if not native <= includes:
            if before_discovery:
                return  # Validate again once discovery has expanded the search paths.
            raise ValueError("win64_header_usn_roots must select declared include directories")
        sources = [self.path(node["source"]) for node in nodes]
        if any(path.is_relative_to(root) for root in native for path in [self.cache, *sources]):
            raise ValueError("Native header roots cannot contain sources or the build cache")
        self.header_prefixes = tuple(str(root) + os.sep for root in native)
        self.header_cache = BinaryUsnCache(self.cache / "header-usn-v1.json", batch_volumes=True)
        if plan.get("win64_header_journal") is True:
            from HeaderJournal import HeaderJournal
            self.header_journal = HeaderJournal(self.header_cache, native)

    def file_hash(self, path):
        name = str(path)
        if name not in self.hashes:
            if self.binary_cache and (path in self.binary_paths or
                    (path.suffix == ".pcm" and path.is_relative_to(pcm_root(self)))):
                self.hashes[name] = self.binary_cache.digest(path, digest)
            elif (self.header_cache and name in self.regular_files and name.startswith(self.header_prefixes)
                  and path.suffix.lower() in ("", ".h", ".hpp", ".hxx", ".hh", ".inl", ".inc")):
                if self.native_search and self.header_journal and name not in self.header_journal.guarded:
                    # Reused directory inventories do not provide fresh file
                    # timestamps. Check the actual consumed headers instead.
                    info = path.stat(follow_symlinks=False)
                    if not info.st_reparse_tag:
                        self.header_journal.observe(name, info)
                cached = self.header_journal.reuse(path) if self.header_journal else None
                self.hashes[name] = cached if cached is not None else self.header_cache.digest(path, digest)
            else:
                self.hashes[name] = digest(path)
        return self.hashes[name]

    def inventory(self, root):
        if root in self.inventories:
            return self.inventories[root]
        search = self.native_search
        if search and search.resolved_directory(root, self.cache):
            identity, regular = search.inventory(root, self.cache)
            self.regular_files.update(regular)
            self.inventories[root] = identity
            return identity
        if not root.is_dir() or root.is_relative_to(self.cache):
            raise ValueError(f"Invalid include directory: {root}")
        paths = []
        search = search if not root.is_relative_to(self.directory) else None
        if search:
            hit = search.inventory(root, self.cache)
            if hit is not None:
                identity, regular = hit
                self.regular_files.update(regular)
                self.inventories[root] = identity
                return identity
            folders, regular = [], set()

        # Reuse the attributes from FindFirstFile/FindNextFile. Calling
        # Path.is_symlink separately on every SDK header issues another stat.
        pending = [(root, "")]
        while pending:
            parent, prefix = pending.pop()
            if search:
                folders.append(parent)
            with os.scandir(parent) as entries:
                for entry in entries:
                    if entry.is_dir():
                        child = parent / entry.name
                        if child == self.cache:
                            continue
                        if entry.is_symlink() or is_junction(entry):
                            raise ValueError(f"Use a real directory for include search: {child}")
                        pending.append((child, prefix + entry.name + "/"))
                    else:
                        target = str(Path(entry.path).resolve()) if entry.is_symlink() else ""
                        if target:
                            search = None
                        if not target:
                            info = entry.stat(follow_symlinks=False)
                            if not info.st_reparse_tag:
                                self.regular_files.add(entry.path)
                                if search:
                                    regular.add(entry.path)
                                if self.header_journal:
                                    self.header_journal.observe(entry.path, info)
                            else:
                                search = None
                        paths.append((prefix + entry.name, target))
        identity = hashlib.sha256(canonical_json(sorted(paths)).encode("utf-8")).hexdigest()
        self.inventories[root] = identity
        if search:
            search.remember(root, self.cache, folders, identity, regular)
        return identity

    def snapshot(self, paths):
        return {str(path): self.file_hash(path) for path in sorted(set(paths))}

    def unchanged(self, previous):
        # Preamble, PCM and object inventories share many inputs. Compare the
        # saved keys directly, without rebuilding a sorted snapshot for each.
        # This digest table is private to one build_plan call.
        if len(previous) >= 96 and self.native_search and self.header_journal:
            self.header_journal.observe_many([
                name for name in previous if name not in self.hashes and name in self.regular_files
                and name not in self.header_journal.guarded and name.startswith(self.header_prefixes)
                and name in self.header_cache.previous
            ])
        try:
            for name, expected in previous.items():
                current = self.hashes.get(name)
                if current is None:
                    current = self.file_hash(_input_path(name))
                if current != expected:
                    return False
            return True
        except (FileNotFoundError, IsADirectoryError, NotADirectoryError):
            return False

    def run_worker(self, mode, response, log):
        with log.open("w", encoding="utf-8") as output:
            try:
                result = subprocess.run(
                    [str(self.clone_worker if mode == "--reload-compile-v1" else self.worker),
                     mode, str(response)], cwd=self.directory,
                    env=self.environment, stdin=subprocess.DEVNULL, stdout=output,
                    stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
                    check=False, timeout=180,
                )
            except OSError as error:
                raise ValueError(f"Could not start Worker {self.worker} {mode}: {error}") from error
            except subprocess.TimeoutExpired as error:
                raise ValueError(f"Worker {mode} timed out. See {log}") from error
        if result.returncode:
            with log.open("rb") as output:
                size = output.seek(0, os.SEEK_END)
                output.seek(max(0, size - 8192))
                diagnostics = output.read().decode("utf-8", errors="replace").strip()
            raise ValueError(f"Worker exited {result.returncode}. See {log}\n{diagnostics}")

    def record_action(self, name, source, record):
        if not name.startswith(("include-scan-", "native-map-")):
            self.actions[name] = {
                "source": str(source) if source is not None else None,
                "inputs": list(record["inputs"]),
                "outputs": record["paths"],
            }

    def action(self, name, key, build_outputs, source=None):
        cached, destination, publish = self.prepare_action(name, key, source)
        if cached is not None:
            return cached
        return publish(*build_outputs(destination))

    def lookup_prefixes(self):
        return self.header_prefixes + self.extra_lookup_prefixes

    def covered_inputs(self, name, key, record):
        if name.startswith("native-map-"):
            return covered_queries(record, record["key"], key["search"], key["inputs"], self.lookup_prefixes())
        if isinstance(key, dict) and "inventory" in key:
            # Standalone typed AST generation has its own arguments and
            # outputs. Its cached metadata still depends on header lookup.
            return covered_queries(record, record["key"], key["inventory"], key["inputs"], self.lookup_prefixes())
        return True

    def prepare_action(self, name, key, source=None, *, accept_outputs=None):
        """Check and publish on the owning thread, optionally run the tool in between."""
        if not NAME_PATTERN.fullmatch(name):
            raise ValueError(f"Invalid build action name: {name}")
        action = self.cache / name
        action.mkdir(exist_ok=True)
        index = action / "current.json"
        key_digest = hashlib.sha256(canonical_json(key).encode("utf-8")).hexdigest()
        previous, proof_verified = read_index(index, key_digest, self.lookup_prefixes())
        old_proof = previous.get("lookup_proof") if isinstance(previous, dict) else None
        # Still publish the outputs for this request and its graph. The next
        # request has no evidence for the paths hidden in the raw arguments.
        if (not (isinstance(key, dict) and key.get("untracked_search"))
                and not (self.force_link and name.startswith("link-"))
                and isinstance(previous, dict) and previous.get("format") == CACHE_FORMAT
                and previous.get("key") == key_digest
                and all(isinstance(previous.get(field), dict) and previous[field]
                        for field in ("inputs", "outputs", "paths"))
                and self.unchanged(previous["inputs"]) and self.unchanged(previous["outputs"])
                and (proof_verified or self.covered_inputs(name, key, previous))
                and (accept_outputs is None or accept_outputs(previous["paths"]))):
            if old_proof != previous.get("lookup_proof"):
                # Upgrade the locked index only after checking all old inputs
                # and outputs. Do not rewrite any immutable build artifacts.
                write_json(index, previous, compact=True)
            self.record_action(name, source, previous)
            self.report(f"reused {name}")
            return {kind: Path(path) for kind, path in previous["paths"].items()}, None, None

        destination = action / uuid.uuid4().hex
        destination.mkdir()

        def publish(outputs, dependencies):
            record = {
                "format": CACHE_FORMAT, "key": key_digest, "inputs": self.snapshot(dependencies),
                "outputs": self.snapshot(outputs.values()),
                "paths": {kind: str(path) for kind, path in outputs.items()},
            }
            if not (isinstance(key, dict) and key.get("untracked_search")):
                self.covered_inputs(name, key, record)
            write_json(index, record, compact=True)
            self.record_action(name, source, record)
            self.report(f"built {name}")
            return outputs

        return None, destination, publish

    def publish_generated_map(self, folder, text):
        # Clang records the map path in the PCM. Native probes get a fresh
        # directory even when only unrelated UBT/UHT metadata changed. Give
        # identical generated maps a stable path and keep their timestamps.
        # User-supplied maps may use relative headers and never come here.
        # Preserve the previous write_text() representation on Windows.
        data = text.replace("\n", os.linesep).encode("utf-8")
        digest_name = hashlib.sha256(data).hexdigest()
        path = self.module_cache / "ue-maps" / digest_name / "module.modulemap"
        if path.is_file() and self.file_hash(path) == digest_name:
            return path
        # Action caches may live on different volumes. Stage and publish on
        # the map volume, under a lock shared by every producer of this map.
        with locked_cache(path.parent, wait_seconds=30):
            if not path.is_file() or digest(path) != digest_name:
                temporary = path.with_suffix(".tmp")
                temporary.write_bytes(data)
                replace_file(temporary, path)
            self.hashes.pop(str(path), None)
        return path

    def script_quote_roots(self, arguments):
        # CreateTypedProfile adds a quoted search root for Content mirrors.
        # An earlier shadowing header there must invalidate discovery and OBJ
        # results even if the former dependency still exists unchanged.
        if self.script_header_root:
            scripts = getattr(self, "script_root", self.directory / "Scripts")
            for i, arg in enumerate(arguments[:-1]):
                if arg == "-iquote" and Path(arguments[i + 1]) == scripts:
                    return [scripts]
        return []

    def consumer_modules(self, module_map, key, arguments):
        return self.header_modules(module_map, key, arguments)

    @contextmanager
    def header_modules(self, module_map, key, arguments):
        # Verify PCM inputs separately from ordinary TU inputs. Clang can
        # accept stale PCMs when a sync preserves both file size and mtime.
        identity = {
            "compiler": self.snapshot(self.global_inputs),
            "map": self.snapshot([module_map]),
            "directory": key["directory"], "arguments": key["arguments"],
            "include_dirs": key["include_dirs"], "system_include_dirs": key["system_include_dirs"],
            "search": {root: key["inventory"][root] for root in
                       key["include_dirs"] + key["system_include_dirs"] + key.get("script_quotes", [])},
        }
        # A module map can name headers outside every -I root. Keep
        # their local quoted searches in the native identity as well.
        for root in self.module_header_roots.get(module_map, ()):
            identity["search"][str(root)] = self.inventory(root)
        if "native_modules" in key:
            identity["native_modules"] = key["native_modules"]
        elif self.module_cache != self.cache:
            # A normal TU may discover more modules and extend its generation.
            # Only fully isolated native sets can be shared across action caches.
            identity["action_cache"] = str(self.cache)
        token = hashlib.sha256(canonical_json(identity).encode()).hexdigest()[:24]
        folder = pcm_root(self) / (f"{self.pcm_target}-{token}" if self.pcm_target else token)
        # Native producers from different action caches serialize publication.
        # Other TUs already hold their action lock. A read-only FileClonePool
        # dispatch can re-enter here on this thread before its sibling returns.
        guard = locked_cache(folder, wait_seconds=180) if "native_modules" in key else nullcontext()
        with guard:
            with self._module_generation(folder, token, identity, module_map, key, arguments) as inputs:
                yield inputs

    @contextmanager
    def _module_generation(self, folder, token, identity, module_map, key, arguments):
        index = folder / "current.json"
        saved, proof_verified = read_index(index, token, self.lookup_prefixes())
        generation, inputs = folder / uuid.uuid4().hex, {}
        expected = sorted(key.get("native_modules", ()))

        def complete(files):
            return not expected or sorted(path.stem.split("-", 1)[0] for path in files) == expected

        if (not key.get("untracked_search")
                and isinstance(saved, dict) and isinstance(saved.get("generation"), str)
                and re.fullmatch("[a-f0-9]{32}", saved["generation"])
                and isinstance(saved.get("inputs"), dict) and saved["inputs"]):
            previous = folder / saved["generation"]
            old_proof = saved.get("lookup_proof")
            # Reject unindexed PCMs left by failed or interrupted compiles.
            known = {Path(p) for p in saved["inputs"] if p.endswith(".pcm")}
            if (complete(known) and known == set(previous.rglob("*.pcm")) and self.unchanged(saved["inputs"])
                    and (proof_verified or covered_queries(saved, token, identity["search"], (), self.lookup_prefixes()))):
                generation, inputs = previous, saved["inputs"]
                if old_proof != saved.get("lookup_proof"):
                    write_json(index, saved)
        arguments.extend(module_flags(module_map))
        if expected and inputs:
            # Another action may already have published these exact modules.
            # A fresh Editor surface OBJ must also be a read-only consumer.
            arguments[:] = readonly_module_args(arguments, inputs)
            yield inputs
            return
        arguments.append("-fmodules-cache-path=" + generation.as_posix())
        yield inputs
        # Under locked_cache, inspect only new PCMs. A normal script header
        # edit should invalidate its OBJ without invalidating native modules.
        changed = False
        modules = list(generation.rglob("*.pcm"))
        if not complete(modules):
            raise ValueError("Incomplete native module set")
        for pcm in modules:
            if str(pcm) in inputs:
                continue
            inputs.update(self.snapshot(self.module_inputs(pcm) | {pcm}))
            changed = True
        if changed:
            record = {"generation": generation.name, "inputs": inputs}
            if not key.get("untracked_search"):
                covered_queries(record, token, identity["search"], (), self.lookup_prefixes())
            write_json(index, record)

    def module_inputs(self, pcm, *, inspection=None):
        # Reading a published PCM must not create new files in its generation.
        stem = pcm if inspection is None else inspection / pcm.name
        response = stem.with_suffix(".info.rsp")
        log = stem.with_suffix(".info.log")
        write_response(response, ["clang", "--no-default-config", "-module-file-info", pcm.as_posix()])
        self.run_worker("--compile-only", response, log)
        paths = {Path(name.removesuffix(" [System]")) for name in
                 re.findall(r"^  Input file: (.+)$", log.read_text(encoding="utf-8"), re.M)}
        if not paths or any(not path.is_absolute() for path in paths):
            raise ValueError(f"Cannot verify inputs for {pcm}")
        return paths

    def compile(self, node, parent, suffix, action_kind=None, *, overlap=None, before_miss=None):
        source = self.path(node["source"])
        user_includes = [self.path(path) for path in node.get("include_dirs", [])]
        system_includes = [self.path(path) for path in node.get("system_include_dirs", [])]
        quotes = self.script_quote_roots(node.get("arguments", []))
        roots = dict.fromkeys([source.parent, *quotes, *user_includes, *system_includes])
        if source.parent == getattr(self, "registration_directory", None):
            roots.update(dict.fromkeys(self.registration_header_roots))
        local_inputs = [source, *(self.path(path) for path in node.get("inputs", []))]
        module_map = self.path(node["header_module_map"]) if node.get("header_module_map") else None
        if module_map:
            if parent or suffix != "obj" or any(
                    arg.startswith(("-fmodule", "-fno-module", "-include-pch", "-fcxx-modules"))
                    for arg in node.get("arguments", [])):
                raise ValueError("header_module_map needs a standalone object without PCH or module flags")
            local_inputs.append(module_map)
            roots.update(dict.fromkeys(self.module_header_roots.get(module_map, ())))
        clone = suffix == "obj" and node["id"] in self.clone_objects
        if clone:
            roots.setdefault(self.clone_header.parent)
            local_inputs.append(self.clone_header)
        dependencies = [*self.global_inputs, *local_inputs]
        if clone:
            dependencies.append(self.clone_worker)
        methods = (clone and module_map and source == getattr(self, "method_source", None))
        if methods:
            dependencies.append(self.script_reload.method_tool)
        if parent:
            dependencies.append(parent)
        checkpoint = self.checkpoint if suffix == "obj" and node.get("_notebook_warm") else None
        if checkpoint:
            dependencies.append(checkpoint)
        predefined = self.snapshot(dependencies)
        key = {
            "directory": str(self.directory), "arguments": node.get("arguments", []),
            "include_dirs": list(map(str, user_includes)),
            "system_include_dirs": list(map(str, system_includes)),
            "inventory": {str(root): self.inventory(root) for root in roots},
            "inputs": predefined,
        }
        if quotes:
            key["script_quotes"] = list(map(str, quotes))
        if methods:
            key["method_compiler"] = [2, str(self.script_reload.method_tool)]
        if untracked_file_arguments(key["arguments"], quote_roots=quotes):
            key["untracked_search"] = True
            self.report(f'Checking {node["id"]} without reuse because compiler options may add file inputs.')
        if checkpoint:
            key["notebook_checkpoint"] = str(checkpoint)
        if module_map:
            key["header_module_map"] = str(module_map)
            # Previously an OBJ could reference a PCM without its transitive
            # inputs. Never reuse such a record for the complete-input check.
            key["module_context"] = [3, bool(self.native_module_sets.get(module_map))]
            logical_pcm_root = pcm_root(self)
            pcm_storage = self.path(logical_pcm_root)
            if pcm_storage != self.cache / "pcm":
                # Retargeting the junction must invalidate the OBJ action,
                # including old actions that recorded both spellings.
                key["pcm_storage"] = str(pcm_storage)
        if clone:
            key["file_clone"] = [str(self.clone_worker), str(self.clone_header)]
            if getattr(self, "typed_clones", False):
                # Also invalidate objects made with the same older binary.
                # It used an interpreter input and now falls back to a TU.
                key["typed_file_frontend"] = 1
                if reload := getattr(self, "script_reload", None):
                    enabled = reload.enabled_for(source)
                    key["script_reload"] = [2, enabled, bool(enabled and reload.retry), str(self.script_root)]
                    if source in reload.stamps:
                        key["struct_methods"] = 1
                if companions := getattr(self, "pcm_companions", None):
                    key["pcm_companions"] = companions.identity

        def compile_action(destination):
            if before_miss is not None:
                # A batch may check cache hits while read-only children run.
                # Join them before entering any module writer or compiler.
                before_miss()
            output = destination / f'{node["id"]}.{suffix}'
            depfile = destination / "dependencies.d"
            authoritative_clone = cold_writer = False
            method_outputs = {}
            response = destination / "compile.rsp"
            language = "c++-header" if suffix == "pch" else "c++"
            arguments = compiler_arguments(key)
            warm_inputs = {path: value for path, value in predefined.items() if path != str(source)}
            if (checkpoint and not key.get("untracked_search")
                    and self.warm.compile(self, [*arguments[1:], "-include-pch", checkpoint.as_posix()],
                                          checkpoint, source, output, warm_inputs)):
                # The native path only emits code if the child read no new files.
                discovered = {source}
            else:
                if parent:
                    arguments.extend(["-include-pch", parent.as_posix()])
                tail = [
                    "-x", language, "-MD", "-MV", "-fmodule-file-deps", "-MT", DEP_TARGET[:-1],
                    "-MF", depfile.as_posix(), "-o", output.as_posix(), source.as_posix(),
                ]
                modules = self.consumer_modules(module_map, key, arguments) if module_map else nullcontext()
                with modules as module_inputs:
                    discovered = None
                    # Never let a bounded child create large cold modules. A
                    # killed implicit builder can strand a PCM writer lock.
                    typed_clone = clone and bool(getattr(self, "typed_clones", False))
                    reload = getattr(self, "script_reload", None) if typed_clone else None
                    if typed_clone and not module_inputs:
                        self.report(f'building cold modules before cloning {node["id"]}')
                    elif clone and not key.get("untracked_search"):
                        clone_args = arguments
                        if typed_clone:
                            clone_args = readonly_module_args(arguments, module_inputs)
                        if methods and typed_clone:
                            from MethodIncremental.Service import compile_source
                            method_outputs, discovered = compile_source(reload, clone_args, key, output)
                        if discovered is None:
                            discovered = self.file_parent.compile(
                                self, self.clone_worker, self.clone_header, clone_args, key["inventory"],
                                source, output, depfile, write_clone_response, read_dependencies)
                            authoritative_clone = discovered is not None
                    if discovered is None:
                        ordinary = list(arguments)
                        if clone:
                            ordinary.extend(["-include", self.clone_header.as_posix()])
                        if suffix == "obj":
                            ordinary.append("-c")
                        if overlap is not None and module_inputs and not clone:
                            # Overlap only a reader of a verified, complete PCM
                            # generation. The main thread still owns all cache
                            # mutations, the file parent and dependency reads.
                            write_response(response, readonly_module_args(ordinary, module_inputs) + tail)
                            try:
                                overlap(response, destination / "worker.log")
                            except MissingReadOnlyModule:
                                # The new declarations need modules that were
                                # not present on the previous visit. Serialize
                                # the implicit writer after the other TU jobs.
                                write_response(response, ordinary + tail)
                                self.run_worker("--compile-only", response, destination / "retry.log")
                        elif (overlap is not None and node is getattr(self, "package_version_node", None)
                              and not module_map and not parent and not clone):
                            # A standalone data TU has no implicit PCM writer.
                            write_response(response, ordinary + tail)
                            overlap(response, destination / "worker.log")
                        else:
                            write_response(response, ordinary + tail)
                            if reload and not module_inputs and not key.get("untracked_search"):
                                cold_writer = reload.cold(source, response, destination / "cold.log")
                            if not cold_writer:
                                self.run_worker("--compile-only", response, destination / "worker.log")
                        discovered = read_dependencies(depfile, self.directory, self.regular_files)
                    if source not in discovered:
                        raise ValueError(f"Clang dependency list omitted {source}")
                if module_map:
                    # Save observations with the hashed context. Never use
                    # an unverified .d file or response file on service restart.
                    trace = destination / "compile-includes.json"
                    evidence = None
                    if typed_clone and trace.is_file() and getattr(self, "early_clones", None):
                        evidence = {"trace": digest(trace), "dependencies": sorted(map(str, discovered))}
                    bind_pcm_paths(discovered, module_inputs, logical_pcm_root, pcm_storage)
                    observed = observed_module_names(arguments, module_inputs, discovered)
                    # Both Clang's explicit -fmodule-file mode and the clone
                    # can list a PCM without listing its original headers. A
                    # cache hit skips header_modules(), so the OBJ must own
                    # those input digests even if its C++ text never changed.
                    discovered.update(map(_input_path, module_inputs))
                    context = destination / "module-context.json"
                    record = {"arguments": arguments[1:],
                              "pcm": sorted(p for p in module_inputs if p.endswith(".pcm"))}
                    if evidence is not None:
                        record["clone_evidence"] = evidence
                    if observed is not None:
                        record["depfile_modules"] = observed
                    write_json(context, record)
            if any(digest(path) != predefined[str(path)] for path in local_inputs):
                raise ValueError(f"A compiler input changed while building {source}")
            outputs = {suffix: output, **method_outputs}
            if (authoritative_clone or cold_writer) and (reload := getattr(self, "script_reload", None)):
                if cold_writer and reload.enabled_for(source):
                    reload.remember_cold(source, readonly_module_args(arguments, module_inputs or {}), key["inventory"])
                reload.collect(source, outputs, discovered.union(dependencies))
            if companions := getattr(self, "pcm_companions", None):
                outputs.update(companions.outputs(output))
            if module_map:
                outputs["context"] = context
            return outputs, discovered.union(dependencies)

        outputs = self.action(f'{action_kind or suffix}-{node["id"]}', key, compile_action, source=source)
        if module_map:
            self.file_contexts[node["id"]] = outputs["context"]
            if (clone and not action_kind and getattr(self, "restore_recipes", False)
                    and "obj-" + node["id"] not in self.built_actions):
                self.early_clones.restore(self, key, source, outputs)
        return outputs[suffix]

    def pch_layers(self, nodes):
        layers = {}
        validate_names(nodes, "PCH layer")
        for node in nodes:
            parent = layers[node["parent"]] if node.get("parent") else None
            layers[node["id"]] = self.compile(node, parent, "pch")
        return layers

    def prepare_checkpoint(self, nodes, leaf):
        # An incremental frontend needs PCHs built with the same language mode.
        # The full-TU backend keeps using the ordinary chain and driver flags.
        by_id = {node["id"]: node for node in nodes}
        chain = []
        while leaf:
            node = by_id[leaf]
            chain.append(node)
            leaf = node.get("parent")
        parent = None
        for node in reversed(chain):
            layer = {**node, "arguments": [*node.get("arguments", []), "-Xclang", "-fincremental-extensions"]}
            parent = self.compile(layer, parent, "pch", action_kind="checkpoint-pch")
        self.checkpoint = parent

    def objects(self, nodes, layers):
        validate_names(nodes, "object")
        return {
            node["id"]: self.compile(node, layers[node["pch"]] if node.get("pch") else None, "obj")
            for node in nodes
        }

    def link(self, node, objects):
        members = [objects[name] for name in node["objects"]]
        reload = getattr(self, "script_reload", None)
        # A method-only delta is a complete, entry-less image independent
        # of the base. Mixed legacy partitions keep the original cold link.
        separate = bool(self.versioned_images and getattr(reload, "method_base", None)
                        and reload.method_base in members and reload.extra == reload.method_patches)
        if reload and not separate:
            members.extend(reload.extra)
        if not members:
            raise ValueError(f'Link {node["id"]} needs at least one object')
        companions = getattr(self, "pcm_companions", None)
        if companions:
            providers = list(companions.members(node, objects))
            members.extend(providers)
            if reload:
                reload.companions = providers
        libraries = [self.path(path) for path in node.get("libraries", [])]
        arguments = node.get("arguments", [])
        managed_options = {"out", "pdb", "libpath", "defaultlib", "implib", "lib"}
        for argument in arguments:
            option = argument.lstrip("-/").split(":", 1)[0].lower()
            if not argument.startswith(("/", "-")) or option in managed_options:
                raise ValueError(f"Use explicit build plan inputs for linker argument: {argument}")
        dependencies = [
            *self.global_inputs, *members, *libraries,
            *(self.path(path) for path in node.get("inputs", [])),
        ]
        key = {
            "directory": str(self.directory), "arguments": arguments,
            "members": list(map(str, members)), "libraries": list(map(str, libraries)),
            "inputs": self.snapshot(dependencies),
            "retain_local_imports": 1,
        }
        if self.versioned_images:
            key["versioned_images"] = True
        if separate:
            # Method receipts own a copy of the exact same base OBJ in
            # different action directories. Only relax that one path, with
            # the digest and position in the link still part of the key.
            obj = reload.method_base
            key["members"][members.index(obj)] = {"method_base": key["inputs"].pop(str(obj))}
            key["method_base_version"] = 1
        elif getattr(reload, "method_patches", None):
            key["method_link"] = 1
            reload.method_libraries = libraries

        def link_action(destination):
            # VS can keep multiple generations loaded at one source path.
            # A distinct image name also distinguishes their PDB basenames.
            suffix = "-" + destination.name if self.versioned_images else ""
            dll = destination / f'{node["id"]}{suffix}.dll'
            pdb = dll.with_suffix(".pdb")
            response = destination / "link.rsp"
            flags = [
                "/NOLOGO", "/DLL", "/MACHINE:X64", "/DEBUG:FULL", "/NODEFAULTLIB", "/LLDIGNOREENV",
                "/INCREMENTAL:NO", "/MANIFEST:NO", "/PDBALTPATH:%_PDB%", *arguments,
                f"/OUT:{dll.as_posix()}", f"/PDB:{pdb.as_posix()}",
                *(path.as_posix() for path in [*members, *libraries]),
            ]
            # In LLD 22/23, /OPT:REF can discard the only definition of
            # a locally satisfied dllimport. LNK4217 is only a warning, but
            # the import slot can then point at the image header. Never hand
            # that first link to UE. Keep the common case at one link.
            suppressed = any(arg.lower().lstrip("-/").startswith("ignore:") and
                             "4217" in arg.split(":", 1)[1].split(",") for arg in arguments)
            if suppressed:
                flags.append("/OPT:NOREF")
            log = destination / "worker.log"
            response.write_text(subprocess.list2cmdline(flags) + "\n", encoding="utf-8")
            try:
                self.run_worker("--link", response, log)
            except ValueError as error:
                if getattr(reload, "method_patches", None):
                    from CompileDiscovery import RetryDiscovery
                    raise RetryDiscovery(f"method link needs a complete translation unit: {error}") from error
                raise
            gc = [option for arg in arguments if arg.lower().lstrip("-/").startswith("opt:")
                  for option in arg.lower().split(":", 1)[1].split(",") if option in ("ref", "noref")]
            if not suppressed and gc[-1:] != ["noref"] and b"[LNK4217]" in log.read_bytes():
                self.report(f"Retaining local dllimport definitions for {node['id']} (LNK4217)")
                retry = destination / "link-noref.rsp"
                retry.write_text(subprocess.list2cmdline([*flags, "/OPT:NOREF"]) + "\n", encoding="utf-8")
                self.run_worker("--link", retry, destination / "worker-noref.log")
            if companions:
                companions.verify()  # Before publishing a new action in the locked cache.
            extra = reload.link(destination, suffix) if reload and not separate else {}
            return {"dll": dll, "pdb": pdb, **extra}, dependencies

        try:
            name = f'link-{node["id"]}'
            base = self.action(name, key, link_action)
            if separate:
                # Report this request's source edge even when the cached
                # baseline was originally linked from another OBJ directory.
                self.actions[name]["inputs"] = list(map(str, dependencies))
                if reload.method_patches:
                    from MethodIncremental.Link import link_changes
                    return link_changes(reload, node["id"], base, libraries)
            return base
        finally:
            if companions:
                companions.verify()  # Also cover cache hits and provider loss during LLD.

    def save_graph(self):
        dependents = defaultdict(list)
        for name, action in self.actions.items():
            for path in action["inputs"]:
                dependents[path].append(name)
        graph = {
            "version": GRAPH_FORMAT,
            "directory": str(self.directory),
            "actions": self.actions,
            "dependents": dependents,
        }
        self.graph_path.parent.mkdir(exist_ok=True)
        # Keep the graph of the preceding successful plan until all new actions finish.
        write_json(self.graph_path, graph, compact=True)

    def load_graph(self):
        try:
            graph = json.loads(self.graph_path.read_text(encoding="utf-8"))
        except FileNotFoundError as error:
            raise ValueError("This plan has no successful build to query") from error
        if graph["version"] != GRAPH_FORMAT:
            raise ValueError("Unsupported dependency graph version. Run the build plan again")
        return graph


class MissingReadOnlyModule(ValueError):
    """Only a missing PCM can cause a serialized compiler retry."""


def compiler_arguments(key):
    args = ["clang", "--no-default-config", "-nostdinc", "-fpch-validate-input-files-content",
            *key["arguments"]]
    for kind, option in (("include_dirs", "-I"), ("system_include_dirs", "-isystem")):
        for path in key[kind]:
            args.extend([option, _input_path(path).as_posix()])
    return args


def module_flags(module_map):
    return ["-fmodules", "-fcxx-modules", "-fno-implicit-module-maps",
            "-fmodule-map-file=" + module_map.as_posix()]


def notebook_context(build, authored, link):
    """Select ONE complete native environment. Merging maps also merges macro visibility."""
    contexts = [json.loads(build.file_contexts[node["id"]].read_text(encoding="utf-8"))
                for node in authored if node["id"] in build.file_contexts]
    if not contexts:
        return None
    ctx = max(contexts, key=lambda x: len(x["pcm"]))
    if not ctx["pcm"]:
        return None
    args = readonly_module_args(ctx["arguments"], ctx["pcm"])
    libraries = [str(build.path(v)) for v in link["libraries"]
                 if Path(v).name.lower().startswith("unrealeditor-")]
    inputs = [args, libraries, build.snapshot(map(Path, ctx["pcm"]))]
    identity = hashlib.sha256(canonical_json(inputs).encode("utf-8")).hexdigest()
    return dict(arguments=args, pcm=ctx["pcm"], libraries=libraries, identity=identity)


def readonly_module_args(arguments, inputs):
    """Bind a verified generation without granting the client an implicit writer."""
    args = [a for a in arguments if not a.startswith("-fmodules-cache-path=")]
    if "-fno-implicit-modules" not in args:
        args.append("-fno-implicit-modules")
    for pcm in sorted(p for p in inputs if p.endswith(".pcm")):
        name = Path(pcm).stem.split("-")[0]
        # Match the native spelling Clang records for indirect imports. A
        # direct import followed by a transitive one must see a single PCM.
        binding = f"-fmodule-file={name}={Path(pcm)}"
        if binding not in args:
            args.append(binding)
    return args


def affected_actions(graph, changed):
    directory = Path(graph["directory"])
    files = list(dict.fromkeys((directory / path).resolve() for path in changed))
    pending = deque(files)
    dependents = defaultdict(list)
    for path, names in graph["dependents"].items():
        dependents[Path(path)].extend(names)
    seen = set(files)
    causes = {}
    while pending:
        path = pending.popleft()
        for name in dependents.get(path, ()):
            if name in causes:
                continue
            causes[name] = str(path)
            for output in graph["actions"][name]["outputs"].values():
                output_path = Path(output)
                if output_path not in seen:
                    seen.add(output_path)
                    pending.append(output_path)
    return {
        "changed": list(map(str, files)),
        "actions": {
            name: {"via": causes[name], "source": action["source"]}
            for name, action in graph["actions"].items() if name in causes
        },
    }


def validate_names(nodes, label):
    names = [node["id"] for node in nodes]
    if any(not NAME_PATTERN.fullmatch(name) for name in names):
        raise ValueError(f"Invalid {label} id. Use only letters, digits, hyphens and underscores")
    if len({name.lower() for name in names}) != len(names):
        raise ValueError(f"Duplicate {label} id")


def bind_notebook_cell(plan, key, source, cache):
    if not NAME_PATTERN.fullmatch(key) or len(key) > 96:
        raise ValueError("Invalid Notebook cell cache key")
    source = Path(source).resolve(strict=True)
    cache = Path(cache).resolve()
    if not source.is_file() or source.suffix.lower() != ".cpp":
        raise ValueError("The Notebook snapshot must be a C++ source file")

    objects = plan.get("objects", [])
    validate_names(objects, "object")
    cell = next((node for node in objects if node["id"] == "notebook_cell"), None)
    links = [node for node in plan.get("links", []) if node["id"] == "notebook"]
    if cell is None or len(links) != 1 or links[0]["objects"].count("notebook_cell") != 1:
        raise ValueError("The plan must have a notebook_cell object in the notebook link target")

    link = links[0]
    object_id = f"notebook-cell-{key}"
    link_id = f"notebook-{key}"
    cell["id"] = object_id
    cell["source"] = str(source)
    if plan.get("notebook_warm", False):
        if not cell.get("pch"):
            raise ValueError("A warm Notebook cell needs an existing PCH layer in its build plan")
        cell["_notebook_warm"] = True
    link["id"] = link_id
    link["objects"] = [object_id if name == "notebook_cell" else name for name in link["objects"]]
    plan["links"] = [link]
    plan["cache"] = str(cache)
    return link_id


def initialize_caches(build, plan):
    if plan.get("win64_usn_cache") is True:
        from BinaryUsn import BinaryUsnCache
        build.binary_cache = BinaryUsnCache(build.cache / "binary-usn-v1.json", session=getattr(build, "binary_session", None))
        build.binary_paths.update([build.worker, build.worker.with_name("clangCppInterOp.dll")])


def prepare_file_inputs(build, plan, notebook_link=None, *, reflection_owner=None):
    module_report = None
    module_index = None
    if "win64_ue_modules" in plan:
        if notebook_link:
            raise ValueError("win64_ue_modules is for file plans only")
        validate_names(plan["objects"], "object")
        from ResolveUeModules import resolve_modules
        if (build.header_cache is None and isinstance(plan["win64_ue_modules"], dict)
                and plan["win64_ue_modules"].get("header_modules")):
            build.configure_header_cache(plan, before_discovery=True)
        module_report, module_index = resolve_modules(build, plan, write_response, dependency_names)
    return prepare_resolved_inputs(build, plan, module_report, module_index, reflection_owner=reflection_owner)


def configure_resolved_headers(build, plan):
    """Apply the exact same header proof policy to new and reused Editor surfaces."""
    if build.header_cache is None:
        build.configure_header_cache(plan)
    elif build.track_resolved_native_headers and build.header_journal:
        # The automatic profile only knows the bootstrap roots before -MG.
        # Newly discovered UE and generated native headers can use the same
        # per-file proof on tracked volumes. Never promote a project directory.
        project = str(build.directory).casefold() + os.sep
        cache = str(build.cache).casefold() + os.sep
        roots = {build.path(p) for node in plan["objects"]
                 for field in ("include_dirs", "system_include_dirs") for p in node.get(field, ())}
        extra, unjournaled = set(), set()
        for root in roots:
            prefix = str(root) + os.sep
            lower = prefix.casefold()
            if (not lower.startswith(project) and not project.startswith(lower)
                    and not cache.startswith(lower) and not lower.startswith(cache)):
                if root.drive in build.header_journal.cursors:
                    extra.add(prefix)
                else:
                    # Volume capabilities affect digest reuse only. SDK
                    # headers still get their full file and inventory checks.
                    unjournaled.add(prefix)
        build.header_prefixes += tuple(sorted(extra.difference(build.header_prefixes)))
        build.extra_lookup_prefixes = tuple(sorted(unjournaled.difference(build.header_prefixes)))


def prepare_resolved_inputs(build, plan, module_report, module_index, *, reflection_owner=None):
    """Use the same input validation and module-map rules for known Editor headers and discovery."""
    link_nodes = plan.get("links", [])
    if module_index is not None or getattr(build, "allocation_plugin", None) is not None:
        from Win64Allocation import prepare_allocation_library
        prepare_allocation_library(build, link_nodes, module_index)
    configure_resolved_headers(build, plan)
    if build.binary_cache:
        build.binary_paths.update(build.path(lib) for node in link_nodes
                                  for lib in node.get("libraries", []) if Path(lib).suffix.lower() == ".lib")
    if plan.get("win64_ue_modules", {}).get("header_modules"):
        from ResolveUeModules import prepare_header_modules
        prepare_header_modules(build, plan, module_index, module_report, write_response, read_dependencies,
                               reflection_owner=reflection_owner)
    return module_report, module_index


def save_caches(build):
    report = build.report
    if build.binary_cache:
        cache = build.binary_cache
        write_json(cache.path, cache.current)
        report(f"binary USN hits={cache.hits} tracked={len(cache.current)} fallbacks={cache.fallbacks}")
    if build.header_cache:
        cache = build.header_cache
        if cache.current != cache.previous:
            write_json(cache.path, cache.current)
        journal = build.header_journal
        if journal and cache.current:
            write_json(journal.path, journal.checkpoint())
            report(f"header journal hits={journal.hits} covered={len(journal.deltas)}/{len(journal.drives)} "
                   f"per_file={len(cache.current) + cache.fallbacks - journal.hits}")
        report(f"header USN hits={cache.hits} tracked={len(cache.current)} fallbacks={cache.fallbacks}")


def build_plan(plan_path, notebook, warm, report, file_parent=None, *, editor_allocator=False):
    plan_path = Path(plan_path).resolve()
    plan = json.loads(plan_path.read_text(encoding="utf-8-sig"))
    notebook_link = bind_notebook_cell(plan, *notebook) if notebook else None
    configure_dynamic_crt(plan)
    build = Build(plan_path, plan, warm, report)
    configure_ue_layout(build, plan)
    if editor_allocator:
        build.allocation_plugin = Path(__file__).resolve().parents[2]
    link_nodes = plan.get("links", [])
    validate_names(link_nodes, "link")
    if build.clone_objects and notebook_link:
        raise ValueError("win64_clone is for file plans only")
    lifetime = nullcontext(file_parent)
    if build.clone_objects and file_parent is None:
        from FileClone import FileClone
        lifetime = FileClone()
    with locked_cache(build.cache), lifetime as build.file_parent:
        initialize_caches(build, plan)
        module_report, module_index = prepare_file_inputs(build, plan, notebook_link)
        pch_nodes = plan.get("pch_layers", [])
        layers = build.pch_layers(pch_nodes)
        if notebook_link and plan.get("notebook_warm"):
            cell = next(node for node in plan["objects"] if node.get("_notebook_warm"))
            try:
                build.prepare_checkpoint(pch_nodes, cell["pch"])
            except (OSError, ValueError, KeyError, TypeError) as error:
                build.report(f"warm checkpoint unavailable: {error}")
        objects = build.objects(plan.get("objects", []), layers)
        if module_index is not None:
            from Win64UeImports import resolve_imports
            for node in link_nodes:
                resolve_imports(build, module_index, module_report, node, objects)
        links = {node["id"]: build.link(node, objects) for node in link_nodes}
        save_caches(build)
        if not notebook_link:
            build.save_graph()
    result = {
        "pch_layers": {name: str(path) for name, path in layers.items()},
        "objects": {name: str(path) for name, path in objects.items()},
        "links": {name: {kind: str(path) for kind, path in outputs.items()}
                  for name, outputs in links.items()},
    }
    if "win64_ue_modules" in plan:
        result["ue_modules"] = module_report
    if notebook_link:
        result["notebook_dll"] = str(links[notebook_link]["dll"])
        if build.checkpoint:
            result["notebook_checkpoint"] = str(build.checkpoint)
    return result


def build_server(warm, file_parent=None):
    for line in sys.stdin:
        messages = []
        try:
            request = json.loads(line)
            notebook = None if file_parent else (request["key"], request["source"], request["cache"])
            result = build_plan(request["plan"], notebook, warm, messages.append, file_parent,
                                editor_allocator=request.get("editor_allocator", False))
            result["success"] = True
        except (OSError, ValueError, KeyError, TypeError) as error:
            messages.append(str(error))
            result = {"success": False}
        result["log"] = "\n".join(messages)
        print(json.dumps(result), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path, nargs="?")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--notebook-cell", nargs=3, metavar=("KEY", "SOURCE", "CACHE"),
                      help="Build an independent Notebook cell with the plan's notebook target")
    mode.add_argument("--notebook-server", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--announce-ready", action="store_true", help=argparse.SUPPRESS)
    mode.add_argument("--file-server", action="store_true", help="Build file plans from JSON lines, reusing a compatible Win64 file parent")
    mode.add_argument("--dependencies", action="store_true", help="Show the last successful file plan graph")
    mode.add_argument("--affected", type=Path, action="append", metavar="PATH",
                      help="List affected actions in the last successful file plan")
    options = parser.parse_args()
    if (options.notebook_server or options.file_server) == bool(options.plan):
        parser.error("Specify a build plan, --file-server or --notebook-server")
    warm = WarmCompiler()
    try:
        if options.dependencies or options.affected:
            path = options.plan.resolve()
            build = Build(path, json.loads(path.read_text(encoding="utf-8-sig")), None, print)
            graph = build.load_graph()
            print(json.dumps(affected_actions(graph, options.affected) if options.affected else graph, indent=2))
        elif options.notebook_server:
            if options.announce_ready:
                if sys.version_info < (3, 11):
                    parser.error("UECling requires Python 3.11 or newer")
                print("UECLING_NOTEBOOK_READY", flush=True)
            build_server(warm)
        elif options.file_server:
            from FileClone import FileClone
            with FileClone() as parent:
                build_server(warm, parent)
        else:
            result = build_plan(options.plan, options.notebook_cell, warm, lambda line: print(line, file=sys.stderr))
            print(json.dumps(result, indent=2))
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f"{error}\n")
    finally:
        warm.close()


if __name__ == "__main__":
    main()
