"""Tests for mtxsave update. A stand-in for curl serves the releases, so nothing is downloaded."""
import hashlib
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import tarfile
import tempfile
import time
import unittest

SOURCE = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get("MTXSAVE_BINARY", SOURCE / "build/mtxsave"))
CURL = """#!/bin/bash
[ -e "$RELEASE/offline" ] && { echo "curl: (6) Could not resolve host" >&2; exit 6; }
out=()
while (($#)); do
    case $1 in
        -o) out+=("$2"); shift ;;
        -w) echo "https://github.com/riccardoori11/mtxsave/releases/tag/$(cat "$RELEASE/tag")"; exit ;;
        https://*/releases/download/"$(cat "$RELEASE/tag")"/*)
            [ -e "$RELEASE/slow" ] && { touch "$RELEASE/started"; sleep 20; }
            cp "$RELEASE/${1##*/}" "${out[0]}" || exit 22; out=("${out[@]:1}") ;;
    esac
    shift
done
"""


class Update(unittest.TestCase):
    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="mtxsave-"))
        self.addCleanup(self.clean)
        self.prefix = self.home / "local"
        self.release = self.home / "release"
        tools = self.home / "tools"
        for folder in (self.release, tools, self.home / "tmux"):
            folder.mkdir()
        (tools / "curl").write_text(CURL)
        (tools / "curl").chmod(0o755)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("TMUX", "MTXSAVE"))}
        self.env.update(HOME=str(self.home), TMUX_TMPDIR=str(self.home / "tmux"), HISTFILE="/dev/null", SHELL="/bin/sh",
                        MTXSAVE_CONFIG_HOME=str(self.home / "config"), MTXSAVE_STATE_HOME=str(self.home / "state"),
                        RELEASE=str(self.release), PATH=f"{tools}:{os.environ['PATH']}")
        self.install(self.prefix, BINARY.read_bytes())
        self.program = self.prefix / "bin/mtxsave"
        self.version = self.mtxsave("--version").stdout.split()[1]
        # The same program with another version number, which must be as long.
        self.newer = "9" + self.version[1:]
        self.publish(self.newer)

    def clean(self):
        for socket in (self.home / "tmux").glob("tmux-*/*"):
            subprocess.run(["tmux", "-S", socket, "kill-server"], capture_output=True)
        for _ in range(50):
            shutil.rmtree(self.home, ignore_errors=True)
            if not self.home.exists():
                break
            time.sleep(0.05)

    def install(self, prefix, program):
        (prefix / "bin").mkdir(parents=True)
        (prefix / "bin/mtxsave").write_bytes(program)
        (prefix / "bin/mtxsave").chmod(0o755)
        shutil.copytree(SOURCE / "third_party/tmux-resurrect", prefix / "share/mtxsave/tmux-resurrect")

    def publish(self, version):
        staged = self.home / "staged"
        shutil.rmtree(staged, ignore_errors=True)
        self.install(staged, BINARY.read_bytes().replace(self.version.encode() + b"\0", version.encode() + b"\0"))
        (staged / "share/new").mkdir()
        (staged / "share/new/file").write_text("new")
        archive = self.release / f"mtxsave-linux-{platform.machine()}.tar.gz"
        with tarfile.open(archive, "w:gz", compresslevel=1) as tar:
            tar.add(staged, ".")
        (self.release / "tag").write_text("v" + version)
        (self.release / "SHA256SUMS").write_text(f"{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.name}\n")

    def mtxsave(self, *args, program=None, **more):
        return subprocess.run([program or self.program, *args], env=self.env, capture_output=True, text=True, timeout=30,
                              stdin=subprocess.DEVNULL, **more)

    def tmux(self, project, *args):
        return subprocess.run(["tmux", "-L", "mtxsave-" + project, *args], env=self.env, capture_output=True, text=True).stdout

    def installed(self):
        return self.mtxsave("--version").stdout.split()[1]

    def assert_unchanged(self, before):
        self.assertEqual(self.files(), before)
        self.assertFalse((self.home / "state/update").exists())

    def files(self):
        return {str(p): (p.stat().st_mode, p.read_bytes()) for p in self.prefix.rglob("*") if p.is_file()}

    def test_updates_and_refreshes_running_projects(self):
        for name in ("one", "two", "stopped"):
            self.mtxsave("init", name, "--root", self.home, check=True)
        for name in ("two", "one"):
            self.mtxsave("open", name, "--no-attach", check=True)
            self.tmux(name, "unbind-key", "U")  # As if opened by a version without it.
        pids = [self.tmux(name, "list-panes", "-a", "-F", "#{pid} #{pane_pid}") for name in ("one", "two")]
        (self.prefix / "bin/other").write_text("mine")
        (self.prefix / "bin").chmod(0o750)
        self.env["MTXSAVE_PROJECT"] = "one"
        result = self.mtxsave("update")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"Updated mtxsave from {self.version} to {self.newer}.", result.stdout)
        self.assertIn("Refreshed 2 running projects.", result.stdout)
        self.assertEqual(self.installed(), self.newer)
        self.assertEqual(self.program.stat().st_mode & 0o777, 0o755)
        self.assertEqual((self.prefix / "share/new/file").read_text(), "new")
        self.assertEqual((self.prefix / "bin/other").read_text(), "mine")
        self.assertEqual((self.prefix / "bin").stat().st_mode & 0o777, 0o750)
        self.assertEqual([p for p in self.prefix.rglob("*mtxsave-update*")], [])
        self.assertFalse((self.home / "state/update").exists())
        for name in ("one", "two"):
            self.assertRegex(self.tmux(name, "list-keys", "-T", "prefix"), r" U +run-shell .* recover --client")
        self.assertEqual(pids, [self.tmux(name, "list-panes", "-a", "-F", "#{pid} #{pane_pid}") for name in ("one", "two")])
        self.assertEqual((self.home / "state/last-project").read_text(), "one\n")
        self.assertRegex(self.mtxsave("list").stdout, r"stopped\s+configured")

    def test_refreshes_when_already_newest(self):
        self.publish(self.version)
        before = self.files()
        self.mtxsave("init", "one", "--root", self.home, check=True)
        self.mtxsave("open", "one", "--no-attach", check=True)
        self.tmux("one", "unbind-key", "U")
        result = self.mtxsave("update")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("is the newest version", result.stdout)
        self.assertIn("Refreshed 1 running project.", result.stdout)
        self.assertRegex(self.tmux("one", "list-keys", "-T", "prefix"), r" U +run-shell")
        self.assert_unchanged(before)

    def test_never_installs_an_older_version(self):
        self.publish("0.0" + self.version[3:])
        before = self.files()
        self.assertIn("is the newest version", self.mtxsave("update").stdout)
        self.assert_unchanged(before)

    def test_failures_change_nothing(self):
        archive = self.release / f"mtxsave-linux-{platform.machine()}.tar.gz"
        good = archive.read_bytes()
        before = self.files()

        def fails(message):
            result = self.mtxsave("update")
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn(message, result.stderr)
            self.assertIn("Nothing was changed", result.stderr)
            self.assert_unchanged(before)

        archive.write_bytes(good[:-100])
        fails("The download is damaged")
        archive.unlink()
        fails("Cannot download")
        archive.write_bytes(good)
        (self.release / "tag").write_text("latest")
        fails("Cannot tell what the newest version is")
        (self.release / "tag").write_text("v8" + self.version[1:])
        fails("The download is not mtxsave 8")
        (self.release / "offline").touch()
        fails("Cannot check for a new version")

    def test_a_file_that_cannot_be_replaced(self):
        (self.prefix / "share/new").write_text("a file, where the update has a folder")
        before = self.files()
        result = self.mtxsave("update")
        self.assertEqual(result.returncode, 1)
        self.assertIn("Cannot install the update", result.stderr)
        self.assert_unchanged(before)

    def test_ctrl_c_while_downloading(self):
        before = self.files()
        (self.release / "slow").touch()
        process = subprocess.Popen([self.program, "update"], env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   text=True, start_new_session=True,
                                   preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL))
        for _ in range(200):
            if (self.release / "started").exists():
                break
            time.sleep(0.05)
        os.killpg(process.pid, signal.SIGINT)
        _, errors = process.communicate(timeout=10)
        self.assertNotEqual(process.returncode, 0)
        self.assertIn("cancelled", errors)
        self.assert_unchanged(before)

    def test_refuses_copies_that_were_not_installed(self):
        copy = self.home / "build/mtxsave"
        copy.parent.mkdir()
        shutil.copy(self.program, copy)
        result = self.mtxsave("update", program=copy)
        self.assertEqual(result.returncode, 1)
        self.assertIn("was not installed from a release", result.stderr)
        if os.geteuid() != 0:
            (self.prefix / "bin").chmod(0o555)
            result = self.mtxsave("update")
            (self.prefix / "bin").chmod(0o755)
            self.assertIn("You can't change files in", result.stderr)
        self.assertEqual(self.installed(), self.version)


if __name__ == "__main__":
    unittest.main()
