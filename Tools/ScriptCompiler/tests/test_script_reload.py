"""Proof boundaries for native scripts. No UE installation needed."""
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import NativeMigration
from FilePrefix import PrefixService, boundary, method_boundary
from ScriptLayout import digest, evidence, normalized, simple_helper, without_locations
from ScriptReload import Base, Reload, RetryDiscovery, parent_key, valid


def write(f, data):
    f.write_bytes(data)
    return f


class PartitionTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.source = write(self.root/'Score.cpp', b'int Score() {return 30;}')
        self.header = write(self.root/'Score.h', b'#pragma once')
        self.base = write(self.root/'original.obj', b'original object')
        self.change = write(self.root/'Score.obj', b'code-only object')
        self.output = dict(obj=self.change)
        self.build = SimpleNamespace(script_root=self.root, hashes={}, report=Mock(),
                                     file_hash=lambda p: digest(p.read_bytes()), unchanged=lambda _: True)
        self.pool = SimpleNamespace(script_bases={})
        with patch.dict(os.environ, {'UECLING_FUNCTION_RELOAD': '1'}):
            self.router = Reload(self.build, self.pool)
        self.unit = dict(id='a'*32, names=['?Score', '?Other'], hashes=['0'*64, '1'*64],
                         outer='b'*64, edits=[])
        self.edited = dict(self.unit, hashes=['2'*64, '1'*64], edits=[0])
        self.pool.script_bases[self.source] = Base(parent_key(('args',)), self.base, digest(self.base.read_bytes()),
                                                  {str(self.header): digest(self.header.read_bytes())}, self.unit)
        self.router.begin(SimpleNamespace(key=('args',)), self.source, self.root)

    def collect(self, unit=None, deps=None):
        receipt = dict(version=1, source=self.source.as_posix(), digest=digest(self.source.read_bytes()),
                       unit=unit or self.edited)
        (self.root/'reload.json').write_text(json.dumps(receipt), encoding='utf8')
        self.router.collect(self.source, self.output, deps or {self.header, self.source})

    def test_only_the_delta_changes_the_base_and_patch_are_both_outputs(self):
        self.collect()
        self.assertEqual(self.output['obj'].read_bytes(), self.base.read_bytes())
        self.assertEqual(self.output['script_changes'].read_bytes(), b'code-only object')
        self.assertEqual(json.loads(self.output['script_layout'].read_bytes())['base'], self.unit)

    def test_undo_reuses_original_object_even_when_debug_output_path_changed(self):
        self.collect(self.unit)
        self.assertEqual(self.change.read_bytes(), self.base.read_bytes())
        self.assertNotIn('script_changes', self.output)

    def test_action_hit_restores_an_anchor_without_a_live_parent(self):
        self.collect()
        self.build.path = lambda source: self.root / source
        self.build.snapshot = lambda paths: {str(p): digest(p.read_bytes()) for p in paths}
        self.build.actions = {'obj-Score': dict(inputs=list(map(str, [self.source, self.header])),
                                               outputs=self.output)}
        pool = SimpleNamespace()
        with patch.dict(os.environ, {'UECLING_FUNCTION_RELOAD': '1'}):
            fresh = Reload(self.build, pool)
        fresh.inspect([dict(id='Score', source=self.source.name)], dict(Score=self.change))
        self.assertEqual(len(fresh.extra), 1)
        pool.script_bases = fresh.anchors
        fresh.begin(SimpleNamespace(key=('args',)), self.source, self.root)
        self.assertEqual(json.loads((self.root/'reload.request').read_bytes())['base']['hashes'], self.unit['hashes'])
        fresh.begin(SimpleNamespace(key=('other',)), self.source, self.root)
        self.assertNotIn('base', json.loads((self.root/'reload.request').read_bytes()))

    def test_unlisted_change_is_rejected(self):
        with self.assertRaises(RetryDiscovery):
            self.collect(dict(self.edited, edits=[1]))

    def test_changed_dependency_closure_is_rejected(self):
        with self.assertRaises(RetryDiscovery):
            self.collect(deps={self.header, self.source, self.root/'New.h'})

    def test_stale_parent_or_mutated_original_is_rejected(self):
        self.router.begin(SimpleNamespace(key=('new args',)), self.source, self.root)
        self.assertNotIn('base', json.loads((self.root/'reload.request').read_bytes()))
        with self.assertRaises(RetryDiscovery):
            self.collect()
        self.router.begin(SimpleNamespace(key=('args',)), self.source, self.root)
        self.base.write_bytes(b'tampered')
        with self.assertRaises(RetryDiscovery):
            self.collect()

    def test_full_image_and_missing_receipt(self):
        self.router.collect(self.source, self.output, set())
        self.assertEqual(list(self.output), ['obj'])
        self.collect(self.unit)
        self.assertNotIn('script_changes', self.output)

    def test_explicit_exception_mode_does_not_opt_in(self):
        nodes = [dict(arguments=['-fcxx-exceptions'])]
        self.router.configure(nodes)
        self.assertFalse(self.router.enabled)
        self.assertEqual(nodes[0]['arguments'], ['-fcxx-exceptions'])

    def test_fallback_reason_distinguishes_dependency_and_outer_changes(self):
        self.collect(dict(self.unit, outer='c'*64))
        self.assertIn("reason=other-code-or-data", self.build.report.call_args.args[0])
        self.build.unchanged = lambda _: False
        self.router.begin(SimpleNamespace(key=('args',)), self.source, self.root)
        self.assertNotIn('base', json.loads((self.root/'reload.request').read_bytes()))
        self.collect(self.unit)
        self.assertIn("reason=dependencies", self.build.report.call_args.args[0])

    def test_invalid_tables(self):
        self.assertFalse(valid(dict(self.unit, id=int('1'*32))))
        self.assertTrue(valid(self.unit))
        for changed in [dict(id='x'), dict(names=['same']*2), dict(hashes=['0']), dict(edits=[2]),
                        dict(edits=[False]), dict(edits=[0, 0]), dict(edits=[1, 0])]:
            self.assertFalse(valid(dict(self.unit, **changed)))


class DeeperPrefixTests(unittest.TestCase):
    def test_header_only_rebuild_does_not_evict_another_deep_parent(self):
        service = PrefixService()
        self.addCleanup(service.close)
        slow, fast = Path('Script/Slow.cpp'), Path('Script/Fast.cpp')
        service.active = SimpleNamespace(source=slow)
        build = SimpleNamespace(script_root=slow.parent, typed_clones=True,
                                hashes={str(fast): 'old', str(slow): 'old'})
        flags = ['-fno-implicit-modules', '-fmodule-file=X=A.pcm', '-gcodeview']
        def observe(path):
            service.observe(build, None, None, flags, None, path, [path], previous_digest='old')
        with patch.dict(os.environ, UECLING_DEEP_PREFIX='1'):
            observe(fast)
            self.assertIsNone(service.choose(True))
            observe(slow)
            self.assertEqual(service.choose(True), slow)
            service.begin(None)
            build.hashes[str(fast)] = 'edited'
            observe(fast)
            self.assertEqual(service.choose(True), fast)
        service.begin(None)
        with patch.dict(os.environ, UECLING_DEEP_PREFIX='0'):
            build.hashes[str(fast)] = 'old'
            observe(fast)
            self.assertEqual(service.choose(False), fast)

    def test_one_parent_for_slow_accepted_source_in_a_small_deep_edit(self):
        service = PrefixService()
        self.addCleanup(service.close)
        slow, fast, rejected = map(Path, ('Slow.cpp', 'Fast.cpp', 'Rejected.cpp'))
        service.candidates = {fast: (), slow: ()}
        service.cost(rejected, 9000)
        service.cost(slow, '4500.0')
        for bad in ('nan', 'inf', 0, 'malformed', None):
            service.cost(fast, bad)
            self.assertIsNone(service.choose(True))
        service.cost(fast, 220)
        self.assertIsNone(service.choose(False))
        self.assertEqual(service.choose(True), slow)
        service.active = SimpleNamespace(source=slow)
        service.cost(slow, 15)
        self.assertEqual(service.choose(True), slow)
        service.candidates.update({Path('More.cpp'): (), Path('Bulk.cpp'): ()})
        self.assertIsNone(service.choose(True))
        service.begin(None)
        self.assertFalse(service.costs)

    data = b'#include "Actor.h"\nint A(){return 0;}\nint B(){return 1;}\nint C(){return 2;}\n'

    def test_use_verified_definition_offsets_and_retreat_before_the_last_edit(self):
        data = self.data
        cuts = [data.index(b'int '+name) for name in (b'A', b'B', b'C')]
        self.assertEqual(method_boundary(data, cuts), data[:cuts[-1]+4])
        self.assertEqual(method_boundary(data, cuts, data.replace(b'1;', b'50;')), data[:cuts[1]+4])
        self.assertEqual(method_boundary(data, cuts, data.replace(b'0;', b'1;')), boundary(data))

    def test_no_candidate_or_directives_keep_header_boundary(self):
        self.assertEqual(method_boundary(self.data, [-1, None, 10**9]), boundary(self.data))
        data = self.data.replace(b'int B', b'#if FOO\nint B')
        self.assertEqual(method_boundary(data, [data.index(b'int B')]), boundary(data))


class LayoutTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.main = self.root/'Thing.h'
        self.helper = write(self.root/'Rules.h', b'#pragma once\nnamespace Rules { struct FConfig { double X; }; int F(); }\n')
        self.header = write(self.root/'Thing.generated.h', b'#define FID_GAME_Thing_h_7_GENERATED_BODY X\n')
        self.original = b'#pragma once\n#include "CoreMinimal.h"\n#include "Thing.generated.h"\nUCLASS() class UThing { GENERATED_BODY() int Health; };'
        self.include = self.original.replace(b'#include "Thing', b'#include "Rules.h"\n#include "Thing')
        self.build = SimpleNamespace(script_root=self.root, generated_include=None,
                                     file_hash=lambda p: digest(p.read_bytes()))
        self.key = (str(self.main), 'UThing')
        self.row = dict(name='UThing', fields=[dict(name='Health', loc=33, offset=384, type='int')])
        self.reload = SimpleNamespace(records={self.key:self.row}, conflicts=set())
        self.metadata = dict(classes=[dict(path='/Script/Example.Thing')], structs=[], glue_abi_sha256='0'*64)

    def proof(self, data, general=None):
        self.main.write_bytes(data)
        inputs = {str(self.main): digest(data), 'tool': 'same'}
        if b'Rules.h' in data:
            inputs[str(self.helper)] = digest(self.helper.read_bytes())
        return evidence(self.build, self.reload, [self.main], dict(header=self.header), self.metadata,
                        general or {}, inputs, {'Core'})

    def test_include_and_debug_locations_are_not_layout(self):
        before = self.proof(self.original)
        self.row['fields'][0]['loc'] += 10
        self.header.write_bytes(self.header.read_bytes().replace(b'_7_', b'_8_'))
        after = self.proof(self.include)
        self.assertEqual(before['stable'], after['stable'])
        self.assertEqual(before['abi'], after['abi'])
        self.assertNotEqual(before['helpers'], after['helpers'])
        self.row['fields'][0]['offset'] += 32
        self.assertNotEqual(before['abi'], self.proof(self.include)['abi'])

    def test_utf8_bom_and_a_project_header_before_the_generated_include(self):
        helper = b'#pragma once\n// API\nnamespace Game {\nstruct FPair { double X; double Y; };\n' \
                 b'bool Get(double X, double& Out);\n}\n'
        self.assertTrue(simple_helper(helper))
        bom = b'\xef\xbb\xbf'
        self.assertEqual(normalized(bom+self.include, self.main, {self.helper})[0], bom+self.original)

    def test_changed_type_same_offset_compiler_and_reflection(self):
        before = self.proof(self.original)
        self.row['fields'][0]['type'] = 'float'
        self.assertNotEqual(before['abi'], self.proof(self.include)['abi'])
        self.assertNotEqual(before['stable'], self.proof(self.include, {'pack':4})['stable'])
        self.metadata['glue_abi_sha256'] = '1'*64
        self.assertNotEqual(before['stable'], self.proof(self.include)['stable'])

    def test_macros_branches_and_changed_source_stay_strict(self):
        for content in [b'#pragma pack(1)', b'#define TYPE int', b'#include "Other.h"', b'using T = float;',
                        b'__pragma(pack(4))', b'%:define F 1', b'inline int N = 2;', b'int Global;',
                        b'int Value(){return 1;}', b'namespace X { int A; }', b'struct Y { int x=3; };']:
            self.assertFalse(simple_helper(b'#pragma once\n'+content))
        for lead in [b'#if X\n', b'/*\n', b'// \\\n', b'#line 1\n']:
            source = lead+self.include
            self.assertEqual(normalized(source, self.main, {self.helper})[0], source)
        self.assertNotEqual(self.proof(self.original)['stable'],
                            self.proof(self.include.replace(b'Health',b'Armor'))['stable'])

    def test_missing_or_disagreeing_clang_records_never_authorize(self):
        self.reload.conflicts.add(self.key)
        self.assertIsNone(self.proof(self.include))
        self.reload.conflicts.clear()
        self.reload.records.clear()
        self.assertIsNone(self.proof(self.include))

    def test_reflected_pointer_and_unknown_sibling_have_different_owners(self):
        data = b'class UThing { UPROPERTY() UObject* Target; UObject* External; };'
        self.main.write_bytes(data)
        def member(name, index):
            pos = data.index(name)
            return dict(begin=data.rindex(b'UObject', 0, pos), loc=pos, end=pos,
                        offset=384+64*index, bits=64, name=name.decode(), access=1, type='UObject *')
        self.row.update(bases=[],size=64,alignment=8,fields=[member(b'Target',0),member(b'External',1)])
        doc = NativeMigration.describe(self.build, self.reload, {'inputs':{}}, [self.main], self.metadata)
        fields = doc['types']['/Script/Example.Thing']['fields']
        self.assertEqual([v['kind'] for v in fields], ['property', 'opaque'])

    def test_non_engine_name_cannot_be_mistaken_for_known_storage(self):
        data = b'class UThing { FString Value; };'
        self.main.write_bytes(data)
        field = dict(begin=data.index(b'FString'), loc=data.index(b'Value'), end=data.index(b'Value'),
                     offset=384, bits=128, name='Value', type='class Different::FString',
                     record='Different::FString', access=1)
        self.row.update(bases=[],size=64,alignment=8,fields=[field])
        def kind():
            doc = NativeMigration.describe(self.build, self.reload, {'inputs':{}}, [self.main], self.metadata)
            return doc['types']['/Script/Example.Thing']['fields'][0]['kind']
        self.assertEqual(kind(), 'opaque')
        field.update(record='FString',type='class FString')
        self.assertEqual(kind(), 'FString')

    def test_default_array_allocator_may_be_elided_but_custom_is_opaque(self):
        payload = b'struct FHits { TArray<int32> History; };'
        self.main.write_bytes(payload)
        start = payload.index(b'History')
        field = dict(name='History', record='TArray', record_file='', begin=payload.index(b'TArray'),
                     loc=start, end=start, after=start+7, bits=128, offset=0, access=0)
        row = dict(name='FHits', fields=[field])
        for name, expected in [('TArray<int>', 'TArray<int32>'), ('TArray<int, CustomAllocator>', ''),
                               ('TArray<unsigned int>', ''), ('TArray<int, TSizedDefaultAllocator<32>>', 'TArray<int32>')]:
            field['type'] = name
            _, description = NativeMigration._scan(self.build, self.main, [row])
            self.assertEqual(description['FHits'][0]['kind'], expected)

    def test_clang_end_of_token_covers_multi_digit_initializers(self):
        payload = b'struct FHits { int32 Points = 270; };'
        self.main.write_bytes(payload)
        field = dict(name='Points', type='int', begin=payload.index(b'int32'), loc=payload.index(b'Points'),
                     end=payload.index(b'270'), after=payload.index(b'270')+3, bits=32,
                     offset=0, storage='signed', access=0)
        row = dict(name='FHits', fields=[field])
        _, description = NativeMigration._scan(self.build, self.main, [row])
        self.assertEqual(description['FHits'][0]['kind'], 'signed')
        field['after'] -= 1
        with self.assertRaises(ValueError):
            NativeMigration._scan(self.build, self.main, [row])
        self.assertNotIn('after', without_locations(row)['fields'][0])

    def test_private_state_and_by_value_struct_closed_over_owner(self):
        def describe(extra=False, bitfield=False):
            fields = b'int A; int B;' if extra else b'int A;'
            data = (b'// \xe4\xb8\xad\nstruct FPoint { GENERATED_BODY() UPROPERTY() '+fields+
                    b' };\nclass UThing { GENERATED_BODY() private: FPoint Test; };')
            self.main.write_bytes(data)
            def field(typ, name, offset, bits, **opts):
                start = data.index(typ+b' '+name+b';')
                where = start+len(typ)+1
                return dict(name=name.decode(), type=typ.decode(), begin=start, loc=where, end=where,
                            bits=bits, offset=offset, access=1, **opts)
            items = [field(b'int', b'A', 0, 32, storage='signed')]
            if extra: items.append(field(b'int', b'B', 32, 32, storage='signed'))
            if bitfield: items[0]['width'] = 1
            size = len(items)*4
            self.reload.records = {
                (str(self.main),'FPoint'):dict(name='FPoint', fields=items, bases=[], size=size, alignment=4),
                self.key:dict(name='UThing', fields=[field(b'FPoint', b'Test', 384, size*8, record='FPoint',
                        record_file=str(self.main))], bases=[], size=56, alignment=8)}
            metadata = dict(self.metadata, structs=[dict(path='/Script/Example.Point')])
            return NativeMigration.describe(self.build, self.reload, {'inputs':{}}, [self.main], metadata)
        old, new = describe(), describe(True)
        self.assertEqual(old['base'], new['base'])
        owner = new['types']['/Script/Example.Thing']
        self.assertEqual(owner['uses'], ['/Script/Example.Point'])
        self.assertEqual([(x['name'], x['offset']) for x in owner['fields']], [('Test',48),('Test.A',48),('Test.B',52)])
        self.assertIsNone(describe(True, True))


if __name__ == '__main__':
    unittest.main()
