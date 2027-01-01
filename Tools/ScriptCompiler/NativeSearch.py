"""In-memory search cache for one serialized Editor service, Win64 NTFS only.

Directory hits alone say nothing about contents. The UHT header batch uses
independent cursors, identities of the files and checks of the bytes read.
"""
from collections import defaultdict
from functools import partial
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
        self.visible = {}
        self._uht = None
        self.live_directories = None

    def uht_headers(self):
        if self._uht is None:
            self._uht = UhtHeaders()
        return self._uht

    def fork_inventories(self, cache):
        """Start an independent reader at this request's journal checkpoint.

        Published directory records (guards, digests, regular file sets) are
        read-only. Do not share mutable cursors, owner searches or per-request
        shortcuts. The new reader must call begin() before using any record.
        """
        child = NativeSearch()
        child.cursors = self.cursors.copy()
        child.paths = {k: v for k, v in self.paths.items() if k[1] == cache}
        child.records = {(root, cache): self.records[root, cache] for root in child.paths.values()}
        return child

    def retain_owners(self, index, limit=32):
        # Alternating SBPs request different headers. Carry only recent
        # ownership proofs that survived this request's journal interval.
        for key in reversed(self.old):
            if key[0] is index and key not in self.records and self.get(key) is not None:
                limit -= 1
                if not limit:
                    break

    def begin(self):
        self.epoch += 1
        self.live_directories = None
        # Retain only entries checked in the last successful build. A copy
        # of the cursors must travel with the old inventories. Otherwise an
        # edit during a failed build can fall behind the next USN interval.
        self.old_cursors = self.cursors.copy()
        self.old, self.records = self.records, {}
        self.old_paths, self.paths = self.paths, {}
        self.old_uht = self._uht.checkpoint() if self._uht is not None else None
        self.deltas = {}
        self.info = {}
        self.owners = self.partial_owners = self.roots = self.scans = 0
        # Both maps are strictly per request. Never serialize these shortcuts
        # or carry them over a failed/retried action or a new USN interval.
        self.verified_paths = {}
        self.expansions = {}
        self.resolutions = self.expansion_hits = self.expansion_roots = 0

    def rollback(self):
        """Discard this request's partial inventories, including its cursors."""
        if self.live_directories:
            self.live_directories.close()
        self.cursors, self.records, self.paths = self.old_cursors, self.old, self.old_paths
        self.verified_paths.clear()
        self.visible.clear()
        self.expansions.clear()
        self._uht = self.old_uht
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

    def _guard_matches(self, roots, spelling):
        parent = Path(spelling).parent
        guard = self.guard(root / parent for root in roots)
        # A dangling symlink could become a competing match when a
        # different directory changes. Never cache such a volume.
        for root in roots:
            if self.directory_id(root / parent):
                try:
                    info = (root / spelling).stat(follow_symlinks=False)
                except FileNotFoundError:
                    continue
                if info.st_reparse_tag:
                    raise ValueError("Untracked public header")
        return guard

    def owner(self, index, spelling, *, reader=None):
        query = index.owner if reader is None else partial(index.owner, reader=reader)
        key = index, spelling
        hit = self.get(key)
        if hit is not None:
            checked = self.records[key][0]
            if checked.keys() == index.root_volumes.keys():
                self.owners += 1
                return hit.copy()
            self.partial_owners += 1
            return query(spelling, checked=checked, match=hit)

        # Capture every cursor before probing any root. A missing journal
        # on the project volume does not invalidate independent engine roots.
        for drive in index.root_volumes:
            self.volume(drive)
        result = query(spelling)
        guard = {}
        for drive, roots in index.root_volumes.items():
            if self.cursors[drive]:
                try:
                    guard.update(self._guard_matches(roots, spelling))
                except (OSError, ValueError):
                    pass
        if guard:
            # A negative result for the guarded roots matters just as much
            # as a positive one. Never retain the winner on an untracked drive.
            match = result.copy() if Path(result["header"]).drive in guard else {}
            self.records[key] = guard, match
        return result

    def library_candidates(self, folder, filename):
        """Cache the fallback search only. The caller always checks the normal
        location first and still reads the winning import library on each hit.
        """
        if not self.volume(folder.drive):
            return None
        key = ("import-libraries", str(folder), filename)
        hit = self.get(key)
        if hit is not None:
            return hit
        try:
            # Watch the parent for new module directories, and each child
            # for a newly competing .lib. One reparse point or unreadable
            # entry makes the entire enumeration ineligible for reuse.
            dirs = list(folder.iterdir())
            guard = self.guard([folder, *dirs])
            matches = []
            for directory in dirs:
                path = directory / filename
                try:
                    status = path.stat(follow_symlinks=False)
                except FileNotFoundError:
                    continue
                if status.st_reparse_tag:
                    return None
                if stat.S_ISREG(status.st_mode):
                    matches.append(path)
            result = sorted(matches)
            self.records[key] = guard, result
            return result
        except (OSError, ValueError):
            return None

    def guarded_prefix(self, roots):
        # Only inventories verified during this request count. A successful
        # journal replay carries the same guard object forward. A fresh scan,
        # a journal gap or rollback cannot inherit that identity by accident.
        # Enumeration skips the build cache itself, so the names below
        # any ancestor of it may not be complete.
        excluded = {parent for cache in {cache for _, cache in self.paths} for parent in cache.parents}
        verified = {name: self.records[root, cache][0] for (name, cache), root in self.paths.items()
                    if root not in excluded and root != cache and name == str(root)}
        prefix = []
        for root in roots:
            guard = verified.get(str(root))
            if guard is None:
                break
            prefix.append(guard)
        return prefix

    def resolved_directory(self, path, cache):
        # Only a canonical spelling which was itself enumerated can skip
        # GetFinalPathNameByHandle. Aliases and reparse points never qualify.
        key = (str(path), cache)
        root = self.verified_paths.get(key)
        if root is not None:
            self.resolutions += 1
            return root
        root = self.old_paths.get(key)
        if root is not None and self.get((root, cache)) is not None:
            self.verified_paths[key] = self.paths[key] = root
            self.resolutions += 1
            return root
        return None

    def inventory(self, root, cache):
        cursor = self.volume(root.drive)
        hit = self.get((root, cache))
        if hit is None and not cursor and self.live_directories:
            hit = self.live_directories.lookup((root, cache))
        if hit is not None:
            self.roots += 1
        else:
            self.scans += 1
        return hit

    def remember(self, root, cache, folders, digest, regular):
        if self.live_directories and not self.volume(root.drive):
            self.live_directories.remember((root, cache), digest, regular)
            return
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

    def checkpoint(self):
        # UHT has its own USN cursor. Retain only the last successful
        # per-volume groups with those cursors, never an in-flight delta.
        # Once installed, a group's guard and digest map are read-only.
        saved = UhtHeaders()
        saved.watch.cursors = self.watch.cursors.copy()
        saved.watch.records = self.watch.records.copy()
        return saved

    def reusable(self):
        self.watch.begin()
        # A group is a complete set for one volume. All other files
        # continue through ordinary hashing, including at final verification.
        good = {}
        for drive in self.watch.old:
            good.update(self.watch.get(drive) or {})
        return good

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

        def matches(items):
            return all(hashlib.sha256(Path(k).read_bytes()).hexdigest() == v for k, v in items.items())

        if len(expected) > 32768:
            return matches(expected)
        groups = defaultdict(dict)
        for name, value in expected.items():
            groups[Path(name).drive][name] = value

        # Preserve only groups with exactly the requested names and digests.
        # Never trust a partial match inside one group's journal interval.
        tracked = {}
        for drive, files in groups.items():
            if self.watch.get(drive) != files:
                self.watch.records.pop(drive, None)
                try:
                    guard = self.watch.guard({Path(k).parent for k in files})
                    volume = self.watch.cursors[drive][2]
                    for name, value in files.items():
                        if not self._read(Path(name), value, volume, guard[drive][0]):
                            self.watch.records.clear()
                            return False
                    self.watch.records[drive] = guard, files
                except (OSError, ValueError, struct.error):
                    if not matches(files):
                        self.watch.records.clear()
                        return False
                    continue
            tracked.update(files)
        # A file on one volume can change while we read another volume.
        if tracked and self.reusable() != tracked:
            self.watch.records.clear()
            return matches(expected)
        return True


def prove_headers(expected):
    # Same NTFS protocol as native UHT inputs, with private journal cursors.
    # During the initial read each file must exclude writers and agree with
    # both its actual file ID and the digest from the validated PCM action.
    proof = UhtHeaders()
    if proof.verify(expected) and proof.reusable() == expected:
        return proof
    return None
