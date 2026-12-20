"""Serialized Editor-side build queue. This process owns the disposable TU parent."""
import argparse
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

from BuildIncremental import write_json
from BuildTypedScripts import TypedBuild, build_candidate, collect_diagnostics, replace_json
from CreateTypedProfile import create, discover_package
from FileClone import FileClone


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
        raise ValueError(f"Create a script header and implementation under {scripts}")
    header, sources, additional = discover_package(scripts)
    tools = Path(__file__).resolve().parents[2] / "Source/ThirdParty/ClingLibrary/LLVM/bin/RelWithDebInfo"
    worker = tools / "UEClingScriptCompiler.exe"
    profile = create(project, worker, header, sources, fast=fast, additional_headers=additional)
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
        super().__init__(path, profile)
        self.report = self.note
        self.linker = None

    def run_worker(self, mode, response, log):
        if mode == "--link" and self.linker:
            self.record_log(log)
            self.linker.link(self, response, log)
            return
        super().run_worker(mode, response, log)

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


def run_job(project, job_root, job, parent, fast, native_search=None, linker=None, uht_host=None, binary_session=None):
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
                build.linker = linker
                build.uht_host = uht_host
                build.binary_session = binary_session
                if binary_session:
                    before = binary_session.hits, binary_session.misses, binary_session.bytes_reused
                build.versioned_images = True
                build.batch_reflection = True
                build.track_resolved_native_headers = True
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
            if getattr(build, "binary_session", None):
                build.note(f"binary session hits={binary_session.hits-before[0]} "
                           f"hashed={binary_session.misses-before[1]} bytes_reused={binary_session.bytes_reused-before[2]}")
            if build.native_search:
                search = build.native_search
                build.note(f"native search inventory_hits={search.roots} scanned={search.scans} "
                           f"owner_hits={search.owners} checked_paths={search.resolutions}")
            collect_diagnostics(build, result)
            result["built_actions"] = build.built_actions
            result["pcm_cache"] = {"created": sorted(build.new_pcms), "cached": sorted(build.cached_pcms)}
            result["logs"] = [{"stage": stage, "path": str(path)} for stage, path in build.logs]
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
    from BinaryReadSession import BinaryReadSession
    from FileLinker import FileLinker
    from NativeSearch import NativeSearch
    from NativeUhtHost import UhtHost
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
        with FileClone() as parent, FileLinker() as linker, UhtHost() as uht_host, BinaryReadSession() as binaries:
            while win.WaitForSingleObject(handle, 0) == 258 and not (session / "stop").exists():
                if not request.is_file():
                    binaries.idle()
                    time.sleep(0.015)
                    continue
                job = request.read_text(encoding="utf-8-sig").strip()
                request.unlink()
                if not re.fullmatch("[0-9a-fA-F]{32}", job) or (root / job).resolve().parent != root:
                    raise ValueError("Invalid job ID")
                if (root / job / "result.json").exists():
                    raise ValueError("Reused build request")
                run_job(project, root, job, parent, fast, native_search, linker, uht_host, binaries)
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
