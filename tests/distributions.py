"""Distribution fixtures only. No package transactions, root access or host overrides."""
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
DETECT = ROOT / "data/platform/stillo-platform"
detect = runpy.run_path(str(DETECT))["detect"]


def profile(name, parents="", **fields):
    # Both sets of package tools and metadata can coexist.
    return detect(dict(ID=name, ID_LIKE=parents, **fields), lambda path: not path.startswith("/sys/"))


class Platform(unittest.TestCase):
    def test_native(self):
        for name, parents, backend, drivers in [
                ("ubuntu", "debian", "apt", "ubuntu"), ("debian", "", "apt", "debian"),
                ("linuxmint", "ubuntu debian", "apt", "ubuntu"), ("manjaro", "arch", "pacman", "mhwd"),
                ("stillo", "arch", "pacman", "stillo"), ("stillo", "ubuntu debian", "apt", "ubuntu"),
                ("endeavouros", "arch", "pacman", "stillo"), ("arch", "", "pacman", "stillo")]:
            p = profile(name, parents)
            self.assertEqual((p["packages"], p["drivers"]), (backend, drivers), name)
        p = profile("linuxmint", "ubuntu debian", VERSION_CODENAME="wilma", UBUNTU_CODENAME="noble")
        self.assertEqual(p["codename"], "noble")

    def test_unknown(self):
        for name, parents in [("unknown", "arch debian"), ("fedora", ""), ("x", "notarch")]:
            self.assertEqual(profile(name, parents)["packages"], "unknown")
        self.assertEqual(detect({"ID": "ubuntu"}, lambda p: p != "/usr/bin/apt-get")["packages"], "unknown")

    def test_secure_boot(self):
        secure_boot = runpy.run_path(str(DETECT))["secure_boot"]
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            guid = "-8be4df61-93ca-11d2-aa0d-00e098032b8c"
            self.assertIsNone(secure_boot(root))
            (root / ("BootOrder" + guid)).touch()
            self.assertIs(secure_boot(root), False)
            for raw, expected in [(b"", None), (b"\0", False), (b"\1", True), (b"\2", None)]:
                (root / ("SecureBoot" + guid)).write_bytes(bytes(4) + raw)
                self.assertIs(secure_boot(root), expected)

    def test_policy(self):
        with tempfile.TemporaryDirectory() as td:
            helper = Path(td) / "apt-updates"
            helper.write_bytes((ROOT / "data/updates/apt-updates").read_bytes())
            (helper.parent / "stillo-platform").write_bytes(DETECT.read_bytes())
            functions = runpy.run_path(str(helper))
            policy = functions["policy"]
            self.assertIn("origin=Ubuntu,archive=noble-security", policy("security", "ubuntu", "noble"))
            self.assertNotIn("noble-updates", policy("security", "ubuntu", "noble"))
            self.assertIn("origin=Debian,codename=trixie-security", policy("security", "debian", "trixie"))
            self.assertIn("origin=Stillo,archive=resolute", policy("all", "ubuntu", "resolute"))
            self.assertRaises(ValueError, policy, "security", "ubuntu", "trixie")
            self.assertRaises(ValueError, policy, "bad", "ubuntu", "noble")

    @unittest.skipUnless((ROOT / "data/backup").exists(), "separate Backup source")
    def test_apt_hook(self):
        changes = runpy.run_path(str(ROOT / "data/backup/stillo-apt-snapshot"))["changes"]
        stream = ["VERSION 3", "APT::test=x", "", "mesa 1 amd64 none < 2 amd64 none /tmp/foo.deb",
                  "mesa 2 amd64 none = 2 amd64 none **CONFIGURE**", "foo 1 amd64 none > - - none **REMOVE**"]
        self.assertEqual(changes(iter(stream)), ("update", ["mesa", "foo"]))
        self.assertEqual(changes(iter(["VERSION 2", "", "foo 1 > - **REMOVE**"])), ("remove", ["foo"]))

    @unittest.skipUnless((ROOT / "data/drivers").exists(), "separate Drivers source")
    def test_driver_mapping(self):
        with tempfile.TemporaryDirectory() as td:
            script = Path(td) / "drivers"
            script.write_text((ROOT / "data/drivers/stillo-drivers.in").read_text().replace("@LIBEXEC@", td))
            (script.parent / "stillo-platform").write_bytes(DETECT.read_bytes())
            funcs = runpy.run_path(str(script))
            result = funcs["ubuntu_choices"]("== /sys/devices/pci0000:00/0000:00:01.0/0000:01:00.0 ==\n"
                "driver   : nvidia-driver-580 - distro non-free recommended\ndriver : xserver-builtin - distro free\n")
            self.assertEqual(result, {"0000:01:00.0": [("nvidia-driver-580", True, True)]})
            with patch.dict(funcs["install_packages"].__globals__, APT=True, DRY=True):
                with patch("subprocess.call") as called:
                    self.assertFalse(funcs["install_packages"](["--bad"]))
                    self.assertTrue(funcs["install_packages"](["linux-firmware"]))
                    called.assert_not_called()

    def test_installer(self):
        helper = runpy.run_path(str(ROOT / "src/installer/stillo-install-apt"))
        app = {"add": "epiphany libreoffice-fresh", "extra": "htop", "remove": "parole"}
        self.assertEqual(helper["packages"](app), (["epiphany-browser", "libreoffice", "htop"], ["parole"]))
        for bad in ["-t", "abc-", "x/y", "x:amd64", "pkg;cmd", "pkg+"]:
            self.assertRaises(ValueError, helper["packages"], dict(app, extra=bad))
        self.assertRaises(ValueError, helper["packages"], dict(app, remove="stillo"))
        self.assertRaises(ValueError, helper["validate"], {}, dict(live=False))


if __name__ == "__main__":
    unittest.main()
