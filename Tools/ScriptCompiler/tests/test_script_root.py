"""UE authoring, compiler service and standalone tools must agree on the input tree."""

from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import Build
from ScriptSourceRoot import source_folder
from TypedBuildService import ensure_profile, service_options


class ScriptRootTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.config = self.root / "Config/DefaultCling.ini"
        self.config.parent.mkdir()
        self.project = self.root / "Demo.uproject"
        self.project.write_text("{}")

    def test_settings_override_and_default_without_creating_sources(self):
        self.assertEqual(source_folder(self.root), Path("Scripts"))
        for encoding in ("utf-8-sig", "utf-16"):
            self.config.write_text('[Other]\nScriptSourceDirectory=Other\n'
                                   '[/Script/ClingRuntime.ClingSetting]\n'
                                   'ScriptSourceDirectory=Initial\n;ScriptSourceDirectory=ignored\n'
                                   'ScriptSourceDirectory = "Dev Scripts\\角色/"\n'
                                   '[Other]\nScriptSourceDirectory=StillOther\n', encoding=encoding)
            self.assertEqual(source_folder(self.root), Path("Dev Scripts/角色"))
        options = service_options(["Demo", "Root", "1", "--scripts=Editor Override/Abilities"])
        self.assertEqual(source_folder(self.root, options.scripts), Path("Editor Override/Abilities"))
        self.assertFalse((self.root / "Scripts").exists())

    def test_invalid_root_does_not_discover_or_fall_back_to_old_tree(self):
        for bad in ("", ".", "a/..", "../Shared", r"..\Scripts", "/elsewhere", "C:/UE", "C:relative",
                    r"\\server\share", 'Dev"/Src', "A//B", "dir./Test", "Saved/UECling", "INTERMEDIATE", "Binaries"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                source_folder(self.root, bad)

    def test_manual_plan_wins_even_when_setting_missing(self):
        manual = self.config.with_name("UEClingTypedScripts.json")
        manual.write_bytes(b"{}")
        self.assertEqual(ensure_profile(self.project, self.root, True, scripts="../invalid"), manual)
        self.assertEqual(manual.read_bytes(), b"{}")

    def test_only_editor_root_supplies_sources(self):
        for name in ("Scripts", "Dev Scripts/Abilities"):
            folder = self.root / name
            folder.mkdir(parents=True)
            (folder / "Types.h").write_text('#include "Types.generated.h"\nUSTRUCT() struct FExample {};')
            (folder / "Types.cpp").write_text('#include "Types.h"')
        with patch("TypedBuildService.create", return_value={}) as create:
            ensure_profile(self.project, self.root, True, scripts="Dev Scripts/Abilities")
        self.assertEqual(create.call_args.args[2], folder / "Types.h")
        self.assertEqual(create.call_args.args[3], [folder / "Types.cpp"])
        self.assertEqual(create.call_args.kwargs["script_root"], folder.relative_to(self.root))

    def test_quote_invalidation_only_tracks_the_active_mirror(self):
        build = Build(self.root / "plan.json", dict(version=1, worker="w.exe", cache="cache",
                                                    script_root="Alternate/Dev"), None, None)
        build.script_header_root = self.root / "generated"
        self.assertEqual(build.script_quote_roots(["-iquote", str(self.root / "Scripts")]), [])
        self.assertEqual(build.script_quote_roots(["-iquote", str(self.root / "Alternate/Dev")]),
                         [self.root / "Alternate/Dev"])
