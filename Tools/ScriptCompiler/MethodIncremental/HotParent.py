"""Immutable class scopes for the optional Win64 method worker.

The child never modifies the parent. Replaying an accepted edit builds a
second, independent parent. Only its methods' AST and optional companion
object are reused. It cannot publish a replacement baseline.
"""
from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import re
import subprocess
import time

from FileClone import FileClone
from .Source import Fallback, require


def sha(data):
    return hashlib.sha256(data).hexdigest()


@dataclass(frozen=True)
class Pattern:
    name: str
    line: int
    spans: tuple
    masked: bytes

    @classmethod
    def observe(cls, method, body, report):
        # These positions come from Clang's AST, never from a search for
        # "numbers that look like knobs". Keep width, C++ type and every
        # other byte (including template arguments) in the comparison.
        ranges = tuple(sorted((int(a), int(b)) for a, b in
                              re.findall(r"(?m)^operand (\d+) (\d+)$", report)))
        if not ranges or len(ranges) > 64:
            return None
        masked = cls._mask(body, ranges)
        if masked is not None:
            return cls(method.qualified, method.line, ranges, masked)

    @staticmethod
    def _mask(body, spans):
        result = bytearray(body)
        previous = 0
        for begin, size in spans:
            end = begin + size
            if (begin < previous or end > len(body) or not 1 <= size <= 9
                    or not re.fullmatch(rb"[1-9][0-9]*", body[begin:end])):
                return None
            previous = end
            result[begin:end] = b"\0" * size
        return bytes(result)

    def matches(self, method, body):
        return (method.qualified == self.name and method.line == self.line and
                len(body) == len(self.masked) and self._mask(body, self.spans) == self.masked)


@dataclass(frozen=True)
class Sample:
    pattern: Pattern
    count: int
    body: bytes
    revision: Path
    slot: str


class Parent(FileClone):
    """The normal file worker's isolated clone and atomic request protocol."""

    def __init__(self, session, directory):
        super().__init__()
        self.session = directory
        self.owner = session
        self.pattern = self.companion = self.supply = None
        self.pins = {}

    def start(self, prefix):
        s, path = self.owner, self.session
        path.mkdir()
        start = time.perf_counter()
        self.fixed = prefix + b"\nstatic_assert(true);\nstatic_assert "
        initial = self.fixed + b"(true);\n"
        (path / "anchor.cpp").touch()
        (path / "prefix.cpp").write_bytes(initial)
        (path / "prefix.size").write_text(str(len(self.fixed)), encoding="ascii")
        (path / "prefix.sha256").write_text(sha(initial), encoding="ascii")
        (path / "worker.rsp").write_bytes(s.flags.read_bytes())
        (path / "clone.obj.bindings").write_bytes(s.contract.read_bytes())
        self.pins = {p: sha(p.read_bytes()) for p in (path / "clone.obj.bindings", path / "prefix.cpp",
                                                       path / "worker.rsp")}
        cmd = [s.clone_worker, path, s.source, str(os.getpid()), "180000", "--method-prefix-v1", s.source]
        with (path / "parent.log").open("wb") as log:
            self.process = subprocess.Popen(cmd, cwd=s.cwd, env=s.environment, stdin=subprocess.DEVNULL,
                                            stdout=log, stderr=subprocess.STDOUT,
                                            creationflags=subprocess.CREATE_NO_WINDOW)
        pid, elapsed = self.wait(path / "ready", 120)
        require(int(pid) == self.process.pid, "unexpected method parent")
        self.stats = dict(job=path.name, parent=int(pid), kind="prepare", native_ms=float(elapsed),
                          ms=round(1000 * (time.perf_counter() - start), 3))
        self.check()
        return (path / "clone.obj.methods").read_text(encoding="utf8")

    def check(self):
        require(self.process is not None and self.process.poll() is None, "method parent expired")
        for path, expected in self.pins.items():
            require(sha(path.read_bytes()) == expected, f"method parent input changed: {path}")

    def compile(self, target, source, edit, method, body, slot, *, learn=False, use_helper=True):
        self.check()
        s, directory = self.owner, self.session
        obj = target / "clone.obj"
        mode = "learn" if learn else "plain"
        if not learn and use_helper and self.companion:
            mode = "reuse"
            (target / "clone.obj.supply").write_bytes(self.supply)
        intent = "\n".join((method.qualified, source.as_posix(),
                            hashlib.md5(edit, usedforsecurity=False).hexdigest(), mode))
        (target / "clone.obj.intent").write_bytes(intent.encode())
        fragment = method.fragment(s.scope.source, body, s.source)
        payload = self.fixed + b"(true);\n" + fragment
        (target / "fragment.cpp").write_bytes(payload)
        (directory / "edit.sha256").write_text(sha(payload), encoding="ascii")
        self.dispatch(s.source, target)
        values = self.wait(target / "clone-result", 90)
        require(len(values) == 8 and int(values[1]) == self.process.pid, "unexpected method reply")
        row = dict(job=target.relative_to(s.root).as_posix(), method=method.qualified, kind=directory.name,
                   parent=int(values[1]), child=int(values[2]), status=int(values[0]),
                   clone_ms=float(values[4]), child_ms=float(values[5]), ms=float(values[7]))
        report = target / "clone.obj.report"
        log = report.read_text(encoding="utf8", errors="replace") if report.exists() else ""
        if row["status"] or not obj.is_file() or f"patch {method.qualified} id={slot}" not in log:
            raise Fallback(f"method clone rejected {method.qualified}, status={row['status']}, see {target}")
        stats = re.search(r"(?m)^instantiations=(\d+) offered=(\d+) hits=(\d+)$", log)
        require(stats is not None, "incomplete method response")
        count, offered, hits = map(int, stats.groups())
        row.update(instantiations=count, offered=offered, hits=hits)
        pattern = Pattern.observe(method, body, log)
        if self.pattern:
            require(pattern == self.pattern, "replayed expression has different operands")
        if learn and offered:
            helper = target / "clone.obj.helper.obj"
            index = target / "clone.obj.helper.tsv"
            self.supply = index.read_bytes()
            lines = self.supply.splitlines()
            require(len(lines) == offered + 1 and lines[0] == slot.encode() and helper.stat().st_size > 0,
                    "incomplete companion")
            self.pins.update({index: sha(self.supply), helper: sha(helper.read_bytes())})
            self.companion = helper
        require(not hits or mode == "reuse", "unrequested companion")
        sample = Sample(pattern, count, body, source, slot) if pattern and count else None
        return obj, row, sample
