"""Exercise field selection and reload policy with minimal Clang JSON records."""

import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from GenerateTypedReflection import generate_module_cpp, literal_defaults
from TypedReflectionDiscovery import DiscoveryError, read_ast, scan_header


class TypedPropertyTests(unittest.TestCase):
    def discover(self, spelling, initializer="", **attributes):
        directory = self.enterContext(tempfile.TemporaryDirectory())
        path = Path(directory) / "Probe.h"
        source = f'''#include "Probe.generated.h"
UCLASS()
class UProbe : public UObject
{{
    GENERATED_BODY()
public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite)
    {spelling} Value{initializer};
}};
'''.encode()
        path.write_bytes(source)
        scan, = scan_header(path)
        field = {
            "kind": "FieldDecl", "name": "Value", "type": {"qualType": spelling},
            "range": {"begin": {"offset": source.index(spelling.encode())},
                      "end": {"offset": source.index(b"Value"), "tokLen": 5}},
            "hasInClassInitializer": bool(initializer), **attributes,
        }
        record = {
            "kind": "CXXRecordDecl", "completeDefinition": True, "name": "UProbe",
            "loc": {"offset": source.index(b"UProbe"), "file": str(path)},
            "bases": [{"access": "public", "type": {"qualType": "UObject"}}],
            "inner": [{"kind": "AccessSpecDecl", "access": "public"}, field],
        }
        result = read_ast(scan, json.dumps(record))
        self.assertEqual(result["compatibility_header_sha256"], hashlib.sha256(source).hexdigest())
        return result

    def test_float_registration_and_body_reload(self):
        scan = self.discover("float", " = 1.25f")
        cpp = generate_module_cpp([scan], "ProbeModule", managed_load=True)
        self.assertIn("FFloatPropertyParams Value", cpp)
        self.assertIn("EPropertyGenFlags::Float", cpp)
        self.assertIn("MatchesProperty<FFloatProperty>", cpp)
        self.assertIn("CPF_BlueprintVisible", cpp)
        self.assertEqual(literal_defaults(scan), {})

    def test_float_excluded_from_integer_layout_protocol(self):
        self.assertFalse(self.discover("float")["additive_base_header_sha256"])
        integer = self.discover("int32")
        self.assertTrue(integer["additive_base_header_sha256"])
        cpp = generate_module_cpp([integer], "ProbeModule", managed_load=True)
        self.assertIn("MatchesProperty<FIntProperty>", cpp)
        self.assertIn("EPropertyGenFlags::Int", cpp)

    def test_invalid_fields_still_rejected(self):
        for spelling in ("double", "const float", "float *", "float[2]"):
            with self.subTest(spelling=spelling), self.assertRaisesRegex(DiscoveryError, "int32 or float"):
                self.discover(spelling)
        with self.assertRaises(DiscoveryError):
            self.discover("int32", isBitfield=True)
