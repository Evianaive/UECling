"""Warm a fresh class scope behind an already accepted, immutable file action.

The action contains the information needed to re-parse the *original* class,
not a compiler heap, a journal cursor, an AST pointer or a function address.
The persisted OBJ and its resolver contract must still match byte for byte.
"""
import base64
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
from uuid import uuid4

from BuildIncremental import write_json
from FilePrefix import read_stable
from .Session import Session, Output, digest, cursors
from .Source import require


def _observed(session):
    folder = session.root / "base"
    fs = json.loads((folder / "clone.obj.inputs").read_bytes())
    return ({Path(p) for p in fs["paths"]} | session.dependencies | session.controls) - {session.source, session.flags}


def save(session, build):
    # Pay once at baseline construction. The action already needs the same
    # file digests. Include extra positive probes not listed by -MD as well.
    folder = session.root / "base"
    target = session.root / "resume.json"
    state = {str(p): None if p.is_dir() else build.file_hash(p) for p in _observed(session)}
    write_json(target, dict(
        version=1, recipe=session.recipe, cwd=str(session.cwd), source=str(session.source),
        initial=base64.b64encode(session.scope.source).decode("ascii"),
        flags=session.args, contract=session.contract.read_text("utf8"), index=session.primary_index,
        log=(folder / "compile.log").read_text("utf8", errors="replace"),
        inputs=json.loads((folder / "clone.obj.inputs").read_bytes()),
        depfile=(folder / "preamble.d").read_text("utf8"), state=state,
        base=session.pins[session.base]))
    return target, digest(target)


def restore_base(s, resume):
    """Install fresh guards before reading the old observations or starting Clang."""
    data, obj = resume
    before = cursors(s.cwd, s.args, [s.source, *s.controls]) if s.use_journal else {}
    folder = s.root / "base"
    folder.mkdir()
    s.contract.write_bytes(data["contract"].encode("utf8"))
    (folder / "preamble.d").write_bytes(data["depfile"].encode("utf8"))
    write_json(folder / "clone.obj.inputs", data["inputs"])
    deps, evidence = s._guard_inputs(s.source, folder, before)
    s.dependencies = frozenset(deps | {Path(p) for p in evidence[1] if p.lower().endswith(".pcm")})
    expected = {Path(k): v for k, v in data["state"].items()}
    require(expected.keys() == _observed(s), "inputs of the restored class have changed")
    for path, stamp in expected.items():
        require(path.is_dir() if stamp is None else digest(path) == stamp, "changed input on restart")
    require(digest(obj) == data["base"], "changed base object on restart")
    s.base = obj
    return base64.b64decode(data["initial"], validate=True), data["index"], data["log"], s.dependencies


@dataclass(frozen=True)
class Request:
    seed: Path
    checksum: str
    obj: Path
    tool: Path
    clone: Path
    source: Path
    source_hash: str
    cwd: Path
    watch: tuple
    environment: dict
    edits: tuple
    companions: dict
    patches: tuple

    def warm(self):
        raw = self.seed.read_bytes()
        require(hashlib.sha256(raw).hexdigest() == self.checksum, "method resume file changed")
        data = json.loads(raw)
        require(data["version"] == 1 and Path(data["source"]) == self.source and
                Path(data["cwd"]) == self.cwd, "wrong method resume context")
        source = read_stable(self.source)
        require(hashlib.sha256(source).hexdigest() == self.source_hash, "edit overtook restart")
        # Keep the old action immutable, even when two editors restore it.
        folder = self.obj.parent.parent / ("resume-" + uuid4().hex)
        folder.mkdir()
        flags = folder / "methods.rsp"
        flags.write_bytes((data["flags"] + "\n").encode("utf8"))
        session = Session(self.tool, flags, self.source, folder / "work", cwd=self.cwd,
                          watch=self.watch, clone_worker=self.clone, environment=self.environment,
                          _resume=(data, self.obj))
        try:
            session.recipe = data["recipe"]
            session.seed = self.seed, self.checksum
            session.verified_headers = {}
            bodies = session.scope.split(source)
            changed = [(q, m.line, body) for q, (m, body) in bodies.items()
                       if body != session.scope.initial[q][1]]
            require(tuple(session.slots[q] for q, _, _ in changed) == self.edits,
                    "restored method edits do not agree with the installed scope")
            for i, stamp in enumerate(changed):
                slot = self.edits[i]
                extra = None
                if slot in self.companions:
                    path, proof = self.patches[self.companions[slot]]
                    extra = Output(slot, path, proof)
                path, proof = self.patches[i]
                session.cache[stamp] = Output(slot, path, proof, extra)
            return session
        except BaseException:
            session.close()
            raise


class Warming:
    """One service owns this task. Edits never wait for the background parse."""
    def __init__(self, request):
        self.pool = ThreadPoolExecutor(max_workers=1, thread_name_prefix="method-restore")
        try:
            self.future = self.pool.submit(request.warm)
        except BaseException:
            self.pool.shutdown(wait=False)
            raise

    def take(self):
        self.pool.shutdown(wait=False)
        return self.future.result()

    def close(self):
        self.pool.shutdown(wait=True, cancel_futures=True)
        if not self.future.cancelled() and not self.future.exception():
            self.future.result().close()
