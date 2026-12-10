#!/usr/bin/env python3
"""Policy gate: no binary floating point anywhere in GridTrader first-party C++ code (backend_cpp/src).

Money, prices, ratios and quantities are fixed-point integers end to end; a single `double` silently
re-introduces rounding drift into grid levels, fees and fills.  Every C/C++ source under the scanned roots
(default: <backend_cpp>/src) fails on, outside comments and string/char literals:

  * floating-point types:     double float (incl. long double) _Float16/32/64/128 __float128 __bf16 __fp16
                              std::float16_t/32/64/128 bfloat16_t, double_t float_t, json number_float_t
  * floating-point literals:  1.5  .5  1e-4  2.f  0x1.8p3, including user-defined suffixes (1.5s 2.5_px)
  * float parsing calls:      stod stof stold strtod strtof strtold atof
  * float math:               std::pow/sqrt/floor/ceil/round/lround/llround/trunc/fmod/... (qualified with std::
                              or :: , or called unqualified)
  * SQLite float APIs:        sqlite3_column_double sqlite3_bind_double sqlite3_result_double sqlite3_value_double

Explicit whitelist (the ONLY files allowed to touch binary floats; still scanned, reported, never failing):
  src/storage/codec_*   src/api/dto*   src/core/m0_selfcheck.cpp   src/market/feeds/feed_json_parse.cpp

Anywhere else a single line can be exempted with a justification comment
`// gt-allow-float: <reason of at least 10 characters>`; a marker without a reason is itself a violation and
every marker is counted (--max-allow-markers, default 0, is enforced by the CMake gate).

Usage:
  check_no_double_in_engine.py [--root DIR]... [--base DIR] [--max-allow-markers N]
  check_no_double_in_engine.py --self-test

Exit codes: 0 clean, 1 violations (or self-test failure), 2 usage error / nothing scanned.
"""
import argparse
import fnmatch
import os
import re
import sys

SOURCE_EXTS = {".h", ".hh", ".hpp", ".hxx", ".ipp", ".inl", ".tpp", ".c", ".cc", ".cpp", ".cxx"}
WHITELIST = ("src/storage/codec_*", "src/api/dto*", "src/core/m0_selfcheck.cpp",
             "src/market/feeds/feed_json_parse.cpp")  # M3: the single feed JSON float boundary
ALLOW_MARKER = "gt-allow-float"
MIN_REASON_CHARS = 10

BANNED_TYPES = {
    "double", "float", "_Float16", "_Float32", "_Float64", "_Float128", "_Float32x", "_Float64x", "__float128",
    "__float80", "__bf16", "__fp16", "float16_t", "float32_t", "float64_t", "float128_t", "bfloat16_t",
    "double_t", "float_t", "number_float_t",
}
BANNED_CALLS = {"stod", "stof", "stold", "strtod", "strtof", "strtold", "atof", "wcstod", "wcstof", "wcstold"}
BANNED_IDENTS = {"sqlite3_column_double", "sqlite3_bind_double", "sqlite3_result_double", "sqlite3_value_double"}
FLOAT_MATH = (
    "pow", "powf", "powl", "sqrt", "sqrtf", "sqrtl", "cbrt", "hypot", "floor", "floorf", "floorl", "ceil", "ceilf",
    "ceill", "round", "roundf", "roundl", "lround", "lroundf", "lroundl", "llround", "llroundf", "llroundl",
    "trunc", "truncf", "truncl", "fmod", "fmodf", "remainder", "nearbyint", "rint", "lrint", "llrint", "fabs",
    "fabsf", "fabsl", "frexp", "ldexp", "modf", "exp2", "expm1", "log1p", "fma", "fmin", "fmax",
)
_MATH_ALT = "|".join(sorted(FLOAT_MATH, key=len, reverse=True))
# qualified use (std::floor, ::floor, also taking the address) or an unqualified call floor(...)
FLOAT_MATH_RE = re.compile(r"(?:(?<![A-Za-z0-9_])(?:std\s*::\s*|::\s*)(%s)\b)|(?:(?<![A-Za-z0-9_:.>])(%s)\s*\()"
                           % (_MATH_ALT, _MATH_ALT))
QUALIFIED_EXTRA_RE = re.compile(r"(?<![A-Za-z0-9_])std\s*::\s*(exp|log|log2|log10|sin|cos|tan|isnan|isinf|isfinite)\b")

IDENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
DEC_NUM_RE = re.compile(r"^[0-9][0-9']*(\.[0-9']*)?([eE][+-]?[0-9']+)?|^\.[0-9][0-9']*([eE][+-]?[0-9']+)?")
HEX_NUM_RE = re.compile(r"^0[xX][0-9a-fA-F']*(\.[0-9a-fA-F']*)?([pP][+-]?[0-9']+)?")
STRING_PREFIXES = {"L", "u", "U", "u8"}
RAW_PREFIXES = {"R", "LR", "uR", "UR", "u8R"}


def _is_ident_char(ch):
    return ch.isalnum() or ch == "_"


class Lexed:
    """Source with comments and literal *contents* blanked (newlines kept) + the numeric pp-number tokens."""

    def __init__(self, code, numbers):
        self.code = code
        self.numbers = numbers  # list of (line, col, token)


def lex(src):
    out = []
    numbers = []
    i, n = 0, len(src)
    line, line_start = 1, 0

    def blank(text):
        return "".join("\n" if ch == "\n" else " " for ch in text)

    def advance_lines(text, start):
        nonlocal line, line_start
        k = text.find("\n")
        while k >= 0:
            line += 1
            line_start = start + k + 1
            k = text.find("\n", k + 1)

    def quoted(start, quote):
        """End index (exclusive) of a "..." or '...' literal opening at `start` (stops at an unescaped newline)."""
        j = start + 1
        while j < n and src[j] != quote and src[j] != "\n":
            j += 2 if src[j] == "\\" else 1
        return min(j + 1, n)

    while i < n:
        c = src[i]
        if c == "/" and src.startswith("//", i):
            j = i + 2
            while j < n:
                if src[j] == "\n":
                    k = j - 1
                    if k > i and src[k] == "\r":
                        k -= 1
                    if k > i and src[k] == "\\":  # backslash-newline: the comment continues on the next line
                        j += 1
                        continue
                    break
                j += 1
            out.append(blank(src[i:j]))
            advance_lines(src[i:j], i)
            i = j
            continue
        if c == "/" and src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(blank(src[i:j]))
            advance_lines(src[i:j], i)
            i = j
            continue
        if c.isdigit() or (c == "." and i + 1 < n and src[i + 1].isdigit()):
            j = i + 1
            while j < n:
                d = src[j]
                if d in "eEpP" and j + 1 < n and src[j + 1] in "+-":
                    j += 2
                elif _is_ident_char(d) or d == ".":
                    j += 1
                elif d == "'" and j + 1 < n and _is_ident_char(src[j + 1]):
                    j += 1  # digit separator 1'000
                else:
                    break
            numbers.append((line, i - line_start + 1, src[i:j]))
            out.append(src[i:j])
            i = j
            continue
        if c.isalpha() or c == "_":
            j = i + 1
            while j < n and _is_ident_char(src[j]):
                j += 1
            word = src[i:j]
            if j < n and src[j] == '"' and word in RAW_PREFIXES:
                open_paren = src.find("(", j + 1)
                delim = src[j + 1:open_paren] if open_paren >= 0 else ""
                if open_paren >= 0 and len(delim) <= 16 and not any(ch in delim for ch in ' ()\\\t\n'):
                    close = src.find(")" + delim + '"', open_paren + 1)
                    end = n if close < 0 else close + len(delim) + 2
                    body = src[j + 1:end - 1] if end - 1 > j else ""
                    out.append(word + '"' + blank(body) + ('"' if close >= 0 else ""))
                    advance_lines(src[i:end], i)
                    i = end
                    continue
            if j < n and src[j] in "\"'" and word in STRING_PREFIXES:
                end = quoted(j, src[j])
                out.append(word + src[j] + blank(src[j + 1:end - 1]) + (src[j] if end - 1 > j else ""))
                i = end
                continue
            out.append(word)
            i = j
            continue
        if c in "\"'":
            end = quoted(i, c)
            out.append(c + blank(src[i + 1:end - 1]) + (c if end - 1 > i else ""))
            i = end
            continue
        if c == "\n":
            line += 1
            line_start = i + 1
        out.append(c)
        i += 1
    return Lexed("".join(out), numbers)


def is_float_number(token):
    t = token
    if t[:2] in ("0x", "0X"):
        m = HEX_NUM_RE.match(t)
        return bool(m and m.group(2))
    if t[:2] in ("0b", "0B"):
        return False
    m = DEC_NUM_RE.match(t)
    if not m:
        return False
    return bool(m.group(1) or m.group(2) or t.startswith("."))


def marker_state(raw_line):
    """None (no marker) | (True, reason) valid | (False, reason) marker without a real justification."""
    k = raw_line.find(ALLOW_MARKER)
    if k < 0:
        return None
    rest = raw_line[k + len(ALLOW_MARKER):]
    reason = rest[1:].strip() if rest.startswith(":") else ""
    return (len(reason.replace(" ", "")) >= MIN_REASON_CHARS, reason)


def scan_text(text, path="<text>"):
    """-> (violations, markers): violations = [(path, line, col, msg)], markers = [(path, line, reason)]."""
    violations, markers = [], []
    lexed = lex(text)
    raw_lines = text.split("\n")
    code_lines = lexed.code.split("\n")
    exempt = set()
    for lineno, raw in enumerate(raw_lines, start=1):
        state = marker_state(raw)
        if state is None:
            continue
        ok, reason = state
        if ok:
            exempt.add(lineno)
            markers.append((path, lineno, reason))
        else:
            violations.append((path, lineno, raw.find(ALLOW_MARKER) + 1,
                               "'%s' marker needs a justification: // %s: <reason, >= %d chars>"
                               % (ALLOW_MARKER, ALLOW_MARKER, MIN_REASON_CHARS)))
    for lineno, code in enumerate(code_lines, start=1):
        if lineno in exempt or re.match(r"\s*#\s*include\b", code):
            continue
        for m in IDENT_RE.finditer(code):
            word = m.group(0)
            if word in BANNED_TYPES:
                violations.append((path, lineno, m.start() + 1, "floating-point type '%s'" % word))
            elif word in BANNED_CALLS:
                violations.append((path, lineno, m.start() + 1, "floating-point parse call '%s'" % word))
            elif word in BANNED_IDENTS:
                violations.append((path, lineno, m.start() + 1, "floating-point API '%s'" % word))
        for m in FLOAT_MATH_RE.finditer(code):
            name = m.group(1) or m.group(2)
            violations.append((path, lineno, m.start() + 1, "floating-point math '%s'" % name))
        for m in QUALIFIED_EXTRA_RE.finditer(code):
            violations.append((path, lineno, m.start() + 1, "floating-point math 'std::%s'" % m.group(1)))
    for lineno, col, token in lexed.numbers:
        if lineno not in exempt and is_float_number(token):
            violations.append((path, lineno, col, "floating-point literal '%s'" % token))
    violations.sort(key=lambda v: (v[1], v[2]))
    return violations, markers


def iter_sources(root):
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(filenames):
            if os.path.splitext(name)[1].lower() in SOURCE_EXTS:
                yield os.path.join(dirpath, name)


def is_whitelisted(rel_posix):
    return any(fnmatch.fnmatchcase(rel_posix, pat) for pat in WHITELIST)


SELF_TEST_CASES = [
    # (source, expected violation count)
    ("double x = 1;", 1),
    ("float y;", 1),
    ("long double z;", 1),
    ("auto p = 0.5;", 1),
    ("auto q = 1e-4;", 1),
    ("auto r = .25f;", 1),
    ("auto h = 0x1.8p3;", 1),
    ("auto s = std::stod(text);", 1),
    ("std::chrono::duration<double> d;", 1),
    ("std::float64_t w{};", 1),
    ("int doubled_value = 2; // double in a comment is fine", 0),
    ('const char* s = "double float 1.5 1e9";', 0),
    ("std::int64_t price_e4 = 6'125'000;", 0),
    ("bool ok = json_contains_float(j) && v.is_number_float();", 0),
    ("/* float 2.5 */ int a = 1;", 0),
    ('auto raw = R"gt(double 2.5 "quoted")gt";', 0),
    ("char c = '.'; int v = 1'000; char q = '\\'';", 0),
    ("double legacy = 0.5; // gt-allow-float: display-only conversion for the M0 probe", 0),
    ("#include <cfloat>", 0),
    ("obj.member1.member2 = 3;", 0),
    ("std::uint64_t big = 1'000'000ULL;", 0),
    ("x = a.b + 2.0 * c;", 1),
    # M1 additions
    ("auto t = 1.5s;", 1),
    ("auto d = 2.5_px + 7_ms;", 1),
    ("auto k = 5_sec + 0x1e3 + 0b1010;", 0),
    ("auto q = L'\"'; double hidden = 1;", 1),
    ("auto q = u8'x'; auto w = U'\"'; float f;", 1),
    ('auto s = u8"double"; auto r = LR"x(float 1.5)x";', 0),
    ("auto v = std::pow(2, 3);", 1),
    ("auto v = std::floor(x) + ::ceil(y);", 2),
    ("auto v = round(x) + lround(y) + std::llround(z);", 3),
    ("auto v = std::sqrt(n);", 1),
    ("auto v = sqlite3_column_double(stmt, 0);", 1),
    ("nlohmann::json::number_float_t f{};", 1),
    ("double_t a; float_t b;", 2),
    ("auto r = Round::Floor; auto c = Rounding::Ceil; x.round_trip();", 0),
    ("int floor_div(int a, int b); auto y = floor_div(3, 2);", 0),
    # an unjustified marker is a violation AND exempts nothing
    ("double bad = 1; // gt-allow-float", 2),
    ("double bad = 1; // gt-allow-float: tmp", 2),
    ("// comment \\\ndouble hidden_by_line_splice = 1;", 0),
    ("auto e = std::exp(1) + std::log(2);", 2),
    ("logger.log(level, msg); auto y = log(level);", 0),
]


def self_test():
    failures = 0
    for src, expected in SELF_TEST_CASES:
        got, _ = scan_text(src)
        if len(got) != expected:
            failures += 1
            print("SELF-TEST FAIL: expected %d violation(s), got %d for: %r -> %r" % (expected, len(got), src, got))
    multi = "int a = 1;\n/* block\n double hidden */\nfloat visible = 2;\n"
    got, _ = scan_text(multi)
    if [(v[1], v[3]) for v in got] != [(4, "floating-point type 'float'")]:
        failures += 1
        print("SELF-TEST FAIL: multi-line comment / line numbering: %r" % (got,))
    got, markers = scan_text("int a;\ndouble ok = 1; // gt-allow-float: needed for a display-only ratio\n")
    if got or len(markers) != 1 or markers[0][1] != 2:
        failures += 1
        print("SELF-TEST FAIL: marker counting: %r %r" % (got, markers))
    for rel, expect in (("src/core/m0_selfcheck.cpp", True), ("src/storage/codec_sqlite.cpp", True),
                        ("src/api/dto_orders.hpp", True), ("src/core/fixed.cpp", False),
                        ("src/market/fees_tw.cpp", False), ("src/core/m0_selfcheck_live.cpp", False),
                        ("src/market/feeds/feed_json_parse.cpp", True), ("src/market/feeds/feed_json_parse.hpp", False),
                        ("src/market/feeds/yahoo_client.cpp", False)):
        if is_whitelisted(rel) != expect:
            failures += 1
            print("SELF-TEST FAIL: whitelist(%s) != %s" % (rel, expect))
    total = len(SELF_TEST_CASES) + 3 + 6
    if failures:
        print("check_no_double_in_engine: self-test FAILED (%d of %d case(s))" % (failures, total))
        return 1
    print("check_no_double_in_engine: self-test OK (%d cases)" % total)
    return 0


def main(argv):
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(errors="backslashreplace")
    here = os.path.dirname(os.path.abspath(__file__))
    backend_cpp = os.path.dirname(here)
    parser = argparse.ArgumentParser(description="Fail on binary floating point in GridTrader C++ sources.")
    parser.add_argument("--root", action="append", default=None, help="directory to scan (repeatable)")
    parser.add_argument("--base", default=backend_cpp, help="directory whitelist paths are relative to")
    parser.add_argument("--max-allow-markers", type=int, default=0,
                        help="maximum number of justified gt-allow-float markers outside the whitelist")
    parser.add_argument("--self-test", action="store_true", help="run the checker's built-in self-test")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()

    roots = args.root or [os.path.join(backend_cpp, "src")]
    scanned, whitelisted_files, whitelisted_hits = 0, 0, 0
    violations, markers = [], []
    for root in roots:
        if not os.path.isdir(root):
            print("check_no_double_in_engine: ERROR scan root does not exist: %s" % root)
            return 2
        for path in iter_sources(root):
            rel = os.path.relpath(path, args.base).replace(os.sep, "/")
            with open(path, "r", encoding="utf-8") as fh:
                found, file_markers = scan_text(fh.read(), rel)
            scanned += 1
            if is_whitelisted(rel):
                whitelisted_files += 1
                whitelisted_hits += len(found)
                continue
            violations.extend(found)
            markers.extend(file_markers)
    if scanned == 0:
        print("check_no_double_in_engine: ERROR nothing scanned under %s" % roots)
        return 2
    for path, line, reason in markers:
        print("check_no_double_in_engine: note: %s:%d gt-allow-float: %s" % (path, line, reason))
    if len(markers) > args.max_allow_markers:
        violations.append(("<policy>", 0, 0, "%d gt-allow-float marker(s) exceed --max-allow-markers %d"
                           % (len(markers), args.max_allow_markers)))
    summary = ("%d file(s) scanned, %d whitelisted (%d float use(s) there), %d gt-allow-float marker(s)"
               % (scanned, whitelisted_files, whitelisted_hits, len(markers)))
    if violations:
        for path, line, col, msg in violations:
            print("%s:%d:%d: error: %s (fixed-point integers only)" % (path, line, col, msg))
        print("check_no_double_in_engine: FAIL %d violation(s); %s" % (len(violations), summary))
        return 1
    print("check_no_double_in_engine: OK; %s" % summary)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
