"""Tests for reopening Codex conversations. A stand-in keeps the same files as Codex, which never runs."""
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
# SAY: the name of the conversation, once something was said. TITLE: what the terminal's title shows.
# HOLD: keeps the file open, as without the background server. AGENT: also starts a conversation by itself.
STUB = r"""
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
std::string start(const std::string& source, const std::string& name) {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    char id[64];
    std::snprintf(id, sizeof id, "%08llx-%04llx-7000-8000-%012x", (unsigned long long)now >> 16, (unsigned long long)now & 0xffff, (unsigned)getpid() * 2 + (source[0] == '{'));
    const std::string home = getenv("CODEX_HOME") ? getenv("CODEX_HOME") : std::string(getenv("HOME")) + "/.codex", folder = home + "/sessions/2026/01/02";
    std::filesystem::create_directories(folder);
    const auto file = folder + "/rollout-2026-01-02T03-04-05-" + id + ".jsonl";
    std::ofstream(file) << "{\"type\":\"session_meta\",\"payload\":{\"id\":\"" << id << "\",\"cwd\":\"" << std::filesystem::current_path().string()
                        << "\",\"originator\":\"codex-tui\",\"source\":" << source << ",\"base_instructions\":{\"text\":\"\\\"cwd\\\":\"}}}\n{\"more\":1}\n";
    if (!name.empty()) std::ofstream(home + "/session_index.jsonl", std::ios::app) << "{\"id\":\"" << id << "\",\"thread_name\":\"" << name << "\"}\n";
    if (getenv("HOLD")) (void)!open(file.c_str(), O_RDONLY);
    return id;
}
int main(int count, char** arguments) {
    std::string all;
    for (int i = 1; i < count; ++i) all += std::string("[") + arguments[i] + "]";
    std::string id = "none";
    if (const char* say = getenv("SAY")) id = start("\"vscode\"", say);
    if (getenv("AGENT")) start("{\"subagent\":{\"other\":\"guardian\"}}", "");
    if (const char* title = getenv("TITLE")) std::cout << "\033]2;" << title << "\007";
    std::cout << "CODEX " << id << " ARGS " << all << std::endl;
    pause();
}
"""
UUID = "[0-9a-f]{8}-[0-9a-f-]{27}"
OLD = "01a2b4e6-2359-7eb2-a584-1e5dd9c318a4"


class Codex(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tools = Path(tempfile.mkdtemp(prefix="mtxsave-"))
        cls.addClassCleanup(shutil.rmtree, cls.tools, ignore_errors=True)
        compiler = shutil.which("c++") or shutil.which("g++")
        if not compiler:
            raise unittest.SkipTest("needs a C++ compiler")
        (cls.tools / "bin").mkdir()
        subprocess.run([compiler, "-std=c++20", "-w", "-o", cls.tools / "bin/codex", "-x", "c++", "-"], input=STUB, text=True, check=True)

    def setUp(self):
        self.home = Path(tempfile.mkdtemp(prefix="mtxsave-")).resolve()
        self.addCleanup(self.clean)
        self.root = self.home / "root"
        self.root.mkdir()
        # Login shells may set PATH again, and the real one must never run.
        others = [d for d in os.environ["PATH"].split(":") if not (Path(d) / "codex").exists()]
        self.env = {"PATH": ":".join([str(self.tools / "bin"), *others]), "HOME": str(self.home), "TMUX_TMPDIR": str(self.home), "TERM": "xterm-256color",
                    "SHELL": "/bin/bash", "LANG": "C.UTF-8", "HISTFILE": "/dev/null", "MTXSAVE_RESURRECT_DIR": str(SOURCE / "third_party/tmux-resurrect")}
        (self.home / ".config/mtxsave").mkdir(parents=True)
        (self.home / ".config/mtxsave/tmux.conf").write_text('set -g default-command "bash --norc --noprofile"\n')
        self.mtx("init", "demo", "--root", str(self.root))
        self.config = self.home / ".config/mtxsave/projects/demo.conf"
        self.last = self.home / ".local/state/mtxsave/projects/demo/resurrect/last"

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
        return result.stdout

    def tmux(self, *args, server="mtxsave-demo"):
        return subprocess.run(["tmux", "-L", server, *args], env=self.env, capture_output=True, text=True).stdout.rstrip("\n")

    def screen(self, window):
        return self.tmux("capture-pane", "-pJ", "-t", "demo:" + window)

    def run_codex(self, window, command):
        """Starts it in a new window, and returns the id of its conversation."""
        self.tmux("new-window", "-d", "-t", "demo:", "-n", window, "-c", str(self.root))
        self.tmux("send-keys", "-t", "demo:" + window, command, "Enter")
        return self.wait(window).split()[1]

    def wait(self, window):
        for _ in range(100):
            if lines := re.findall("^CODEX .*", self.screen(window), re.M):
                return lines[-1]
            time.sleep(0.05)
        self.fail(f"{window}: {self.screen(window)}")

    def saved(self):
        self.mtx("save", "demo")
        rows = [line.split("\t") for line in self.last.read_text().splitlines()]
        names = {row[2]: row[3][1:] for row in rows if row[0] == "window"}
        return {names[row[2]]: row[10][1:] for row in rows if row[0] == "pane"}

    def test_reopens_each_conversation(self):
        self.mtx("open", "demo", "--no-attach")
        ids = {
            "title": self.run_codex("title", "SAY='Fix it' TITLE='Fix it | root' AGENT=1 codex --model opus 'do not repeat'"),
            "busy": self.run_codex("busy", "SAY='Fix it too' TITLE='⠋ Fix it too | root' codex --no-alt-screen"),
            "cut": self.run_codex("cut", "SAY='A name that is much too long' TITLE='A name that is mu… | root' codex"),
            "held": self.run_codex("held", "HOLD=1 SAY= AGENT=1 codex -s read-only"),
        }
        self.run_codex("resumed", f"TITLE='Fix it | root' codex resume {OLD}")  # Went to another one since.
        saved = self.saved()
        self.assertEqual(saved["title"], f"codex resume --model opus {ids['title']}")
        self.assertEqual(saved["busy"], f"codex resume --no-alt-screen {ids['busy']}")
        self.assertEqual(saved["cut"], f"codex resume {ids['cut']}")
        self.assertEqual(saved["held"], f"codex resume -s read-only {ids['held']}")
        self.assertEqual(saved["resumed"], f"codex resume {ids['title']}")
        self.mtx("stop", "demo")
        self.mtx("open", "demo", "--no-attach")
        for window, options in (("title", "[--model][opus]"), ("busy", "[--no-alt-screen]"), ("cut", ""), ("held", "[-s][read-only]")):
            for _ in range(100):
                if self.screen(window).count("CODEX ") == 2:
                    break
                time.sleep(0.05)
            self.assertIn(f"ARGS [resume]{options}[{ids[window]}]", self.screen(window))

    def test_without_a_title(self):
        self.mtx("open", "demo", "--no-attach")
        one = self.run_codex("one", "SAY= codex")
        self.assertEqual(self.saved()["one"], "codex resume " + one)
        # Now there are two that it could be, so Codex shows its list.
        self.run_codex("two", "SAY= codex")
        saved = self.saved()
        self.assertEqual((saved["one"], saved["two"]), ("codex resume", "codex resume"))

    def test_never_takes_the_conversation_of_another_window(self):
        self.mtx("open", "demo", "--no-attach")
        self.run_codex("quiet", "codex -m opus 'hello'")
        self.assertEqual(self.saved()["quiet"], "codex -m opus")  # Nothing was said.
        self.run_codex("gone", "SAY= codex")
        self.assertEqual(self.saved()["quiet"], "codex resume -m opus")
        self.run_codex("titled", "TITLE='root' SAY='Other' codex")
        self.tmux("kill-window", "-t", "demo:gone")
        self.assertEqual(self.saved()["titled"], "codex resume")

    def test_what_is_not_reopened(self):
        self.mtx("open", "demo", "--no-attach")
        (self.home / ".codex/sessions/2026/01/02").mkdir(parents=True)
        (self.home / f".codex/sessions/2026/01/02/rollout-2026-01-02T03-04-05-{OLD}.jsonl").write_text("{}\n")
        cases = {
            "exec": ("codex exec 'do not repeat'", ""), "review": ("codex -m opus review", ""),
            "cloud": ("codex --cloud", ""), "remote": ("codex --remote ws://localhost:1", ""),
            "resume": (f"codex resume --last -m opus {OLD} 'do not repeat'", f"codex resume -m opus {OLD}"), "list": ("codex resume", "codex resume"),
            "image": ("codex -i a.png b.png --search -- 'do not repeat'", "codex --search"),
            "free": ("codex --yolo -a never -s danger-full-access hello", "codex --yolo -a never -s danger-full-access"),
            "unknown": ("codex --yolo -s=danger-full-access --be-careful -a on-request", "codex -a on-request"),
            "quoted": ("codex -c 'a=\"b c\"' hello", "codex -c 'a=\"b c\"'"),
        }
        for window, (command, _) in cases.items():
            self.run_codex(window, command)
        saved = self.saved()
        self.assertEqual({w: saved[w] for w in cases}, {w: expected for w, (_, expected) in cases.items()})

    def test_prompts_saved_earlier_are_not_sent(self):
        self.mtx("open", "demo", "--no-attach")
        self.mtx("save", "demo")
        original = self.last.read_text()
        for command, starts in (("codex 'do not repeat'", False), ("/usr/bin/codex hello", False), (f"codex resume {OLD} hello", False),
                                ("codex exec", False), ("codex --no-alt-screen", True)):
            self.mtx("stop", "demo")
            self.last.write_text(re.sub(r"(?m)^(pane\tdemo\t0\t.*\t):.*$", lambda m: m[1] + ":" + command, original))
            self.mtx("open", "demo", "--no-attach")
            if starts:
                self.assertIn("ARGS [--no-alt-screen]", self.wait("0"))
            else:
                time.sleep(0.2)
                self.assertNotIn("codex", self.screen("0"))

    def test_turned_off(self):
        self.mtx("open", "demo", "--no-attach")
        self.run_codex("agent", "SAY=Name TITLE=Name codex")
        self.mtx("stop", "demo")
        self.config.write_text("codex_sessions = false\n" + self.config.read_text())
        self.mtx("open", "demo", "--no-attach")
        self.mtx("recover", "agent", "--project", "demo")
        time.sleep(0.3)
        self.assertNotIn("codex", self.tmux("list-panes", "-s", "-t", "demo", "-F", "#{pane_current_command}"))

    def test_recover_does_not_open_it_twice(self):
        self.mtx("open", "demo", "--no-attach")
        session = self.run_codex("agent", "SAY=Name TITLE='Name | root' codex")
        self.mtx("save", "demo")
        self.assertIn("already open", self.mtx("recover", "agent", "--project", "demo"))
        time.sleep(0.2)
        self.assertEqual(self.tmux("display-message", "-p", "-t", "demo:agent-recovered", "#{pane_current_command}"), "bash")
        self.tmux("kill-window", "-t", "demo:agent")
        self.assertNotIn("already open", self.mtx("recover", "agent", "--project", "demo"))
        for _ in range(100):
            if f"ARGS [resume][{session}]" in self.screen("agent"):
                return
            time.sleep(0.05)
        self.fail(self.screen("agent"))

    def test_adopt(self):
        self.tmux("-f", "/dev/null", "new-session", "-d", "-s", "plain", "-c", str(self.root), "bash --norc --noprofile", server="plain")
        self.tmux("send-keys", "-t", "plain:", "SAY=Name TITLE=Name codex --model opus 'do not repeat'", "Enter", server="plain")
        self.tmux("split-window", "-t", "plain:", "bash --norc --noprofile", server="plain")
        time.sleep(0.5)
        self.tmux("send-keys", "-t", "plain:", f"{BINARY} adopt taken", "Enter", server="plain")
        config = self.home / ".config/mtxsave/projects/taken.conf"
        for _ in range(100):
            if config.exists():
                break
            time.sleep(0.05)
        self.assertRegex(config.read_text(), r"(?m)^pane = codex --model opus$")
        self.assertRegex((self.home / ".local/state/mtxsave/projects/taken/resurrect/last").read_text(), f"(?m):codex resume --model opus {UUID}$")


if __name__ == "__main__":
    unittest.main()
