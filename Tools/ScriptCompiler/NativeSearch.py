"""In-memory search cache for one serialized Editor service, Win64 NTFS only.

Directory hits alone say nothing about contents. The UHT header batch uses
independent cursors, identities of the files and checks of the bytes read.
"""
from collections import defaultdict
import hashlib
import os
from pathlib import Path
import stat
import struct

from HeaderJournal import volume_delta


class NativeSearch:
    def __init__(self):
        self.epoch = 0
        self.cursors = {}
        self.records = {}
        self.paths = {}
        self._uht = None

    def uht_headers(self):
        if self._uht is None:
            self._uht = UhtHeaders()
        return self._uht

    def begin(self):
        self.epoch += 1
        # Retain only entries checked in the last successful build. A copy
        # of the cursors must travel with the old inventories. Otherwise an
        # edit during a failed build can fall behind the next USN interval.
        self.old_cursors = self.cursors.copy()
        self.old, self.records = self.records, {}
        self.old_paths, self.paths = self.paths, {}
        self.deltas = {}
        self.info = {}
        self.owners = self.roots = self.scans = 0
        self.resolutions = 0

    def rollback(self):
        """Discard this request's partial inventories, including its cursors."""
        self.cursors, self.records, self.paths = self.old_cursors, self.old, self.old_paths
        self._uht = None
        # A scanner may already have observed this failed build. Force a
        # gap so no temporary VFS state can leak into the next request.
        self.epoch += 1

    def volume(self, drive):
        if drive not in self.deltas:
            try:
                cursor, delta = volume_delta(drive, self.cursors.get(drive))
            except (OSError, ValueError, struct.error):
                cursor, delta = None, None
            self.cursors[drive] = cursor
            self.deltas[drive] = delta
        return self.cursors[drive]

    def directory_id(self, path):
        if path not in self.info:
            cursor = self.volume(path.drive)
            if not cursor:
                raise ValueError("No usable journal")
            try:
                info = path.stat(follow_symlinks=False)
            except FileNotFoundError:
                self.info[path] = None
            else:
                if (not stat.S_ISDIR(info.st_mode) or info.st_reparse_tag or info.st_dev != cursor[2]
                        or not 0 < info.st_ino <= 0xffffffffffffffff):
                    raise ValueError("Untracked directory")
                self.info[path] = info.st_ino
        return self.info[path]

    def guard(self, folders):
        # A directory can be renamed as a whole. Watch each ancestor's file
        # ID, and the namespace of the deepest existing directory per query.
        guard = defaultdict(lambda: (set(), set()))
        visited = set()
        for folder in folders:
            if not folder.is_absolute() or ".." in folder.parts:
                raise ValueError("Unsafe directory for caching")
            ancestors, children = guard[folder.drive]
            path = folder
            while not (identity := self.directory_id(path)):
                if path == path.parent:
                    raise ValueError("No existing ancestor")
                path = path.parent
            children.add(identity)
            while path not in visited:
                visited.add(path)
                identity = self.directory_id(path)
                if not identity:
                    raise ValueError("Directory moved")
                ancestors.add(identity)
                if path == path.parent:
                    break
                path = path.parent
        return guard

    def get(self, key):
        if key in self.records:
            return self.records[key][1]
        if key not in self.old:
            return None
        guard, result = self.old[key]
        for drive, (ancestors, children) in guard.items():
            if not self.volume(drive) or self.deltas[drive] is None:
                return None
            files, directories = self.deltas[drive]
            if not ancestors.isdisjoint(files) or not children.isdisjoint(directories):
                return None
        self.records[key] = guard, result
        return result

    def owner(self, index, spelling):
        key = index, spelling
        hit = self.get(key)
        if hit is not None:
            self.owners += 1
            return hit.copy()
        # Start the journal interval before checking *any* candidate. This
        # includes absent files, since a second match must cause ambiguity.
        for drive in {path.drive for path in index.roots}:
            self.volume(drive)
        result = index.owner(spelling)
        try:
            parent = Path(spelling).parent
            guard = self.guard(root / parent for root in index.roots)
            # A dangling symlink could become a competing match when a
            # different directory changes. Do not retain such an answer.
            for root in index.roots:
                if self.directory_id(root / parent):
                    try:
                        info = (root / spelling).stat(follow_symlinks=False)
                    except FileNotFoundError:
                        continue
                    if info.st_reparse_tag:
                        return result
            self.records[key] = guard, result.copy()
        except (OSError, ValueError):
            pass
        return result

    def resolved_directory(self, path, cache):
        # Only a canonical spelling which was itself enumerated can skip
        # GetFinalPathNameByHandle. Aliases and reparse points never qualify.
        key = (str(path), cache)
        root = self.old_paths.get(key)
        if root is not None and self.get((root, cache)) is not None:
            self.paths[key] = root
            self.resolutions += 1
            return root
        return None

    def inventory(self, root, cache):
        self.volume(root.drive)
        hit = self.get((root, cache))
        if hit is not None:
            self.roots += 1
        else:
            self.scans += 1
        return hit

    def remember(self, root, cache, folders, digest, regular):
        try:
            self.records[root, cache] = self.guard(folders), (digest, regular)
            self.paths[str(root), cache] = root
        except (OSError, ValueError):
            pass


class UhtHeaders:
    """At most one set of verified *native* UHT headers for one serial service.

    Separate journal cursors allow rechecking after UHT and after linking
    without advancing the scanner's or the directory inventory's cursors.
    """
    def __init__(self):
        self.watch = NativeSearch()

    def reusable(self):
        self.watch.begin()
        return self.watch.get("headers") or {}

    @staticmethod
    def _read(path, expected, volume, tracked):
        from BinaryUsn import kernel, open_read
        import msvcrt

        # A writer still open on the first observation may coalesce more
        # writes into one USN. Bind the hash and ID while writers are denied.
        handle = open_read(path, 1)
        try:
            fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
        except OSError:
            kernel.CloseHandle(handle)
            raise
        with os.fdopen(fd, "rb") as stream:
            entry = path.stat(follow_symlinks=False)
            info = os.fstat(fd)
            if (entry.st_reparse_tag or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                    or info.st_dev != volume or not 0 < info.st_ino <= 0xffffffffffffffff
                    or not os.path.samestat(entry, info)):
                raise ValueError("Untracked native UHT header")
            tracked.add(info.st_ino)
            return hashlib.file_digest(stream, "sha256").hexdigest() == expected

    def verify(self, expected):
        if self.reusable() == expected:
            return True
        self.watch.records.clear()
        if len(expected) <= 32768:
            try:
                paths = [(Path(k), v) for k, v in expected.items()]
                guard = self.watch.guard({p.parent for p, _ in paths})
                for p, value in paths:
                    if not self._read(p, value, self.watch.cursors[p.drive][2], guard[p.drive][0]):
                        return False
                self.watch.records["headers"] = guard, expected.copy()
                # Also check changes during this multi-file read.
                if self.reusable() == expected:
                    return True
            except (OSError, ValueError, struct.error):
                self.watch.records.clear()
        return all(hashlib.sha256(Path(k).read_bytes()).hexdigest() == v for k, v in expected.items())
