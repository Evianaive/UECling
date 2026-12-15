"""Select the plugin's UBT-built allocation family before CRT archives on Win64."""
import hashlib
from pathlib import Path
import re


MODULE = "ClingLoadModule"
BINARY = "UnrealEditor-" + MODULE
TABLE = Path(__file__).resolve().parents[2] / "Source/ThirdParty/ClingLibrary/Public/ClingWin64Operators.inl"
LOCAL_CRT = (b"_tls_index", b"__tlregdtor", b"_Init_thread_abort", b"_Init_thread_epoch",
             b"_Init_thread_footer", b"_Init_thread_header")


def operator_names():
    names = re.findall(rb'^UECLING_WIN64_OPERATOR\("([^"]+)"\)', TABLE.read_bytes(), re.MULTILINE)
    if len(names) != 24 or len(set(names)) != len(names):
        raise ValueError(f"Incomplete UE allocation operator list: {TABLE}")
    return tuple(names)


def validate_library(path, digest, names):
    # This import archive is small. Even on a binary cache hit, verify that
    # its actual contents still match the digest used by the link action.
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Allocation library changed while reading it: {path}")
    if not data.startswith(b"!<arch>\n") or (BINARY + ".dll\0").encode() not in data:
        raise ValueError(f"Rebuild UECling. Invalid Win64 allocation library: {path}")
    for name in LOCAL_CRT:
        if b"__imp_" + name + b"\0" in data:
            raise ValueError(f"Rebuild UECling and restart the Editor. The allocation import library "
                             f"must not supply DLL-local CRT symbol {name.decode()}: {path}")
    for name in names:
        if b"__imp_" + name + b"\0" not in data:
            raise ValueError(f"Rebuild UECling and restart the Editor. Missing UE allocation operator "
                             f"{name.decode()} in {path}")


def prepare_allocation_library(build, links, index=None):
    """The Editor also accepts manual profiles with no UBT lookup."""
    plugin = getattr(build, "allocation_plugin", None)
    if not links:
        return
    if index is not None and MODULE in index.modules:
        path = build.path(index.library(MODULE))
    elif plugin is not None:
        folder = plugin / "Intermediate/Build/Win64/x64/UnrealEditor/Development" / MODULE
        path = build.path(folder / (BINARY + ".lib"))
    else:
        # Standalone worker tests and C++ programs outside UE have no UE allocator.
        return
    if not path.is_file():
        raise ValueError(f"Build the Win64 Development Editor target. Missing UE allocation library: {path}")
    build.binary_paths.add(path)
    validate_library(path, build.file_hash(path), operator_names())
    build.allocation_provider = path
    for link in links:
        libraries = link.setdefault("libraries", [])
        # Lazy COFF archive members are selected in search order. Appending
        # this to the engine imports after msvcrt.lib leaves the CRT in charge.
        libraries[:] = [str(path), *(p for p in libraries if Path(p).name.casefold() != path.name.casefold())]
    build.report(f"UE allocation provider: {path}")
