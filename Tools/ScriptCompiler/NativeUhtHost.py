"""A project-local .NET worker for UE 5.9 UhtSession.Run, owned by the build queue."""
import hashlib
import os
from pathlib import Path
from queue import Empty, Queue
import subprocess
from threading import Thread

SOURCE = Path(__file__).with_suffix(".cs").resolve()
TIMEOUT = 180


def environment(dotnet):
    cores = min(4, max(1, (os.cpu_count() or 1) - 2))
    return {**os.environ, "DOTNET_ROOT": str(dotnet.parent), "DOTNET_PROCESSOR_COUNT": str(cores),
            "DOTNET_CLI_TELEMETRY_OPTOUT": "1", "DOTNET_NOLOGO": "1"}


def _helper(cache, dotnet, ubt, stamp, output):
    # Compile only our source. Reference installed assemblies in place; none
    # of the engine's binaries are copied to the plugin or the release.
    sdk = dotnet.parent
    compiler = sorted((sdk / "sdk").glob("10.*/Roslyn/bincore/csc.dll"))
    runtime = sorted((sdk / "packs/Microsoft.NETCore.App.Ref").glob("10.*/ref/net10.0"))
    if not compiler or not runtime:
        raise OSError("Bundled .NET SDK compiler or reference pack unavailable")
    files = [*sorted(runtime[-1].glob("*.dll")), *(ubt.parent / (name + ".dll") for name in
              ("EpicGames.Build", "EpicGames.Core", "EpicGames.UHT", "UnrealBuildTool",
               "Microsoft.Extensions.Logging.Abstractions"))]
    ident = hashlib.sha256((stamp + str(compiler[-1]) + str(runtime[-1])).encode()).hexdigest()[:24]
    folder = cache / "uht-host" / ident
    host = folder / "NativeUhtHost.dll"
    if not host.is_file():
        folder.mkdir(parents=True, exist_ok=True)
        rsp = folder / "references.rsp"
        rsp.write_text("\n".join(f'-r:"{file}"' for file in files), encoding="utf-8-sig")
        temp = folder / "pending.dll"
        compile_args = [dotnet, compiler[-1], "-nologo", "-noconfig", "-nostdlib", "-nullable:enable",
                        "-parallel-", "-optimize+", "-target:exe", "-out:"+str(temp), "@"+str(rsp), SOURCE]
        result = subprocess.run(compile_args, cwd=folder, env=environment(dotnet), stdin=subprocess.DEVNULL,
                                stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW,
                                timeout=60)
        if result.returncode:
            raise OSError("Could not compile the UHT host")
        temp.replace(host)
    return host


def _read_lines(stream, messages):
    try:
        with stream:
            for line in stream:
                messages.put(line)
    finally:
        messages.put(None)


class UhtHost:
    def __init__(self):
        self.process = self.key = None
        self.native_inputs = None
        self.resident = self.checked_seed = None
        self.disabled_resident = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        if self.resident:
            self.resident.close()
            self.resident = None
        self._close_worker()

    def _close_worker(self):
        self.native_inputs = None
        self.checked_seed = None
        process, self.process = self.process, None
        if process:
            try:
                process.stdin.close()
                process.wait(timeout=3)
            except (OSError, subprocess.TimeoutExpired):
                if process.poll() is None:
                    process.kill()
                process.wait()

    def run(self, build, dotnet, ubt, project, manifest, stamp, log, *, seed=None):
        key = project, ubt, stamp, bool(seed)
        if self.key != key or not self.process or self.process.poll() is not None:
            self._close_worker()
            with log.with_suffix(".host.log").open("w", encoding="utf-8") as output:
                if seed:
                    from ResidentUht import helper
                    host = helper(build.cache, dotnet, ubt, stamp, output)
                else:
                    host = _helper(build.cache, dotnet, ubt, stamp, output)
            args = [dotnet, "exec", "--runtimeconfig", ubt.with_suffix(".runtimeconfig.json")]
            if not seed:
                args.extend(["--depsfile", ubt.with_suffix(".deps.json")])
            args.extend([host, project, "-rootdirectory="+str(ubt.parents[4])])
            if seed:
                args.append(ubt)
            self.process = subprocess.Popen(args, cwd=host.parent, env=environment(dotnet),
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                encoding="utf-8", errors="replace", creationflags=subprocess.CREATE_NO_WINDOW)
            self.messages = Queue()
            Thread(target=_read_lines, args=(self.process.stdout, self.messages), daemon=True).start()
            self.key = key
        self.process.stdin.write((seed + " " if seed else "") + str(manifest)+"\n")
        self.process.stdin.flush()
        with log.open("w", encoding="utf8") as output:
            while True:
                try:
                    line = self.messages.get(timeout=TIMEOUT)
                except Empty:
                    raise OSError("UHT host timed out") from None
                if line is None:
                    raise OSError("UHT host exited without reporting a result")
                output.write(line)
                if seed and line.startswith("UECLING_SEED "):
                    build.report("UHT resident " + line.split(" ", 1)[1].strip())
                if line.startswith("UECLING_UHT_RESULT "):
                    _, status, elapsed, count, written = line.split()
                    build.report(f"uht pid={self.process.pid} headers={count} written={written} uht_ms={elapsed}")
                    return int(status)
