"""Versioned script layout receipts and optional Win64 function partitions.

The Worker decides what was emitted. The driver independently verifies the TU,
its parent, every input and the original object. A cached object always has a
complete cold-start link path. No process address crosses the build boundary.
"""
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from CompileDiscovery import RetryDiscovery
from DiscoveryProof import generated_method, verified_struct_stamp


def fingerprint(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def check(ok, detail):
    if not ok:
        raise RetryDiscovery("script partition: " + detail)


def parent_key(key):
    # A new service must be able to resume a verified anchor on an action
    # hit. Persist one digest, never a worker PID, address or session path.
    return hashlib.sha256(json.dumps(key, default=os.fspath, sort_keys=True,
                                     separators=(',', ':')).encode()).hexdigest()


def signature(unit):
    return {k: unit[k] for k in ("outer", "names", "hashes")}


def struct_method_stamp(root, source):
    """Only the generator's own TU and matching /Game header can opt into asset reload."""
    if (source.parent != root / "UEClingGenerated"
            or not re.fullmatch(r"ClingMethods_F[A-Za-z0-9_]+\.cpp", source.name)):
        return None
    try:
        content = source.read_bytes()
        if not generated_method(source, content):
            return None
        stamp = verified_struct_stamp(content)
        if not stamp:
            return None
        include = re.match(rb'#include "(Game/[^"\\:\r\n]+\.h)"\n', content[len(stamp)+1:])
        if not include:
            return None
        name = include[1].decode("utf-8")
        if any(p in ("", ".", "..") for p in name.split("/")):
            return None
        header = root / name
        if not header.resolve().is_relative_to(root.resolve() / "Game"):
            return None
        declaration = header.read_bytes()
        owner = verified_struct_stamp(declaration)
        typename = source.stem.removeprefix('ClingMethods_').encode('ascii')
        if (owner and owner[:-32] == stamp[:-32]
                and re.search(rb'(?m)^struct ' + typename + rb'\b', declaration)):
            return stamp.decode("ascii")
    except (OSError, UnicodeError, ValueError):
        pass
    return None


def valid(unit):
    if (not isinstance(unit, dict) or not isinstance(unit.get('id'), str)
            or not re.fullmatch('[a-f0-9]{32}', unit['id'])):
        return False
    names, hashes, edits = (unit.get(k) for k in ('names', 'hashes', 'edits'))
    return (isinstance(names, list) and isinstance(hashes, list) and isinstance(edits, list)
            and 0 < len(names) == len(hashes) <= 4096
            and all(isinstance(n, str) and n for n in names) and len(set(names)) == len(names)
            and all(type(i) is int and 0 <= i < len(names) for i in edits)
            and edits == sorted(set(edits))
            and all(isinstance(h, str) and re.fullmatch('[a-f0-9]{64}', h)
                    for h in [*hashes, unit.get('outer')]))


@dataclass
class Base:
    key: str
    object: Path
    digest: str
    dependencies: dict
    unit: dict


class Reload:
    def __init__(self, build, pool, retry=False):
        self.build = build
        self.pool = pool
        self.retry = retry
        mode = os.environ.get("UECLING_FUNCTION_RELOAD")
        self.enabled = mode in ("1", "struct") and pool is not None
        self.struct_only = mode == "struct"
        self.stamps = {}
        self.plans = {}
        self.reasons = {}
        self.anchors = {}
        self.extra = []
        self.units = []
        self.records = {}
        self.conflicts = set()
        self.cuts = {}
        self.companions = []
        self.method_tool = self.method_candidate = None
        self.method_restart = None
        self.method_base = None
        self.separate_image = False
        self.method_patches = []

    def configure(self, nodes):
        source = os.getenv("UECLING_METHOD_SOURCE")
        if source and self.pool is not None and not self.retry:
            from MethodIncremental.Service import select
            self.method_tool = select(self.build, nodes, source)
            if not self.method_tool:
                self.build.report("Method source or matching tools unavailable. Using normal file compilation.")
        if self.enabled:
            def exceptions(node):
                return set(node.get("arguments", ())) & {"-fexceptions", "-fcxx-exceptions"}

            if not self.struct_only and any(map(exceptions, nodes)):
                self.enabled = False
                return
            # The gate's leave callback requires ordinary returns. UE's normal
            # no-exceptions policy is explicit for this opt-in profile.
            for n in nodes:
                source = self.build.path(n["source"])
                if not exceptions(n) and (stamp := struct_method_stamp(self.build.script_root, source)):
                    self.stamps[source] = stamp
                elif self.struct_only:
                    continue
                if "-fno-exceptions" not in n.get("arguments", ()):
                    n["arguments"] = [*n.get("arguments", ()), "-fno-exceptions"]

    def enabled_for(self, source):
        return self.enabled and (not self.struct_only or source in self.stamps)

    def begin(self, slot, source, folder):
        self.request(source, folder, parent_key(slot.key) if self.enabled_for(source) else None)

    def request(self, source, folder, key):
        build = self.build
        eligible = (self.enabled_for(source) and source.is_relative_to(build.script_root)
                    and source.suffix.lower() == ".cpp" and not source.name.endswith(".generated.cpp"))
        request = dict(version=1, root=build.script_root.as_posix().rstrip('/')+'/', functions=eligible)
        base = None
        if eligible:
            if source in self.stamps:
                request['struct_stamp'] = self.stamps[source]
            previous = getattr(self.pool, 'script_bases', {}).get(source)
            reason = 'matched'
            if self.retry:
                reason = 'full-retry'
            elif not key:
                reason = 'cold-writer'
            elif not previous:
                reason = 'first'
            elif previous.key != key:
                reason = 'compiler-inputs'
            elif not build.unchanged(previous.dependencies):
                reason = 'dependencies'
            elif not build.unchanged({str(previous.object): previous.digest}):
                reason = 'base-object'
            else:
                request['base'] = signature(previous.unit)
                base = previous
            self.reasons[source] = reason
        self.plans[source] = (key, base)
        (folder / 'reload.request').write_text(json.dumps(request, separators=(',', ':')), encoding='utf-8')

    def cold(self, source, response, log):
        """Run the regular writer once, with the same Clang codegen hook."""
        build = self.build
        self.request(source, response.parent, None)
        try:
            build.run_worker('--reload-compile-v1', response, log)
        except ValueError as error:
            # Pre-feature file Workers reject the new command with EX_USAGE.
            # Do not mask errors from a Worker that actually handled our file.
            if ('Worker exited 64.' in str(error) and log.is_file()
                    and b'usage: UEClingFileCompileCloneWorker' in log.read_bytes()[:400]):
                build.report("legacy file Worker, using the ordinary cold compiler")
                return False
            raise
        return True

    def remember_cold(self, source, flags, inventory):
        build = self.build
        snapshot = build.snapshot([build.clone_worker, build.clone_header, *build.global_inputs])
        self.plans[source] = (parent_key((build.cache, build.directory, flags, inventory, snapshot, True)), None)

    def collect(self, source, outputs, dependencies):
        """Run after provisional adoption and PCM validation, before action publication."""
        build = self.build
        obj = outputs['obj']
        path = obj.parent / 'reload.json'
        if not path.is_file():  # Unmodified or older Worker.
            return
        receipt = json.loads(path.read_bytes())
        check(receipt.get('version') == 1 and Path(receipt['source']) == source and
              receipt['digest'] == build.file_hash(source), f"source mismatch: {source}")
        outputs['script_layout'] = path
        unit = receipt.get("unit")
        reason = self.reasons.get(source, 'ordinary')
        if unit is None:
            if source in self.reasons:
                build.report(f"function partition {source.name} entries=0 base_obj_reused=0 "
                             f"reason={receipt.get('skipped', 'no-eligible-functions')}")
            return
        check(self.enabled_for(source) and valid(unit) and source in self.plans, "unexpected function metadata")
        key, base = self.plans[source]
        undo = base and not unit['edits'] and base.unit == unit
        if unit['edits'] or undo:
            check(base and base.unit['outer'] == unit['outer'] and base.unit['names'] == unit['names']
                  and base.unit['id'] == unit['id'] and unit['edits'] == [
                      i for i, value in enumerate(unit['hashes']) if base.unit['hashes'][i] != value],
                  "edit set disagrees with original object")
            check({str(p) for p in dependencies if p != source} == set(base.dependencies)
                  and build.unchanged(base.dependencies), "dependency closure changed")
            from BuildIncremental import digest
            check(digest(base.object) == base.digest, "base object changed")
            if not undo:
                changed = obj.parent / 'changes.obj'
                obj.replace(changed)
                outputs['script_changes'] = changed
            shutil.copyfile(base.object, obj)
            check(digest(obj) == base.digest, "base object changed during copy")
            build.hashes.pop(str(obj), None)
            receipt['base'] = base.unit
        receipt['parent'] = key
        path.write_text(json.dumps(receipt, separators=(',', ':')), encoding='utf-8')
        if base:
            if base.unit['names'] != unit['names']:
                reason = 'function-set'
            elif base.unit['outer'] != unit['outer']:
                reason = 'other-code-or-data'
            elif undo:
                reason = 'restored'
        build.report(f"function partition {source.name} entries={len(unit['names'])} "
                     f"changed={len(unit['edits'])} base_obj_reused={int(bool(unit['edits'] or undo))} "
                     f"reason={reason}")

    def inspect(self, nodes, objects):
        """Consume only digest-checked action outputs, including on an OBJ cache hit."""
        build = self.build
        for node in nodes:
            name = node['id']
            obj = objects[name]
            source = build.path(node['source'])
            action = build.actions['obj-'+name]
            outputs = action['outputs']
            if "methods" in outputs:
                from MethodIncremental.Service import inspect
                inspect(self, source, obj, outputs)
                continue
            if 'script_layout' not in outputs:
                continue
            path = Path(outputs['script_layout'])
            check(path == obj.parent / 'reload.json', "layout path")
            receipt = json.loads(path.read_bytes())
            check(receipt['version'] == 1 and Path(receipt['source']) == source
                  and receipt['digest'] == build.file_hash(source), "stale layout")
            self.cuts[source] = receipt.get('cuts', [])
            if receipt.get("complete"):
                for row in receipt.get("records", []):
                    header = Path(row['file'])
                    if not header.is_relative_to(build.script_root) or header.suffix.lower() not in ('.hpp', '.h'):
                        continue
                    key = (str(header), row['name'])
                    if key in self.records and self.records[key] != row:
                        self.conflicts.add(key)
                    self.records[key] = row
            unit = receipt.get('unit')
            if unit is None:
                continue
            check(self.enabled_for(source) and valid(unit), "invalid function table")
            base = receipt.get('base', unit)
            check(valid(base) and not base['edits'] and base['id'] == unit['id'] and
                  base['outer'] == unit['outer'] and base['names'] == unit['names'], "wrong base")
            check(unit['edits'] == [i for i, h in enumerate(unit['hashes']) if h != base['hashes'][i]]
                  and bool(unit['edits']) == ('script_changes' in outputs), "inconsistent cached change set")
            if unit['edits']:
                changed = Path(outputs['script_changes'])
                check(changed == obj.parent / 'changes.obj', "patch path")
                self.extra.append(changed)
            self.units.append(dict(id=unit['id'], count=len(unit['names']), edits=unit['edits']))
            key = receipt.get('parent')
            if isinstance(key, str) and re.fullmatch('[0-9a-f]{64}', key):
                inputs = [Path(n) for n in action["inputs"] if Path(n) != source]
                self.anchors[source] = Base(key, obj, build.file_hash(obj), build.snapshot(inputs), base)

    def finish(self, link, objects, result):
        if self.method_candidate:
            from MethodIncremental.Service import verify
            verify(self)
        if self.units:
            # Any unaccounted object (even in another TU) changes this identity.
            # In that case the Editor cannot substitute a partial update.
            ids = [u['id'] for u in self.units]
            check(len(set(ids)) == len(ids), "duplicate source identity")
            identity = fingerprint([link["id"], link.get("arguments", []),
                                    [(k, self.build.file_hash(objects[k])) for k in link['objects']],
                                    self.build.snapshot([*self.companions, *self.build.global_inputs,
                                        *(self.build.path(x) for x in link.get("inputs", [])),
                                        *(self.build.path(x) for x in link.get("libraries", []))])])
            result['function_reload'] = dict(version=2 if self.separate_image else 1,
                                             anchor=identity, units=self.units)
        if self.pool is not None:
            self.pool.script_bases = self.anchors

    def link(self, destination, suffix, *, image_dir=None):
        if not self.extra:
            return {}
        dll = (image_dir or destination) / ('UEClingChanges' + suffix + '.dll')
        pdb = dll.with_suffix('.pdb')
        response = destination / 'changes.rsp'
        flags = ['/NOLOGO', '/DLL', '/NOENTRY', '/MACHINE:X64', '/DEBUG:FULL', '/NODEFAULTLIB',
                 '/INCREMENTAL:NO', '/OPT:NOICF', '/LLDIGNOREENV', '/threads:1', '/MANIFEST:NO',
                 '/PDBALTPATH:%_PDB%', '/OUT:'+dll.as_posix(), '/PDB:'+pdb.as_posix(),
                 *(p.as_posix() for p in self.extra)]
        try:
            if self.method_patches:
                from MethodIncremental.Link import bind, verify_image
                paths, imports = bind(self.build, self.method_patches, self.method_libraries)
                flags.extend(path.as_posix() for path in paths)
            response.write_text(subprocess.list2cmdline(flags)+'\n', encoding='utf-8')
            self.build.run_worker('--link', response, destination / 'changes.log')
            if self.method_patches:
                verify_image(dll, imports, {u["id"] for u in self.units if u["edits"]})
        except (OSError, ValueError) as error:
            raise RetryDiscovery(f"change image requires a full build: {error}") from error
        return dict(changes=dll, changes_pdb=pdb)
