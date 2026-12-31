"""Script Struct declarations share one reflected-header namespace with the Editor target."""

from pathlib import Path
import json
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from CreateTypedProfile import _reflected_headers, discover_package, header_unit
from BuildTypedScripts import read_generated_metadata, script_includes
from NativeUht import _adapt, make_manifest, use_uht


class ScriptStructHeaderTests(unittest.TestCase):
    def setUp(self):
        # Build.path resolves the declared header before validating metadata.
        # On Windows the temporary directory may use an 8.3 alias.
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.primary = self.root / "Game/Combat/Damage.h"
        self.primary.parent.mkdir(parents=True)
        self.primary.write_text('#pragma once\n#include "Damage.generated.h"\nUSTRUCT() struct FCombatDamage {};')
        self.other = self.root / "Game/UI/damage.h"
        self.other.parent.mkdir(parents=True)

    def test_discovery_reports_both_paths_including_case_variants(self):
        self.other.write_text('# include "damage.generated.h"')
        with self.assertRaisesRegex(ValueError, 'unique') as failure:
            discover_package(self.root)
        for path in [self.primary, self.other]:
            self.assertIn(str(path), str(failure.exception))

    def test_struct_only_package_needs_no_user_cpp_or_dummy_class(self):
        self.assertEqual(discover_package(self.root), (self.primary, [], []))
        self.assertTrue(use_uht(self.primary, "auto"))
        anchor, source = header_unit(self.root, "SampleScripts", self.primary.relative_to(self.root))
        self.assertEqual(anchor.parent, self.root / "Saved/UECling/HeaderUnits/SampleScripts")
        self.assertEqual(source.decode(), f'#include "{self.primary.as_posix()}"\n')
        self.assertFalse(anchor.exists())
        build = SimpleNamespace(directory=self.root, path=lambda s: self.root / s, generated_include=self.root/"gen")
        node = {"source": str(anchor.relative_to(self.root))}
        anchor.parent.mkdir(parents=True)
        anchor.write_bytes(source)
        self.assertEqual(script_includes(build, node, self.primary, managed_profile=True), [str(build.generated_include)])
        anchor.write_bytes(source + b'// user file\n')
        self.assertIn(str(self.primary.parent), script_includes(build, node, self.primary, managed_profile=True))

    def test_class_owner_wins_over_struct_in_another_folder(self):
        header = self.other.with_name("Worker.h")
        header.write_text('#include "Worker.generated.h"\nUCLASS() class UWorker : public UObject {};')
        source = header.with_suffix(".cpp")
        source.write_text('#include "Worker.h"')
        self.assertEqual(discover_package(self.root), (header, [source], [self.primary]))

    def test_generated_library_keeps_the_user_class_as_primary(self):
        library = self.root / "UEClingGenerated/ClingScriptStructLibrary.h"
        owner = self.root / "Weapons/Weapon.h"
        for header in (library, owner):
            header.parent.mkdir()
            header.write_text(f'#include "{header.stem}.generated.h"\nUCLASS() class U{header.stem} : public UObject {{}};')
            header.with_suffix(".cpp").write_text(f'#include "{header.name}"')
            selected, sources, other = discover_package(self.root)
            self.assertEqual(selected, header)
            self.assertEqual(sources[0], header.with_suffix(".cpp"))
            self.assertIn(self.primary, other)
        self.assertIn(library, other)
        owner.with_suffix(".cpp").unlink()
        selected, sources, other = discover_package(self.root)
        self.assertEqual(selected, owner)
        self.assertEqual(sources, [library.with_suffix(".cpp")])
        self.assertIn(library, other)

    def test_local_struct_registration_excludes_external_base_and_defers_installation(self):
        init = """static FPackageRegistrationInfo Z_Registration_Info_UPackage__Script_SampleScripts;
static const UECodeGen_Private::FPackageParams PackageParams = {
    "/Script/SampleScripts", nullptr, 0
};
static FRegisterCompiledInInfo Z_CompiledInDeferPackage_Test(
    Z_Construct_UPackage__Script_SampleScripts, TEXT("/Script/SampleScripts"), info);"""
        cpp = '''#include "Damage.h"
UScriptStruct* Z_Construct_UScriptStruct_FTableRowBase();
#define UHT_STATICS Z_CompiledInDeferFile_Test
const FStructRegisterCompiledInInfo ScriptStructInfo[] = {
    { Z_Construct_UScriptStruct_FCombatDamage, FCombatDamage::StaticStruct, TEXT("CombatDamage"), &Info, CONSTRUCT_RELOAD_VERSION_INFO(1, 2) },
};
static FRegisterCompiledInInfo Z_CompiledInDeferFile_Test{
    TEXT("/Script/SampleScripts"), nullptr, 0, UHT_STATICS::ScriptStructInfo, 1 };'''
        structs = []
        code, classes = _adapt("SampleScripts", [(self.primary, "", cpp)], init, "", structures=structs)
        self.assertEqual(classes, [])
        self.assertEqual(structs, [dict(path="/Script/SampleScripts.CombatDamage",
                                        source=dict(path=str(self.primary), line=3))])
        self.assertIn("bool UEClingInstallScriptStructs()", code)
        self.assertIn("bool UEClingReplaceNativeTypes(", code)
        self.assertIn("UEClingStructOwner(", code)
        self.assertNotIn("UEClingInstallTypedScript()", code)
        self.assertIn("UEClingSelectSessionPackage", code)
        self.assertIn("UEClingPackage_SampleScripts::Ansi", code)
        self.assertIn("UEClingPackage_SampleScripts::Wide", code)
        self.assertIn("UEClingRegisterPackage();\n    UEClingRegisterFile();", code)
        with self.assertRaisesRegex(ValueError, "unsupported UHT struct"):
            _adapt("SampleScripts", [(self.primary, "", cpp.replace("TEXT(", "Unexpected("))], init, "")

    def test_struct_metadata_must_be_owned_and_unique_across_kinds(self):
        path = self.root / "test.json"
        source = dict(path=str(self.primary), line=3)
        entry = dict(path="/Script/SampleScripts.CombatDamage", source=source)
        data = dict(classes=[], structs=[entry], source=source, defaults={}, fields=[], additive_base_header_sha256="",
                    compatibility_header_sha256="e"*64, glue_abi_sha256="f"*64)
        path.write_text(json.dumps(data))
        self.assertEqual(read_generated_metadata(path, self.primary, "SampleScripts"), data)
        with self.assertRaisesRegex(ValueError, "Invalid typed reflection metadata"):
            read_generated_metadata(path, self.other, "SampleScripts")
        for change in (dict(classes=[entry]), dict(structs=[]),
                       dict(structs=[dict(entry, path="/Script/SomeModule.CombatDamage")])):
            path.write_text(json.dumps(dict(data, **change)))
            with self.assertRaisesRegex(ValueError, "struct list"):
                read_generated_metadata(path, self.primary, "SampleScripts")

    def test_alias_and_non_reflected_headers_do_not_reserve_a_name(self):
        for text in ['#pragma once\n#include "Game/Combat/Damage.h"', '// #include "damage.generated.h"']:
            with self.subTest(text=text):
                self.other.write_text(text)
                self.assertEqual(_reflected_headers(self.root), [self.primary])

    def test_uht_include_spelling_cannot_hide_a_collision(self):
        for text in ['#include "DAMAGE.generated.h"', '# include < Damage.generated.h >']:
            with self.subTest(text=text):
                self.other.write_text(text)
                with self.assertRaisesRegex(ValueError, 'unique'):
                    discover_package(self.root)

    def test_native_target_collision_before_uht_subset_selection(self):
        native = r"D:\Project\Plugins\SomePlugin\Source\Other\DAMAGE.h"
        for key in ("ClassesHeaders", "PublicHeaders", "PrivateHeaders", "InternalHeaders"):
            with self.subTest(key=key):
                target = dict(Modules=[dict(Name="ClingRuntime"), dict(Name="Other", **{key: [native]})],
                              TargetSettings={})
                with self.assertRaisesRegex(ValueError, "unique") as failure:
                    make_manifest(target, "SampleScripts", self.primary, self.root / "stage")
                self.assertIn(str(self.primary), str(failure.exception))
                self.assertIn(native, str(failure.exception))
                self.assertNotIn("SampleScripts", [m["Name"] for m in target["Modules"]])
