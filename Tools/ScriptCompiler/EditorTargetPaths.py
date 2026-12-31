"""Bind a moved installed-engine export to the Editor that actually requested the build."""

from functools import lru_cache
import json
from pathlib import Path
import sys


@lru_cache(maxsize=1)
def read_manifest(data):
    return json.loads(data)


def engine_move(project, plugin, core, manifest, engine):
    """Only accept a single missing Engine root and a matching local build identity."""
    if not engine:
        return None, {}
    engine = Path(engine)
    root = Path(manifest["RootLocalPath"]) / "Engine"
    roots = {root, _module_engine(Path(core), "Core")}
    for item in manifest["Modules"]:
        if item["Name"] == "CoreUObject":
            roots.add(_module_engine(Path(item["BaseDirectory"]), "CoreUObject"))
            break
    roots.discard(engine)
    # A junction or alternate spelling of the same local installation needs no remap.
    roots = {p for p in roots if p.resolve() != engine.resolve()}
    if not roots:
        return None, {}
    if len(roots) != 1 or not engine.is_absolute() or engine.name.casefold() != "engine":
        raise ValueError("Inconsistent engine roots in UBT/UHT exports. Rebuild the Editor target locally.")
    old, = roots
    if not old.is_absolute() or old.exists() or ".." in old.parts:
        raise ValueError(f"UBT/UHT reference a different engine ({old}), active Editor uses {engine}. "
                         "Rebuild the Editor target locally instead of mixing installations.")
    checks = {}
    for folder in (engine, plugin, project):
        path = folder / "Binaries/Win64/UnrealEditor.modules"
        if not path.is_file():
            raise ValueError(f"Cannot verify moved engine: missing {path}. Rebuild the Editor target locally.")
        checks[path] = path.read_bytes()
    ids = {json.loads(data).get("BuildId") for data in checks.values()}
    if len(ids) != 1 or not all(ids):
        raise ValueError(f"Editor, project and UECling BuildId mismatch. Cannot relocate {old} to {engine}.")
    for name in ("Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.dll", "Binaries/DotNET/UnrealBuildTool/EpicGames.UHT.dll",
                 "Binaries/ThirdParty/DotNet/10.0/win-x64/dotnet.exe", "Source/Runtime/Core/Core.Build.cs"):
        if not (engine / name).is_file():
            raise ValueError(f"Missing local UE 5.9 development input: {engine / name}")
    return (str(old), str(engine)), checks


def _module_engine(directory, name):
    if tuple(p.casefold() for p in directory.parts[-4:]) != ("engine", "source", "runtime", name.casefold()):
        raise ValueError(f"Unexpected {name} module path: {directory}. Rebuild the Editor target locally.")
    return directory.parents[2]


def remap_path(value, move):
    """Never rewrite a drive, a partial path component, a define or an arbitrary string."""
    if not move or not isinstance(value, str):
        return value
    before, after = move
    size = len(before)
    if (len(value) < size or value[:size].replace("/", "\\").casefold() != before.replace("/", "\\").casefold()
            or (len(value) > size and value[size] not in "/\\")):
        return value
    if ".." in Path(value).parts:
        raise ValueError(f"Unresolved parent component in moved engine input: {value}")
    return after + value[size:]


def localize(target, manifest, move):
    # Mutate only freshly decoded in-memory copies. The original exports and
    # their hashes are still the authorities for invalidation and acceptance.
    print(f"UECling: relocated installed engine from {move[0]} to {move[1]} (verified BuildId)", file=sys.stderr)

    def fields(row, *names):
        for key in names:
            if key in row:
                value = row[key]
                row[key] = ([remap_path(item, move) for item in value] if isinstance(value, list)
                            else remap_path(value, move))

    for binary in target["Binaries"]:
        fields(binary, "File")
    for module in target["Modules"].values():
        fields(module, "Directory", "Rules", "PublicIncludePaths", "PublicSystemIncludePaths", "InternalIncludePaths",
               "PrivateIncludePaths", "PublicLibraries", "PublicSystemLibraryPaths")
    manifest["RootLocalPath"] = str(Path(move[1]).parent)
    for module in manifest["Modules"]:
        fields(module, "BaseDirectory", "IncludePaths", "OutputDirectory", "GeneratedCPPFilenameBase",
               "ClassesHeaders", "PublicHeaders", "InternalHeaders", "PrivateHeaders")
    fields(manifest["TargetSettings"], "TypeDenyListFile", "FunctionKeepListFile")
