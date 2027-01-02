# Copyright 2027 Evianaive
# SPDX-License-Identifier: Apache-2.0

import copy
import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from zipfile import ZipFile

import release_notes as notes


class TestReleaseNotes(unittest.TestCase):
    def setUp(self):
        self.spec = json.loads(Path(__file__).with_name("example.json").read_text(encoding="utf-8"))
        self.base, self.bundle = notes.package_names(self.spec["ue"])

    def test_example(self):
        title, body = notes.render(self.spec)
        self.assertEqual(title, "UECling 2027.01.01 R2")
        self.assertEqual(body.count("<details>"), 1)
        en, zh = body.split("<summary>中文说明</summary>")
        self.assertIn(self.spec["zh"]["summary"], zh)
        self.assertNotIn(self.spec["zh"]["summary"], en)
        self.assertTrue(zh.rstrip().endswith("</details>"))
        for name in self.spec["assets"]:
            self.assertEqual(body.count(f"/releases/download/{self.spec['tag']}/{name})"), 1)
        self.assertEqual([s for s in en.splitlines() if s.startswith("## ")], [
            "## Downloads", "## Installation and upgrades", "## What's changed", "## Compatibility"])

    def test_without_optional_bundle(self):
        self.spec["assets"].remove(self.bundle)
        self.assertNotIn("UECling + UECppEditor", notes.render(self.spec)[1])

    def test_wrong_target_missing_digest_or_duplicate(self):
        for error in ("ue", "digest", "duplicate", "tag", "link", "notes"):
            with self.subTest(error):
                s = copy.deepcopy(self.spec)
                if error == "ue":
                    s["ue"] = "5.8"
                if error == "digest":
                    s["assets"].remove(notes.SUMS)
                if error == "duplicate":
                    s["assets"].append(self.base)
                if error == "tag":
                    s["tag"] = "../master"
                if error == "link":
                    s["links"][0]["url"] = "file:///machine"
                if error == "notes":
                    s["zh"]["scope"] = ""
                with self.assertRaises(ValueError):
                    notes.render(s)

    def test_early_release(self):
        s = dict(self.spec, stage="Archive", version="1.0.0-alpha", llvm="16", tag="v1.0.0-llvm16-cling-demo",
                 assets=[notes.DEMO], sha256="a" * 64, links=[])
        for locale in ("en", "zh"):
            s[locale] = dict(summary="Example", scope="Unknown")
        title, body = notes.render(s)
        self.assertEqual(title, "UECling 1.0.0-alpha")
        self.assertIn(s["sha256"], body)
        self.assertNotIn("Plugins/", body)
        self.assertNotIn(notes.SUMS, body)
        self.assertNotIn("UE 5.9", body)

    def test_sdk_instructions_must_identify_the_correct_build(self):
        worker = notes.BIN + "UEClingScriptCompiler.exe"
        tag = self.spec["tag"]
        commit = "b" * 40
        spec = dict(self.spec, tag=tag.removesuffix("-r2"))
        data = dict(llvm_version=spec["llvm"], uecling_tag=spec["tag"], uecling_commit=commit,
                    files=[dict(path=worker, sha256="d" * 64)])
        kit = {worker: "d" * 64}
        notes.verify_sdk(spec, kit, data, f"Use {commit} ({spec['tag']}).")
        with self.assertRaisesRegex(ValueError, "Wrong release tag"):
            notes.verify_sdk(self.spec, kit, data)
        with self.assertRaisesRegex(ValueError, "Stale SDK instructions for uecling_tag"):
            notes.verify_sdk(spec, kit, data, f"Use {commit} ({tag}).")
        with self.assertRaisesRegex(ValueError, "Stale SDK instructions for uecling_commit"):
            notes.verify_sdk(spec, kit, data, "Use the previous source tree.")

    def test_zip_contents(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            def emit(name, members):
                with ZipFile(root / name, "w") as z:
                    for p, content in members.items():
                        z.writestr(p, content)

            def manifest():
                rows = [notes.digest(p) + "  " + p.name for p in root.glob("*.zip")]
                (root / notes.SUMS).write_text("\n".join(rows) + "\n", encoding="utf8")

            kit = {notes.BIN + "clangCppInterOp.dll": b"runtime", notes.BIN + "UEClingScriptCompiler.exe": b"worker"}
            sdk = {"llvm_version": self.spec["llvm"],
                   "files": [{"path": p, "sha256": hashlib.sha256(data).hexdigest()} for p, data in kit.items()]}
            kit[notes.MANIFEST] = json.dumps(sdk).encode()
            plugin = {"UECling/" + k: v for k, v in kit.items()}
            plugin["UECling/UECling.uplugin"] = b"plugin"
            combo = {"Plugins/" + k: v for k, v in plugin.items()}
            combo["Plugins/UECppEditor/UECppEditor.uplugin"] = b"editor"
            combo[notes.CLICE] = b"clice"
            emit(notes.SDK, kit)
            emit(self.base, plugin)
            emit(self.bundle, combo)
            manifest()
            notes.verify_packages(self.spec, root)
            for error, overrides in (("LLVM version", {"llvm_version": "0.0"}),
                                     ("SDK inventory", {"files": sdk["files"][:-1]}),
                                     ("Duplicate SDK", {"files": sdk["files"] * 2})):
                with self.assertRaisesRegex(ValueError, error):
                    notes.verify_sdk(self.spec, {p: hashlib.sha256(d).hexdigest() for p, d in kit.items()},
                                     {**sdk, **overrides})
            emit(self.bundle, {k: v for k, v in combo.items() if k != notes.CLICE})
            manifest()
            with self.assertRaisesRegex(ValueError, "Missing clice"):
                notes.verify_packages(self.spec, root)
            emit(self.bundle, combo)
            manifest()
            emit(notes.SDK, {**kit, notes.BIN + "UEClingScriptCompiler.exe": b"old worker"})
            with self.assertRaisesRegex(ValueError, "Wrong SHA-256"):
                notes.verify_packages(self.spec, root)
            manifest()
            with self.assertRaisesRegex(ValueError, "Mismatched SDK"):
                notes.verify_packages(self.spec, root)
            emit(notes.SDK, kit)
            emit(self.bundle, {**combo, "Plugins/UECling/UECling.uplugin": b"old plugin"})
            manifest()
            with self.assertRaisesRegex(ValueError, "different UECling"):
                notes.verify_packages(self.spec, root)
            emit(self.bundle, {**combo, "../elsewhere": b"bad path"})
            manifest()
            with self.assertRaisesRegex(ValueError, "Invalid extraction"):
                notes.verify_packages(self.spec, root)
            emit(self.bundle, combo)
            manifest()
            with (root / notes.SUMS).open("a", encoding="utf8") as f:
                f.write(notes.digest(root / notes.SDK) + "  " + notes.SDK)
            with self.assertRaisesRegex(ValueError, "duplicate SHA-256"):
                notes.verify_packages(self.spec, root)


if __name__ == "__main__":
    unittest.main()
