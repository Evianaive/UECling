"""Serialized Editor-side build queue. This process owns the disposable TU parent."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager, redirect_stderr, redirect_stdout, suppress
import ctypes
from ctypes import wintypes
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import sys
import threading
import time
import traceback

import PcmCompanions
from PcmProgress import observe_modules
from BuildIncremental import Build, MissingReadOnlyModule, digest, pcm_root, validate_names, write_json
from BuildTypedScripts import TypedBuild, build_candidate, collect_diagnostics, replace_json
from CompileDiscovery import CompileDiscovery, RetryDiscovery
from CreateTypedProfile import create, discover_package
from ScriptSourceRoot import source_folder
from FileClone import FileClone, FileClonePool, MISSING_PCM


def _open_comparison(name, _flags):
    # Release the Windows handle as soon as the byte comparison ends.
    import msvcrt
    from BinaryUsn import kernel, open_read
    handle = open_read(name, 1)  # FILE_SHARE_READ
    try:
        return msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except BaseException:
        kernel.CloseHandle(handle)
        raise


class BinaryBytes:
    """Keep a bounded set of immutable pages for compiler tools and PCMs in this service."""
    block = 512 * 1024

    def __init__(self, max_bytes, fallback):
        self.max_bytes = max_bytes
        self.fallback = fallback
        self.entries = {}
        self.used = 0
        self.lock = threading.Lock()
        self.last = set()
        self.hits = self.misses = self.bypassed = self.compared = 0
        self.peak = 0

    def clear(self):
        self.entries.clear()
        self.last.clear()
        self.used = 0

    def begin(self):
        # Called by the service between jobs, never while readers are running.
        for key in tuple(self.entries):
            if key not in self.last:
                self.used -= self.entries.pop(key)[0]
        self.last.clear()
        self.hits = self.misses = self.bypassed = self.compared = 0

    def read(self, path):
        try:
            with open(path, 'rb', buffering=0, opener=_open_comparison) as src:
                info = os.fstat(src.fileno())
                size = info.st_size
                if stat.S_ISREG(info.st_mode) and 256 * 1024 <= size <= self.max_bytes:
                    value = self._read(path, src, size)
                    if value is not None:
                        return value
        except (OSError, MemoryError):
            pass
        with self.lock:
            self.bypassed += 1
        return self.fallback(path)

    def _read(self, path, src, size):
        with self.lock:
            # Each key can have just one cached reader per request. Never evict
            # a pending reader for another large candidate in the same job.
            if path in self.last:
                return None
            self.last.add(path)
            old = self.entries.pop(path, None)
            if old is not None and old[0] != size:
                self.used -= old[0]
                old = None
            if old is None:
                if self.used + size > self.max_bytes:
                    return None
                self.used += size
                self.peak = max(self.peak, self.used)

        saved = False
        try:
            if old is not None:
                if all(src.read(len(page)) == page for page in old[2]) and not src.read(1):
                    with self.lock:
                        self.entries[path] = old
                        saved = True
                        self.hits += 1
                        self.compared += size
                    return old[1]
                # An equal prefix never licenses a different file. Keep a
                # single owner and reread from offset zero on this handle.
                old = None
                src.seek(0)
            pages = []
            remaining = size
            sha = hashlib.sha256()
            while remaining:
                amount = min(self.block, remaining)
                data = src.read(amount)
                if len(data) != amount:
                    return None
                sha.update(data)
                pages.append(data)
                remaining -= amount
            if src.read(1):
                return None
            value = sha.hexdigest()
            with self.lock:
                self.entries[path] = (size, value, tuple(pages))
                saved = True
                self.misses += 1
            return value
        finally:
            if not saved:
                with self.lock:
                    self.used -= size


def comparison_cache():
    # An optional RAM-for-CPU tradeoff on volumes with no usable journal.
    # Zero and malformed settings disable it. Only automatic builds opt in.
    value = os.environ.get("UECLING_BYTE_CACHE_MIB", "0")
    if not re.fullmatch(r"[0-9]{1,4}", value) or not 0 < int(value) <= 1024:
        return None
    return BinaryBytes(int(value) * 1024 * 1024, digest)


def compiler_slots():
    if os.environ.get("UECLING_SERIAL_BUILD") == "1":
        return 1
    return min(4, max(1, (os.cpu_count() or 1) - 2))


def file_parents():
    # Registration may use a separate compiler at the same time.
    limit = compiler_slots() - 1
    if limit < 2 or os.environ.get("UECLING_PARALLEL_CLONES") == "off":
        return FileClone()
    return FileClonePool(limit)


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def unchanged_text(path, text):
    if not path.is_file() or path.read_bytes() != text.encode("utf-8"):
        replace_json(path, text)


def ensure_profile(project, job_root, fast, engine_dir=None, scripts=None):
    # Hand-authored profiles always win and are never rewritten. Generated
    # profiles live under Saved and are derived again from the current exports.
    manual = project.parent / "Config/UEClingTypedScripts.json"
    if manual.exists():
        return manual
    relative = source_folder(project.parent, scripts)
    scripts = project.parent / relative
    if not scripts.is_dir():
        raise ValueError(f"Create a script header under {scripts}")
    header, sources, additional = discover_package(scripts)
    tools = Path(__file__).resolve().parents[2] / "Source/ThirdParty/ClingLibrary/LLVM/bin/RelWithDebInfo"
    worker = tools / "UEClingScriptCompiler.exe"
    profile = create(project, worker, header, sources, fast=fast, additional_headers=additional, automatic=True,
                     engine_dir=engine_dir, script_root=relative)
    profile["directory"] = str(project.parent)
    clone = tools / "UEClingFileCompileCloneWorker.exe"
    if clone.is_file():
        profile["win64_typed_clone"] = str(clone)
    profile_path = job_root / "UEClingTypedScripts.json"
    unchanged_text(profile_path, json.dumps(profile, indent=2, ensure_ascii=True) + "\n")
    return profile_path


class JobProgress:
    """One clock and one sequence for all attempts, including profile setup."""
    def __init__(self, output, prefix=""):
        self.output = output
        self.prefix = prefix
        self.start = time.perf_counter()
        self.markers = []
        self.count = 0
        self.lock = threading.Lock()
        self.pcm_batches = 0

    def next_pcm_batch(self):
        with self.lock:
            self.pcm_batches += 1
            return self.pcm_batches

    def publish(self, stage, note=print, *, written=None, total=0, active="", batch=0):
        with self.lock:
            item = {"stage": stage, "ms": round((time.perf_counter() - self.start) * 1000, 3)}
            if written is not None:
                item.update(written=written, total=total)
            if batch:
                item["batch"] = batch
            if active:
                item["active_modules"] = active
            self.markers.append(item)
            # Advisory only. A missed notification is recovered from the final result.
            try:
                write_json(self.output / f"{self.prefix}stage-{self.count}.json", item)
            except OSError as error:
                note(f"Progress unavailable for {stage}: {error}")
            else:
                self.count += 1


class EditorBuild(TypedBuild):
    def __init__(self, path, profile, output, progress=None):
        self.output = output
        self.start = time.perf_counter()
        self.times = []
        self.progress = progress or JobProgress(output)
        self.events = []
        self.new_pcms = set()
        self.cached_pcms = set()
        self.pcm_check_seconds = 0.
        self.byte_cache = None
        super().__init__(path, profile)
        self.report = self.note
        self.linker = None
        self.scan_pool = None

    def run_worker(self, mode, response, log):
        if mode == "--link" and self.linker:
            self.record_log(log)
            self.linker.link(self, response, log)
            return
        super().run_worker(mode, response, log)

    def submit_dependency_scan(self, pool, response, log, proof=None, one_shot=False):
        self.record_log(log)
        if self.scan_pool is not None and not one_shot:
            return self.scan_pool.submit(pool, self, response, log, proof)
        return pool.submit(Build.run_worker, self, "--compile-only", response, log)

    def file_hash(self, path):
        if path.suffix != ".pcm" or str(path) in self.hashes:
            return super().file_hash(path)
        start = time.perf_counter()
        value = super().file_hash(path)
        self.pcm_check_seconds += time.perf_counter() - start
        return value

    def _prime_binaries(self, paths, slots):
        # USN state and published hashes belong to the build thread.
        # Only full content checks on independent paths may overlap.
        pending = []
        for path in paths:
            cached = self.binary_cache.digest(path, pending.append)
            if cached is not None:
                self.hashes[str(path)] = cached
        cache = getattr(self, "byte_cache", None)
        read_digest = cache.read if cache else digest
        if len(pending) == 1:
            self.hashes[str(pending[0])] = read_digest(pending[0])
        elif pending:
            with ThreadPoolExecutor(max_workers=min(slots, len(pending))) as pool:
                values = list(pool.map(read_digest, pending))
            self.hashes.update((str(path), value) for path, value in zip(pending, values))

    def snapshot(self, paths):
        # An automatic scan key includes the two compiler executables and
        # their paired library. A project on a volume without a journal must
        # read all three even when the engine has a continuous journal.
        scanner = getattr(self, "scan_executable", None)
        if (scanner and self.binary_cache and self.stage == "modules" and self.scan_jobs > 1
                and str(scanner) not in self.hashes):
            paths = tuple(paths)
            tools = (self.worker, self.worker.with_name("clangCppInterOp.dll"), scanner)
            if all(path in self.binary_paths and path in paths for path in tools):
                missing = [path for path in dict.fromkeys(tools) if str(path) not in self.hashes]
                if len(missing) > 1:
                    self._prime_binaries(missing, min(3, self.scan_jobs))
        return super().snapshot(paths)

    def _prime_unjournaled_headers(self, previous, slots):
        # On an unavailable volume the fast path cannot validate *any* USN.
        # Read the exact bytes once per job, without trying a volume query
        # for each Clang builtin header. Do not persist these digests.
        journal = getattr(self, "header_journal", None)
        if not journal or not self.native_search or len(previous) < 96:
            return
        missing = journal.drives.difference(journal.cursors)
        if not missing:
            return
        prefixes = tuple(drive + os.sep for drive in missing if drive)
        headers = [Path(name) for name in previous if name not in self.hashes
                   and name.startswith(prefixes) and name in self.regular_files and name.startswith(self.header_prefixes)
                   and name.endswith((".h", ".hpp", ".hh", ".inc", ".inl", ".hxx"))]
        if len(headers) < 16:
            return

        def read(chunk):
            return [(str(path), digest(path)) for path in chunk]

        # Readers have no access to the journal or the build's digest table.
        with ThreadPoolExecutor(max_workers=slots) as pool:
            rows = list(pool.map(read, (headers[i::slots] for i in range(slots))))
        for chunk in rows:
            self.hashes.update(chunk)
        self.header_cache.fallbacks += len(headers)
        self.report(f"native headers without journal read={len(headers)} readers={slots}")

    def unchanged(self, previous):
        # A changed script header is often the very last dependency (e.g.
        # after 800 C: and D: headers). Reject that miss before any I/O.
        # A match never grants reuse: all ordinary validation still runs.
        if len(previous) >= 96 and getattr(self, "changed_script_stems", None):
            for path in getattr(self.scan_pool, "script_headers", ()):
                name = str(path)
                if name in previous and name in self.hashes and previous[name] != self.hashes[name]:
                    return False
        slots = getattr(self, "scan_jobs", 1) - 1  # reserve the registration worker
        if slots >= 1 and self.binary_cache:
            try:
                self._prime_unjournaled_headers(previous, min(slots + 1, 4))
            except (FileNotFoundError, IsADirectoryError, NotADirectoryError):
                return False
        if slots > 1 and self.binary_cache:
            names = [key for key in previous if key.endswith(".pcm") and key not in self.hashes]
            if len(names) > 1:
                start = time.perf_counter()
                paths = [path for name in names if (path := Path(name)).is_relative_to(pcm_root(self))
                         and ".." not in path.parts]
                try:
                    self._prime_binaries(paths, slots)
                except (FileNotFoundError, IsADirectoryError, NotADirectoryError):
                    return False
                self.pcm_check_seconds += time.perf_counter() - start
        return super().unchanged(previous)

    def compile_registration(self, response, log):
        start = time.perf_counter()
        Build.run_worker(self, "--compile-only", response, log)
        return (time.perf_counter() - start) * 1000

    def compile(self, node, parent, suffix, action_kind=None, *, overlap=None, before_miss=None):
        start = time.perf_counter()
        if getattr(self, "uht_startup", None) is not None:
            previous = before_miss

            def before_miss():
                self.uht_startup.close()
                if previous:
                    previous()

        output = super().compile(node, parent, suffix, action_kind, overlap=overlap, before_miss=before_miss)
        if suffix == "obj" and node["id"] == "registration" and not overlap:
            mode = "batch" if getattr(self.file_parent, "joined", False) else "serial"
            self.note(f"registration {mode} action_ms={(time.perf_counter()-start)*1000:.3f}")
        return output

    def objects(self, nodes, layers):
        early = getattr(self, "early_clones", None)
        discovery = getattr(early, "discovery", None)
        if discovery:
            early.start_deferred(self)

        def confirm():
            nonlocal early
            if early is not None:
                early.drain(self)
                if discovery:
                    discovery.check(self)
                early = None

        version = getattr(self, "package_version_node", None)
        if (early and early.pending and version is not None and not layers and len(nodes) > 2
                and nodes[-2] is version and nodes[-1]["id"] == "registration"
                and "registration" in self.clone_objects and isinstance(self.file_parent, FileClonePool)
                and self.clone_registration and self.overlap_registration):
            validate_names(nodes, "object")
            outputs = self._overlap_version(nodes, confirm)
        else:
            confirm()
            outputs = self._compile_objects(nodes, layers)
        if discovery:
            discovery.check_consumed()
        if clones := getattr(self, "early_clones", None):
            for name in clones.ready:
                reason = "not eligible for cloning" if "obj-" + Path(name).stem in self.built_actions else "OBJ cache hit"
                self.report(f"early clone unused {name}: {reason}")
        return outputs

    def _overlap_version(self, nodes, confirm):
        """Hide the UHT data TU and ordinary OBJ lookups under in-flight clones."""
        from ResolveUeModules import submission_priority
        version, package = nodes[-2:]
        pending = {prev.name for prev, _, _ in self.early_clones.pending.values()}
        ordered = sorted(nodes[:-2], key=lambda n: (n["id"] + ".obj" in pending, submission_priority(self, n)))
        outputs = {}

        def batch(reader=None):
            def join():
                confirm()
                if reader is not None:
                    reader.result()

            def compile_one(node):
                return self.compile(node, None, "obj", before_miss=join)

            outputs.update(self.file_parent.objects(ordered, compile_one, registration=package))
            join()  # Even if every ordinary OBJ hit the cache.

        def overlap(response, log):
            # Scans are over. Reuse one freed slot for the two UHT constants.
            # No other compiler starts until both it and all clones have ended.
            self.record_log(log)
            with ThreadPoolExecutor(max_workers=1) as pool:
                reader = pool.submit(self.compile_registration, response, log)
                batch(reader)
                self.note(f"package version overlap worker_ms={reader.result():.3f}")

        obj = self.compile(version, None, "obj", overlap=overlap)
        if not outputs:
            batch()  # Version cache hit.
        outputs[version["id"]] = obj
        return {n["id"]: outputs[n["id"]] for n in nodes}

    def _compile_objects(self, nodes, layers):
        if (not getattr(self, "overlap_registration", False) or layers or len(nodes) < 2
                or nodes[-1]["id"] != "registration" or not nodes[-1].get("header_module_map")):
            return super().objects(nodes, layers)
        validate_names(nodes, "object")
        parents = getattr(self, "file_parent", None)
        if (isinstance(parents, FileClonePool) and getattr(self, "clone_registration", False)
                and "registration" in self.clone_objects):
            from ResolveUeModules import submission_priority
            ordered = sorted(nodes[:-1], key=lambda n: submission_priority(self, n))
            outputs = parents.objects(ordered, lambda node: self.compile(node, None, "obj"), registration=nodes[-1])
            return {node["id"]: outputs[node["id"]] for node in nodes}
        authored = {}

        def implementations():
            if (isinstance(parents, FileClonePool) and getattr(self, "typed_clones", False)
                    and len(self.clone_objects) > 1 and all(not n.get("pch") for n in nodes)):
                return parents.objects(nodes[:-1], lambda node: self.compile(node, None, "obj"))
            return TypedBuild.objects(self, nodes[:-1], layers)

        def overlap(response, log):
            with ThreadPoolExecutor(max_workers=1) as pool:
                start = time.perf_counter()
                reader = pool.submit(self.compile_registration, response, log)
                authored.update(implementations())
                elapsed = (time.perf_counter() - start) * 1000
                try:
                    registration_ms = reader.result()
                except ValueError as error:
                    if MISSING_PCM.search(str(error)) or "not found with -fno-implicit-modules" in str(error):
                        # Preserve the raw log on disk but only surface the
                        # final compiler diagnostics after a serialized retry.
                        self.note("Registration needs another PCM. Retrying with serialized module writes.")
                        raise MissingReadOnlyModule(str(error)) from error
                    self.record_log(log)
                    raise
                self.record_log(log)
                self.note(f"registration overlap authored_ms={elapsed:.3f} "
                          f"registration_ms={registration_ms:.3f} "
                          f"wall_ms={(time.perf_counter()-start)*1000:.3f}")

        registration = self.compile(nodes[-1], None, "obj", overlap=overlap)
        if not authored:
            # Registration cache hit or cold module writer.
            authored = implementations()
        return {**authored, "registration": registration}

    @property
    def stage(self):
        return self.current_stage

    @stage.setter
    def stage(self, value):
        self.current_stage = value
        self.publish_progress(value, timed=True)

    def publish_progress(self, value, *, timed=False):
        # Preserve the existing per-attempt timings contract for other consumers.
        if timed:
            self.times.append({"stage": value, "ms": round((time.perf_counter() - self.start) * 1000, 3)})
        self.progress.publish(value, self.note)

    @contextmanager
    def header_modules(self, module_map, key, arguments):
        # The same PCM can serve discovery, an implementation and registration.
        # Count files once per job. An OBJ-only hit never opens this context.
        batch = 0

        def announce(written, total, active=""):
            nonlocal batch
            if not batch:
                batch = self.progress.next_pcm_batch()
            self.progress.publish("pcm", self.note, written=written, total=total, active=active, batch=batch)

        with super().header_modules(module_map, key, arguments) as inputs:
            previous = {p for p in inputs if p.endswith(".pcm")}
            self.cached_pcms.update(previous - self.new_pcms)
            with observe_modules(arguments, key, inputs, announce):
                yield inputs
        created = {p for p in inputs if p.endswith(".pcm") and p not in previous}
        self.new_pcms.update(created)
        # A small extension can be written and verified between watcher polls.
        if created and not batch:
            announce(len(created), len(key.get("native_modules", ())))
        if batch:
            self.publish_progress(self.stage)

    def note(self, message):
        self.events.append(message)
        print(message, file=sys.stderr, flush=True)


def run_job(project, job_root, job, parent, fast, native_search=None, linker=None, uht_host=None, scan_pool=None,
            byte_cache=None, binary_session=None, engine_dir=None, scripts=None):
    args = (project, job_root, job, parent, fast, native_search, linker, uht_host, scan_pool,
            byte_cache, binary_session, JobProgress(job_root / job), engine_dir, scripts)
    try:
        return _attempt(*args, retry=False)
    except (RetryDiscovery, PcmCompanions.Changed) as error:
        # Forget speculative evidence, including evicted parents. A bad proof
        # must not cause a full retry on every subsequent edit in the session.
        if isinstance(parent, FileClonePool):
            parent.recipes.clear()
            for slot in [parent.registration, *parent.slots]:
                slot.previous_tu = None
        # Re-open the locked cache. Do not change unrelated OBJ keys when only
        # discovery failed. A broken PCM provider requires self-contained OBJs.
        if isinstance(error, RetryDiscovery):
            try:
                return _attempt(*args, retry=True)
            except PcmCompanions.Changed:
                pass  # Independent failures can coincide. No speculation on the final attempt.
        return _attempt(*args, retry=True, disable_companions=True)


def _attempt(project, job_root, job, parent, fast, native_search, linker, uht_host, scan_pool,
             byte_cache, binary_session, progress, engine_dir, scripts, *, retry, disable_companions=False):
    directory = job_root / job
    result = dict(version=1, job=job, ok=False, stage="profile", generation=None, compatibility=None,
                  links={}, graph=None, diagnostics=[], service_pid=os.getpid())
    build = None
    with ((directory / "compiler.log").open("a" if retry else "w", encoding="utf-8") as log,
          redirect_stdout(log), redirect_stderr(log)):
        try:
            progress.publish("retry" if retry else "prepare profile")
            profile_path = ensure_profile(project, job_root, fast, engine_dir, scripts)
            text = profile_path.read_text(encoding="utf-8-sig")
            (directory / "profile.json").write_text(text, encoding="utf-8", newline="")
            profile = json.loads(text)
            build = EditorBuild(profile_path, profile, directory, progress)
            build.allocation_plugin = Path(__file__).resolve().parents[2]
            relink = directory / "relink"
            build.force_link = relink.is_file() and relink.read_text(encoding="utf-8-sig").strip() == job
            # Legacy profiles can point at earlier compiler binaries. Keep
            # their one-shot linker unless this is a plugin-owned profile.
            if profile_path.parent == job_root:
                # Each request snapshots the Editor setting before submission.
                # The Python service and compiler subprocess can outlive the job.
                build.use_header_sizes = not (directory / "plain-module-headers").is_file()
                build.linker = linker
                build.uht_host = uht_host
                build.binary_session = binary_session
                if binary_session:
                    before = binary_session.hits, binary_session.misses, binary_session.bytes_reused
                build.versioned_images = True
                if os.environ.get("UECLING_SCRIPT_LAYOUT", "1") != "0":
                    from ScriptReload import Reload
                    build.script_reload = Reload(build, parent if isinstance(parent, FileClonePool) else None, retry)
                if not disable_companions and any(build.environment.get(k) == "1" for k in
                                     ("UECLING_PCM_TYPES", "UECLING_PCM_METHODS")):
                    build.pcm_companions = PcmCompanions.Cache(build)
                # Only independent scans and read-only object readers can
                # overlap. The build thread owns the caches and linker.
                serial = os.environ.get("UECLING_SERIAL_BUILD") == "1"
                build.scan_jobs = compiler_slots()
                if isinstance(parent, FileClonePool) and parent.prefix:
                    parent.prefix.begin(build)
                    if not retry and not serial and profile.get("win64_header_journal") is True:
                        build.file_prefix = parent.prefix
                build.overlap_registration = build.scan_jobs > 1
                build.clone_registration = (build.overlap_registration and isinstance(parent, FileClonePool)
                                            and os.environ.get("UECLING_REGISTRATION_CLONE") != "off")
                restored = (not retry and build.clone_registration and not parent.recipes
                            and (directory / "restored-generation").is_file())
                if restored and uht_host is not None and os.getenv("UECLING_UHT_PREWARM") != "off":
                    build.uht_startup = ExitStack()
                build.batch_reflection = True
                if byte_cache and not serial:
                    byte_cache.begin()
                    build.byte_cache = byte_cache
                build.track_resolved_native_headers = True
                companion = profile.get("win64_typed_clone")
                if (scan_pool and native_search and profile.get("win64_header_journal") is True
                        and not serial and companion and os.environ.get("UECLING_DEPENDENCY_SCAN") != "off"):
                    path = build.path(companion)
                    if path.is_file():
                        build.binary_paths.add(path)
                        build.scan_executable = path
                        build.scan_pool = scan_pool
                        mode = os.getenv("UECLING_COMPILE_DISCOVERY")
                        if mode in ("verify", "trial"):
                            # A freshly prepared parent can survive a retry.
                            build.environment["UECLING_TRACE_INCLUDES"] = "1"
                        if (not retry and build.clone_registration and os.getenv("UECLING_EARLY_CLONES") != "off"
                                and os.getenv("UECLING_DEPENDENCY_SCAN") != "verify"):
                            from EarlyClones import EarlyClones
                            # An idle slot may need to prepare its previous
                            # read-only file frontend before discovery ends.
                            build.typed_clones = True
                            build.early_clones = EarlyClones(parent)
                            if mode in ("verify", "trial"):
                                build.early_clones.discovery = CompileDiscovery(build.early_clones, mode)
                                build.restore_recipes = restored and os.getenv("UECLING_RESTORE_RECIPES") != "off"
            if native_search and profile.get("win64_header_journal") is True:
                native_search.begin()
                build.native_search = native_search
            build_candidate(build, profile, profile_path, result, job_root / "compile_commands.json", parent,
                            managed_profile=profile_path.parent == job_root)
            if isinstance(parent, FileClonePool):
                # A scheduling hint for the next edit, even after a cache hit,
                # undo or a build without early clones. Keep it bounded by the
                # recipe set and never re-read sources just to populate it.
                parent.last_sources = {p.source: build.hashes.get(str(p.source)) for p in parent.recipes.values()}
            result["allocation_library"] = build.allocation_provider.name
        except (RetryDiscovery, PcmCompanions.Changed) as error:
            if build.native_search:
                build.native_search.rollback()
            if isinstance(error, PcmCompanions.Changed):
                build.note(f"PCM companion changed, retrying with self-contained objects: {error}")
            else:
                build.note(f"compile discovery retry with normal scans: {error}")
            raise
        except Exception as error:
            result["ok"] = False
            result["stage"] = build.stage if build else "profile"
            result["diagnostics"].append(dict(stage=result["stage"], severity="error", message=str(error)))
            traceback.print_exc()
        if build:
            if getattr(build, "binary_session", None):
                build.note(f"binary session hits={binary_session.hits-before[0]} "
                           f"hashed={binary_session.misses-before[1]} bytes_reused={binary_session.bytes_reused-before[2]}")
            if build.native_search:
                search = build.native_search
                build.note(f"native search inventory_hits={search.roots} scanned={search.scans} "
                           f"owner_hits={search.owners} directory_hits={search.resolutions} "
                           f"unique_directories={len(search.verified_paths)} expansion_hits={search.expansion_hits} "
                           f"shared_roots={search.expansion_roots}"
                           + (f" partial_owner_hits={search.partial_owners}" if search.partial_owners else ""))
                if not result["ok"]:
                    search.rollback()
                    build.note("Native search kept the last successful directory inventories and journal cursors.")
            if build.byte_cache:
                c = build.byte_cache
                build.note(f"binary byte checks hits={c.hits} loaded={c.misses} skipped={c.bypassed} "
                           f"bytes_checked={c.compared} bytes_held={c.used} peak={c.peak}")
            collect_diagnostics(build, result)
            result["built_actions"] = build.built_actions
            result["pcm_target"] = build.pcm_target
            result["pcm_cache"] = {"created": sorted(build.new_pcms), "cached": sorted(build.cached_pcms)}
            result["logs"] = [{"stage": stage, "path": str(path)} for stage, path in build.logs]
            if build.cached_pcms or build.new_pcms:
                build.note(f"PCM file checks pcm_check_ms={build.pcm_check_seconds*1000:.3f}")
            result["events"] = build.events
            result["timings"] = build.times
            if build.graph_path.is_file():
                result["graph"] = str(build.graph_path)
        result["progress"] = progress.markers
        result["elapsed_ms"] = round((time.perf_counter() - progress.start) * 1000, 3)
        print("result", result["stage"], result["elapsed_ms"], "ms")
    # The Editor accepts only the pending job ID and an unchanged profile.
    write_json(directory / "result.json", result)
    # The filename can become visible to the Editor while the Win32 rename
    # still holds the destination open. Publish readiness only after it returns.
    (directory / "result.ready").touch(exist_ok=False)
    if result["ok"] and (reload := getattr(build, "script_reload", None)) and getattr(reload, "method_tool", None):
        # The file service acknowledges a verified link. The UE host still
        # independently checks the image and owns activation and retirement.
        from MethodIncremental.Service import published
        published(reload)
    if result["ok"] and getattr(build, "file_prefix", None):
        build.file_prefix.schedule(build)
    return result


class _RequestWake:
    """Watch only this Editor's private queue. The files remain authoritative."""

    def __init__(self, win, session, owner):
        self.win = win
        self.watch = None
        if os.environ.get("UECLING_REQUEST_WAKE") == "poll":
            return
        handle = wintypes.HANDLE
        try:
            win.FindFirstChangeNotificationW.argtypes = [wintypes.LPCWSTR, wintypes.BOOL, wintypes.DWORD]
            win.FindFirstChangeNotificationW.restype = handle
            win.FindNextChangeNotification.argtypes = [handle]
            win.FindNextChangeNotification.restype = wintypes.BOOL
            win.FindCloseChangeNotification.argtypes = [handle]
            win.FindCloseChangeNotification.restype = wintypes.BOOL
            win.WaitForMultipleObjects.argtypes = [wintypes.DWORD, ctypes.POINTER(handle), wintypes.BOOL, wintypes.DWORD]
            win.WaitForMultipleObjects.restype = wintypes.DWORD
            # Arm before checking for request. A rename between the check and
            # the wait must wake us too, including on the very first request.
            watch = win.FindFirstChangeNotificationW(str(session), False, 1)  # FILE_NOTIFY_CHANGE_FILE_NAME
        except (AttributeError, OSError):
            return
        if watch and watch != handle(-1).value:
            self.watch = watch
            self.handles = (handle * 2)(owner, watch)

    def __enter__(self):
        return self

    def __exit__(self, *unused):
        self.close()

    def close(self):
        if self.watch:
            self.win.FindCloseChangeNotification(self.watch)
            self.watch = None

    def wait(self):
        if not self.watch:
            time.sleep(0.015)
            return
        # A timeout still polls the queue, even on filesystems that silently
        # miss notifications. Never re-arm on timeout or owner exit.
        result = self.win.WaitForMultipleObjects(2, self.handles, False, 15)
        if result in (0, 258):  # owner exited or WAIT_TIMEOUT
            return
        # Re-arm *before* rechecking stop/request. Several notifications can
        # coalesce, and 'pending' can arrive before its rename to 'request'.
        if result != 1 or not self.win.FindNextChangeNotification(self.watch):
            self.close()  # Keep serving with the original polling loop.


def _read_request(request):
    # A rename may wake the reader while Windows still holds the file open.
    # The Editor may withdraw an unclaimed request on startup timeout.
    # Do not start work until unlink succeeds: it acknowledges this job.
    for attempt in range(8):
        try:
            job = request.read_text(encoding="utf-8-sig").strip()
            request.unlink()
            return job
        except PermissionError as error:
            if attempt == 7 or getattr(error, "winerror", None) not in (5, 32, 33):
                raise
            time.sleep(0.001)


def serve(project, session, owner, fast, engine_dir=None, scripts=None, *, native_editor=False, lazy_headers=False):
    from BinaryReadSession import BinaryReadSession
    from FileLinker import FileLinker
    from NativeSearch import NativeSearch
    from NativeUhtHost import UhtHost
    from ScanService import ScanPool
    native_search = NativeSearch()
    root = project.parent / "Saved/UECling" / ("NativeEditor" if native_editor else "FileScripts")
    if session.parent != root or not re.fullmatch("service-[0-9a-fA-F]{32}", session.name):
        raise ValueError("Unexpected typed service directory")
    win = ctypes.WinDLL("kernel32", use_last_error=True)
    win.OpenProcess.restype = wintypes.HANDLE
    win.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    win.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    win.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = win.OpenProcess(0x00100000, False, owner)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    request = session / "request"
    byte_cache = None if native_editor else comparison_cache()
    last_job = time.monotonic()
    try:
        with ExitStack() as stack:
            if native_editor:
                from NativeEditorEnvironment import prime_editor_index, run_editor_job, SurfaceCache
                from ScriptPcm import Pool
                standard_only = False
                surface = SurfaceCache()
                stack.callback(surface.close)
                promotions = Pool(project, session)
                stack.callback(promotions.close)
            else:
                parent = stack.enter_context(file_parents())
                linker = stack.enter_context(FileLinker())
                uht_host = stack.enter_context(UhtHost())
                scans = stack.enter_context(ScanPool())
            binaries = stack.enter_context(BinaryReadSession())
            wake = stack.enter_context(_RequestWake(win, session, handle))
            while win.WaitForSingleObject(handle, 0) == 258 and not (session / "stop").exists():
                if not request.is_file():
                    binaries.idle()
                    if native_editor:
                        surface.idle()
                        # A map with no script consumers may never issue a job.
                        # Drop only speculative data, never live search records.
                        if time.monotonic() - last_job >= 120:
                            native_search.prefetched_snapshot = None
                    if byte_cache and byte_cache.used and time.monotonic() - last_job >= 120:
                        byte_cache.clear()
                    wake.wait()
                    continue
                try:
                    job = _read_request(request)
                except FileNotFoundError:
                    if (session / "withdrawn").exists():
                        break
                    raise
                if native_editor and job == "prime-editor-index":
                    # Advisory only. No profile publication, compiler, cache lock
                    # or reply that could be mistaken for an accepted build.
                    start = time.monotonic()
                    try:
                        count = prime_editor_index(project, engine_dir, native_search, standard_only=standard_only)
                        outcome = dict(candidates=count)
                    except Exception as error:
                        outcome = dict(skipped=str(error)[-512:])
                    with suppress(OSError):
                        write_json(session / "prime.json", dict(outcome, ms=(time.monotonic() - start) * 1000))
                    last_job = time.monotonic()
                    continue
                if not re.fullmatch("[0-9a-fA-F]{32}", job) or (root / job).resolve().parent != root:
                    raise ValueError("Invalid job ID")
                if native_editor:
                    if (session / f"{job}.json").exists():
                        raise ValueError("Reused Editor PCM request")
                    standard_only = run_editor_job(
                        project, session, job, engine_dir=engine_dir, fast_debug=fast, lazy_headers=lazy_headers,
                        search=native_search, binaries=binaries, progress=JobProgress(session, job + "."),
                        promotions=promotions, reuse=surface, standard_only=standard_only)
                    continue
                if (root / job / "result.json").exists():
                    raise ValueError("Reused build request")
                run_job(project, root, job, parent, fast, native_search, linker, uht_host, scans, byte_cache,
                        binaries, engine_dir, scripts)
                last_job = time.monotonic()
    finally:
        win.CloseHandle(handle)


def service_options(argv=None):
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("project", type=Path)
    cli.add_argument("session", type=Path)
    cli.add_argument("owner", type=int)
    cli.add_argument("--engine-dir", type=Path)
    cli.add_argument("--scripts", help="effective project-relative Script Source Directory")
    debug = cli.add_mutually_exclusive_group()
    debug.add_argument("--fast-debug", action="store_true", default=True)
    debug.add_argument("--full-debug", dest="fast_debug", action="store_false")
    cli.add_argument("--resident-uht", action="store_true")
    cli.add_argument("--reuse-dependencies", action="store_true")
    cli.add_argument("--pcm-types", action="store_true")
    cli.add_argument("--pcm-methods", action="store_true")
    cli.add_argument("--reload-functions", action="store_true")
    cli.add_argument("--reload-struct-methods", action="store_true")
    cli.add_argument("--prewarm-definitions", action="store_true")
    cli.add_argument("--native-editor-pcm", action="store_true")
    cli.add_argument("--editor-pcm-graph", choices=("off", "direct", "observed"))
    cli.add_argument("--lazy-headers", action="store_true")
    return cli.parse_args(argv)


def configure_service(args, environment):
    # Resolved once by the Editor, including safe mode. Never pass this to
    # the file builder. Standalone invocations can still use the environment.
    if args.native_editor_pcm and args.editor_pcm_graph is not None:
        environment["UECLING_EDITOR_PCM_GRAPH"] = args.editor_pcm_graph
    # Apply project settings to this service and its children only. Explicit
    # diagnostic or opt-out overrides inherited from the Editor take priority.
    if args.resident_uht:
        environment.setdefault("UECLING_RESIDENT_UHT", "on")
    if args.reuse_dependencies:
        environment.setdefault("UECLING_COMPILE_DISCOVERY", "trial")
    if args.fast_debug and args.pcm_types:
        environment.setdefault("UECLING_PCM_TYPES", "1")
    if args.fast_debug and args.pcm_methods:
        environment.setdefault("UECLING_PCM_METHODS", "1")
    if args.reload_functions:
        environment.setdefault("UECLING_FUNCTION_RELOAD", "1")
    elif args.reload_struct_methods:
        environment.setdefault("UECLING_FUNCTION_RELOAD", "struct")
    if args.prewarm_definitions:
        environment.setdefault("UECLING_FILE_PREFIX", "1")
        environment.setdefault("UECLING_DEEP_PREFIX", "1")


if __name__ == "__main__":
    if sys.version_info < (3, 11):
        sys.exit("UECling requires Python 3.11 or newer")
    args = service_options()
    configure_service(args, os.environ)
    try:
        serve(args.project.resolve(strict=True), args.session.resolve(strict=True), args.owner, args.fast_debug,
              args.engine_dir, args.scripts, native_editor=args.native_editor_pcm, lazy_headers=args.lazy_headers)
    except Exception:
        (args.session / "error.log").write_text(traceback.format_exc(), encoding="utf-8")
        raise
