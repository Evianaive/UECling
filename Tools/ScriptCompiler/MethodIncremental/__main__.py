"""Build a baseline and successive source revisions. Emits OBJ paths, never loads code."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

from .Session import Session


ERRORS = (ValueError, RuntimeError, OSError, subprocess.TimeoutExpired)


def answer(session, change=None):
    if change is None:
        return dict(kind="base", object=str(session.base), slots=session.slots,
                    source=str(session.source), flags=str(session.flags),
                    scope="clone" if session.hot else "ast")
    return dict(kind="methods", compiled=change.compiled, cached=change.cached,
                objects={o.slot: dict(path=str(o.path), sha256=o.sha256) for o in change.objects},
                companions={o.slot: dict(path=str(o.companion.path), sha256=o.companion.sha256)
                            for o in change.objects if o.companion})


def run(build):
    print(json.dumps(build()), flush=True)
    for request in sys.stdin:
        if request.strip() == "quit":
            break
        if request.strip() != "build":
            print(json.dumps(dict(kind="error", error="expected build or quit")), flush=True)
            continue
        try:
            print(json.dumps(build()), flush=True)
        except ERRORS as exc:
            print(json.dumps(dict(kind="full-build-required", reason=str(exc))), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--flags", type=Path, help="Validated Clang command line ending in -c")
    inputs.add_argument("--project", type=Path, help="Built Win64 Editor project, prepare native PCM on demand")
    parser.add_argument("--worker", type=Path, help="Matching UEClingScriptCompiler.exe, required with --project")
    parser.add_argument("--engine-dir", type=Path)
    parser.add_argument("--full-debug", action="store_true")
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="New, session-private directory")
    parser.add_argument("--cwd", type=Path)
    parser.add_argument("--watch", type=Path, action="append", default=[])
    parser.add_argument("--jobs", type=int, default=1)
    clones = parser.add_mutually_exclusive_group()
    clones.add_argument("--clone-worker", type=Path, help="Matching Win64 file clone worker, defaults to sibling")
    clones.add_argument("--no-clone", action="store_true", help="Use a serialized scope AST")
    parser.add_argument("--no-learning", action="store_true", help="Keep just the primary class scope")
    parser.add_argument("--no-companions", action="store_true", help="Keep patch objects self-contained")
    args = parser.parse_args()
    common = dict(clone_worker=False if args.no_clone else args.clone_worker, learn=not args.no_learning,
                  companions=not args.no_companions, jobs=args.jobs, watch=args.watch)
    if args.project and (not args.worker or args.cwd):
        parser.error("--project requires --worker and runs in the project directory")
    if not args.project and (args.worker or args.engine_dir or args.full_debug):
        parser.error("--worker, --engine-dir and --full-debug require --project")
    try:
        if args.project:
            from .Project import ProjectSession
            with ProjectSession(args.compiler, args.project, args.worker, args.source, args.output,
                                engine_dir=args.engine_dir, fast_debug=not args.full_debug,
                                **common) as project:
                def build():
                    candidate = project.build()
                    change = None if candidate.replace_base else candidate.revision
                    return dict(answer(candidate.session, change), generation=candidate.generation,
                                reason=candidate.reason, environment=candidate.profile.identity,
                                pcm=candidate.profile.pcm, libraries=candidate.profile.libraries)
                run(build)
        else:
            with Session(args.compiler, args.flags, args.source, args.output,
                         cwd=args.cwd, **common) as session:
                first = True

                def build():
                    nonlocal first
                    change = None if first else session.update()
                    first = False
                    return answer(session, change)

                run(build)
    except ERRORS as exc:
        print(json.dumps(dict(kind="full-build-required", reason=str(exc))), flush=True)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
