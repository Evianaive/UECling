"""Serving identical metadata must not mean caching the existence or bytes of headers."""
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import digest, lookup_proof, read_index, _parse_index
from TypedBuildService import EditorBuild, JobProgress, run_job
from FileClone import FileClonePool
from CompileDiscovery import RetryDiscovery
from PcmCompanions import Changed


class HotValidation(unittest.TestCase):
    def test_discovery_and_link_loss_retry_once_each(self):
        with tempfile.TemporaryDirectory() as tmp, FileClonePool(2) as parent:
            root = Path(tmp)
            (root / "job").mkdir()
            for slot in [parent.registration, *parent.slots]:
                slot.previous_tu = object()
            parent.recipes["A.obj"] = object()
            with patch("TypedBuildService._attempt", side_effect=[RetryDiscovery(), Changed(), "ok"]) as attempt:
                self.assertEqual(run_job(root, root, "job", parent, True), "ok")
                self.assertEqual([c.kwargs for c in attempt.call_args_list],
                                 [dict(retry=False), dict(retry=True), dict(retry=True, disable_companions=True)])
                # All three attempts must contribute to the same job timeline.
                traces = [next(arg for arg in call.args if isinstance(arg, JobProgress))
                          for call in attempt.call_args_list]
                self.assertEqual(traces[0].output, root / "job")
                self.assertTrue(all(trace is traces[0] for trace in traces))
            self.assertFalse(parent.recipes)
            self.assertTrue(all(s.previous_tu is None for s in [parent.registration, *parent.slots]))
            with patch("TypedBuildService._attempt", side_effect=[Changed(), "ok"]) as attempt:
                self.assertEqual(run_job(root, root, "job", parent, True), "ok")
                self.assertEqual(attempt.call_count, 2)
                self.assertEqual(attempt.call_args.kwargs, dict(retry=True, disable_companions=True))

    def test_cached_proof_requires_all_index_bytes_and_context(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "current.json"
            roots = ("C:\\native\\",)
            entries = {str(index): "a" * 64 for index in range(800)}
            v = dict(inputs=entries, key="key", paths={"obj": "output.obj"},
                     lookup_proof=lookup_proof("key", roots, entries))
            path.write_text(json.dumps(v))
            stamp = path.stat()
            hits = _parse_index.cache_info().hits
            record, valid = read_index(path, "key", roots)
            self.assertTrue(valid)
            record["paths"]["obj"] = "other.obj"
            record["inputs"].clear()
            self.assertEqual(read_index(path, "key", roots), (v, True))
            self.assertGreater(_parse_index.cache_info().hits, hits)
            self.assertFalse(read_index(path, "other", roots)[1])
            self.assertFalse(read_index(path, "key", ["C:\\extra\\"])[1])
            entries["1"] = "b" * 64
            path.write_text(json.dumps(v))
            self.assertEqual(path.stat().st_size, stamp.st_size)
            os.utime(path, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            self.assertEqual(read_index(path, "key", roots), (v, False))
            path.write_bytes(b"{")
            self.assertEqual(read_index(path, "key", roots), ({}, False))
            path.unlink()
            self.assertEqual(read_index(path, "key", roots), ({}, False))

    def test_unavailable_volume_still_reads_every_input_once_per_job(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            sources = [root / f"Header{i}.h" for i in range(100)]
            for path in sources:
                path.write_bytes(b"before")
            expected = {str(p): digest(p) for p in sources}
            j = SimpleNamespace(drives={root.drive}, cursors={})
            fixture = SimpleNamespace(header_journal=j, native_search=True, hashes={}, report=lambda _: None,
                                      header_prefixes=(str(root) + os.sep,), regular_files=set(expected),
                                      header_cache=SimpleNamespace(fallbacks=0))
            prime = EditorBuild._prime_unjournaled_headers
            with patch("TypedBuildService.digest", wraps=digest) as read:
                prime(fixture, expected, 2)
                self.assertEqual(fixture.hashes, expected)
                prime(fixture, expected, 2)
                self.assertEqual(read.call_count, len(sources))
                fixture.hashes.clear()
                edited = sources[-1]
                stamp = edited.stat()
                edited.write_bytes(b"edited")
                os.utime(edited, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
                prime(fixture, expected, 2)
                self.assertNotEqual(fixture.hashes[str(edited)], expected[str(edited)])
                self.assertEqual(read.call_count, len(sources) * 2)
                fixture.hashes.clear()
                j.cursors[root.drive] = [1]
                prime(fixture, expected, 2)
                self.assertFalse(fixture.hashes)
                j.cursors.clear()
                edited.unlink()
                with self.assertRaises(FileNotFoundError):
                    prime(fixture, expected, 2)
                self.assertFalse(fixture.hashes)


if __name__ == "__main__":
    unittest.main()
