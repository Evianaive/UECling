"""Proof obligations for a real, file-backed Script Blueprint parent."""
from copy import deepcopy
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildTypedScripts import _class_append_profile
from NativeUht import _append_classes
from PropertyReload import describe


class NativeBlueprintTests(unittest.TestCase):
    def test_only_the_new_isolated_uht_file_can_register(self):
        h, other = Path("ScriptBlueprints/Owner.h"), Path("Sibling.h")
        units = [(h, "", ""), (other, "", "")]
        entries = [("UOwner", h, [], ""), ("USibling", other, [], "")]
        code = _append_classes("Test", "Pkg", units, entries, ["Check(C0)", "Check(C1)"], [], [])
        self.assertIn("Register = &UEClingRegisterFile_0", code)
        self.assertNotIn("UEClingRegisterFile_1", code)
        self.assertNotIn("AdoptConstructor", code)
        self.assertNotIn("SetNativeFunc", code)
        self.assertLess(code.index("Check(C1)"), code.index("if (!bCommit)"))
        self.assertLess(code.index("if (!bCommit)"), code.index("Bind("))
        self.assertLess(code.index("Bind("), code.index("Register();"))
        for extra in ("FStructRegisterCompiledInInfo ScriptStructInfo[] = {}",
                      "FEnumRegisterCompiledInInfo EnumInfo[] = {}"):
            units[0] = (h, "", extra)
            self.assertFalse(_append_classes("Test", "Pkg", units, entries, [], [], []))
        units[0] = (h, "", "")
        entries.append(("UAnother", h, [], ""))
        self.assertFalse(_append_classes("Test", "Pkg", units, entries, [], [], []))

    def test_new_callable_preserves_fixed_shell_but_not_normal_property_key(self):
        declaration = "UFUNCTION(BlueprintCallable) int32 Score(int32 Value) const;"
        method = dict(name="Score", type="int (int) const", access=0, virtual=False,
                      pure=False, static=False, overrides=0)
        row = dict(bases=["UObject"], vfptr=False, vbptr=False, trivial_destructor=False, methods=[method])

        def shape(code, record=row):
            return describe('UCLASS() class UOwner : public UObject { GENERATED_BODY() public: ' + code + ' };',
                            '/Script/Test.Owner', method_record=record)
        old = shape("", dict(row, methods=[]))
        new = shape(declaration)
        self.assertNotEqual(old["shell"], new["shell"])
        self.assertEqual(old["method_shell"], new["method_shell"])
        self.assertEqual({"Score"}, set(new["methods"]))
        for key in ("virtual", "overrides", "pure", "static"):
            blocked = shape(declaration, dict(row, methods=[dict(method, **{key: True})]))
            self.assertNotEqual(old["method_shell"], blocked["method_shell"])
            self.assertEqual({}, blocked["methods"])
        for spec in ("BlueprintNativeEvent", "BlueprintImplementableEvent", "CustomThunk", "Server"):
            self.assertFalse(shape(declaration.replace("BlueprintCallable", "BlueprintCallable," + spec))["methods"])
        self.assertNotEqual(new["methods"], shape(declaration.replace("Value", "Other"))["methods"])
        self.assertNotEqual(new["methods"], shape(declaration, dict(row, methods=[dict(method, access=2)]))["methods"])
        self.assertNotEqual(old["method_shell"], shape("virtual int32 Other();")["method_shell"])
        self.assertIsNone(shape("int32 Hidden;"))
        self.assertNotIn("method_shell", describe("UCLASS() class UOwner : public UObject { GENERATED_BODY() };",
                                                 "/Script/Test.Owner"))

    def test_existing_units_must_keep_all_inputs_flags_and_bodies(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        directory = root / "ScriptBlueprints"
        directory.mkdir()
        paths = [directory / f"{name}.h" for name in ("Owner", "Actor")]
        helper, clone, preamble = root / "Shared.h", root / "Worker.exe", root / "File.h"
        helper.write_text("struct Helper {};")
        preamble.write_text("// No work\n#pragma once\n")
        clone.write_bytes(b"version")
        for path in paths:
            path.write_bytes(b"header")
            path.with_suffix(".cpp").write_bytes(b"implementation")
        digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
        inputs = lambda files: {str(p): digest(p) for p in files}
        build = SimpleNamespace(typed_clones=True, clone_worker=clone, clone_header=preamble,
                                generated_include=root, actions={}, snapshot=inputs, file_hash=digest, path=Path)
        declaration = dict(module="Test", id="registration", objects=["Owner"])
        profile = dict(objects=[dict(id="Owner", source=str(paths[0].with_suffix(".cpp")))],
                       typed_headers=[declaration], links=[dict(id="Test", objects=["Owner"])])
        layout, parts = [], []

        def add(i):
            h = paths[i]
            layout.append((h, None, digest(h), "generated", [h.stem], [], None))
            parts.append(dict(id="part-" + h.stem, arguments=["/Zp8"]))
            build.actions["obj-" + h.stem] = dict(inputs=[str(h), str(helper)])
            build.actions["obj-part-" + h.stem] = dict(inputs=[str(h), str(helper)])

        def proof():
            return _class_append_profile(build, profile, declaration, layout, parts,
                                         inputs([helper, clone, preamble]), [])

        add(0)
        build.actions["obj-registration"] = deepcopy(build.actions["obj-part-Owner"])
        old = proof()
        add(1)
        profile["objects"].append(dict(id="Actor", source=str(paths[1].with_suffix(".cpp"))))
        profile["links"][0]["objects"].append("Actor")
        build.actions["obj-part-Owner"]["inputs"].extend(map(str, (clone, preamble)))
        new = proof()
        self.assertEqual(old["base"], new["base"])
        self.assertTrue(old["units"].items() <= new["units"].items())
        for file in (helper, paths[0].with_suffix(".cpp"), clone, preamble):
            saved = file.read_bytes()
            file.write_bytes(saved + b"changed")
            self.assertNotEqual(proof(), new)
            file.write_bytes(saved)
        parts[0]["arguments"] = ["/Zp16"]
        self.assertNotEqual(proof()["units"][str(paths[0])], old["units"][str(paths[0])])
        build.actions.pop("obj-Owner")
        self.assertIsNone(proof())
