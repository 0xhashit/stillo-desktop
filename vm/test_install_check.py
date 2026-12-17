"""Offline checks for disposable Stillo Linux installer validation."""
import contextlib
import hashlib
import io
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

import install_check as check
import stillo_linux as lab


class InstallCheck(unittest.TestCase):
    def setUp(self):
        self.addCleanup(os.umask, os.umask(0o077))
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = root / "test.iso"
        self.iso.write_bytes(b"Stillo")
        Path(str(self.iso) + ".sha256").write_text(hashlib.sha256(b"Stillo").hexdigest())
        self.packages = Path(str(self.iso) + ".packages")
        self.base = "stillo 1\nstillo-desktop 1\nlinux-lts 2\n"
        self.packages.write_text(self.base + "stillo-gtk3 3\nstillo-gtk-layer-shell 3\n")
        (root / "OVMF_VARS.4m.fd").touch()
        self.enterContext(patch.multiple(lab, FIRMWARE=root, LAB=root / "existing", DISK=root / "existing.qcow2"))
        self.create = self.enterContext(patch.object(check.subprocess, "run"))
        self.qemu = self.enterContext(patch.object(check.subprocess, "Popen"))
        self.child = self.qemu.return_value.__enter__.return_value
        self.child.poll.return_value = None
        self.child.wait.return_value = 0
        self.agent = self.enterContext(patch.object(lab, "agent"))
        self.execute = self.enterContext(patch.object(lab, "execute", return_value=0))
        self.desktop = self.enterContext(patch.object(lab, "desktop"))
        self.monitor = Mock()
        self.running = Mock()

    def launch(self, *args):
        with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
            lab.main(["--check-install", "--iso", str(self.iso), *args],
                     self.monitor, self.running, Mock())

    def test_isolated_disk_and_cold_boot(self):
        lab.DISK.write_bytes(b"existing")
        self.launch()
        self.running.assert_not_called()
        self.assertFalse(lab.LAB.exists())
        self.assertEqual(lab.DISK.read_bytes(), b"existing")
        self.create.assert_called_once()
        disk = self.create.call_args.args[0][-2]
        self.assertNotEqual(disk, lab.DISK)
        self.assertFalse(disk.parent.exists())
        live, installed = [call.args[0] for call in self.qemu.call_args_list]
        for cmd in (live, installed):
            self.assertEqual(cmd[cmd.index("-nic") + 1], "none")
            self.assertNotIn("-daemonize", cmd)
            self.assertIn(f"file={disk},if=none,id=target,format=qcow2,discard=unmap", cmd)
            self.assertIn("virtio-blk-pci,drive=target,serial=stillo-install", cmd)
            self.assertNotIn(str(lab.DISK), " ".join(cmd))
            self.assertIn(f"file={disk.parent}/vars.fd,if=pflash,format=raw", cmd)
        self.assertIn(f"file={self.iso},format=raw,media=cdrom,readonly=on", live)
        self.assertNotIn("cdrom", " ".join(installed))
        self.assertEqual(self.monitor.call_count, 2)
        for call in self.monitor.call_args_list:
            self.assertEqual(call.kwargs["monitor"], disk.parent / "qmp.sock")
        self.agent.assert_called_once_with("guest-ping", channel=disk.parent / "agent.sock")
        for call in self.execute.call_args_list:
            self.assertEqual(call.kwargs["channel"], disk.parent / "agent.sock")

    def test_guest_failure_stops_only_private_child(self):
        self.execute.return_value = 1
        with self.assertRaisesRegex(RuntimeError, "installer"):
            self.launch()
        self.qemu.assert_called_once()
        self.child.kill.assert_called_once()
        self.monitor.assert_not_called()
        self.running.assert_not_called()

    def test_rejects_mixed_modes_before_boot(self):
        for option in ("--disk", "--install", "--status", "--stop", "--verify-gtk", "--exec"):
            with self.subTest(option=option), self.assertRaises(SystemExit):
                self.launch(option)
        self.create.assert_not_called()
        self.qemu.assert_not_called()

    def test_invalid_image_never_creates_disk(self):
        for bad in ("stillo-gtk3 3\nstillo-gtk-layer-shell 3\ngtk3 3\n",
                    "stillo-gtk3 3\n", "gtk3 1\n", "stillo 99\n", "invalid\n"):
            self.packages.write_text(self.base + bad)
            with self.assertRaises(RuntimeError):
                self.launch()
        self.packages.unlink()
        with self.assertRaisesRegex(RuntimeError, "requires"):
            self.launch()
        self.iso.write_bytes(b"corrupt")
        with self.assertRaisesRegex(RuntimeError, "Checksum"):
            self.launch()
        self.create.assert_not_called()

    def test_apt_packages(self):
        names = "stillo stillo-desktop stillo-wlroots stillo-updates stillo-drivers stillo-backup stillo-greeter stillo-installer"
        manifest = "".join(f"{name} 2~noble1\n" for name in names.split())
        self.packages.write_text(manifest)
        self.assertIn("stillo-backup 2~noble1", check.expected_packages(self.iso))
        self.launch()
        for bad in (manifest + "linux-lts 3\n", manifest.replace("drivers 2", "drivers 1"), manifest.split("stillo-backup")[0]):
            self.packages.write_text(bad)
            with self.assertRaises(RuntimeError):
                check.expected_packages(self.iso)

    def test_rollback_requires_apt_image(self):
        with self.assertRaisesRegex(RuntimeError, "requires an APT image"):
            check.run(self.iso, self.monitor, restore=True)
        self.create.assert_not_called()

    def test_stock_packages(self):
        self.packages.write_text(self.base + "gtk3 3\ngtk-layer-shell 1\n")
        self.assertIn("gtk-layer-shell 1", check.expected_packages(self.iso))
