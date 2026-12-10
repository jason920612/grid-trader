#!/usr/bin/env python3
"""Policy gate for GridTrader first-party C++ sources (runs with every build as part of gt_policy_checks).

Rules:
  1. size:    every C/C++ file under --root (default: <backend_cpp>/src and <backend_cpp>/tests) has at most
              --max-lines lines (default 800).  Split modules instead of growing monoliths.
  2. switch:  no `default:` label in first-party code under --no-default-root (default: <backend_cpp>/src).
              Every switch is over an `enum class` and must list every enumerator explicitly, so the compiler
              (/we4062, -Wswitch-enum -Werror) flags a missing case when an enumerator is added.  A line can be
              exempted with `// gt-allow-default: <reason of at least 10 characters>`.

Comments and string/char literals are ignored (same lexer as check_no_double_in_engine.py).

Usage: check_source_policy.py [--root DIR]... [--no-default-root DIR]... [--max-lines N] | --self-test
Exit codes: 0 clean, 1 violations (or self-test failure), 2 usage error / nothing scanned.
"""
import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_no_double_in_engine import SOURCE_EXTS, iter_sources, lex  # noqa: E402

DEFAULT_MARKER = "gt-allow-default"
MIN_REASON_CHARS = 10
DEFAULT_LABEL_RE = re.compile(r"(?<![A-Za-z0-9_])default\s*:(?!:)")


def count_lines(text):
    return len(text.splitlines())


def default_label_violations(text, path):
    out = []
    code_lines = lex(text).code.split("\n")
    raw_lines = text.split("\n")
    for lineno, code in enumerate(code_lines, start=1):
        for m in DEFAULT_LABEL_RE.finditer(code):
            raw = raw_lines[lineno - 1] if lineno - 1 < len(raw_lines) else ""
            k = raw.find(DEFAULT_MARKER + ":")
            reason = raw[k + len(DEFAULT_MARKER) + 1:].strip() if k >= 0 else ""
            if len(reason.replace(" ", "")) >= MIN_REASON_CHARS:
                continue
            out.append((path, lineno, m.start() + 1,
                        "`default:` label in first-party code (list every enumerator; exhaustive switch)"))
    return out


SELF_TEST = [
    ("switch (e) { case E::A: return 1; default: return 0; }", 1),
    ("switch (e) { case E::A: return 1; case E::B: return 2; }", 0),
    ("Foo() = default; Foo(const Foo&) = default;", 0),
    ('const char* s = "default: x"; // default: in a comment', 0),
    ("switch (n) { default : break; }", 1),
    ("switch (n) { default: break; } // gt-allow-default: integer protocol code switch", 0),
    ("switch (n) { default: break; } // gt-allow-default: x", 1),
    ("auto x = ns::default_value;", 0),
]


def self_test():
    failures = 0
    for src, expected in SELF_TEST:
        got = default_label_violations(src, "<t>")
        if len(got) != expected:
            failures += 1
            print("SELF-TEST FAIL: expected %d, got %d for %r" % (expected, len(got), src))
    if count_lines("a\nb\nc\n") != 3 or count_lines("a\nb") != 2 or count_lines("") != 0:
        failures += 1
        print("SELF-TEST FAIL: count_lines")
    total = len(SELF_TEST) + 1
    if failures:
        print("check_source_policy: self-test FAILED (%d of %d)" % (failures, total))
        return 1
    print("check_source_policy: self-test OK (%d cases)" % total)
    return 0


def main(argv):
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="backslashreplace")
    backend_cpp = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser = argparse.ArgumentParser(description="GridTrader C++ source policy (file size, no default:).")
    parser.add_argument("--root", action="append", default=None)
    parser.add_argument("--no-default-root", action="append", default=None)
    parser.add_argument("--max-lines", type=int, default=800)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    roots = args.root or [os.path.join(backend_cpp, "src"), os.path.join(backend_cpp, "tests")]
    no_default_roots = [os.path.abspath(r) for r in (args.no_default_root or [os.path.join(backend_cpp, "src")])]
    violations, scanned, largest = [], 0, (0, "")
    for root in roots:
        if not os.path.isdir(root):
            print("check_source_policy: ERROR scan root does not exist: %s" % root)
            return 2
        for path in iter_sources(root):
            with open(path, "r", encoding="utf-8") as fh:
                text = fh.read()
            scanned += 1
            rel = os.path.relpath(path, backend_cpp).replace(os.sep, "/")
            n = count_lines(text)
            largest = max(largest, (n, rel))
            if n > args.max_lines:
                violations.append((rel, n, 1, "%d lines > %d (split the module)" % (n, args.max_lines)))
            if any(os.path.abspath(path).startswith(r + os.sep) for r in no_default_roots):
                violations.extend(default_label_violations(text, rel))
    if scanned == 0:
        print("check_source_policy: ERROR nothing scanned under %s" % roots)
        return 2
    summary = "%d file(s) scanned, largest %s (%d lines, limit %d)" % (scanned, largest[1], largest[0], args.max_lines)
    if violations:
        for path, line, col, msg in violations:
            print("%s:%d:%d: error: %s" % (path, line, col, msg))
        print("check_source_policy: FAIL %d violation(s); %s" % (len(violations), summary))
        return 1
    print("check_source_policy: OK; %s" % summary)
    return 0


if __name__ == "__main__":
    _ = SOURCE_EXTS
    sys.exit(main(sys.argv[1:]))
