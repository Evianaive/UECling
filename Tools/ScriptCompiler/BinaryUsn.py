"""Optional validation of toolchain, PCM and native header digests on local NTFS."""
import ctypes as ct
from ctypes import wintypes as w
import hashlib
import json
import msvcrt
import os
import struct


kernel = ct.WinDLL("kernel32", use_last_error=True)
create = kernel.CreateFileW
create.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, w.LPVOID, w.DWORD, w.DWORD, w.HANDLE]
create.restype = w.HANDLE
kernel.CloseHandle.argtypes = [w.HANDLE]
kernel.GetFileInformationByHandle.argtypes = [w.HANDLE, w.LPVOID]
kernel.GetFinalPathNameByHandleW.argtypes = [w.HANDLE, w.LPWSTR, w.DWORD, w.DWORD]
kernel.GetVolumeInformationByHandleW.argtypes = [
    w.HANDLE, w.LPWSTR, w.DWORD, w.LPDWORD, w.LPDWORD, w.LPDWORD, w.LPWSTR, w.DWORD]
kernel.DeviceIoControl.argtypes = [
    w.HANDLE, w.DWORD, w.LPVOID, w.DWORD, w.LPVOID, w.DWORD, w.LPDWORD, w.LPVOID]
READ_FILE_USN = 0x900EB
QUERY_JOURNAL = 0x900F4


def open_read(path, share):
    handle = create(str(path), 0x80000000, share, None, 3, 0, None)
    if handle == w.HANDLE(-1).value:
        raise ct.WinError(ct.get_last_error())
    return handle


def control(handle, code):
    output = ct.create_string_buffer(4096)
    count = w.DWORD()
    if not kernel.DeviceIoControl(handle, code, None, 0, output, len(output), ct.byref(count), None):
        raise ct.WinError(ct.get_last_error())
    return output.raw[:count.value]


def volume_journal(handle):
    fs = ct.create_unicode_buffer(32)
    if not kernel.GetVolumeInformationByHandleW(handle, None, 0, None, None, None, fs, len(fs)) or fs.value != "NTFS":
        raise OSError("NTFS required")
    path = ct.create_unicode_buffer(32768)
    length = kernel.GetFinalPathNameByHandleW(handle, path, len(path), 1)  # VOLUME_NAME_GUID
    if not 0 < length < len(path) or not path.value.startswith("\\\\?\\Volume{"):
        raise OSError("Cannot identify local volume")
    volume = path.value.split("\\", 4)[3]
    device = open_read("\\\\?\\" + volume, 7)
    try:
        journal, _, end, lowest = struct.unpack_from("<Qqqq", control(device, QUERY_JOURNAL))
    finally:
        kernel.CloseHandle(device)
    return volume, journal, end, lowest


def stamp(handle, volumes, drive):
    # BY_HANDLE_FILE_INFORMATION uses 4-byte alignment, including FILETIME.
    info = ct.create_string_buffer(52)
    if not kernel.GetFileInformationByHandle(handle, info):
        raise ct.WinError(ct.get_last_error())
    _, _, _, modified, serial, high, low, _, id_high, id_low = struct.unpack_from("<IQQQIIIIII", info)
    # A header batch lives for a single build. A newer USN outside the
    # captured journal interval must take the full-content path.
    key = (drive, serial)
    if volumes is None:
        volume, journal, end, lowest = volume_journal(handle)
    else:
        if key not in volumes:
            # A disabled or inaccessible journal is common on project drives.
            # Remember only the lack of proof for this one header batch. Every
            # file still goes through the normal full-content fallback.
            try:
                volumes[key] = volume_journal(handle)
            except (OSError, struct.error):
                volumes[key] = None
                raise
        if volumes[key] is None:
            raise OSError("Volume journal unavailable for this batch")
        volume, journal, end, lowest = volumes[key]
    data = control(handle, READ_FILE_USN)
    size, version, _, file_id, _, usn = struct.unpack_from("<IHHQQq", data)
    if (version != 2 or not 60 <= size <= len(data) or file_id != (id_high << 32 | id_low)
            or not max(1, lowest) <= usn < end):
        raise OSError("No usable NTFS USN record")
    return [volume, journal, file_id, usn, high << 32 | low, (modified - 116444736000000000) * 100]


class BinaryUsnCache:
    def __init__(self, path, *, batch_volumes=False, session=None):
        self.path = path
        self.session = session
        self.volumes = {} if batch_volumes else None
        self.current = {}
        self.hits = 0
        self.fallbacks = 0
        try:
            previous = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            previous = {}
        self.previous = previous if isinstance(previous, dict) else {}

    def digest(self, path, fallback):
        # Deny concurrent writers and replacements while binding a digest to
        # the open file. Never request elevation or create a change journal.
        try:
            handle = open_read(path, 1)
            try:
                identity = stamp(handle, self.volumes, path.drive)
                key = str(path)
                row = self.previous.get(key)
                if (isinstance(row, list) and len(row) == 2 and row[0] == identity
                        and isinstance(row[1], str) and len(row[1]) == 64):
                    self.hits += 1
                    self.current[key] = row
                    return row[1]
                # Transfer ownership to the CRT only on cache misses.
                fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
                handle = None
                with os.fdopen(fd, "rb") as stream:
                    value = hashlib.file_digest(stream, "sha256").hexdigest()
                    if stamp(msvcrt.get_osfhandle(fd), self.volumes, path.drive) != identity:
                        raise OSError("Changing file")
                self.current[key] = [identity, value]
                return value
            finally:
                if handle is not None:
                    kernel.CloseHandle(handle)
        except (OSError, struct.error):
            self.fallbacks += 1
            if self.session is not None:
                return self.session.digest(path, fallback)
            return fallback(path)
