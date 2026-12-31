"""Optional PCM companions owned by one locked, serialized typed build.

A first successful compile is always self-contained. Its file parent can
prewarm independent native providers. Only a later compile can consume them.
A type-only supplement can improve that first link without changing its code.
The immutable OBJ action owns every companion required by the final link.
"""
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import struct
import tempfile
import time
import uuid

import PcmCoff
from PcmCoff import methods, require, type_object


VERSION = 1
ERRORS = (OSError, ValueError, KeyError, TypeError, IndexError, RecursionError, struct.error)
REQUEST = "clone.obj.pcm-request"
RECEIPT = "clone.obj.pcm-receipt"
DEPENDENCIES = "pcm-dependencies.json"
KINDS = ("pcm_types", "pcm_methods")
TYPE_NAME = re.compile(r"(?:[A-Za-z_]\w*::)*T\w+<[A-Za-z_]\w*>", re.ASCII)
# Only reviewed, leaf UE math members. Never turn arbitrary script text or a
# mangled name into C++. The original OBJ must prove all three definitions.
MATH = {
    "??0?$TVector@N@Math@UE@@QEAA@NNN@Z":
        "template UE::Math::TVector<double>::TVector(double, double, double);",
    "??0?$TTransform@N@Math@UE@@QEAA@AEBU?$TVector@N@12@@Z":
        "template UE::Math::TTransform<double>::TTransform(const UE::Math::TVector<double> &);",
    "?GetTranslation@?$TTransform@N@Math@UE@@QEBA?AU?$TVector@N@23@XZ":
        "template UE::Math::TVector<double> UE::Math::TTransform<double>::GetTranslation() const;",
}


class Changed(RuntimeError):
    """Retry this job without companions, before the Editor sees the DLL."""


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encoded(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"), sort_keys=True).encode()


def publish(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(uuid.uuid4().hex + ".tmp")
    try:
        tmp.write_bytes(data)
        tmp.replace(path)
    finally:
        tmp.unlink(missing_ok=True)


def checked(path):
    require(path.suffix == ".obj" and re.fullmatch("[0-9a-f]{64}", path.stem))
    with path.open("rb") as src:
        require(hashlib.file_digest(src, "sha256").hexdigest() == path.stem, "provider digest changed")


def request(folder, lines):
    data = ("UEPCM1\n" + "\n".join(lines) + "\n").encode()
    require(len(data) <= 1024 * 1024)
    (folder / REQUEST).write_bytes(data)


def receipt(folder):
    path = folder / RECEIPT
    require(path.stat().st_size <= 8 * 1024 * 1024, "oversized PCM reply")
    lines = path.read_text(encoding="utf-8").splitlines()
    require(lines[:1] == ["UEPCM1"] and lines[-1:] == ["OK"], "incomplete PCM reply")
    result = {kind: set() for kind in "RTFM"}
    layouts = {}
    for line in lines[1:-1]:
        kind, owner, path, name, *fields = line.split("\t")
        key = "\t".join((owner, path, name))
        if kind == "D":
            require(key not in layouts and len(fields) >= 2)
            layouts[key] = fields
        else:
            require(kind in result and not fields)
            result[kind].add(key)
    return result, layouts


def type_plan(roots, layouts, modules):
    chosen, imports = [], set()
    for key in sorted(roots):
        owner, pcm, name = key.split("\t")
        if (not re.fullmatch(r"UE[A-Za-z0-9_]+", owner) or modules.get(owner) != pcm
                or name.startswith("std::") or not TYPE_NAME.fullmatch(name)):
            continue
        fields = layouts[key][2:]
        if fields and all(f.split(":", 3)[2] == "1" for f in fields):
            chosen.append(key)
            imports.add(owner)
    require(0 < len(chosen) <= 256, "no eligible PCM type set")
    # Ask the provider to emit the complete native records nested by value,
    # even if -gmodules normally treats them as external module definitions.
    needed = set(chosen)
    for _ in range(5):
        previous = len(needed)
        for key in sorted(needed):
            for field in layouts[key][2:]:
                child = key.rsplit("\t", 1)[0] + "\t" + field.split(":", 3)[3]
                if child in layouts:
                    needed.add(child)
        if len(needed) == previous:
            break
    source = ["#pragma clang module import " + owner for owner in sorted(imports)]
    for i, key in enumerate(chosen):
        name = key.rsplit("\t", 1)[1]
        size, align = map(int, layouts[key][:2])
        source.append(f"static_assert(sizeof(::{name})=={size} && alignof(::{name})=={align});")
        source.append(f'extern "C" void UeDebugLayout{i}(const ::{name}& value) {{}}')
    return chosen, needed, "\n".join(source) + "\n"


def method_options(flags):
    # This only selects a candidate for comparison, never permission to use it.
    # Keep all target, packing, optimization and ordinary preprocessor options.
    # Include paths and UBT's import annotations vary with the visible UE modules.
    options = []
    args = iter(flags)
    for flag in args:
        if flag in ("-I", "-isystem"):
            require(next(args, None))
        elif not flag.startswith(("-fmodule-file=", "-fmodule-map-file=")) and not re.fullmatch(
                r"-D[A-Z0-9_]+_API=DLLIMPORT", flag):
            options.append(flag)
    return options


def generate(slot, folder, source, provide=()):
    """Borrow this now-idle parent, with identical explicit PCM arguments.
    This is a raw subrequest, never a recursive call to compile()/the pool.
    """
    with tempfile.TemporaryDirectory(prefix="pcm-", dir=folder) as temp:
        tmp = Path(temp)
        cpp = tmp / "provider.cpp"
        cpp.write_text(source, encoding="utf-8", newline="\n")
        if provide:
            request(tmp, ["P\t" + k for k in sorted(provide)])
        require(slot.process and slot.process.poll() is None, "PCM parent unavailable")
        try:
            slot.dispatch(cpp, tmp)
            status, pid, child, *_ = slot.wait(tmp / "clone-result", 60)
            require(int(pid) == slot.process.pid and int(child) > 0 and pid != child)
        except ERRORS:
            slot.close()  # A timed-out request must not share its slot with the next job.
            raise
        require(status == "0", "Clang declined PCM provider")
        return (tmp / "clone.obj").read_bytes(), receipt(tmp) if provide else None


@dataclass
class Plan:
    index: Path
    key: str
    modules: dict
    records: dict
    learn: set


class Cache:
    def __init__(self, build):
        self.build = build
        self.root = build.cache / "pcm-companions" / str(VERSION)
        self.types = build.environment.get("UECLING_PCM_TYPES") == "1"
        self.functions = build.environment.get("UECLING_PCM_METHODS") == "1"
        self.identity = [VERSION, self.types, self.functions,
                         digest(Path(__file__).read_bytes()), digest(Path(PcmCoff.__file__).read_bytes())]
        self.linked = ()
        self.pending = {}
        self.attached = {}

    def plan(self, slot, source):
        flags = slot.key[2]
        if ("-fno-implicit-modules" not in flags or "-gmodules" not in flags or
                "-gcodeview" not in flags or "-g2" not in flags):
            return None
        modules = {}
        for flag in flags:
            if flag.startswith("-fmodule-file="):
                owner, sep, path = flag[len("-fmodule-file="):].partition("=")
                if not sep or not owner or not path or owner in modules:
                    return None
                modules[owner] = str(Path(path))
        maps = [Path(f.split("=", 1)[1]) for f in flags if f.startswith("-fmodule-map-file=")]
        if not modules or len(maps) != 1 or "UECore" not in modules:
            return None
        inputs = self.build.snapshot([*maps, *map(Path, modules.values())])
        key = digest(encoded([self.identity, str(self.build.directory), flags, slot.key[4], inputs, source.name]))
        index = self.root / "bindings" / (key + ".json")
        try:
            data = json.loads(index.read_bytes())
            records = data["records"]
            require(data["key"] == key and data["checksum"] == digest(encoded([key, records])))
            require(isinstance(records, dict) and set(records) <= set(KINDS))
        except ERRORS:
            records = {}
        enabled = set()
        if self.types:
            enabled.add("pcm_types")
        if self.functions and not any(f.startswith("-O") and f != "-O0" for f in flags):
            enabled.add("pcm_methods")
        for kind in list(records):
            try:
                record = records[kind]
                require(kind in enabled and isinstance(record["keys"], list) and 0 < len(record["keys"]) <= 256)
                for entry in record["keys"]:
                    require(isinstance(entry, str))
                    owner, path, name = entry.split("\t")
                    require(modules.get(owner) == path)
                    if kind == "pcm_types":
                        require(TYPE_NAME.fullmatch(name) and isinstance(record["layouts"], dict)
                                and entry in record["layouts"])
                    else:
                        require(owner == "UECore" and name in MATH)
                checked(self.provider(record))
            except ERRORS:
                del records[kind]
                self.build.report(f"PCM provider miss {source.name} {kind}")
        return Plan(index, key, modules, records, enabled.difference(records))

    def provider(self, record):
        require(re.fullmatch("[a-f0-9]{64}", record["object"]))
        return self.root / "objects" / (record["object"] + ".obj")

    def begin(self, slot, source, folder):
        if not getattr(slot, "pcm_supported", False):
            return
        try:
            plan = self.plan(slot, source)
            if not plan:
                return
            lines = [kind.removeprefix("pcm_") for kind in sorted(plan.learn)]
            for kind, group in plan.records.items():
                op = "T" if kind == "pcm_types" else "M"
                lines.extend(op + "\t" + entry for entry in group["keys"])
            if lines:
                request(folder, lines)
                self.pending[folder] = plan
        except ERRORS as exc:
            # Never dispatch a partial request after a failed write.
            (folder / REQUEST).unlink(missing_ok=True)
            self.build.report(f"PCM provider skipped {source.name}: {exc}")

    def store(self, raw, keys, **metadata):
        record = dict(object=digest(raw), keys=sorted(keys), **metadata)
        obj = self.provider(record)
        if not obj.is_file() or digest(obj.read_bytes()) != record["object"]:
            publish(obj, raw)
            getattr(self.build, "hashes", {}).pop(str(obj), None)
        checked(obj)
        return record

    def learn_types(self, slot, plan, observed, layouts):
        chosen, needed, source = type_plan(observed["R"], layouts, plan.modules)
        data, (proof, measured) = generate(slot, self.build.cache, source, needed)
        require(needed <= proof["R"] and all(layouts[k] == measured[k] for k in needed),
                "prewarmed layout mismatch")
        return self.store(type_object(data), chosen, layouts={k: measured[k] for k in sorted(needed)})

    def learn_methods(self, slot, plan, obj):
        proof = methods(obj.read_bytes(), MATH)
        # Even a different UECore generation must first match all the machine
        # bodies and literal relocations emitted by its own complete compile.
        source = "#pragma clang module import UECore\n" + "\n".join(MATH.values()) + "\n"
        flags = method_options(slot.key[2])
        key = digest(encoded([self.identity, str(self.build.directory), slot.key[4], flags, source, proof]))
        shared = self.root / "math" / (key + ".json")
        keys = ["UECore\t" + plan.modules["UECore"] + "\t" + symbol for symbol in MATH]
        try:
            record = json.loads(shared.read_bytes())
            path = self.provider(record)
            checked(path)
            require(methods(path.read_bytes(), MATH, provider=True) == proof)
            return dict(object=record["object"], keys=keys)
        except ERRORS:
            pass
        data, _ = generate(slot, self.build.cache, source)
        require(methods(data, MATH, provider=True) == proof, "prewarmed COMDAT mismatch")
        record = self.store(data, keys)
        publish(shared, encoded(record))
        return record

    def finish(self, slot, output, obj, provisional):
        plan = self.pending.pop(output.parent, None)
        if not plan:
            return
        observed, layouts = receipt(output.parent)
        used = {}
        for op, kind in zip(("T", "M"), KINDS):
            if not observed[op]:
                continue
            record = plan.records.get(kind)
            require(record and observed[op].issubset(record["keys"]), "unbound PCM reply")
            if op == "T":
                require(observed[op] <= layouts.keys() and
                        all(record["layouts"].get(k) == value for k, value in layouts.items()),
                        "consumer layout changed")
            path = self.provider(record)
            checked(path)
            used[kind] = path
            self.build.report(f"PCM provider used {output.name} {kind} count={len(observed[op])} id={path.stem[:12]}")
        if used:
            self.attached[output] = used
        # Speculative clones can be discarded after discovery. Do not publish
        # new bindings from them. A clean miss always has a complete local OBJ.
        if provisional or not plan.learn:
            return
        changed = False
        for kind in sorted(plan.learn):
            start = time.perf_counter()
            try:
                if kind == "pcm_types":
                    if not observed["R"]:
                        continue
                    result = self.learn_types(slot, plan, observed, layouts)
                    # No methods or directives live here. Give the first PDB
                    # complete nested definitions, even with the full OBJ.
                    self.attached.setdefault(output, {})[kind] = self.provider(result)
                else:
                    if not all("UECore\t" + plan.modules["UECore"] + "\t" + k in observed["F"] for k in MATH):
                        continue
                    result = self.learn_methods(slot, plan, obj)
                plan.records[kind] = result
                changed = True
                self.build.report(f"PCM provider warm {output.name} {kind} count={len(result['keys'])} "
                                  f"ms={(time.perf_counter()-start)*1000:.3f}")
            except ERRORS as exc:
                self.build.report(f"PCM provider skipped {output.name} {kind}: {exc}")
        if changed:
            doc = dict(key=plan.key, records=plan.records, checksum=digest(encoded([plan.key, plan.records])))
            try:
                publish(plan.index, encoded(doc))
            except OSError as exc:
                self.build.report(f"PCM provider index skipped: {exc}")

    def move(self, old, new):
        if old in self.attached:
            self.attached[new] = self.attached.pop(old)

    @staticmethod
    def dependencies(output, providers):
        return encoded(dict(version=VERSION, consumer=output.name,
                            providers={kind: path.name for kind, path in providers.items()}))

    def outputs(self, output):
        paths = self.attached.pop(output, {})
        if paths:
            binding = output.parent / DEPENDENCIES
            try:
                publish(binding, self.dependencies(output, paths))
            except OSError as exc:
                raise Changed(str(exc)) from exc
            paths["pcm_dependencies"] = binding
        return paths

    def members(self, node, objects):
        providers = {}
        try:
            for name in node["objects"]:
                outputs = self.build.actions["obj-" + name]["outputs"]
                required = {kind: Path(outputs[kind]) for kind in KINDS if kind in outputs}
                if not required and "pcm_dependencies" not in outputs:
                    continue
                output = objects[name]
                binding = output.parent / DEPENDENCIES
                require(Path(outputs["obj"]) == output and Path(outputs["pcm_dependencies"]) == binding)
                require(binding.read_bytes() == self.dependencies(output, required), "changed PCM input list")
                for kind, path in required.items():
                    require(path.parent == self.root / "objects")
                    if path not in providers:
                        checked(path)
                        providers[path] = kind
                    else:
                        require(providers[path] == kind)
        except ERRORS as exc:
            raise Changed(str(exc)) from exc
        if providers:
            self.build.report(f"PCM providers linked={len(providers)}")
        self.linked = tuple(providers)
        return list(providers)

    def verify(self):
        try:
            for path in self.linked:
                checked(path)
        except ERRORS as exc:
            raise Changed(str(exc)) from exc
