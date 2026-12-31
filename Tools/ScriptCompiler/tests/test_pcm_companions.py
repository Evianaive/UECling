"""The file clone can only abbreviate native definitions that will reach this link."""
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import digest, locked_cache
from FileClone import FileClone
import PcmCoff as coff
import PcmCompanions as pcm
from TypedBuildService import EditorBuild


class Companions(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.mod = self.root / "UECore.pcm"
        self.map = self.root / "module.modulemap"
        self.mod.write_bytes(b"pcm-1")
        self.map.write_bytes(b"map-1")
        self.build = SimpleNamespace(
            directory=self.root, cache=self.root, actions={}, report=lambda _: None,
            environment={"UECLING_PCM_TYPES": "1", "UECLING_PCM_METHODS": "1"},
            snapshot=lambda files: {str(f): digest(f) for f in files})
        self.flags = ["-g2", "-gmodules", "-gcodeview", "-fno-implicit-modules",
                      "-fmodule-file=UECore=" + str(self.mod), "-fmodule-map-file=" + str(self.map)]
        self.slot = SimpleNamespace(pcm_supported=True, key=(None, None, self.flags, {}, {"worker": "1"}))
        self.owner = "UECore\t" + str(self.mod) + "\t"
        self.name = self.owner + "UE::Math::TVector<double>"
        self.src = self.root / "Actor.cpp"
        self.c = pcm.Cache(self.build)
        self.layouts = {self.name: ["24", "8", "X:0:1:", "Y:64:1:", "Z:128:1:"]}

    def seed(self):
        index = self.c.plan(self.slot, self.src)
        record = self.c.store(b"verified", [self.name], layouts=self.layouts)
        records = {"pcm_types": record}
        data = dict(key=index.key, records=records, checksum=pcm.digest(pcm.encoded([index.key, records])))
        pcm.publish(index.index, pcm.encoded(data))
        return index.index, self.c.provider(record)

    def test_debug_and_code_switches_and_source_generation(self):
        index, obj = self.seed()
        self.assertEqual(self.c.plan(self.slot, self.src).learn, {"pcm_methods"})
        self.assertFalse(self.c.plan(self.slot, self.src.with_name("Other.cpp")).records)
        for path in (self.mod, self.map):
            data = path.read_bytes()
            path.write_bytes(data[:-1] + b"2")
            self.assertFalse(self.c.plan(self.slot, self.src).records)
            path.write_bytes(data)
        self.slot.key[4]["worker"] = "2"
        self.assertFalse(self.c.plan(self.slot, self.src).records)
        self.slot.key[4]["worker"] = "1"
        for extra in (self.flags[-2], "-fmodule-file=UECore.pcm", "-fmodule-file==file.pcm"):
            self.flags.append(extra)
            self.assertIsNone(self.c.plan(self.slot, self.src))
            self.flags.pop()
        self.flags.append("-O2")
        self.assertEqual(self.c.plan(self.slot, self.src).learn, {"pcm_types"})
        self.flags.remove("-g2")
        self.assertIsNone(self.c.plan(self.slot, self.src))
        self.slot.pcm_supported = False
        self.c.begin(self.slot, self.src, self.root)
        self.assertFalse((self.root / pcm.REQUEST).exists())
        self.assertTrue(index.is_file() and obj.is_file())

    def test_corrupt_binding_or_provider_cannot_abbreviate(self):
        index, obj = self.seed()
        for corrupt in (False, True):
            if corrupt:
                obj.write_bytes(b"tampered")
            else:
                obj.unlink()
            self.assertFalse(self.c.plan(self.slot, self.src).records)
        index, obj = self.seed()
        document = json.loads(index.read_bytes())
        document["records"]["pcm_types"]["object"] = "../elsewhere"
        index.write_text(json.dumps(document))
        self.assertFalse(self.c.plan(self.slot, self.src).records)
        index.write_bytes(b"{")
        self.assertFalse(self.c.plan(self.slot, self.src).records)
        self.assertTrue(obj.is_file())

    def test_nested_dependencies_and_untrusted_type_spelling(self):
        child = self.owner + "TSizedHeapAllocator<32>::ForAnyElementType"
        outer = self.owner + "TArray<wchar_t>"
        layouts = {outer: ["16", "8", "Allocator:0:1:" + child.split("\t")[-1]], child: ["8", "8"]}
        roots = {outer, self.owner + "TBad<int>; #include bad", self.owner + "TBad<int, int>"}
        chosen, needed, source = pcm.type_plan(roots, layouts, {"UECore": str(self.mod)})
        self.assertEqual(chosen, [outer])
        self.assertEqual(needed, {outer, child})
        self.assertNotIn("TBad", source)
        self.assertIn("sizeof(::TArray<wchar_t>)==16", source)

    def test_receipt_layout_and_link_recheck(self):
        _, provider = self.seed()
        folder = self.root / "early"
        folder.mkdir()
        obj = folder / "Actor.obj"
        reply = folder / pcm.RECEIPT
        lines = "UEPCM1\nD\t" + self.name + "\t24\t8\tX:0:1:\tY:64:1:\tZ:128:1:\nT\t" + self.name + "\nOK\n"
        for invalid in (lines[:-3], lines.replace("X:0", "X:8"), lines.replace("TVector", "TUnknown")):
            self.c.begin(self.slot, self.src, folder)
            reply.write_text(invalid)
            with self.assertRaises(ValueError):
                self.c.finish(self.slot, obj, obj, True)
            self.assertNotIn(obj, self.c.attached)
        self.c.begin(self.slot, self.src, folder)
        reply.write_text(lines)
        self.c.finish(self.slot, obj, obj, True)
        out = self.root / "Actor.obj"
        self.c.move(obj, out)
        self.assertNotIn(obj, self.c.attached)
        self.assertEqual(self.c.attached[out], {"pcm_types": provider})
        names = ["Actor", "Sibling"]
        paths = self.c.outputs(out)
        for key in names:
            self.build.actions["obj-" + key] = dict(outputs=dict(obj=str(out), **paths))
        objects = {k: out for k in names}
        self.assertEqual(self.c.members(dict(objects=names), objects), [provider])
        self.c.verify()
        provider.write_bytes(b"changed during link")
        with self.assertRaises(pcm.Changed):
            self.c.verify()
        with self.assertRaises(pcm.Changed):
            self.c.members(dict(objects=names), objects)

    def test_method_comparison_options_do_not_replace_the_compile_key(self):
        ordinary = ["-I", "Core", "-DCORE_API=DLLIMPORT", "-fmodule-file=UECore=a.pcm", "-fpack-struct=8"]
        other = ["-isystem", "Engine", "-DENGINE_API=DLLIMPORT", "-fmodule-file=UECore=b.pcm", "-fpack-struct=8"]
        self.assertEqual(pcm.method_options(ordinary), pcm.method_options(other))
        for option in ("-fpack-struct=4", "-DUSER=1", "-O2", "-mavx2", "-DCORE_API=DLLEXPORT"):
            self.assertNotEqual(pcm.method_options(ordinary), pcm.method_options(ordinary + [option]))
        with self.assertRaises(ValueError):
            pcm.method_options(["-I"])

    def test_coff_fail_closed_and_trailing_build_ids(self):
        initial = b"\x04\0\0\0" + struct.pack("<HHI", 6, 0x1002, 5)
        strings = struct.pack("<HHI4s", 10, 0x1605, 0, b"a\0\xf2\xf1") * 3
        last = struct.pack("<HHH5IH", 26, 0x1603, 5, 4097, 4098, 4099, 4099, 4097, 0xf1f2)
        self.assertEqual(coff.type_records(initial + strings + last), initial)
        self.assertEqual(coff.type_records(initial + strings), initial + strings)
        records = initial.replace(struct.pack("<I", 5), struct.pack("<I", 4098)) + strings + last
        self.assertEqual(coff.type_records(records), records)
        for raw in (b"", b"not a COFF", b"\0" * 100):
            with self.assertRaises((ValueError, struct.error)):
                coff.type_object(raw)
            with self.assertRaises((ValueError, struct.error)):
                coff.methods(raw, pcm.MATH, provider=True)

    def test_optional_win64_worker_builds_a_real_isolated_provider(self):
        worker = os.getenv("UECLING_TEST_WORKER")
        clone = os.getenv("UECLING_TEST_PCM_WORKER")
        if not worker or not clone:
            self.skipTest("Set a paired ScriptCompiler and PCM-enabled file worker")
        src = self.root / "Source"
        src.mkdir()
        (src / "Anchor.h").write_text("#pragma once\n")
        (src / "Core.h").write_text(
            "#pragma once\nnamespace Math { template<typename T> struct TPoint { T X, Y; };"
            " using FPoint = TPoint<double>; static_assert(sizeof(FPoint) == 16); }\n")
        (src / "module.modulemap").write_text('module UECore { header "Core.h" export * }\n')
        node = dict(id="Sample", source="Sample.cpp", include_dirs=["."], header_module_map="module.modulemap",
                    arguments=["-std=c++20", "-O0", "-gmodules", "-gcodeview", "-g2"])
        profile = dict(version=1, directory=str(src), worker=worker, cache=str(self.root / "Cache"), objects=[node],
                       win64_clone=dict(worker=clone, header="Anchor.h", objects=["Sample"]))
        with FileClone() as parent:
            def compile_one(version):
                job = self.root / version
                job.mkdir()
                (src / "Sample.cpp").write_text('#include "Core.h"\n'
                    'double Example(double x) { Math::FPoint P{x, 2.0}; return P.X + P.Y; }\n//' + version)
                build = EditorBuild(self.root / "profile.json", profile, job)
                build.environment.update(UECLING_PCM_TYPES="1", UECLING_PCM_METHODS="0")
                build.typed_clones = True
                build.file_parent = parent
                build.pcm_companions = pcm.Cache(build)
                with locked_cache(build.cache):
                    build.objects([node], {})
                return build.actions["obj-Sample"]["outputs"], build.events
            compile_one("cold")
            warm, events = compile_one("first")
            self.assertIn("pcm_types", warm, events)
            self.assertTrue(any("PCM provider warm" in e for e in events), events)
            hit, events = compile_one("again")
            self.assertIn("pcm_types", hit, events)
            provider = Path(hit["pcm_types"])
            self.assertEqual(provider.stem, digest(provider))
            self.assertEqual([s[0] for s in coff.headers(provider.read_bytes())[0]], [b".debug$T"])
            provider.unlink()
            recovered, _ = compile_one("recovered")
            self.assertIn("pcm_types", recovered)
            self.assertTrue(provider.is_file())


if __name__ == "__main__":
    unittest.main()
