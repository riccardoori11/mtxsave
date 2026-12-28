"""Tests that a project whose tmux server is suspended doesn't hold up commands."""
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import unittest

SOURCE = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get("MTXSAVE_BINARY", SOURCE / "build/mtxsave"))


class Suspended(unittest.TestCase):
    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="mtxsave-"))
        self.addCleanup(shutil.rmtree, self.home, ignore_errors=True)
        (self.home / "tmux").mkdir()
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("TMUX", "MTXSAVE"))}
        self.env.update(HOME=str(self.home), TMUX_TMPDIR=str(self.home / "tmux"), SHELL="/bin/sh",
                        MTXSAVE_CONFIG_HOME=str(self.home / "config"), MTXSAVE_STATE_HOME=str(self.home / "state"))
        for name in ("awake", "other", "asleep"):
            self.mtxsave("init", name, "--root", str(self.home))
            self.mtxsave("open", name, "--no-attach")
            self.addCleanup(self.tmux, name, "kill-server")
        self.server = int(self.tmux("asleep", "display-message", "-p", "#{pid}"))
        self.socket = self.tmux("asleep", "display-message", "-p", "#{socket_path}").strip()
        os.kill(self.server, signal.SIGSTOP)
        self.addCleanup(self.wake)

    def wake(self):
        try:
            os.kill(self.server, signal.SIGCONT)
        except ProcessLookupError:
            pass

    def tmux(self, name, *args):
        return subprocess.run(["tmux", "-L", f"mtxsave-{name}", *args], env=self.env, capture_output=True, text=True, timeout=20).stdout

    def mtxsave(self, *args, fails=False):
        result = subprocess.run([BINARY, *args], env=self.env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode != 0, fails, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def quickly(self, *args, fails=False, limit=1.5):
        start = time.monotonic()
        output = self.mtxsave(*args, fails=fails)
        # Waiting for the suspended one would take at least 2 seconds.
        self.assertLess(time.monotonic() - start, limit, args)
        return output

    def test_other_projects(self):
        self.assertIn("asleep\tnot responding", self.quickly("list"))
        self.quickly("open", "awake", "--no-attach")
        self.quickly("save", "awake")
        self.quickly("stop", "other")
        self.quickly("rename", "other", "another")
        self.assertIn("Saved awake", self.quickly("save", "--all", fails=True))

    def test_the_suspended_one(self):
        for command in (("open", "asleep", "--no-attach"), ("save", "asleep"), ("stop", "asleep"), ("kill", "asleep"), ("delete", "asleep"),
                        ("rename", "asleep", "new"), ("recover", "main", "--project", "asleep")):
            self.assertIn("isn't responding", self.quickly(*command, fails=True))
        self.wake()
        self.assertIn("Stopped asleep", self.mtxsave("stop", "asleep"))

    def test_too_many_connections_waiting(self):
        for _ in range(5000):
            with socket.socket(socket.AF_UNIX) as client:
                client.setblocking(False)
                try:
                    client.connect(self.socket)
                except BlockingIOError:
                    break
        else:
            self.skipTest("this system lets more connections wait")
        # It can't be asked which process it is, so this takes a while, but not forever.
        self.assertIn("asleep\tnot responding", self.quickly("list", limit=5))
        self.quickly("open", "awake", "--no-attach", limit=5)
        self.assertIn("isn't responding", self.quickly("stop", "asleep", fails=True, limit=5))


if __name__ == "__main__":
    unittest.main()
