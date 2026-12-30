"""Tests for what the project menu says about Claude Code and Codex. Stand-ins take their place, so neither runs."""
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

SOURCE = Path(__file__).resolve().parent.parent
BINARY = Path(os.environ.get("MTXSAVE_BINARY", SOURCE / "build/mtxsave")).resolve()


class Agents(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tools = Path(tempfile.mkdtemp(prefix="mtxsave-"))
        cls.addClassCleanup(shutil.rmtree, cls.tools, ignore_errors=True)
        compiler = shutil.which("cc") or shutil.which("gcc")
        if not compiler:
            raise unittest.SkipTest("needs a C compiler")
        subprocess.run([compiler, "-o", cls.tools / "claude", "-x", "c", "-"], input="#include <unistd.h>\nint main(void) { return pause(); }\n", text=True, check=True)
        shutil.copy(cls.tools / "claude", cls.tools / "codex")

    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="mtxsave-")).resolve()
        self.addCleanup(self.clean)
        # The real ones must never run.
        others = [d for d in os.environ["PATH"].split(":") if not any((Path(d) / agent).exists() for agent in ("claude", "codex"))]
        self.env = {"PATH": ":".join([str(self.tools), *others]), "HOME": str(self.home), "TMUX_TMPDIR": str(self.home), "TERM": "xterm-256color",
                    "SHELL": "/bin/bash", "LANG": "C.UTF-8", "HISTFILE": "/dev/null", "MTXSAVE_RESURRECT_DIR": str(SOURCE / "third_party/tmux-resurrect")}
        (self.home / ".config/mtxsave").mkdir(parents=True)
        (self.home / ".config/mtxsave/tmux.conf").write_text('set -g default-command "bash --norc --noprofile"\n')
        (self.home / ".claude/sessions").mkdir(parents=True)
        for name in ("menu", "alpha", "beta", "gamma"):
            self.mtx("init", name, "--root", str(self.home))
            self.mtx("open", name, "--no-attach")

    def clean(self):
        for socket in self.home.glob("tmux-*/*"):
            subprocess.run(["tmux", "-S", socket, "kill-server"], capture_output=True)
        for _ in range(50):
            shutil.rmtree(self.home, ignore_errors=True)
            if not self.home.exists():
                return
            time.sleep(0.05)

    def mtx(self, *args):
        result = subprocess.run([BINARY, *args], env=self.env, capture_output=True, text=True, timeout=30, cwd=self.home)
        self.assertEqual(result.returncode, 0, result.stderr)

    def tmux(self, project, *args):
        return subprocess.run(["tmux", "-L", "mtxsave-" + project, *args], env=self.env, capture_output=True, text=True).stdout.rstrip("\n")

    def start(self, project, command, window="code"):
        """Starts an agent, and returns its process id."""
        self.tmux(project, "send-keys", "-t", f"{project}:{window}", command, "Enter")
        shell = self.tmux(project, "display-message", "-p", "-t", f"{project}:{window}", "#{pane_pid}")
        for _ in range(100):
            for pid in Path(f"/proc/{shell}/task/{shell}/children").read_text().split():
                if Path(f"/proc/{pid}/comm").read_text().strip() == command.split()[0]:
                    return pid
            time.sleep(0.05)
        self.fail("It didn't start")

    def claude(self, pid, status, ago=0, **more):
        now = int(time.time() * 1000)
        started = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[19]
        about = {"pid": int(pid), "procStart": started, "status": status, "statusUpdatedAt": now - ago * 60000, "promptedAt": now, **more}
        (self.home / f".claude/sessions/{pid}.json").write_text(json.dumps({k: v for k, v in about.items() if v is not None}, separators=(",", ":")))

    def title(self, project, text):
        self.tmux(project, "select-pane", "-t", project + ":code", "-T", text)

    def menu(self):
        """The projects in the menu, in order, with what it says about them."""
        self.tmux("menu", "respawn-pane", "-k", "-t", "menu:code", f"{BINARY} menu --popup client")
        self.tmux("menu", "resize-window", "-t", "menu:code", "-x", "120", "-y", "30")
        for _ in range(100):
            screen = self.tmux("menu", "capture-pane", "-p", "-t", "menu:code")
            if found := re.findall(r"^[▌ ] +(\w+) +(.*?) *│", screen, re.M):
                if len(found) == 3:
                    return found
            time.sleep(0.05)
        self.fail(screen)

    def test_claude(self):
        running = [("alpha", "running"), ("beta", "running"), ("gamma", "running")]
        self.assertEqual(self.menu(), running)
        alpha, beta, gamma = (self.start(name, "claude") for name in ("alpha", "beta", "gamma"))
        self.assertEqual(self.menu(), running)  # Without a description.
        self.claude(alpha, "busy")
        self.claude(beta, "idle", ago=5)
        self.claude(gamma, "waiting", waitingFor="permission prompt")
        self.assertEqual(self.menu(), [("gamma", "● waiting for you"), ("alpha", "working"), ("beta", "done 5m ago")])
        self.claude(alpha, "something new")
        self.claude(beta, "idle", promptedAt=None)  # Just opened.
        self.claude(gamma, "waiting", procStart="1")  # Left from another process.
        self.assertEqual(self.menu(), running)
        self.claude(alpha, "idle", ago=60 * 30)
        self.assertEqual(self.menu(), running)

    def test_several_in_one_project(self):
        first, second = self.start("beta", "claude"), self.start("beta", "claude", "tools")
        for one, two, expected in (("busy", "busy", "2 working"), ("busy", "idle", "working"), ("waiting", "busy", "● waiting for you"),
                                   ("waiting", "waiting", "● 2 waiting for you")):
            self.claude(first, one)
            self.claude(second, two)
            self.assertIn(("beta", expected), self.menu())

    def test_updates_while_open(self):
        pid = self.start("beta", "claude")
        self.claude(pid, "busy")
        self.assertIn(("beta", "working"), self.menu())
        self.claude(pid, "waiting")
        for _ in range(100):
            screen = self.tmux("menu", "capture-pane", "-p", "-t", "menu:code")
            if re.search(r"alpha .*\n +beta +● waiting for you", screen):  # Still in the same place.
                break
            time.sleep(0.05)
        else:
            self.fail(screen)
        self.tmux("beta", "kill-window", "-t", "beta:code")
        self.assertIn(("beta", "running"), self.menu())

    def look_at(self, project):
        """Shows a project in a terminal, instead of the one shown before."""
        self.tmux("terminal", "-f", "/dev/null", "new-session", "-d", "-s", "terminal", "-x", "150", "-y", "10")
        self.tmux("terminal", "respawn-pane", "-k", "-t", "terminal:", f"env -u TMUX tmux -L mtxsave-{project} attach")
        self.wait(lambda: self.tmux(project, "list-clients"))
        for other in {"menu", "alpha", "beta", "gamma"} - {project}:
            self.wait(lambda: not self.tmux(other, "list-clients"))

    def wait(self, condition):
        for _ in range(200):
            if condition():
                return
            time.sleep(0.05)
        self.fail(self.status_line())

    def status_line(self):
        return self.tmux("terminal", "capture-pane", "-p", "-t", "terminal:").rstrip().split("\n")[-1]

    def alerts(self, project="menu"):
        return re.findall(r"bg=(\w+)\] ● (\w+)", self.tmux(project, "show-options", "-gqv", "@mtxsave_alerts"))

    def test_status_line_tells_when_an_agent_is_done(self):
        self.look_at("menu")
        pid = self.start("beta", "claude")
        self.claude(pid, "busy")
        time.sleep(2.5)
        self.assertEqual(self.alerts(), [])
        self.claude(pid, "idle")
        self.wait(lambda: "● beta" in self.status_line())
        self.assertNotIn("not ready", self.status_line())
        self.assertEqual(self.alerts(), [("green", "beta")])
        self.claude(pid, "waiting")
        self.wait(lambda: self.alerts() == [("yellow", "beta")])
        self.claude(pid, "busy")
        self.wait(lambda: "●" not in self.status_line())

    def test_visiting_a_project_clears_what_was_done(self):
        self.look_at("menu")
        beta, gamma = self.start("beta", "claude"), self.start("gamma", "claude")
        self.claude(beta, "idle")
        self.claude(gamma, "idle")
        self.wait(lambda: self.alerts() == [("green", "beta"), ("green", "gamma")])
        self.look_at("beta")
        self.wait(lambda: "● gamma" in self.status_line() and "● beta" not in self.status_line())
        self.claude(beta, "idle", ago=1)  # Done while it is on screen.
        time.sleep(2.5)
        self.look_at("menu")
        self.wait(lambda: self.alerts() == [("green", "gamma")])
        time.sleep(2.5)
        self.assertEqual(self.alerts(), [("green", "gamma")])
        self.claude(beta, "idle")  # Done again after leaving.
        self.wait(lambda: self.alerts() == [("green", "beta"), ("green", "gamma")])
        self.claude(beta, "waiting")
        self.look_at("beta")
        self.look_at("menu")  # Without answering.
        self.wait(lambda: self.alerts() == [("yellow", "beta"), ("green", "gamma")])

    def test_leaving_just_as_an_agent_ends(self):
        self.look_at("beta")
        pid = self.start("beta", "claude")
        time.sleep(1.1)  # Terminals arrive in whole seconds.
        self.claude(pid, "idle")
        self.look_at("menu")
        self.wait(lambda: self.alerts() == [("green", "beta")])
        time.sleep(1.1)
        self.look_at("beta")  # A short look is enough.
        self.look_at("menu")
        self.wait(lambda: self.alerts() == [])
        time.sleep(2.5)
        self.assertEqual(self.alerts(), [])

    def test_alerts_can_be_turned_off(self):
        self.tmux("beta", "set-option", "-g", "bell-action", "none")
        self.look_at("menu")
        for name in ("beta", "gamma"):
            self.claude(self.start(name, "claude"), "idle")
        self.wait(lambda: self.alerts() == [("green", "gamma")])

    def test_alerts_skip_quiet_and_attached_codex_panes(self):
        self.start("beta", "codex")
        self.title("beta", "[ ! ] Action Required Fix it | home")
        # Record title requests from the explicit alerts command, not the status line.
        queries = self.home / "queries"
        wrapper = self.home / "tmux"
        wrapper.write_text('#!/bin/sh\nif [ "$1" = -S ]; then echo "$2" >> "$HOME/queries"; fi\nexec "$REAL_TMUX" "$@"\n')
        wrapper.chmod(0o755)
        self.env["REAL_TMUX"] = shutil.which("tmux", path=self.env["PATH"])
        self.env["PATH"] = str(self.home) + ":" + self.env["PATH"]
        self.tmux("beta", "set-option", "-g", "bell-action", "none")
        self.mtx("alerts")
        self.assertEqual(self.alerts(), [])
        self.assertFalse(queries.exists())
        self.look_at("beta")
        self.tmux("beta", "set-option", "-g", "bell-action", "any")
        self.mtx("alerts")
        self.assertEqual(self.alerts(), [])
        self.assertFalse(queries.exists())
        self.look_at("menu")
        self.mtx("alerts")
        self.assertEqual(self.alerts(), [("yellow", "beta")])
        self.assertIn("mtxsave-beta", queries.read_text())

    def test_suspended_codex_does_not_hold_up_alerts(self):
        self.look_at("menu")
        for window in ("code", "tools"):
            self.start("beta", "codex", window)
        self.title("beta", "[ ! ] Action Required Fix it | home")
        self.wait(lambda: self.alerts() == [("yellow", "beta")])
        server = int(self.tmux("beta", "display-message", "-p", "#{pid}"))
        os.kill(server, signal.SIGSTOP)
        try:
            # The watcher must see that beta disappeared, then notice it on resume.
            self.wait(lambda: self.alerts() == [])
            started = time.monotonic()
            self.mtx("open", "alpha", "--no-attach")
            self.assertLess(time.monotonic() - started, 1.5)  # A title timeout costs a second per pane.
        finally:
            os.kill(server, signal.SIGCONT)
        self.wait(lambda: self.alerts() == [("yellow", "beta")])

    def test_projects_from_an_older_version_get_it(self):
        self.tmux("menu", "set-option", "-g", "@mtxsave_alerts_configured", "1")
        self.tmux("menu", "set-option", "-g", "status-right", "#{@mtxsave_alerts}#{@mtxsave_alerts} 100%% mine")
        self.mtx("alerts")
        self.mtx("open", "menu", "--no-attach")
        self.assertEqual(self.tmux("menu", "show-options", "-gv", "status-right"), "#(#{@mtxsave_watch})#{@mtxsave_alerts}#{@mtxsave_alerts} 100%% mine")

    def test_only_what_is_on_screen_is_watched(self):
        def watching():
            found = []
            for process in Path("/proc").glob("[0-9]*"):
                try:
                    if (process / "cmdline").read_bytes().endswith(b"mtxsave\0watch\0") and str(self.home).encode() in (process / "environ").read_bytes():
                        found.append(process.name)
                except OSError:
                    pass
            return found
        self.assertEqual(watching(), [])
        self.look_at("menu")
        self.wait(lambda: len(watching()) == 1)
        self.tmux("menu", "kill-server")
        self.wait(lambda: not watching())

    def test_codex(self):
        self.start("alpha", "codex")
        self.title("alpha", "⠹ Fix it | home")
        self.assertIn(("alpha", "working"), self.menu())
        for blink in "!.":
            self.title("alpha", f"[ {blink} ] Action Required Fix it | home")
            self.assertEqual(self.menu()[0], ("alpha", "● waiting for you"))
        self.title("alpha", "Fix it | home")
        self.assertIn(("alpha", "running"), self.menu())  # No such conversation.

        folder = self.home / ".codex/sessions/2026/01/02"
        folder.mkdir(parents=True)
        session = "01a2b4e6-2359-7eb2-a584-1e5dd9c318a4"
        (self.home / ".codex/session_index.jsonl").write_text(json.dumps({"id": session, "thread_name": "Fix it"}, separators=(",", ":")) + "\n")
        file = folder / f"rollout-2026-01-02T03-04-05-{session}.jsonl"

        def event(kind, **more):
            with file.open("a") as output:
                output.write(json.dumps({"type": "event_msg", "payload": {"type": kind, **more}}, separators=(",", ":")) + "\n")

        file.write_text(json.dumps({"type": "session_meta", "payload": {"cwd": str(self.home), "originator": "codex-tui", "source": "cli"}}, separators=(",", ":")) + "\n")
        event("task_started")
        event("agent_message", message='"payload":{"type":"task_complete"' + "x" * 300000)
        self.assertIn(("alpha", "working"), self.menu())
        event("task_complete")
        self.assertIn(("alpha", "done just now"), self.menu())
        event("task_started")
        self.assertIn(("alpha", "working"), self.menu())
        event("turn_aborted")
        self.assertIn(("alpha", "done just now"), self.menu())
        os.utime(file, (time.time() - 3600,) * 2)  # From before this Codex was started.
        self.assertIn(("alpha", "running"), self.menu())

    def test_reopens_codex_that_waits(self):
        self.test_codex()
        self.title("alpha", "[ ! ] Action Required Fix it | home")
        self.mtx("save", "alpha")
        self.assertIn(":codex resume 01a2b4e6-2359-7eb2-a584-1e5dd9c318a4", (self.home / ".local/state/mtxsave/projects/alpha/resurrect/last").read_text())

    def test_bell(self):
        self.tmux("beta", "send-keys", "-t", "beta:tools", "printf '\\a'", "Enter")
        for _ in range(100):
            if self.menu()[0] == ("beta", "● tools needs you"):
                break
        else:
            self.fail(self.menu())
        self.claude(self.start("beta", "claude"), "idle")
        self.assertEqual(self.menu()[0], ("beta", "● tools needs you"))

    def test_suspended_project_does_not_hold_up_the_menu(self):
        self.claude(self.start("alpha", "claude"), "busy")
        self.start("beta", "codex")
        server = int(self.tmux("beta", "display-message", "-p", "#{pid}"))
        os.kill(server, 19)
        self.addCleanup(os.kill, server, 18)
        started = time.monotonic()
        shown = dict(self.menu())
        self.assertLess(time.monotonic() - started, 2)
        self.assertEqual((shown["alpha"], shown["beta"]), ("working", "not responding"))


if __name__ == "__main__":
    unittest.main()
