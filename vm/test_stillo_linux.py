"""Offline checks for ./vm/start stillo. No VM, disk, or KVM device required."""
import contextlib
import hashlib
import io
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

import stillo_linux as lab


class LinuxLab(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        state = root / ".vm/stillo-linux"
        self.enterContext(patch.multiple(lab, ROOT=root, LAB=state, DISK=state / "stillo.qcow2",
                                        MONITOR=state / "qmp.sock", AGENT=state / "agent.sock",
                                        SPICE=state / "display.sock", FIRMWARE=root))
        (root / "OVMF_VARS.4m.fd").touch()
        self.iso = root / "iso/out/stillo-2026.12.15-x86_64.iso"
        self.iso.parent.mkdir(parents=True)
        self.iso.write_bytes(b"live")
        self.package = root / "candidate.pkg.tar.zst"
        self.package.touch()
        self.run_command = self.enterContext(patch.object(lab.subprocess, "run"))
        self.desktop = self.enterContext(patch.object(lab, "desktop"))
        self.execute = self.enterContext(patch.object(lab, "execute", return_value=0))
        self.running = Mock(return_value=False)
        self.addCleanup(os.umask, os.umask(0o077))

    def launch(self, *args):
        with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
            lab.main(list(args), Mock(), self.running, Mock())
        self.running.assert_called_with(monitor=lab.MONITOR)

    def qemu(self):
        cmd = self.run_command.call_args.args[0]
        self.assertEqual(cmd[0], "qemu-system-x86_64")
        return " ".join(cmd)

    def test_select_latest_and_verify_before_boot(self):
        (self.iso.parent / "stillo-2026.12.13-x86_64.iso").touch()
        sidecar = Path(str(self.iso) + ".sha256")
        sidecar.write_text(hashlib.sha256(b"live").hexdigest() + "  " + self.iso.name)
        self.assertEqual(lab.live_image(None), self.iso)
        self.iso.write_bytes(b"corrupt")
        with self.assertRaisesRegex(RuntimeError, "Checksum"):
            self.launch("--headless")
        self.run_command.assert_not_called()

    def test_live_is_diskless_even_after_install(self):
        lab.LAB.mkdir(parents=True)
        lab.DISK.touch()
        self.launch("--headless")
        self.assertNotIn(".qcow2", self.qemu())
        self.assertIn(f"{self.iso},format=raw,media=cdrom,readonly=on", self.qemu())
        self.assertNotIn("hostfwd", self.qemu())
        self.desktop.assert_called_once()
        self.execute.assert_not_called()

    def test_only_verification_prefers_lab_image_and_explicit_iso_wins(self):
        test_image = self.iso.parent / "gtk-lab/stillo-2026.12.17-x86_64.iso"
        Path(str(self.iso) + ".sha256").write_text(hashlib.sha256(self.iso.read_bytes()).hexdigest())
        self.assertEqual(lab.live_image(None, verify_gtk=True), self.iso)
        test_image.parent.mkdir()
        test_image.touch()
        self.assertEqual(lab.live_image(None), self.iso)
        self.assertEqual(lab.live_image(self.iso, verify_gtk=True), self.iso)
        self.launch("--verify-gtk", "--headless")
        self.assertIn(str(test_image), self.qemu())
        self.assertNotIn(str(self.iso), self.qemu())

    def test_install_then_boot_disk(self):
        with self.assertRaisesRegex(RuntimeError, "No installed disk"):
            self.launch("--disk", "--headless")
        self.launch("--install", "--headless")
        self.assertIn(str(lab.DISK), self.qemu())
        self.assertIn(str(self.iso), self.qemu())
        self.assertIn("installed.fd", self.qemu())
        lab.DISK.touch()
        self.launch("--disk", "--headless")
        self.assertIn(str(lab.DISK), self.qemu())
        self.assertNotIn("cdrom", self.qemu())
        self.assertNotIn("desktop.qcow2", self.qemu())

    def test_drive_path_does_not_inject_options(self):
        self.assertEqual(lab.drive("boot,read-only.iso", "readonly=on"),
                         ["-drive", "file=boot,,read-only.iso,readonly=on"])

    def test_matched_toolkit_and_desktop_are_read_only(self):
        layer = self.package.with_name("layer.pkg.tar.zst")
        desktop = self.package.with_name("desktop.pkg.tar.zst")
        layer.touch()
        desktop.touch()
        self.launch("--headless", "--gtk", str(self.package), "--layer-shell", str(layer),
                    "--desktop-package", str(desktop), "--x11")
        image = self.run_command.call_args_list[0].args[0]
        self.assertIn(f"desktop.pkg.tar.zst={desktop}", image)
        self.assertNotIn(".qcow2", self.qemu())
        self.assertEqual(self.qemu().count("media=cdrom,readonly=on"), 2)
        self.assertEqual(self.execute.call_args.args[0][-1], "x11")

    def test_only_apply_package_on_new_diskless_boot(self):
        for option in ("--disk", "--install", "--stop", "--status"):
            with self.subTest(option=option), self.assertRaises(SystemExit):
                self.launch("--gtk", str(self.package), option)
        self.running.return_value = True
        with self.assertRaises(SystemExit):
            self.launch("--headless", "--gtk", str(self.package))
        self.run_command.assert_not_called()
        self.execute.assert_not_called()
        self.running.return_value = False
        self.launch("--headless", "--gtk", str(self.package))
        self.assertNotIn(".qcow2", self.qemu())
        self.assertEqual(self.qemu().count("media=cdrom,readonly=on"), 2)
        self.assertEqual(self.desktop.call_count, 2)
        self.assertEqual([call.args[0][-2] for call in self.execute.call_args_list],
                         [lab.TEST_GTK, lab.VERIFY_GTK])

    def test_failed_install_fails_the_launcher(self):
        self.execute.return_value = 1
        with self.assertRaisesRegex(RuntimeError, "failed to install"):
            self.launch("--headless", "--gtk", str(self.package))
        self.execute.assert_called_once()

    def test_verify_built_in_gtk_without_installing(self):
        self.launch("--iso", str(self.iso), "--headless", "--verify-gtk", "--x11")
        self.assertNotIn(".qcow2", self.qemu())
        self.assertEqual(self.qemu().count("media=cdrom,readonly=on"), 1)
        self.assertEqual(self.run_command.call_count, 1)
        setup, verify = [call.args[0] for call in self.execute.call_args_list]
        self.assertEqual(setup[-2:], [lab.TEST_IMAGE, "x11"])
        self.assertIn("STILLO_GTK_1", lab.TEST_IMAGE)
        self.assertNotIn("pacman -U", lab.TEST_IMAGE)
        self.assertEqual(verify[-3:], [lab.VERIFY_GTK, "x11", "image"])
        self.desktop.assert_called_with(True)

    def test_image_verification_requires_a_fresh_diskless_boot(self):
        for options in (["--install"], ["--disk"], ["--status"], ["--gtk", str(self.package)]):
            with self.subTest(options=options), self.assertRaises(SystemExit):
                self.launch("--verify-gtk", *options)
        self.running.return_value = True
        with self.assertRaises(SystemExit):
            self.launch("--verify-gtk", "--headless")
        self.run_command.assert_not_called()
        self.execute.assert_not_called()

    def test_layer_shell_needs_a_diskless_package_test(self):
        layer = self.package.with_name("shim.pkg.tar.zst")
        layer.touch()
        with self.assertRaises(SystemExit):
            self.launch("--layer-shell", str(layer))
        self.run_command.assert_not_called()
        self.launch("--headless", "--gtk", str(self.package), "--layer-shell", str(layer))
        image = self.run_command.call_args_list[0].args[0]
        self.assertIn(f"layer.pkg.tar.zst={layer}", image)
        self.assertNotIn(".qcow2", self.qemu())

    def test_native_x11_is_limited_to_disposable_tests(self):
        with self.assertRaises(SystemExit):
            self.launch("--install", "--x11")
        with self.assertRaises(SystemExit):
            self.launch("--desktop-package", str(self.package))
        self.launch("--gtk", str(self.package), "--headless", "--x11")
        self.assertNotIn(".qcow2", self.qemu())
        self.desktop.assert_called_with(True)
        self.assertEqual(self.execute.call_args.args[0][-1], "x11")


if __name__ == "__main__":
    unittest.main()
