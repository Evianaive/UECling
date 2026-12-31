"""Optional native header cache for the managed Editor service.

One disposable clang frontend per request, in up to four long-lived processes.
Only the owner calls NativeSearch, reads the journal or updates build state.
"""
import json
from pathlib import Path
import queue
import subprocess
import threading

from BuildIncremental import Build

MAX_CHANGED_FILES = 32768


def native_snapshot(build):
    """A root must have passed an inventory AND the NativeSearch directory guard."""
    search = build.native_search
    roots, changed = [], set()
    reset = False
    for prefix in build.header_prefixes:
        root = Path(prefix)
        key = root, build.cache
        record = search.records.get(key)
        if record is None or root not in build.inventories:
            continue
        roots.append(root.as_posix().rstrip("/") + "/")
        old = search.old.get(key)
        # A validated reuse carries the exact same inventory object forward.
        # A rescan with the same names does not prove continuity.
        if not old or old[1] is not record[1] or search.deltas.get(root.drive) is None:
            reset = True
    if not roots:
        return None
    if not reset:
        for drive in {Path(r).drive for r in roots}:
            changed.update(search.deltas[drive][0])
        if len(changed) > MAX_CHANGED_FILES:
            reset = True
    return search.epoch, tuple(roots), reset, [] if reset else [str(i) for i in sorted(changed)]


class ScanWorker:
    def __init__(self):
        self.process = None
        self.epoch = None
        self.roots = ()
        self.pending_changes = set()
        self.unsupported = self.identity = None
        self.serial = 0

    def close(self):
        p, self.process = self.process, None
        self.epoch = None
        self.roots = ()
        self.pending_changes.clear()
        if p is None:
            return
        try:
            p.stdin.close()
        except OSError:
            pass
        try:
            p.wait(timeout=2)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
        p.stdout.close()

    def advance(self, snapshot):
        # A body-only edit may reuse every .d. An idle slot must still see
        # *all* dirty file IDs up to its next scan, even across many edits.
        epoch, roots, reset, changed = snapshot
        if self.epoch != epoch - 1 or reset or self.roots != roots:
            return
        self.pending_changes.update(changed)
        if len(self.pending_changes) > MAX_CHANGED_FILES:
            self.pending_changes.clear()
            self.epoch = None
            return
        self.epoch = epoch

    def scan(self, identity, snapshot, build, response, log, proof=None):
        if self.unsupported == identity:
            raise ValueError("unsupported scanner")
        if self.process and (self.process.poll() is not None or identity != self.identity):
            self.close()
        started = self.process is None
        if started:
            self.identity = identity
            self.process = subprocess.Popen([identity[0], "--dependency-scan-v1"], cwd=build.directory,
                                            env=build.environment, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                            stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
        p = self.process
        epoch, roots, reset, changed = snapshot
        if self.epoch == epoch:
            reset, changed = False, []
        elif self.epoch != epoch - 1 or self.roots != roots:
            reset = True
        if not reset and self.pending_changes:
            changed = sorted(self.pending_changes.union(changed))
            reset = len(changed) > MAX_CHANGED_FILES
        if reset:
            changed = []
        self.serial += 1
        request = dict(serial=self.serial, response=response.as_posix(), log=log.as_posix(),
                       reset=reset, roots=roots, changed=changed, proof=proof is not None)
        # A dead or incompatible companion must not block the editor or leave
        # an apparently complete dependency file behind.
        timer = threading.Timer(180, p.kill)
        timer.start()
        try:
            if started and p.stdout.readline(80).strip() != b"UEClingScan/1":
                self.unsupported = identity
                raise ValueError("unsupported scanner")
            p.stdin.write((json.dumps(request) + "\n").encode("ascii"))
            p.stdin.flush()
            line = p.stdout.readline(4 * 1024 * 1024 if proof is not None else 4096)
            if not line.endswith(b"\n"):
                raise ValueError("interrupted scanner")
            result = json.loads(line)
        finally:
            timer.cancel()
            timer.join()
        if result["serial"] != self.serial or result["ok"] is not True:
            raise ValueError("scan failed")
        if proof is not None and isinstance(result.get("proof"), dict):
            proof.update(result["proof"])
        self.epoch, self.roots = epoch, roots
        self.pending_changes.clear()
        return (f"pid={p.pid} reset={int(result['reset'])} roots={len(roots)} "
                f"status_hits={result['status_hits']} file_hits={result['file_hits']} "
                f"bytes={result['bytes']} scan_ms={result['ms']:.3f}")


class ScanPool:
    def __init__(self):
        self.free = queue.LifoQueue()
        self.slots = [ScanWorker() for _ in range(4)]
        for slot in self.slots:
            self.free.put(slot)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        for slot in self.slots:
            slot.close()

    def advance(self, build):
        # The owner calls this only after joining the submission pool.
        snapshot = native_snapshot(build)
        # Keep the proven bootstrap roots through native map probing in this
        # job. Newly discovered include directories still use real filesystem
        # reads. Switching roots would evict the warm cache twice per edit.
        build.scan_root_snapshot = snapshot
        if snapshot is not None:
            for slot in self.slots:
                slot.advance(snapshot)

    def submit(self, pool, build, response, log, proof=None):
        # Compute the immutable request on the owner before dispatch. The
        # response and depfile each have a unique per-action destination.
        snapshot = getattr(build, "scan_root_snapshot", None)
        if snapshot is None or snapshot[0] != build.native_search.epoch:
            snapshot = native_snapshot(build)
        if snapshot is None:
            if proof is None:
                return pool.submit(Build.run_worker, build, "--compile-only", response, log)
            # No reliable journal. The frontend can still collect a witness
            # with the real filesystem and zero cached paths. The .d action
            # checks fresh inventories and input digests as usual.
            snapshot = build.native_search.epoch, (), True, []
        worker = build.scan_executable
        identity = (worker, build.directory, build.file_hash(worker), build.snapshot(build.global_inputs))
        return pool.submit(self.run, identity, snapshot, build, response, log, proof)

    def run(self, identity, snapshot, build, response, log, proof=None):
        slot = self.free.get()
        try:
            dep = response.with_suffix(".d")
            msg = f"dependency scan {response.stem} "
            try:
                stats = slot.scan(identity, snapshot, build, response, log, proof)
                if not log.is_file() or not dep.is_file() or not dep.stat().st_size:
                    raise ValueError("incomplete scanner output")
            except (OSError, KeyError, ValueError, TypeError, OverflowError) as exc:
                slot.close()
                if proof is not None:
                    proof.clear()
                dep.unlink(missing_ok=True)
                Build.run_worker(build, "--compile-only", response, log)
                return msg + f"fallback={exc}"
            if build.environment.get("UECLING_DEPENDENCY_SCAN") == "verify":
                candidate = (dep.read_bytes(), log.read_bytes())
                dep.unlink()
                Build.run_worker(build, "--compile-only", response, log)
                if candidate != (dep.read_bytes(), log.read_bytes()):
                    slot.close()
                    if proof is not None:
                        proof.clear()
                    slot.unsupported = identity
                    return msg + "mismatch, using full scan"
                stats += " verified"
            return msg + stats
        finally:
            self.free.put(slot)
