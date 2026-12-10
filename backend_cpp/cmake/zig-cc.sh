#!/bin/sh
# C compiler wrapper for CMake: `zig cc` pinned to x86_64-linux-gnu.2.36 (see zig-linux-x86_64-glibc236.cmake).
set -eu
ZIG="${GT_ZIG:-}"
if [ -z "$ZIG" ]; then
  if command -v zig >/dev/null 2>&1; then ZIG="$(command -v zig)"
  elif [ -x "$HOME/.local/bin/zig" ]; then ZIG="$HOME/.local/bin/zig"
  else echo "zig-cc.sh: zig not found (install zig 0.17.x or set GT_ZIG)" >&2; exit 127
  fi
fi
exec "$ZIG" cc -target "${GT_ZIG_TARGET:-x86_64-linux-gnu.2.36}" "$@"
