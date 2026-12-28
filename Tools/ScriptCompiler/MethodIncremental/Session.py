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
from FilePrefix import Guard, journal, missing, read_stable
from BinaryReadSession import BinaryReadSession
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


@dataclass(frozen=True)
class Revision:
    source: bytes
    objects: tuple
    compiled: tuple
    cached: tuple


class InputsChanged(Fallback):
    """The old dependency or snapshot proof is no longer valid."""


class Session:
    """The owning build service supplies a validated, read-only environment.

    Flags are a trusted Windows clang response, without source/output, ending
    in -c. Any change to that recipe or the validated PCM generation needs a
    fresh session. The ordinary TU remains the recovery path.
    """

    def __init__(self, tool, flags, source, directory, *, watch=(), use_journal=True,
                 observers=False, cwd=None, jobs=1):
        require(type(jobs) is int and jobs >= 1, "positive worker budget required")
        self.job_limit = jobs
        self.tool = Path(tool).resolve(strict=True)
        self.flags = Path(flags).resolve(strict=True)
        self.source = Path(source).resolve(strict=True)
        self.cwd = Path(cwd or self.source.parent).resolve(strict=True)
        self.root = Path(directory).resolve()
        self.root.mkdir(parents=True, exist_ok=False)
        self.controls = {self.tool, self.flags, *(Path(p).resolve(strict=True) for p in watch)}
        self.environment = {k: v for k, v in os.environ.items()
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
        self.closed = False
        try:
            self._prepare()
        except BaseException:
            self.close()
            raise

    def close(self):
        self.closed = True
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
        # Win32 root-relative probes (e.g. /SDKSettings.json) bind to the
        # worker's fixed current volume, never the controlling Python cwd.
        receipt = folder / "clone.obj.inputs"
        record = json.loads(receipt.read_bytes())

        def bind(name):
            path = Path(name)
            if path.root and not path.drive:
                return str(self.cwd / path)
            return name

        record["paths"] = [bind(p) for p in record["paths"]]
        for miss in record["misses"]:
            miss["path"] = bind(miss["path"])
        receipt.write_text(json.dumps(record), encoding="utf8")
        deps = inputs(folder)
        require(src in deps and all(p.is_absolute() for p in deps), "invalid dependency list")
        recipe = SimpleNamespace(directory=self.cwd, source=src, header=src, deps=deps, tools=self.controls)
        if before:
            self.guard.append(Guard(recipe, folder, before))
        else:
            self.direct.append(recipe, folder)
            if self.direct not in self.guard:
                self.guard.append(self.direct)
        return index.read_text(encoding="utf8"), log, deps - {src}

    def _prepare(self):
        initial = read_stable(self.source)
        controls = {p: digest(p) for p in self.controls}
        index, log, deps = self._compile_base(self.source, "base")
        self.scope = Scope(initial, index, log)
        # No declarations or macros from below the owner are visible when
        # recompiling an in-class method. Only use immutable scope snapshots.
        snap = self.root / "scope.cpp"
        snap.write_bytes(self.scope.prefix)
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
        self.pins = {p: digest(p) for p in (snap, self.contract, self.ast, self.base)}
        require(controls == {p: digest(p) for p in self.controls}, "tool or recipe changed")
        self.verify(Revision(initial, (), (), ()))

    def verify(self, revision):
        require(not self.closed, "session closed")
        require(read_stable(self.source) == revision.source, "a newer source revision exists")
        try:
            for proof in self.guard:
                proof.check()
            for path, expected in self.pins.items():
                require(digest(path) == expected, f"changed snapshot {path}")
            for obj in revision.objects:
                require(digest(obj.path) == obj.sha256, f"changed method object {obj.path}")
        except (OSError, ValueError) as exc:
            raise InputsChanged(str(exc)) from exc

    def update(self):
        require(not self.closed, "session closed")
        edit = read_stable(self.source)
        parts = self.scope.split(edit)
        self.verify(Revision(edit, (), (), ()))
        self.serial += 1
        folder = self.root / f"edit-{self.serial:05}"
        folder.mkdir()
        source = folder / self.source.name
        source.write_bytes(edit)
        requested = {key: (key, m.line, body) for key, (m, body) in parts.items()
                     if body != self.scope.initial[key][1]}
        built = tuple(q for q, stamp in requested.items() if stamp not in self.cache)
        cached = tuple(q for q in requested if q not in built)

        def compile_one(q):
            m, body = parts[q]
            target = folder / self.slots[q]
            target.mkdir()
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
        if len(built) > 1 and self.job_limit > 1:
            with ThreadPoolExecutor(max_workers=min(len(built), self.job_limit)) as pool:
                produced = list(pool.map(compile_one, built))
        else:
            produced = [compile_one(q) for q in built]
        staged = {requested[q]: obj for q, obj in zip(built, produced)}
        objects = tuple(staged[key] if key in staged else self.cache[key] for key in requested.values())
        result = Revision(edit, objects, built, cached)
        self.verify(result)
        self.cache.update(staged)
        return result
