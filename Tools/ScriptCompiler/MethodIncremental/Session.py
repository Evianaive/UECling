"""Optional Win64 method OBJ producer for one immutable PCM generation.

A session is single-owner. Call verify() again immediately before adopting an
answer. Failed attempts never mutate an active runtime table or base object.
"""
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import time
from types import SimpleNamespace

from BuildIncremental import DEP_TARGET, dependency_names
from FilePrefix import Guard, implicit_roots, journal, missing, observed_paths, read_stable
from BinaryReadSession import BinaryReadSession
from .HotParent import Parent
from .Source import Fallback, Scope, require


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inputs(folder):
    return {Path(name) for name in dependency_names(folder / "preamble.d")}


class ContentGuard:
    """No journal or USN privilege. Verify all positive and negative inputs."""

    def __init__(self, binaries):
        self.binaries = binaries
        self.files = {}
        self.directories = set()
        self.absent = set()

    def append(self, recipe, folder):
        # A refused hot parent must not leak a half-observed set of paths
        # into the still usable disk fallback.
        trial = ContentGuard(self.binaries)
        trial.files.update(self.files)
        trial.directories.update(self.directories)
        trial.absent.update(self.absent)
        trial._load(recipe, folder)
        self.files, self.directories, self.absent = trial.files, trial.directories, trial.absent

    def _load(self, recipe, folder):
        record = json.loads((folder / "clone.obj.inputs").read_bytes())
        require(record["version"] == 1, "missing input observation")
        names = {Path(p) for p in record["paths"]} | recipe.tools | recipe.deps
        names.discard(recipe.source)
        for path in names - self.files.keys() - self.directories:
            require(path.is_absolute() and ".." not in path.parts, "drive-relative input")
            info = path.lstat()
            require(not info.st_file_attributes & stat.FILE_ATTRIBUTE_REPARSE_POINT, "indirect input")
            if stat.S_ISDIR(info.st_mode):
                self.directories.add(path)
            else:
                self.files[path] = self.binaries.digest(path, digest)
        for entry in record["misses"]:
            path = Path(entry["path"])
            require(entry["error"] == errno.ENOENT and path.is_absolute() and ".." not in path.parts,
                    "ambiguous negative lookup")
            self.absent.add(path)
        require(self.absent.isdisjoint(self.files) and self.absent.isdisjoint(self.directories),
                "contradictory input receipt")
        self.check()

    def check(self):
        for p in self.directories:
            require(p.is_dir(), f"directory changed {p}")
        for p in self.absent:
            require(missing(p), f"new include candidate {p}")
        for p, previous in self.files.items():
            require(self.binaries.digest(p, digest) == previous, f"input changed {p}")


def cursors(cwd, args, paths):
    drives = {p.drive.upper() for p in [cwd, *paths]}
    drives.update(d.upper() for d in re.findall(r"([A-Za-z]:)[/\\]", args))
    try:
        return {drive: journal(drive)[0] for drive in drives}
    except (OSError, ValueError):
        return {}


@dataclass(frozen=True)
class Output:
    slot: str
    path: Path
    sha256: str
    companion: "Output | None" = None


@dataclass(frozen=True)
class Revision:
    source: bytes
    objects: tuple
    compiled: tuple
    cached: tuple
    samples: tuple = ()

    @property
    def link_objects(self):
        """All patch inputs, including a companion when an active method uses one."""
        return self.objects + tuple(dict.fromkeys(o.companion for o in self.objects if o.companion))


class InputsChanged(Fallback):
    """The old dependency or snapshot proof is no longer valid."""


class Session:
    """The owning build service supplies a validated, read-only environment.

    Flags are a trusted Windows clang response, without source/output, ending
    in -c. Any change to that recipe or the validated PCM generation needs a
    fresh session. The ordinary TU remains the recovery path.
    """

    def __init__(self, tool, flags, source, directory, *, watch=(), use_journal=True,
                 observers=False, cwd=None, jobs=1, clone_worker=None, learn=True, companions=True,
                 environment=None, _resume=None):
        require(type(jobs) is int and jobs >= 1, "positive worker budget required")
        self.job_limit = jobs
        self.tool = Path(tool).resolve(strict=True)
        self.flags = Path(flags).resolve(strict=True)
        self.source = Path(source).resolve(strict=True)
        self.cwd = Path(cwd or self.source.parent).resolve(strict=True)
        self.root = Path(directory).resolve()
        self.root.mkdir(parents=True, exist_ok=False)
        self.controls = {self.tool, self.flags, *(Path(p).resolve(strict=True) for p in watch)}
        self.environment = {k: v for k, v in (environment if environment is not None else os.environ).items()
                            if not k.startswith("UECLING_METHOD_")}
        self.args = self.flags.read_text(encoding="utf-8-sig").strip()
        require(self.args.startswith("clang ") and self.args.endswith(" -c"), "expected clang flags ending in -c")
        require(not re.search(r"(?:^|\s)(?:@|-include-pch|-fimplicit-modules|-fmodules-cache-path"
                              r"|-fno-validate-pch|-fno-modules-validate-system-headers|-o\s|-M(?:D|MD|F|T)\b)",
                              self.args), "unsupported or mutable environment")
        if "-fmodule-file=" in self.args:
            require("-fno-implicit-modules" in self.args, "explicit PCM bindings required")
        self.guard = []
        self.serial = 0
        self.cache = {}
        self.contract = self.root / "bindings.tsv"
        self.ast = self.root / "scope.ast"
        self.base = self.root / "base" / "clone.obj"
        self.jobs = []
        self.use_journal = use_journal
        self.observe = observers
        self.binaries = BinaryReadSession(limit=64, minimum=1)
        self.direct = ContentGuard(self.binaries)
        self.hot = self.promoted = self.future = self.pool = None
        self.clone_worker = None
        self.learning = learn
        self.companions = companions
        self.history = {}
        self.last_revision = None
        self.seed = None
        if clone_worker is not False and "-fmodule-file=" in self.args:
            candidate = clone_worker or self.tool.with_name("UEClingFileCompileCloneWorker.exe")
            if Path(candidate).is_file():
                self.clone_worker = Path(candidate).resolve(strict=True)
                self.controls.add(self.clone_worker)
        self.closed = False
        try:
            self._prepare(_resume)
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.closed:
            return
        self.closed = True
        if self.hot:
            self.hot.close()
        if self.pool:
            self.pool.shutdown(wait=True, cancel_futures=True)
        if self.future and not self.future.cancelled() and self.future.exception() is None:
            self.future.result().close()
        if self.promoted:
            self.promoted.close()
        self.binaries.close()

    def __enter__(self):
        return self

    def __exit__(self, *unused):
        self.close()

    def _invoke(self, folder, src, out, options, *, capture=False, extra=()):
        folder.mkdir(exist_ok=True)
        args = list(extra)
        if capture:
            args += ["-MD", "-MV", "-MT", DEP_TARGET[:-1], "-MF", (folder / "preamble.d").as_posix()]
            options["CAPTURE"] = "1"
        cmd = self.args + " " + subprocess.list2cmdline([*args, src.as_posix(), "-o", out.as_posix()])
        rsp = folder / "compile.rsp"
        rsp.write_text(cmd + "\n", encoding="utf8")
        env = self.environment.copy()
        env.update({"UECLING_METHOD_" + key: str(value) for key, value in options.items()})
        t = time.perf_counter()
        p = subprocess.run([self.tool, "@" + str(rsp)], env=env, cwd=self.cwd,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120,
                           creationflags=subprocess.CREATE_NO_WINDOW)
        elapsed = round((time.perf_counter() - t) * 1000, 3)
        log = folder / "compile.log"
        log.write_bytes(p.stdout)
        self.jobs.append(dict(job=folder.name, ms=elapsed, status=p.returncode, log=str(log)))
        require(not p.returncode and out.is_file(), f"method compiler rejected input, see {log}")
        return p.stdout.decode("utf8", "replace")

    def _compile_base(self, src, tag):
        folder = self.root / tag
        output = folder / "clone.obj"
        index = folder / "methods.tsv"
        options = dict(CONTRACT=self.contract.as_posix(), INDEX=index.as_posix())
        extra = []
        if tag == "base":
            options["BASE_REUSE"] = "all"
            if self.observe:
                options["OBSERVE"] = "1"
        else:
            options.update(WRITE_AST=self.ast.as_posix(), PLAIN="1")
            extra = ["-iquote", self.source.parent.as_posix()]
        before = cursors(self.cwd, self.args, [src, *self.controls]) if self.use_journal else {}
        log = self._invoke(folder, src, output, options, capture=True, extra=extra)
        deps, evidence = self._guard_inputs(src, folder, before)
        # The file worker's collector lists imported PCMs in preamble.d.
        # Clang -MD only lists their headers. Require an actual VFS hit in
        # the same, guarded base compilation for every additional PCM.
        deps = deps | {Path(p) for p in evidence[1] if p.lower().endswith(".pcm")}
        return index.read_text(encoding="utf8"), log, deps - {src}

    def _guard_inputs(self, src, folder, before, *, replay=False):
        # Win32 root-relative probes (e.g. /SDKSettings.json) bind to the
        # worker's fixed current volume, never the controlling Python cwd.
        receipt = folder / "clone.obj.inputs"
        record = json.loads(receipt.read_bytes())

        def bind(name):
            path = Path(name)
            if path.root and not path.drive:
                return str(self.cwd / path)
            return name

        paths = [bind(p) for p in record["paths"]]
        roots = implicit_roots({Path(p).drive for p in paths}, self.cwd, self.environment)
        record["paths"] = [str(p) for p in observed_paths(paths, self.cwd, roots)]
        for miss in record["misses"]:
            miss["path"] = bind(miss["path"])
        receipt.write_text(json.dumps(record), encoding="utf8")
        deps = inputs(folder)
        require(src in deps and all(p.is_absolute() for p in deps), "invalid dependency list")
        recipe = SimpleNamespace(directory=self.cwd, source=src, header=src, deps=deps, tools=self.controls)
        evidence = (deps, set(record["paths"]), {(m["path"], m["error"]) for m in record["misses"]})
        if replay:
            require(all(new <= old for new, old in zip(evidence, self.evidence)),
                    "replay consulted an input outside the original class scope")
        elif before:
            self.guard.append(Guard(recipe, folder, before))
        else:
            self.direct.append(recipe, folder)
            if self.direct not in self.guard:
                self.guard.append(self.direct)
        return deps, evidence

    def _prepare(self, resume):
        current = read_stable(self.source)
        controls = {p: digest(p) for p in self.controls}
        if resume:
            from .Recovery import restore_base
            initial, index, log, deps = restore_base(self, resume)
        else:
            initial = current
            index, log, deps = self._compile_base(self.source, "base")
        self.dependencies = frozenset(deps | {self.source})
        self.scope = Scope(initial, index, log)
        if resume:
            self.scope.split(current)
        # No declarations or macros from below the owner are visible when
        # recompiling an in-class method. Only use immutable scope snapshots.
        snap = self.root / "scope.cpp"
        snap.write_bytes(self.scope.prefix)
        if self.clone_worker:
            parent = Parent(self, self.root / "primary")
            before = cursors(self.cwd, self.args, [self.source, *self.controls]) if self.use_journal else {}
            try:
                other = parent.start(self.scope.prefix)
                require(other == index and inputs(parent.session) - {self.source} <= deps,
                        "method clone scope mismatch")
                _, self.evidence = self._guard_inputs(self.source, parent.session, before)
                self.primary_index = index
                self.hot = parent
                self.jobs.append(parent.stats)
            except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
                parent.close()
                self.jobs.append(dict(kind="snapshot-fallback", reason=str(exc)))
        if not self.hot:
            require(not resume, "could not restore a compatible parent")
            other, _, earlier = self._compile_base(snap, "scope")
            require(other == index and earlier <= deps, "scope context differs from actual translation unit")
        self.slots = {}
        for line in self.contract.read_text(encoding="utf8").splitlines():
            fields = line.split("\t")
            if fields[0] == "slot":
                require(len(fields) == 5 and re.fullmatch("[0-9a-f]{32}", fields[3]), "invalid slot")
                self.slots[fields[1]] = fields[3]
        require(self.slots.keys() == self.scope.methods.keys() and
                len(set(self.slots.values())) == len(self.slots), "binding mismatch")
        self.pins = {p: digest(p) for p in (snap, self.contract, self.base)}
        if resume:
            require(self.pins[self.base] == resume[0]["base"], "baseline object changed during restart")
        if not self.hot:
            self.pins[self.ast] = digest(self.ast)
        require(controls == {p: digest(p) for p in self.controls}, "tool or recipe changed")
        self.verify(Revision(current, (), (), ()))

    def verify(self, revision):
        require(not self.closed, "session closed")
        require(read_stable(self.source) == revision.source, "a newer source revision exists")
        try:
            observations = {}  # Never retained across compile, link or publish boundaries.
            for proof in self.guard:
                if isinstance(proof, Guard):
                    proof.check(observations=observations)
                else:
                    proof.check()
            for path, expected in self.pins.items():
                require(digest(path) == expected, f"changed snapshot {path}")
            for obj in revision.link_objects:
                require(digest(obj.path) == obj.sha256, f"changed method object {obj.path}")
        except (OSError, ValueError) as exc:
            raise InputsChanged(str(exc)) from exc

    def _ensure_primary(self):
        # File workers self-retire after inactivity. A new process must
        # reproduce the exact immutable scope, under the original proof.
        try:
            self.hot.check()
            return
        except (OSError, ValueError):
            self.hot.close()
        fresh = Parent(self, self.root / f"primary-{self.serial:05}")
        try:
            require(fresh.start(self.scope.prefix) == self.primary_index, "new parent changed method index")
            _, evidence = self._guard_inputs(self.source, fresh.session, {}, replay=True)
            require(evidence == self.evidence, "new parent changed scope dependencies")
        except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
            fresh.close()
            raise InputsChanged(f"method parent needs a new baseline: {exc}") from exc
        self.hot = fresh
        self.jobs.append(fresh.stats)

    def _prepare_replay(self, sample):
        # Only this thread owns the candidate until the future completes. It
        # must not advance the active guard's journal or close its binary files.
        directory = self.root / f"learn-{self.serial:05}"
        directory.mkdir()
        parent = Parent(self, directory / "replay")
        try:
            method = self.scope.methods[sample.pattern.name]
            prefix = self.scope.prefix[:method.body] + sample.body + self.scope.prefix[method.end:]
            edit = sample.revision.read_bytes()
            require(edit == self.scope.source[:method.body] + sample.body + self.scope.source[method.end:],
                    "not an isolated accepted method")
            index = parent.start(prefix)
            rows = [row.split("\t") for row in index.splitlines()]
            require(all(len(r) == 8 for r in rows) and [(r[0], r[1], r[7]) for r in rows] ==
                    [(m.owner, m.name, m.kind) for m in self.scope.methods.values()],
                    "replayed different methods")
            self._guard_inputs(self.source, parent.session, {}, replay=True)
            parent.pattern = sample.pattern
            target = parent.session / "probe"
            target.mkdir()
            _, stats, _ = parent.compile(target, sample.revision, edit, method, sample.body,
                                         sample.slot, learn=self.companions)
            require(stats["instantiations"] < sample.count, "replay did not reduce instantiation work")
            parent.stats.update(probe=stats, slot=sample.slot)
            return parent
        except BaseException:
            parent.close()
            raise

    def accepted(self, revision):
        """Only feed successful deliveries to the background policy, never a rejected link."""
        if (self.closed or not self.learning or not self.hot or self.pool or self.promoted or
                revision is not self.last_revision or len(revision.samples) != 1 or len(revision.objects) != 1):
            return
        sample = revision.samples[0]
        previous = self.history.get(sample.pattern)
        if len(self.history) >= 16 and previous is None:
            self.history.pop(next(iter(self.history)))
        self.history[sample.pattern] = sample
        if not previous or previous.body == sample.body or previous.count != sample.count:
            return
        # Publication has already succeeded. Resource pressure in this
        # optional step can only cost us the optimization.
        try:
            self.pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="method-replay")
            self.future = self.pool.submit(self._prepare_replay, sample)
        except (RuntimeError, OSError) as exc:
            if self.pool:
                self.pool.shutdown(wait=False, cancel_futures=True)
            self.pool = None
            self.jobs.append(dict(kind="replay-deferred", reason=str(exc)))

    def _poll(self):
        if self.future and self.future.done():
            future, self.future = self.future, None
            try:
                parent = future.result()
                parent.check()
                self.promoted = parent
                self.jobs.append(parent.stats)
            except Exception as exc:
                if future.exception() is None:
                    future.result().close()
                self.jobs.append(dict(kind="replay-rejected", reason=str(exc)))
                self.learning = False
            finally:
                self.pool.shutdown(wait=False)
                self.pool = None

    def update(self, *, defer_accept=False):
        require(not self.closed, "session closed")
        edit = read_stable(self.source)
        parts = self.scope.split(edit)
        self.verify(Revision(edit, (), (), ()))
        self._poll()
        self.serial += 1
        folder = self.root / f"edit-{self.serial:05}"
        folder.mkdir()
        source = folder / self.source.name
        source.write_bytes(edit)
        requested = {key: (key, m.line, body) for key, (m, body) in parts.items()
                     if body != self.scope.initial[key][1]}
        for stamp in requested.values():
            previous = self.cache.get(stamp)
            if previous:
                try:
                    intact = digest(previous.path) == previous.sha256
                    if previous.companion:
                        intact &= digest(previous.companion.path) == previous.companion.sha256
                except OSError:
                    intact = False
                if not intact:
                    del self.cache[stamp]
        built = tuple(q for q, stamp in requested.items() if stamp not in self.cache)
        cached = tuple(q for q in requested if q not in built)
        samples = []

        def compile_one(q):
            m, body = parts[q]
            target = folder / self.slots[q]
            target.mkdir()
            if self.hot:
                def clone(parent, destination):
                    obj, row, sample = parent.compile(destination, source, edit, m, body, self.slots[q])
                    self.jobs.append(row)
                    extra = None
                    if row["hits"]:
                        path = parent.companion
                        extra = Output(self.slots[q], path, parent.pins[path])
                    if parent is self.hot and sample:
                        samples.append(sample)
                    return Output(self.slots[q], obj, digest(obj), extra)

                if self.promoted and self.promoted.pattern.matches(m, body):
                    try:
                        return clone(self.promoted, target)
                    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
                        self.jobs.append(dict(kind="replay-fallback", reason=str(exc)))
                        self.promoted.close()
                        self.promoted = None
                        target = target / "retry"
                        target.mkdir()
                self._ensure_primary()
                return clone(self.hot, target)
            fragment = target / "fragment.cpp"
            fragment.write_bytes(m.fragment(self.scope.source, body, source))
            obj = target / "member.obj"
            log = self._invoke(target, fragment, obj, {
                "CONTRACT": self.contract.as_posix(), "REOPEN_MEMBER": q,
                "EDITED_SOURCE": source.as_posix(),
                "EDITED_MD5": hashlib.md5(edit, usedforsecurity=False).hexdigest(),
            }, extra=("-include-pch", self.ast.as_posix()))
            require("source-sensitive " not in log, "source-sensitive macro in replacement")
            require(f"patch {q} id={self.slots[q]}" in log, "missing method transfer")
            return Output(self.slots[q], obj, digest(obj))

        # Each new method has its own process, temporary files, and output.
        # Never populate the cache from a partially failed batch.
        if not self.hot and len(built) > 1 and self.job_limit > 1:
            with ThreadPoolExecutor(max_workers=min(len(built), self.job_limit)) as pool:
                produced = list(pool.map(compile_one, built))
        else:
            produced = [compile_one(q) for q in built]
        staged = {requested[q]: obj for q, obj in zip(built, produced)}
        objects = tuple(staged[key] if key in staged else self.cache[key] for key in requested.values())
        result = Revision(edit, objects, built, cached, tuple(samples))
        self.verify(result)
        self.cache.update(staged)
        self.last_revision = result
        if not defer_accept:
            self.accepted(result)
        return result
