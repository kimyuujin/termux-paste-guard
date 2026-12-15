# termux-paste-guard

[한국어 문서 (README.ko.md)](README.ko.md)

A tiny, zero-dependency C11 PTY wrapper that stops multiline clipboard pastes from auto-submitting mid-paste in **Termux** TUI apps (such as Antigravity CLI `agy`, Codex CLI, Pi `pi`, and other interactive terminal agents).

Works on both **native Termux (Android/clang)** and **Termux PRoot Linux (`proot-distro`)**.

---

## Why this happens

Termux has two completely different paste code paths:

```text
1) Termux native Paste (long-press → Paste, Ctrl+Alt+V, extra-keys PASTE)
   → TerminalEmulator.paste()
   → wraps payload in Bracketed Paste (\x1b[200~ ... \x1b[201~) when DECSET 2004 is enabled
   → TUI inserts all lines safely without submitting

2) Android keyboard clipboard bar (Samsung Keyboard / Gboard) or Termux text-input bar
   → InputConnection.commitText()
   → TerminalView.sendTextToTerminal() → inputCodePoint()
   → streams raw characters one-by-one with bare CR (\r) and NO \x1b[200~..\x1b[201~ markers
   → TUI treats raw \r as Enter and immediately submits fragments mid-paste
```

Source references in [`termux/termux-app`](https://github.com/termux/termux-app):
- [`TerminalEmulator.java` (`paste`)](https://github.com/termux/termux-app/blob/master/terminal-emulator/src/main/java/com/termux/terminal/TerminalEmulator.java)
- [`TerminalView.java` (`commitText` / `sendTextToTerminal`)](https://github.com/termux/termux-app/blob/master/terminal-view/src/main/java/com/termux/view/TerminalView.java)

---

## Two ways to fix it (use either or both)

### Option 1: Zero-compile fix — add Termux's native `PASTE` key

If you want a quick config-only fix, add Termux's built-in `PASTE` button to `~/.termux/termux.properties` (either directly or as a swipe-up popup on an existing key such as `SPACE`):

```properties
# Example: swipe up on SPC to trigger native bracketed Paste
extra-keys = [[..., {key: 'SPACE', display: 'SPC', popup: {key: 'PASTE', display: 'PASTE'}}]]
```

Then reload settings:

```sh
termux-reload-settings
```

Unlike the Android keyboard clipboard bar, Termux's `PASTE` extra key calls `TerminalEmulator.paste()` directly and always emits `\x1b[200~ ... \x1b[201~`.

### Option 2: Automatic protection for Android keyboard muscle memory — `termux-paste-guard`

If you habitually tap the **Samsung Keyboard / Gboard clipboard bar**, `termux-paste-guard` transparently protects any TUI without requiring you to change how you paste.

#### Install

Prerequisites: a C11 compiler (`pkg install clang` on native Termux, or `apt install gcc` in PRoot Ubuntu).

```sh
git clone https://github.com/kimyuujin/termux-paste-guard.git
cd termux-paste-guard

# Build & install the binary only
sh scripts/install.sh

# Or build & also install transparent shims (repeatable: --wrap agy --wrap codex --wrap pi)
sh scripts/install.sh --wrap agy --wrap pi
```

If you used `--wrap`, add the shim directory printed at the end to the front of your `PATH` (in `~/.bashrc` or `~/.profile`):

```sh
export PATH="$HOME/.local/share/termux-paste-guard/shims:$PATH"
```

After reopening your shell (or `source ~/.bashrc`), running `agy` or `pi` automatically runs through `termux-paste-guard` for interactive TUI sessions while bypassing it for non-interactive commands (`agy -p`, `agy update`, `pi -p`, `pi --list-models`, `pi auth`, `pi update`, `pi --mode json`, pipes, etc.).

#### Direct usage (without shims)

```sh
termux-paste-guard agy
termux-paste-guard codex
termux-paste-guard pi
termux-paste-guard -- your-tui-app --flag
```

---

## How it works

`termux-paste-guard` runs `<command>` inside a PTY and operates a minimal state machine only while the child has **DECSET 2004** (`\x1b[?2004h`, including combined `CSI ? ...;2004;... h/l`) enabled:

1. **Zero latency for normal typing and real bracketed paste**: Every byte except bare `\r` passes straight through (`0ms`). Real `\x1b[200~ ... \x1b[201~` sequences from Termux Paste / SSH / tmux pass through untouched.
2. **Deferred CR detection (`60ms`)**: A bare `\r` outside bracketed paste is held for up to `60ms`:
   - If nothing follows (manual `Enter`, or Termux extra-keys macros like `/clear ENTER`), the bare `\r` is forwarded normally.
   - If printable ASCII, UTF-8 bytes, `\r`, `\n`, or `\t` arrive within `60ms` (or are already present in the same `read()` buffer), `termux-paste-guard` emits `\x1b[200~`, forwards the `\r` and burst (normalizing CRLF → CR), and keeps synthetic paste open until stdin is quiet for `150ms`, then emits `\x1b[201~`.
   - If `Ctrl+C`, `Ctrl+D`, `Esc`, or another control byte arrives, the pending `\r` is flushed raw (or synthetic paste is closed cleanly) before forwarding the control key.
3. **Deadlock-free & signal-safe**: Non-blocking dynamic write queue to the PTY master (tested with 32KB simultaneous I/O bursts) and an async-signal-safe self-pipe forwarding `SIGWINCH`, `SIGCHLD`, `SIGINT`, `SIGTERM`, `SIGHUP`, and `SIGQUIT`.

> **Note on single-line text with a trailing newline:** Because a single line ending in `\r` with no following text is wire-identical to typing a line and pressing Enter (or running a Termux macro like `/clear ENTER`), `termux-paste-guard` intentionally lets that `\r` pass. Use Termux's native `PASTE` key (Option 1) when pasting single lines with trailing newlines.

---

## Configuration & Bypass

| Environment Variable | Default | Description |
| --- | --- | --- |
| `TERMUX_PASTE_GUARD_DISABLE=1` | unset | Bypass wrapper completely for one invocation (`TERMUX_PASTE_GUARD_DISABLE=1 agy`) |
| `TERMUX_PASTE_GUARD_CR_DEFER_MS` | `60` | Raw `\r` hold window in ms (`5..500`) |
| `TERMUX_PASTE_GUARD_PASTE_IDLE_MS` | `150` | Idle window in ms before emitting `\x1b[201~` (`20..2000`) |

---

## Testing & Uninstall

```sh
# Build and run the full test suite (stdlib Python 3 only)
make test

# Uninstall
sh scripts/install.sh --uninstall --wrap agy --wrap pi
```

## Privacy & Security

- Single self-contained C11 source file ([`src/termux_paste_guard.c`](src/termux_paste_guard.c)), zero external dependencies.
- Makes zero network calls, writes zero log files, and never inspects or stores clipboard/prompt contents beyond in-memory PTY forwarding.

## License

[MIT](LICENSE)
