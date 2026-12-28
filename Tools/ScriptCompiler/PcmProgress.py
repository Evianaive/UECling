"""Observe a single writable Clang generation. Progress is never cache evidence."""
from contextlib import contextmanager
from pathlib import Path
import threading


@contextmanager
def observe_modules(arguments, key, inputs, publish, interval=0.75):
    """Report a known cold writer before Clang starts, not on a read-only hit.

    A script-specific implicit cache may also grow on a later edit. In that
    case wait for actual writer activity before notifying the user.
    """
    previous = {p for p in inputs if p.endswith(".pcm")}
    total = len(key.get("native_modules", ()))
    prefix = "-fmodules-cache-path="
    path = next((a[len(prefix):] for a in arguments if a.startswith(prefix)), None)
    if previous and not path:
        yield
        return

    last = (-1, "")
    stopped = threading.Event()

    def update(count, active=""):
        nonlocal last
        if count >= last[0] and (count, active) != last:
            last = (count, active)
            publish(count, total, active)

    def poll():
        # Only this generation is observed, never the entire module store.
        # Clang first creates a lock, then publishes each finished .pcm.
        try:
            files = list(Path(path).rglob("*.pcm*"))
        except OSError:
            return
        count = sum(p.suffix == ".pcm" and str(p) not in previous for p in files)
        # A dependency chain can hold several locks. They describe work in
        # progress, not a precise order or a guarantee of a valid module.
        locks = {p.name.removesuffix(".pcm.lock").split("-", 1)[0]
                 for p in files if p.name.endswith(".pcm.lock")}
        if count or locks:
            update(count, ", ".join(sorted(name for name in locks if name.isidentifier())[:3]))

    def watch():
        while not stopped.wait(interval):
            poll()

    if not previous:
        update(0)
    thread = None
    if path:
        try:
            thread = threading.Thread(target=watch, name="UECling.PcmProgress", daemon=True)
            thread.start()
        except RuntimeError:
            thread = None
    try:
        yield
    finally:
        if thread is not None:
            stopped.set()
            thread.join()
        # Avoid another directory walk on a warm implicit lookup. The owner
        # already checks the final set and can report a fast extension there.
        if path and (not previous or last[0] >= 0):
            poll()
