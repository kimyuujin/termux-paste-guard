# termux-paste-guard

[English README](README.md)

**Termux**에서 Antigravity CLI(`agy`), Codex CLI, Pi(`pi`) 같은 대화형 TUI 앱에 여러 줄 텍스트를 붙여넣을 때 중간에 잘려 자동 전송되는 문제를 막아 주는 경량 C11 PTY 래퍼입니다.

**네이티브 Termux(Android/clang)**와 **Termux PRoot Linux(`proot-distro`)** 양쪽에서 모두 동작합니다.

---

## 왜 이런 문제가 생기나

Termux에는 붙여넣기 경로가 두 갈래 있습니다.

```text
1) Termux 자체 Paste (화면 길게 누르기 → Paste, Ctrl+Alt+V, extra-keys PASTE 버튼)
   → TerminalEmulator.paste()
   → DECSET 2004가 켜져 있으면 \x1b[200~ ... \x1b[201~ (Bracketed Paste)로 감싸 전송
   → TUI 입력창에 여러 줄이 안전하게 들어감

2) 안드로이드 키보드 클립보드 바(삼성 키보드·Gboard) 또는 Termux 하단 보조 텍스트 입력창
   → InputConnection.commitText()
   → TerminalView.sendTextToTerminal() → inputCodePoint()
   → 브래킷 마커 없이 문자 단위로 raw CR(\r)을 흘려 보냄
   → TUI가 raw \r을 Enter(전송)로 해석해 붙여넣기 도중 조각조각 즉시 전송
```

관련 Termux 원본 코드([`termux/termux-app`](https://github.com/termux/termux-app)):
- [`TerminalEmulator.java` (`paste`)](https://github.com/termux/termux-app/blob/master/terminal-emulator/src/main/java/com/termux/terminal/TerminalEmulator.java)
- [`TerminalView.java` (`commitText` / `sendTextToTerminal`)](https://github.com/termux/termux-app/blob/master/terminal-view/src/main/java/com/termux/view/TerminalView.java)

---

## 해결 방법 (둘 중 하나 또는 함께 사용)

### 방법 1: 컴파일 없이 Termux 기본 `PASTE` 키 추가

`~/.termux/termux.properties`의 `extra-keys`에 Termux 내장 `PASTE` 키(또는 기존 키의 위로 스와이프 팝업)를 넣으면 항상 Bracketed Paste로 안전하게 붙여넣을 수 있습니다.

```properties
# 예: SPC 키를 위로 스와이프하면 네이티브 Bracketed Paste 실행
extra-keys = [[..., {key: 'SPACE', display: 'SPC', popup: {key: 'PASTE', display: 'PASTE'}}]]
```

적용:

```sh
termux-reload-settings
```

### 방법 2: 안드로이드 키보드 클립보드 습관까지 자동 방어 — `termux-paste-guard`

삼성 키보드나 Gboard 클립보드 바를 무의식적으로 눌러도 중간 전송이 일어나지 않게 하려면 `termux-paste-guard`를 설치합니다.

#### 설치

필요 도구: C11 컴파일러 (네이티브 Termux는 `pkg install clang`, PRoot Ubuntu는 `apt install gcc`).

```sh
git clone https://github.com/kimyuujin/termux-paste-guard.git
cd termux-paste-guard

# 바이너리만 설치
sh scripts/install.sh

# 바이너리 + 투명 심(shim) 함께 설치 (여러 CLI 지정 가능: --wrap agy --wrap codex --wrap pi)
sh scripts/install.sh --wrap agy --wrap pi
```

`--wrap`을 썼다면 안내에 따라 심 디렉터리를 `~/.bashrc`(또는 `~/.profile`)의 `PATH` 맨 앞에 추가합니다.

```sh
export PATH="$HOME/.local/share/termux-paste-guard/shims:$PATH"
```

새 셸을 열면(또는 `source ~/.bashrc`) 대화형 `agy`·`pi` 실행 시 자동으로 래퍼가 적용되며, 비대화형 명령(`agy -p`, `agy update`, `pi -p`, `pi --list-models`, `pi auth`, `pi update`, `pi --mode json`, 파이프 등)은 자동으로 우회합니다.

#### 심 없이 직접 실행

```sh
termux-paste-guard agy
termux-paste-guard codex
termux-paste-guard pi
termux-paste-guard -- <명령어> [인자...]
```

---

## 동작 원리

자식 프로세스가 **DECSET 2004**(`\x1b[?2004h`, 복합 `CSI ? ...;2004;... h/l` 포함)를 켠 동안에만 입력 필터가 개입합니다.

1. **일반 타이핑·실제 Bracketed Paste 지연 0ms**: `\r` 이외 모든 바이트와 Termux 자체 Paste·SSH·tmux의 `\x1b[200~ … \x1b[201~`는 즉시 그대로 통과합니다.
2. **raw `\r` 보류 판별(`60ms`)**: 브래킷 밖 raw `\r`만 최대 `60ms` 대기합니다.
   - 후속 문자가 없으면(수동 `Enter`, `/clear ENTER` 같은 Termux 매크로) raw `\r`을 그대로 전송합니다.
   - `60ms` 안에 인쇄 가능한 문자·UTF-8·`\r`·`\n`·`\t`가 이어지면(또는 같은 `read()` 버퍼에 함께 들어왔으면) `\x1b[200~`로 감싸기 시작하고, 입력이 `150ms` 멈출 때 `\x1b[201~`로 닫습니다(CRLF → CR 정규화 포함).
   - `Ctrl+C`, `Ctrl+D`, `Esc` 같은 제어 문자가 오면 보류 중인 `\r`을 바로 내보내거나 합성 페이스트를 즉시 닫고 제어 키를 전달합니다.
3. **교착 방지·시그널 전달**: PTY 마스터 논블로킹 쓰기 큐(32KB 동시 입출력 스트레스 테스트 포함)와 self-pipe 기반 `SIGWINCH`·`SIGCHLD`·`SIGINT`·`SIGTERM`·`SIGHUP`·`SIGQUIT` 전달.

> **한 줄 끝에만 개행이 붙은 텍스트**: 뒤에 이어지는 줄이 없는 `문장\r`은 수동 Enter나 Termux 매크로(`/clear ENTER`)와 바이트 수준에서 구분할 수 없어 그대로 전송합니다. 이런 경우는 방법 1의 Termux `PASTE` 키를 쓰세요.

---

## 환경 변수 및 우회·제거

| 환경 변수 | 기본값 | 설명 |
| --- | --- | --- |
| `TERMUX_PASTE_GUARD_DISABLE=1` | 미설정 | 1회성 즉시 우회 (`TERMUX_PASTE_GUARD_DISABLE=1 agy`) |
| `TERMUX_PASTE_GUARD_CR_DEFER_MS` | `60` | raw `\r` 보류 시간(ms, `5..500`) |
| `TERMUX_PASTE_GUARD_PASTE_IDLE_MS` | `150` | 합성 페이스트 종료 유휴 시간(ms, `20..2000`) |

```sh
# 테스트 실행 (Python 3 표준 라이브러리만 사용)
make test

# 제거
sh scripts/install.sh --uninstall --wrap agy --wrap pi
```

## 라이선스

[MIT](LICENSE)
