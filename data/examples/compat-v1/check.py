#!/usr/bin/env python3
"""Run inside dbus-run-session. Uses temporary state and an unmodified v1 plugin.

The frozen fixtures were released when the desktop was called Fagran: they keep the org.fagran names,
[Fagran Plugin] manifests and FAGRAN_* variables, and the plugin directories under fagran/. Stillo must keep
running them unchanged."""
import ast
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ID = "org.fagran.compat-fixture"
API = "org.stillo.Plugins1"
HERE = Path(__file__).resolve().parent


def rpc(method, *args, check=True):
    return subprocess.run(["gdbus", "call", "--session", "-d", "org.stillo.Plugins",
                           "-o", "/org/stillo/Plugins", "-m", f"{API}.{method}", *args],
                          check=check, capture_output=True, text=True, timeout=3)


def plugins():
    text = rpc("List").stdout.replace("true", "True").replace("false", "False")
    return {entry[0]: entry for entry in ast.literal_eval(text)[0]}


def await_condition(check):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.03)
    raise AssertionError(f"Timed out waiting for {check}")


def diagnostics():
    text = rpc("Diagnostics").stdout
    return ast.literal_eval(text)[0]


def problem(subject_part, words):
    return any(subject_part in subject and words in message for subject, _, message in diagnostics())


def check_frozen():
    """Fixtures stand in for plugins built against the released v1 contract. They must not change."""
    import hashlib
    for line in (HERE / "FROZEN").read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        digest, name = line.split(maxsplit=1)
        actual = hashlib.sha256((HERE / name).read_bytes()).hexdigest()
        assert actual == digest, f"Frozen fixture {name} changed; restore it or add a new fixture instead"


def check_fixture(directory, log, ident, files, executable=None):
    for name in files:
        shutil.copy2(HERE / name, directory)
    if executable:
        shutil.copy2(executable, directory)
    rpc("Reload")
    await_condition(lambda: ident in plugins())
    before = len(log.read_text().splitlines()) if log.exists() else 0
    rpc("SetEnabled", ident, "true")
    await_condition(lambda: log.exists() and len(log.read_text().splitlines()) > before and plugins()[ident][3:] == (True, True))
    pid, identity, version, argv = json.loads(log.read_text().splitlines()[before])
    assert (identity, version, argv) == (ident, "1", ["literal argument", "$HOME"]), (identity, version, argv)
    rpc("SetEnabled", ident, "false")
    await_condition(lambda: not Path(f"/proc/{pid}").exists())


def plugin_call(name, path, method, *args):
    done = subprocess.run(["gdbus", "call", "--session", "-d", name, "-o", path, "-m", method, *args],
                          capture_output=True, text=True, timeout=5)
    if done.returncode:
        raise AssertionError(f"{method} on {name} failed: {done.stderr.strip()}")
    return done.stdout


def check_capabilities(directory):
    try:
        subprocess.run([sys.executable, "-c", "from gi.repository import Gio"], check=True, capture_output=True)
    except subprocess.CalledProcessError:
        print("Skipping the capability example: PyGObject is not installed")
        return
    example = "org.stillo.example-keep-awake"
    for name in (f"{example}.plugin", "keep-awake.py"):
        shutil.copy2(HERE.parent / name, directory)
    rpc("Reload")
    await_condition(lambda: example in plugins())
    rpc("SetEnabled", example, "true")
    for capability in ("search", "quick-settings", "shortcuts"):
        await_condition(lambda: example in rpc("Providers", capability).stdout)
    subprocess.run(["gdbus", "wait", "--session", "--timeout=5", example], check=True)
    found = plugin_call(example, "/org/stillo/SearchProvider", "org.stillo.SearchProvider1.GetResults", "['awa']")
    assert "Keep the computer awake" in found, found
    assert "@a(ssss) []" in plugin_call(example, "/org/stillo/SearchProvider",
                                        "org.stillo.SearchProvider1.GetResults", "['zebra']")
    items = plugin_call(example, "/org/stillo/QuickSettings", "org.stillo.QuickSettings1.GetItems")
    assert "'keep-awake', 'Keep awake'" in items and "false" in items, items
    assert example not in rpc("Providers", "capability-from-the-future").stdout
    rpc("SetEnabled", example, "false")
    await_condition(lambda: example not in rpc("Providers", "search").stdout)


def check_describe(directory, root):
    """Additive v1 metadata: Icon=, [Setting <key>] groups and the environment the helper libraries use."""
    example = "org.fagran.describe-fixture"
    dump = root / "describe-env.json"
    (directory / "describe-fixture.py").write_text(
        "#!/usr/bin/env python3\nimport json, os, signal, time\n"
        "keys = ('FAGRAN_PLUGIN_ID', 'FAGRAN_PLUGIN_SETTINGS', 'STILLO_PLUGIN_ID', 'STILLO_PLUGIN_SETTINGS', 'PYTHONPATH', 'GJS_PATH')\n"
        f"json.dump({{k: os.environ.get(k) for k in keys}}, open({str(dump)!r}, 'w'))\n"
        "signal.signal(signal.SIGTERM, lambda *a: os._exit(0))\ntime.sleep(60)\n")
    (directory / "describe-fixture.py").chmod(0o755)
    (directory / f"{example}.plugin").write_text(
        "[Stillo Plugin]\nApiVersion=1\nId=org.fagran.describe-fixture\nName=Describe fixture\n"
        "Icon=starred-symbolic\nExec=./describe-fixture.py\nProvides=search;top-bar\n\n"
        "[Setting city]\nType=text\nName=City\nDefault=Graz\n\n"
        "[Setting units]\nType=choice\nName=Units\nChoices=metric:Metric;imperial\nDefault=metric\n\n"
        "[Setting minutes]\nType=number\nName=Minutes\nMin=1\nMax=9\nUnit=minutes\n\n"
        "[Setting broken]\nType=colour\nName=Wrong type\n")
    rpc("Reload")
    await_condition(lambda: example in plugins())
    info = rpc("Describe", example).stdout
    for expected in ("'icon': <'starred-symbolic'>", "'runtime': <'Python'>", "'top-bar'", "'key': <'city'>",
                     "'default': <'Graz'>", "('imperial', 'imperial')", "('metric', 'Metric')", "'max': <9.0>",
                     "'unit': <'minutes'>", f"{example}.ini"):
        assert expected in info, (expected, info)
    assert "'broken'" not in info, info
    assert problem(example, "Ignoring setting group [Setting broken]")
    rpc("SetEnabled", example, "true")
    await_condition(lambda: dump.exists() and dump.stat().st_size)
    env = json.loads(dump.read_text())
    assert env["STILLO_PLUGIN_SETTINGS"].endswith(f"stillo/plugins/{example}.ini"), env
    # Plugins written for Fagran read the same values under their old names.
    assert env["FAGRAN_PLUGIN_SETTINGS"] == env["STILLO_PLUGIN_SETTINGS"], env
    assert env["FAGRAN_PLUGIN_ID"] == env["STILLO_PLUGIN_ID"] == example, env
    assert env["PYTHONPATH"].split(":")[0].endswith("plugin-sdk") and env["GJS_PATH"] == env["PYTHONPATH"], env
    rpc("SetEnabled", example, "false")
    await_condition(lambda: plugins()[example][3:] == (False, False))


def main():
    check_frozen()
    host_exe = Path(sys.argv[1]).resolve()
    c_fixture = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None
    with tempfile.TemporaryDirectory(prefix="fagran-plugin-api-") as work:
        root = Path(work)
        directory = root / "data/fagran/plugins"
        directory.mkdir(parents=True)
        schema = root / "schemas"
        schema.mkdir()
        shutil.copy(sys.argv[2], schema)
        subprocess.run(["glib-compile-schemas", str(schema)], check=True)
        manifest = directory / f"{ID}.plugin"
        shutil.copy(HERE / manifest.name, manifest)
        shutil.copy2(HERE / "fixture.py", directory)
        # New plugins targeting an incompatible major are never executed.
        newer = directory / "org.fagran.future-fixture.plugin"
        future = manifest.read_text().replace(ID, "org.fagran.future-fixture").replace("ApiVersion=1", "ApiVersion=2")
        newer.write_text(future)
        log = root / "events.jsonl"
        env = dict(os.environ, XDG_DATA_HOME=str(root / "data"), XDG_DATA_DIRS=str(root / "system"),
                   GSETTINGS_SCHEMA_DIR=str(schema), GSETTINGS_BACKEND="memory", GIO_USE_VFS="local", FAGRAN_COMPAT_LOG=str(log))
        host = subprocess.Popen([host_exe], env=env)
        try:
            subprocess.run(["gdbus", "wait", "--session", "--timeout=5", "org.stillo.Plugins"], check=True)
            assert plugins()[ID][3:] == (False, False)
            assert "org.fagran.future-fixture" not in plugins()
            assert problem("org.fagran.future-fixture.plugin", "plugin API 2")
            assert rpc("SetEnabled", "org.fagran.future-fixture", "true", check=False).returncode
            rpc("SetEnabled", ID, "true")
            await_condition(lambda: log.exists() and log.stat().st_size and plugins()[ID][3:] == (True, True))
            pid, identity, version, argv = json.loads(log.read_text().splitlines()[0])
            assert (identity, version, argv) == (ID, "1", ["literal argument", "$HOME"])
            # Unknown additive metadata preserves both the v1 contract and the running process.
            with manifest.open("a", encoding="utf-8") as file:
                file.write("FutureOptionalMetadata=ignored\n[org.example.extra]\nValue=opaque\n")
            rpc("Reload")
            time.sleep(0.25)
            assert plugins()[ID][3:] == (True, True)
            assert len(log.read_text().splitlines()) == 1
            os.kill(pid, signal.SIGKILL)
            await_condition(lambda: plugins()[ID][3:] == (True, False))
            assert problem(ID, "signal 9")
            rpc("Retry", ID)
            await_condition(lambda: len(log.read_text().splitlines()) == 2 and plugins()[ID][3:] == (True, True))
            assert not problem(ID, "signal")
            retried, *_ = json.loads(log.read_text().splitlines()[1])
            os.kill(retried, signal.SIGKILL)
            await_condition(lambda: plugins()[ID][3:] == (True, False))
            rpc("SetEnabled", ID, "false")
            await_condition(lambda: plugins()[ID][3:] == (False, False))
            rpc("SetEnabled", ID, "true")
            await_condition(lambda: len(log.read_text().splitlines()) == 3)
            next_pid, *_ = json.loads(log.read_text().splitlines()[2])
            rpc("SetEnabled", ID, "false")
            await_condition(lambda: not Path(f"/proc/{next_pid}").exists())
            rpc("SetEnabled", ID, "false")
            # Diagnostics name the field to fix and keep valid plugins loading.
            (directory / "org.fagran.broken-fixture.plugin").write_text(
                "[Fagran Plugin]\nApiVersion=1\nId=org.fagran.broken-fixture\nName=Broken\n")
            (directory / "org.fagran.misnamed.plugin").write_text(
                "[Fagran Plugin]\nApiVersion=1\nId=org.fagran.other\nName=Misnamed\nExec=true\n")
            (directory / "org.fagran.absent-runtime.plugin").write_text(
                "[Fagran Plugin]\nApiVersion=1\nId=org.fagran.absent-runtime\nName=Absent\nExec=true\n"
                "TryExec=fagran-runtime-that-does-not-exist\n")
            # Optional capabilities from newer hosts are ignored by v1 hosts that lack them, and kept here.
            (directory / "org.fagran.capable.plugin").write_text(
                "[Fagran Plugin]\nApiVersion=1\nId=org.fagran.capable\nName=Capable\nExec=sleep 60\n"
                "Provides=search;quick-settings;shortcuts;capability-from-the-future\n"
                "[Shortcut say-hello]\nName=Say hello\nBinding=<Super><Shift>h\n[Shortcut bad id]\nName=Bad\n")
            rpc("Reload")
            await_condition(lambda: "org.fagran.capable" in plugins())
            assert problem("org.fagran.broken-fixture.plugin", "Exec is missing")
            assert problem("org.fagran.misnamed.plugin", "rename it to org.fagran.other.plugin")
            assert problem("org.fagran.capable", "[Shortcut bad id]")
            rpc("SetEnabled", "org.fagran.absent-runtime", "true")
            await_condition(lambda: problem("org.fagran.absent-runtime", "fagran-runtime-that-does-not-exist"))
            assert plugins()["org.fagran.absent-runtime"][3:] == (True, False)
            rpc("SetEnabled", "org.fagran.absent-runtime", "false")
            await_condition(lambda: not problem("org.fagran.absent-runtime", "not installed"))
            # A plugin that provides search, quick settings and shortcuts is found under its ID.
            check_capabilities(directory)
            check_describe(directory, root)
            # Frozen fixtures in the other supported languages.
            if c_fixture:
                check_fixture(directory, log, "org.fagran.compat-c", ["org.fagran.compat-c.plugin"], c_fixture)
            if shutil.which("gjs"):
                check_fixture(directory, log, "org.fagran.compat-js", ["org.fagran.compat-js.plugin", "fixture.js"])
            else:
                print("Skipping the JavaScript fixture: gjs is not installed")
            print("Unchanged v1 plugins (Python, C, JavaScript), additive keys, incompatible major, diagnostics, "
                  "crash isolation, retry and disable passed")
        finally:
            host.terminate()
            host.wait(timeout=3)


if __name__ == "__main__":
    main()
