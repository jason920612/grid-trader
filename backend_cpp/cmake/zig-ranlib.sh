#!/bin/sh
# ranlib wrapper for CMake: `zig ranlib` (llvm-ranlib).
set -eu
ZIG="${GT_ZIG:-}"
if [ -z "$ZIG" ]; then
  if command -v zig >/dev/null 2>&1; then ZIG="$(command -v zig)"
  elif [ -x "$HOME/.local/bin/zig" ]; then ZIG="$HOME/.local/bin/zig"
  else echo "zig-ranlib.sh: zig not found (install zig 0.17.x or set GT_ZIG)" >&2; exit 127
  fi
fi
exec "$ZIG" ranlib "$@"
