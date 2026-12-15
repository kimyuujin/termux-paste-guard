#!/bin/sh
# Build and install termux-paste-guard (and optional transparent CLI shims).
# Works on both native Termux (Android/clang) and PRoot/Linux/macOS (gcc/clang).
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
SRC="$REPO_ROOT/src/termux_paste_guard.c"

# Default binary directory: native Termux $PREFIX/bin, otherwise ~/.local/bin.
if [ -n "${PREFIX:-}" ] && [ -d "$PREFIX/bin" ] && [ "$(uname -o 2>/dev/null || true)" = "Android" ]; then
  DEFAULT_BIN_DIR="$PREFIX/bin"
else
  DEFAULT_BIN_DIR="$HOME/.local/bin"
fi

BIN_DIR="$DEFAULT_BIN_DIR"
SHIM_DIR=""
WRAPS=""
UNINSTALL=0

usage() {
  cat <<'EOF'
Usage: install.sh [options]

Options:
  --bin-dir <dir>    Where to install termux-paste-guard (default: $PREFIX/bin on native Termux, ~/.local/bin elsewhere)
  --shim-dir <dir>   Where to install --wrap shims (default: ~/.local/share/termux-paste-guard/shims)
  --wrap <cmd>       Install a transparent shim for <cmd> (repeatable, e.g. --wrap agy --wrap codex)
  --uninstall        Remove installed binary and any specified --wrap shims
  -h, --help         Show this help
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --bin-dir)
      BIN_DIR="$2"
      shift 2
      ;;
    --shim-dir)
      SHIM_DIR="$2"
      shift 2
      ;;
    --wrap)
      WRAPS="$WRAPS $2"
      shift 2
      ;;
    --uninstall)
      UNINSTALL=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [ -z "$SHIM_DIR" ]; then
  SHIM_DIR="$HOME/.local/share/termux-paste-guard/shims"
fi

if [ "$UNINSTALL" -eq 1 ]; then
  rm -f "$BIN_DIR/termux-paste-guard"
  echo "removed $BIN_DIR/termux-paste-guard"
  for cmd in $WRAPS; do
    rm -f "$SHIM_DIR/$cmd"
    echo "removed shim $SHIM_DIR/$cmd"
  done
  exit 0
fi

CC_BIN="${CC:-$(command -v cc || command -v clang || command -v gcc || true)}"
if [ -z "$CC_BIN" ]; then
  echo "error: no C compiler found (install clang on Termux: pkg install clang, or gcc on Linux)" >&2
  exit 1
fi

mkdir -p "$BIN_DIR"
TMP_BIN="$BIN_DIR/.termux-paste-guard.tmp.$$"
"$CC_BIN" -O2 -std=c11 -Wall -Wextra -Werror "$SRC" -o "$TMP_BIN"
chmod 755 "$TMP_BIN"
mv -f "$TMP_BIN" "$BIN_DIR/termux-paste-guard"
echo "installed $BIN_DIR/termux-paste-guard"

resolve_real_cmd() {
  target="$1"
  shim_path="$2"
  old_ifs="$IFS"
  IFS=:
  for d in $PATH; do
    [ -n "$d" ] || continue
    cand="$d/$target"
    [ -x "$cand" ] || continue
    [ -f "$cand" ] || continue
    cand_real=$(readlink -f "$cand" 2>/dev/null || printf '%s' "$cand")
    shim_real=$(readlink -f "$shim_path" 2>/dev/null || printf '%s' "$shim_path")
    if [ "$cand_real" = "$shim_real" ]; then
      continue
    fi
    if grep -q "TERMUX_PASTE_GUARD_SHIM_MARKER" "$cand" 2>/dev/null; then
      continue
    fi
    IFS="$old_ifs"
    printf '%s\n' "$cand"
    return 0
  done
  IFS="$old_ifs"
  return 1
}

write_shim() {
  cmd="$1"
  real_bin="$2"
  guard_bin="$3"
  out_file="$4"

  # Extra non-interactive subcommand bypass list for known CLIs.
  subcmd_case=""
  if [ "$cmd" = "agy" ]; then
    subcmd_case='case "${1:-}" in
  acp|agent|agents|changelog|conversations|help|install|mcp|mic-serve|models|plugin|plugins|remote-control|update|usage)
    exec "$real" "$@"
    ;;
esac'
  elif [ "$cmd" = "pi" ]; then
    subcmd_case='case "${1:-}" in
  auth|install|list|mcp|remove|uninstall|update)
    exec "$real" "$@"
    ;;
esac'
  fi

  # Extra non-interactive flag bypass list for known CLIs.
  flag_case=""
  if [ "$cmd" = "pi" ]; then
    flag_case='  case "$a" in
    --export|--export=*|--list-models|--list-models=*|--mode=json|--mode=rpc)
      exec "$real" "$@"
      ;;
  esac
  if [ "${prev_arg:-}" = "--mode" ]; then
    case "$a" in
      json|rpc) exec "$real" "$@" ;;
    esac
  fi
  prev_arg="$a"'
  fi

  cat > "$out_file" <<EOF
#!/bin/sh
# TERMUX_PASTE_GUARD_SHIM_MARKER
# Transparent termux-paste-guard shim for '$cmd'.
# Bypass for one run: TERMUX_PASTE_GUARD_DISABLE=1 $cmd ...
real="\${TERMUX_PASTE_GUARD_REAL_BIN:-$real_bin}"
guard="\${TERMUX_PASTE_GUARD_BIN:-$guard_bin}"

self_path=\$(readlink -f "\$0" 2>/dev/null || printf '%s' "\$0")
real_path=\$(readlink -f "\$real" 2>/dev/null || printf '%s' "\$real")
if [ "\$real_path" = "\$self_path" ]; then
  echo "termux-paste-guard shim: refusing self-exec for $cmd" >&2
  exit 127
fi

if [ "\${TERMUX_PASTE_GUARD_DISABLE:-0}" = "1" ] || [ "\${TERMUX_PASTE_GUARD_ACTIVE:-0}" = "1" ] || [ ! -x "\$guard" ] || [ ! -t 0 ] || [ ! -t 1 ]; then
  exec "\$real" "\$@"
fi

$subcmd_case

prev_arg=""
for a in "\$@"; do
  case "\$a" in
    -p|--print|--prompt|--prompt=*|-h|--help|-v|--version|--output-format|--output-format=*|--input-format|--input-format=*)
      exec "\$real" "\$@"
      ;;
  esac
$flag_case
done

exec "\$guard" -- "\$real" "\$@"
EOF
  chmod 755 "$out_file"
}

if [ -n "$WRAPS" ]; then
  mkdir -p "$SHIM_DIR"
  for cmd in $WRAPS; do
    shim_file="$SHIM_DIR/$cmd"
    if real_bin=$(resolve_real_cmd "$cmd" "$shim_file"); then
      write_shim "$cmd" "$real_bin" "$BIN_DIR/termux-paste-guard" "$shim_file"
      echo "installed shim $shim_file -> $real_bin"
    else
      echo "warning: '$cmd' not found on PATH; skipped shim" >&2
    fi
  done

  case ":$PATH:" in
    *":$SHIM_DIR:"*) ;;
    *)
      echo ""
      echo "Add the shim directory to the front of PATH in ~/.bashrc (or ~/.zshrc / ~/.profile):"
      echo "  export PATH=\"$SHIM_DIR:\$PATH\""
      ;;
  esac
fi

case ":$PATH:" in
  *":$BIN_DIR:"*) ;;
  *)
    echo ""
    echo "Add the binary directory to PATH:"
    echo "  export PATH=\"$BIN_DIR:\$PATH\""
    ;;
esac
