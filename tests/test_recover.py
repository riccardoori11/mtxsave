"""Integration tests with real tmux servers, private sockets and temporary projects."""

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
BINARY = Path(os.environ.get("MTXSAVE_BINARY", ROOT / "build/mtxsave")).resolve()


class RecoveryTest(unittest.TestCase):
    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="mtxsave-", dir="/tmp"))
        self.addCleanup(self.remove_home)
        self.env = dict(PATH=os.environ["PATH"], HOME=str(self.home), TMUX_TMPDIR=str(self.home),
                        TERM="xterm-256color", SHELL="/bin/bash", LANG="C.UTF-8",
                        HISTFILE="/dev/null")  # A closing shell would write to the folder being removed.
        if not (BINARY.parent.parent / "third_party/tmux-resurrect").is_dir() and not (
                BINARY.parent.parent / "share/mtxsave/tmux-resurrect").is_dir():
            self.env["MTXSAVE_RESURRECT_DIR"] = str(ROOT / "third_party/tmux-resurrect")
        self.tmux_cmd = ["tmux", "-L", "mtxsave-demo"]
        self.addCleanup(subprocess.run, self.tmux_cmd + ["kill-server"], env=self.env,
                        capture_output=True, timeout=5)
        self.mtx("init", "demo")
        self.config = self.home / ".config/mtxsave"
        self.state = self.home / ".local/state/mtxsave/projects/demo"
        self.last = self.state / "resurrect/last"

    def remove_home(self):
        # Shells and saves that were still running may write there for a moment.
        for _ in range(50):
            shutil.rmtree(self.home, ignore_errors=True)
            if not self.home.exists():
                return
            time.sleep(0.05)
        self.fail(f"Cannot remove {self.home}")

    def command(self, *args, error=False):
        result = subprocess.run(args, cwd=self.home, env=self.env, text=True, capture_output=True, timeout=12)
        self.assertEqual(result.returncode, 1 if error else 0, (args, result.stdout, result.stderr))
        return (result.stderr if error else result.stdout).rstrip("\n")

    def mtx(self, *args, **kwargs):
        return self.command(BINARY, *args, **kwargs)

    def tmux(self, *args):
        return self.command(*self.tmux_cmd, *args)

    def start(self, options="", bindings=""):
        config = self.config / "projects/demo.conf"
        config.write_text(options + "\n" + config.read_text())
        (self.config / "tmux.conf").write_text(bindings + "\n")
        self.mtx("open", "demo", "--no-attach")

    def panes(self, window):
        return self.tmux("list-panes", "-t", "demo:=" + window, "-F",
                         "#{pane_active} #{pane_title} #{pane_current_path} #{pane_current_command} "
                         "#{pane_left},#{pane_top},#{pane_width},#{pane_height} #{window_zoomed_flag}")

    def unchanged_panes(self):
        return self.tmux("list-panes", "-a", "-F",
                         "#{window_id} #{window_name} #{window_active} #{pane_id} #{pane_pid} #{window_layout}")

    def wait_for(self, condition):
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if condition():
                return
            time.sleep(0.03)
        self.fail("Timed out waiting for tmux. Panes:\n" + self.unchanged_panes())

    def test_latest_match_preserves_running_work(self):
        self.start("resurrect_processes = sleep\non_stop = touch stopped",
                   "set -g base-index 1\nsetw -g pane-base-index 1")
        directory = self.home / "nested #1" / "a b's;"
        directory.mkdir(parents=True)
        self.tmux("split-window", "-h", "-t", "demo:code", "-c", str(directory).replace("#", "##")[:-1] + r"\;")
        self.tmux("split-window", "-v", "-t", "demo:code")
        self.tmux("select-pane", "-t", "demo:code.2", "-T", "saved title")
        self.tmux("select-pane", "-t", "demo:code.2")
        self.tmux("resize-pane", "-Z", "-t", "demo:code.2")
        self.tmux("select-window", "-t", "demo:tools")
        for pane in ["demo:code.2", "demo:tools"]:
            self.tmux("send-keys", "-t", pane, "sleep 600", "Enter")
        self.wait_for(lambda: "sleep" in self.panes("code") and "sleep" in self.panes("tools"))
        original = self.panes("code")
        self.mtx("save")
        self.assertIn("code (3 panes)", self.mtx("history"))
        self.tmux("kill-window", "-t", "demo:code")
        self.mtx("save")
        history = self.mtx("history")
        self.assertIn("* 2 ", history)
        before = self.unchanged_panes()
        pid = self.tmux("display-message", "-p", "#{pid}")
        shell = self.tmux("display-message", "-p", "-t", "demo:tools", "#{pane_pid}")
        process = Path("/proc", shell, "stat")
        foreground = process.read_text().rsplit(")", 1)[1].split()[5]
        self.assertIn("from save 1", self.mtx("recover", "code"))
        self.wait_for(lambda: "sleep" in self.panes("code"))
        self.assertEqual(original, self.panes("code"))
        self.assertIn(before, self.unchanged_panes())
        self.assertEqual(pid, self.tmux("display-message", "-p", "#{pid}"))
        self.assertEqual(foreground, process.read_text().rsplit(")", 1)[1].split()[5])
        self.assertEqual(history, self.mtx("history"))
        self.assertFalse((self.home / "stopped").exists())

    def test_save_many_linked_windows(self):
        # Exercise both 16 KB command limits with only three running shells.
        self.start()
        self.tmux("new-window", "-d", "-n", "third")
        self.tmux("set-window-option", "-t", "demo:0", "automatic-rename", "off")
        self.tmux("set-window-option", "-t", "demo:1", "automatic-rename", "on")
        self.tmux("set-window-option", "-u", "-t", "demo:2", "automatic-rename")
        for i in range(3):
            self.tmux("send-keys", "-t", f"demo:{i}", f"echo CAPTURE_{i}", "Enter")
            self.wait_for(lambda: f"CAPTURE_{i}" in self.tmux("capture-pane", "-p", "-t", f"demo:{i}"))
        links = []
        for i in range(3, 260):
            links.extend(["link-window", "-d", "-s", f"demo:{i % 3}", "-t", f"demo:{i}", ";"])
        self.tmux(*links[:-1])

        # An out-of-tree CMake build needs a bundled copy for direct saving.
        program = BINARY
        if "MTXSAVE_RESURRECT_DIR" in self.env:
            (self.home / "bin").mkdir()
            program = shutil.copy2(BINARY, self.home / "bin/mtxsave")
            (self.home / "third_party").symlink_to(ROOT / "third_party")
            del self.env["MTXSAVE_RESURRECT_DIR"]
        wrapper = self.home / "tmux"
        wrapper.write_text("""#!/bin/sh
echo "$3" >> "$HOME/calls"
exec "$REAL_TMUX" "$@"
""")
        wrapper.chmod(0o755)
        self.env.update(REAL_TMUX=shutil.which("tmux"), PATH=f"{self.home}:{self.env['PATH']}")
        self.command(program, "save", "demo")
        calls = (self.home / "calls").read_text().splitlines()
        self.assertLess(len(calls), 25)  # No fallback to the script or one call per pane.
        windows = [line.split("\t") for line in self.last.read_text().splitlines() if line.startswith("window\t")]
        self.assertEqual(len(windows), 260)
        for i, window in enumerate(windows):
            self.assertEqual((window[2], window[7]), (str(i), ("off", "on", ":")[i % 3]))
            self.assertIn(f"CAPTURE_{i % 3}", (self.state / "output" / f"demo:{i}.0").read_text())

    def test_save_output_disconnected_midway(self):
        self.start(bindings="set -g history-limit 5500")
        self.tmux("send-keys", "-t", "demo:code", "seq 5000", "Enter")
        self.wait_for(lambda: int(self.tmux("display-message", "-t", "demo:code", "-p", "#{history_size}")) > 4900)
        for i in range(2, 7):
            self.tmux("link-window", "-d", "-s", "demo:0", "-t", f"demo:{i}")
        self.mtx("save")
        output = self.state / "output"
        previous = {f.name: f.read_bytes() for f in output.iterdir()}
        self.assertIn(b"4999", previous["demo:6.0"])

        # Disconnect after a batch is written to the staging directory.
        wrapper = self.home / "tmux"
        wrapper.write_text("""#!/bin/sh
if [ "$3" = capture-pane ]; then
    if [ -e "$HOME/first" ]; then
        "$REAL_TMUX" -L mtxsave-demo kill-server
        exit 1
    fi
    touch "$HOME/first"
fi
exec "$REAL_TMUX" "$@"
""")
        wrapper.chmod(0o755)
        self.env.update(REAL_TMUX=shutil.which("tmux"), PATH=f"{self.home}:{self.env['PATH']}")
        self.assertIn("terminal output can't be saved", self.mtx("stop", "demo", error=True))
        self.assertEqual(previous, {f.name: f.read_bytes() for f in output.iterdir()})
        self.assertFalse(list(self.state.glob("output.new-*")))

    def test_versions_copies_and_output(self):
        self.start()
        self.tmux("select-pane", "-t", "demo:code", "-T", "first")
        self.mtx("save")
        self.tmux("select-pane", "-t", "demo:code", "-T", "second")
        self.tmux("send-keys", "-t", "demo:code", "echo NEW_OUTPUT", "Enter")
        self.wait_for(lambda: "NEW_OUTPUT" in self.tmux("capture-pane", "-p", "-t", "demo:code"))
        self.mtx("save")
        before = self.unchanged_panes()
        self.mtx("recover", "code", "--at", "1")
        self.mtx("recover", "--project", "demo", "code")
        self.assertIn(before, self.unchanged_panes())
        self.assertIn("first", self.panes("code-recovered"))
        self.assertIn("second", self.panes("code-recovered-2"))
        self.assertNotIn("NEW_OUTPUT", self.tmux("capture-pane", "-p", "-t", "demo:code-recovered"))
        self.wait_for(lambda: "NEW_OUTPUT" in self.tmux("capture-pane", "-p", "-t", "demo:code-recovered-2"))
        self.assertIn("second", self.panes("code"))

    def test_short_horizontal_layout(self):
        self.start(bindings="set -g default-size 120x3")
        for i in range(1, 6):
            self.tmux("split-window", "-h", "-t", "demo:code")
            self.tmux("select-layout", "-t", "demo:code", "even-horizontal")
            self.tmux("select-pane", "-t", "demo:code." + str(i), "-T", "part " + str(i))
        before = self.panes("code")
        self.mtx("save")
        self.tmux("kill-window", "-t", "demo:code")
        self.mtx("recover", "code")
        self.assertEqual(self.panes("code"), before)

    def test_missing_directories_and_failed_layout(self):
        self.start()
        missing = self.home / "gone"
        missing.mkdir()
        self.tmux("split-window", "-t", "demo:tools", "-c", str(missing))
        self.mtx("save")
        self.tmux("kill-window", "-t", "demo:tools")
        missing.rmdir()
        self.mtx("recover", "code", "--at", "1")  # Not blocked by another window's missing directory.
        before = self.unchanged_panes()
        self.assertIn("no longer exists", self.mtx("recover", "tools", error=True))
        original = self.last.read_text()
        # A missing cell is caught before creation. A bad checksum is caught
        # by tmux after creation and should only discard the new window.
        for layout in ("0000,broken", "0000,80x24,0,0,0"):
            self.last.write_text(re.sub(r"(?m)^(window\tdemo\t0\t.*?)\t[0-9a-f]{4},[^\t]+", r"\1" + "\t" + layout, original))
            self.assertIn("layout", self.mtx("recover", "code", error=True))
            self.assertEqual(before, self.unchanged_panes())

    def test_errors_and_user_binding(self):
        self.start(bindings="bind U display-message custom-binding")
        self.mtx("open", "demo", "--no-attach")
        self.assertIn("custom-binding", self.tmux("list-keys", "-T", "prefix", "U"))
        self.assertIn("hasn't been saved", self.mtx("recover", "code", error=True))
        self.mtx("save")
        before = self.unchanged_panes()
        for args in [("none",), ("code", "--at", "2"), ("--at",), ("--at", "-1"), ("code", "tools")]:
            self.mtx("recover", *args, error=True)
        self.assertEqual(before, self.unchanged_panes())
        self.mtx("kill")
        self.assertIn("not running", self.mtx("recover", "code", error=True))

    def test_program_policy(self):
        self.start("terminal_output = false")
        self.tmux("send-keys", "-t", "demo:code", "sleep 600", "Enter")
        self.wait_for(lambda: "sleep" in self.panes("code"))
        self.mtx("save")
        self.tmux("kill-window", "-t", "demo:code")
        self.mtx("recover", "code")
        self.assertNotIn("sleep", self.tmux("capture-pane", "-p", "-t", "demo:code"))
        self.assertIn("bash", self.panes("code"))
        # Older snapshots can contain unquoted shell operators or a Claude prompt.
        self.tmux("set-option", "-g", "@resurrect-processes", ":all:")
        original = self.last.read_text()
        self.assertIn(":sleep 600", original)
        for unsafe in ("touch marker; echo unsafe", "claude 'do not repeat'", "touch 'marker\r'"):
            self.last.write_text(original.replace(":sleep 600", ":" + unsafe))
            self.tmux("kill-window", "-t", "demo:code")
            self.mtx("recover", "code")
            self.assertNotIn(unsafe.split()[0], self.tmux("capture-pane", "-p", "-t", "demo:code"))
            self.assertFalse((self.home / "marker").exists())

    def test_program_strategies(self):
        # Record the recovered arguments locally, without running an editor or agent.
        (self.home / ".bash_profile").write_text(
            'vim() { echo "$@" > "$HOME/editor-args"; }\n'
            'claude() { echo "$@" > "$HOME/agent-args"; }\n')
        (self.home / "Session.vim").touch()
        self.start()
        self.tmux("split-window", "-t", "demo:code", "-c", str(self.home))
        self.mtx("save")
        resume = "--model sample --resume 12345678-9abc-4def-b012-3456789abcde"
        lines = []
        for line in self.last.read_text().splitlines():
            fields = line.split("\t")
            if fields[:3] == ["pane", "demo", "0"]:
                fields[10] = ":vim file.txt" if fields[5] == "0" else ":claude " + resume
            lines.append("\t".join(fields))
        self.last.write_text("\n".join(lines) + "\n")
        self.tmux("kill-window", "-t", "demo:code")
        self.mtx("recover", "code")
        editor, agent = self.home / "editor-args", self.home / "agent-args"
        self.wait_for(lambda: editor.exists() and agent.exists())
        self.assertEqual(editor.read_text().strip(), "-S")
        self.assertEqual(agent.read_text().strip(), resume)

    def test_open_conversation_is_not_opened_twice(self):
        # Any process that is described like Claude Code counts as one.
        (self.home / ".bash_profile").write_text('claude() { echo "$@" >> "$HOME/agent-args"; }\n')
        self.start()
        session = "12345678-9abc-4def-b012-3456789abcde"
        self.mtx("save")
        lines = []
        for line in self.last.read_text().splitlines():
            fields = line.split("\t")
            if fields[:3] == ["pane", "demo", "0"]:
                fields[10] = ":claude --resume " + session
            lines.append("\t".join(fields))
        self.last.write_text("\n".join(lines) + "\n")
        self.tmux("send-keys", "-t", "demo:tools", "sleep 600", "Enter")
        self.wait_for(lambda: "sleep" in self.panes("tools"))
        shell = self.tmux("display-message", "-p", "-t", "demo:tools", "#{pane_pid}")
        pid = Path("/proc", shell, "stat").read_text().rsplit(")", 1)[1].split()[5]
        started = Path("/proc", pid, "stat").read_text().rsplit(")", 1)[1].split()[19]
        (self.home / ".claude/sessions").mkdir(parents=True)
        (self.home / ".claude/projects/p").mkdir(parents=True)
        (self.home / ".claude/projects/p" / (session + ".jsonl")).write_text("{}\n")
        (self.home / ".claude/sessions" / (pid + ".json")).write_text(
            '{"sessionId":"%s","procStart":"%s"}' % (session, started))
        self.assertIn("already open", self.mtx("recover", "code"))
        self.assertNotIn("claude", self.tmux("capture-pane", "-p", "-t", "demo:code-recovered"))
        self.tmux("kill-window", "-t", "demo:tools")
        self.assertNotIn("already open", self.mtx("recover", "code"))
        self.wait_for(lambda: (self.home / "agent-args").exists())
        self.assertEqual((self.home / "agent-args").read_text().strip(), "--resume " + session)

    def test_multiple_sessions(self):
        self.start()
        context = self.tmux("display-message", "-t", "demo:tools", "-p", "#{socket_path},#{pid},0 #{pane_id}")
        self.tmux("new-session", "-d", "-s", "extra", "-n", "docs")
        self.mtx("save")
        self.env["TMUX"], self.env["TMUX_PANE"] = context.split()
        extra = self.tmux("list-panes", "-t", "extra:docs", "-F", "#{pane_id} #{pane_pid}")
        self.mtx("recover", "docs")
        self.assertIn("docs", self.tmux("list-windows", "-t", "demo", "-F", "#{window_name}"))
        self.assertEqual(extra, self.tmux("list-panes", "-t", "extra:docs", "-F", "#{pane_id} #{pane_pid}"))

    def test_full_history_restore(self):
        self.start()
        self.mtx("save")
        self.tmux("kill-window", "-t", "demo:code")
        self.mtx("save")
        self.mtx("open", "demo", "--no-attach", "--at", "1")
        self.assertIn("* 1 ", self.mtx("history"))
        self.assertIn("code", self.tmux("list-windows", "-F", "#{window_name}"))
        self.assertIn("No window", self.mtx("recover", "code", "--at", "2", error=True))

    def terminal(self, *args, columns=120):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, columns, 0, 0))
        client = subprocess.Popen(args, env=self.env, cwd=self.home, stdin=slave, stdout=slave, stderr=slave)
        os.close(slave)
        self.addCleanup(client.wait, timeout=5)
        self.addCleanup(client.terminate)

        def expect(text):
            output = b""
            end = time.monotonic() + 5
            while time.monotonic() < end:
                if select.select([master], [], [], 0.1)[0]:
                    output += os.read(master, 16384)
                    if text in output:
                        return
            self.fail(f"Missing {text!r} in {output[-1800:]!r}")

        return master, client, expect

    def test_duplicate_names_and_cancel(self):
        self.start()
        directory = self.home / "docs"
        directory.mkdir()
        self.tmux("new-window", "-d", "-n", "code", "-c", str(directory))
        self.mtx("save")
        before = self.unchanged_panes()
        self.assertIn("More than one", self.mtx("recover", "code", error=True))
        master, client, expect = self.terminal(BINARY, "recover")
        expect(b"Recover window")
        os.write(master, b"\x1bcq")
        self.assertEqual(client.wait(timeout=5), 0)
        self.assertEqual(before, self.unchanged_panes())
        master, client, expect = self.terminal(BINARY, "recover", "--at", "1", columns=45)
        expect(b"Recover window")
        os.write(master, b"code\x0e")
        expect(b"~/docs")
        # The picker must not hold the project lock while it waits for input.
        self.tmux("rename-window", "-t", "demo:2", "other")
        self.mtx("save")
        os.write(master, b"\r")
        self.assertEqual(client.wait(timeout=5), 0)
        self.assertIn(str(directory), self.panes("code-recovered"))

    def test_prefix_picker(self):
        self.start()
        if "display-popup" not in self.tmux("list-commands"):
            self.skipTest("tmux popups require 3.2")
        self.tmux("split-window", "-t", "demo:code")
        self.mtx("save")
        self.tmux("kill-window", "-t", "demo:code")
        master, _, expect = self.terminal(*self.tmux_cmd, "attach")
        expect(b"tools")
        self.assertEqual(self.tmux("show-options", "-gv", "prefix"), "C-b")
        self.assertIn("recover --client", self.tmux("list-keys", "-T", "prefix", "U"))
        os.write(master, b"\x02")
        self.wait_for(lambda: self.tmux("list-clients", "-F", "#{client_key_table}") == "prefix")
        os.write(master, b"U")
        expect(b"2 panes")
        os.write(master, b"zzzz")
        expect(b"No match")
        os.write(master, b"\x10\x0e\r\x15code\r")  # Empty results must not wrap or create a project.
        self.wait_for(lambda: self.tmux("display-message", "-p", "#{window_name}") == "code")
        self.assertEqual(len(self.panes("code").splitlines()), 2)

    def test_project_picker_still_offers_creation(self):
        self.start()
        self.mtx("init", "other")
        context = self.tmux("display-message", "-p", "#{socket_path},#{pid},0 #{pane_id}")
        self.env["TMUX"], self.env["TMUX_PANE"] = context.split()
        master, client, expect = self.terminal(BINARY, "menu", "--popup", "unused")
        expect(b"Create project")
        os.write(master, b"newname")
        expect(b"No match")
        os.write(master, b"\x03")
        self.assertEqual(client.wait(timeout=5), 0)
        self.assertFalse((self.config / "projects/newname.conf").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
