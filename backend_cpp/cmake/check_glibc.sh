#!/bin/sh
# Deployability gate for a Linux x86_64 ELF executable:
#   1. every GLIBC_x.y[.z] symbol version referenced by its dynamic symbol table (objdump -T) is <= MAX,
#      and nothing references GLIBC_PRIVATE;
#   2. its DT_NEEDED entries are glibc's own libraries only - in particular no libstdc++ / libgcc_s /
#      libcurl / libsqlite3 / libssl / libz / libmbed* (everything else must be linked statically).
#
# Usage: check_glibc.sh <elf-binary> [max-glibc-version]      (default max: 2.36)
# Exit:  0 = pass, 1 = contract violated, 2 = usage / tooling error
set -eu

BIN="${1:-}"
MAX="${2:-2.36}"
if [ -z "$BIN" ]; then
  echo "usage: $0 <elf-binary> [max-glibc-version]" >&2
  exit 2
fi
if [ ! -f "$BIN" ]; then
  echo "check_glibc: no such file: $BIN" >&2
  exit 2
fi

pick_tool() {
  for t in "$@"; do
    if command -v "$t" >/dev/null 2>&1; then
      command -v "$t"
      return 0
    fi
  done
  return 1
}
OBJDUMP="$(pick_tool objdump llvm-objdump)" || { echo "check_glibc: need objdump or llvm-objdump" >&2; exit 2; }

magic="$(od -An -c -N4 "$BIN" | tr -d ' \n')"
if [ "$magic" != "177ELF" ]; then
  echo "check_glibc: not an ELF file: $BIN" >&2
  exit 2
fi

size_bytes="$(wc -c < "$BIN" | tr -d ' ')"
echo "check_glibc: file=$BIN size=${size_bytes} bytes limit=GLIBC_${MAX}"

if ! dynsyms="$("$OBJDUMP" -T "$BIN" 2>/dev/null)"; then
  echo "check_glibc: FAIL objdump -T could not read a dynamic symbol table" >&2
  exit 1
fi

fail=0

versions="$(printf '%s\n' "$dynsyms" | grep -o 'GLIBC_[0-9][0-9.]*[0-9]' | sed 's/^GLIBC_//' | sort -u -V || true)"
if [ -z "$versions" ]; then
  echo "check_glibc: FAIL no GLIBC_x.y symbol versions found (not a glibc-linked executable?)" >&2
  exit 1
fi
max_found="$(printf '%s\n' "$versions" | tail -n 1)"
top="$(printf '%s\n%s\n' "$max_found" "$MAX" | sort -V | tail -n 1)"
echo "check_glibc: GLIBC versions referenced: $(printf '%s ' $versions)"
if [ "$top" = "$MAX" ]; then
  echo "check_glibc: MAX_GLIBC=GLIBC_${max_found} <= GLIBC_${MAX} OK"
else
  echo "check_glibc: FAIL MAX_GLIBC=GLIBC_${max_found} > GLIBC_${MAX}; offending symbols:" >&2
  printf '%s\n' "$dynsyms" | grep "GLIBC_${max_found}" | awk '{print "  " $NF}' | sort -u >&2
  fail=1
fi

if printf '%s\n' "$dynsyms" | grep -q 'GLIBC_PRIVATE'; then
  echo "check_glibc: FAIL references GLIBC_PRIVATE symbols" >&2
  fail=1
fi

needed="$("$OBJDUMP" -p "$BIN" | awk '$1 == "NEEDED" { print $2 }')"
bad=""
for lib in $needed; do
  case "$lib" in
    libc.so.6|libm.so.6|libpthread.so.0|libdl.so.2|librt.so.1|ld-linux-x86-64.so.2) ;;
    *) bad="$bad $lib" ;;
  esac
done
echo "check_glibc: NEEDED=$(printf '%s ' $needed)"
if [ -n "$bad" ]; then
  echo "check_glibc: FAIL non-glibc shared library dependencies:$bad" >&2
  echo "check_glibc:      (libstdc++/libgcc_s/libcurl/libsqlite3/libssl/libz/... must be linked statically)" >&2
  fail=1
else
  echo "check_glibc: no libstdc++ / libgcc_s / libcurl / libsqlite3 / libssl / libz dynamic dependencies OK"
fi

if [ "$fail" -ne 0 ]; then
  echo "check_glibc: FAIL" >&2
  exit 1
fi
echo "check_glibc: PASS"
