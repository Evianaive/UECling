"""Overlap read-only file compilation with real include discovery.

The build thread owns every cache, parent and reply. A provisional child
has a private destination and can never publish an action. Only an actual
OBJ miss with the same resolved environment can claim its output.
"""
from copy import deepcopy
import ctypes
import hashlib
import json
from dataclasses import dataclass
import os
from pathlib import Path
import re
import tempfile
import time

from BuildIncremental import (compiler_arguments, digest, module_flags, pcm_root, read_dependencies,
                              readonly_module_args, write_clone_response)
from FileClone import FileDiagnostic, dispatch_file, readonly_modules


def cpu_sample():
    if os.name == "nt":
        idle, kernel, user = (ctypes.c_ulonglong() for _ in range(3))
        if ctypes.windll.kernel32.GetSystemTimes(ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user)):
            return idle.value, kernel.value + user.value
    return None


def memory_available():
    if os.name != "nt":
        return None

    class Status(ctypes.Structure):
        _fields_ = [("length", ctypes.c_uint32), ("load", ctypes.c_uint32),
                    ("total", ctypes.c_uint64), ("free", ctypes.c_uint64),
                    ("commit", ctypes.c_uint64), ("remaining", ctypes.c_uint64),
                    ("reserved", ctypes.c_uint64 * 3)]

    info = Status()
    info.length = ctypes.sizeof(info)
    if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(info)):
        return min(info.free, info.remaining)
    return None


def overlap_budget(normal, cores, before, after, memory):
    # No sleep or probe workload. Measure the interval that already elapsed
    # while generating reflection. Only scans + readers can exceed four.
    if not before or not after or memory is None:
        return normal
    elapsed = after[1] - before[1]
    idle = after[0] - before[0]
    if elapsed <= 0 or not 0 <= idle <= elapsed:
        return normal
    # Keep two cores and 4 GiB available. Allow at most two extra readers,
    # and only on a machine with substantial unused CPU and commit space.
    available = min(cores - 2, int(cores * idle / elapsed) - 2, memory // (1 << 30) - 4)
    return max(0, min(6 if idle * 2 >= elapsed else normal, available))


@dataclass(frozen=True)
class Previous:
    key: tuple
    header: Path
    source: Path
    name: str
    dependencies: frozenset
    fixed: dict
    editable: tuple
    modules: dict
    proof: object = None


class EarlyClones:
    """One request. Only an authoritative miss can consume a reply."""

    def __init__(self, pool):
        self.pool = pool
        self.before = cpu_sample()
        self.temporary = None
        self.pending = {}
        self.ready = {}
        self.prefix_tickets = {}
        self.body = None
        self.diagnostics = {}
        self.deferred = {}
        self.modules = {}
        self.discovery = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        # A scan or map can fail after dispatch. Do not reuse a parent
        # with an unconsumed reply or race cleanup against a live child.
        for slot, (_, _, folder) in self.pending.items():
            try:
                slot.wait(folder / "clone-result", 60)
            except (OSError, ValueError):
                pass
            slot.close()
        self.pending.clear()
        if self.temporary:
            self.temporary.cleanup()

    def remember(self, slot, build, header, source, output, deps):
        slot.previous_tu = self._previous(slot.key, build, header, source, output, deps)
        if slot.previous_tu and slot is not self.pool.registration:
            self._save(slot.previous_tu)

    def _previous(self, key, build, header, source, output, deps):
        flags = key[2]
        if not readonly_modules(flags) or not key[-1] or output.stem not in self.modules:
            return
        # Raw clang deps, before the OBJ driver adds transitive PCM inputs.
        # A later batch may evict this parent before the next edit.
        roots = (getattr(build, "script_root", build.directory / "Scripts"),
                 build.registration_directory, build.script_header_root)
        editable = tuple(p for p in deps if any(r and p.is_relative_to(r) for r in roots))
        fixed = set(deps).difference(editable)
        fixed.update(Path(a.split("=", 2)[2]) for a in flags if a.startswith("-fmodule-file=") and a.count("=") >= 2)
        fixed.update(Path(a.split("=", 1)[1]) for a in flags if a.startswith("-fmodule-map-file="))
        if source in editable:
            # The linker enriches the result with observed PCM names and
            # import providers after compilation. Freeze the discovery plan
            # here, before those output-only fields can mutate it.
            modules = deepcopy(self.modules[output.stem])
            proof = self.discovery.capture(build, output, deps, modules) if self.discovery else None
            return Previous(key, header, source, output.name, frozenset(deps),
                            build.snapshot(fixed), editable, modules, proof)

    def _save(self, previous):
        recipes = self.pool.recipes
        recipes.pop(previous.name, None)
        recipes[previous.name] = previous
        if len(recipes) > 16:
            del recipes[next(iter(recipes))]

    def restore(self, build, key, source, outputs):
        """Seed a new service from a validated OBJ hit, never from saved flags.

        Reconstruct the read-only command from this job. Both the raw clone
        dependencies and the trace digest belong to its verified context.
        The discovery proof is re-created against the current target. A
        future edit still needs its own observations and ordinary OBJ checks.
        """
        output = outputs["obj"]
        name = output.stem
        if (not self.discovery or name not in self.discovery.seeds or name not in self.modules
                or output.name in self.pool.recipes or key.get("untracked_search")):
            return
        try:
            path = outputs["context"]
            raw = path.read_bytes()
            if hashlib.sha256(raw).hexdigest() != build.hashes.get(str(path)):
                return
            context = json.loads(raw)
            evidence = context.get("clone_evidence")
            if not evidence:
                return
            inputs = set(build.actions["obj-" + name]["inputs"])
            pcm = context["pcm"]
            if (not pcm or not set(pcm).issubset(inputs)
                    or any(not p.endswith(".pcm") or not Path(p).is_relative_to(pcm_root(build)) for p in pcm)):
                return
            header = build.clone_header
            deps = {Path(p) for p in evidence["dependencies"]}
            if not {source, header}.issubset(deps) or not all(str(p) in inputs for p in deps):
                return
            module_map = Path(key["header_module_map"])
            flags = compiler_arguments(key) + readonly_module_args(module_flags(module_map), pcm)
            if context["arguments"] != flags[1:] or str(module_map) not in inputs:
                return
            snapshot = build.snapshot([build.clone_worker, header, *build.global_inputs])
            binding = build.cache, build.directory, flags, key["inventory"], snapshot, True
            previous = self._previous(binding, build, header, source, output, deps)
            if previous and previous.proof and previous.proof.trace == evidence["trace"]:
                self._save(previous)
                build.report(f"restored clone recipe {output.name}")
        except (OSError, ValueError, KeyError, TypeError, RecursionError, AttributeError):
            # Optional evidence only. Missing / legacy data leaves the
            # ordinary dependency scan and object cache in charge.
            return

    def start_body(self, build, nodes):
        """Fill one spare slot for a changed .cpp while discovery still runs."""
        if (self.pending or self.deferred or getattr(build, "changed_script_stems", None)
                or not getattr(build, "typed_clones", False) or build.scan_jobs < 2
                or (self.discovery and self.discovery.verify)):
            return
        for node in nodes:
            prev = self.pool.recipes.get(node["id"] + ".obj")
            if (not prev or prev.key[:2] != (build.cache, build.directory)
                    or prev.source.suffix.lower() not in (".cpp", ".cc", ".cxx")
                    or not prev.source.is_relative_to(getattr(build, "script_root", build.directory / "Scripts"))
                    or str(prev.source) != str(build.path(node["source"]))):
                continue
            previous = self.pool.last_sources.get(prev.source)
            if previous and build.snapshot([prev.source])[str(prev.source)] != previous:
                self.start(build, [node], body=True)
                return

    def start(self, build, misses, *, allow_defer=False, body=False):
        if not misses or (not body and not getattr(build, "changed_script_stems", None)):
            return
        cores = getattr(os, "process_cpu_count", os.cpu_count)() or 1
        memory = memory_available()
        budget = overlap_budget(build.scan_jobs, cores, self.before, cpu_sample(), memory)
        cap = os.environ.get("UECLING_OVERLAP_LIMIT", "6")
        budget = min(budget, int(cap) if cap in ("4", "5", "6") else build.scan_jobs)
        scans = min(build.scan_jobs, len(misses))
        limit = budget - scans
        normal = build.scan_jobs
        if limit <= 0:
            build.report(f"early clones skipped budget={budget} scans={scans}")
        else:
            # On a restored session there are no live parents to evict.
            # Use available slots for the implementation and its registrar
            # together, subject to the same combined CPU and memory budget.
            empty = (allow_defer and memory is not None and memory >= (4 + len(misses)) << 30
                     and not self.pending and all(s.process is None for s in self.pool.slots))
            self._dispatch(build, misses, limit, budget, scans, body=body, empty=empty)
        # Trial only. When scanners take some or all of the spare slots,
        # schedule the rest after the scans. Reserve one ordinary slot for
        # the package version. Never retry a failed dispatch in this job.
        if (allow_defer and memory is not None and memory >= (4 + len(misses)) << 30
                and len(misses) < normal and len(misses) <= len(self.pool.slots)
                and len(self.pending) == max(0, limit) < len(misses)):
            active = {prev.name for prev, _, _ in self.pending.values()}
            self.deferred = {n["id"]: n for n in misses if n["id"] + ".obj" not in active}

    def start_deferred(self, build):
        if not self.deferred:
            return
        selected = [n for name, n in self.deferred.items() if name in self.discovery.proposals]
        self.deferred.clear()
        if not selected:
            return
        # This runs in EditorBuild.objects, after all scans and map writes.
        # The normal proof check retries with full scans if any slot is lost.
        memory = memory_available()
        if memory is None or memory < (4 + len(selected)) << 30:
            return
        build.report(f"compile discovery deferred to object stage count={len(selected)}")
        normal = self.normal if self.pending else build.scan_jobs
        self._dispatch(build, selected, normal - 1, normal, 0)

    def _dispatch(self, build, misses, limit, budget, scans, *, body=False, empty=False):
        start = time.perf_counter()
        active = len(self.pending)
        available = {s.previous_tu.name: s for s in [self.pool.registration, *self.pool.slots]
                     if s.previous_tu is not None and s.process and s.process.poll() is None}
        # With a warm pool, replace at most one parent while scans run.
        # Empty pools and the later object stage can fill multiple slots.
        # Never displace a parent that could serve another current miss.
        requested = {node["id"] + ".obj" for node in misses}
        spares = iter(s for s in self.pool.slots if s not in self.pending
                      and (not s.previous_tu or s.previous_tu.name not in requested))
        spare = next(spares, None)
        for node in sorted(misses, key=lambda n: n["id"] + ".obj" not in available):
            if (getattr(build, "method_source", None) is not None and
                    build.path(node["source"]) == build.method_source):
                continue  # Never compile the whole TU speculatively for a method edit.
            name = node["id"] + ".obj"
            slot = available.get(name)
            if len(self.pending) >= limit:
                break
            restore = slot is None
            if restore:
                prev = self.pool.recipes.get(name)
                if (not spare or not prev or not getattr(build, "typed_clones", False)
                        or (not body and prev.source.stem.casefold().removesuffix(".generated") not in build.changed_script_stems)):
                    continue
                slot = spare
            else:
                prev = slot.previous_tu
            if getattr(build, "file_prefix", None) and prev.source in build.file_prefix.formal_only:
                continue
            if (slot in self.pending or (not restore and prev.key != slot.key)
                    or prev.key[:2] != (build.cache, build.directory)
                    or str(prev.source) != str(build.path(node["source"]))):
                continue
            try:
                if not (build.unchanged(prev.key[4]) and build.unchanged(prev.fixed)):
                    continue
                if restore:
                    worker = build.scan_executable
                    if build.snapshot([worker, prev.header, *build.global_inputs]) != prev.key[4]:
                        continue
                    spare = None if scans and not empty else next(spares, None)
                    slot.prepare(build, worker, prev.header, prev.key[2], prev.key[3],
                                 write_clone_response, read_dependencies)
                    if slot.key != prev.key:
                        continue
                    slot.previous_tu = prev
                    build.report(f"early clone restored parent for {name}")
                elif not build.unchanged(slot.inputs):
                    continue
                receipts = build.snapshot(prev.editable)
                if not self.temporary:
                    self.temporary = tempfile.TemporaryDirectory(prefix="early-", dir=build.cache)
                folder = Path(self.temporary.name) / node["id"]
                folder.mkdir()
                if not dispatch_file(slot, build, prev.source, folder, provisional=True):
                    continue
                if getattr(build, "file_prefix", None) and slot.ticket:
                    self.prefix_tickets[name] = slot.ticket
            except (OSError, ValueError) as exc:
                slot.close()
                build.report(f"early clone skipped {prev.name}: {exc}")
                continue
            self.pending[slot] = (prev, receipts, folder)
            if body:
                self.body = prev
        # Native map discovery may start while children are still running.
        if self.pending:
            if not active:
                self.normal = build.scan_jobs
            build.scan_jobs = min(self.normal, budget - len(self.pending))
        build.report(f"early clones launched={len(self.pending) - active} budget={budget} scans={scans} "
                     f"dispatch_ms={(time.perf_counter()-start)*1000:.3f}")

    def _body_diagnostic(self, build, prev, folder):
        # Only a single error on the edited main file, with a matching
        # actual input set. Missing modules, header errors, incomplete
        # replies and older Workers keep the authoritative retry.
        if prev is not self.body or not hasattr(build, "record_log"):
            return False
        try:
            message = (folder / "clone.log").read_text(encoding="utf-8")
            if not re.fullmatch(re.escape(prev.source.as_posix()) + r":\d+:\d+: error: [^\r\n]+\n", message):
                return False
            inputs = read_dependencies(folder / "clone-error.d", build.directory, build.regular_files)
            return inputs == prev.dependencies
        except (OSError, ValueError):
            return False

    def drain(self, build):
        if not self.pending:
            return
        build.scan_jobs = self.normal
        start = time.perf_counter()
        for slot, (prev, receipts, folder) in list(self.pending.items()):
            obj = folder / prev.name
            depfile = folder / "dependencies.d"
            try:
                observed = slot.receive(build, prev.header, prev.key[2], prev.source, obj, depfile,
                                        read_dependencies, provisional=True)
            except FileDiagnostic:
                if self._body_diagnostic(build, prev, folder):
                    del self.pending[slot]
                    # Keep this out of ready. It can never confirm a module
                    # proposal or satisfy an object cache action.
                    self.diagnostics[prev.name] = (prev, receipts, obj, depfile, None)
                    continue
                observed = None
                failure = "compiler diagnostic"
            else:
                failure = "no usable output"
            del self.pending[slot]
            if observed is None:
                build.report(f"early clone discarded {prev.name}: {failure}")
                continue
            if observed != prev.dependencies:
                build.report(f"early clone discarded {prev.name}: dependencies changed "
                             f"added={len(observed - prev.dependencies)} removed={len(prev.dependencies - observed)}")
                continue
            self.ready[prev.name] = (prev, receipts, obj, depfile, observed)
        build.report(f"early clones ready={len(self.ready)} wait_ms={(time.perf_counter()-start)*1000:.3f}")

    def take(self, build, worker, header, flags, inventory, source, output, depfile):
        candidate = self.ready.pop(output.name, None) or self.diagnostics.pop(output.name, None)
        if candidate is None:
            return None
        prev, receipts, obj, deps, observed = candidate
        snapshot = build.snapshot([worker, header, *build.global_inputs])
        # An edit during discovery can also invalidate the chosen module
        # set and the build's digest memo. Retrying just the OBJ with those
        # stale decisions would be wrong. Leave the last good action intact.
        for inputs in (receipts, prev.fixed):
            for path, expected in inputs.items():
                # PCM generations are validated by the normal compile action.
                if not path.endswith(".pcm") and digest(Path(path)) != expected:
                    raise ValueError(f"Input changed during early compilation: {path}. Rebuild the script.")
        current = (build.cache, build.directory, flags, inventory, snapshot, True,
                   str(source), header, self.modules.get(output.stem))
        previous = (*prev.key, str(prev.source), prev.header, prev.modules)
        if previous != current:
            fields = ("cache", "directory", "flags", "inventory", "worker inputs", "frontend",
                      "source", "preamble", "module plan")
            changes = [field for field, old, new in zip(fields, previous, current, strict=True) if old != new]
            reason = ", ".join(changes)
            if self.discovery and not self.discovery.verify and output.stem in self.discovery.proposals:
                from CompileDiscovery import RetryDiscovery
                raise RetryDiscovery(f"{output.name} changed compile environment ({reason})")
            build.report(f"early clone discarded {output.name}: environment changed ({reason})")
            return None
        if ticket := self.prefix_tickets.pop(output.name, None):
            ticket.verify()
        if observed is None:
            # All the same checks as for a successful object ran first.
            # Preserve the real source location after temporary cleanup.
            messages = output.parent / "clone.log"
            (obj.parent / "clone.log").replace(messages)
            build.record_log(messages)
            build.report(f"early diagnostic accepted {output.name} dependencies={len(prev.dependencies)}")
            raise FileDiagnostic(f"Clang rejected {source}. See {messages}")
        # Same volume, inside the locked build cache. Publish through the
        # usual compile_action only, including its fresh dependency graph.
        if cache := getattr(build, "pcm_companions", None):
            cache.move(obj, output)
        obj.replace(output)
        deps.replace(depfile)
        for name in ("clone-result", "clone-transfer", "clone.log", "compile-includes.json", "clone.obj.pcm-receipt",
                     "reload.json", "reload.request"):
            if (obj.parent / name).is_file():
                (obj.parent / name).replace(output.parent / name)
        build.report(f"early clone accepted {output.name} dependencies={len(observed)}")
        return observed
