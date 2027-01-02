"""One native Editor surface per serial service. Never cache a script's imports.

A process-local namespace watch can replace directory enumeration when volume
USN access is unavailable. It does not prove file contents. The normal input
validation, target verification, and script-specific binding still run.
"""
from concurrent.futures import ThreadPoolExecutor
import copy
import ctypes as ct
from ctypes import wintypes as w
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import stat
import time

from BuildIncremental import canonical_json, digest, locked_cache
from NativeSearch import prove_headers


@lru_cache(maxsize=1)
def _kernel():
    lib = ct.WinDLL("kernel32", use_last_error=True)
    lib.GetDriveTypeW.argtypes = [w.LPCWSTR]
    lib.FindFirstChangeNotificationW.argtypes = [w.LPCWSTR, w.BOOL, w.DWORD]
    lib.FindFirstChangeNotificationW.restype = w.HANDLE
    lib.FindCloseChangeNotification.argtypes = [w.HANDLE]
    lib.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
    lib.WaitForSingleObject.restype = w.DWORD
    return lib


class _Names:
    """One-shot Windows notification, armed before the first enumeration.

    Any event, queue loss, path substitution or API failure discards the
    inventory. Never reset the old event and continue with stale results.
    """
    def __init__(self, root):
        if os.name != "nt" or not root.is_absolute():
            raise OSError("not a local Windows directory")
        self.root = root
        self.handle = None
        kernel = _kernel()
        start = kernel.FindFirstChangeNotificationW
        self.end = kernel.FindCloseChangeNotification
        self.wait = kernel.WaitForSingleObject
        if kernel.GetDriveTypeW(root.anchor) != 3:
            raise OSError("local fixed drive required")
        if root.resolve(strict=True) != root:
            raise OSError("indirect include directory")
        self.identity = self._identity()
        # FILE_NAME, DIR_NAME, ATTRIBUTES, CREATION, SECURITY. Size and
        # content are checked independently by Build.unchanged().
        handle = start(str(root), True, 1 | 2 | 4 | 64 | 256)
        if handle in (None, w.HANDLE(-1).value):
            raise ct.WinError(ct.get_last_error())
        self.handle = handle

    def _identity(self):
        s = self.root.lstat()
        if not s.st_ino or not stat.S_ISDIR(s.st_mode) or s.st_reparse_tag:
            raise OSError("indirect include directory")
        return s.st_dev, s.st_ino

    def valid(self):
        return (self.handle is not None and self.identity == self._identity()
                and self.wait(self.handle, 0) == 258)  # WAIT_TIMEOUT only

    def close(self):
        if self.handle is not None:
            self.end(self.handle)
            self.handle = None


class DirectoryCache:
    """Short lived, private fallback. No handles enter a persisted search snapshot."""
    def __init__(self, factory=_Names, limit=512):
        self.factory = factory
        self.limit = limit
        self.entries = {}

    def close(self):
        for watch, _ in self.entries.values():
            watch.close()
        self.entries.clear()

    def lookup(self, key):
        if key in self.entries:
            watch, result = self.entries[key]
            try:
                if result is not None and watch.valid():
                    return result
            except OSError:
                pass
            self.entries.pop(key)
            watch.close()
        if len(self.entries) < self.limit:
            try:
                self.entries[key] = self.factory(key[0]), None
            except OSError:
                pass
        return None

    def remember(self, key, digest, regular):
        # Only NativeSearch.remember can commit a complete inventory. Symlink
        # and reparse-point searches never reach it.
        if key in self.entries:
            watch, _ = self.entries[key]
            try:
                if watch.valid():
                    self.entries[key] = watch, (digest, regular)
                    return
            except OSError:
                pass
            self.entries.pop(key)
            watch.close()


class SurfaceCache:
    """Memoize the immutable Editor result, independent of the script request."""
    def __init__(self):
        self.directories = DirectoryCache()
        self.entry = None
        self.last_use = 0.
        self.executor = self.pending = self.proof = None
        self.headers = {}

    def _reset_headers(self):
        if self.pending:
            self.pending.cancel()
        self.pending = self.proof = None
        self.headers = {}

    def close(self):
        self.entry = None
        self._reset_headers()
        if self.executor:
            self.executor.shutdown(wait=True, cancel_futures=True)
            self.executor = None
        self.directories.close()

    def idle(self):
        if time.monotonic() - self.last_use > 120:
            self.close()

    def begin(self, build, plan, summary):
        self.last_use = time.monotonic()
        build.native_search.live_directories = self.directories
        build.surface_indexes = set()
        build.surface_proven = True
        # Capture before header resolution expands the node in place.
        return hashlib.sha256(canonical_json([plan, summary, build.use_header_sizes, build.pcm_target]).encode()).digest()

    def ready(self, key):
        if not self.entry or self.entry[0] != key:
            self._reset_headers()
            return False
        if self.pending and self.pending.done():
            try:
                self.proof = self.pending.result()
            except Exception:
                # Asynchronous proof is optional. The existing reader will
                # re-validate all headers even when probing the volume failed.
                self.proof = None
            self.pending = None
        return self.proof is not None

    def read(self, key, build):
        item, self.entry = self.entry, None
        if not item or item[0] != key:
            return None
        _, context, inventories, inputs, pointers, directory, binaries = item
        try:
            # Keep the producer's lock order (action cache, then native generation).
            with locked_cache(directory.parent, wait_seconds=180):
                if any(digest(path) != expected for path, expected in pointers.items()):
                    return None
                if any(build.inventory(root) != value for root, value in inventories.items()):
                    return None
                if set(directory.rglob("*.pcm")) != set(map(Path, context["pcm"])):
                    return None
                # A hit skips module-map generation, including the step that
                # identified import libraries as binary inputs. Restore only
                # that classification. unchanged() must still check every
                # digest through the USN reader or its normal byte fallback.
                build.binary_paths.update(binaries)
                if self.proof is not None:
                    # Pointer files, directory membership, PCM bytes, tools
                    # and input files outside the protected set still matter.
                    controls = {n: h for n, h in inputs.items() if n not in self.headers}
                    if not build.unchanged(controls) or self.proof.reusable() != self.headers:
                        return None
                    build.hashes.update(self.headers)
                    build.report(f"Editor native headers verified as a group={len(self.headers)}")
                elif not build.unchanged(inputs):
                    return None
        except (OSError, ValueError):
            return None
        self.entry = item
        return copy.deepcopy(context)

    def remember(self, key, build, context):
        self.entry = None
        self._reset_headers()
        if not build.surface_proven or len(build.surface_indexes) < 2:
            return
        # Only ordinary, fully evidenced reusable actions may seed the fast
        # path. No other native producer may silently advance the generation.
        try:
            pcms = set(map(Path, context["pcm"]))
            generation, = {path.parents[1] for path in pcms}
            pcm_index = generation.parent / "current.json"
            pins = {}
            for path in [*build.surface_indexes, pcm_index]:
                data = path.read_bytes()
                record = json.loads(data)
                if not record.get("lookup_proof"):
                    return
                if path == pcm_index and (record.get("generation") != generation.name or
                        {Path(p) for p in record["inputs"] if p.endswith(".pcm")} != pcms):
                    return
                for group in ("inputs", "outputs"):
                    if any(build.hashes.get(p) != value for p, value in record.get(group, {}).items()):
                        return
                pins[path] = hashlib.sha256(data).hexdigest()
            if pcms != set(generation.rglob("*.pcm")):
                return
            self.entry = (key, copy.deepcopy(context), dict(build.inventories),
                          dict(build.hashes), pins, generation, frozenset(build.binary_paths))
            if build.header_journal and build.header_journal.cursors:
                headers = {p: build.hashes[p] for p in build.header_cache.current
                           if p in build.hashes and Path(p).drive in build.header_journal.cursors}
                if 0 < len(headers) <= 32768:
                    if not self.executor:
                        self.executor = ThreadPoolExecutor(1, thread_name_prefix="editor-header-check")
                    self.headers = headers
                    self.pending = self.executor.submit(prove_headers, headers)
        except (KeyError, IndexError, OSError, ValueError, TypeError, AttributeError, RuntimeError):
            # Failure to run the optional worker must leave the ordinary
            # byte-verification path available, including during shutdown.
            self._reset_headers()
            return
