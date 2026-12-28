"""The Editor publishes a job by renaming pending to request."""
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from TypedBuildService import _RequestWake, _read_request


class RequestWakeTests(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ, UECLING_REQUEST_WAKE="")
        env.start()
        self.addCleanup(env.stop)
        self.win = Mock()
        self.win.FindFirstChangeNotificationW.return_value = 2
        self.win.FindNextChangeNotification.return_value = True

    def test_rearm_only_for_a_signaled_directory(self):
        self.win.WaitForMultipleObjects.side_effect = [258, 1, 0]
        with _RequestWake(self.win, Path("private"), 7) as wake:
            self.win.FindFirstChangeNotificationW.assert_called_once_with("private", False, 1)
            wake.wait()
            self.win.FindNextChangeNotification.assert_not_called()
            wake.wait()
            wake.wait()
            self.win.FindNextChangeNotification.assert_called_once_with(2)
            count, handles, all_handles, timeout = self.win.WaitForMultipleObjects.call_args.args
            self.assertEqual((count, list(handles), all_handles, timeout), (2, [7, 2], False, 15))
        self.win.FindCloseChangeNotification.assert_called_once_with(2)

    @patch("TypedBuildService.time.sleep")
    def test_disabled_or_unavailable_uses_polling(self, sleep):
        with patch.dict(os.environ, UECLING_REQUEST_WAKE="poll"):
            with _RequestWake(self.win, Path("unused"), 7) as wake:
                wake.wait()
            self.win.FindFirstChangeNotificationW.assert_not_called()
        self.win.FindFirstChangeNotificationW.return_value = wintypes.HANDLE(-1).value
        with _RequestWake(self.win, Path("unsupported"), 7) as wake:
            wake.wait()
        self.win.WaitForMultipleObjects.assert_not_called()
        self.win.FindCloseChangeNotification.assert_not_called()
        self.assertEqual(sleep.call_count, 2)

    @patch("TypedBuildService.time.sleep")
    def test_failed_wait_or_rearm_downgrades_and_releases_once(self, sleep):
        for code in (0xffffffff, 1):
            self.win.reset_mock()
            self.win.WaitForMultipleObjects.return_value = code
            self.win.FindNextChangeNotification.return_value = False
            with _RequestWake(self.win, Path("session"), 7) as wake:
                wake.wait()
                wake.wait()
            self.win.FindCloseChangeNotification.assert_called_once_with(2)
            self.win.WaitForMultipleObjects.assert_called_once()
        self.assertEqual(sleep.call_count, 2)

    @patch("TypedBuildService.time.sleep")
    def test_sharing_violation_during_rename_or_removal(self, sleep):
        request = Mock()
        busy = PermissionError()
        busy.winerror = 32
        job = "a" * 32
        request.read_text.side_effect = [busy, job, job]
        request.unlink.side_effect = [busy, None]
        self.assertEqual(_read_request(request), job)
        self.assertEqual(request.unlink.call_count, 2)
        self.assertEqual(sleep.call_count, 2)
        request.read_text.side_effect = busy
        with self.assertRaises(PermissionError):
            _read_request(request)
        self.assertEqual(request.unlink.call_count, 2)
        self.assertEqual(sleep.call_count, 9)

    @unittest.skipUnless(os.name == "nt", "Win32 notifications")
    def test_withdrawn_request_cannot_start_a_job(self):
        with tempfile.TemporaryDirectory() as tmp:
            request = Path(tmp) / "request"
            request.write_text("a" * 32, encoding="utf-8")
            read = Path.read_text

            def withdraw(path, **kwargs):
                content = read(path, **kwargs)
                path.rename(path.with_name("withdrawn"))
                return content

            with patch.object(Path, "read_text", withdraw):
                with self.assertRaises(FileNotFoundError):
                    _read_request(request)
            self.assertTrue(request.with_name("withdrawn").is_file())

    @unittest.skipUnless(os.name == "nt", "Win32 notifications")
    def test_pending_rename_before_wait_then_stop(self):
        win = ctypes.WinDLL("kernel32", use_last_error=True)
        win.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        win.OpenProcess.restype = wintypes.HANDLE
        owner = win.OpenProcess(0x00100000, False, os.getpid())
        self.assertTrue(owner)
        self.addCleanup(win.CloseHandle, wintypes.HANDLE(owner))
        win.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        with tempfile.TemporaryDirectory(prefix="请求 ") as temp:
            session = Path(temp)
            pending, request = session / "pending", session / "request"
            with _RequestWake(win, session, owner) as wake:
                if not wake.watch:
                    self.skipTest("filesystem does not provide change notifications")
                def consume_signal():
                    self.assertEqual(win.WaitForSingleObject(wake.watch, 2000), 0)
                    wake.wait()
                    self.assertTrue(wake.watch)
                pending.write_text("f" * 32, encoding="utf-8-sig")
                consume_signal()
                self.assertFalse(request.exists())
                pending.rename(request)
                consume_signal()
                self.assertEqual(_read_request(request), "f" * 32)
                consume_signal()
                self.assertFalse(request.exists())
                (session / "stop").touch()
                consume_signal()
