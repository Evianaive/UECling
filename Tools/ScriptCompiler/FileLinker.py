"""Use the paired Worker's serial LLD service for typed DLL/PDB builds."""
import ctypes as ct
from ctypes import wintypes as w
import json
import mmap
import struct
import subprocess
import time
import uuid


# Keep the layout aligned with ClingInterpreterChannelWin.h. No pointers or
# handles cross the Python boundary. Only a response path is sent to LLD.
OFFSET = 64 * 1024
CAPACITY = 16 * 1024 * 1024
win = ct.WinDLL("kernel32", use_last_error=True)
win.CreateEventW.argtypes = [w.LPVOID, w.BOOL, w.BOOL, w.LPCWSTR]
win.CreateEventW.restype = w.HANDLE
win.SetEvent.argtypes = [w.HANDLE]
win.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
win.WaitForSingleObject.restype = w.DWORD
win.CloseHandle.argtypes = [w.HANDLE]


class FileLinker:
    def __init__(self):
        self.process = self.memory = None
        self.events = []

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        process, self.process = self.process, None
        if process and process.poll() is None:
            win.SetEvent(self.events[2])
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        for handle in self.events:
            win.CloseHandle(handle)
        self.events.clear()
        if self.memory is not None:
            self.memory.close()
            self.memory = None

    def prepare(self, build):
        identity = (build.directory, build.worker, build.snapshot(build.global_inputs))
        if self.process and self.process.poll() is None and identity == self.identity:
            return
        self.close()
        name = "Local\\UEClingInterpreter-" + uuid.uuid4().hex
        self.memory = mmap.mmap(-1, OFFSET + 2 * CAPACITY, tagname=name + ".data", access=mmap.ACCESS_WRITE)
        for event in ("request", "reply", "stop"):
            handle = win.CreateEventW(None, event == "stop", False, name + "." + event)
            if not handle:
                raise ct.WinError(ct.get_last_error())
            self.events.append(handle)
        struct.pack_into("<i", self.memory, 0, 1)
        self.sequence = 0
        self.identity = identity
        self.process = subprocess.Popen([build.worker, "--notebook-artifact-linker", name], cwd=build.directory,
                                        env=build.environment, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)

    def request(self, build, response):
        self.prepare(build)
        self.sequence += 1
        packet = json.dumps(dict(operation="link", measure_phases=True,
                                 arguments=["lld-link", "@" + str(response)])).encode("utf-8")
        if len(packet) > CAPACITY:
            raise ValueError("Oversized LLD request")
        self.memory[OFFSET:OFFSET + len(packet)] = packet
        struct.pack_into("<ii", self.memory, 4, len(packet), self.sequence)
        if not win.SetEvent(self.events[0]):
            raise ct.WinError(ct.get_last_error())
        deadline = time.monotonic() + 180
        while True:
            signal = win.WaitForSingleObject(self.events[1], 100)
            if signal == 0:
                break
            if self.process.poll() is not None:
                raise ValueError(f"LLD Worker exited with {self.process.returncode}")
            if signal != 258 or time.monotonic() > deadline:
                raise ValueError("Timed out waiting for the LLD Worker")
        length, sequence = struct.unpack_from("<ii", self.memory, 12)
        if not 0 < length <= CAPACITY or sequence != self.sequence:
            raise ValueError("Mismatched LLD response")
        return json.loads(self.memory[OFFSET + CAPACITY:OFFSET + CAPACITY + length])

    def link(self, build, response, log):
        try:
            reply = self.request(build, response)
            log.write_text(reply["diagnostics"], encoding="utf-8")
            if reply["ok"] is not True:
                raise ValueError(f"LLD rejected the candidate. See {log}")
            build.report(f"lld pid={self.process.pid} request={self.sequence} link_ms={reply['link_ms']:.3f}")
        except Exception:
            self.close()
            raise
