"""Win64 Editor exports from another machine must not override the local build's ABI."""
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import EditorTargetPaths as paths
import NativeUhtPlan
import Win64Toolchain as win


class InstalledToolchainTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.engine = self.root / "Local/Engine"
        self.remote = self.root / "Farm/Engine"
        self.project = self.root / "Game"
        self.plugin = self.project / "Plugins/UECling"
        self.vc = self.root / "Visual Studio/VC/Tools/MSVC/14.44.35207/include"
        self.sdk = self.root / "Windows Kits/10/Include/10.0.22621.0/ucrt"
        self.old_vc = self.remote / "MSVC" / self.vc.parent.name / "include"
        self.old_sdk = self.remote / "Include" / self.sdk.parent.name / "ucrt"
        self.response = self.project / "Game.Shared.rsp"
        self.fallback = self.plugin / "Intermediate/Build/Win64/x64/UnrealEditor/Development/ClingRuntime/ClingRuntime.Shared.rsp"
        self.old = self.rsp(self.old_vc, self.old_sdk)
        self.write(self.response, self.old)
        self.write(self.fallback, self.rsp(self.vc, self.sdk))
        self.install(self.vc, self.sdk)
        # Never search the test machine or launch vswhere in a fixture.
        for name in ("_vc_roots", "_sdk_roots"):
            stub = patch.object(win, name, return_value=())
            stub.start()
            self.addCleanup(stub.stop)
        win._resolved.clear()
        self.addCleanup(win._resolved.clear)

    @staticmethod
    def rsp(vc, sdk):
        return f'/Zp8\n/external:I "{vc}"\n/external:I"{sdk}"\n'

    @staticmethod
    def write(path, contents=""):
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text(contents, encoding="utf-8")

    def install(self, vc, sdk):
        _, crt, kernel = win._paths(vc, sdk)
        for f in (vc / "vcruntime.h", vc / "vector", sdk / "corecrt.h", sdk.parent / "um/Windows.h",
                  sdk.parent / "shared/winapifamily.h", sdk.parent / "winrt/wrl.h", kernel,
                  Path(crt["ucrt_lib_dir"]) / "ucrt.lib"):
            self.write(f)
        for name in ("msvcrt", "msvcprt", "vcruntime"):
            self.write(Path(crt["vc_lib_dir"]) / (name + ".lib"))

    def resolve(self, contents=None):
        return win.resolve_sdk_paths(self.response, contents or self.old, self.plugin)

    def test_healthy_export_skips_discovery(self):
        with patch.object(win, "_local_pair", side_effect=AssertionError):
            self.assertEqual(self.resolve(self.rsp(self.vc, self.sdk)), win._paths(self.vc, self.sdk))

    def test_relocate_once_and_prefer_repaired_export(self):
        original = self.response.read_bytes()
        with patch.object(win, "_local_pair", wraps=win._local_pair) as calls:
            self.assertEqual(self.resolve(), win._paths(self.vc, self.sdk))
            self.assertEqual(self.resolve(), win._paths(self.vc, self.sdk))
            self.assertEqual(calls.call_count, 1)
            self.install(self.old_vc, self.old_sdk)
            self.assertEqual(self.resolve(), win._paths(self.old_vc, self.old_sdk))
        self.assertEqual(self.response.read_bytes(), original)

    def test_missing_library_invalidates_location(self):
        _, crt, _ = self.resolve()
        (Path(crt["vc_lib_dir"]) / "vcruntime.lib").unlink()
        with self.assertRaisesRegex(ValueError, "MSVC 14.44.35207"):
            self.resolve()

    def test_never_substitute_different_toolset_or_partial_sdk(self):
        for old, label in ((self.old.replace("14.44.35207", "14.43.10000"), "MSVC 14.43"),
                           (self.old.replace("10.0.22621.0", "10.0.19041.0"), "Windows SDK 10.0.19041")):
            with self.assertRaisesRegex(ValueError, label):
                self.resolve(old)
        with self.assertRaisesRegex(ValueError, "Expected one MSVC"):
            self.resolve(self.old + self.rsp(self.vc, self.sdk))

    def test_partial_move_keeps_valid_half_and_all_libs_consistent(self):
        self.install(self.old_vc, self.sdk)
        self.assertEqual(self.resolve(), win._paths(self.old_vc, self.sdk))

    def test_environment_fallback_does_not_mix_versions(self):
        self.fallback.unlink()
        with patch.object(win, "_vc_roots", return_value=(self.vc.parent,)), \
             patch.object(win, "_sdk_roots", return_value=(self.sdk.parents[2],)):
            self.assertEqual(self.resolve(), win._paths(self.vc, self.sdk))

    def move(self):
        return paths.engine_move(self.project, self.plugin, self.remote / "Source/Runtime/Core",
                                 {"RootLocalPath": str(self.remote.parent), "Modules": []}, self.engine)

    def build_id(self, folder, value):
        self.write(folder / "Binaries/Win64/UnrealEditor.modules", json.dumps({"BuildId": value}))

    def test_reject_other_installations_or_different_build_ids(self):
        for directory in (self.engine, self.plugin, self.project):
            self.build_id(directory, "61469031")
        self.build_id(self.project, "123")
        with self.assertRaisesRegex(ValueError, "BuildId mismatch"):
            self.move()
        self.remote.mkdir(parents=True)
        with self.assertRaisesRegex(ValueError, "different engine"):
            self.move()

    def test_move_engine_only_by_complete_components(self):
        for directory in (self.engine, self.plugin, self.project):
            self.build_id(directory, "61469031")
        for name in ("Binaries/DotNET/UnrealBuildTool/UnrealBuildTool.dll", "Binaries/DotNET/UnrealBuildTool/EpicGames.UHT.dll",
                     "Binaries/ThirdParty/DotNet/10.0/win-x64/dotnet.exe", "Source/Runtime/Core/Core.Build.cs"):
            self.write(self.engine / name)
        move, checks = self.move()
        self.assertEqual(len(checks), 3)
        other = str(self.remote) + "Other"
        name = str(self.remote / "Source/Object.h")
        target = {"Binaries": [{"File": other}], "Modules": {"Core": {"PublicIncludePaths": [name, other],
                  "PublicDefinitions": [name]}}}
        manifest = {"Modules": [{"Name": "CoreUObject", "PublicHeaders": [name]}], "TargetSettings": {}}
        paths.localize(target, manifest, move)
        self.assertEqual(target["Binaries"][0]["File"], other)
        self.assertEqual(target["Modules"]["Core"]["PublicDefinitions"], [name])
        self.assertEqual(target["Modules"]["Core"]["PublicIncludePaths"], [str(self.engine / "Source/Object.h"), other])
        types = NativeUhtPlan.NativeTypes(f"UEClingUHT1\tabc\t1\n{name}\tUObject\t", "abc", move)
        self.assertEqual(types.select("UObject", manifest["Modules"])[0]["PublicHeaders"], [str(self.engine / "Source/Object.h")])
        with self.assertRaisesRegex(ValueError, "parent component"):
            paths.remap_path(str(self.remote / ".." / "Other"), move)
