"""One explicit, non-generated file in the existing managed file-script service.

Script Blueprint's own generated methods already have a dispatch table. Never
select those methods, UHT glue or arbitrary scripts by pattern. The action
cache stores relocatable base/patch objects, not a process or its addresses.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from BuildIncremental import canonical_json, digest, write_json
from CompileDiscovery import RetryDiscovery
from .Session import InputsChanged, Revision, Session
from .Source import Fallback, require


def select(build, nodes, name):
    """Acceptance is explicit, relative to the configured script root."""
    path = Path(name)
    if (not path.parts or path.drive or path.root or ".." in path.parts or path.suffix.lower() != ".cpp"
            or path.name.lower().endswith((".gen.cpp", ".generated.cpp"))
            or path.parts[0].lower() in ("ueclinggenerated", "scriptblueprints")):
        return None
    requested = build.script_root / path
    matches = [n for n in nodes if build.path(n["source"]) == requested]
    if len(matches) != 1 or requested.resolve() != requested:
        return None
    node, = matches
    tool = build.worker.with_name("UEClingMethodCompiler.exe")
    args = node.get("arguments", ())
    # The editor normally enables PCM debug-type reuse. Its providers are
    # attached per object by the ordinary file worker. A method action never
    # submits its OBJ to that worker and declares its own providers instead.
    if (not tool.is_file() or node.get("pch")
            or set(args) & {"-fexceptions", "-fcxx-exceptions"}
            or any(a.startswith(("-include", "/FI")) for a in args)):
        return None
    if "-fno-exceptions" not in args:
        node["arguments"] = [*args, "-fno-exceptions"]
    build.method_source = requested
    build.binary_paths.add(tool)
    return tool


def _open(build, owner, recipe, flags, output):
    source = build.method_source
    rsp = output.parent / "methods.rsp"
    rsp.write_text(subprocess.list2cmdline([*flags, "-include", build.clone_header.as_posix(), "-c"]) + "\n",
                   encoding="utf8")
    session = Session(owner.method_tool, rsp, source, output.parent / "method-work",
                      watch=[build.clone_header, *build.global_inputs], cwd=build.directory,
                      clone_worker=build.clone_worker, environment=build.environment)
    session.recipe = recipe
    session.verified_headers = {}
    owner.pool.method_session = session
    if session.hot:
        from .Recovery import save
        try:
            session.seed = save(session, build)
        except (ValueError, OSError) as exc:
            build.report(f"Method restart disabled: {exc}")
    return session, Revision(session.scope.source, (), (), ())


def _materialize(source, destination, expected):
    # Both names are immutable, private compiler outputs. Do not create a
    # fresh multi-megabyte copy on every edit of an otherwise identical TU.
    # A failed verification must not let a normal compiler overwrite a link.
    try:
        os.link(source, destination)
    except OSError:
        if destination.exists():
            raise RetryDiscovery("method output is no longer private")
        shutil.copyfile(source, destination)
    try:
        if digest(destination) != expected:
            raise RetryDiscovery("method artifact changed during publication")
    except OSError as exc:
        raise RetryDiscovery("method artifact unavailable during publication") from exc


def compile_source(owner, flags, key, output):
    """A session is confined to a single service owner and an exact read-only generation."""
    build = owner.build
    source = build.method_source
    fixed = dict(key, inputs={k: v for k, v in key["inputs"].items() if k != str(source)})
    recipe = hashlib.sha256(canonical_json([fixed, flags]).encode()).hexdigest()
    _collect(owner, recipe)
    previous = owner.pool.method_session
    try:
        if previous and previous.recipe != recipe:
            previous.close()
            previous = owner.pool.method_session = None
        if previous:
            try:
                previous.scope.split(source.read_bytes())
                revision = previous.update(defer_accept=True)
                session = previous
            except InputsChanged:
                previous.close()
                previous = owner.pool.method_session = None
            except Fallback:
                # Intrinsic to this method? Fall back to the ordinary compiler.
                # Only start another baseline for a changed enclosing context.
                try:
                    previous.scope.split(source.read_bytes())
                except Fallback:
                    previous.close()
                    previous = owner.pool.method_session = None
                else:
                    raise
        if not previous:
            session, revision = _open(build, owner, recipe, flags, output)
        require(hashlib.sha256(revision.source).hexdigest() == key["inputs"][str(source)],
                "stale method edit")
        paths = revision.link_objects
        require(len(paths) <= 4096 and 0 < len(session.slots) <= 4096, "method table capacity")
        labels = list(session.slots.values())
        edits = [member.slot for member in revision.objects]
        changed = set(edits)
        require(edits == [k for k in labels if k in changed], "edit order disagrees with slots")
        # One action directory owns all files it needs after a service restart.
        # Both Session construction and update have just checked every
        # input. Check the copied bytes here and the source again at finish.
        record = output.parent / "methods.json"
        result = {"methods": record}
        for i, artifact in enumerate(paths):
            dest = output.parent / f"method-{i}.obj"
            _materialize(artifact.path, dest, artifact.sha256)
            result[f"method_{i}"] = dest
        if session.seed:
            seed, proof = session.seed
            dest = output.parent / "resume.json"
            if seed != dest:
                _materialize(seed, dest, proof)
            result["resume"] = dest
        companions = {o.slot: paths.index(o.companion) for o in revision.objects if o.companion}
        write_json(record, dict(version=1, source=str(source), digest=key["inputs"][str(source)], slots=labels,
                                edits=edits, objects=len(paths), base=session.pins[session.base],
                                companions=companions))
        # update() checked this session's original positive and negative
        # probes again, including the compiler and every observed PCM.
        # Only feed the action writer headers validated in the *same*
        # session. Never replace an independent observation for this build.
        headers = session.verified_headers
        if headers:
            if any(build.hashes.get(k, v) != v for k, v in headers.items()):
                raise RetryDiscovery("method header differs from the current build")
            build.hashes.update(headers)
            build.report(f"method verified header digests={len(headers)}")
        last = session.jobs[-1] if session.jobs else {}
        build.report(f"method service {source.name} base={int(not previous)} slots={len(labels)} "
                     f"compiled={len(revision.compiled)} cached={len(revision.cached)} "
                     f"companions={len(paths)-len(edits)} parent={last.get('kind', 'disk')} "
                     f"instantiations={last.get('instantiations') if revision.compiled else 0}")
        _materialize(session.base, output, session.pins[session.base])
        owner.method_candidate = session, revision
        return result, set(session.dependencies)
    except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
        build.report(f"method fallback {source.name}: {exc}")
        return {}, None


def inspect(owner, source, obj, outputs):
    """Reconstruct the standard function-reload receipt even on a cold action hit."""
    def check(condition):
        if not condition:
            raise RetryDiscovery("method receipt no longer matches this action")

    record = obj.parent / "methods.json"
    try:
        check(source == getattr(owner.build, "method_source", None) and Path(outputs["methods"]) == record)
        data = json.loads(record.read_bytes())
        check(data["version"] == 1 and data["source"] == str(source)
              and data["digest"] == owner.build.file_hash(source) and data["base"] == owner.build.file_hash(obj))
        slots, edits, count = (data[k] for k in ("slots", "edits", "objects"))
        check(isinstance(slots, list) and isinstance(edits, list)
              and all(isinstance(s, str) and re.fullmatch("[a-f0-9]{32}", s) for s in slots + edits)
              and 0 < len(slots) <= 4096 and len(set(slots)) == len(slots)
              and type(count) is int and len(edits) <= count <= min(2*len(edits), 4096))
        changed = set(edits)
        check(edits == [k for k in slots if k in changed])
        paths = [obj.parent / f"method-{i}.obj" for i in range(count)]
        check({k for k in outputs if k.startswith("method_")} == {f"method_{i}" for i in range(count)})
        check(all(Path(outputs[f"method_{i}"]) == path for i, path in enumerate(paths)))
        companions = data["companions"]
        check(isinstance(companions, dict) and set(companions) <= changed and
              all(type(i) is int for i in companions.values()) and
              sorted(companions.values()) == list(range(len(edits), count)))
        if "resume" in outputs:
            check(Path(outputs["resume"]) == obj.parent / "resume.json")
    except (ValueError, OSError, KeyError, TypeError) as exc:
        raise RetryDiscovery("invalid method receipt") from exc
    check(not owner.method_base)
    owner.method_base = obj
    owner.extra.extend(paths)
    owner.method_patches.extend(paths)
    owner.units.extend(dict(id=s, count=1, edits=[0] if s in changed else []) for s in slots)
    if ("resume" in outputs and owner.pool.method_session is None and
            owner.pool.method_restart is None and not owner.method_candidate):
        from .Recovery import Request
        b = owner.build
        seed = Path(outputs["resume"])
        owner.method_restart = Request(
            seed, b.file_hash(seed), obj, owner.method_tool, b.clone_worker, source, data["digest"],
            b.directory, (b.clone_header, *b.global_inputs), dict(b.environment), tuple(edits),
            companions, tuple((p, b.file_hash(p)) for p in paths))
        b.report("Method action restored from disk. Queued class scope preparation after publication.")


def published(owner):
    """Called after the service has made the result visible to the Editor."""
    if owner.method_candidate:
        session, revision = owner.method_candidate
        session.accepted(revision)
    elif owner.method_restart and owner.pool.method_restart is None:
        from .Recovery import Warming
        try:
            owner.pool.method_restart = Warming(owner.method_restart)
        except (RuntimeError, OSError):
            pass  # An edit will establish a full baseline as usual.


def _collect(owner, recipe):
    pool = owner.pool
    pending = pool.method_restart
    if not pending or not pending.future.done():
        return
    pool.method_restart = None
    try:
        session = pending.take()
    except Exception as exc:
        owner.build.report(f"Method restart discarded: {exc}")
        return
    if pool.method_session or session.recipe != recipe:
        session.close()
        return
    pool.method_session = session
    owner.build.report("Method restart reused the verified baseline and a freshly parsed class scope.")


def verify(owner):
    if owner.method_candidate:
        session, revision = owner.method_candidate
        try:
            session.verify(revision)
        except (ValueError, OSError) as exc:
            raise RetryDiscovery(f"method inputs changed before delivery: {exc}") from exc
        if not session.verified_headers:
            # Only the subset listed by this translation unit under its
            # live, continuous guard. Leave tool, module, script and link
            # action inputs with their own independent verification.
            session.verified_headers = {
                str(p): owner.build.hashes[str(p)] for p in session.dependencies
                if p != session.source and str(p) in owner.build.hashes and
                p.suffix.lower() in (".h", ".hpp", ".hxx", ".hh", ".inc", ".inl")
            }
