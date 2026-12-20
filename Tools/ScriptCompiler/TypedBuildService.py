"""Serialized Editor-side build queue. This process owns the disposable TU parent."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import ctypes
from ctypes import wintypes
import json
import os
from pathlib import Path
import re
import sys
import time
import traceback

from BuildIncremental import Build, MissingReadOnlyModule, digest, validate_names, write_json
from BuildTypedScripts import TypedBuild, build_candidate, collect_diagnostics, replace_json
from CreateTypedProfile import create, discover_package
from FileClone import FileClone, FileClonePool, MISSING_PCM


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


def ensure_profile(project, job_root, fast):
    # Hand-authored profiles always win and are never rewritten. Generated
    # profiles live under Saved and are derived again from the current exports.
    manual = project.parent / "Config/UEClingTypedScripts.json"
    if manual.exists():
        return manual
    scripts = project.parent / "Scripts"
    if not scripts.is_dir():
        raise ValueError(f"Create a script header under {scripts}")
    header, sources, additional = discover_package(scripts)
    tools = Path(__file__).resolve().parents[2] / "Source/ThirdParty/ClingLibrary/LLVM/bin/RelWithDebInfo"
    worker = tools / "UEClingScriptCompiler.exe"
    profile = create(project, worker, header, sources, fast=fast, additional_headers=additional, automatic=True)
    profile["directory"] = str(project.parent)
    clone = tools / "UEClingFileCompileCloneWorker.exe"
    if clone.is_file():
        profile["win64_typed_clone"] = str(clone)
    profile_path = job_root / "UEClingTypedScripts.json"
    unchanged_text(profile_path, json.dumps(profile, indent=2, ensure_ascii=True) + "\n")
    return profile_path


class EditorBuild(TypedBuild):
    def __init__(self, path, profile, output):
        self.output = output
        self.start = time.perf_counter()
        self.times = []
        self.progress_count = 0
        self.events = []
        self.new_pcms = set()
        self.cached_pcms = set()
        self.pcm_check_seconds = 0.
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
        # Only complete SHA-256 reads on independent paths may overlap.
        pending = []
        for path in paths:
            cached = self.binary_cache.digest(path, pending.append)
            if cached is not None:
                self.hashes[str(path)] = cached
        if len(pending) == 1:
            self.hashes[str(pending[0])] = digest(pending[0])
        elif pending:
            with ThreadPoolExecutor(max_workers=min(slots, len(pending))) as pool:
                values = list(pool.map(digest, pending))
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

    def unchanged(self, previous):
        slots = getattr(self, "scan_jobs", 1) - 1  # reserve the registration worker
        if slots > 1 and self.binary_cache:
            names = [key for key in previous if key.endswith(".pcm") and key not in self.hashes]
            if len(names) > 1:
                start = time.perf_counter()
                paths = [path for name in names if (path := Path(name)).is_relative_to(self.cache / "pcm")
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

    def compile(self, node, parent, suffix, action_kind=None, *, overlap=None):
        start = time.perf_counter()
        output = super().compile(node, parent, suffix, action_kind, overlap=overlap)
        if suffix == "obj" and node["id"] == "registration" and not overlap:
            mode = "batch" if getattr(self.file_parent, "joined", False) else "serial"
            self.note(f"registration {mode} action_ms={(time.perf_counter()-start)*1000:.3f}")
        return output

    def objects(self, nodes, layers):
        if (not getattr(self, "overlap_registration", False) or layers or len(nodes) < 2
                or nodes[-1]["id"] != "registration" or not nodes[-1].get("header_module_map")):
            return super().objects(nodes, layers)
        validate_names(nodes, "object")
        parents = getattr(self, "file_parent", None)
        if (isinstance(parents, FileClonePool) and getattr(self, "clone_registration", False)
                and "registration" in self.clone_objects):
            return parents.objects(nodes[:-1], lambda node: self.compile(node, None, "obj"), registration=nodes[-1])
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
        item = {"stage": value, "ms": round((time.perf_counter() - self.start) * 1000, 3)}
        if timed:
            self.times.append(item)
        # Never overwrite a file the Editor might be reading. A progress
        # update is advisory. Only result.json can authorize adoption.
        try:
            write_json(self.output / f"stage-{self.progress_count}.json", item)
        except OSError as error:
            self.note(f"Progress unavailable for {value}: {error}")
        else:
            self.progress_count += 1

    @contextmanager
    def header_modules(self, module_map, key, arguments):
        # The same PCM can serve discovery, an implementation and registration.
        # Count files once per job. An OBJ-only hit never opens this context.
        with super().header_modules(module_map, key, arguments) as inputs:
            previous = {p for p in inputs if p.endswith(".pcm")}
            self.cached_pcms.update(previous - self.new_pcms)
            if not previous:
                self.publish_progress("pcm")
            yield inputs
        self.new_pcms.update(p for p in inputs if p.endswith(".pcm") and p not in previous)
        if not previous:
            self.publish_progress(self.stage)

    def note(self, message):
        self.events.append(message)
        print(message, file=sys.stderr, flush=True)


def run_job(project, job_root, job, parent, fast, native_search=None, linker=None, uht_host=None, scan_pool=None):
    directory = job_root / job
    result = dict(version=1, job=job, ok=False, stage="profile", generation=None, compatibility=None,
                  links={}, graph=None, diagnostics=[], service_pid=os.getpid())
    start = time.perf_counter()
    build = None
    with (directory / "compiler.log").open("w", encoding="utf-8") as log, redirect_stdout(log), redirect_stderr(log):
        try:
            profile_path = ensure_profile(project, job_root, fast)
            text = profile_path.read_text(encoding="utf-8-sig")
            (directory / "profile.json").write_text(text, encoding="utf-8", newline="")
            profile = json.loads(text)
            build = EditorBuild(profile_path, profile, directory)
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
                build.versioned_images = True
                # Only independent scans and read-only object readers can
                # overlap. The build thread owns the caches and linker.
                serial = os.environ.get("UECLING_SERIAL_BUILD") == "1"
                build.scan_jobs = compiler_slots()
                build.overlap_registration = build.scan_jobs > 1
                build.clone_registration = (build.overlap_registration and isinstance(parent, FileClonePool)
                                            and os.environ.get("UECLING_REGISTRATION_CLONE") != "off")
                build.batch_reflection = True
                build.track_resolved_native_headers = True
                companion = profile.get("win64_typed_clone")
                if (scan_pool and native_search and profile.get("win64_header_journal") is True
                        and not serial and companion and os.environ.get("UECLING_DEPENDENCY_SCAN") != "off"):
                    path = build.path(companion)
                    if path.is_file():
                        build.binary_paths.add(path)
                        build.scan_executable = path
                        build.scan_pool = scan_pool
            if native_search and profile.get("win64_header_journal") is True:
                native_search.begin()
                build.native_search = native_search
            build_candidate(build, profile, profile_path, result, job_root / "compile_commands.json", parent,
                            managed_profile=profile_path.parent == job_root)
            result["allocation_library"] = build.allocation_provider.name
        except Exception as error:
            result["ok"] = False
            result["stage"] = build.stage if build else "profile"
            result["diagnostics"].append(dict(stage=result["stage"], severity="error", message=str(error)))
            traceback.print_exc()
        if build:
            if build.native_search:
                search = build.native_search
                build.note(f"native search inventory_hits={search.roots} scanned={search.scans} "
                           f"owner_hits={search.owners} checked_paths={search.resolutions}"
                           + (f" partial_owner_hits={search.partial_owners}" if search.partial_owners else ""))
                if not result["ok"]:
                    search.rollback()
                    build.note("Native search kept the last successful directory inventories and journal cursors.")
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
        result["elapsed_ms"] = round((time.perf_counter() - start) * 1000, 3)
        print("result", result["stage"], result["elapsed_ms"], "ms")
    # The Editor accepts only the pending job ID and an unchanged profile.
    write_json(directory / "result.json", result)
    # The filename can become visible to the Editor while the Win32 rename
    # still holds the destination open. Publish readiness only after it returns.
    (directory / "result.ready").touch(exist_ok=False)
    return result


def serve(project, session, owner, fast):
    from FileLinker import FileLinker
    from NativeSearch import NativeSearch
    from NativeUhtHost import UhtHost
    from ScanService import ScanPool
    native_search = NativeSearch()
    root = project.parent / "Saved/UECling/FileScripts"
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
    try:
        with file_parents() as parent, FileLinker() as linker, UhtHost() as uht_host, ScanPool() as scans:
            while win.WaitForSingleObject(handle, 0) == 258 and not (session / "stop").exists():
                if not request.is_file():
                    time.sleep(0.015)
                    continue
                job = request.read_text(encoding="utf-8-sig").strip()
                request.unlink()
                if not re.fullmatch("[0-9a-fA-F]{32}", job) or (root / job).resolve().parent != root:
                    raise ValueError("Invalid job ID")
                if (root / job / "result.json").exists():
                    raise ValueError("Reused build request")
                run_job(project, root, job, parent, fast, native_search, linker, uht_host, scans)
    finally:
        win.CloseHandle(handle)


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("project", type=Path)
    cli.add_argument("session", type=Path)
    cli.add_argument("owner", type=int)
    debug = cli.add_mutually_exclusive_group()
    debug.add_argument("--fast-debug", action="store_true", default=True)
    debug.add_argument("--full-debug", dest="fast_debug", action="store_false")
    args = cli.parse_args()
    try:
        serve(args.project.resolve(strict=True), args.session.resolve(strict=True), args.owner, args.fast_debug)
    except Exception:
        (args.session / "error.log").write_text(traceback.format_exc(), encoding="utf-8")
        raise
