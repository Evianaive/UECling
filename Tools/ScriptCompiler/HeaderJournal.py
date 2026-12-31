"""Read a bounded NTFS journal interval before reusing native header digests."""
import ctypes as ct
from concurrent.futures import ThreadPoolExecutor
from ctypes import wintypes as w
import hashlib
import json
import os
import struct

from BinaryUsn import QUERY_JOURNAL, control, kernel, open_read

kernel.GetVolumeNameForVolumeMountPointW.argtypes = [w.LPCWSTR, w.LPWSTR, w.DWORD]
READ_JOURNAL = 0x900BB
# Create, delete, both rename records, hard-link and reparse-point changes.
NAMESPACE_CHANGE = 0x100 | 0x200 | 0x1000 | 0x2000 | 0x10000 | 0x100000
MAX_INTERVAL = 4 * 1024 * 1024
PAGE_BYTES = 64 * 1024


def read_page(handle, journal, start):
    # READ_USN_JOURNAL_DATA_V0. Read all reasons, including non-close records.
    request = struct.pack("<qIIQQQ", start, 0xFFFFFFFF, 0, 0, 0, journal)
    buffer = ct.create_string_buffer(PAGE_BYTES)
    written = w.DWORD()
    if not kernel.DeviceIoControl(handle, READ_JOURNAL, request, len(request), buffer,
                                  len(buffer), ct.byref(written), None):
        raise ct.WinError(ct.get_last_error())
    return buffer.raw[:written.value]


def changes(handle, journal, start, end):
    """Return dirty file and directory IDs. Reject partial or ambiguous reads."""
    files, directories = set(), set()
    if not 0 < start <= end or end - start > MAX_INTERVAL:
        raise ValueError("invalid or long interval")
    # A bound on page count also covers unexpectedly small positive advances.
    for _ in range(2 * MAX_INTERVAL // PAGE_BYTES):
        if start >= end:
            return files, directories
        page = read_page(handle, journal, start)
        following, = struct.unpack_from("<q", page)
        if following <= start or len(page) == 8:
            raise ValueError("journal did not advance with records")
        offset = 8
        last = start - 1
        while offset < len(page):
            length, version, _, ref, parent, usn, _, reason = struct.unpack_from("<IHHQQqqI", page, offset)
            if (version != 2 or length < 60 or length % 8 or offset + length > len(page)
                    or usn <= last or usn >= following):
                raise ValueError("invalid USN_RECORD_V2")
            # Never store names or process records beyond this build's boundary.
            if usn < end:
                files.add(ref)
                if reason & NAMESPACE_CHANGE:
                    directories.add(parent)
            last = usn
            offset += length
        start = following
    raise ValueError("journal page limit exceeded")


def volume_delta(drive, saved):
    mount = drive + "\\"
    name = ct.create_unicode_buffer(128)
    if len(drive) != 2 or not kernel.GetVolumeNameForVolumeMountPointW(mount, name, len(name)):
        raise OSError("local drive required")
    serial = os.stat(mount).st_dev
    volume = name.value.rstrip("\\")
    handle = open_read(volume, 7)
    try:
        journal, first, end, lowest = struct.unpack_from("<Qqqq", control(handle, QUERY_JOURNAL))
        cursor = [volume.split("\\")[-1], journal, serial, end]
        if (not isinstance(saved, list) or len(saved) != 4 or saved[:3] != cursor[:3]
                or type(saved[3]) is not int or saved[3] < max(first, lowest, 1)):
            return cursor, None
        try:
            delta = changes(handle, journal, saved[3], end)
        except (OSError, ValueError, struct.error):
            # A successful second-tier sweep can establish a new starting point.
            return cursor, None
        return cursor, delta
    finally:
        kernel.CloseHandle(handle)


class HeaderJournal:
    """Paired with the existing per-file cache under the build directory lock."""

    def __init__(self, cache, roots):
        self.cache = cache
        self.path = cache.path.with_name("header-journal-v1.json")
        self.cursors = {}
        self.deltas = {}
        self.parents = {}
        self.hits = 0
        self.guarded = set()
        try:
            saved = json.loads(self.path.read_text(encoding="utf-8"))
            if (not isinstance(saved, dict) or not isinstance(saved.get("volumes"), dict)
                    or not isinstance(saved.get("parents"), dict)
                    or saved.get("index") != self.fingerprint()):
                saved = {}
        except (OSError, ValueError):
            saved = {}
        self.previous_parents = saved.get("parents", {})
        self.drives = {root.drive for root in roots}
        for drive in self.drives:
            try:
                cursor, delta = volume_delta(drive, saved.get("volumes", {}).get(drive))
            except (OSError, ValueError, struct.error):
                continue
            self.cursors[drive] = cursor
            if delta is not None:
                self.deltas[drive] = delta

    def fingerprint(self):
        return hashlib.sha256(self.cache.path.read_bytes()).hexdigest()

    def observe(self, name, stat):
        # Reuse the directory enumeration's size and mtime. This never opens
        # the entry. Tags, symlinks and paths outside the inventory bypass it.
        row = self.cache.previous.get(name)
        if (isinstance(row, list) and len(row) == 2 and isinstance(row[0], list)
                and len(row[0]) == 6 and row[0][4:] == [stat.st_size, stat.st_mtime_ns]):
            self.guarded.add(name)

    def observe_many(self, names):
        """Fetch the same no-follow stats as the serial path, without parallel cache mutation."""
        if len(names) < 96:
            return

        def read(part):
            rows = []
            for name in part:
                try:
                    info = os.stat(name, follow_symlinks=False)
                except OSError:
                    # The normal per-file path retries and decides validity.
                    continue
                if not info.st_reparse_tag:
                    rows.append((name, info))
            return rows

        # Coarse chunks avoid one future per SDK header. No compiler or
        # subprocess runs until the four metadata readers have all exited.
        with ThreadPoolExecutor(max_workers=4) as pool:
            for rows in pool.map(read, (names[i::4] for i in range(4))):
                for name, info in rows:
                    self.observe(name, info)

    def reuse(self, path):
        """A directory swap can move 1000 files with one rename record."""
        drive = path.drive
        if drive not in self.cursors:
            return None
        parent = os.path.dirname(str(path))
        if parent not in self.parents:
            try:
                info = os.stat(parent)
                self.parents[parent] = [info.st_dev, info.st_ino]
            except OSError:
                return None
        device, directory = self.parents[parent]
        volume, journal, serial, _ = self.cursors[drive]
        key = str(path)
        if (drive not in self.deltas or not directory or device != serial
                or self.previous_parents.get(parent) != self.parents[parent] or key not in self.guarded):
            return None
        identity, value = self.cache.previous[key]
        files, directories = self.deltas[drive]
        if (identity[:2] != [volume, journal] or type(identity[2]) is not int
                or identity[2] in files or directory in files or directory in directories
                or not isinstance(value, str) or len(value) != 64):
            return None
        self.hits += 1
        self.cache.current[key] = self.cache.previous[key]
        return value

    def checkpoint(self):
        # If a process exits between the index and cursor writes, fingerprint
        # mismatch forces per-file validation next time. Never save a later USN.
        return dict(index=self.fingerprint(), volumes=self.cursors, parents=self.parents)
