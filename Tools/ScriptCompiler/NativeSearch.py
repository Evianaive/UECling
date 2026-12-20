"""In-memory search cache for one serialized Editor service, Win64 NTFS only.

Only namespace results are cached. A hit says nothing about file contents:
the dependency scanner and the binary/header digest checks still run.
"""
from collections import defaultdict
from pathlib import Path
import stat
import struct

from HeaderJournal import volume_delta


class NativeSearch:
    def __init__(self):
        self.cursors = {}
        self.records = {}
        self.paths = {}

    def begin(self):
        # Retain only entries checked in the immediately preceding build.
        self.old, self.records = self.records, {}
        self.old_paths, self.paths = self.paths, {}
        self.deltas = {}
        self.info = {}
        self.owners = self.roots = self.scans = 0
        self.resolutions = 0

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
        # A project without a readable journal must not disable tracking of
        # the entire Engine on a different drive. Always combine *all* hits,
        # including fresh probes on untracked drives, before resolving a name.
        for drive in index.roots_by_drive:
            self.volume(drive)
        hits = {}
        for drive, roots in index.roots_by_drive.items():
            hits.update(self.candidates(index, spelling, drive, roots))
        return index.select_owner(spelling, hits)

    def candidates(self, index, spelling, drive, roots):
        key = index, spelling, drive
        hit = self.get(key)
        if hit is not None:
            self.owners += 1
            return hit
        result = index.owner_candidates(spelling, roots)
        if not self.volume(drive):
            return result
        try:
            parent = Path(spelling).parent
            guard = self.guard(root / parent for root in roots)
            # A dangling symlink could become a competing match when a
            # different directory changes. Do not retain such an answer.
            for root in roots:
                if self.directory_id(root / parent):
                    try:
                        info = (root / spelling).stat(follow_symlinks=False)
                    except FileNotFoundError:
                        continue
                    if info.st_reparse_tag:
                        return result
            self.records[key] = guard, result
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
