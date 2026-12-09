/*
 * termux_paste_guard.c — Transparent PTY bracketed-paste coalescing wrapper for Termux.
 *
 * Problem:
 *   Termux's native Paste (long-press -> Paste, Ctrl+Alt+V, extra-keys PASTE) calls
 *   TerminalEmulator.paste(), which wraps clipboard text in Bracketed Paste markers
 *   (\x1b[200~ ... \x1b[201~) when DECSET 2004 (\x1b[?2004h) is enabled.
 *   However, Android IME clipboard pasting (Samsung Keyboard / Gboard toolbar) and
 *   Termux's text-input bar call InputConnection.commitText() ->
 *   TerminalView.sendTextToTerminal() -> inputCodePoint(), streaming raw characters
 *   one-by-one with bare CR (\r) and NO bracketed-paste markers.
 *   TUI CLIs (such as Antigravity CLI `agy`, Codex, and others) that treat raw CR
 *   outside bracketed paste as Submit immediately send each fragment mid-paste.
 *
 * Solution:
 *   1. Tracks child stdout for DECSET/DECRST 2004 (\x1b[?2004h / \x1b[?2004l, including
 *      combined CSI ? ...;2004;... h/l sequences across arbitrary chunk boundaries).
 *   2. Tracks stdin for real bracketed paste (\x1b[200~ ... \x1b[201~) and passes it
 *      through untouched with zero added latency.
 *   3. While DECSET 2004 is enabled and NOT inside a real bracketed paste:
 *      - All bytes other than CR (\r) are forwarded immediately (0ms latency).
 *      - A raw CR (\r) is deferred for up to CR_DEFER_MS (default 60ms).
 *        * If stdin stays quiet (manual Enter or Termux extra-key macros such as
 *          `/clear ENTER`), the bare CR is forwarded normally.
 *        * If printable / UTF-8 / CR / LF / TAB bytes arrive within CR_DEFER_MS (or
 *          already follow in the same read() buffer), the burst is wrapped in
 *          \x1b[200~ ... \x1b[201~ until stdin is idle for PASTE_IDLE_MS (default 150ms).
 *        * If Ctrl+C / Ctrl+D / ESC / other control chars arrive, the pending CR is
 *          flushed raw and the control byte is forwarded immediately.
 *   4. Uses non-blocking writes on the PTY master with a dynamic queue to prevent
 *      deadlocks on large pastes, and an async-signal-safe self-pipe for SIGWINCH,
 *      SIGCHLD, SIGINT, SIGTERM, SIGHUP, and SIGQUIT.
 *
 * License: MIT
 */

#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define TERMUX_PASTE_GUARD_VERSION "0.1.0"

static int sig_pipe[2] = {-1, -1};

static void signal_handler(int signo) {
    int saved = errno;
    unsigned char b = (unsigned char)signo;
    if (sig_pipe[1] >= 0) {
        ssize_t r = write(sig_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int env_ms2(const char *primary, const char *fallback, int def_val, int min_val, int max_val) {
    const char *s = getenv(primary);
    if ((!s || !*s) && fallback) s = getenv(fallback);
    if (!s || !*s) return def_val;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end != '\0') return def_val;
    if (v < min_val) v = min_val;
    if (v > max_val) v = max_val;
    return (int)v;
}

static bool env_truthy(const char *name) {
    const char *s = getenv(name);
    if (!s || !*s) return false;
    return strcmp(s, "1") == 0 || strcmp(s, "true") == 0 || strcmp(s, "TRUE") == 0 || strcmp(s, "yes") == 0;
}

static int set_cloexec_nonblock(int fd) {
    int fdf = fcntl(fd, F_GETFD, 0);
    if (fdf < 0 || fcntl(fd, F_SETFD, fdf | FD_CLOEXEC) < 0) return -1;
    int flf = fcntl(fd, F_GETFL, 0);
    if (flf < 0 || fcntl(fd, F_SETFL, flf | O_NONBLOCK) < 0) return -1;
    return 0;
}

/* Growable FIFO byte queue for non-blocking writes to the child PTY master. */
typedef struct {
    uint8_t *data;
    size_t head;
    size_t tail;
    size_t cap;
} ByteQueue;

static void q_free(ByteQueue *q) {
    free(q->data);
    q->data = NULL;
    q->head = q->tail = q->cap = 0;
}

static size_t q_len(const ByteQueue *q) {
    return q->tail - q->head;
}

static bool q_push(ByteQueue *q, const void *src, size_t n) {
    if (n == 0) return true;
    size_t len = q->tail - q->head;
    if (q->head > 0 && (len == 0 || q->tail + n > q->cap)) {
        if (len > 0) memmove(q->data, q->data + q->head, len);
        q->head = 0;
        q->tail = len;
    }
    if (q->tail + n > q->cap) {
        size_t new_cap = q->cap ? q->cap : 4096;
        while (new_cap < q->tail + n) {
            if (new_cap > ((size_t)1 << 28)) return false;
            new_cap *= 2;
        }
        uint8_t *nd = realloc(q->data, new_cap);
        if (!nd) return false;
        q->data = nd;
        q->cap = new_cap;
    }
    memcpy(q->data + q->tail, src, n);
    q->tail += n;
    return true;
}

static void q_flush_nonblock(ByteQueue *q, int fd) {
    while (q->head < q->tail) {
        ssize_t w = write(fd, q->data + q->head, q->tail - q->head);
        if (w > 0) {
            q->head += (size_t)w;
            if (q->head == q->tail) q->head = q->tail = 0;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break; /* EAGAIN / EWOULDBLOCK or closed PTY */
        }
    }
}

static void write_all_stdout(const uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(STDOUT_FILENO, buf + off, n - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

/* Tracks child stdout for DECSET/DECRST 2004 (including combined CSI ? ...;2004;... h/l). */
typedef enum {
    OUT_GROUND = 0,
    OUT_ESC,
    OUT_CSI,
    OUT_CSI_PRIV
} OutScanState;

typedef struct {
    OutScanState st;
    int cur_param;
    bool has_param;
    bool saw_2004;
    bool bp_enabled;
} OutScanner;

static bool out_scanner_feed(OutScanner *sc, const uint8_t *buf, size_t n, bool *turned_off) {
    *turned_off = false;
    bool prev = sc->bp_enabled;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = buf[i];
        switch (sc->st) {
            case OUT_GROUND:
                if (c == 0x1b) sc->st = OUT_ESC;
                break;
            case OUT_ESC:
                if (c == '[') sc->st = OUT_CSI;
                else if (c == 0x1b) sc->st = OUT_ESC;
                else sc->st = OUT_GROUND;
                break;
            case OUT_CSI:
                if (c == '?') {
                    sc->st = OUT_CSI_PRIV;
                    sc->cur_param = 0;
                    sc->has_param = false;
                    sc->saw_2004 = false;
                } else if (c == 0x1b) {
                    sc->st = OUT_ESC;
                } else {
                    sc->st = OUT_GROUND;
                }
                break;
            case OUT_CSI_PRIV:
                if (c >= '0' && c <= '9') {
                    if (sc->cur_param < 100000) sc->cur_param = sc->cur_param * 10 + (c - '0');
                    sc->has_param = true;
                } else if (c == ';') {
                    if (sc->has_param && sc->cur_param == 2004) sc->saw_2004 = true;
                    sc->cur_param = 0;
                    sc->has_param = false;
                } else if (c == 'h' || c == 'l') {
                    if (sc->has_param && sc->cur_param == 2004) sc->saw_2004 = true;
                    if (sc->saw_2004) {
                        bool next = (c == 'h');
                        if (sc->bp_enabled && !next) *turned_off = true;
                        sc->bp_enabled = next;
                    }
                    sc->st = OUT_GROUND;
                } else if (c == 0x1b) {
                    sc->st = OUT_ESC;
                } else {
                    sc->st = OUT_GROUND;
                }
                break;
        }
    }
    return prev != sc->bp_enabled;
}

/* Rolling 6-byte suffix window detecting real bracketed paste markers (\x1b[200~ / \x1b[201~). */
typedef struct {
    uint8_t win[6];
    int len;
    bool in_real_bp;
} RealBpTracker;

static void real_bp_feed(RealBpTracker *t, uint8_t c) {
    if (t->len < 6) {
        t->win[t->len++] = c;
    } else {
        memmove(t->win, t->win + 1, 5);
        t->win[5] = c;
    }
    if (t->len == 6) {
        if (memcmp(t->win, "\x1b[200~", 6) == 0) {
            t->in_real_bp = true;
        } else if (memcmp(t->win, "\x1b[201~", 6) == 0) {
            t->in_real_bp = false;
        }
    }
}

static bool is_paste_continuation_byte(uint8_t c) {
    if (c >= 0x20 && c != 0x7f) return true; /* printable ASCII + all UTF-8 bytes (>= 0x80) */
    if (c == '\r' || c == '\n' || c == '\t') return true;
    return false;
}

typedef enum {
    PASTE_NORMAL = 0,
    PASTE_PENDING_CR,
    PASTE_SYNTH
} PasteState;

static const char BP_START[] = "\x1b[200~";
static const char BP_END[] = "\x1b[201~";

typedef struct {
    PasteState state;
    int64_t deadline_ms;
    int cr_defer_ms;
    int paste_idle_ms;
    bool prev_was_cr; /* for CRLF -> CR normalization inside PASTE_SYNTH */
    RealBpTracker real_bp;
} InputFilter;

static void filter_process_bytes(
    InputFilter *f,
    const uint8_t *buf,
    size_t n,
    bool child_bp_enabled,
    int64_t now,
    ByteQueue *to_child
) {
    for (size_t i = 0; i < n; i++) {
        uint8_t c = buf[i];

        if (!child_bp_enabled) {
            if (f->state == PASTE_PENDING_CR) {
                uint8_t cr = '\r';
                q_push(to_child, &cr, 1);
                f->state = PASTE_NORMAL;
            } else if (f->state == PASTE_SYNTH) {
                f->state = PASTE_NORMAL;
                f->prev_was_cr = false;
            }
            real_bp_feed(&f->real_bp, c);
            q_push(to_child, &c, 1);
            continue;
        }

        if (f->real_bp.in_real_bp) {
            /* Inside a real terminal bracketed paste: pass straight through. */
            real_bp_feed(&f->real_bp, c);
            q_push(to_child, &c, 1);
            continue;
        }

        if (f->state == PASTE_NORMAL) {
            if (c == '\r') {
                f->state = PASTE_PENDING_CR;
                f->deadline_ms = now + f->cr_defer_ms;
                real_bp_feed(&f->real_bp, c);
            } else {
                real_bp_feed(&f->real_bp, c);
                q_push(to_child, &c, 1);
            }
        } else if (f->state == PASTE_PENDING_CR) {
            if (is_paste_continuation_byte(c)) {
                /* Burst arrived right after raw CR -> unbracketed multiline paste. */
                q_push(to_child, BP_START, sizeof(BP_START) - 1);
                uint8_t cr = '\r';
                q_push(to_child, &cr, 1);
                f->state = PASTE_SYNTH;
                f->deadline_ms = now + f->paste_idle_ms;
                real_bp_feed(&f->real_bp, c);
                if (c == '\n') {
                    /* Pending CR followed immediately by LF (CRLF): absorb duplicate LF. */
                    f->prev_was_cr = false;
                } else {
                    q_push(to_child, &c, 1);
                    f->prev_was_cr = (c == '\r');
                }
            } else {
                /* Control char (Ctrl+C, Ctrl+D, ESC, Backspace, etc.): flush raw CR first. */
                uint8_t cr = '\r';
                q_push(to_child, &cr, 1);
                f->state = PASTE_NORMAL;
                real_bp_feed(&f->real_bp, c);
                q_push(to_child, &c, 1);
            }
        } else { /* PASTE_SYNTH */
            if (!is_paste_continuation_byte(c)) {
                /* Control char / ESC terminates synthetic paste cleanly before forwarding. */
                q_push(to_child, BP_END, sizeof(BP_END) - 1);
                f->state = PASTE_NORMAL;
                f->prev_was_cr = false;
                real_bp_feed(&f->real_bp, c);
                q_push(to_child, &c, 1);
            } else {
                real_bp_feed(&f->real_bp, c);
                f->deadline_ms = now + f->paste_idle_ms;
                if (c == '\n' && f->prev_was_cr) {
                    /* Normalize CRLF -> CR inside synthetic bracketed paste. */
                    f->prev_was_cr = false;
                } else if (c == '\n') {
                    /* Match TerminalEmulator.paste(): replace LF with CR inside 200~..201~. */
                    uint8_t cr = '\r';
                    q_push(to_child, &cr, 1);
                    f->prev_was_cr = false;
                } else {
                    q_push(to_child, &c, 1);
                    f->prev_was_cr = (c == '\r');
                }
            }
        }
    }
}

static void filter_on_timeout(InputFilter *f, int64_t now, ByteQueue *to_child) {
    if (f->state == PASTE_PENDING_CR && now >= f->deadline_ms) {
        uint8_t cr = '\r';
        q_push(to_child, &cr, 1);
        f->state = PASTE_NORMAL;
    } else if (f->state == PASTE_SYNTH && now >= f->deadline_ms) {
        q_push(to_child, BP_END, sizeof(BP_END) - 1);
        f->state = PASTE_NORMAL;
        f->prev_was_cr = false;
    }
}

static int filter_poll_timeout(const InputFilter *f, int64_t now) {
    if (f->state == PASTE_NORMAL) return -1;
    int64_t rem = f->deadline_ms - now;
    if (rem <= 0) return 0;
    return (int)rem;
}

static int open_pty_pair(int *master_out, int *slave_out, const struct termios *tio, const struct winsize *ws) {
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0) return -1;
    if (grantpt(m) < 0 || unlockpt(m) < 0) {
        close(m);
        return -1;
    }
    char name[256];
#if defined(__linux__) || defined(__ANDROID__)
    if (ptsname_r(m, name, sizeof(name)) != 0) {
        close(m);
        return -1;
    }
#else
    const char *p = ptsname(m);
    if (!p || strlen(p) >= sizeof(name)) {
        close(m);
        return -1;
    }
    strcpy(name, p);
#endif
    int s = open(name, O_RDWR | O_NOCTTY);
    if (s < 0) {
        close(m);
        return -1;
    }
    if (tio) tcsetattr(s, TCSANOW, tio);
    if (ws) ioctl(s, TIOCSWINSZ, ws);
    *master_out = m;
    *slave_out = s;
    return 0;
}

static void print_usage(FILE *out, const char *prog) {
    fprintf(
        out,
        "termux-paste-guard %s — Transparent PTY bracketed-paste guard for Termux TUIs\n"
        "\n"
        "Usage:\n"
        "  %s [--] <command> [args...]\n"
        "  %s --help | --version\n"
        "\n"
        "Environment variables:\n"
        "  TERMUX_PASTE_GUARD_DISABLE=1          Bypass wrapper and exec <command> directly\n"
        "  TERMUX_PASTE_GUARD_CR_DEFER_MS=60     Hold raw CR (ms) to detect multiline burst (5..500)\n"
        "  TERMUX_PASTE_GUARD_PASTE_IDLE_MS=150  Idle time (ms) before closing synthetic paste (20..2000)\n",
        TERMUX_PASTE_GUARD_VERSION,
        prog,
        prog
    );
}

int main(int argc, char **argv) {
    int cmd_idx = 1;
    if (argc >= 2) {
        if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
            print_usage(stdout, argv[0]);
            return 0;
        }
        if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0) {
            printf("termux-paste-guard %s\n", TERMUX_PASTE_GUARD_VERSION);
            return 0;
        }
        if (strcmp(argv[1], "--") == 0) {
            cmd_idx = 2;
        }
    }

    if (cmd_idx >= argc) {
        print_usage(stderr, argv[0]);
        return 2;
    }

    char **cmd_argv = &argv[cmd_idx];

    if (env_truthy("TERMUX_PASTE_GUARD_DISABLE") ||
        env_truthy("TERMUX_PASTE_GUARD_ACTIVE") ||
        !isatty(STDIN_FILENO) ||
        !isatty(STDOUT_FILENO)) {
        execvp(cmd_argv[0], cmd_argv);
        perror("termux-paste-guard: execvp");
        return 127;
    }

    struct termios orig_tio;
    bool have_tio = (tcgetattr(STDIN_FILENO, &orig_tio) == 0);
    struct winsize ws;
    bool have_ws = (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0);

    int master_fd = -1, slave_fd = -1;
    if (open_pty_pair(&master_fd, &slave_fd, have_tio ? &orig_tio : NULL, have_ws ? &ws : NULL) < 0) {
        execvp(cmd_argv[0], cmd_argv);
        perror("termux-paste-guard: execvp");
        return 127;
    }

    if (pipe(sig_pipe) < 0 ||
        set_cloexec_nonblock(sig_pipe[0]) < 0 ||
        set_cloexec_nonblock(sig_pipe[1]) < 0) {
        if (sig_pipe[0] >= 0) close(sig_pipe[0]);
        if (sig_pipe[1] >= 0) close(sig_pipe[1]);
        close(master_fd);
        close(slave_fd);
        execvp(cmd_argv[0], cmd_argv);
        perror("termux-paste-guard: execvp");
        return 127;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGWINCH, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    pid_t pid = fork();
    if (pid < 0) {
        close(master_fd);
        close(slave_fd);
        close(sig_pipe[0]);
        close(sig_pipe[1]);
        execvp(cmd_argv[0], cmd_argv);
        perror("termux-paste-guard: execvp");
        return 127;
    }

    if (pid == 0) {
        /* Child process */
        close(master_fd);
        close(sig_pipe[0]);
        close(sig_pipe[1]);
        signal(SIGWINCH, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);

        setsid();
        ioctl(slave_fd, TIOCSCTTY, 0);
        dup2(slave_fd, STDIN_FILENO);
        dup2(slave_fd, STDOUT_FILENO);
        dup2(slave_fd, STDERR_FILENO);
        if (slave_fd > STDERR_FILENO) close(slave_fd);

        setenv("TERMUX_PASTE_GUARD_ACTIVE", "1", 1);
        execvp(cmd_argv[0], cmd_argv);
        perror("termux-paste-guard: execvp child");
        _exit(127);
    }

    /* Parent process */
    close(slave_fd);

    int mflags = fcntl(master_fd, F_GETFL, 0);
    if (mflags >= 0) fcntl(master_fd, F_SETFL, mflags | O_NONBLOCK);

    if (have_tio) {
        struct termios raw = orig_tio;
        cfmakeraw(&raw);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }

    OutScanner out_sc;
    memset(&out_sc, 0, sizeof(out_sc));

    InputFilter filter;
    memset(&filter, 0, sizeof(filter));
    filter.cr_defer_ms = env_ms2("TERMUX_PASTE_GUARD_CR_DEFER_MS", "AGY_CR_DEFER_MS", 60, 5, 500);
    filter.paste_idle_ms = env_ms2("TERMUX_PASTE_GUARD_PASTE_IDLE_MS", "AGY_PASTE_IDLE_MS", 150, 20, 2000);

    ByteQueue to_child = {0};

    bool child_exited = false;
    int child_status = 0;
    bool stdin_eof = false;
    bool master_eof = false;

    uint8_t buf[16384];

    while (!master_eof) {
        int64_t now = now_ms();
        filter_on_timeout(&filter, now, &to_child);
        if (q_len(&to_child) > 0) q_flush_nonblock(&to_child, master_fd);

        struct pollfd pfds[3];
        int nfds = 0;

        int idx_sig = nfds++;
        pfds[idx_sig].fd = sig_pipe[0];
        pfds[idx_sig].events = POLLIN;
        pfds[idx_sig].revents = 0;

        int idx_master = nfds++;
        pfds[idx_master].fd = master_fd;
        pfds[idx_master].events = POLLIN | (q_len(&to_child) > 0 ? POLLOUT : 0);
        pfds[idx_master].revents = 0;

        int idx_stdin = -1;
        if (!stdin_eof && !child_exited) {
            idx_stdin = nfds++;
            pfds[idx_stdin].fd = STDIN_FILENO;
            pfds[idx_stdin].events = POLLIN;
            pfds[idx_stdin].revents = 0;
        }

        int timeout = filter_poll_timeout(&filter, now_ms());
        if (child_exited && (timeout < 0 || timeout > 50)) timeout = 50;

        int pr = poll(pfds, (nfds_t)nfds, timeout);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[idx_sig].revents & POLLIN) {
            uint8_t sbuf[64];
            ssize_t sr;
            while ((sr = read(sig_pipe[0], sbuf, sizeof(sbuf))) > 0) {
                for (ssize_t i = 0; i < sr; i++) {
                    int signo = sbuf[i];
                    if (signo == SIGWINCH) {
                        struct winsize nws;
                        if (ioctl(STDIN_FILENO, TIOCGWINSZ, &nws) == 0) {
                            ioctl(master_fd, TIOCSWINSZ, &nws);
                        }
                    } else if (signo == SIGCHLD) {
                        int st = 0;
                        if (waitpid(pid, &st, WNOHANG) == pid) {
                            child_exited = true;
                            child_status = st;
                        }
                    } else if (signo == SIGINT || signo == SIGTERM || signo == SIGHUP || signo == SIGQUIT) {
                        kill(-pid, signo);
                    }
                }
            }
        }

        if (pfds[idx_master].revents & POLLOUT) {
            q_flush_nonblock(&to_child, master_fd);
        }

        if (pfds[idx_master].revents & (POLLIN | POLLHUP | POLLERR)) {
            for (;;) {
                ssize_t r = read(master_fd, buf, sizeof(buf));
                if (r > 0) {
                    bool turned_off = false;
                    out_scanner_feed(&out_sc, buf, (size_t)r, &turned_off);
                    if (turned_off) {
                        if (filter.state == PASTE_PENDING_CR) {
                            uint8_t cr = '\r';
                            q_push(&to_child, &cr, 1);
                            filter.state = PASTE_NORMAL;
                        } else if (filter.state == PASTE_SYNTH) {
                            filter.state = PASTE_NORMAL;
                            filter.prev_was_cr = false;
                        }
                    }
                    write_all_stdout(buf, (size_t)r);
                } else if (r == 0) {
                    master_eof = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    /* Linux/Android return EIO when the slave side of a PTY is closed. */
                    master_eof = true;
                    break;
                }
            }
        }

        if (idx_stdin >= 0 && (pfds[idx_stdin].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t r = read(STDIN_FILENO, buf, sizeof(buf));
            if (r > 0) {
                filter_process_bytes(&filter, buf, (size_t)r, out_sc.bp_enabled, now_ms(), &to_child);
                q_flush_nonblock(&to_child, master_fd);
            } else if (r == 0) {
                stdin_eof = true;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                stdin_eof = true;
            }
        }

        if (child_exited && pr == 0) {
            master_eof = true;
        }
    }

    if (!child_exited) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        child_status = st;
    }

    if (have_tio) tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    q_free(&to_child);
    close(master_fd);
    close(sig_pipe[0]);
    close(sig_pipe[1]);

    if (WIFEXITED(child_status)) return WEXITSTATUS(child_status);
    if (WIFSIGNALED(child_status)) return 128 + WTERMSIG(child_status);
    return 0;
}
