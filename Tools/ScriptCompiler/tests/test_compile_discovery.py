"""Tentative warm discovery must never publish an unverified or unrelated OBJ."""
from pathlib import Path
from types import SimpleNamespace
import json
import sys
import tempfile
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from CompileDiscovery import CompileDiscovery, RetryDiscovery, generated_shape, header_shape, receipt
from BuildIncremental import CACHE_FORMAT, digest


HEADER = (b'#pragma once\n#include "Actor.h"\n#include "Ship.generated.h"\n'
          b'UCLASS()\nclass AShip : public AActor {\n    GENERATED_BODY()\n'
          b'    UPROPERTY(EditAnywhere, Category="Ship")\n    int32 Speed = 1;\n};\n')


class CompileDiscoveryTests(unittest.TestCase):
    def test_only_simple_fields_and_matching_own_generated_header(self):
        more = HEADER.replace(b'1;', b'12;\n\n    UPROPERTY()\n    FComponentReference Target;')
        initial = header_shape(HEADER, "Ship")
        self.assertIsNotNone(initial)
        self.assertEqual(initial, header_shape(more, "Ship"))
        self.assertNotEqual(initial, header_shape(HEADER.replace(b'Actor.h', b'Other.h'), "Ship"))
        self.assertNotEqual(initial, header_shape(HEADER.replace(b'1;', b'MACRO(1);'), "Ship"))
        self.assertNotEqual(initial, header_shape(HEADER.replace(b'1;', b'1;\n    int32 Native = 1;'), "Ship"))
        self.assertIsNone(header_shape(HEADER, "Different"))
        for extra in (b'#if FLAG\n#endif', b'#include "Other.h"', b'#define M 2',
                      b'__has_include(X)', b'__COUNTER__', b'__pragma(x)', b'import Other;',
                      b'%:include "Other.h"', b'/*', b'foo\\\nbar'):
            with self.subTest(extra=extra):
                self.assertIsNone(header_shape(HEADER + extra, "Ship"))

    def test_generated_source_keeps_the_prefix_and_all_directives(self):
        data = b'#include "Ship.h"\n#if WITH_METADATA\nint Value = 1;\n#endif\n'
        initial = generated_shape(data)
        self.assertIsNotNone(initial)
        self.assertEqual(initial, generated_shape(data.replace(b'1;', b'2;')))
        for edit in (b'#include "Else.h"\n' + data, data + b'#include "Else.h"\n',
                     data.replace(b'WITH_METADATA', b'OTHER'), data + b'#include HEADER\n'):
            self.assertNotEqual(initial, generated_shape(edit))

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.source = root / "Scripts/Ship.cpp"
        self.source.parent.mkdir()
        self.source.write_bytes(b'#include "Ship.h"')
        self.header = self.source.with_suffix(".h")
        self.header.write_bytes(HEADER)
        self.obj = root / "Ship.obj"
        self.trace = root / "compile-includes.json"
        self.index = Mock()
        entry = dict(header=str(root / "Actor.h"), module="Engine")
        self.modules = dict(matches=[entry], modules=["Engine"])
        self.index.native_header.side_effect = lambda path: entry if path.name == "Actor.h" else None
        self.record = dict(version=1, success=True, truncated=False, source=str(self.source), misses=[],
                           includes=[{"from": str(self.source), "kind": "include", "file": str(self.header),
                                      "imported": False},
                                     {"from": str(self.header), "kind": "include", "file": entry["header"],
                                      "imported": True},
                                     {"from": entry["header"], "kind": "include",
                                      "file": str(root / "Nested.h"), "imported": False}])
        self.trace.write_text(json.dumps(self.record))
        self.early = SimpleNamespace(pool=SimpleNamespace(recipes={}), ready={}, pending={},
                                     modules={"Ship": self.modules})
        self.study = CompileDiscovery(self.early, "trial")
        self.study.index = self.index
        self.build = SimpleNamespace(directory=root, cache=root / "cache", report=Mock(),
                                     unchanged=lambda d: all(digest(Path(k)) == v for k, v in d.items()),
                                     changed_script_stems={"ship"})

    def test_no_proof_from_old_worker_partial_or_wrong_frontier(self):
        def observed():
            return receipt(self.obj, self.source, self.header, self.index, self.modules)
        self.assertEqual(observed(), digest(self.trace))
        for change in (dict(truncated=True), dict(success=False), dict(version=2), dict(source="Else.cpp"),
                       dict(includes=[]), dict(includes=self.record["includes"][1:])):
            self.trace.write_text(json.dumps({**self.record, **change}))
            self.assertIsNone(observed())
        self.trace.write_bytes(b'{')
        self.assertIsNone(observed())
        self.trace.unlink()
        self.assertIsNone(observed())

    def seed(self):
        root = self.build.cache / "include-scan-Ship"
        root.mkdir(parents=True)
        paths = dict(trace=root / "trace.log", dependencies=root / "Ship.d")
        for k, p in paths.items():
            p.write_bytes(k.encode())
        self.fixed = root / "Engine.h"
        self.fixed.write_text("A")
        record = dict(format=CACHE_FORMAT, inputs={str(p): digest(p) for p in (self.header, self.fixed)},
                      outputs={str(p): digest(p) for p in paths.values()},
                      paths={k: str(p) for k, p in paths.items()})
        (root / "current.json").write_text(json.dumps(record))
        self.study.scans["Ship"] = paths
        self.assertIsNone(self.offer())
        proof = self.study.capture(self.build, self.obj, [self.header, self.source], self.modules)
        self.assertIsNotNone(proof)
        prev = SimpleNamespace(proof=proof, modules=self.modules)
        self.early.pool.recipes["Ship.obj"] = prev
        self.early.pending[0] = (prev, None, None)
        self.early.ready["Ship.obj"] = (prev, {}, self.obj)
        self.header.write_bytes(HEADER.replace(b"1;", b"10;"))
        return paths

    def offer(self, **env):
        return self.study.propose(self.build, "Ship", self.source, self.source.read_bytes(), env)

    def test_old_entries_need_same_target_inventory_inputs_and_worker(self):
        paths = self.seed()
        self.assertEqual(self.offer(), paths)
        self.assertIsNone(self.offer(search=dict(root="new")))
        self.assertIsNone(self.offer(args=["-DDIFFERENT"]))
        self.study.index = Mock()
        self.assertIsNone(self.offer())
        self.study.index = self.index
        self.fixed.write_text("B")
        self.assertIsNone(self.offer())
        self.fixed.write_text("A")
        self.early.pending.clear()
        self.assertIsNone(self.offer())

    def test_lost_or_changed_reports_force_retry_and_only_same_obj_can_link(self):
        self.seed()
        self.assertTrue(self.offer())
        self.study.check(self.build)
        with self.assertRaises(RetryDiscovery):
            self.study.check_consumed()
        self.trace.write_text(json.dumps({**self.record, "misses": ["New.h"]}))
        with self.assertRaises(RetryDiscovery):
            self.study.check(self.build)
        self.trace.unlink()
        with self.assertRaises(RetryDiscovery):
            self.study.check(self.build)
        self.early.ready.clear()
        with self.assertRaises(RetryDiscovery):
            self.study.check(self.build)

    def test_verify_returns_no_guess_and_compares_the_reference(self):
        self.seed()
        self.study.verify = True
        self.assertIsNone(self.offer())
        self.study.check(self.build)
        self.build.report.assert_called_with("compile discovery verify Ship receipt=True scan=True")
        self.study.scans["Ship"] = dict(self.study.scans["Ship"], trace=self.fixed)
        self.study.check(self.build)
        self.build.report.assert_called_with("compile discovery verify Ship receipt=True scan=False")
