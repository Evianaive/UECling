"""Real Win64 Clang 22 regression for the script-object producer and cache."""
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from BuildIncremental import locked_cache
from FileClone import FileClone
from ScriptReload import Reload
from TypedBuildService import EditorBuild


PROGRAM = '''#include "Core.h"
#include "Game.h"
static int State;
int Add(int V) { return V + @version; }
int FGame::Score(int V) const { return V + N + Value; }
static int (*Pointer)(int) = &Add;
extern "C" __declspec(dllexport) int Run(int V) { return Pointer(V) + ++State; }
'''


@unittest.skipUnless(os.getenv('UECLING_TEST_WORKER') and os.getenv('UECLING_TEST_RELOAD_WORKER'),
                     "Needs the script compiler and matching reload-aware file Worker")
class WorkerTests(unittest.TestCase):
    @patch.dict(os.environ, {'UECLING_FUNCTION_RELOAD': '1'})
    def test_first_pcm_writer_ordinary_clone_delta_cache_restore_and_invalidations(self):
        with tempfile.TemporaryDirectory() as tmp, FileClone() as parent:
            root = Path(tmp).resolve()
            src = root / 'Scripts'
            src.mkdir()
            (src/'Empty.h').write_text('#pragma once\n')
            (src/'Core.h').write_text('#pragma once\nconstexpr int N = 17;\n')
            (src/'module.modulemap').write_text('module Core { header "Core.h" export * }\n')
            game = src/'Game.h'
            game.write_text('#pragma once\nstruct FGame { int Value; virtual int Score(int) const; };\n'
                            'struct FImplicit { virtual ~FImplicit(); };\n'
                            'struct FNoThrow { virtual ~FNoThrow() noexcept; };\n'
                            'struct FCanThrow { virtual ~FCanThrow() noexcept(false); };\n')
            pool = SimpleNamespace()

            def run(job, version):
                node = dict(id='Game', source='Game.cpp', include_dirs=['.'],
                            arguments=['-std=c++20', '-g', '-gcodeview', '-fno-rtti'],
                            header_module_map='module.modulemap')
                link = dict(id='GameDLL', objects=['Game'], arguments=['/NOENTRY', '/threads:1'])
                code = PROGRAM.replace('@version', str(version))
                source = src/node['source']
                if not source.is_file() or source.read_text() != code:
                    source.write_text(code)
                out = root/str(job)
                out.mkdir()
                profile = dict(version=1, worker=os.environ['UECLING_TEST_WORKER'], directory=str(src),
                               script_root='.', cache=str(root/'Cache'), objects=[node],
                               win64_clone=dict(worker=os.environ['UECLING_TEST_RELOAD_WORKER'],
                                                header='Empty.h', objects=['Game']))
                b = EditorBuild(root/'plan.json', profile, out)
                b.typed_clones = b.versioned_images = True
                b.file_parent = parent
                r = b.script_reload = Reload(b, pool)
                r.configure([node])
                with locked_cache(b.cache):
                    objects = b.objects([node], {})
                    obj = objects['Game']
                    r.inspect([node], objects)
                    self.assertIn((str(game), 'FGame'), r.records, b.events)
                    row = r.records[(str(game), 'FGame')]
                    self.assertEqual(row['fields'][0]['offset'], 64)
                    self.assertTrue(row['vfptr'])
                    def destructor(name):
                        methods = r.records[(str(game), name)]['methods']
                        return next(m['type'] for m in methods if m['name'] == '~'+name)
                    implicit = destructor('FImplicit')
                    self.assertIn('<implicit-exception-spec>', implicit)
                    self.assertNotEqual(implicit, destructor('FNoThrow'))
                    self.assertNotEqual(implicit, destructor('FCanThrow'))
                    self.assertNotEqual(destructor('FNoThrow'), destructor('FCanThrow'))
                    result = {}
                    outputs = b.link(link, objects)
                    r.finish(link, objects, result)
                    self.assertIn('function_reload', result, b.events)
                    abi = result['function_reload']
                    unit = abi['units'][0]
                    self.assertGreaterEqual(unit['count'], 3, b.events)
                    self.assertEqual(bool(unit['edits']), 'changes' in outputs)
                    return abi['anchor'], unit, obj, b.events

            anchor, base, original, log = run(0, 1)
            self.assertFalse(base['edits'])
            self.assertTrue(any('building cold modules' in e for e in log))
            second, edit, patch_obj, log = run(1, 2)
            self.assertEqual(anchor, second, log)
            self.assertEqual(len(edit['edits']), 1)
            self.assertEqual(original.read_bytes(), patch_obj.read_bytes())
            self.assertNotEqual(original.read_bytes(), patch_obj.with_name('changes.obj').read_bytes())
            parent.close()
            pool = SimpleNamespace()
            restored, cached, _, log = run(2, 2)
            self.assertEqual(restored, anchor)
            self.assertEqual(edit, cached)
            self.assertTrue(any('reused obj-Game' in e for e in log))
            again, third, _, log = run(3, 3)
            self.assertEqual(again, anchor, log)
            self.assertEqual(third['edits'], edit['edits'])
            game.write_text(game.read_text().replace('int Value;', 'int Value; int Added;'))
            different, fresh, _, log = run(4, 3)
            self.assertNotEqual(different, anchor)
            self.assertFalse(fresh['edits'])


if __name__ == '__main__':
    unittest.main()
