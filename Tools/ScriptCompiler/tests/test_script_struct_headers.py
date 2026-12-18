"""Script Struct declarations share one reflected-header namespace with the Editor target."""

from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from CreateTypedProfile import _reflected_headers, discover_package
from NativeUht import make_manifest


class ScriptStructHeaderTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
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
