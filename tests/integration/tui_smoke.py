#!/usr/bin/env python3
"""Drives the amux TUI through a pseudo-terminal and checks what it renders.

Usage: tui_smoke.py AMUX FAKE_AGENT
Needs the `pyte` package (a terminal emulator); exits 77 (skipped) without it.
"""
import os
import pty
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import fcntl
import time

try:
    import pyte
except ImportError:
    print("pyte not installed; skipping")
    sys.exit(77)

AMUX, FAKE = sys.argv[1], sys.argv[2]
ROWS, COLS = 36, 140

work = tempfile.mkdtemp()
env = dict(os.environ, XDG_RUNTIME_DIR=f"{work}/run", XDG_STATE_HOME=f"{work}/state", TERM="xterm-256color")
os.makedirs(env["XDG_RUNTIME_DIR"], mode=0o700)


def amux(*args):
    return subprocess.check_output([AMUX, *args], env=env, text=True).strip()


class Term:
    def __init__(self):
        self.screen = pyte.Screen(COLS, ROWS)
        self.stream = pyte.ByteStream(self.screen)
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execve(AMUX, [AMUX], env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))

    def pump(self, seconds=0.3):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.05)
            if r:
                try:
                    self.stream.feed(os.read(self.fd, 65536))
                except OSError:
                    return

    def text(self):
        return "\n".join(self.screen.display)

    def send(self, data, settle=0.4):
        os.write(self.fd, data.encode() if isinstance(data, str) else data)
        self.pump(settle)

    def wait_for(self, needle, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.2)
            if needle in self.text():
                return
        print(self.text())
        raise SystemExit(f"FAIL: '{needle}' never appeared")

    def assert_absent(self, needle):
        if needle in self.text():
            print(self.text())
            raise SystemExit(f"FAIL: '{needle}' should not be shown")


try:
    amux("daemon", "start")
    amux("topic", "new", "demo")
    asking = amux("new", "--topic", "demo", "--title", "asker", "please ask permission", "--", FAKE)
    amux("wait", asking, "--state", "awaiting_approval", "--timeout", "20")

    t = Term()
    print("== home view shows the approval, topic and header count")
    t.wait_for("NEEDS YOU: 1")
    t.wait_for("Run tests")
    t.wait_for("demo")
    t.wait_for("asker")

    print("== approve from the inbox")
    t.send("i")
    t.send("y", 1.5)
    t.wait_for("ready")  # the turn finished: a "ready" inbox item
    t.assert_absent("! approve")

    print("== launcher starts a custom ACP agent and opens its session")
    t.send("n")
    t.wait_for("New session")
    t.send("\x1b[C\x1b[C")  # Agent: claude -> gemini -> custom
    for _ in range(5):
        t.send("\t", 0.1)  # to Command
    t.send(FAKE)
    t.send("\t\t", 0.1)  # to Prompt
    t.send("hello from the launcher")
    t.send("\r", 1.0)
    t.wait_for("Working on: hello from the launcher")
    t.wait_for("turn ended")

    print("== composer sends a prompt")
    t.send("second prompt")
    t.send("\r", 1.0)
    t.wait_for("Working on: second prompt")

    print("== permission-mode picker (Alt+P) applies through ACP")
    t.send("\x1bp")
    t.wait_for("Permission mode")
    t.send("j")
    t.send("\r", 1.0)
    t.wait_for("permission mode: plan")
    t.wait_for("mode plan")

    print("== Esc goes home; Ctrl+K jumps back to the first session")
    t.send("\x1b", 0.8)
    t.wait_for("SESSIONS")
    t.send("\x0b")
    t.wait_for("Jump to")
    t.send("asker")
    t.send("\r", 1.0)
    t.wait_for("approved: allow")

    print("== search finds text in transcripts")
    t.send("\x1b", 0.8)
    t.send("/")
    t.send("second prompt", 1.0)
    t.wait_for("Search history")
    t.wait_for("Working on: second prompt")
    t.send("\x1b", 0.5)

    print("== stop and revive from the home view")
    t.send("\x0b")
    t.send("asker")
    t.send("\r", 1.0)
    t.send("\x18", 1.5)  # Ctrl+X stops
    t.wait_for("Ctrl+R revives")
    t.send("\x12", 1.5)  # Ctrl+R revives
    t.wait_for("revived")

    print("== q quits and agents keep running")
    t.send("\x1b", 0.5)
    t.send("q", 1.0)
    _, status = os.waitpid(t.pid, 0)
    if status != 0:
        raise SystemExit(f"FAIL: TUI exited with status {status}")
    live = amux("ls")
    if "launcher" not in live and "fake_acp_agent" not in live:
        print(live)
        raise SystemExit("FAIL: agents did not survive quitting the UI")
    print("PASS")
finally:
    subprocess.call([AMUX, "daemon", "stop"], env=env)
    # Kill every process (shims and agents) started for this test's directory.
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/environ", "rb") as f:
                if work.encode() in f.read():
                    os.kill(int(pid), 9)
        except (OSError, ProcessLookupError):
            pass
    shutil.rmtree(work, ignore_errors=True)
