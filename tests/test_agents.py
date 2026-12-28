"""Tests for what the project menu says about Claude Code and Codex. Stand-ins take their place, so neither runs."""
import json
import os
from pathlib import Path
import re
import shutil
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
