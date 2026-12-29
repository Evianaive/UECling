"""Win64 file-compile parents owned by a serialized build driver."""

import os
import re
import subprocess
import time
import uuid
from collections import deque


class FileDiagnostic(ValueError):
    """The child completed normally, but rejected the authored source."""


def dispatch_file(slot, build, source, folder, *, provisional=False):
    # Both provisional and authoritative requests choose ONE parent here.
    # Provider generation deliberately uses the raw dispatch() instead.
    if reload := getattr(build, "script_reload", None):
        reload.begin(slot, source, folder)
    if cache := getattr(build, "pcm_companions", None):
        cache.begin(slot, source, folder)
    if prefixes := getattr(build, "file_prefix", None):
        slot.ticket = prefixes.dispatch(slot, build, source, folder)
        if slot.ticket:
            return True
        if provisional and source in prefixes.formal_only:
            if cache:
                cache.pending.pop(folder, None)
            build.report(f"early clone deferred to normal compilation for {source.name}")
            return False
    slot.dispatch(source, folder)
    return True


MISSING_PCM = re.compile(
    r"(?:^|: )(?:fatal )?error: module '([\w.]+)' is needed but has not been provided, "
    r"and implicit use of module files is disabled\s*$", re.M)


class FileClone:
    """One compatible native parent. Every translation unit gets a new child."""

    def __init__(self):
        self.process = None
        self.ticket = None
        self.unsupported_main = None
        self.previous_tu = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        if self.ticket:
            self.ticket.slot.close()
            self.ticket = None
        self.previous_tu = None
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
        main = bool(getattr(build, "typed_clones", False))
        if main and not readonly_modules(flags):
            raise ValueError("The file frontend needs an explicit read-only PCM generation")
        snapshot = build.snapshot([worker, header, *build.global_inputs])
        key = (build.cache, build.directory, flags, inventory, snapshot, main)
        binary = worker, snapshot[str(worker)]
        if main and self.unsupported_main == binary:
            raise ValueError("The file Worker does not support --main-file-v1")
        if (self.process and self.process.poll() is None and self.key == key
                and build.unchanged(self.inputs)):
            return
        self.close()
        self.session = build.cache / "file-parents" / uuid.uuid4().hex
        self.session.mkdir(parents=True)
        (self.session / "anchor.cpp").touch()
        write_response(self.session / "worker.rsp", [*flags, "-c"])
        start = time.perf_counter()
        command = [worker, self.session, header, str(os.getpid()), "120000"]
        if main:
            # Older companions reject the extra argument. Never silently
            # switch typed files back to an interpreter #include wrapper.
            command.append("--main-file-v1")
        with (self.session / "parent.log").open("wb") as log:
            self.process = subprocess.Popen(
                command,
                cwd=build.directory, env=build.environment, stdin=subprocess.DEVNULL,
                stdout=log, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            pid, internal = self.wait(self.session / "ready", 120)
        except ValueError:
            if main and self.process.poll() == 64:
                self.unsupported_main = binary
            raise
        if int(pid) != self.process.pid:
            raise ValueError("Unexpected file parent identity")
        inputs = read_deps(self.session / "preamble.d", build.directory, build.regular_files)
        if header not in inputs:
            raise ValueError("Warm header missing from parent dependencies")
        self.inputs = build.snapshot(inputs)
        self.key = key
        self.pcm_supported = main and (self.session / "pcm-companions-v1").is_file()
        build.report(f"file parent ready pid={pid} prepare_ms={(time.perf_counter()-start)*1000:.3f} "
                     f"native_ms={internal} session={self.session}")

    def dispatch(self, source, directory):
        pending = self.session / "pending"
        pending.write_bytes(f"{source.as_posix()}\n{directory.as_posix()}\n".encode("utf-8"))
        pending.replace(self.session / "request")

    def compile(self, build, worker, header, flags, inventory, source, output, depfile,
                write_response, read_deps, *, on_dispatched=None):
        try:
            self.prepare(build, worker, header, flags, inventory, write_response, read_deps)
            dispatch_file(self, build, source, output.parent)
            if on_dispatched is not None:
                on_dispatched()
        except (OSError, ValueError) as error:
            self.close()
            build.report(f"file clone fallback for {source}: {error}")
            return None
        result = self.receive(build, header, flags, source, output, depfile, read_deps)
        if result is not None and getattr(build, "early_clones", None) is not None:
            build.early_clones.remember(self, build, header, source, output, result)
        return result

    def receive(self, build, header, flags, source, output, depfile, read_deps, *, provisional=False):
        ticket, self.ticket = self.ticket, None
        reader = ticket.slot if ticket else self
        try:
            result = reader.wait(output.parent / "clone-result", 60)
            if ticket:
                ticket.verify()
            code, pid, child, native, clone_ms, child_ms, write_ms, total_ms = result
            # The receipt is optional and advisory. Only the parent's final
            # clone-result and the normal output checks authorize consumption.
            receipt = output.parent / "clone-transfer"
            if receipt.is_file():
                try:
                    with receipt.open("r", encoding="utf-8", errors="replace") as stream:
                        detail = stream.readline(256).strip()
                    build.report(f"clone transfer {output.name} child={child} {detail}")
                except OSError:
                    pass
            elif code == "22":
                build.report(f"clone transfer {output.name} child={child} oversize=unknown "
                             "transfer=failed (worker did not report byte counts)")
            messages = output.parent / "clone.log"
            if (int(pid) == reader.process.pid and int(child) > 0 and child != pid and int(code) in (20, 21)
                    and messages.is_file() and messages.stat().st_size):
                # Reflection can warm only a subset of this TU's module map.
                # Keep the clone read-only. Let the ordinary Worker produce
                # the missing PCM in the locked cache and report its own errors.
                if "-fno-implicit-modules" in flags:
                    missing = MISSING_PCM.search(messages.read_text(encoding="utf-8", errors="replace"))
                    if missing:
                        build.report(f"building cold module {missing[1]} before cloning {source.name}")
                        return None
                if not provisional and hasattr(build, "record_log"):
                    build.record_log(messages)
                build.report(f"file clone diagnostic parent={pid} child={child} child_ms={child_ms}")
                raise FileDiagnostic(f"Clang rejected {source}. See {messages}")
            if int(pid) != reader.process.pid or int(child) <= 0 or child == pid or int(code):
                raise ValueError(f"File clone failed code={code} parent={pid} child={child} native={native}")
            deps = output.parent / "clone.d"
            discovered = read_deps(deps, build.directory, build.regular_files)
            if not {source, header}.issubset(discovered):
                raise ValueError(f"File clone dependencies incomplete for {source}")
            obj = output.parent / "clone.obj"
            if not obj.stat().st_size:
                raise ValueError(f"File clone emitted an empty object for {source}")
            if cache := getattr(build, "pcm_companions", None):
                cache.finish(self, output, obj, provisional)
            deps.replace(depfile)
            if obj != output:
                obj.replace(output)
            kind = "provisional" if provisional else "file"
            build.report(f"{kind} clone {output.name} parent={pid} child={child} clone_ms={clone_ms} "
                         f"child_ms={child_ms} write_ms={write_ms} total_ms={total_ms}")
            if prefixes := getattr(build, "file_prefix", None):
                prefixes.cost(source, child_ms)
            return discovered
        except FileDiagnostic:
            raise
        except (OSError, ValueError) as error:
            if cache := getattr(build, "pcm_companions", None):
                cache.attached.pop(output, None)
            # A missing or failed reply must never be used by the next request.
            reader.close()
            build.report(f"file clone fallback for {source}: {error}")
            return None


def readonly_modules(flags):
    return "-fno-implicit-modules" in flags and any(f.startswith("-fmodule-file=") for f in flags)


def registration_inventory(build, source, flags, inventory):
    # Only the compiler-options parent can omit the changing UUID. The OBJ
    # key still includes the full directory, source bytes and every header.
    # A source directory in the search flags must keep its exact spelling.
    folder = source.parent
    if (folder == getattr(build, "registration_directory", None) and folder.name == "registration"
            and source.name.endswith(".generated.cpp") and str(folder) in inventory
            and folder.parent.parent == build.cache / "generate-registration"
            and re.fullmatch(r"[0-9a-f]{32}", folder.parent.name)
            and not any("generate-registration" in flag.lower() for flag in flags)
            and folder.resolve() == folder and source.resolve() == source
            and list(folder.iterdir()) == [source]):
        inventory = inventory.copy()
        inventory["@registration-source"] = inventory.pop(str(folder))
    return inventory


class FileClonePool:
    """Bounded batches of independent, read-only Clang jobs on one owner.

    Only native children run concurrently. Parent selection, cache updates,
    logging and dependency validation all remain on the build thread.
    """
    def __init__(self, limit):
        if not 1 <= limit <= 3:
            raise ValueError("Reserve a compiler slot for the registration TU")
        self.slots = [FileClone() for _ in range(limit)]
        self.available = list(self.slots)
        self.registration = FileClone()
        self.method_session = None
        self.method_restart = None
        self.prefix = None
        if os.environ.get("UECLING_FILE_PREFIX") == "1":
            from FilePrefix import PrefixService
            self.prefix = PrefixService()
        # Bounded, process-local discovery recipes. No OBJ bytes or extra
        # processes survive a slot change.
        self.recipes = {}
        self.last_sources = {}
        self.joined = False
        self.fill = None
        self.remaining = 0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.method_restart:
            self.method_restart.close()
            self.method_restart = None
        if self.method_session:
            self.method_session.close()
            self.method_session = None
        if self.prefix:
            self.prefix.close()
        for slot in [self.registration, *self.slots]:
            slot.close()

    def objects(self, nodes, compile_one, *, registration=None):
        if self.fill is not None:
            raise RuntimeError("Nested file compilation batch")
        outputs = {}
        pending = deque(nodes)
        if registration is not None:
            pending.appendleft(registration)

        def fill():
            # compile_one performs the ordinary, authoritative OBJ lookup.
            # Only a miss reaching compile() consumes a slot. Bound the
            # entire recursive dispatch chain, including while it unwinds.
            while pending and self.remaining:
                node = pending.popleft()
                outputs[node["id"]] = compile_one(node)

        self.fill = fill
        self.joined = registration is not None
        try:
            while pending:
                self.remaining = len(self.slots)
                fill()
                self.joined = False
        finally:
            self.remaining = 0
            self.fill = None
            self.joined = False
        order = [*nodes, registration] if registration is not None else nodes
        return {node["id"]: outputs[node["id"]] for node in order}

    def compile(self, build, worker, header, flags, inventory, source, output, depfile, write_response, read_deps):
        result = self._compile(build, worker, header, flags, inventory, source, output, depfile,
                               write_response, read_deps)
        if prefixes := getattr(build, "file_prefix", None):
            prefixes.observe(build, worker, header, flags, inventory, source, result,
                             previous_digest=self.last_sources.get(source))
        return result

    def _compile(self, build, worker, header, flags, inventory, source, output, depfile, write_response, read_deps):
        args = build, worker, header, flags, inventory, source, output, depfile, write_response, read_deps
        # A lone implementation can bypass objects() even though discovery
        # launched and drained its clone. Claim it before choosing a scheduler.
        early = getattr(build, "early_clones", None)
        if early is not None:
            result = early.take(build, worker, header, flags, inventory, source, output, depfile)
            if result is not None:
                return result
        if self.fill is None:
            return self.slots[0].compile(*args)
        # This is only an affinity hint. FileClone.prepare revalidates the
        # entire key, worker, header and actual input digests on every use.
        if self.joined and output.stem == "registration":
            slot = self.registration
            args = (build, worker, header, flags, registration_inventory(build, source, flags, inventory),
                    source, output, depfile, write_response, read_deps)
        else:
            hint = build.cache, build.directory, flags, inventory
            slot = next((s for s in self.available if s.process and s.key[:4] == hint), self.available[0])
            self.available.remove(slot)
            self.remaining -= 1
        sibling_failure = None

        def dispatched():
            nonlocal sibling_failure
            try:
                self.fill()
            except Exception as error:
                # Drain this child's answer before propagating a peer's
                # diagnostic. Never mistake the peer's error for IPC failure.
                sibling_failure = error

        try:
            overlap = self.available and readonly_modules(flags)
            result = slot.compile(*args, on_dispatched=dispatched if overlap else None)
        finally:
            if slot is not self.registration:
                self.available.append(slot)
        if sibling_failure is not None:
            raise sibling_failure
        return result
