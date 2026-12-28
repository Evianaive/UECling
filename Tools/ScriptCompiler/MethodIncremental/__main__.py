"""Build a baseline and successive source revisions. Emits OBJ paths, never loads code."""
import argparse
import json
from pathlib import Path
import sys
import subprocess

from .Session import Session
from .Source import Fallback


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--flags", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="New, session-private directory")
    parser.add_argument("--cwd", type=Path)
    parser.add_argument("--watch", type=Path, action="append", default=[])
    parser.add_argument("--jobs", type=int, default=1)
    args = parser.parse_args()
    try:
        with Session(args.compiler, args.flags, args.source, args.output,
                     cwd=args.cwd, jobs=args.jobs, watch=args.watch) as session:
            print(json.dumps(dict(kind="base", object=str(session.base), slots=session.slots,
                                  source=str(session.source),
                                  flags=str(session.flags))), flush=True)
            for request in sys.stdin:
                if request.strip() == "quit":
                    break
                if request.strip() != "build":
                    print(json.dumps(dict(kind="error", error="expected build or quit")), flush=True)
                    continue
                try:
                    change = session.update()
                    print(json.dumps(dict(kind="methods", compiled=change.compiled, cached=change.cached,
                                          objects={o.slot: dict(path=str(o.path), sha256=o.sha256)
                                                   for o in change.objects})), flush=True)
                except (Fallback, ValueError, OSError, subprocess.TimeoutExpired) as exc:
                    print(json.dumps(dict(kind="full-build-required", reason=str(exc))), flush=True)
    except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
        print(json.dumps(dict(kind="full-build-required", reason=str(exc))), flush=True)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
