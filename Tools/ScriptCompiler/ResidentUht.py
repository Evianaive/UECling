"""Verified UE 5.9 resident native types. Only build in the managed project's cache.

The adapter uses private UHT implementation details. Do not attempt a best-
effort transformation on another UHT, or write to an engine checkout.
"""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from NativeUhtHost import SOURCE, environment

SEED = SOURCE.with_name("UhtSessionSeed.cs")
HOST = SOURCE.with_name("ResidentUhtHost.cs")
ADAPTER = Path(__file__).resolve()
# Win64 5.9 CL 61469031. Check both the installed assembly and its sources.
ASSEMBLY_SHA = "bdf71b804ffb02ca24830690c2ff1548371a982fa66ee5fcabc214e8c898ceed"
SOURCE_SHA = "2c6a4dc96972a086b50a46e9f9fb80e56d339aacad34c125b6767ff4774f2c7e"


def eligible(data, native):
    settings = data["TargetSettings"]
    modules = data["Modules"]
    return (bool(native) and len(modules) >= 2 and not data.get("UhtPlugins")
            and settings.get("CompiledInObjectFormat") == "Params"
            and not any(settings.get(k) for k in ("TypeDenyListFile", "FunctionKeepListFile",
                                                   "EnableInputCacheRead", "EnableInputCacheWrite"))
            and not any(m.get("HasVerse") for m in modules)
            and modules[-1].get("SaveExportedHeaders") is True
            and all(m.get("SaveExportedHeaders") is False and
                    modules[-1]["Name"] not in m.get("ModuleDependencies", []) for m in modules[:-1]))


def _adapt(work, sources):
    def text(key):
        return sources[key].read_text(encoding="utf-8-sig")

    def put(key, value):
        path = work / key
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text(value, encoding="utf-8")
        sources[key] = path

    def edit(src, old, new, count=1):
        if src.count(old) != count:
            raise ValueError("Unsupported UHT source layout")
        return src.replace(old, new)

    # Thread-local recycled parsers refer to the most recent header's message
    # site and token reader. Drop these at a header boundary, including failure.
    for key,needle,drop in [
        ('Parsers/UhtSpecifierParser.cs','private static readonly ThreadLocal<UhtSpecifierParser?> s_tls = new(() => null);','if (s_tls.IsValueCreated) s_tls.Value = null;'),
        ('Tokenizer/UhtTokenReplayReader.cs','private static readonly ThreadLocal<Stack<UhtTokenReplayReader>> s_tlsStack = new(() => new Stack<UhtTokenReplayReader>());','if (s_tlsStack.IsValueCreated) s_tlsStack.Value!.Clear();')
    ]:
        put(key, edit(text(key),needle,needle+'\n        internal static void ReleaseHeader() { '+drop+' }'))
    key = 'Utils/UhtInstanceCache.cs'
    needle='private static readonly ConcurrentBag<T> s_bag = [];'
    put(key, edit(text(key),needle,needle+'\n        internal static void DiscardReturned() => s_bag.Clear();'))
    key = 'Utils/UhtSession.cs'
    s = text(key)
    s = edit(s,'private int _count = 0;', 'private int _count = 0;\n\t\t\tpublic void Seed(TypeCounter parent) => _count = parent._count;')
    s = edit(s,'public UhtNamespace GlobalNamespace { get; }','public UhtNamespace GlobalNamespace { get; private set; }')
    s = edit(s,'UhtModule module = new(this, manifestModule, index);','if (Resident != null && index < Resident.Modules.Count) continue;\n\t\t\t\t\tUhtModule module = new(this, manifestModule, index);')
    s = edit(s,'foreach (UhtModule module in Modules)','foreach (UhtModule module in WorkModules)',4)
    s = edit(s,'Parallel2.ForEach(_headerFiles, headerFile =>','Parallel2.ForEach(WorkHeaders, headerFile =>')
    s = edit(s,'foreach (UhtHeaderFile headerFile in _headerFiles)','foreach (UhtHeaderFile headerFile in WorkHeaders)',2)
    a=s.index('private void RecursiveStructCheck()')
    s=s[:a]+edit(s[a:],'foreach (UhtHeaderFile headerFile in HeaderFiles)','foreach (UhtHeaderFile headerFile in WorkHeaders)')
    for n in ('_sourceNameSymbolTable','_engineNameSymbolTable'):
        s = edit(s,n+' = new UhtSymbolTable(TypeCount);',n+' = Resident?.'+n+'.Fork(TypeCount) ?? new UhtSymbolTable(TypeCount);')
    a=s.index('private void TryHeader(')
    b=s.index('#endregion',a)
    s=s[:a]+edit(s[a:b],'HandleException(headerFile.MessageSource, e);\n\t\t\t}',"""HandleException(headerFile.MessageSource, e);
            }
            finally
            {
                UhtSpecifierParser.ReleaseHeader();
                UhtTokenReplayReaderBorrower.ReleaseHeader();
            }""")+s[b:]
    put(key, s)
    key = 'Utils/UhtSymbolTable.cs'
    s = text(key)
    s = edit(s,'internal sealed class UhtSymbolTable\n\t{','''internal sealed class UhtSymbolTable
    {
        private UhtSymbolTable(UhtSymbolTable parent, int capacity) : this(capacity)
        {
            Array.Copy(parent._symbols, _symbols, parent._symbols.Length);
            _casedCount = parent._casedCount;
            _casedDictionary = new(parent._casedDictionary, StringComparer.Ordinal);
            _caselessDictionary = new(parent._caselessDictionary, StringComparer.OrdinalIgnoreCase);
        }
        public UhtSymbolTable Fork(int capacity) => new(this,capacity);''')
    put(key, s)
    key = 'Exporters/CodeGen/UhtCodeGenerator.cs'
    s = text(key)
    s = edit(s,'Factory.Session.Modules','Factory.Session.WorkModules',2)
    s = edit(s,'foreach (UhtModule module in Session.Modules)','foreach (UhtModule module in Session.WorkModules)')
    s = edit(s,'List<Task?> prereqs = [];','''List<Task?> prereqs = [];
            if (Session.Resident?.CachedGenerator is {} parent)
            {
                Array.Copy(parent.ModuleInfos,ModuleInfos,parent.ModuleInfos.Length);
                Array.Copy(parent.HeaderInfos,HeaderInfos,parent.HeaderInfos.Length-1);
                Array.Copy(parent.PackageInfos,PackageInfos,parent.PackageInfos.Length-1);
                Array.Copy(parent.ObjectInfos,ObjectInfos,parent.ObjectInfos.Length-1);
            }''')
    s = edit(s,'foreach (UhtHeaderFile headerFile in Session.SortedHeaderFiles)\n\t\t\t{','''foreach (UhtHeaderFile headerFile in Session.SortedHeaderFiles)
            {
                if (Session.Resident != null && headerFile.HeaderFileTypeIndex < Session.Resident.HeaderFiles.Count) continue;''')
    s = edit(s,'Task.WaitAll([.. moduleTasks]);','Task.WaitAll([.. moduleTasks]);\n            if (Session.Resident == null) Session.CachedGenerator = this;')
    put(key, s)


def _sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _stage_sources(root, work):
    # Compile the same snapshot that passed the version check, even if a
    # concurrent engine update later changes the files on disk.
    sources, hashes = {}, {}
    for path in sorted(root.rglob("*.cs")):
        rel = path.relative_to(root)
        if {"obj", "bin"}.intersection(rel.parts):
            continue
        raw = path.read_bytes()
        name = rel.as_posix()
        hashes[name] = hashlib.sha256(raw).hexdigest()
        copied = work / rel
        copied.parent.mkdir(parents=True, exist_ok=True)
        copied.write_bytes(raw)
        sources[name] = copied
    if hashlib.sha256(json.dumps(hashes, sort_keys=True).encode()).hexdigest() != SOURCE_SHA:
        raise OSError("Resident UHT requires the matching UE 5.9 source snapshot")
    _adapt(work, sources)
    return [*sources.values(), SEED]


def helper(cache, dotnet, ubt, stamp, output):
    engine = ubt.parents[3]
    root = engine / "Source/Programs/Shared/EpicGames.UHT"
    sdk = dotnet.parent
    compilers = sorted((sdk / "sdk").glob("10.*/Roslyn/bincore/csc.dll"))
    packs = sorted((sdk / "packs/Microsoft.NETCore.App.Ref").glob("10.*/ref/net10.0"))
    if not compilers or not packs or not root.is_dir() or _sha(ubt.with_name("EpicGames.UHT.dll")) != ASSEMBLY_SHA:
        raise OSError("No matching local resident UHT adapter for this engine")
    compiler, runtime = compilers[-1], packs[-1]
    token = hashlib.sha256((stamp + SOURCE_SHA + str(compiler) + str(runtime)).encode()).hexdigest()[:24]
    folder = cache / "uht-host" / ("resident-" + token)
    folder.mkdir(parents=True, exist_ok=True)
    host = folder / "ResidentUhtHost.dll"
    library = folder / "EpicGames.UHT.dll"
    receipt = folder / "compiled.json"
    if host.is_file() and library.is_file() and receipt.is_file():
        if json.loads(receipt.read_bytes()) == [_sha(host), _sha(library)]:
            return host

    refs = [*sorted(runtime.glob("*.dll")), *(ubt.with_name(n + ".dll") for n in (
        "EpicGames.Build", "EpicGames.Core", "EpicGames.IoHash", "Microsoft.Extensions.Logging.Abstractions"))]
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        work = Path(tmp)
        sources = _stage_sources(root, work)
        analyzers = sorted((runtime.parents[1]/"analyzers/dotnet/cs").glob("System.*.dll"))

        def compile_cs(target, kind, files, extra):
            args = ["-nologo", "-utf8output", "-nostdlib", "-langversion:preview", "-parallel-",
                    "-optimize+", "-unsafe+", "-nullable:enable", "-deterministic+", "-target:" + kind,
                    f'-out:"{work / target.name}"', *extra, *(f'-r:"{p}"' for p in refs),
                    *(f'"{p}"' for p in files)]
            rsp = work / "compiler.rsp"
            rsp.write_text("\n".join(args), encoding="utf-8-sig")
            result = subprocess.run([dotnet, compiler, "-noconfig", "@" + str(rsp)],
                cwd=work, env=environment(dotnet), stdin=subprocess.DEVNULL, stdout=output,
                stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW, timeout=90)
            if result.returncode:
                raise OSError(f"Could not build {target.name} with the local SDK")

        compile_cs(library, "library", sources, [f'-analyzer:"{f}"' for f in analyzers])
        compile_cs(host, "exe", [SOURCE, HOST], ["-main:ResidentUhtHost", f'-r:"{ubt}"',
                                                f'-r:"{work / library.name}"'])
        for path in (library, host):
            (work / path.name).replace(path)
        receipt.write_text(json.dumps([_sha(host), _sha(library)]), encoding="utf-8")
    return host


def prime(build, dotnet, ubt, project, stamp, original, headers, key, metadata):
    """Prepare only the in-memory UHT state behind a restored Editor receipt.

    A hit supplies the ordered module names and expected inputs. Recreate the
    manifest from this target, then run both generators in a disposable tree.
    Nothing from that tree may become the job's registration output.
    """
    from concurrent.futures import ThreadPoolExecutor
    from types import SimpleNamespace
    from NativeUht import _cache_key, _native_headers, make_manifest
    from NativeUhtPlan import FIELDS
    import time

    owner = build.uht_host
    if (owner.resident or owner.process or owner.disabled_resident == stamp or build.scan_jobs < 3
            or build.resident_mode != "on" or not build.native_uht_headers):
        return
    native = dict(build.native_uht_headers)
    messages = []
    context = SimpleNamespace(cache=build.cache, report=messages.append, resident_mode="on")

    def prepare():
        receipt = json.loads(metadata.read_bytes()).get("warmup")
        if not receipt:
            return False
        modules = {m["Name"]: m for m in original["Modules"]}
        # The dependency index can select only some headers in each module.
        # Preserve the manifest's order, spelling and visibility groups.
        selected = []
        for name in receipt["modules"]:
            module = dict(modules[name], SaveExportedHeaders=False)
            for group in FIELDS:
                if group in module:
                    module[group] = [p for p in module[group] if str(Path(p)) in native]
            selected.append(module)
        if {str(p) for p in _native_headers(selected)} != set(native):
            messages.append("UHT warmup skipped (native inputs changed)")
            return False
        expected = {**native, **{str(p): key["inputs"][str(p)] for p in headers}}
        with tempfile.TemporaryDirectory(dir=context.cache, prefix="prime-uht-") as temp:
            directory = Path(temp)
            data = make_manifest(original, key["module"], headers[0], directory, headers[1:])
            data["Modules"] = [*selected, data["Modules"][-1]]
            seed = _cache_key(data, stamp, native)
            if seed != receipt["seed"] or not eligible(data, native):
                messages.append("UHT warmup skipped (manifest or environment changed)")
                return False
            (directory / "uht").mkdir()
            status = run(context, owner, dotnet, ubt, project, directory / "script.uhtmanifest",
                         stamp, directory / "generator.log", data, expected, native)
            return status == 0 and owner.resident and owner.resident.checked_seed == seed

    # The service checks the action graph on the other slots. It drains this
    # future before any OBJ miss, retry or unlock, even if a scan fails.
    start = time.perf_counter()
    pool = build.uht_startup.enter_context(ThreadPoolExecutor(max_workers=1))
    try:
        task = pool.submit(prepare)
    except RuntimeError:
        return
    build.scan_jobs -= 1

    def finish():
        wait = time.perf_counter()
        build.scan_jobs += 1
        try:
            ready = bool(task.result())
        except Exception as error:
            messages.append(f"UHT warmup skipped ({type(error).__name__})")
            ready = False
        if not ready:
            owner.close()
        for line in messages:
            build.report(line)
        end = time.perf_counter()
        build.report(f"UHT startup ready={int(ready)} elapsed_ms={(end-start)*1000:.3f} wait_ms={(end-wait)*1000:.3f}")

    build.uht_startup.callback(finish)


def _files(directory):
    files = {}
    for p in directory.iterdir():
        if not p.is_file() or p.suffix not in (".cpp", ".h", ".json"):
            raise ValueError(f"Unexpected UHT output {p.name}")
        files[p.name] = p
    if not files:
        raise ValueError("No UHT outputs")
    return files


def run(build, owner, dotnet, ubt, project, plan, stamp, log, data, expected, native):
    """Run in a separate output tree. None requests a clean stock fallback."""
    from NativeUht import _cache_key, _check_reads, _host_pass, _write_plan
    from NativeUhtHost import UhtHost

    if owner.resident is None:
        owner.resident = UhtHost()
    host = owner.resident
    key = _cache_key(data, stamp, native)
    stage = plan.parent / "resident"
    out = stage / "uht"
    final = plan.parent / "uht"
    request = stage / plan.name
    output = stage / "generator.log"
    def disable(error):
        host.close()
        owner.disabled_resident = stamp
        build.report(f"UHT resident disabled ({error}). Using stock UHT.")

    try:
        out.mkdir(parents=True)
        script = dict(data["Modules"][-1], OutputDirectory=str(out),
                      GeneratedCPPFilenameBase=str(out / (data["Modules"][-1]["Name"] + ".gen")))
        seed = dict(data, Modules=data["Modules"][:-1], ExternalDependenciesFile=str(stage / "native.deps"))
        seed_data = json.dumps(seed).encode()
        request.with_suffix(".native.uhtmanifest").write_bytes(seed_data)
        full = dict(data, Modules=[*seed["Modules"], script], ExternalDependenciesFile=str(stage / "script.deps"))
        observed = expected.copy()
        _write_plan(request, full, observed)
        status = host.run(build, dotnet, ubt, project, request, stamp, output,
                          seed=key + " " + hashlib.sha256(seed_data).hexdigest())
        if status == 1:
            host.checked_seed = None
            build.report("UHT resident discarded the script request. Checking diagnostics in stock UHT.")
            return None
        if status:
            raise OSError("The isolated UHT rejected this request")
        _check_reads(request, observed)
        files = _files(out)
        build.report(f"UHT resident verified reads={len(observed)} native={len(native)}")
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        disable(error)
        return None
    if build.resident_mode == "verify" or host.checked_seed != key:
        # Always compare the first generation of each native environment.
        # The original host owns that result, even when the comparison fails.
        stock = _host_pass(build, owner, dotnet, ubt, project, plan, stamp, log, data, expected, native)
        try:
            if stock:
                raise OSError("Stock UHT rejected resident output")
            regular = _files(final)
            if files.keys() != regular.keys() or any(p.read_bytes() != regular[n].read_bytes()
                                                      for n, p in files.items()):
                raise ValueError("Resident UHT output differs from stock")
            host.checked_seed = key
            build.report(f"UHT resident matched stock files={len(files)}")
        except (OSError, ValueError) as error:
            disable(error)
        return stock
    # Never retry in an output directory partially populated by the adapter.
    try:
        shutil.copyfile(output, log)
        for name, p in files.items():
            shutil.copyfile(p, final / name)
    except OSError as error:
        raise ValueError("Failed to stage verified UHT output") from error
    return 0
