"""Bounded digest reuse within one Editor service on NTFS without readable USN.

Only compiler binaries and private PCMs are eligible. A read-handle oplock
provides a break notification; file identity is checked on every lookup. A
miss still uses the exact same SHA-256 and nothing is persisted across runs.
"""
from collections import OrderedDict
import ctypes as ct
from ctypes import wintypes as w
import hashlib
import os
import msvcrt
import struct
import threading
import time

from BinaryUsn import create, kernel, open_read


class _Overlapped(ct.Structure):
    _fields_ = [("Internal", ct.c_size_t), ("InternalHigh", ct.c_size_t),
                ("Offset", w.DWORD), ("OffsetHigh", w.DWORD), ("hEvent", w.HANDLE)]


kernel.CreateEventW.argtypes = [w.LPVOID, w.BOOL, w.BOOL, w.LPCWSTR]
kernel.CreateEventW.restype = w.HANDLE
kernel.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
kernel.WaitForSingleObject.restype = w.DWORD
kernel.CancelIoEx.argtypes = [w.HANDLE, w.LPVOID]
kernel.GetFileInformationByHandleEx.argtypes = [w.HANDLE, w.DWORD, w.LPVOID, w.DWORD]
kernel.GetFileSizeEx.argtypes = [w.HANDLE, ct.POINTER(ct.c_longlong)]
FSCTL_REQUEST_OPLOCK = 0x90240
ERROR_IO_PENDING = 997
WAIT_TIMEOUT = 258
FILE_READ_ATTRIBUTES = 0x80
FILE_FLAG_OVERLAPPED = 0x40000000
READ_HANDLE = 0x1 | 0x2


def _identity(handle):
    # FILE_ID_INFO gives a 64-bit volume serial and a 128-bit file ID.
    fid, basic, size = ct.create_string_buffer(24), ct.create_string_buffer(40), ct.c_longlong()
    if (not kernel.GetFileInformationByHandleEx(handle, 18, fid, len(fid))
            or not kernel.GetFileInformationByHandleEx(handle, 0, basic, len(basic))
            or not kernel.GetFileSizeEx(handle, ct.byref(size))):
        raise ct.WinError(ct.get_last_error())
    # Ignore last access. Timestamps alone are never an authorization to reuse.
    _, _, modified, changed, flags = struct.unpack_from("<qqqqI", basic)
    if flags & (0x10 | 0x400) or size.value < 0:
        raise OSError("Expected a regular file")
    return fid.raw, size.value, modified, changed


class _ReadHandle:
    def __init__(self, path, identity):
        self.identity = identity
        self.value = None
        self._mutex = threading.Lock()
        self._io = _Overlapped()
        self._request = ct.create_string_buffer(struct.pack("<HHII", 1, 12, READ_HANDLE, 1))
        self._response = ct.create_string_buffer(24)
        # Fully shared, metadata-only. The separate synchronous handle used
        # to read the bytes is held only for the duration of digest().
        self._file = create(str(path), FILE_READ_ATTRIBUTES, 7, None, 3, FILE_FLAG_OVERLAPPED, None)
        if self._file == w.HANDLE(-1).value:
            raise ct.WinError(ct.get_last_error())
        pending = False
        try:
            fs, final = ct.create_unicode_buffer(32), ct.create_unicode_buffer(128)
            if (not kernel.GetVolumeInformationByHandleW(self._file, None, 0, None, None, None, fs, len(fs))
                    or fs.value != "NTFS"):
                raise OSError("NTFS required")
            length = kernel.GetFinalPathNameByHandleW(self._file, final, len(final), 1)
            if length >= len(final):
                final = ct.create_unicode_buffer(length + 1)
                length = kernel.GetFinalPathNameByHandleW(self._file, final, len(final), 1)
            if not 0 < length < len(final) or not final.value.startswith("\\\\?\\Volume{") or _identity(self._file) != identity:
                raise OSError("Not the same local file")
            self._io.hEvent = kernel.CreateEventW(None, True, False, None)
            if not self._io.hEvent:
                raise ct.WinError(ct.get_last_error())
            ok = kernel.DeviceIoControl(self._file, FSCTL_REQUEST_OPLOCK, self._request, 12,
                                        self._response, len(self._response), None, ct.byref(self._io))
            pending = not ok and ct.get_last_error() == ERROR_IO_PENDING
            if not pending:
                raise OSError("Read-handle notification unavailable")
            self._thread = threading.Thread(target=self._on_break, name="UECling binary read", daemon=True)
            self._thread.start()
        except BaseException:
            kernel.CloseHandle(self._file)
            if pending:
                kernel.WaitForSingleObject(self._io.hEvent, 0xffffffff)
            if self._io.hEvent:
                kernel.CloseHandle(self._io.hEvent)
            raise

    def _on_break(self):
        # Do not wait for another compile to acknowledge a conflicting open.
        # Closing the RH handle lets an updater replace, rename or delete the
        # file. The service retains the event until this callback has exited.
        kernel.WaitForSingleObject(self._io.hEvent, 0xffffffff)
        with self._mutex:
            self._close_file()

    def _close_file(self):
        if self._file is not None:
            kernel.CloseHandle(self._file)
            self._file = None

    def valid(self):
        return self._file is not None and kernel.WaitForSingleObject(self._io.hEvent, 0) == WAIT_TIMEOUT

    def close(self):
        with self._mutex:
            if self._file is not None and not kernel.CancelIoEx(self._file, ct.byref(self._io)):
                # Cancellation can race a break. Drop the handle, and keep
                # the OVERLAPPED storage alive until the waiter has exited.
                self._close_file()
        self._thread.join()
        kernel.CloseHandle(self._io.hEvent)


class BinaryReadSession:
    """Owned by one serial build service. Never cache editor/user sources."""
    def __init__(self, limit=24, minimum=4 * 1024 * 1024):
        self.limit = limit
        self.minimum = minimum
        self.active = OrderedDict()
        self.hits = self.misses = self.bytes_reused = 0
        self.last_use = 0.

    def __enter__(self):
        return self

    def __exit__(self, *unused):
        self.close()

    def close(self):
        while self.active:
            self.active.popitem()[1].close()

    def idle(self):
        if self.active and time.monotonic() - self.last_use >= 120:
            self.close()

    def digest(self, path, fallback):
        if path.suffix.lower() != ".pcm" and path.name.lower() not in (
                "ueclingscriptcompiler.exe", "ueclingfilecompilecloneworker.exe", "ueclingmethodcompiler.exe",
                "clangcppinterop.dll"):
            return fallback(path)
        self.last_use = time.monotonic()
        key = str(path)
        try:
            return self._read(path, key)
        except (OSError, RuntimeError, struct.error):
            # A missing file, writable mapping, unsupported filesystem or
            # exhausted handle budget never justifies using an old digest.
            if key in self.active:
                self.active.pop(key).close()
            return fallback(path)

    def _read(self, path, key):
        handle = open_read(path, 1)
        try:
            identity = _identity(handle)
            old = self.active.get(key)
            if old is not None:
                if old.identity == identity and old.valid():
                    self.active.move_to_end(key)
                    self.hits += 1
                    self.bytes_reused += identity[1]
                    return old.value
                self.active.pop(key).close()
            if identity[1] < self.minimum or self.limit < 1:
                raise OSError("Outside cache limits")
            while len(self.active) >= self.limit:
                self.active.popitem(last=False)[1].close()
            watch = _ReadHandle(path, identity)
            try:
                self.misses += 1
                fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
                handle = None
                with os.fdopen(fd, "rb") as stream:
                    value = hashlib.file_digest(stream, "sha256").hexdigest()
                    if _identity(msvcrt.get_osfhandle(fd)) != identity or not watch.valid():
                        raise OSError("Input changed while hashing")
                watch.value = value
                self.active[key] = watch
                return value
            finally:
                if key not in self.active:
                    watch.close()
        finally:
            if handle is not None:
                kernel.CloseHandle(handle)
