"""Prepare a separate UBT project for cooking a UECling Scripts/ package as native C++.

The editor project stays untouched. Do not enable the live compiler and a module
owning the same /Script/ package in the same executable.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from CreateTypedProfile import discover_package
from ScriptSourceRoot import source_folder


def identifier(name):
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name):
        raise ValueError(f"Invalid UBT module name: {name!r}")
    return name


def module_files(module, dependencies):
    dependencies = sorted({"Core", "CoreUObject", "Engine", *map(identifier, dependencies)})
    if module.lower() in {name.lower() for name in dependencies}:
        raise ValueError(f"Self dependency: {module}")
    names = ", ".join(json.dumps(name) for name in dependencies)
    return {
        module + ".Build.cs": f'''using UnrealBuildTool;
using System.IO;

public class {module} : ModuleRules
{{
    public {module}(ReadOnlyTargetRules Target) : base(Target)
    {{
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        bUseUnity = false;
        PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "Private", "Scripts"));
        PrivateDependencyModuleNames.AddRange(new[] {{ {names} }});
    }}
}}
''',
        "Private/UEClingNativeModule.cpp": f'''#include "Modules/ModuleManager.h"
IMPLEMENT_MODULE(FDefaultModuleImpl, {module});
''',
    }


def installed_dependencies(project, module):
    """Use only the active editor job as a hint. Never copy editor flags, code or import libraries."""
    root = project.parent
    receipt = root / "Intermediate/UECling/FileScripts/LastInstalled.txt"
    if not receipt.is_file():
        return set()
    info = receipt.read_text(encoding="utf-8-sig").splitlines()
    if len(info) != 4 or info[0] != "1" or not re.fullmatch(r"[0-9A-Fa-f]{32}", info[1]):
        return set()
    result = root / "Saved/UECling/FileScripts" / info[1] / "result.json"
    ubt = root / "Plugins/UECling/ModuleBuildInfos.json"
    if not result.is_file() or not ubt.is_file():
        return set()
    data = json.loads(result.read_bytes())
    target = json.loads(ubt.read_bytes())
    if (not data.get("ok") or data.get("job") != info[1] or module not in data.get("links", {})
            or Path(target["ProjectFile"]).resolve() != project or not target["Name"].endswith("Editor")):
        return set()
    name = identifier(target["Name"])
    manifest = root / "Intermediate/Build/Win64" / name / (name + ".uhtmanifest")
    if not manifest.is_file():
        return set()
    uht = json.loads(manifest.read_bytes())
    if uht["TargetName"] != name:
        return set()
    runtime = {m["Name"] for m in uht["Modules"] if m["ModuleType"] in ("EngineRuntime", "GameRuntime")}
    return {m["module"] for obj in data.get("ue_modules", {}).values() for m in obj["matches"]
            if m["module"] in runtime and m["module"] in target["Modules"] and m["module"] != "ClingRuntime"}


def add_asset_runtime(stage, descriptor):
    # Keep /Script/ClingRuntime and the original reflected declarations. The
    # authoring plugin and its compiler, notebook and legacy method VM stay out.
    directory = stage / "Source/ClingRuntime"
    if directory.exists() or any(m["Name"].casefold() == "clingruntime" for m in descriptor["Modules"]):
        raise ValueError("Project already defines ClingRuntime")
    tool = Path(__file__).resolve().parent
    shared = tool.parents[1] / "Source/ClingRuntime"
    for name in ("Public/ClingScriptBlueprint.h", "Public/ClingScriptBlueprintGeneratedClass.h",
                 "Public/ClingMethodSignature.h", "Private/ClingMethodSignature.cpp", "Private/ClingScriptBlueprint.cpp"):
        (directory / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(shared / name, directory / name)
    shutil.copy2(tool / "NativeGame/ClingRuntime.Build.cs.in", directory / "ClingRuntime.Build.cs")
    shutil.copy2(tool / "NativeGame/ClingRuntime.cpp.in", directory / "Private/ClingRuntime.cpp")
    descriptor["Modules"].append(dict(Name="ClingRuntime", Type="Runtime", LoadingPhase="Default"))


def is_link(path):
    return path.is_symlink() or (hasattr(path, "is_junction") and path.is_junction())


def copy_inputs(source, destination, *, scripts=False):
    """Copy ordinary project inputs only. Never traverse junctions or consume previous build products."""
    if is_link(source):
        raise ValueError(f"Link in export inputs: {source}")
    for item in sorted(source.iterdir()):
        if item.name in (".git", ".vs", ".idea"):
            continue
        if is_link(item):
            raise ValueError(f"Link in export inputs: {item}")
        target = destination / item.name
        if item.is_dir():
            copy_inputs(item, target, scripts=scripts)
        elif item.is_file():
            if scripts and (item.suffix.lower() not in {".cpp", ".h", ".inl", ".hpp", ".inc", ".ipp", ".tpp", ".hh"}
                            or item.name.lower().endswith((".generated.cpp", ".generated.h", ".gen.cpp"))):
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(item, target)


def copy_plugins(source, destination):
    """Preserve sibling project plugins with their own source and redistributable dependencies."""
    if not source.is_dir():
        return
    if is_link(source):
        raise ValueError(f"Link in project plugins: {source}")
    for folder in sorted(source.iterdir()):
        if not folder.is_dir() or folder.name in (".git", ".vs", ".idea"):
            continue
        descriptor = list(folder.glob("*.uplugin"))
        if any(f.stem.casefold() in {"uecling", "uecppeditor"} for f in descriptor):
            continue
        if is_link(folder):
            raise ValueError(f"Link in project plugins: {folder}")
        target = destination / folder.name
        if not descriptor:
            copy_plugins(folder, target)
            continue
        for item in folder.iterdir():
            if item.name in ("Saved", "Intermediate", "DerivedDataCache", ".git", ".vs", ".idea"):
                continue
            if is_link(item):
                raise ValueError(f"Link in project plugin inputs: {item}")
            if item.is_dir():
                copy_inputs(item, target / item.name)
            else:
                target.mkdir(exist_ok=True, parents=True)
                shutil.copy2(item, target / item.name)


def export_project(project, output, dependencies=(), *, script_blueprints=False):
    project = Path(project).resolve(strict=True)
    root = project.parent
    destination = Path(output)
    output = destination.resolve()
    if is_link(destination) or output.exists() or output.is_relative_to(root):
        raise ValueError("Use a new output directory outside the authoring project")
    if project.suffix.lower() != ".uproject" or not (root / "Source").is_dir():
        raise ValueError("Expected a C++ .uproject")
    if (root / "Config/UEClingTypedScripts.json").exists():
        raise ValueError("Custom script profiles require an explicit native build plan")
    source = root / source_folder(root)
    descriptor = json.loads(project.read_text(encoding="utf-8-sig"))
    module = identifier(project.stem + "Scripts")
    if (root / "Source" / module).exists() or any(
            m["Name"].casefold() == module.casefold() for m in descriptor.get("Modules", [])):
        raise ValueError(f"Project already defines {module}")
    descriptor.setdefault("Modules", []).append(dict(Name=module, Type="Runtime", LoadingPhase="Default"))
    for plugin in descriptor.get("Plugins", []):
        if plugin["Name"].casefold() in {"uecling", "uecppeditor"}:
            plugin["Enabled"] = False
    if descriptor.get("AdditionalPluginDirectories"):
        raise ValueError("External AdditionalPluginDirectories would share build state with the authoring project")
    generated = module_files(module, {*dependencies, *installed_dependencies(project, module)})
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".uecling-", dir=output.parent) as temporary:
        stage = Path(temporary) / "Project"
        for name in ("Source", "Config", "Content", "Build"):
            folder = root / name
            if folder.is_dir():
                copy_inputs(folder, stage / name)
        copy_plugins(root / "Plugins", stage / "Plugins")
        if script_blueprints:
            add_asset_runtime(stage, descriptor)
        native = stage / "Source" / module
        scripts = native / "Private/Scripts"
        copy_inputs(source, scripts, scripts=True)
        discover_package(scripts)
        for name, content in generated.items():
            file = native / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(content, encoding="utf-8")
        (stage / project.name).write_text(json.dumps(descriptor, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        stage.rename(output)
    return output / project.name


def verify_cook_imports(cooked, project_name):
    """UE may report a successful Cook even when an asset's class was lost."""
    packages = ("/Script/ClingRuntime", "/Script/ClingKismet", f"/Script/{project_name}Scripts")
    with cooked.open(encoding="utf-8", errors="replace") as lines:
        for line in lines:
            if "Warning:" not in line:
                continue
            missing_package = any(p in line for p in packages) and any(
                word in line for word in ("VerifyImport", "Failed to load", "Failed to find",
                                          "Can't find", "CreateExport", "Could not find"))
            missing_class = "Unable to load" in line and "class (ClingScriptBlueprint" in line
            if missing_package or missing_class:
                raise ValueError(f"Unresolved script import. Check --script-blueprints and asset migration. "
                                 f"{line.strip()} See {cooked}")


def build_game(project, engine_root, game_map=None, *, isolated_ddc=False):
    """Run UBT, Cook and Stage serially. Only call this for the newly exported project."""
    root = project.parent
    name = identifier(project.stem)
    if game_map and not re.fullmatch(r"/(?:Game|Engine)/(?:[\w-]+/)*[\w-]+", game_map):
        raise ValueError("Expected a map package such as /Game/Maps/Entry")
    engine = Path(engine_root).resolve(strict=True)
    if (engine / "Engine").is_dir():
        engine = engine / "Engine"
    bin_dir = engine / "Binaries"
    ubt = bin_dir / "DotNET/UnrealBuildTool/UnrealBuildTool.dll"
    uat = bin_dir / "DotNET/AutomationTool/AutomationTool.dll"
    editor = bin_dir / "Win64/UnrealEditor-Cmd.exe"
    dotnet = bin_dir / "ThirdParty/DotNet/10.0/win-x64/dotnet.exe"
    for tool in (dotnet, ubt, editor, uat):
        if not tool.is_file():
            raise ValueError(f"Expected an installed UE 5.9 Win64 tool: {tool}")
    log = root / "Saved/NativeBuild"
    temp = log / "Temp"
    temp.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TEMP=str(temp), TMP=str(temp))

    def run(label, command, cwd=root):
        output = log / (label + ".log")
        print(f"{label}  {output}", flush=True)
        with output.open("wb") as stream:
            result = subprocess.run(command, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT)
        if result.returncode:
            raise ValueError(f"{label} exited with {result.returncode}. See {output}")
        return output

    for target in (name + "Editor", name):
        run(target, [dotnet, ubt, target, "Win64", "Development", f"-Project={project}", "-MaxParallelActions=4",
                     "-WaitMutex", "-NoHotReloadFromIDE", "-NoXGE", "-NoUBA", "-NoUBALocal"], engine / "Source")
    cooked = run("Cook", [editor, project, "-run=Cook", "-TargetPlatform=Windows", "-SkipZenStore",
                 "-CookProcessCount=1", "-CoreLimit=4", "-unattended", "-NullRHI", "-NoSound", "-NoP4",
                 "-NoCrashReportClient", "-stdout", "-FullStdOutLogOutput", "-LiveCoding=false",
                 *(["-DDC=(InstalledEnginePak,Local)", f"-LocalDataCachePath={root / 'DerivedDataCache'}"] if isolated_ddc else []),
                 *([f"-Map={game_map}"] if game_map else [])])
    verify_cook_imports(cooked, name)
    stage = root / "Saved/StagedBuilds"
    run("Stage", [dotnet, uat, f"-ScriptsForProject={project}", "-nocompile", "-nocompileuat", "BuildCookRun",
                  f"-project={project}", "-noP4", "-installed", "-unattended", "-utf8output", "-platform=Win64",
                  "-clientconfig=Development", f"-target={name}", "-nobuild", "-skipbuildeditor", "-skipcook",
                  "-stage", "-pak", "-iostore", "-nodebuginfo", "-ubtargs=-MaxParallelActions=4",
                  f"-stagingdirectory={stage}"])
    executable = stage / "Windows" / (name + ".exe")
    if not executable.is_file():
        raise ValueError(f"Missing staged game: {executable}")
    return executable


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("project", type=Path)
    parser.add_argument("output", type=Path, help="new directory for the independent C++ project")
    parser.add_argument("--dependency", action="append", default=[], help="additional runtime module")
    parser.add_argument("--script-blueprints", action="store_true", help="retain native configuration child classes")
    parser.add_argument("--build-with", type=Path, metavar="UE_5.9", help="build and stage Win64 Development in the copy")
    parser.add_argument("--map", help="optional cook map package, e.g. /Game/Maps/Entry")
    parser.add_argument("--isolated-ddc", action="store_true", help="use a separate local Cook cache inside the copy")
    args = parser.parse_args()
    try:
        if (args.map or args.isolated_ddc) and not args.build_with:
            parser.error("Cook options require --build-with")
        project = export_project(args.project, args.output, args.dependency, script_blueprints=args.script_blueprints)
        print(project, flush=True)
        if args.build_with:
            print(build_game(project, args.build_with, args.map, isolated_ddc=args.isolated_ddc))
    except (ValueError, OSError) as exc:
        sys.exit(f"Export failed: {exc}")
