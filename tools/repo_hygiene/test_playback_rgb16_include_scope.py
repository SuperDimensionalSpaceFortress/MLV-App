"""Structural pin: MainWindow.cpp includes PlaybackRgb16ToRgb8.h exactly once, at file scope, before any namespace body.

CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1 r3. ``platform/qt/PlaybackRgb16ToRgb8.h`` declares two ``static`` functions and its own
header says "include it at file scope, never inside an anonymous namespace". r2 put the ``#include`` inside the anonymous namespace
opened for the playback helpers; it compiled only because the header's standard and project includes had already been pulled in by
earlier includes (their include guards made the nested ones no-ops). That is brittle: reorder an earlier include and the system
headers land inside ``namespace { }``.

The contract this file pins, all three together:

1. exactly one ``#include`` of ``PlaybackRgb16ToRgb8.h`` (any path prefix, quote or angle form) in code that is not a comment;
2. it sits at brace depth 0, so it is not inside a namespace, an ``extern "C" { }`` block, a function or a class;
3. it comes before the first namespace BODY (``namespace [name] {``; ``using namespace x;`` and ``namespace a = b;`` do not
   count), so it lives in the leading top-level include block, not in a later one after a namespace has been opened and closed.

It deliberately does NOT pin a line number. It is also not a C++ parser. What the scan does: strips ``//`` and ``/* */`` comments
and string/char literals (including raw strings written ``R"(...)"``), reads preprocessor directives as whole lines, and counts
``{`` / ``}`` and ``namespace`` tokens. What it does not do: evaluate ``#if`` / ``#ifdef`` (an include under ``#if 0`` or inside
either branch of an ``#if`` still counts as one include), expand macros, or understand a brace written through a macro or a digraph.
A source that defeats these assumptions needs the test updated, not silently trusted.
"""

from __future__ import annotations

import os
import re
import unittest
from pathlib import Path
from typing import List, NamedTuple, Optional

ROOT = Path(__file__).resolve().parents[2]
MAINWINDOW = ROOT / "platform" / "qt" / "MainWindow.cpp"
HEADER = "PlaybackRgb16ToRgb8.h"
HEADER_PATH = ROOT / "platform" / "qt" / HEADER

_INCLUDE_RE = re.compile(r"^#\s*include\s*[<\"]([^>\"]*)[>\"]")


class Include(NamedTuple):
    line: int
    target: str
    depth: int
    in_namespace: bool


class Scan(NamedTuple):
    includes: List[Include]  # every include of HEADER
    first_namespace_body_line: Optional[int]


def _read_raw_string(src: str, i: int):
    """src[i] is the ``"`` of ``R"delim(``; return the index just past the matching ``)delim"`` or None when it is not raw."""
    m = re.compile(r'"([^()\\\s"]{0,16})\(').match(src, i)
    if not m:
        return None
    end = src.find(")" + m.group(1) + '"', m.end())
    return len(src) if end < 0 else end + len(m.group(1)) + 2


def scan_source(src: str) -> Scan:
    """Walk ``src`` once, tracking comments, literals, preprocessor lines, brace depth and namespace bodies."""
    n = len(src)
    i = 0
    line = 1
    at_line_start = True
    depth = 0
    body_stack: List[bool] = []  # one entry per open brace: True when that brace opens a namespace body
    pending_namespace = False
    prev_word = ""
    first_ns_line: Optional[int] = None
    includes: List[Include] = []
    while i < n:
        c = src[i]
        if c == "\n":
            line += 1
            at_line_start = True
            i += 1
            continue
        if c in " \t\r\f\v":
            i += 1
            continue
        if src.startswith("//", i):
            j = src.find("\n", i)
            i = n if j < 0 else j
            continue
        if src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            line += src.count("\n", i, j)
            i = j
            continue
        if c == "#" and at_line_start:
            # whole directive, honouring backslash continuations; strip comments out of it afterwards
            j = i
            while j < n:
                k = src.find("\n", j)
                if k < 0:
                    j = n
                    break
                if src[k - 1] == "\\" or (k >= 2 and src[k - 2 : k] == "\\\r"):
                    j = k + 1
                    continue
                j = k
                break
            text = src[i:j]
            directive = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
            directive = re.sub(r"//.*", "", directive).replace("\\\r\n", " ").replace("\\\n", " ").strip()
            m = _INCLUDE_RE.match(directive)
            if m and os.path.basename(m.group(1).replace("\\", "/")) == HEADER:
                includes.append(Include(line, m.group(1), depth, any(body_stack)))
            line += text.count("\n")
            i = j
            continue
        at_line_start = False
        if c == '"' or c == "'":
            if c == '"' and i > 0 and src[i - 1] == "R":
                raw_end = _read_raw_string(src, i)
                if raw_end is not None:
                    line += src.count("\n", i, raw_end)
                    i = raw_end
                    prev_word = ""
                    continue
            j = i + 1
            while j < n and src[j] != c and src[j] != "\n":
                j += 2 if src[j] == "\\" else 1
            i = min(j + 1, n)
            prev_word = ""
            continue
        if c.isalpha() or c == "_":
            m = re.compile(r"[A-Za-z_][A-Za-z0-9_]*").match(src, i)
            word = m.group(0)
            if word == "namespace" and prev_word != "using":
                pending_namespace = True
            prev_word = word
            i = m.end()
            continue
        if c == "{":
            is_ns = pending_namespace
            body_stack.append(is_ns)
            if is_ns and first_ns_line is None:
                first_ns_line = line
            pending_namespace = False
            depth += 1
        elif c == "}":
            if body_stack:
                body_stack.pop()
            depth = max(depth - 1, 0)
        elif c == ";":
            pending_namespace = False  # ``namespace a = b;`` and ``using namespace x;`` open no body
        prev_word = ""
        i += 1
    return Scan(includes, first_ns_line)


def violations(src: str) -> List[str]:
    """Empty list = the contract holds. Each entry names one broken clause."""
    scan = scan_source(src)
    out: List[str] = []
    if len(scan.includes) != 1:
        out.append("expected exactly one include of %s, found %d (lines %s)"
                   % (HEADER, len(scan.includes), [i.line for i in scan.includes]))
    for inc in scan.includes:
        if inc.in_namespace:
            out.append("include at line %d is inside a namespace body" % inc.line)
        if inc.depth != 0:
            out.append("include at line %d is at brace depth %d, not file scope" % (inc.line, inc.depth))
        if scan.first_namespace_body_line is not None and inc.line > scan.first_namespace_body_line:
            out.append("include at line %d comes after the first namespace body (line %d)"
                       % (inc.line, scan.first_namespace_body_line))
    return out


class IncludeScopeFixtureTests(unittest.TestCase):
    """Disposable fixtures: each broken shape must be reported, each legal shape must pass."""

    def test_top_level_include_before_namespace_passes(self):
        src = '#include <QString>\n#include "PlaybackRgb16ToRgb8.h"\nnamespace\n{\nint a;\n}\n'
        self.assertEqual(violations(src), [])

    def test_path_prefixed_and_angle_forms_are_recognised(self):
        for inc in ('#include "../qt/PlaybackRgb16ToRgb8.h"\n', "#  include <PlaybackRgb16ToRgb8.h>\n",
                    '#include "sub\\PlaybackRgb16ToRgb8.h"\n'):
            with self.subTest(inc=inc):
                self.assertEqual(len(scan_source(inc).includes), 1)

    def test_include_inside_anonymous_namespace_is_reported(self):
        src = 'namespace\n{\nint a;\n#include "PlaybackRgb16ToRgb8.h"\nint b;\n}\n'
        found = violations(src)
        self.assertTrue(any("inside a namespace body" in v for v in found), found)

    def test_include_inside_named_and_nested_namespace_is_reported(self):
        for head in ("namespace foo\n{\n", "namespace a::b {\n", "namespace a { namespace\n{\n", "inline namespace v1 {\n"):
            with self.subTest(head=head):
                found = violations(head + '#include "PlaybackRgb16ToRgb8.h"\n')
                self.assertTrue(any("inside a namespace body" in v for v in found), found)

    def test_include_inside_extern_c_or_function_is_reported_as_not_file_scope(self):
        for head in ('extern "C" {\n', "void f()\n{\n", "struct S {\n"):
            with self.subTest(head=head):
                found = violations(head + '#include "PlaybackRgb16ToRgb8.h"\n}\n')
                self.assertTrue(any("not file scope" in v for v in found), found)

    def test_include_after_a_closed_namespace_is_reported_as_late(self):
        src = 'namespace\n{\nint a;\n}\n#include "PlaybackRgb16ToRgb8.h"\n'
        found = violations(src)
        self.assertTrue(any("after the first namespace body" in v for v in found), found)
        self.assertFalse(any("inside a namespace" in v for v in found), found)

    def test_missing_and_duplicate_includes_are_reported(self):
        self.assertTrue(any("found 0" in v for v in violations("int a;\n")))
        twice = '#include "PlaybackRgb16ToRgb8.h"\n#include "PlaybackRgb16ToRgb8.h"\n'
        self.assertTrue(any("found 2" in v for v in violations(twice)))

    def test_commented_and_quoted_mentions_are_not_includes(self):
        src = ('// #include "PlaybackRgb16ToRgb8.h"\n/* #include "PlaybackRgb16ToRgb8.h" */\n'
               'const char * s = "#include \\"PlaybackRgb16ToRgb8.h\\"";\n'
               'const char * r = R"x(\n#include "PlaybackRgb16ToRgb8.h"\n)x";\n'
               '#include "PlaybackRgb16ToRgb8.h" // trailing comment\n')
        self.assertEqual(violations(src), [])

    def test_braces_in_comments_strings_and_chars_do_not_move_scope(self):
        src = ('namespace\n{\nconst char * a = "{";\nchar b = \'{\';\n// {\n/* { { */\n}\n'
               'const int after_close = 1;\n')
        # the namespace is closed; an include now is file scope but late, never "inside"
        found = violations(src + '#include "PlaybackRgb16ToRgb8.h"\n')
        self.assertFalse(any("inside a namespace" in v for v in found), found)
        self.assertFalse(any("not file scope" in v for v in found), found)

    def test_using_directive_and_alias_are_not_namespace_bodies(self):
        src = ('using namespace std;\nnamespace fs = std::filesystem;\n#include "PlaybackRgb16ToRgb8.h"\n'
               'namespace\n{\nint a;\n}\n')
        self.assertEqual(violations(src), [])

    def test_backslash_continued_directive_keeps_line_numbers(self):
        src = '#define X \\\n  1\n#include "PlaybackRgb16ToRgb8.h"\n'
        self.assertEqual([i.line for i in scan_source(src).includes], [3])

    def test_no_line_number_is_pinned(self):
        pad = "int a;\n" * 500
        self.assertEqual(violations(pad + '#include "PlaybackRgb16ToRgb8.h"\n' + pad), [])

    def test_directive_state_across_multiline_block_comments_follows_translation_phase_3(self):
        # A comment is one space (translation phase 3), so a directive is only a directive when nothing but whitespace or
        # comments precede it on its logical line. The newline inside a comment therefore neither starts nor ends a line.
        inc = '#include "PlaybackRgb16ToRgb8.h"\n'
        # earlier code, a multi-line comment on its own lines, then the directive on a fresh line: counted, so a duplicate is caught
        dup = "int a;\n/* x\ny */\n" + inc + inc
        self.assertEqual([i.line for i in scan_source(dup).includes], [4, 5])
        self.assertTrue(any("found 2" in v for v in violations(dup)))
        # code on the line that opens the comment: the closing line continues that line, so "#include" there is not a directive
        # (the preprocessor leaves it as text and the compiler reports a stray '#'); it must not be counted
        self.assertEqual(scan_source("int a; /* x\ny */ " + inc).includes, [])
        # a comment that starts at a line start keeps the line-start state, so a directive on its closing line is counted,
        # and the line number is the closing line
        self.assertEqual([i.line for i in scan_source("/* x\ny */ " + inc).includes], [2])
        # two comments, then code on a later line: each directive counted once, at its own line
        both = "/* a */ /* b\nc */ " + inc + "int z;\n/* d\n*/\n" + inc
        self.assertEqual([i.line for i in scan_source(both).includes], [2, 6])


class MainWindowIncludeScopeTests(unittest.TestCase):
    def test_header_exists_and_still_demands_file_scope(self):
        text = re.sub(r"\s*//\s*|\s+", " ", HEADER_PATH.read_text(encoding="utf-8"))
        self.assertIn("Include it at file scope, never inside an anonymous namespace", text)

    def test_mainwindow_includes_the_converter_once_at_file_scope_before_any_namespace_body(self):
        src = MAINWINDOW.read_text(encoding="utf-8", errors="replace")
        self.assertEqual(violations(src), [])

    def test_mainwindow_scan_sees_the_namespace_bodies_the_check_relies_on(self):
        # Guards the guard: if the scan stopped recognising MainWindow.cpp's namespaces, "before any namespace body"
        # would pass vacuously.
        scan = scan_source(MAINWINDOW.read_text(encoding="utf-8", errors="replace"))
        self.assertIsNotNone(scan.first_namespace_body_line)
        self.assertEqual(len(scan.includes), 1)


if __name__ == "__main__":
    unittest.main()
