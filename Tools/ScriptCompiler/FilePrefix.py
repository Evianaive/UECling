"""One optional main-file prefix for a serialized Win64 Editor build service."""

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import tempfile
import time

from FileClone import FileClone, readonly_modules


LIMIT = 64 * 1024 * 1024
EXTRA = 65536  # FilePrefix/PrefixSpan.h
REQUEST = "clone.obj.pcm-request"
ERRORS = (OSError, ValueError, KeyError, TypeError, struct.error)
INCLUDE = re.compile(rb'[ \t]*#[ \t]*include[ \t]*(?:"[^"\r\n]+"|<[^>\r\n]+>)[ \t]*(?://.*)?')
IDENTIFIER = re.compile(rb'[ \t]*[a-zA-Z_][a-zA-Z_0-9]*[ \t\r\n]')
EDITOR_GUARD = re.compile(rb'[ \t]*#[ \t]*if[ \t]+WITH_EDITOR[ \t]*(?://.*)?')


def editor_enabled(flags):
    """Require one explicit driver definition. A header can still change it."""
    switches = []
    args = iter(flags)
    for arg in args:
        if arg in ("-D", "-U", "/D", "/U"):
            arg += next(args, "")
        if arg[:2] in ("-D", "-U", "/D", "/U") and arg[2:].partition("=")[0] == "WITH_EDITOR":
            switches.append(arg[1:])
    return switches == ["DWITH_EDITOR=1"]


def boundary(data, flags=()):
    """Nominate a cut. The live Clang lexer must confirm it before use."""
    if len(data) >= LIMIT or b'\0' in data:
        return None
    pos = 3 if data.startswith(b'\xef\xbb\xbf') else 0
    includes = False
    guarded = False
    while pos < min(len(data), 256 * 1024):
        end = data.find(b'\n', pos)
        if end < 0:
            end = len(data)
        line = data[pos:end].removesuffix(b'\r')
        if b'\r' in line or line.rstrip().endswith((b'\\', b'??/')):
            return None
        if INCLUDE.fullmatch(line):
            includes = True
        elif not guarded and EDITOR_GUARD.fullmatch(line) and editor_enabled(flags):
            # Preserve the actual directive and require an include inside it.
            # If an earlier header disabled it, Clang never sees the cut token.
            guarded = True
            includes = False
        elif line.strip() and not line.lstrip().startswith(b'//'):
            first = IDENTIFIER.match(data, pos)
            return data[:first.end()] if includes and first else None
        pos = end + 1
    return None


def method_boundary(data, cuts, previous=None):
    """Only use main-file definitions observed by Clang in this exact source.

    Prefer the last function reached before the previous edit. The lexer in
    the parent must still stop on this very token at a physical file offset.
    """
    opening = boundary(data)
    if not opening:
        return None
    limit = min(len(data), 2 * 1024 * 1024)
    if previous is not None and data != previous:
        # Find the last proven common byte without a Python byte-by-byte scan.
        low, high = 0, min(limit, len(previous))
        while low < high:
            mid = (low + high + 1) // 2
            if previous[:mid] == data[:mid]:
                low = mid
            else:
                high = mid - 1
        limit = low
    for pos in sorted((x for x in cuts if type(x) is int and len(opening) < x < limit), reverse=True):
        first = IDENTIFIER.match(data, pos)
        if not first or first.end() > limit:
            continue
        if data[data.rfind(b'\n', 0, pos)+1:pos].strip():
            continue
        prefix = data[:first.end()]
        # Do not suspend inside preprocessing branches, line remaps or macros.
        if (re.search(rb'(?m)^[ \t]*#', prefix[len(opening):]) or b'\\\n' in prefix
                or b'\\\r\n' in prefix or b'??/' in prefix):
            continue
        return prefix
    return opening


def require(ok, cause):
    if not ok:
        raise ValueError(cause)


def read_stable(path):
    # A writer can coalesce USN records until it closes. Do not take a
    # baseline or accept a result while an editable input is open for write.
    from BinaryUsn import kernel, open_read
    handle = open_read(path, 1)
    try:
        return path.read_bytes()
    finally:
        kernel.CloseHandle(handle)


def journal(drive, cursor=None):
    from HeaderJournal import volume_delta
    stamp, changes = volume_delta(drive, cursor)
    require(cursor is None or changes is not None, f"journal gap on {drive}")
    return stamp, changes


def missing(path):
    try:
        path.lstat()
    except FileNotFoundError:
        return True
    return False


def absolute(name):
    path = Path(name)
    require(path.is_absolute() and len(path.drive) == 2 and '..' not in path.parts,
            f"ambiguous input {name}")
    return path


def implicit_roots(drives, directory, environment):
    # The Worker receives an explicit environment. A bare non-current drive
    # resolves to its root only if Windows has no per-drive "=D:" directory.
    if environment is None:
        return frozenset()
    assigned = {name[1:].upper() for name in environment if name.startswith("=")}
    return frozenset(d.upper() for d in drives if re.fullmatch(r"[A-Za-z]:", d)
                     and d.upper() != directory.drive.upper() and d.upper() not in assigned)


def observed_paths(names, directory, roots):
    # Some Clang probes report both "D:" and "D:\" when the editor is
    # running on another volume. Require an actual positive root probe too.
    aliases = {".": directory, directory.drive.upper(): directory}
    if roots:
        probed = {s.upper() for s in names if len(s) == 3}
        for drive in roots:
            if drive + "\\" in probed or drive + "/" in probed:
                aliases[drive] = Path(drive + "\\")
    for name in names:
        if len(name) <= 2 and name.upper() in aliases:
            yield aliases[name.upper()]
        else:
            yield absolute(name)


class Guard:
    """Track actual reads, failed lookups and ancestors from before preparation.

    No persisted journal state. Any gap drops this optimization. The ordinary
    action still validates its own PCM, tool and dependency generations.
    """
    def __init__(self, recipe, folder, cursors):
        from BuildIncremental import dependency_names
        record = json.loads((folder / "clone.obj.inputs").read_bytes())
        require(record["version"] == 1, "unsupported input receipt")
        files = {absolute(p) for p in dependency_names(folder / "preamble.d")}
        require({recipe.source, recipe.header} <= files, "incomplete prefix inputs")
        require(files <= recipe.deps, "unexpected header at preparation")
        files.update(observed_paths(record["paths"], recipe.directory, getattr(recipe, "roots", ())))
        files.update(recipe.tools)
        files.discard(recipe.source)
        absent = set()
        for miss in record["misses"]:
            require(miss["error"] == errno.ENOENT, "ambiguous negative probe")
            absent.add(absolute(miss["path"]))
        require(not files.intersection(absent) and recipe.source not in absent,
                "inconsistent prefix input")
        self.cursors = cursors
        self.nodes = {d: {} for d in cursors}
        self.dirs = {d: {} for d in cursors}
        self.mutable = {}
        self.counts = len(files), len(absent)
        seen = {}

        def observe(path, optional=False):
            if path not in seen:
                try:
                    entry = path.lstat()
                except FileNotFoundError:
                    if optional:
                        return None
                    raise
                drive = path.drive
                require(drive in cursors and entry.st_dev == cursors[drive][2]
                        and 0 < entry.st_ino < 2**64
                        and not (entry.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT),
                        f"unsupported path {path}")
                seen[path] = entry
                self.nodes[drive][entry.st_ino] = path
                if path != path.parent:
                    observe(path.parent)
            return seen[path]

        for path in files:
            info = observe(path)
            if (not stat.S_ISDIR(info.st_mode) and path.suffix.lower() not in (".pcm", ".exe", ".dll")
                    and path.is_relative_to(recipe.directory)):
                self.mutable[path] = hashlib.sha256(read_stable(path)).digest()
        for path in absent:
            require(missing(path), f"lookup changed {path}")
            # USN reports the immediate parent's ID. Watching a leaf under a
            # missing directory would lose future events after that directory
            # appeared and the journal cursor advanced past its creation.
            candidate = path
            while (info := observe(candidate.parent, True)) is None:
                candidate = candidate.parent
                require(candidate != candidate.parent, "missing volume")
            self.dirs[candidate.drive].setdefault(info.st_ino, set()).add(candidate)
        self.check()

    def check(self, *, observations=None):
        # The baseline and the class-scope parent can observe a header in
        # the same verification pass. Require agreement with both snapshots
        # while opening its bytes only once. Journal cursors stay independent.
        for path, expected in self.mutable.items():
            if observations is None or path not in observations:
                actual = hashlib.sha256(read_stable(path)).digest()
                if observations is not None:
                    observations[path] = actual
            else:
                actual = observations[path]
            require(actual == expected, f"header changed {path}")
        updated = {}
        for drive, old in self.cursors.items():
            stamp, (files, parents) = journal(drive, old)
            changed = files.intersection(self.nodes[drive])
            if changed:
                raise ValueError(f"input changed {self.nodes[drive][next(iter(changed))]}")
            for key in parents.intersection(self.dirs[drive]):
                for path in self.dirs[drive][key]:
                    require(missing(path), f"new include candidate {path}")
            updated[drive] = stamp
        self.cursors = updated


@dataclass
class Recipe:
    source: Path
    directory: Path
    worker: Path
    header: Path
    key: tuple
    deps: frozenset
    tools: frozenset
    trace: bool
    fixed: bytes
    capacity: int
    request: bytes = b''
    roots: frozenset = frozenset()


class Changed(RuntimeError):
    """Do not retry on top of a build's now stale dependency decisions."""


class Ticket:
    def __init__(self, slot, guard, source, edit):
        self.slot = slot
        self.guard = guard
        self.source = source
        self.edit = edit

    def verify(self):
        try:
            self.guard.check()
            require(read_stable(self.source) == self.edit, "main file changed")
        except ERRORS as error:
            self.slot.close()
            raise Changed(f"Input changed during prefix compilation of {self.source}: {error}") from error


def finish_preparation(process, session, recipe, cursors, started):
    # The background thread never sees the build, action cache or Editor.
    path = session / "ready"
    while not path.is_file():
        require(process.poll() is None, f"worker exit {process.returncode}")
        require(time.perf_counter() - started < 30, "prefix preparation timeout")
        time.sleep(.005)
    pid, native = path.read_text("utf8").split()
    require(int(pid) == process.pid, "invalid prefix parent")
    guard = Guard(recipe, session, cursors)
    ms = (time.perf_counter() - started) * 1000
    detail = (f"pid={pid} native_ms={native} prepare_ms={ms:.3f} "
              f"tracked={guard.counts[0]} negative={guard.counts[1]} editable={len(guard.mutable)}")
    return guard, detail


def request_bytes(folder):
    path = folder / REQUEST
    return path.read_bytes() if path.is_file() else b""


class PrefixService:
    """One additional, low-priority parent per service. Never a second OBJ job."""
    def __init__(self):
        self.executor = ThreadPoolExecutor(1, thread_name_prefix="FilePrefix")
        self.client = None
        self.active = None
        self.future = None
        self.guard = None
        self.notice = None
        self.spool = None
        self.unsupported = None
        self.formal_only = set()
        self.candidates = {}
        self.costs = {}
        self.last_edit = None

    def retire(self):
        if self.client:
            self.client.close()
        if self.spool:
            # The background validator may still be closing its receipt.
            spool, self.spool = self.spool, None
            if self.future and not self.future.done():
                self.future.add_done_callback(lambda _: spool.cleanup())
            else:
                spool.cleanup()
        self.client = self.active = self.future = self.guard = None

    def close(self):
        self.retire()
        self.executor.shutdown(wait=True, cancel_futures=True)

    def begin(self, build):
        self.candidates.clear()
        self.costs.clear()
        self.formal_only.clear()
        if self.notice:
            build.report(self.notice)
            self.notice = None
        if not self.client:
            return
        proc = self.client.process
        if not proc or proc.poll() is not None:
            if proc and proc.returncode == 64:
                self.unsupported = self.active.worker, self.active.key[4][str(self.active.worker)]
            build.report(f"file prefix expired {self.active.source.name} exit={proc and proc.returncode}")
            self.retire()
        elif not self.future.done() and not (self.client.session / "ready").is_file():
            # Compilation has priority over this single unclaimed parent.
            # It has no child and has never received a translation unit job.
            proc.kill()
            proc.wait()
            self.retire()
            build.report("file prefix preparation preempted by next build")
        elif self.guard is None and self.future.done():
            try:
                self.guard, detail = self.future.result()
                build.report(f"file prefix ready {self.active.source.name} {detail}")
            except ERRORS as error:
                build.report(f"file prefix unavailable {self.active.source.name}: {error}")
                self.retire()

    def observe(self, build, worker, header, flags, inventory, source, deps, *, previous_digest=None):
        # Called only after the authoritative OBJ lookup has missed, and
        # either the early or ordinary compile has returned an accepted TU.
        if (not deps or not source.is_relative_to(build.script_root) or source.suffix.lower() != ".cpp"
                or source.name.endswith(".generated.cpp") or not readonly_modules(flags)
                or "-gcodeview" not in flags or not getattr(build, "typed_clones", False)):
            return
        # An unrelated header change can rebuild an otherwise untouched TU.
        # Do not let it evict the one deep parent the user was editing. This
        # hint never authorizes a clone. Dispatch still checks all inputs.
        if (self.active and self.active.source != source and previous_digest
                and os.environ.get("UECLING_DEEP_PREFIX") == "1"
                and build.hashes.get(str(source)) == previous_digest):
            return
        self.candidates[source] = (worker, header, flags, inventory, frozenset(deps))

    def cost(self, source, milliseconds):
        # A hint for scheduling only. A provisional result never nominates
        # a source until observe() sees an accepted OBJ for the same file.
        try:
            elapsed = float(milliseconds)
        except (TypeError, ValueError):
            return
        if 0 < elapsed < float("inf"):
            self.costs[source] = elapsed

    def choose(self, deep):
        if len(self.candidates) == 1:
            return next(iter(self.candidates))
        # A small edit can touch two implementations at once. Keep exactly
        # one speculative parent. Its warm timing is not a fair estimate of
        # the cold alternative, so do not oscillate between files.
        if deep and 1 < len(self.candidates) <= 3:
            if self.active and self.active.source in self.candidates:
                return self.active.source
            if self.candidates.keys() <= self.costs.keys():
                return max(self.candidates, key=self.costs.get)
        return None

    def schedule(self, build):
        # Called after result.ready. No I/O on an OBJ hit or a bulk build.
        deep = os.environ.get("UECLING_DEEP_PREFIX") == "1"
        source = self.choose(deep)
        if source is None:
            return
        worker, header, flags, inventory, deps = self.candidates.pop(source)
        multiple = bool(self.candidates)
        self.candidates.clear()
        try:
            if self.active and self.active.source == source and self.client.process and not deep:
                return
            data = read_stable(source)
            fixed = boundary(data, flags)
            if deep and (reload := getattr(build, "script_reload", None)):
                previous = self.last_edit[1] if self.last_edit and self.last_edit[0] == source else None
                # Without an edit history, a multi-file change gives no
                # reason to assume that only the final function was edited.
                if previous is not None or not multiple:
                    # Deep cuts still reject all conditionals. Keep a verified
                    # Editor opening at the first declaration in that case.
                    fixed = method_boundary(data, reload.cuts.get(source, ()), previous) or fixed
                self.last_edit = (source, data) if len(data) < LIMIT else None
                if (fixed and self.active and self.active.source == source and self.client.process
                        and self.active.fixed == fixed):
                    return
            if not fixed or hashlib.sha256(data).hexdigest() != build.hashes.get(str(source)):
                return
            snapshot = build.snapshot([worker, header, *build.global_inputs])
            if self.unsupported == (worker, snapshot[str(worker)]):
                return
            key = (build.cache, build.directory, flags, inventory, snapshot, True)
            trace = build.environment.get("UECLING_TRACE_INCLUDES") == "1"
            tools = {Path(p) for p in snapshot}
            for arg in flags:
                if arg.startswith(("-fmodule-file=", "-fmodule-map-file=")):
                    tools.add(absolute(arg.rsplit("=", 1)[1]))
            recipe = Recipe(source, build.directory, worker, header, key, deps, frozenset(tools),
                            trace, fixed, len(data) + EXTRA)
            self.retire()
            self.prepare(build, recipe)
        except ERRORS as error:
            self.retire()
            self.notice = f"file prefix skipped {source.name}: {error}"

    def prepare(self, build, recipe):
        from BuildIncremental import write_clone_response
        self.active = recipe
        client = self.client = FileClone()
        client.key = recipe.key
        client.pcm_supported = True
        root = build.cache / "file-parents"
        root.mkdir(parents=True, exist_ok=True)
        self.spool = tempfile.TemporaryDirectory(prefix="prefix-", dir=root, ignore_cleanup_errors=True)
        session = client.session = Path(self.spool.name)
        require(session.resolve().parent == root.resolve(), "unexpected prefix directory")
        (session / "anchor.cpp").touch()
        (session / "prefix.size").write_text(str(len(recipe.fixed)), encoding="ascii")
        (session / "prefix.sha256").write_text(build.hashes[str(recipe.source)], encoding="ascii")
        write_clone_response(session / "worker.rsp", [*recipe.key[2], "-c"])
        if cache := getattr(build, "pcm_companions", None):
            # Re-read the committed binding index. A first compile may
            # have learned a provider that subsequent jobs will consume.
            cache.begin(client, recipe.source, session)
            cache.pending.pop(session, None)
            recipe.request = request_bytes(session)
        start = time.perf_counter()
        drives = {p.drive for p in recipe.deps | recipe.tools}
        recipe.roots = implicit_roots(drives, recipe.directory, build.environment)
        cursors = {d: journal(d)[0] for d in drives}
        command = [recipe.worker, session, recipe.header, str(os.getpid()), "120000",
                   "--file-prefix-v1", recipe.source]
        with (session / "parent.log").open("wb") as log:
            client.process = subprocess.Popen(
                command, cwd=build.directory, env=build.environment, stdin=subprocess.DEVNULL,
                stdout=log, stderr=subprocess.STDOUT,
                creationflags=subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS)
        self.future = self.executor.submit(finish_preparation, client.process, session, recipe, cursors, start)
        self.notice = f"file prefix scheduled {recipe.source.name} bytes={len(recipe.fixed)} session={session}"

    def dispatch(self, slot, build, source, folder):
        if not self.active or source != self.active.source or self.guard is None:
            return None
        recipe = self.active
        start = time.perf_counter()
        try:
            require(slot.key == recipe.key and str(source) == str(recipe.source), "compile environment")
            if getattr(recipe, "roots", None):
                require(recipe.roots == implicit_roots(recipe.roots, recipe.directory, build.environment),
                        "drive directory changed")
            require((build.environment.get("UECLING_TRACE_INCLUDES") == "1") == recipe.trace, "trace mode")
            require(request_bytes(folder) == recipe.request, "PCM companion plan")
            require(self.client.process and self.client.process.poll() is None, "parent exited")
            data = read_stable(source)
            require(len(data) <= recipe.capacity and data.startswith(recipe.fixed), "prefix or capacity")
            require(b'\0' not in data, "binary input")
            require(hashlib.sha256(data).hexdigest() == build.hashes.get(str(source)), "source digest")
            self.guard.check()
            (self.client.session / "edit.sha256").write_text(build.hashes[str(source)], encoding="ascii")
            ticket = Ticket(self.client, self.guard, source, data)
            self.client.dispatch(source, folder)
        except ERRORS as error:
            build.report(f"file prefix miss {source.name}: {error}")
            # Discovery is about to establish the new dependencies. A
            # speculative compile using the old recipe can only waste work.
            self.formal_only.add(source)
            self.retire()
            return None
        build.report(f"file prefix dispatched {source.name} pid={self.client.process.pid} bytes={len(recipe.fixed)} "
                     f"check_ms={(time.perf_counter()-start)*1000:.3f}")
        return ticket
