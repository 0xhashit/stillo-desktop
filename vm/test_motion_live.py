"""Offline checks for the diskless motion test. Does not connect to either VM."""
import base64
from contextlib import contextmanager, redirect_stdout
import io
import json
from pathlib import Path
import runpy
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import motion_live as live


CHECK = runpy.run_path(str(Path(__file__).with_name("check-motion")))


class MotionLive(unittest.TestCase):
    def test_guest_scripts_compile(self):
        for source in (CHECK["WINDOW"], CHECK["SESSION_ENV"] + live.CHECK_SEAT,
                       CHECK["SESSION_ENV"] + live.PREFERENCE):
            compile(source, "<guest>", "exec")

    def test_no_disk_boot_or_install(self):
        with tempfile.TemporaryDirectory() as state, patch.object(live.lab, "LAB", Path(state)):
            boot = Path(state) / "boot.json"
            for mode in ("installer", "installed"):
                boot.write_text(json.dumps({"mode": mode}))
                with self.assertRaises(RuntimeError), live.diskless():
                    self.fail("Boot mode should have been rejected")
            boot.write_text(json.dumps({"mode": "live"}))
            with live.diskless() as lab:
                self.assertEqual(lab.LAB, Path(state))

    def test_guest_runs_unprivileged_and_reaps_once(self):
        replies = [{"pid": 42}, {"exited": False},
                   {"exited": True, "exitcode": 0, "out-data": base64.b64encode(b"wayland\n")}]
        with patch.object(live.lab, "agent", side_effect=replies) as agent:
            process = live.LiveProcess("print('wayland')")
            self.assertIsNone(process.poll())
            self.assertEqual(process.wait(), "wayland")
            self.assertEqual(process.poll(), 0)
            self.assertEqual(agent.call_count, 3)
            args = agent.call_args_list[0].kwargs
            self.assertEqual(args["path"], "/usr/bin/runuser")
            self.assertEqual(args["arg"][:4], ["-u", "live", "--", "/usr/bin/python3"])

    def test_window_reaped_when_action_fails(self):
        lease, window, cleanup = Mock(), Mock(), Mock()
        lease.wait.return_value = "/run/user/1000/stillo-motion-example"
        with patch.object(live, "LiveProcess", side_effect=[lease, window, cleanup]) as spawn:
            with self.assertRaisesRegex(RuntimeError, "test failure"):
                with live.test_window(CHECK["SESSION_ENV"], CHECK["WINDOW"]) as app:
                    self.assertIs(app, window)
                    raise RuntimeError("test failure")
            self.assertEqual(spawn.call_args_list[-1].args[1], lease.wait.return_value)
            cleanup.wait.assert_called_once()
            window.wait.assert_called_once()

    def test_restore_preferences_if_qmp_fails(self):
        try:
            import PIL.Image
        except ImportError:
            self.skipTest("The motion test requires Pillow")

        @contextmanager
        def window(*args):
            yield Mock(poll=lambda: None)

        with tempfile.TemporaryDirectory() as state:
            lab = SimpleNamespace(MONITOR=Path(state) / 'qmp.sock', LAB=Path(state))
            qmp = Mock(side_effect=RuntimeError("capture failed"))
            for original in ("default", "true", "false"):
                with self.subTest(original=original), \
                     patch.object(live, "LiveProcess") as process, \
                     patch.object(live, "preference", return_value=original) as preference, \
                     patch.object(live, "test_window", window), \
                     patch.object(runpy, "run_path", return_value={"qmp": qmp}), \
                     redirect_stdout(io.StringIO()):
                    process.return_value.wait.return_value = "wayland"
                    with self.assertRaisesRegex(RuntimeError, "capture failed"):
                        CHECK["run"](lab)
                    self.assertEqual(qmp.call_args.kwargs["monitor"], lab.MONITOR)
                    self.assertNotIn("device", qmp.call_args.args[1])
                    self.assertEqual(preference.call_args_list[1].args[1], "true")
                    self.assertEqual(preference.call_args_list[2].args[1], original)
                    self.assertEqual(list(Path(state).iterdir()), [])


if __name__ == "__main__":
    unittest.main()
