"""Link-only Win64 audit of the import libraries from an existing Editor profile.

This does not load the generated DLLs. It checks import names, not C++ declarations,
class layout or runtime behavior. Run after changing the engine or native plugins.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile

from ResolveUeModules import ModuleIndex
from Win64UeImports import library_imports


def invoke(*args):
    result = subprocess.run(list(map(str, args)), stdin=subprocess.DEVNULL, capture_output=True,
                            encoding="utf-8", errors="replace", timeout=180)
    if result.returncode:
        raise ValueError(f"{Path(args[0]).name} exited {result.returncode}: "
                         f"{(result.stderr or result.stdout).strip()[:2048]}")
    return result.stdout


def names(text, key):
    # An ordinal-only export has an empty Name. Don't consume the next line.
    return set(re.findall(rf"^[ \t]*{key}:[ \t]+(\S+)", text, re.MULTILINE))


def probe(index, name, llvm, worker, scratch):
    row = dict(module=name)
    dll = index.binaries.get(name)
    if dll is None:
        return dict(row, status="no_target_dll")
    try:
        row["dll"] = str(dll)
        lib = Path(index.library(name))
        row["library"] = str(lib)
        readobj = llvm / "llvm-readobj.exe"
        listing = invoke(llvm / "llvm-nm.exe", "-g", "--defined-only", "--just-symbol-name", lib)
        symbols = {s[6:].rstrip() for s in listing.splitlines() if s.startswith("__imp_")}
        exported = names(invoke(readobj, "--coff-exports", dll), "Name")
        with lib.open("rb") as stream:
            row["library_sha256"] = hashlib.file_digest(stream, "sha256").hexdigest()
        discovered = {s[6:].decode("utf-8", "replace") for s in library_imports(lib, row["library_sha256"])}
        cpp = {s for s in symbols if s.startswith("?")}
        row.update(requested=len(symbols), exports=len(exported), missing_exports=sorted(symbols - exported),
                   dll_only=sorted(exported - symbols), cpp_imports=len(cpp),
                   missing_cpp=sorted(cpp - discovered), unexpected_cpp=sorted(discovered - cpp))
        if not symbols or any(not s or '"' in s or "\0" in s for s in symbols):
            raise ValueError("Expected named Win64 imports")

        # A DLL with no entry point or code can still force every import
        # through the same LLD used by the script compiler.
        with tempfile.TemporaryDirectory(dir=scratch) as folder:
            image = Path(folder) / "probe.dll"
            response = Path(folder) / "link.rsp"
            args = ["/nologo", "/machine:x64", "/dll", "/noentry", "/nodefaultlib", "/lldignoreenv",
                    "/opt:noref", "/opt:noicf", "/threads:1", "/manifest:no", f"/out:{image}", str(lib)]
            args.extend("/include:__imp_" + s for s in sorted(symbols))
            response.write_text(subprocess.list2cmdline(args) + "\n", encoding="utf-8")
            invoke(worker, "--link", response)
            table = invoke(readobj, "--coff-imports", image)
            actual = names(table, "Symbol")
            owners = names(table, "Name")
            row.update(imported=len(actual), providers=sorted(owners), missing_imports=sorted(symbols - actual),
                       unexpected_imports=sorted(actual - symbols))
            if actual != symbols or {s.casefold() for s in owners} != {dll.name.casefold()} or symbols - exported:
                raise ValueError("Import names or provider differ from the target DLL")
            if cpp != discovered:
                raise ValueError("The automatic C++ import index differs from llvm-nm")
        return dict(row, status="verified")
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        return dict(row, status="failed", error=str(exc))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", type=Path, help="UEClingTypedScripts.json or a saved profile.json")
    parser.add_argument("--llvm-bin", type=Path, required=True, help="Folder with llvm-nm and llvm-readobj")
    parser.add_argument("--out", type=Path, required=True, help="New JSON report")
    parser.add_argument("--module", action="append", help="Limit to one or more named C++ modules")
    parser.add_argument("--jobs", type=int, choices=range(1, 5), default=1)
    options = parser.parse_args()
    profile = options.profile.resolve(strict=True)
    plan = json.loads(profile.read_bytes())
    root = (profile.parent / plan.get("directory", ".")).resolve(strict=True)
    files = plan["win64_ue_modules"]
    ubt, uht = ((root / files[k]).read_bytes() for k in ("ubt", "uht"))
    index = ModuleIndex(json.loads(ubt), json.loads(uht))
    available = {name for name, m in index.modules.items() if m["Type"] == "CPlusPlus"}
    selected = set(options.module or available)
    if not selected or not selected <= available:
        parser.error("Expected C++ modules from this UBT export. Unknown: " + ", ".join(sorted(selected - available)))
    worker = (root / plan["worker"]).resolve(strict=True)
    llvm = options.llvm_bin.resolve(strict=True)
    for exe in ("llvm-nm.exe", "llvm-readobj.exe"):
        if not (llvm / exe).is_file():
            parser.error(f"Missing {llvm / exe}")
    out = options.out.resolve()
    if out.exists():
        parser.error(f"Choose a new report path: {out}")
    out.parent.mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(max_workers=options.jobs) as pool:
        rows = list(pool.map(lambda name: probe(index, name, llvm, worker, out.parent), sorted(selected)))
    verified = [r for r in rows if r["status"] == "verified"]
    summary = dict(target=index.target["Name"], modules=len(rows), verified=len(verified),
                   no_target_dll=sum(r["status"] == "no_target_dll" for r in rows),
                   failed=sum(r["status"] == "failed" for r in rows),
                   cpp_imports=sum(r["cpp_imports"] for r in verified),
                   imports=sum(r["imported"] for r in verified), dll_only=sum(len(r["dll_only"]) for r in verified))
    result = dict(summary=summary, worker=str(worker), llvm_bin=str(llvm), jobs=options.jobs,
                  ubt_sha256=hashlib.sha256(ubt).hexdigest(), uht_sha256=hashlib.sha256(uht).hexdigest(), rows=rows)
    with out.open("x", encoding="utf-8") as file:
        json.dump(result, file, indent=2, ensure_ascii=False)
        file.write("\n")
    print(json.dumps(summary))
    return 1 if summary["failed"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
