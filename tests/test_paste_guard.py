#!/usr/bin/env python3
"""Unit and integration tests for termux-paste-guard."""

from __future__ import annotations

import fcntl
import os
import pty
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SRC_C = REPO_ROOT / "src" / "termux_paste_guard.c"
INSTALL_SH = REPO_ROOT / "scripts" / "install.sh"

MOCK_CHILD_PY = r"""
import fcntl, os, select, signal, struct, sys, termios, tty

mode = sys.argv[1]
out_path = sys.argv[2]

if mode == "exit42":
    sys.exit(42)

orig = termios.tcgetattr(0)
tty.setraw(0)
def on_winch(signum, frame):
    ws = fcntl.ioctl(0, termios.TIOCGWINSZ, b"\x00" * 8)
    r, c, _, _ = struct.unpack("HHHH", ws)
    os.write(1, f"WINCH:{r}x{c}\n".encode())
signal.signal(signal.SIGWINCH, on_winch)

try:
    if mode == "bp_plain":
        os.write(1, b"\x1b[?2004hREADY\n")
    elif mode == "bp_combined":
        os.write(1, b"\x1b[?1004;2004;25hREADY\n")
    elif mode == "bp_split":
        os.write(1, b"\x1b[?20")
        os.write(1, b"04hREADY\n")
    elif mode == "bp_off":
        os.write(1, b"READY\n")
    elif mode == "bp_toggle_off":
        os.write(1, b"\x1b[?2004hREADY\n")
    elif mode == "stress":
        os.write(1, b"\x1b[?2004hREADY\n")
    else:
        os.write(1, b"\x1b[?2004hREADY\n")

    captured = bytearray()
    toggled = False
    while True:
        r, _, _ = select.select([0], [], [], 2.0)
        if not r:
            break
        chunk = os.read(0, 8192)
        if not chunk:
            break
        if mode == "stress":
            # Echo noisy output back while receiving a large paste to test deadlock resistance.
            os.write(1, b"." * min(len(chunk), 512))
        if b"\x04" in chunk:
            idx = chunk.index(b"\x04")
            captured.extend(chunk[:idx])
            break
        captured.extend(chunk)
        if mode == "bp_toggle_off" and not toggled and b"TOGGLE" in captured:
            toggled = True
            os.write(1, b"\x1b[?2004lOFF\n")
finally:
    termios.tcsetattr(0, termios.TCSADRAIN, orig)
    with open(out_path, "wb") as f:
        f.write(captured)
"""


class PasteGuardTest(unittest.TestCase):
    tmpdir: Path
    guard_bin: Path
    mock_child: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls.tmpdir = Path(tempfile.mkdtemp(prefix="test_termux_paste_guard_"))
        cls.guard_bin = cls.tmpdir / "termux-paste-guard"
        cls.mock_child = cls.tmpdir / "mock_child.py"
        cls.mock_child.write_text(MOCK_CHILD_PY, encoding="utf-8")

        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not cc:
            raise unittest.SkipTest("No C compiler available")
        res = subprocess.run(
            [cc, "-O2", "-std=c11", "-Wall", "-Wextra", "-Werror", str(SRC_C), "-o", str(cls.guard_bin)],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            raise AssertionError(f"Compile failed ({cc}):\n{res.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmpdir, ignore_errors=True)

    def run_mock(
        self,
        mode: str,
        actions: list[tuple[float, bytes | tuple[str, int, int]]],
        cr_defer_ms: int = 40,
        paste_idle_ms: int = 100,
        extra_env: dict[str, str] | None = None,
    ) -> tuple[bytes, bytes, int]:
        out_path = self.tmpdir / f"cap_{mode}_{time.time_ns()}.bin"
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
        env = os.environ.copy()
        env.pop("TERMUX_PASTE_GUARD_ACTIVE", None)
        env.pop("TERMUX_PASTE_GUARD_DISABLE", None)
        env["TERMUX_PASTE_GUARD_CR_DEFER_MS"] = str(cr_defer_ms)
        env["TERMUX_PASTE_GUARD_PASTE_IDLE_MS"] = str(paste_idle_ms)
        if extra_env:
            env.update(extra_env)

        proc = subprocess.Popen(
            [str(self.guard_bin), "--", sys.executable, str(self.mock_child), mode, str(out_path)],
            stdin=slave,
            stdout=slave,
            stderr=slave,
            env=env,
            close_fds=True,
            preexec_fn=os.setsid,
        )
        os.close(slave)

        stdout_buf = bytearray()

        def drain(dur: float, wait_for: bytes | None = None) -> None:
            t0 = time.monotonic()
            while time.monotonic() - t0 < dur:
                if wait_for and wait_for in stdout_buf:
                    return
                r, _, _ = select.select([master], [], [], 0.01)
                if r:
                    try:
                        c = os.read(master, 16384)
                        if not c:
                            return
                        stdout_buf.extend(c)
                    except OSError:
                        return

        if mode != "exit42":
            drain(1.5, wait_for=b"READY\n")
            self.assertIn(b"READY\n", stdout_buf, f"mock child not ready: {stdout_buf!r}")

            for delay, item in actions:
                if delay > 0:
                    drain(delay)
                if isinstance(item, bytes):
                    # Write in chunks while draining stdout to mirror a real terminal emulator.
                    off = 0
                    while off < len(item):
                        _, w, _ = select.select([], [master], [], 0.05)
                        if w:
                            n = os.write(master, item[off : off + 4096])
                            off += n
                        r, _, _ = select.select([master], [], [], 0.0)
                        if r:
                            try:
                                c = os.read(master, 16384)
                                if c:
                                    stdout_buf.extend(c)
                            except OSError:
                                break
                else:
                    kind, rows, cols = item
                    if kind == "resize":
                        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
                        os.killpg(proc.pid, signal.SIGWINCH)
            drain(0.25)
            os.write(master, b"\x04")

        drain(1.0)
        rc = proc.wait(timeout=3)
        os.close(master)
        captured = out_path.read_bytes() if out_path.exists() else b""
        return captured, bytes(stdout_buf), rc

    def test_cli_help_and_version(self) -> None:
        h = subprocess.run([str(self.guard_bin), "--help"], capture_output=True, text=True)
        self.assertEqual(h.returncode, 0)
        self.assertIn("TERMUX_PASTE_GUARD_CR_DEFER_MS", h.stdout)

        v = subprocess.run([str(self.guard_bin), "--version"], capture_output=True, text=True)
        self.assertEqual(v.returncode, 0)
        self.assertTrue(v.stdout.startswith("termux-paste-guard "))

    def test_manual_enter_and_extra_key_macros_preserved(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [
            (0.0, b"/clear\r"),
            (0.12, b"/model\r"),
        ])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"/clear\r/model\r")

    def test_real_bracketed_paste_untouched_even_when_split(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [
            (0.0, b"\x1b[20"),
            (0.02, b"0~line1\rline2\r"),
            (0.06, b"line3\x1b[20"),
            (0.02, b"1~"),
        ])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"\x1b[200~line1\rline2\rline3\x1b[201~")

    def test_unbracketed_single_write_multiline_wrapped(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [
            (0.0, b"line1\rline2\rline3"),
        ])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"line1\x1b[200~\rline2\rline3\x1b[201~")

    def test_unbracketed_char_by_char_multilingual_wrapped(self) -> None:
        text = "멀티라인 테스트\rhttps://example.com/post/1\r\r複数行テスト 🎉\r> quoted line"
        actions: list[tuple[float, bytes | tuple[str, int, int]]] = [
            (0.002 if i > 0 else 0.0, ch.encode("utf-8"))
            for i, ch in enumerate(text)
        ]
        cap, _, rc = self.run_mock("bp_plain", actions)
        self.assertEqual(rc, 0)
        expected = (
            "멀티라인 테스트".encode("utf-8")
            + b"\x1b[200~"
            + "\rhttps://example.com/post/1\r\r複数行テスト 🎉\r> quoted line".encode("utf-8")
            + b"\x1b[201~"
        )
        self.assertEqual(cap, expected)

    def test_trailing_cr_in_multiline_paste_stays_bracketed(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [
            (0.0, b"first\rsecond\r"),
            (0.20, b"\r"),
        ])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"first\x1b[200~\rsecond\r\x1b[201~\r")

    def test_crlf_normalized_inside_synthetic_paste(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [
            (0.0, b"line1\r\nline2\r\nline3"),
        ])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"line1\x1b[200~\rline2\rline3\x1b[201~")

    def test_combined_and_split_decset_2004(self) -> None:
        for mode in ("bp_combined", "bp_split"):
            with self.subTest(mode=mode):
                cap, _, rc = self.run_mock(mode, [(0.0, b"a\rb\rc")])
                self.assertEqual(rc, 0)
                self.assertEqual(cap, b"a\x1b[200~\rb\rc\x1b[201~")

    def test_passthrough_when_bp_disabled_or_toggled_off(self) -> None:
        cap, _, rc = self.run_mock("bp_off", [(0.0, b"a\rb\rc")])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"a\rb\rc")

        cap2, out2, rc2 = self.run_mock("bp_toggle_off", [
            (0.0, b"TOGGLE"),
            (0.15, b"a\rb\rc"),
        ])
        self.assertEqual(rc2, 0)
        self.assertIn(b"OFF\n", out2)
        self.assertEqual(cap2, b"TOGGLEa\rb\rc")

    def test_esc_and_ctrl_c_interrupt_cleanly(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [
            (0.0, b"cmd\r"),
            (0.01, b"\x1b"),
        ])
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"cmd\r\x1b")

        cap2, _, rc2 = self.run_mock("bp_plain", [
            (0.0, b"a\rb"),
            (0.01, b"\x1b"),
        ])
        self.assertEqual(rc2, 0)
        self.assertEqual(cap2, b"a\x1b[200~\rb\x1b[201~\x1b")

    def test_sigwinch_and_exit_code_propagation(self) -> None:
        _, out, rc = self.run_mock("bp_plain", [
            (0.05, ("resize", 40, 120)),
            (0.10, b"x"),
        ])
        self.assertEqual(rc, 0)
        self.assertIn(b"WINCH:40x120\n", out)

        _, _, rc42 = self.run_mock("exit42", [])
        self.assertEqual(rc42, 42)

    def test_large_32kb_paste_no_deadlock(self) -> None:
        lines = [f"line-{i:04d} payload-0123456789abcdef" for i in range(900)]
        payload = "\r".join(lines).encode("utf-8")
        self.assertGreater(len(payload), 30000)
        cap, _, rc = self.run_mock("stress", [(0.0, payload)], paste_idle_ms=120)
        self.assertEqual(rc, 0)
        first = lines[0].encode("utf-8")
        rest = ("\r" + "\r".join(lines[1:])).encode("utf-8")
        self.assertEqual(cap, first + b"\x1b[200~" + rest + b"\x1b[201~")

    def test_disable_and_active_env_bypass(self) -> None:
        cap, _, rc = self.run_mock("bp_plain", [(0.0, b"a\rb\rc")], extra_env={"TERMUX_PASTE_GUARD_DISABLE": "1"})
        self.assertEqual(rc, 0)
        self.assertEqual(cap, b"a\rb\rc")

        cap2, _, rc2 = self.run_mock("bp_plain", [(0.0, b"a\rb\rc")], extra_env={"TERMUX_PASTE_GUARD_ACTIVE": "1"})
        self.assertEqual(rc2, 0)
        self.assertEqual(cap2, b"a\rb\rc")

    def test_install_script_wrap_and_uninstall(self) -> None:
        fake_root = self.tmpdir / "install_test"
        fake_real_dir = fake_root / "real_bin"
        bin_dir = fake_root / "bin"
        shim_dir = fake_root / "shims"
        fake_real_dir.mkdir(parents=True)

        fake_agy = fake_real_dir / "agy"
        fake_agy.write_text("#!/bin/sh\nprintf 'FAKE_AGY:%s\\n' \"$*\"\n", encoding="utf-8")
        fake_agy.chmod(0o755)

        fake_pi = fake_real_dir / "pi"
        fake_pi.write_text("#!/bin/sh\nprintf 'FAKE_PI:%s\\n' \"$*\"\n", encoding="utf-8")
        fake_pi.chmod(0o755)

        env = os.environ.copy()
        env["PATH"] = f"{shim_dir}:{fake_real_dir}:{env['PATH']}"

        res = subprocess.run(
            ["sh", str(INSTALL_SH), "--bin-dir", str(bin_dir), "--shim-dir", str(shim_dir),
             "--wrap", "agy", "--wrap", "pi"],
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertTrue((bin_dir / "termux-paste-guard").exists())
        self.assertTrue((shim_dir / "agy").exists())
        self.assertTrue((shim_dir / "pi").exists())

        # Non-TTY bypass
        out = subprocess.run([str(shim_dir / "agy"), "--version"], env=env, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0)
        self.assertEqual(out.stdout.strip(), "FAKE_AGY:--version")

        out = subprocess.run([str(shim_dir / "pi"), "--list-models"], env=env, capture_output=True, text=True)
        self.assertEqual(out.returncode, 0)
        self.assertEqual(out.stdout.strip(), "FAKE_PI:--list-models")

        # Interactive TTY: pi subcommands / headless flags bypass, TUI run is wrapped.
        fake_guard = fake_root / "fake_guard.sh"
        fake_guard.write_text("#!/bin/sh\nprintf 'GUARD_CALLED:%s\\n' \"$*\"\n", encoding="utf-8")
        fake_guard.chmod(0o755)
        env_guard = env.copy()
        env_guard["TERMUX_PASTE_GUARD_BIN"] = str(fake_guard)

        def run_tty(argv: list[str]) -> str:
            master, slave = pty.openpty()
            proc = subprocess.Popen(argv, stdin=slave, stdout=slave, stderr=slave, env=env_guard, close_fds=True)
            os.close(slave)
            data = bytearray()
            try:
                while True:
                    ready, _, _ = select.select([master], [], [], 0.2)
                    if ready:
                        try:
                            chunk = os.read(master, 4096)
                        except OSError:
                            break
                        if not chunk:
                            break
                        data.extend(chunk)
                    elif proc.poll() is not None:
                        break
            finally:
                os.close(master)
                proc.wait(timeout=5)
            return data.decode("utf-8", "replace")

        self.assertIn("FAKE_PI:auth status", run_tty([str(shim_dir / "pi"), "auth", "status"]))
        self.assertIn("FAKE_PI:--mode json", run_tty([str(shim_dir / "pi"), "--mode", "json"]))
        self.assertIn("GUARD_CALLED:", run_tty([str(shim_dir / "pi")]))

        # Self-exec guard
        env_self = env.copy()
        env_self["TERMUX_PASTE_GUARD_REAL_BIN"] = str(shim_dir / "agy")
        self_res = subprocess.run([str(shim_dir / "agy")], env=env_self, capture_output=True, text=True, timeout=5)
        self.assertEqual(self_res.returncode, 127)
        self.assertIn("refusing self-exec", self_res.stderr)

        # Uninstall
        un = subprocess.run(
            ["sh", str(INSTALL_SH), "--uninstall", "--bin-dir", str(bin_dir), "--shim-dir", str(shim_dir),
             "--wrap", "agy", "--wrap", "pi"],
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(un.returncode, 0, un.stderr)
        self.assertFalse((bin_dir / "termux-paste-guard").exists())
        self.assertFalse((shim_dir / "agy").exists())
        self.assertFalse((shim_dir / "pi").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
