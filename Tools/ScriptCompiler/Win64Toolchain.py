"""Translate UBT's Win64 toolset paths without changing the target ABI or its files."""

from functools import lru_cache
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def sdk_paths(response, *, contents=None):
    if contents is None:
        contents = response.read_text(encoding="utf-8-sig")
    paths = dict.fromkeys(Path(a or b) for a, b in re.findall(
        r'^[ \t]*(?:/external:I|-imsvc)[ \t]*(?:"([^"\r\n]+)"|(\S+))[ \t]*\r?$', contents, re.I | re.M))
    vc = [p for p in paths if p.is_absolute() and p.name.lower() == "include" and p.parent.parent.name.lower() == "msvc"]
    sdk = [p for p in paths if p.is_absolute() and p.name.lower() == "ucrt" and p.parent.parent.name.lower() == "include"]
    if len(vc) != 1 or len(sdk) != 1:
        raise ValueError(f"Expected one MSVC and one Windows SDK include root in {response} "
                         f"(found {len(vc)} and {len(sdk)}). Rebuild the project's Win64 Development Editor target.")
    return _paths(vc[0], sdk[0])


def _paths(vc, ucrt):
    windows = ucrt.parents[2] / "Lib" / ucrt.parent.name
    system = [vc, *(ucrt.parent / name for name in ("ucrt", "shared", "um", "winrt"))]
    crt = dict(vc_lib_dir=str(vc.parent / "lib/x64"), ucrt_lib_dir=str(windows / "ucrt/x64"))
    return system, crt, windows / "um/x64/kernel32.lib"


def _vc_ready(vc):
    lib = vc.parent / "lib/x64"
    return ((vc / "vcruntime.h").is_file() and (vc / "vector").is_file() and
            all((lib / name).is_file() for name in ("msvcrt.lib", "msvcprt.lib", "vcruntime.lib")))


def _sdk_ready(ucrt):
    lib = ucrt.parents[2] / "Lib" / ucrt.parent.name
    return ((ucrt / "corecrt.h").is_file() and (ucrt.parent / "shared/winapifamily.h").is_file()
            and (ucrt.parent / "um/Windows.h").is_file() and (ucrt.parent / "winrt").is_dir()
            and (lib / "ucrt/x64/ucrt.lib").is_file() and (lib / "um/x64/kernel32.lib").is_file())


def _environment(name):
    value = os.environ.get(name)
    if value and Path(value).is_absolute():
        yield Path(value)


def _sdk_roots():
    yield from _environment("WindowsSdkDir")
    yield from _environment("UniversalCRTSdkDir")
    if sys.platform == "win32":
        import winreg
        for view in (winreg.KEY_WOW64_32KEY, winreg.KEY_WOW64_64KEY):
            try:
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows Kits\Installed Roots",
                                    0, winreg.KEY_READ | view) as key:
                    yield Path(winreg.QueryValueEx(key, "KitsRoot10")[0])
            except OSError:
                continue


@lru_cache(maxsize=1)
def _visual_studios(installer, interval):
    # Only paid for a moved installation with no usable local UBT or shell hint.
    # Bound retries even on a development machine with no C++ components.
    if not installer.is_file():
        return ()
    try:
        result = subprocess.run([str(installer), "-products", "*", "-all", "-prerelease", "-utf8",
                                 "-property", "installationPath"], capture_output=True, timeout=5, check=True,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        return tuple(Path(p) for p in result.stdout.decode("utf-8-sig").splitlines() if Path(p).is_absolute())
    except (OSError, subprocess.SubprocessError, UnicodeError):
        return ()


def _vc_roots(version):
    yield from _environment("VCToolsInstallDir")
    for vc in _environment("VCINSTALLDIR"):
        yield vc / "Tools/MSVC" / version
    for vs in _environment("VSINSTALLDIR"):
        yield vs / "VC/Tools/MSVC" / version
    if sys.platform == "win32":
        for folder in _environment("ProgramFiles(x86)"):
            installer = folder / "Microsoft Visual Studio/Installer/vswhere.exe"
            for vs in _visual_studios(installer, int(time.monotonic() // 30)):
                yield vs / "VC/Tools/MSVC" / version


def _local_pair(plugin, vc, sdk):
    # These are generated locally for the same Editor. Treat their paths as
    # hints only: never borrow a module's definitions, flags or packing.
    base = plugin / "Intermediate/Build/Win64/x64/UnrealEditor/Development"
    for module in ("ClingRuntime", "ClingEditor"):
        try:
            system, _, _ = sdk_paths(base / module / (module + ".Shared.rsp"))
        except (OSError, ValueError):
            continue
        yield system[0], system[1]
    if vc:
        for root in _vc_roots(vc):
            yield root / "include", None
    if sdk:
        for root in _sdk_roots():
            yield None, root / "Include" / sdk / "ucrt"


# The build service is serialized. Remember successful location hints only,
# not a cached assertion that an installation still exists.
_resolved = {}


def resolve_sdk_paths(response, contents, plugin):
    system, crt, kernel = sdk_paths(response, contents=contents)
    vc, sdk = system[:2]
    local_vc = vc if _vc_ready(vc) else None
    local_sdk = sdk if _sdk_ready(sdk) else None
    if local_vc and local_sdk:
        return system, crt, kernel
    vc_version, sdk_version = vc.parent.name, sdk.parent.name
    if not all(re.fullmatch(r"[0-9]+(?:\.[0-9]+)+", v) for v in (vc_version, sdk_version)):
        raise ValueError(f"Cannot relocate unversioned toolchain in {response}: {vc}, {sdk}")
    key = (plugin, vc, sdk)
    cached = _resolved.get(key)
    if cached:
        if not local_vc and _vc_ready(cached[0]):
            local_vc = cached[0]
        if not local_sdk and _sdk_ready(cached[1]):
            local_sdk = cached[1]
        if local_vc and local_sdk:
            return _paths(local_vc, local_sdk)
    for v, k in _local_pair(plugin, None if local_vc else vc_version, None if local_sdk else sdk_version):
        if not local_vc and v and v.parent.name == vc_version and _vc_ready(v):
            local_vc = v
        if not local_sdk and k and k.parent.name == sdk_version and _sdk_ready(k):
            local_sdk = k
        if local_vc and local_sdk:
            if len(_resolved) >= 8:
                _resolved.clear()
            _resolved[key] = local_vc, local_sdk
            for label, old, new in (("MSVC", vc, local_vc), ("Windows SDK", sdk, local_sdk)):
                if old != new:
                    print(f"UECling: relocated {label} from {old} to {new} (input: {response})", file=sys.stderr)
            return _paths(local_vc, local_sdk)
    missing = [label for label, ok in ((f"MSVC {vc_version} ({vc})", local_vc),
                                       (f"Windows SDK {sdk_version} ({sdk})", local_sdk)) if not ok]
    raise ValueError(f"Missing complete Win64 development files for {', '.join(missing)} from {response}. "
                     "Install the matching version or rebuild the project's Development Editor target locally. "
                     "UECling will not silently change toolchain versions.")
