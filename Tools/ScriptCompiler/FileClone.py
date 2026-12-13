"""One Win64 file-compile parent owned by a serialized build driver."""

import os
import re
import subprocess
import time
import uuid


class FileDiagnostic(ValueError):
    """The child completed normally, but rejected the authored source."""


MISSING_PCM = re.compile(
    r"(?:^|: )(?:fatal )?error: module '([\w.]+)' is needed but has not been provided, "
    r"and implicit use of module files is disabled\s*$", re.M)


class FileClone:
    """Only the native preamble survives between requests. Every TU gets a new child."""

    def __init__(self):
        self.process = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        process, self.process = self.process, None
        if process and process.poll() is None:
            try:
                (self.session / "stop").touch()
                process.wait(timeout=3)
            except (OSError, subprocess.TimeoutExpired):
                # Only the specific subprocess created by this driver.
                if process.poll() is None:
                    process.kill()
                process.wait()

    def wait(self, path, timeout):
        deadline = time.monotonic() + timeout
        while not path.is_file():
            if self.process.poll() is not None:
                raise ValueError(f"File parent exited with {self.process.returncode}, see {self.session}")
            if time.monotonic() >= deadline:
                raise ValueError(f"File parent timed out waiting for {path}")
            time.sleep(.002)
        return path.read_text(encoding="utf-8").split()

    def prepare(self, build, worker, header, flags, inventory, write_response, read_deps):
        # flags include the validated PCM generation. Do not tie this parent to
        # an individual script body or to the registration object's lifetime.
        key = (build.cache, build.directory, flags, inventory, build.snapshot([worker, header, *build.global_inputs]))
        if (self.process and self.process.poll() is None and self.key == key
                and build.unchanged(self.inputs)):
            return
        self.close()
        self.session = build.cache / "file-parents" / uuid.uuid4().hex
        self.session.mkdir(parents=True)
        (self.session / "anchor.cpp").touch()
        write_response(self.session / "worker.rsp", [*flags, "-c"])
        start = time.perf_counter()
        with (self.session / "parent.log").open("wb") as log:
            self.process = subprocess.Popen(
                [worker, self.session, header, str(os.getpid()), "120000"],
                cwd=build.directory, env=build.environment, stdin=subprocess.DEVNULL,
                stdout=log, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        pid, internal = self.wait(self.session / "ready", 120)
        if int(pid) != self.process.pid:
            raise ValueError("Unexpected file parent identity")
        inputs = read_deps(self.session / "preamble.d", build.directory, build.regular_files)
        if header not in inputs:
            raise ValueError("Warm header missing from parent dependencies")
        self.inputs = build.snapshot(inputs)
        self.key = key
        build.report(f"file parent ready pid={pid} prepare_ms={(time.perf_counter()-start)*1000:.3f} "
                     f"native_ms={internal} session={self.session}")

    def compile(self, build, worker, header, flags, inventory, source, output, depfile,
                write_response, read_deps):
        try:
            self.prepare(build, worker, header, flags, inventory, write_response, read_deps)
            pending = self.session / "pending"
            pending.write_bytes(f"{source.as_posix()}\n{output.parent.as_posix()}\n".encode("utf-8"))
            pending.replace(self.session / "request")
            result = self.wait(output.parent / "clone-result", 60)
            code, pid, child, native, clone_ms, child_ms, write_ms, total_ms = result
            messages = output.parent / "clone.log"
            if (int(pid) == self.process.pid and int(child) > 0 and child != pid and int(code) in (20, 21)
                    and messages.is_file() and messages.stat().st_size):
                # Reflection can warm only a subset of this TU's module map.
                # Keep the clone read-only. Let the ordinary Worker produce
                # the missing PCM in the locked cache and report its own errors.
                if "-fno-implicit-modules" in flags:
                    missing = MISSING_PCM.search(messages.read_text(encoding="utf-8", errors="replace"))
                    if missing:
                        build.report(f"building cold module {missing[1]} before cloning {source.name}")
                        return None
                if hasattr(build, "record_log"):
                    build.record_log(messages)
                build.report(f"file clone diagnostic parent={pid} child={child} child_ms={child_ms}")
                raise FileDiagnostic(f"Clang rejected {source}. See {messages}")
            if int(pid) != self.process.pid or int(child) <= 0 or child == pid or int(code):
                raise ValueError(f"File clone failed code={code} parent={pid} child={child} native={native}")
            deps = output.parent / "clone.d"
            discovered = read_deps(deps, build.directory, build.regular_files)
            if not {source, header}.issubset(discovered):
                raise ValueError(f"File clone dependencies incomplete for {source}")
            obj = output.parent / "clone.obj"
            if not obj.stat().st_size:
                raise ValueError(f"File clone emitted an empty object for {source}")
            deps.replace(depfile)
            if obj != output:
                obj.replace(output)
            build.report(f"file clone {output.name} parent={pid} child={child} clone_ms={clone_ms} "
                         f"child_ms={child_ms} write_ms={write_ms} total_ms={total_ms}")
            return discovered
        except FileDiagnostic:
            raise
        except (OSError, ValueError) as error:
            # A missing or failed reply must never be used by the next request.
            self.close()
            build.report(f"file clone fallback for {source}: {error}")
            return None
