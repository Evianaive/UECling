"""Opt-in reuse of a validated UE entry list during a reflected field edit.

Keep the original ordered -M/-H result in the bounded, in-process clone
recipe. Never publish a guessed scan. A new OBJ must confirm the old lookup
events, dependency set and compile environment before it can be linked.
"""
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import weakref

from BuildIncremental import CACHE_FORMAT, canonical_json, digest


class RetryDiscovery(RuntimeError):
    """Discard a tentative job and retry with normal discovery before link."""


# These filters only reject candidates. No syntax match authorizes an OBJ.
# Keep the unedited parts of the header byte-exact. Only accept complete
# two-line properties with a simple type and an optional decimal initializer.
_FIELD = re.compile(
    rb'^(?:[ \t]*\r?\n)?[ \t]*UPROPERTY\([a-zA-Z0-9_,= ".\t]*\)[ \t]*\r?\n'
    rb'[ \t]*[A-Za-z_]\w*[ \t]+[A-Za-z_]\w*(?:[ \t]*=[ \t]*-?[0-9]+)?;[ \t]*\r?\n', re.M)
_UNSUPPORTED = re.compile(
    rb'\\[ \t]*[\r\n]|\?\?|%:|\x00|##|R"|_Pragma|__pragma|__has_|__COUNTER__|'
    rb'\b(?:import|module|include_next|embed)\b')
_INCLUDE = re.compile(rb'\s*#\s*include\s+"([^"]+)"\s*')


def fingerprint(value):
    return hashlib.sha256(value).digest()


def header_shape(data, name):
    if (not data.startswith(b"#pragma once") or _UNSUPPORTED.search(data)
            or b"/*" in data or b"UCLASS(" not in data):
        return None
    last = None
    for line in data.splitlines()[1:]:
        if b"#" not in line:
            continue
        include = _INCLUDE.fullmatch(line)
        if not include:
            return None
        last = include[1]
    if last == name.encode("utf-8") + b".generated.h":
        return fingerprint(_FIELD.sub(b"", data))


def generated_shape(data):
    # Only compiler-owned UHT registrars. Preserve the complete prefix up
    # through the last include, and every subsequent directive in order.
    if _UNSUPPORTED.search(data):
        return None
    end = 0
    lines = data.splitlines(keepends=True)
    for i, line in enumerate(lines):
        if b"#" not in line:
            continue
        if not line.lstrip().startswith(b"#"):
            return None
        if re.match(rb'\s*#\s*include\b', line):
            if not _INCLUDE.fullmatch(line):
                return None
            end = i + 1
    if end:
        return fingerprint(b"".join(lines[:end]) + b"\0" + b"".join(l for l in lines[end:] if b"#" in l))


def receipt(obj, source, header, index, modules):
    """Only seed from a complete, successful trace agreeing with discovery."""
    path = obj.parent / "compile-includes.json"
    try:
        data = path.read_bytes()
        record = json.loads(data)
        if (record["version"] != 1 or record["success"] is not True or record["truncated"] is not False
                or Path(record["source"]) != source or not isinstance(record["misses"], list)):
            return None
        local = {source}
        native = {}
        for event in record["includes"]:
            if event["kind"] == "has_include":
                continue
            if event["kind"] != "include" or not event["file"]:
                return None
            if event["from"] and Path(event["from"]) not in local:
                continue  # A transitive include inside a native header.
            path = Path(event["file"])
            item = index.native_header(path)
            if item:
                native[path] = item["module"]
            elif not event["imported"]:
                local.add(path)
            else:
                return None
        if (header in local and native
                and native == {Path(e["header"]): e["module"] for e in modules["matches"]}):
            return hashlib.sha256(data).hexdigest()
    except (OSError, ValueError, KeyError, TypeError, RecursionError):
        pass


@dataclass(frozen=True)
class Proof:
    target: object
    signature: tuple
    inputs: dict
    outputs: dict
    paths: dict
    trace: str


class CompileDiscovery:
    def __init__(self, early, mode):
        self.early = early
        self.verify = mode == "verify"
        self.seeds = {}
        self.proposals = {}
        self.scans = {}

    def start(self, build, index, nodes):
        self.index = index
        if self.verify:
            return
        changed = getattr(build, "changed_script_stems", None)
        if not changed:
            return
        # Reserve compiler slots before sizing the scan pool. A provisional
        # child can overlap sibling cache checks and native map preparation.
        candidates = []
        for node in nodes:
            previous = self.early.pool.recipes.get(node["id"] + ".obj")
            if (previous and previous.proof and previous.proof.target() is index
                    and previous.source.stem.removesuffix(".generated").casefold() in changed):
                candidates.append(node)
        if candidates:
            self.early.start(build, candidates, allow_defer=True)

    def propose(self, build, name, source, content, key):
        scripts = getattr(build, "script_root", build.directory / "Scripts")
        generated = source.parent == getattr(build, "registration_directory", None)
        owner = source.stem.removesuffix(".generated")
        if (source.name != owner + (".generated.cpp" if generated else ".cpp")
                or (not generated and source.parent != scripts)):
            return None
        header = scripts / (owner + ".h")
        try:
            contents = header.read_bytes()
            shape = header_shape(contents, owner)
        except OSError:
            return None
        body = generated_shape(content) if generated else fingerprint(content)
        if not shape or not body:
            return None
        # The full prefix in the normal cache key includes all generated
        # registration bytes. Here those bytes have their own stricter scope.
        environment = {k: v for k, v in key.items() if k != "prefix"}
        signature = (fingerprint(canonical_json(environment).encode()), shape, body)
        self.seeds[name] = (signature, header, source)
        prev = self.early.pool.recipes.get(name + ".obj")
        proof = prev.proof if prev else None
        deferred = name in getattr(self.early, "deferred", {})
        if (not proof or proof.target() is not self.index or signature != proof.signature
                or owner.casefold() not in (getattr(build, "changed_script_stems", None) or ())
                or (not self.verify and not deferred and not any(prev is p for p, _, _ in self.early.pending.values()))
                or not build.unchanged(proof.inputs) or not build.unchanged(proof.outputs)):
            return None
        if deferred:
            # Freeze the editable inputs now. take() independently checks
            # their live bytes before moving a later child into an OBJ action.
            inputs = build.snapshot(prev.editable)
            if (inputs.get(str(header)) != fingerprint(contents).hex()
                    or inputs.get(str(source)) != fingerprint(content).hex()):
                return None
        self.proposals[name] = prev
        if not self.verify:
            build.report(f"compile discovery provisional {name}")
            return proof.paths

    def capture(self, build, obj, deps, modules):
        name = obj.stem
        if name not in self.seeds or name not in self.scans:
            return None
        signature, header, source = self.seeds[name]
        if header not in deps or source not in deps:
            return None
        evidence = receipt(obj, source, header, self.index, modules)
        if not evidence:
            return None  # For example an older companion with no observer.
        try:
            record = json.loads((build.cache / ("include-scan-" + name) / "current.json").read_bytes())
            inputs, outputs = record["inputs"], record["outputs"]
            paths = self.scans[name]
            if (record["format"] != CACHE_FORMAT or not {"dependencies", "trace"} <= paths.keys()
                    or record["paths"] != {k: str(v) for k, v in paths.items()}
                    or set(outputs) != {str(v) for v in paths.values()} or str(header) not in inputs
                    or not build.unchanged(inputs) or not build.unchanged(outputs)):
                return None
            fixed = {k: v for k, v in inputs.items() if k != str(header)}
            return Proof(weakref.ref(self.index), signature, fixed, outputs, paths, evidence)
        except (OSError, KeyError, ValueError, TypeError, AttributeError):
            return None

    def check(self, build):
        for name, prev in self.proposals.items():
            ready = self.early.ready.get(name + ".obj")
            try:
                same = bool(ready and ready[0] is prev and prev.modules == self.early.modules.get(name)
                            and digest(ready[2].parent / "compile-includes.json") == prev.proof.trace)
                if self.verify:
                    equal = all(self.scans[name][k].read_bytes() == prev.proof.paths[k].read_bytes()
                                for k in ("dependencies", "trace"))
                    build.report(f"compile discovery verify {name} receipt={same} scan={equal}")
                    continue  # The normal scan is authoritative, including on disagreement.
            except (KeyError, OSError):
                same = False
            if not same:
                if self.verify:
                    build.report(f"compile discovery verify {name} unavailable")
                    continue
                raise RetryDiscovery(f"{name} changed dependency evidence or failed to compile")
            build.report(f"compile discovery confirmed {name}")

    def check_consumed(self):
        # take() checks flags, inventory, PCM generation and editable inputs.
        # A confirmed receipt cannot authorize a different final object.
        if not self.verify:
            for name in self.proposals:
                if name + ".obj" in self.early.ready:
                    raise RetryDiscovery(f"{name} did not consume its verified clone")
