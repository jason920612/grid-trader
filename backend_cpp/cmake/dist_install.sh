#!/bin/sh
# Publish a deployable Linux binary into dist/ ONLY after it passed the GLIBC / dependency contract.
#
#   1. check_glibc.sh on the build-tree artifact (fail -> nothing is touched in dist/)
#   2. copy to a hidden temp name inside dist/, re-check that exact file, byte-compare with the source
#   3. atomic rename over the published name
# Any failure removes the temp file, so dist/ never holds an unvalidated binary.
#
# Usage: dist_install.sh <built-binary> <dist-dir> <max-glibc>
set -eu

SRC="${1:-}"
DIST="${2:-}"
MAX="${3:-2.36}"
if [ -z "$SRC" ] || [ -z "$DIST" ]; then
  echo "usage: $0 <built-binary> <dist-dir> [max-glibc]" >&2
  exit 2
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
NAME="$(basename "$SRC")"

echo "dist_install: [1/3] validating build artifact $SRC"
sh "$HERE/check_glibc.sh" "$SRC" "$MAX"

mkdir -p "$DIST"
TMP="$DIST/.$NAME.tmp.$$"
trap 'rm -f "$TMP"' EXIT INT TERM
cp "$SRC" "$TMP"
chmod 0755 "$TMP"
echo "dist_install: [2/3] re-validating the copy $TMP"
sh "$HERE/check_glibc.sh" "$TMP" "$MAX"
cmp "$SRC" "$TMP"

mv -f "$TMP" "$DIST/$NAME"
trap - EXIT INT TERM
echo "dist_install: [3/3] published $DIST/$NAME"
