"""Project switches apply to one compiler service with an explicit override path."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from TypedBuildService import configure_service, service_options


class ServiceOptionsTests(unittest.TestCase):
    all_options = ("--resident-uht", "--reuse-dependencies", "--pcm-types", "--pcm-methods")

    def options(self, *switches, **overrides):
        args = service_options(["project", "session", "123", *switches])
        configure_service(args, overrides)
        return overrides

    def test_direct_script_calls_keep_their_defaults(self):
        self.assertEqual(self.options(), {})
        self.assertEqual(self.options("--fast-debug", "--pcm-types"), {"UECLING_PCM_TYPES": "1"})

    def test_native_reload_and_warm_definitions_are_independent(self):
        self.assertEqual(self.options("--reload-functions"), {"UECLING_FUNCTION_RELOAD": "1"})
        self.assertEqual(self.options("--prewarm-definitions"),
                         {"UECLING_FILE_PREFIX": "1", "UECLING_DEEP_PREFIX": "1"})
        overrides = dict(UECLING_FUNCTION_RELOAD="0", UECLING_FILE_PREFIX="0", UECLING_DEEP_PREFIX="0")
        self.assertEqual(self.options("--reload-functions", "--prewarm-definitions", **overrides), overrides)

    def test_full_debug_omits_companions(self):
        self.assertEqual(self.options("--full-debug", *self.all_options),
                         {"UECLING_RESIDENT_UHT": "on", "UECLING_COMPILE_DISCOVERY": "trial"})

    def test_struct_reload_is_independent_and_explicit_environment_wins(self):
        scoped = "--reload-struct-methods"
        self.assertEqual(self.options(scoped), {"UECLING_FUNCTION_RELOAD": "struct"})
        self.assertEqual(self.options("--reload-functions", scoped), {"UECLING_FUNCTION_RELOAD": "1"})
        self.assertEqual(self.options(scoped, UECLING_FUNCTION_RELOAD="0"), {"UECLING_FUNCTION_RELOAD": "0"})

    def test_all_options_and_overrides(self):
        self.assertEqual(self.options(*self.all_options), {
            "UECLING_RESIDENT_UHT": "on", "UECLING_COMPILE_DISCOVERY": "trial",
            "UECLING_PCM_TYPES": "1", "UECLING_PCM_METHODS": "1"})
        explicit = dict(UECLING_RESIDENT_UHT="verify", UECLING_COMPILE_DISCOVERY="off",
                        UECLING_PCM_TYPES="0", UECLING_PCM_METHODS="0")
        self.assertEqual(self.options(*self.all_options, **explicit), explicit)
