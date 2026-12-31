"""Exercise native staging without writing to the UE project or starting UBT."""
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from ExportNativeScripts import build_game, export_project, verify_cook_imports


class NativeGameTests(unittest.TestCase):
    def setUp(self):
        self.home = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.root = self.home / "项目 Dev"
        self.out = self.home / "Native"
        self.project = self.root / "Arena.uproject"
        self.write("Arena.uproject", dict(Modules=[dict(Name="Arena", Type="Runtime")],
                                         Plugins=[dict(Name="UECling", Enabled=True), dict(Name="UMG", Enabled=True)]))
        self.write("Source/Arena/Arena.cpp", "// user module")
        self.write("Content/Saved/OldMap.umap", "map")
        self.write("Scripts/Combat/Gun.h", '#include "Gun.generated.h"\nUCLASS() class AGun {};')
        self.write("Scripts/Combat/Gun.cpp", '#include "Gun.h"')
        self.write("Scripts/Combat/Helper.inl", "// template")
        self.write("Scripts/Gun.generated.h", "stale")
        self.write("Scripts/Gun.gen.cpp", "stale")
        self.write("Saved/UECling/worker.exe", "editor only")

    def write(self, relative, text):
        dest = self.root / relative
        dest.parent.mkdir(exist_ok=True, parents=True)
        dest.write_text(json.dumps(text) if isinstance(text, dict) else text, encoding="utf-8")

    def test_custom_folder_keeps_module_identity_and_excludes_old_tree(self):
        self.write("Config/DefaultCling.ini", '[/Script/ClingRuntime.ClingSetting]\n'
                                              'ScriptSourceDirectory="Dev Scripts/Abilities"\n')
        self.write("Dev Scripts/Abilities/Spell.h", '#include "Spell.generated.h"\nUCLASS() class USpell {};')
        self.write("Dev Scripts/Abilities/Spell.cpp", '#include "Spell.h"')
        result = export_project(self.project, self.out)
        self.assertEqual(json.loads(result.read_bytes())["Modules"][-1]["Name"], "ArenaScripts")
        files = self.out / "Source/ArenaScripts/Private/Scripts"
        self.assertEqual({f.name for f in files.rglob("*")}, {"Spell.cpp", "Spell.h"})
        self.assertTrue((self.root / "Scripts/Combat/Gun.cpp").exists())

    def test_same_paths_without_editor_dependencies(self):
        def snapshot():
            return {p: p.read_bytes() for p in self.root.rglob("*") if p.is_file()}
        before = snapshot()
        result = export_project(self.project, self.out)
        self.assertEqual(snapshot(), before)
        self.assertEqual(result, self.out / self.project.name)
        desc = json.loads(result.read_bytes())
        self.assertEqual([m["Name"] for m in desc["Modules"]], ["Arena", "ArenaScripts"])
        self.assertEqual([p["Enabled"] for p in desc["Plugins"]], [False, True])
        self.assertEqual((self.out / "Content/Saved/OldMap.umap").read_text(), "map")
        scripts = self.out / "Source/ArenaScripts/Private/Scripts"
        self.assertEqual({p.name for p in scripts.rglob("*") if p.is_file()}, {"Gun.h", "Gun.cpp", "Helper.inl"})
        self.assertEqual((scripts / "Combat/Gun.cpp").read_bytes(), before[self.root / "Scripts/Combat/Gun.cpp"])
        self.assertFalse((self.out / "Saved").exists())
        self.assertFalse((self.out / "Scripts").exists())
        with self.assertRaises(ValueError):
            export_project(self.project, self.out)

    def test_reject_conflicts_without_partial_project(self):
        with self.assertRaises(ValueError):
            export_project(self.project, self.root / "Saved/Cook")
        with self.assertRaises(ValueError):
            export_project(self.project, self.out, ['Engine"'])
        self.write("Scripts/More/Gun.h", '#include "Gun.generated.h"')
        with self.assertRaises(ValueError):
            export_project(self.project, self.out)
        self.write("Source/ArenaScripts/ArenaScripts.Build.cs", "original")
        with self.assertRaisesRegex(ValueError, "already defines"):
            export_project(self.project, self.out)
        self.assertFalse(self.out.exists())

    def test_configuration_children_reuse_runtime_types_only(self):
        result = export_project(self.project, self.out, script_blueprints=True)
        self.assertEqual(json.loads(result.read_bytes())["Modules"][-1]["Name"], "ClingRuntime")
        runtime = self.out / "Source/ClingRuntime"
        for name in ("ClingScriptBlueprint.h", "ClingScriptBlueprintGeneratedClass.h"):
            self.assertEqual((runtime / "Public" / name).read_bytes(),
                             (Path(__file__).resolve().parents[3] / "Source/ClingRuntime/Public" / name).read_bytes())
        self.assertNotIn("ClingLibrary", (runtime / "ClingRuntime.Build.cs").read_text())
        self.assertFalse((runtime / "Private/ClingScriptMethod.cpp").exists())

    def test_only_the_installed_jobs_runtime_modules_are_hints(self):
        job = "1" * 32
        self.write("Intermediate/UECling/FileScripts/LastInstalled.txt", f"1\n{job}\n{'0'*64}\n{'0'*64}")
        self.write("Plugins/UECling/ModuleBuildInfos.json", dict(
            Name="ArenaEditor", ProjectFile=str(self.project), Modules={"UMG": {}, "UnrealEd": {}}))
        self.write("Intermediate/Build/Win64/ArenaEditor/ArenaEditor.uhtmanifest", dict(
            TargetName="ArenaEditor", Modules=[dict(Name="UMG", ModuleType="EngineRuntime"),
                                                dict(Name="UnrealEd", ModuleType="EngineEditor")]))
        self.write(f"Saved/UECling/FileScripts/{job}/result.json", dict(job=job, ok=True, links={"ArenaScripts": {}},
            ue_modules={"Gun": dict(matches=[dict(module="UMG"), dict(module="UnrealEd")])}))
        self.write("Saved/UECling/FileScripts/newer/result.json", "ignored")
        export_project(self.project, self.out)
        build = (self.out / "Source/ArenaScripts/ArenaScripts.Build.cs").read_text()
        self.assertIn('"UMG"', build)
        self.assertNotIn("UnrealEd", build)
        self.assertNotIn("Editor", build)

    def test_project_plugin_copy_and_custom_profile_guard(self):
        self.write("Plugins/External/GamePlugin.uplugin", {})
        self.write("Plugins/External/Source/GamePlugin.cpp", "// project code")
        self.write("Plugins/External/Intermediate/Editor.obj", "old")
        self.write("Plugins/UECling/UECling.uplugin", {})
        self.write("Plugins/UECling/Source/ThirdParty/worker.exe", "old")
        result = export_project(self.project, self.home / "PluginCopy")
        self.assertTrue((result.parent / "Plugins/External/Source/GamePlugin.cpp").exists())
        self.assertFalse((result.parent / "Plugins/External/Intermediate").exists())
        self.assertFalse((result.parent / "Plugins/UECling").exists())
        self.write("Config/UEClingTypedScripts.json", {})
        with self.assertRaisesRegex(ValueError, "Custom script"):
            export_project(self.project, self.out)
        self.assertFalse(self.out.exists())

    def test_refuse_shared_plugin_state_and_duplicate_runtime(self):
        original = json.loads(self.project.read_bytes())
        self.project.write_text(json.dumps({**original, "AdditionalPluginDirectories": ["../Common/Plugins"]}))
        with self.assertRaisesRegex(ValueError, "AdditionalPluginDirectories"):
            export_project(self.project, self.out)
        original["Modules"].append(dict(Name="clingruntime", Type="Runtime"))
        self.project.write_text(json.dumps(original))
        with self.assertRaisesRegex(ValueError, "already defines ClingRuntime"):
            export_project(self.project, self.out, script_blueprints=True)
        self.assertFalse(self.out.exists())

    def test_plain_project_does_not_copy_authoring_kit_or_generated_files(self):
        self.write("Plugins/Editor/UECppEditor/UECppEditor.uplugin", {})
        self.write("Plugins/Editor/UECppEditor/Binaries/Standalone.dll", "editor code")
        self.write("Scripts/Combat/Gun.gen.cpp", "generated")
        self.write("Scripts/Combat/Gun.generated.cpp", "generated")
        self.write("Scripts/Combat/Gun.generated.h", "generated")
        self.write("Scripts/Combat/Test.hpp", "header")
        self.write("Scripts/Combat/Test.ipp", "templates")
        export_project(self.project, self.out)
        self.assertFalse((self.out / "Plugins/Editor/UECppEditor").exists())
        self.assertFalse((self.out / "Source/ClingRuntime").exists())
        scripts = self.out / "Source/ArenaScripts/Private/Scripts"
        self.assertEqual({p.name for p in scripts.rglob("*") if p.is_file()},
                         {"Gun.h", "Gun.cpp", "Helper.inl", "Test.hpp", "Test.ipp"})

    def test_native_build_stops_at_failed_cook(self):
        project = export_project(self.project, self.out)
        for exe in ("ThirdParty/DotNet/10.0/win-x64/dotnet.exe", "DotNET/UnrealBuildTool/UnrealBuildTool.dll",
                    "Win64/UnrealEditor-Cmd.exe", "DotNET/AutomationTool/AutomationTool.dll"):
            self.write("Engine/Binaries/" + exe, "fixture")
        with patch("ExportNativeScripts.subprocess.run", side_effect=[
                SimpleNamespace(returncode=n) for n in (0, 0, 1)]) as run:
            with self.assertRaisesRegex(ValueError, "Cook exited with 1"):
                build_game(project, self.root, "/Game/Maps/Entry")
            commands = [call.args[0] for call in run.call_args_list]
            self.assertEqual(len(commands), 3)
            for command in commands[:2]:
                self.assertIn("-MaxParallelActions=4", command)
                self.assertIn("-Project=" + str(project), command)
            self.assertIn("-Map=/Game/Maps/Entry", commands[-1])
            self.assertIn("-CoreLimit=4", commands[-1])

    def test_missing_class_even_when_cook_returns_success(self):
        path = self.home / "Cook.log"
        path.write_text("LogDerivedDataCache: Warning: Local file system deprecated\n"
                        "LogLinker: Display: /Script/ClingRuntime\n")
        verify_cook_imports(path, "Arena")
        for warning in ("VerifyImport: Failed to find script package for import object 'Package /Script/ClingRuntime'",
                        "Unable to load BP_C because its class (ClingScriptBlueprintGeneratedClass) does not exist",
                        "Failed to load /Script/ArenaScripts"):
            with self.subTest(warning=warning):
                path.write_text("LogLinker: Warning: " + warning + "\nSuccess - 0 error(s), 1 warning(s)\n")
                with self.assertRaisesRegex(ValueError, "Unresolved script import"):
                    verify_cook_imports(path, "Arena")

    def test_never_export_external_links(self):
        target = self.home / "outside.cpp"
        target.write_text("// outside the project")
        try:
            (self.root / "Scripts/linked.cpp").symlink_to(target)
        except OSError as exc:
            self.skipTest(str(exc))
        with self.assertRaisesRegex(ValueError, "Link in export inputs"):
            export_project(self.project, self.out)
        self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()
