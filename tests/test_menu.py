#!/usr/bin/env python3
"""The project menu's keys, typed into a real terminal: insert mode, normal mode and Tab."""

import fcntl
import os
from pathlib import Path
import pty
import re
import select
import shutil
import struct
import subprocess
import tempfile
import termios
import time
import unittest


ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("MTXSAVE_BINARY", ROOT / "build/mtxsave"))
PROJECTS = ("api", "api-v2", "blog", "home")


class MenuTest(unittest.TestCase):
    def setUp(self):
        self.base = Path(tempfile.mkdtemp(prefix="mtxsave-"))
        self.addCleanup(self.clean)
        self.env = {
            **{key: value for key, value in os.environ.items()
               if not key.startswith("MTXSAVE_") and key not in ("TMUX", "TMUX_PANE")},
            "LC_ALL": "C.UTF-8",
            "MTXSAVE_CONFIG_HOME": str(self.base / "config"),
            "MTXSAVE_STATE_HOME": str(self.base / "state"),
            "SHELL": "/bin/sh",
            "TMUX_TMPDIR": str(self.base),
        }
        (self.base / "config").mkdir()
        (self.base / "root").mkdir()
        for project in PROJECTS:
            self.run_command(str(BINARY), "init", project, "--root", str(self.base / "root"))
            self.addCleanup(self.tmux, f"mtxsave-{project}", "kill-server", check=False)
        self.addCleanup(self.tmux, "outer", "kill-server", check=False)
        self.tmux("outer", "-f", "/dev/null", "new-session", "-d", "-s", "t", "-x", "100", "-y", "30",
                  "env -u TMUX -u TMUX_PANE /bin/sh")
        self.keys(f"'{BINARY}' open home", "Enter")
        self.wait_for(lambda: self.attached("home"))
        self.open_menu()

    def clean(self):
        for _ in range(50):  # A save in the background may still be writing.
            shutil.rmtree(self.base, ignore_errors=True)
            if not self.base.exists():
                return
            time.sleep(0.05)

    def run_command(self, *args, check=True):
        return subprocess.run(args, env=self.env, check=check, capture_output=True, text=True, timeout=20).stdout

    def tmux(self, socket, *args, check=True):
        return self.run_command("tmux", "-L", socket, *args, check=check)

    def keys(self, *keys):
        self.tmux("outer", "send-keys", "-t", "=t:", *keys)

    def screen(self):
        return self.tmux("outer", "capture-pane", "-p", "-t", "=t:")

    def attached(self, project):
        return bool(self.tmux(f"mtxsave-{project}", "list-clients", check=False).strip())

    def wait_for(self, condition):
        deadline = time.monotonic() + 10
        while not condition():
            if time.monotonic() > deadline:
                self.fail("Timed out. The screen shows:\n" + self.screen())
            time.sleep(0.05)

    def shows(self, *texts):
        def found():
            screen = self.screen()
            return all(text in screen for text in texts)
        self.wait_for(found)

    def open_menu(self):
        self.keys("C-b", "C-p")
        self.shows("Search projects", "Tab complete  Esc normal")

    def test_typing_searches_at_once_and_an_exact_name_wins(self):
        self.keys("api")
        self.shows("> api ", "2/3")
        self.keys("Enter")
        self.wait_for(lambda: self.attached("api"))

    def test_tab_completes_the_selected_name(self):
        self.keys("bl", "Tab")
        self.shows("> blog ", "1/3")
        self.keys("C-u", "api", "C-n", "Tab")
        self.shows("> api-v2 ", "1/3")
        self.keys("Tab", "Enter")
        self.wait_for(lambda: self.attached("api-v2"))

    def test_tab_keeps_the_selection_when_other_names_still_match(self):
        self.keys("api", "Tab")
        self.shows("> api ", "2/3")
        self.keys("Enter")
        self.wait_for(lambda: self.attached("api"))

    def test_tab_without_a_match_changes_nothing(self):
        self.keys("nosuch", "Tab")
        self.shows("> nosuch ", "No match")

    def test_preview_reuse_and_refresh(self):
        # Drive the popup directly so we can inspect each completed frame.
        self.keys("C-c")
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)

        def resize(columns):
            fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, columns, 0, 0))

        def frame(keys=b""):
            if keys:
                os.write(master, keys)
            output = b""
            while b"\x1b[?25h" not in output:
                self.assertTrue(select.select([master], [], [], 5)[0], output)
                output += os.read(master, 16384)
            return output

        def configure(project, window):
            path = self.base / "config" / "projects" / (project + ".conf")
            path.write_text(f"root = {self.base / 'root'}\n[window {window}]\npane =\n")

        configure("api", "initial")
        configure("api-v2", "second")
        resize(120)
        env = dict(self.env, TMUX="mtxsave-home,1,0")
        client = subprocess.Popen([BINARY, "menu", "--popup", "unused"], env=env,
                                  stdin=slave, stdout=slave, stderr=slave)
        os.close(slave)
        self.addCleanup(client.wait, timeout=5)
        self.addCleanup(client.terminate)
        self.assertIn(b"initial", frame())
        configure("api", "changed")
        self.assertNotIn(b"changed", frame(b"a"))  # Same item, within the refresh interval.
        self.assertIn(b"second", frame(b"\x0e"))  # Ctrl-N
        self.assertIn(b"changed", frame(b"\x10"))  # Ctrl-P
        configure("api", "resized")
        resize(100)
        self.assertIn(b"resized", frame(b"p"))
        configure("api", "updated")
        self.assertIn(b"updated", frame())  # Periodic refresh without another key.

    def test_escape_makes_keys_commands_and_i_types_again(self):
        self.keys("jq")
        self.shows("> jq ")
        self.keys("C-u", "Escape")
        self.shows("jk move  i insert  q quit")
        self.keys("i")
        self.shows("Tab complete  Esc normal")
        self.keys("blo")
        self.shows("> blo ", "1/3")
        self.keys("Escape")
        self.shows("> blo ", "jk move  i insert  q quit")
        self.keys("q")
        self.wait_for(lambda: "jk move" not in self.screen())
        self.assertTrue(self.attached("home"))

    def test_running_is_green_and_saved_is_blue(self):
        self.keys("C-c")
        self.run_command(str(BINARY), "open", "api", "--no-attach")
        self.run_command(str(BINARY), "open", "blog", "--no-attach")
        self.run_command(str(BINARY), "stop", "blog")

        def colored(*lines):
            def found():
                screen = self.tmux("outer", "capture-pane", "-e", "-p", "-t", "=t:")
                return all(re.search(line, screen) for line in lines)
            self.wait_for(found)
        self.open_menu()
        colored(r"api\b.*\x1b\[32m *running", r"blog\b.*\x1b\[94m *saved", r"api-v2\b.*\x1b\[2m *configured")
        self.run_command(str(BINARY), "open", "blog", "--no-attach")  # Changes while the menu is open.
        colored(r"blog\b.*\x1b\[32m *running")
        self.run_command(str(BINARY), "stop", "blog")
        colored(r"blog\b.*\x1b\[94m *saved")
        self.keys("C-c")
        self.wait_for(lambda: "projects" not in self.screen())
        self.keys(f"clear; '{BINARY}' list", "Enter")
        colored(r"api\s+\x1b\[32mrunning", r"blog\s+\x1b\[94msaved")
        self.assertIn("blog\tsaved\n", self.run_command(str(BINARY), "list"))

    def test_escape_twice_closes(self):
        self.keys("Escape", "Escape")
        self.wait_for(lambda: "projects" not in self.screen())
        self.assertTrue(self.attached("home"))


if __name__ == "__main__":
    if not shutil.which("tmux"):
        raise SystemExit("tmux is required")
    unittest.main()
