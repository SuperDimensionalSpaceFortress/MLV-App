"""Structural pin: MainWindow.cpp includes PlaybackRgb16ToRgb8.h exactly once, at file scope, in its leading include block.

CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1 r3 (lexical model corrected in r5). ``platform/qt/PlaybackRgb16ToRgb8.h`` declares two ``static`` functions and its own
header says "include it at file scope, never inside an anonymous namespace". r2 put the ``#include`` inside the anonymous namespace
opened for the playback helpers; it compiled only because the header's standard and project includes had already been pulled in by
earlier includes (their include guards made the nested ones no-ops). That is brittle: reorder an earlier include and the system
headers land inside ``namespace { }``.

The contract this file pins, all four together:

1. exactly one ``#include`` of ``PlaybackRgb16ToRgb8.h`` (any path prefix, quote or angle form, any letter case) in code that is
   not a comment;
2. it sits at brace depth 0, so it is not inside a namespace, an ``extern "C" { }`` block, a function or a class;
3. it comes before the first namespace BODY (``namespace [name] {``; ``using namespace x;`` and ``namespace a = b;`` do not
   count), so it is not in a later include block after a namespace has been opened and closed;
4. it is in the LEADING include block: nothing but preprocessor directives and comments comes before it. The first token that is
   not part of a directive (any declaration, ``static_assert``, ``using``, ``extern "C" {``, ``namespace``) ends that block.

It deliberately does NOT pin a line number. It is also not a C++ parser, but it follows the first three translation phases:
backslash-newline pairs are deleted before anything else (a spliced ``#inclu\\``/``de`` is one keyword, and a ``//`` comment
that ends in a backslash swallows the next line); a comment is one space and may span lines inside a directive; a ``'`` between
digits of a number (``1'000``, ``0x1'FF``) is a digit separator, not a character literal. The scan also strips string and char
literals (including raw strings written ``R"(...)"`` with an encoding prefix), reads a directive as one logical line,
and counts ``{`` / ``}`` and ``namespace`` tokens. What it does not do: evaluate ``#if`` / ``#ifdef`` (an include under ``#if 0``
or inside either branch of an ``#if`` still counts as one include), expand macros, or understand a brace written through a macro
or a digraph. A source that defeats these assumptions needs the test updated, not silently trusted.
"""

from __future__ import annotations

import bisect
import os
import random
import re
import unittest
from pathlib import Path
from typing import List, NamedTuple, Optional, Tuple

ROOT = Path(__file__).resolve().parents[2]
MAINWINDOW = ROOT / "platform" / "qt" / "MainWindow.cpp"
HEADER = "PlaybackRgb16ToRgb8.h"
HEADER_PATH = ROOT / "platform" / "qt" / HEADER

_SPLICE_RE = re.compile(r"\\\r?\n")
_WORD_RE = re.compile(r"[^\W\d]\w*")  # an identifier, including non-ASCII letters
# a preprocessing number: digits, letters, dots, exponent signs and C++14 digit separators (an apostrophe followed by a digit/letter)
_PPNUM_RE = re.compile(r"\.?[0-9](?:[eEpP][+-]|'[0-9A-Za-z_]|[0-9A-Za-z_.])*")
_RAW_PREFIXES = frozenset(("R", "LR", "uR", "UR", "u8R"))


class Include(NamedTuple):
    line: int
    target: str
    depth: int
    in_namespace: bool


class Scan(NamedTuple):
    includes: List[Include]  # every include of HEADER
    first_namespace_body_line: Optional[int]
    leading_block_end_line: Optional[int] = None  # physical line of the first token that is not a directive or comment


def is_converter_header(target: str) -> bool:
    """True when an ``#include`` header-name names HEADER on the supported Windows (case-insensitive) filesystem.

    Compares the last path component with both separators understood and letter case folded. Not handled: 8.3 short names,
    trailing dots or spaces, hard links and symlinks.
    """
    return os.path.basename(target.replace("\\", "/")).casefold() == HEADER.casefold()


def _splice(src: str) -> Tuple[str, List[int], List[int]]:
    """Translation phase 2: delete every backslash-newline. Returns the text, the index of each newline in it, and the index in
    the text where each deleted splice was, so a text index can be mapped back to its physical line."""
    pieces: List[str] = []
    splices: List[int] = []
    last = 0
    length = 0
    for m in _SPLICE_RE.finditer(src):
        pieces.append(src[last : m.start()])
        length += m.start() - last
        splices.append(length)
        last = m.end()
    pieces.append(src[last:])
    text = "".join(pieces)
    return text, [m.start() for m in re.finditer("\n", text)], splices


def _skip_blank(src: str, j: int) -> int:
    """Skip whitespace and comments up to the newline that ends the logical line (a block comment may span newlines)."""
    n = len(src)
    while j < n:
        if src[j] in " \t\r\f\v":
            j += 1
        elif src.startswith("/*", j):
            end = src.find("*/", j + 2)
            j = n if end < 0 else end + 2
        elif src.startswith("//", j):
            end = src.find("\n", j)
            j = n if end < 0 else end
        else:
            break
    return j


def _skip_literal(src: str, j: int) -> int:
    """src[j] opens a string or character literal; return the index past its closing quote, or the end of the line when unclosed."""
    quote = src[j]
    n = len(src)
    j += 1
    while j < n and src[j] != quote and src[j] != "\n":
        j += 2 if src[j] == "\\" else 1
    return j + 1 if j < n and src[j] == quote else min(j, n)


def _read_directive(src: str, i: int) -> Tuple[int, Optional[str]]:
    """src[i] is the ``#`` that starts a directive. Returns (index of the newline that ends the logical line, the header-name
    of an ``#include`` or None). Comments, including multi-line ones, may sit anywhere between the tokens."""
    n = len(src)
    j = _skip_blank(src, i + 1)
    word = _WORD_RE.match(src, j)
    target = None
    if word:
        j = word.end()
        if word.group(0) == "include":
            j = _skip_blank(src, j)
            if j < n and src[j] in '"<':
                closer = ">" if src[j] == "<" else '"'
                end = j + 1
                while end < n and src[end] != closer and src[end] != "\n":
                    end += 1
                if end < n and src[end] == closer:
                    target = src[j + 1 : end]
                    j = end + 1
                else:
                    j = end
    while j < n:
        j = _skip_blank(src, j)
        if j >= n or src[j] == "\n":
            break
        if src[j] in "\"'":
            j = _skip_literal(src, j)
        else:
            m = _PPNUM_RE.match(src, j) or _WORD_RE.match(src, j)
            j = m.end() if m else j + 1
    return min(j, n), target


def _read_raw_string(src: str, i: int):
    """src[i] is the ``"`` of ``R"delim(``; return the index just past the matching ``)delim"`` or None when it is not raw."""
    m = re.compile(r'"([^()\\\s"]{0,16})\(').match(src, i)
    if not m:
        return None
    end = src.find(")" + m.group(1) + '"', m.end())
    return len(src) if end < 0 else end + len(m.group(1)) + 2


def scan_source(src: str) -> Scan:
    """Walk ``src`` once (after phase-2 splicing), tracking comments, literals, directives, brace depth and namespace bodies."""
    text, newlines, splices = _splice(src)
    n = len(text)

    def line_at(k: int) -> int:
        """Physical line of text index ``k``: one more than the newlines before it and the splices at or before it."""
        return 1 + bisect.bisect_left(newlines, k) + bisect.bisect_right(splices, k)

    i = 0
    at_line_start = True
    depth = 0
    body_stack: List[bool] = []  # one entry per open brace: True when that brace opens a namespace body
    pending_namespace = False
    prev_word = ""
    first_ns_line: Optional[int] = None
    leading_end: Optional[int] = None
    includes: List[Include] = []
    while i < n:
        c = text[i]
        if c == "\n":
            at_line_start = True
            i += 1
            continue
        if c in " \t\r\f\v":
            i += 1
            continue
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        if c == "#" and at_line_start:
            end, target = _read_directive(text, i)
            if target is not None and is_converter_header(target):
                includes.append(Include(line_at(i), target, depth, any(body_stack)))
            i = end
            continue
        at_line_start = False
        if leading_end is None:
            leading_end = line_at(i)
        if c == '"' or c == "'":
            i = _skip_literal(text, i)
            prev_word = ""
            continue
        m = _PPNUM_RE.match(text, i)
        if m:
            i = m.end()
            prev_word = ""
            continue
        m = _WORD_RE.match(text, i)
        if m:
            word = m.group(0)
            i = m.end()
            if word in _RAW_PREFIXES and text.startswith('"', i):
                raw_end = _read_raw_string(text, i)
                if raw_end is not None:
                    i = raw_end
                    prev_word = ""
                    continue
            if word == "namespace" and prev_word != "using":
                pending_namespace = True
            prev_word = word
            continue
        if c == "{":
            is_ns = pending_namespace
            body_stack.append(is_ns)
            if is_ns and first_ns_line is None:
                first_ns_line = line_at(i)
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
    return Scan(includes, first_ns_line, leading_end)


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
        if scan.leading_block_end_line is not None and inc.line > scan.leading_block_end_line:
            out.append("include at line %d comes after the leading include block ended (first non-directive token, line %d)"
                       % (inc.line, scan.leading_block_end_line))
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
        # the real include comes first: ordinary code before it would (correctly) end the leading include block
        src = ('// #include "PlaybackRgb16ToRgb8.h"\n/* #include "PlaybackRgb16ToRgb8.h" */\n'
               '#include "PlaybackRgb16ToRgb8.h" // trailing comment\n'
               'const char * s = "#include \\"PlaybackRgb16ToRgb8.h\\"";\n'
               'const char * r = R"x(\n#include "PlaybackRgb16ToRgb8.h"\n)x";\n')
        self.assertEqual(violations(src), [])

    def test_braces_in_comments_strings_and_chars_do_not_move_scope(self):
        src = ('namespace\n{\nconst char * a = "{";\nchar b = \'{\';\n// {\n/* { { */\n}\n'
               'const int after_close = 1;\n')
        # the namespace is closed; an include now is file scope but late, never "inside"
        found = violations(src + '#include "PlaybackRgb16ToRgb8.h"\n')
        self.assertFalse(any("inside a namespace" in v for v in found), found)
        self.assertFalse(any("not file scope" in v for v in found), found)

    def test_using_directive_and_alias_are_not_namespace_bodies(self):
        # r5: the include now comes first. A using-directive or alias is an ordinary declaration, so it ends the leading
        # include block; it still opens no namespace BODY, which is what this test is about.
        usings = 'using namespace std;\nnamespace fs = std::filesystem;\n'
        tail = 'namespace\n{\nint a;\n}\n'
        self.assertEqual(violations('#include "PlaybackRgb16ToRgb8.h"\n' + usings + tail), [])
        self.assertEqual(scan_source(usings + tail).first_namespace_body_line, 4)
        found = violations(usings + '#include "PlaybackRgb16ToRgb8.h"\n' + tail)
        self.assertFalse(any("namespace body" in v for v in found), found)
        self.assertTrue(any("after the leading include block" in v for v in found), found)

    def test_backslash_continued_directive_keeps_line_numbers(self):
        src = '#define X \\\n  1\n#include "PlaybackRgb16ToRgb8.h"\n'
        self.assertEqual([i.line for i in scan_source(src).includes], [3])

    def test_no_line_number_is_pinned(self):
        pad = "#include <QString>\n" * 500  # directives only, so the leading include block is still open
        self.assertEqual(violations(pad + '#include "PlaybackRgb16ToRgb8.h"\n' + "int a;\n" * 500), [])
        self.assertEqual(scan_source(pad + '#include "PlaybackRgb16ToRgb8.h"\n').includes[0].line, 501)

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


_INC = '#include "%s"\n' % HEADER


def _mainwindow_source() -> str:
    return MAINWINDOW.read_text(encoding="utf-8", errors="replace")


def _mainwindow_with_payload_in_first_namespace(payload: str) -> str:
    """MainWindow.cpp with ``payload`` inserted on the line after the one that opens the first namespace body."""
    src = _mainwindow_source()
    first = scan_source(src).first_namespace_body_line
    lines = src.split("\n")
    lines[first:first] = [payload]
    return "\n".join(lines)


class ScannerFalsePassTests(unittest.TestCase):
    """r5: the five concrete false passes the r4 adversary demonstrated (A1-A5), each on a fresh fixture and on the real file."""

    def setUp(self):
        self.assertEqual(violations(_mainwindow_source()), [], "baseline MainWindow.cpp must satisfy the contract")

    def _assert_duplicate_in_namespace(self, found):
        self.assertTrue(any("found 2" in v for v in found), found)
        self.assertTrue(any("inside a namespace body" in v for v in found), found)

    def test_a1_multiline_block_comment_inside_a_directive_does_not_hide_a_duplicate_include(self):
        payload = '#include /* x\ny */ "%s"' % HEADER
        self._assert_duplicate_in_namespace(violations(_mainwindow_with_payload_in_first_namespace(payload)))
        self._assert_duplicate_in_namespace(violations(_INC + "namespace\n{\n" + payload + "\n}\n"))

    def test_a2_backslash_newline_splits_a_directive_keyword_without_a_space(self):
        for splice in ("\\\n", "\\\r\n"):
            with self.subTest(splice=repr(splice)):
                payload = '#inclu%sde "%s"' % (splice, HEADER)
                self._assert_duplicate_in_namespace(violations(_mainwindow_with_payload_in_first_namespace(payload)))
                self._assert_duplicate_in_namespace(violations(_INC + "namespace\n{\n" + payload + "\n}\n"))

    def test_a3_digit_separator_is_not_a_character_literal(self):
        # the adversary's exact input: ONE apostrophe on the line, so an old "everything from ' to end of line" lexer swallowed the newline
        exact = 'static_assert(1\'000 == 1000, "");\n' + _INC.rstrip("\n")
        self._assert_duplicate_in_namespace(violations(_mainwindow_with_payload_in_first_namespace(exact)))
        self._assert_duplicate_in_namespace(violations(_INC + "namespace\n{\n" + exact + "\n}\n"))
        for number in ("1'000", "0x1'FF", "0b1'0", "1'000'000ull", "1'0.5'0", "1e+1'0", ".5'0"):
            with self.subTest(number=number):
                # an odd number of apostrophes on the line is what made the old lexer open a character literal that never closed
                expr = number if number.count("'") % 2 else number + " + 1'0"
                payload = 'auto v = %s;\n%s' % (expr, _INC.rstrip("\n"))
                self._assert_duplicate_in_namespace(violations(_mainwindow_with_payload_in_first_namespace(payload)))
                self._assert_duplicate_in_namespace(violations(_INC + "namespace\n{\n" + payload + "\n}\n"))

    def test_a4_ordinary_declaration_before_the_include_ends_the_leading_block(self):
        src = _mainwindow_source()
        self.assertEqual(src.count(_INC), 1)
        found = violations(src.replace(_INC, 'static_assert(true, "");\n' + _INC))
        self.assertTrue(any("after the leading include block" in v for v in found), found)
        found = violations('#include <QString>\nint a;\n' + _INC + "namespace\n{\n}\n")
        self.assertTrue(any("after the leading include block" in v for v in found), found)

    def test_a5_header_name_case_variants_are_the_same_header_on_windows(self):
        for spelling in (HEADER.lower(), HEADER.upper(), HEADER.swapcase(), "../qt/" + HEADER.lower(), "sub\\" + HEADER.upper()):
            for form in ('#include "%s"', "#include <%s>"):
                with self.subTest(spelling=spelling, form=form):
                    payload = form % spelling
                    self._assert_duplicate_in_namespace(violations(_mainwindow_with_payload_in_first_namespace(payload)))
                    self._assert_duplicate_in_namespace(violations(_INC + "namespace\n{\n" + payload + "\n}\n"))

    def test_header_name_comparison_is_explicit_about_case_and_separators(self):
        for same in (HEADER, HEADER.lower(), HEADER.upper(), "qt/" + HEADER.swapcase(), "..\\qt\\" + HEADER.lower(), "a/../" + HEADER):
            self.assertTrue(is_converter_header(same), same)
        for other in ("", "x" + HEADER, HEADER + "x", HEADER[:-2], HEADER.replace("16", "32"), HEADER + "/", "PlaybackRgb16ToRgb8_h"):
            self.assertFalse(is_converter_header(other), other)

    def test_other_header_names_are_still_not_the_converter_header(self):
        for name in ("PlaybackRgb16ToRgb8Extra.h", "XPlaybackRgb16ToRgb8.h", "PlaybackRgb16ToRgb8.hpp", "PlaybackRgb16ToRgb8.hh"):
            with self.subTest(name=name):
                self.assertEqual(scan_source('#include "%s"\n' % name).includes, [])

    def test_a6_non_ascii_identifier_does_not_break_the_scan(self):
        found = violations("#include <QString>\n" + _INC + "static int π = 0;\nnamespace\n{\nint a;\n}\n")
        self.assertEqual(found, [])
        self.assertEqual(violations(_mainwindow_with_payload_in_first_namespace("static int π = 0;")), [])

    def test_positive_controls_legitimate_lexical_shapes_keep_their_verdict(self):
        # a multi-line comment inside a lone directive, a header-name that contains "//", and a "spliced" line comment
        self.assertEqual([i.line for i in scan_source('#include /* x\ny */ "%s"\n' % HEADER).includes], [1])
        self.assertEqual(len(scan_source("#include <a//b/%s>\n" % HEADER).includes), 1)
        self.assertEqual(scan_source("// note \\\n" + _INC).includes, [])
        self.assertEqual(scan_source("/\\\n/ " + _INC).includes, [])
        # a splice inside the header name and CRLF splices are removed, not replaced by a space
        self.assertEqual(len(scan_source('#include "Playback\\\nRgb16ToRgb8.h"\n').includes), 1)
        self.assertEqual([i.line for i in scan_source('#define X \\\r\n 1\r\n#include\\\r\n "%s"\r\n' % HEADER).includes], [3])
        # real character literals still hide braces and quotes, with and without an encoding prefix or an escaped quote
        for lit in ("'{'", "u8'}'", "L'{'", "'\\''", "'\"'"):
            with self.subTest(lit=lit):
                scan = scan_source("char c = %s;\nnamespace\n{\n}\n" % lit)
                self.assertEqual(scan.first_namespace_body_line, 3)
        # digit separators do not break what follows: the next line's directive, namespace and braces are still seen
        scan = scan_source("int n = 1'000 + 0x1'F;\n" + _INC + "namespace\n{\nint a;\n}\n")
        self.assertEqual([i.line for i in scan.includes], [2])
        self.assertEqual(scan.first_namespace_body_line, 4)
        # legitimate placement: before ordinary declarations and before the namespace, after every kind of directive and comment
        lead = ('#pragma once\n#define X 1\n#define Y(a) \\\n  (a)\n/* c\nd */\n// e\n#if 1\n#include <QString>\n#endif\n')
        self.assertEqual(violations(lead + _INC + 'int a;\nstatic_assert(true, "");\nnamespace\n{\nint b;\n}\n'), [])
        self.assertEqual(violations(_INC + "using namespace std;\nnamespace fs = std::filesystem;\nnamespace\n{\n}\n"), [])
        # a raw string with an encoding prefix hides an include-shaped line
        self.assertEqual(scan_source('auto s = u8R"x(\n' + _INC + ')x";\n').includes, [])

    def test_generated_programs_agree_with_the_construction_oracle(self):
        """Differential check: random programs built from fragments whose effect is known by construction. The oracle never
        runs the scanner: it records, while emitting, each include's physical line, brace depth and namespace nesting, the first
        namespace body line and the first code-token line."""
        rng = random.Random(1221)
        names = [HEADER, HEADER.lower(), HEADER.upper(), HEADER.swapcase(), "../qt/" + HEADER, "sub\\" + HEADER.lower()]
        include_forms = [  # (template, line offset of the '#' inside the fragment)
            ('#include "%s"\n', 0), ("#  include <%s>\n", 0), ('#include /* c\nd */ "%s"\n', 0), ('#inclu\\\nde "%s"\n', 0),
            ('#include "%s" // t\n', 0), ('/* a */ #include "%s"\n', 0), ('/* a\nb */ #include "%s"\n', 1),
            ('#include "%s" /* x\ny */\n', 0), ('#\\\ninclude "%s"\n', 0), ('#include\\\r\n "%s"\r\n', 0)]
        neutral = ['// #include "H" {\n', '/* x\n#include "H"\n{ */\n', '// spliced \\\n#include "H"\n', "#define Y 1\n", "#pragma once\n",
                   "#define Z(a) \\\n  a\n", "/* a */ /* b\nc */\n", "\n", "#include <QString>\n", '#include "PlaybackRgb16ToRgb8Extra.h"\n']
        code = ['const char * s = "#include \\"H\\" {";\n', 'auto r = R"x(\n#include "H"\n{\n)x";\n', "char c = '{';\n", "int n = 1'000;\n",
                "int π = 0;\n", "int a;\n", 'static_assert(1\'000 == 1000, "");\n', "int x = 0x1'F + 0b1'0 + 1'0.5'0;\n",
                "using namespace std;\n"]

        def build():
            parts, stack, includes = [], [], []
            state = {"line": 1, "first_ns": None, "lead_end": None}

            def put(text, hash_offset=None, code_offset=None, ns_offset=None):
                if hash_offset is not None:
                    includes.append((state["line"] + hash_offset, len(stack), any(stack)))
                if code_offset is not None and state["lead_end"] is None:
                    state["lead_end"] = state["line"] + code_offset
                if ns_offset is not None and state["first_ns"] is None:
                    state["first_ns"] = state["line"] + ns_offset
                parts.append(text)
                state["line"] += text.count("\n")

            def inc():
                template, off = rng.choice(include_forms)
                put(template % rng.choice(names), hash_offset=off)

            def structure():
                kind = rng.randrange(4)
                if kind == 0:
                    put("namespace\n{\n", code_offset=0, ns_offset=1)
                    stack.append(True)
                elif kind == 1:
                    put("namespace n {\n", code_offset=0, ns_offset=0)
                    stack.append(True)
                elif kind == 2:
                    put('extern "C" {\n', code_offset=0)
                    stack.append(False)
                elif stack:
                    put("}\n", code_offset=0)
                    stack.pop()

            def filler():
                pick = rng.random()
                if pick < 0.45:
                    put(rng.choice(neutral))
                elif pick < 0.8:
                    put(rng.choice(code), code_offset=0)
                else:
                    structure()

            if rng.random() < 0.5:  # skeleton that satisfies the contract at the start, then an arbitrary tail
                for _ in range(rng.randrange(0, 5)):
                    put(rng.choice(neutral))
                inc()
                for _ in range(rng.randrange(0, 8)):
                    filler()
            else:
                for _ in range(rng.randrange(1, 14)):
                    inc() if rng.random() < 0.2 else filler()
            first_ns, lead_end = state["first_ns"], state["lead_end"]
            ok = (len(includes) == 1 and includes[0][1] == 0 and not includes[0][2]
                  and (first_ns is None or includes[0][0] <= first_ns) and (lead_end is None or includes[0][0] <= lead_end))
            return "".join(parts), includes, ok

        mismatches, accepted, rejected = [], 0, 0
        for index in range(600):
            src, expected, ok = build()
            got = [(i.line, i.depth, i.in_namespace) for i in scan_source(src).includes]
            verdict = violations(src) == []
            accepted += ok
            rejected += not ok
            if got != expected or verdict != ok:
                mismatches.append((index, expected, got, ok, verdict, src))
        self.assertGreaterEqual(accepted, 40)
        self.assertGreaterEqual(rejected, 40)
        self.assertEqual([m[:5] for m in mismatches[:3]], [], "%d of 600 programs disagree; first source: %r"
                         % (len(mismatches), mismatches[0][5][:300] if mismatches else ""))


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
        # likewise for the leading block: it must end (the file has code) and end after the converter include
        self.assertIsNotNone(scan.leading_block_end_line)
        self.assertGreater(scan.leading_block_end_line, scan.includes[0].line)


if __name__ == "__main__":
    unittest.main()
