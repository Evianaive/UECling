"""One source, one active method table. Rebase instead of importing across a scope change."""

from dataclasses import dataclass
from pathlib import Path
import subprocess

from BinaryReadSession import BinaryReadSession
from EditorSurfaceCache import SurfaceCache
from FilePrefix import read_stable
from NativeEditorEnvironment import prepare
from NativeSearch import NativeSearch
from .Session import InputsChanged, Revision, Session
from .Source import Fallback, require


@dataclass(frozen=True)
class Profile:
    identity: str
    arguments: tuple
    pcm: tuple
    libraries: tuple
    watch: tuple


@dataclass(frozen=True)
class Candidate:
    session: Session
    generation: int
    reason: str
    profile: Profile
    revision: Revision

    @property
    def replace_base(self):
        return bool(self.reason)


class ProjectSession:
    """Prepare PCM through the normal native service. Never install code in the Python process.

    Single-owner API. Stage at most one candidate. Host code links it, then calls accept()
    with its publication callback, or discard(). A base replacement is a full TU, never a
    method patch against an earlier layout. Previously linked DLLs are owned by the host.
    """

    def __init__(self, tool, project, worker, source, directory, *, engine_dir=None,
                 fast_debug=True, lazy_headers=True, jobs=1, watch=(), report=lambda s: None,
                 clone_worker=None, learn=True, companions=True):
        self.tool = Path(tool).resolve(strict=True)
        self.source = Path(source).resolve(strict=True)
        self.project = Path(project).resolve(strict=True)
        self.worker = Path(worker).resolve(strict=True)
        self.root = Path(directory).resolve()
        self.root.mkdir(parents=True, exist_ok=False)
        self.watch = tuple(watch)
        self.jobs = jobs
        self.hot_options = dict(clone_worker=clone_worker, learn=learn, companions=companions)
        self.search = NativeSearch()
        self.binaries = BinaryReadSession()
        self.surface = SurfaceCache()
        self.options = dict(engine_dir=engine_dir, fast_debug=fast_debug, lazy_headers=lazy_headers,
                            method_codegen=True, report=report, search=self.search, binaries=self.binaries,
                            reuse=self.surface)
        self.serial = 0
        self.active = self.pending = None
        self.closed = False

    def _profile(self):
        epoch = self.search.epoch
        try:
            env = prepare(self.project, self.worker, **self.options)
            args = env["arguments"]
            require("-fno-exceptions" in args and "-fno-implicit-modules" in args and
                    "-fno-implicit-module-maps" in args, "invalid method PCM profile")
            return Profile(env["identity"], tuple(args), tuple(env["pcm"]), tuple(env["libraries"]),
                           tuple(env["method_inputs"]))
        except BaseException:
            self.surface.close()
            if self.search.epoch != epoch:
                self.search.rollback()
            raise

    def _source(self):
        require(not self.closed and self.pending is None, "closed session or unfinished previous candidate")
        return read_stable(self.source)

    def _edit(self, source):
        active = self.active
        try:
            active.session.scope.split(source)
        except Fallback as error:
            # New overloads and explicit specializations can invalidate even a
            # template whose definition and arguments all come from native PCMs.
            return str(error)
        try:
            # update() checks the scope and dependency proofs on both sides of
            # code generation. Compiler errors must not trigger a retry.
            change = active.session.update(defer_accept=True)
        except InputsChanged as error:
            return str(error)
        require(change.source == source, "source changed during compilation")
        self.pending = Candidate(active.session, active.generation, "", active.profile, change)
        return ""

    def _base(self, source, profile, reason):
        require(source == read_stable(self.source), "source changed during preparation")
        self.serial += 1
        folder = self.root / f"generation-{self.serial:05}"
        folder.mkdir()
        flags = folder / "compiler.rsp"
        flags.write_text(subprocess.list2cmdline(["clang", *profile.arguments, "-c"]) + "\n",
                         encoding="utf-8")
        session = Session(self.tool, flags, self.source, folder / "objects", cwd=self.project.parent,
                          watch=(*self.watch, self.worker, *profile.watch, *profile.pcm), jobs=self.jobs,
                          **self.hot_options)
        if session.scope.source != source:
            session.close()
            raise Fallback("source changed during compilation")
        self.pending = Candidate(session, self.serial, reason, profile, Revision(source, (), (), ()))
        return self.pending

    def stage(self):
        """Return a checked candidate to a host that will link before accept()."""
        source = self._source()
        profile = self._profile()
        if not self.active:
            reason = "initial"
        elif self.active.profile != profile:
            reason = "native environment changed"
        else:
            reason = self._edit(source)
            if not reason:
                return self.pending
        return self._base(source, profile, reason)

    def build(self):
        """Immediate OBJ delivery, with no outside link or callback between checks.

        Try an edit in the already pinned session. Its tools, AST, PCM files,
        positive and negative lookups are still verified by Session.update().
        Re-resolve the project *after* code generation, before exposing any OBJ.
        Only the initial build and a rebase need two project resolutions.
        """
        source = self._source()
        active = self.active
        reason = "initial"
        if active:
            try:
                reason = self._edit(source)
            except Fallback:
                # A different profile may be required to compile the edit.
                if active.profile == self._profile():
                    raise
                reason = "native environment changed"
        try:
            profile = self._profile()
            if not reason and profile == active.profile:
                active.session.verify(self.pending.revision)
                self.active, self.pending = self.pending, None
                self.active.session.accepted(self.active.revision)
                return self.active
        except BaseException:
            if self.pending:
                self.discard(self.pending)
            raise
        if self.pending:
            self.discard(self.pending)
        if active and profile != active.profile:
            reason = "native environment changed"
        candidate = self._base(source, profile, reason)
        self.accept(candidate)
        return candidate

    def discard(self, candidate):
        require(candidate is not None and self.pending is candidate, "not the pending candidate")
        if candidate.replace_base:
            candidate.session.close()
        self.pending = None

    def accept(self, candidate, publish=None):
        """Recheck at the handoff. A rejected build leaves the previous generation usable."""
        require(candidate is not None and self.pending is candidate, "not the pending candidate")
        try:
            require(self._profile() == candidate.profile, "native environment changed before publication")
            candidate.session.verify(candidate.revision)
            if publish is not None:
                require(publish(candidate), "host rejected candidate")
        except BaseException:
            self.discard(candidate)
            raise
        previous = self.active
        self.active, self.pending = candidate, None
        candidate.session.accepted(candidate.revision)
        if previous and previous.session is not candidate.session:
            previous.session.close()

    def close(self):
        if self.pending:
            self.discard(self.pending)
        if self.active:
            self.active.session.close()
        self.binaries.close()
        self.surface.close()
        self.closed = True

    def __enter__(self):
        return self

    def __exit__(self, *unused):
        self.close()
