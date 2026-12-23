"""Classification of edits after normal C++ and UHT checks, without an Editor."""
from copy import deepcopy
import hashlib
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import PropertyReload
from BuildTypedScripts import property_layout


PATH = "/Script/Test.Sample"
FIELD = 'UPROPERTY(EditAnywhere, Category="counter") int32 Value = 7;'
SHELL = '''#pragma once
#include "CoreMinimal.h"
#include "Sample.generated.h"
USTRUCT() struct FPoint { GENERATED_BODY() UPROPERTY() float X = 1.f; };
UCLASS(BlueprintType) class USample : public UObject
{
    GENERATED_BODY()
public:
    @FIELDS@
    UPROPERTY() FPoint Point;
    UFUNCTION(BlueprintCallable) int32 Compute(int32 Delta) const;
    virtual FString GetDesc() override;
};
'''


def header(fields=FIELD):
    return SHELL.replace('@FIELDS@', fields)


class PropertyReloadTests(unittest.TestCase):
    def test_default_proof_is_byte_exact_except_for_plain_int32_literals(self):
        def proof(source):
            return PropertyReload.describe("// 记录默认值\n" + source, PATH, defaults=True)
        old = proof(header())
        new = proof(header(FIELD.replace("7", "-18")))
        self.assertEqual(new["default_shell"], old["default_shell"])
        self.assertEqual(old["fields"][0]["literal"], 7)
        self.assertEqual(new["fields"][0]["literal"], -18)
        self.assertNotIn("literal", old["fields"][1])
        self.assertNotIn("default_shell", PropertyReload.describe(header(), PATH))
        for text in ("017", "2147483648", "-2147483649", "7 * 2", "7u", "FValue()"):
            with self.subTest(text=text):
                result = proof(header(FIELD.replace("7", text)))
                self.assertNotIn("default_shell", result)
                self.assertNotIn("literal", result["fields"][0])
        for other in ("int32 Limit = Value + 1;", "float Cost = 1.f;", "int32 X{7};"):
            result = proof(header(FIELD + " UPROPERTY() " + other))
            self.assertNotIn("default_shell", result)
            self.assertNotIn("literal", result["fields"][0])
        for change in (header().replace("counter", "stats"), header().replace("Value =", "Value  ="),
                       header().replace("1.f", "2.f"), header().replace("Point;", "Point; // note")):
            self.assertNotEqual(proof(change)["default_shell"], old["default_shell"])

    def test_constructor_export_is_native_and_uses_the_correct_registration_unit(self):
        for split in (False, True):
            code = PropertyReload.exports("USample", "Test", native=True, detached=split,
                                          classes=[("USample", "First", "A"), ("AOther", "Next", "B")])
            self.assertIn("UEClingDefaultConstructorForClass", code)
            for name in ("USample", "AOther"):
                binding = f"UEClingBinding_{name}()" if split else f"UEClingNative::BindingFor<{name}>()"
                self.assertIn(f'TEXT("/Script/Test.{name[1:]}")) == 0) return {binding}.Constructor;', code)
        self.assertNotIn("UEClingDefaultConstructorForClass", PropertyReload.exports("USample", "Test"))

    def setUp(self):
        self.first = PropertyReload.describe(header(), PATH)

    def test_schema_marker_only_permits_one_explicit_definition(self):
        text = header().replace('USTRUCT()', 'USTRUCT(BlueprintType, meta=(UEClingSchemaOnly))')
        def schema(src):
            return PropertyReload.describe_schema(src, '/Script/Test')
        previous = schema(text)
        self.assertEqual(previous['path'], '/Script/Test.Point')
        widened = text.replace('X = 1.f;', 'X = 1.f; UPROPERTY() double Y = 2;')
        self.assertEqual(previous['shell'], schema(widened)['shell'])
        self.assertNotEqual(previous['fields'], schema(widened)['fields'])
        self.assertNotEqual(previous['shell'], schema(text.replace('7;', '8;'))['shell'])
        self.assertNotEqual(PropertyReload.describe(text, PATH)['shell'],
                            PropertyReload.describe(widened, PATH)['shell'])
        for invalid in (header(), text.replace('UEClingSchemaOnly', 'UEClingSchemaOnly=false'),
                        text.replace('X = 1.f;', 'X = 1.f; double Hidden;'),
                        text.replace('X = 1.f;', 'X = 1.f; FPoint();'),
                        text.replace('X = 1.f;', 'X = 1.f; UPROPERTY() double x;'),
                        text + text):
            with self.subTest(src=invalid):
                self.assertIsNone(schema(invalid))

    def test_only_properties_vary(self):
        self.assertEqual([f["name"] for f in self.first["fields"]], ["Value", "Point"])
        for edit in (FIELD.replace("7", "17"), FIELD.replace("counter", "other"),
                     FIELD.replace("int32", "float"), "", FIELD + ' UPROPERTY() bool bEnabled;',
                     'UPROPERTY() TArray<int32> List = { 1, 2 }; UPROPERTY() FString Label = TEXT(";{}");',
                     'UPROPERTY() TMap<FName, int32> Counts; UPROPERTY() TObjectPtr<UObject> Ref;'):
            with self.subTest(edit=edit):
                other = PropertyReload.describe(header(edit), PATH)
                self.assertEqual(other["shell"], self.first["shell"])
                self.assertNotEqual(other["fields"], self.first["fields"])
        self.assertEqual(PropertyReload.describe(header('/* UPROPERTY() */ ' + FIELD), PATH), self.first)

    def test_non_property_inputs_are_preserved(self):
        for a, b in (("1.f", "3.f"), ("CoreMinimal", "AnotherHeader"), ("Delta", "Other"),
                     ("public UObject", "public UOther"), ("GetDesc", "AnotherMethod"),
                     ("BlueprintType", "Transient"), ("public:", "private:")):
            with self.subTest(a=a):
                value = PropertyReload.describe(header().replace(a, b), PATH)
                self.assertNotEqual(value and value['shell'], self.first['shell'])
        self.assertIsNone(PropertyReload.describe(header(), "/Script/Test.Other"))
        self.assertIsNotNone(PropertyReload.describe(
            header().replace("USample", "ASample").replace("public UObject", "public AActor"), PATH))

    def test_reject_untracked_or_ambiguous_storage(self):
        for item in ("int32 Hidden;", "void (*Callback)(int);", "USample();", "explicit USample(int Value);",
                     "virtual ~USample();", "UNKNOWN_MACRO()",
                     "UPROPERTY() int32 A, B;", "UPROPERTY() int32 X[3];", "UPROPERTY() uint8 bFlag:1;",
                     "UPROPERTY() static int32 X;", "UPROPERTY() int32 X = 3, Y = 4;",
                     "UPROPERTY() int32 point;", "UPROPERTY() int32 X = Make(",
                     "\n#if WITH_EDITOR\nUPROPERTY() int32 X;\n#endif\n"):
            with self.subTest(item=item):
                self.assertIsNone(PropertyReload.describe(header(item), PATH))
        self.assertIsNone(PropertyReload.describe(header() + "UCLASS() class UExtra {};", PATH))

    def test_registrar_reuses_package_and_does_not_reregister_sibling_types(self):
        for native in (False, True):
            code = PropertyReload.exports("USample", "Test", native=native,
                                          type_checks="ValidateSiblings();", type_bindings="BindSiblings();")
            self.assertIn("Previous->OuterSingleton != Existing", code)
            self.assertIn("Previous->ReloadVersionInfo.Hash + 1u", code)
            self.assertIn("EActiveReloadType::Reinstancing", code)
            self.assertLess(code.index("ValidateSiblings();"), code.index("BindSiblings();"))
            self.assertLess(code.index("BindSiblings();"), code.index("RegisterCompiledInInfo("))
            self.assertNotIn("UEClingRegisterPackage()", code)
            self.assertNotIn("UEClingRegisterFile()", code)
            self.assertEqual(code.count("RegisterCompiledInInfo("), 1)

    def test_structural_install_rebinds_constructors_after_registration(self):
        classes = [('AHolder', 'SuperA', '{}'), ('URecipe', 'SuperB', '{}')]
        props = PropertyReload.exports('AHolder', 'Test', native=True, classes=classes)
        schema = PropertyReload.schema_exports('Test', 'PackageRegistration', [], [], ['SomeStructs'], classes)
        for code in (props, schema):
            for cls, _, _ in classes:
                statement = f'UEClingNative::AdoptConstructor<{cls}>'
                self.assertEqual(code.count(statement), 1)
                self.assertLess(code.index('ProcessNewlyLoadedUObjects('), code.index(statement))
        self.assertIn('nullptr, 0, Selected, 1, nullptr, 0, nullptr, 0', schema)
        self.assertIn('!R.CreateCppStructOps', schema)

    def test_layout_key_changes_with_environment_not_generated_output(self):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        h, cpp, dep, gen = (tmp / x for x in ["Sample.h", "Sample.cpp", "Shared.h", "Sample.gen.cpp"])
        h.write_text(header(), encoding="utf-8")
        cpp.write_text("old body")
        dep.write_text("#define FLAG 1")
        gen.write_text("generated before")
        def sha(path):
            return hashlib.sha256(path.read_bytes()).hexdigest()
        build = SimpleNamespace(
            actions={"generate-g": {"outputs": {"cpp": str(gen)}},
                     "obj-a": {"inputs": list(map(str, (h, cpp, dep, gen)))}},
            generated_include=None, cache=tmp, generated_map_declarations={}, hashes={},
            path=Path, file_hash=sha, snapshot=lambda paths: {str(p): sha(p) for p in paths})
        profile = {"objects": [{"id": "a", "source": str(cpp)}], "links": [{}],
                   "typed_headers": [{"id": "g"}]}
        meta = {"classes": [{"path": PATH}]}
        def layout(plan=profile, flags=()):
            return property_layout(build, plan, h, meta, {"flags": list(flags)})
        before = layout()
        self.assertNotIn("default_base", before)
        def proof():
            return property_layout(build, profile, h, meta, {}, native_defaults=True)["default_base"]
        previous = proof()
        h.write_text(header(FIELD.replace("7", "17")), encoding="utf-8")
        self.assertEqual(previous, proof())
        h.write_text(header(), encoding="utf-8-sig")
        self.assertNotEqual(previous, proof())
        h.write_text(header(), encoding="utf-8")
        gen.write_text("generated again")
        cpp.write_text("new body")
        self.assertNotEqual(previous, proof())
        h.write_text(header(FIELD.replace("7", "17")), encoding="utf-8")
        self.assertEqual(before["base"], layout()["base"])
        self.assertNotEqual(before["fields"], layout()["fields"])
        self.assertNotEqual(before["base"], layout(flags=["-DCHANGED"])["base"])
        dep.write_text("#define FLAG 0")
        self.assertNotEqual(before["base"], layout()["base"])
        other = deepcopy(profile)
        other["typed_headers"][0]["additional_headers"] = [str(tmp / "Other.h")]
        sibling = tmp / "Other.h"
        sibling.write_text("USTRUCT() struct FOther { GENERATED_BODY() };")
        attached = layout(plan=other)
        self.assertEqual(attached["targets"], [PATH])
        sibling.write_text("USTRUCT() struct FOther { GENERATED_BODY() int Changed; };")
        self.assertNotEqual(attached["base"], layout(plan=other)["base"])
        def both(src):
            h.write_text(src, encoding="utf-8")
            schema = {}
            props = property_layout(build, profile, h, meta, {"flags": []}, schema_result=schema)
            return props, schema
        marker = header().replace('USTRUCT()', 'USTRUCT(meta=(UEClingSchemaOnly))')
        props, schema = both(marker)
        edited, wider = both(marker.replace('X = 1.f;', 'X = 1.f; UPROPERTY() int32 Y;'))
        self.assertEqual(schema["base"], wider["base"])
        self.assertNotEqual(props["base"], edited["base"])
        self.assertEqual(wider["fields"][-1]["owner"], "/Script/Test.Point")
        edited, same = both(marker.replace("Value = 7", "Value = 12"))
        self.assertEqual(props["base"], edited["base"])
        self.assertNotEqual(schema["base"], same["base"])
        self.assertEqual(both(header())[1], {})
        build.file_hash = lambda unused: "0" * 64
        with self.assertRaisesRegex(ValueError, "changed while"):
            layout()


if __name__ == "__main__":
    unittest.main()
