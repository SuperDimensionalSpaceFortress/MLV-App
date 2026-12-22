"""Structural pin: MainWindow.cpp includes PlaybackRgb16ToRgb8.h exactly once, in its leading include block.

CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1 (guard replaced in r7). ``platform/qt/PlaybackRgb16ToRgb8.h`` declares two ``static``
functions and its own header says "include it at file scope, never inside an anonymous namespace". r2 put the ``#include``
inside an anonymous namespace; it compiled only because earlier includes had already pulled in everything the header needs.

This is not a C++ parser. r3 to r6 lexed the whole file, and every gap in that model (raw strings, literals in directives, GNU
splices) could hide a second include. The guard now makes two independent checks, each with known limits:

1. PREFIX. A small lexer reads the start of the file and accepts only whitespace, comments, one U+FEFF at offset 0 and
   directives. Anything else ends the prefix: the first code token, a backslash-newline (also with blanks between the two),
   ``??/``, a lone CR, an unterminated comment, a quote or backslash in a directive other than ``#include``, or an ``#include``
   that is not one header-name closed on its line. Exactly one include of the header must sit inside the prefix. That proves only
   that, in this file's own text as the lexer reads it, nothing but whitespace, comments, that U+FEFF and directives comes before
   the include, not what scope it is compiled in: nothing is preprocessed and no earlier included file is read. Known hole: a file
   that includes itself through a conditional that opens a scope is not detected (A1, card INCLUDE-SCOPE-COMPILER-BACKED-1).
2. MENTIONS. The header's file name followed by a closing ``"`` or ``>`` must occur exactly once in the WHOLE file, in each of
   three views: the raw text, the text with standard splices deleted, and the text with GNU-style splices deleted and ``??/``
   read as a backslash. Comments and strings are not excluded: a delimited mention there is rejected too.

No line number is pinned. The limits are listed in docs/playback-rgb16-to-rgb8-actual-team.md.
"""

from __future__ import annotations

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

_WORD_RE = re.compile(r"[^\W\d]\w*")
# A splice in either reading, a trigraph backslash, or a CR that is not part of CRLF. The prefix never models these; it ends there.
_PREFIX_ENDER_RE = re.compile(r"\\[ \t\f\v]*[\r\n]|\?\?/|\r(?!\n)")
_STANDARD_SPLICE_RE = re.compile(r"\\\r?\n")
_GNU_SPLICE_RE = re.compile(r"\\[ \t\f\v]*(?:\r\n|\r|\n)")
_MENTION_RE = re.compile(r'(?i)playbackrgb16torgb8\.h[ .]*[">]')
_VIEWS = ("raw", "standard-splice", "GNU-splice")


class Scan(NamedTuple):
    prefix_includes: List[int]  # line of each include of HEADER inside the prefix
    prefix_end_line: Optional[int]  # line where the prefix ended, None when the whole file is prefix
    mentions: Tuple[int, ...]  # delimited mentions of HEADER in the whole file, one count per view


def is_converter_header(target: str) -> bool:
    """True when an ``#include`` header-name names HEADER on the supported Windows (case-insensitive) filesystem.

    Compares the last path component with both separators understood and letter case folded. Not handled: 8.3 short names,
    trailing dots or spaces, hard links and symlinks.
    """
    return os.path.basename(target.replace("\\", "/")).casefold() == HEADER.casefold()


def _skip_blank(text: str, j: int, newlines: bool = False) -> Optional[int]:
    """Skip blanks and comments (and newlines on request). None when a block comment never closes."""
    n = len(text)
    while j < n:
        if text[j] in " \t\f\v\r" or (newlines and text[j] == "\n"):  # a CR here is always followed by LF
            j += 1
        elif text.startswith("//", j):
            end = text.find("\n", j)
            j = n if end < 0 else end
        elif text.startswith("/*", j):
            end = text.find("*/", j + 2)
            if end < 0:
                return None
            j = end + 2
        else:
            break
    return j


def _read_directive(text: str, i: int) -> Optional[Tuple[int, Optional[str]]]:
    """text[i] is the ``#``. Returns (index of the newline or end of text, header-name of an ``#include`` or None), or None when
    the directive is outside the accepted grammar."""
    n = len(text)
    j = _skip_blank(text, i + 1)
    if j is None:
        return None
    word = _WORD_RE.match(text, j)
    if word:
        j = word.end()
    if word and word.group(0) == "include":
        j = _skip_blank(text, j)
        closer = None if j is None else {'"': '"', "<": ">"}.get(text[j : j + 1])
        if closer is None:
            return None
        end = text.find(closer, j + 1)
        if end < 0 or "\n" in text[j:end]:
            return None
        target = text[j + 1 : end]
        j = _skip_blank(text, end + 1)
        return (j, target) if j is not None and text[j : j + 1] in ("", "\n") else None
    while True:
        j = _skip_blank(text, j)
        if j is None or (j < n and text[j] in "\"'\\"):
            return None
        if j >= n or text[j] == "\n":
            return j, None
        j += 1


def _scan_prefix(src: str) -> Tuple[List[int], Optional[int]]:
    """Read the leading block. A directive or comment cut short by a prefix ender is not accepted, so its include is not counted."""
    ender = _PREFIX_ENDER_RE.search(src)
    text = src[: ender.start()] if ender else src
    n = len(text)
    includes: List[int] = []
    i = 1 if text.startswith("\ufeff") else 0

    def line_at(k: int) -> int:
        return 1 + text.count("\n", 0, k)

    while True:
        j = _skip_blank(text, i, newlines=True)
        if j is None:
            return includes, line_at(i)
        if j >= n:
            return includes, line_at(n) if ender else None
        directive = _read_directive(text, j) if text[j] == "#" else None
        if directive is None or (directive[0] >= n and ender):
            return includes, line_at(j)
        i, target = directive
        if target is not None and is_converter_header(target):
            includes.append(line_at(j))


def mention_counts(src: str) -> Tuple[int, ...]:
    """Delimited mentions of HEADER in the raw text and in the two spliced views, in the order of ``_VIEWS``."""
    views = (src, _STANDARD_SPLICE_RE.sub("", src), _GNU_SPLICE_RE.sub("", src.replace("??/", "\\")))
    return tuple(len(_MENTION_RE.findall(view)) for view in views)


def scan_source(src: str) -> Scan:
    includes, end_line = _scan_prefix(src)
    return Scan(includes, end_line, mention_counts(src))


def violations(src: str) -> List[str]:
    """Empty list = both checks passed (known limits apply). Each entry names one broken clause."""
    scan = scan_source(src)
    out: List[str] = []
    if len(scan.prefix_includes) != 1:
        out.append("expected exactly one include of %s in the leading include block, found %d (lines %s); the block ended at line %s"
                   % (HEADER, len(scan.prefix_includes), scan.prefix_includes, scan.prefix_end_line))
    for view, count in zip(_VIEWS, scan.mentions):
        if count != 1:
            out.append("expected exactly one quoted or bracketed mention of %s in the file, found %d in the %s view"
                       % (HEADER, count, view))
    return out


_INC = '#include "%s"' % HEADER
_FIRST_NAMESPACE_RE = re.compile(r"(?m)^namespace\r?\n\{\r?\n")


def _mainwindow_source() -> str:
    # bytes, not read_text: universal newlines would turn a lone CR into a newline the compiler may not see
    return MAINWINDOW.read_bytes().decode("utf-8", errors="replace")


def _in_tail(payload: str) -> Tuple[Tuple[str, str], ...]:
    """The payload after the real include, inside the first anonymous namespace: a minimal fixture and the real file."""
    src = _mainwindow_source()
    at = _FIRST_NAMESPACE_RE.search(src).end()
    return (("minimal", _INC + "\nnamespace\n{\n" + payload + "\n}\n"), ("MainWindow.cpp", src[:at] + payload + "\n" + src[at:]))


def _before_include(payload: str) -> Tuple[Tuple[str, str], ...]:
    """The payload on its own line just before the real include: a minimal fixture and the real file."""
    src = _mainwindow_source()
    at = src.index(_INC)
    return (("minimal", "#include <QString>\n" + payload + "\n" + _INC + "\nint a;\n"),
            ("MainWindow.cpp", src[:at] + payload + "\n" + src[at:]))


def _instead_of_include(payload: str) -> Tuple[Tuple[str, str], ...]:
    """The payload in place of the real include: a minimal fixture and the real file."""
    return (("minimal", "#include <QString>\n" + payload + "\nint a;\n"),
            ("MainWindow.cpp", _mainwindow_source().replace(_INC, payload)))


# A1-A3 verbatim from adversary-2e8281eb.json; %s is the live duplicate each one hid from the r5 scanner.
_A1 = 'const char * adversary_probe = R"x(\n)x\\\n"\nR"trap(\n)x";\n%s\n// )trap"'
_A2 = 'const char * adversary_probe = R""(\nR"trap(\n)"";\n%s\n// )trap"'
_A3 = '#define MLV_ADVERSARY_PROBE R"x(\nR"trap(\n)x"\n%s\n// )trap"\n#undef MLV_ADVERSARY_PROBE'

_SPLICES = (("standard", "\\\n"), ("standard CRLF", "\\\r\n"), ("GNU space", "\\ \n"), ("GNU tab", "\\\t\n"), ("CR only", "\\\r"),
            ("trigraph", "??/\n"))


class ScannerFalsePassTests(unittest.TestCase):
    """Every shape that must be rejected, each as a minimal fixture and injected in memory into the real MainWindow.cpp.

    These tests only ask for a non-empty ``violations`` list, so they can also be run against an older scanner."""

    def setUp(self):
        self.assertEqual(violations(_mainwindow_source()), [], "baseline MainWindow.cpp must satisfy the contract")

    def _assert_rejected(self, fixtures):
        for where, src in fixtures:
            with self.subTest(where=where):
                self.assertNotEqual(violations(src), [])

    def test_a1_spliced_raw_string_terminator(self):
        self._assert_rejected(_in_tail(_A1 % _INC))

    def test_a2_raw_string_with_a_quote_delimiter(self):
        self._assert_rejected(_in_tail(_A2 % _INC))

    def test_a3_raw_string_inside_a_directive(self):
        self._assert_rejected(_in_tail(_A3 % _INC))

    def test_a4_gnu_splice_with_a_space_in_the_directive_keyword(self):
        self._assert_rejected(_in_tail('#inclu\\ \nde "%s"' % HEADER))

    def test_a4_gnu_splice_with_a_tab_in_the_directive_keyword(self):
        self._assert_rejected(_in_tail('#inclu\\\t\nde "%s"' % HEADER))

    def test_header_name_split_by_each_kind_of_splice_in_the_tail(self):
        for name, splice in _SPLICES:
            with self.subTest(splice=name):
                self._assert_rejected(_in_tail('#include "Playback%sRgb16ToRgb8.h"' % splice))

    def test_literal_or_digit_separator_in_a_prefix_directive(self):
        for payload in ('#define X R"(text)"', '#pragma message("x")', "#if 1'000\n#endif"):
            with self.subTest(payload=payload):
                self._assert_rejected(_before_include(payload))

    def test_import_and_include_next(self):
        for keyword in ("import", "include_next"):
            payload = '#%s "%s"' % (keyword, HEADER)
            with self.subTest(keyword=keyword):
                self._assert_rejected(_before_include(payload))
                self._assert_rejected(_instead_of_include(payload))
                self._assert_rejected(_in_tail(payload))

    def test_commented_delimited_mention_in_the_tail(self):
        self._assert_rejected(_in_tail('// "%s"' % HEADER))

    def test_trailing_dot_spelling(self):
        payload = '#include "%s."' % HEADER
        self._assert_rejected(_in_tail(payload))
        self._assert_rejected(_instead_of_include(payload))

    def test_ordinary_declaration_before_the_include_ends_the_leading_block(self):
        for payload in ('static_assert(true, "");', "int a;", "using namespace std;", 'extern "C" {'):
            with self.subTest(payload=payload):
                self._assert_rejected(_before_include(payload))

    def test_lone_spliced_include_in_the_prefix(self):
        # accepted before r7: splices are no longer modelled, they end the prefix
        self._assert_rejected(_instead_of_include('#inclu\\\nde "%s"' % HEADER))


class IncludeScopeFixtureTests(unittest.TestCase):
    """Legal shapes must pass, and a rejection must name the clause that was broken."""

    def _assert_accepted(self, fixtures):
        for where, src in fixtures:
            with self.subTest(where=where):
                self.assertEqual(violations(src), [])

    def test_accepted_include_forms_in_the_prefix(self):
        for form in ('#include "../qt/%s"' % HEADER, '#include "sub\\%s"' % HEADER, "#include <%s>" % HEADER,
                     '#include "%s"' % HEADER.lower(), "#include <%s>" % HEADER.upper(), '#  include "%s"' % HEADER,
                     '#include /* x\ny */ "%s"' % HEADER):
            with self.subTest(form=form):
                self._assert_accepted(_instead_of_include(form))

    def test_byte_order_mark_is_accepted_at_offset_zero_only(self):
        self._assert_accepted((("minimal", "\ufeff" + _INC + "\nint a;\n"), ("MainWindow.cpp", "\ufeff" + _mainwindow_source())))
        self.assertNotEqual(violations("\n\ufeff" + _INC + "\n"), [])

    def test_mention_without_a_closing_delimiter_is_accepted(self):
        self._assert_accepted(_in_tail("// the converter lives in %s, included above." % HEADER))

    def test_include_inside_a_namespace_or_other_block_is_not_in_the_leading_block(self):
        for head in ("namespace\n{\n", "namespace foo\n{\n", "namespace a::b {\n", 'extern "C" {\n', "void f()\n{\n", "struct S {\n"):
            with self.subTest(head=head):
                found = violations(head + _INC + "\n}\n")
                self.assertEqual(len(found), 1, found)
                self.assertIn("in the leading include block, found 0 (lines []); the block ended at line 1", found[0])

    def test_include_after_a_closed_namespace_is_late(self):
        found = violations("#include <QString>\nnamespace\n{\nint a;\n}\n" + _INC + "\n")
        self.assertEqual(len(found), 1, found)
        self.assertIn("found 0 (lines []); the block ended at line 2", found[0])

    def test_missing_and_duplicate_includes_name_both_clauses(self):
        self.assertEqual(scan_source("int a;\n"), Scan([], 1, (0, 0, 0)))
        self.assertEqual(len(violations("int a;\n")), 4)
        self.assertEqual(scan_source(_INC + "\n" + _INC), Scan([1, 2], None, (2, 2, 2)))
        self.assertEqual(len(violations(_INC + "\n" + _INC)), 4)

    def test_each_view_catches_the_splice_it_exists_for(self):
        expected = {"standard": (1, 2, 2), "standard CRLF": (1, 2, 2), "GNU space": (1, 1, 2), "GNU tab": (1, 1, 2),
                    "CR only": (1, 1, 2), "trigraph": (1, 1, 2)}
        for name, splice in _SPLICES:
            with self.subTest(splice=name):
                src = _INC + '\nint a;\n#include "Playback%sRgb16ToRgb8.h"\n' % splice
                self.assertEqual(scan_source(src).mentions, expected[name])

    def test_an_include_cut_short_by_a_prefix_ender_is_not_counted(self):
        for tail in (" \\\n", " // note \\\n", " // note ??/\n", " // note\rint a;\n", " /* open", " junk\n"):
            with self.subTest(tail=tail):
                self.assertEqual(scan_source(_INC + tail).prefix_includes, [])

    def test_no_line_number_is_pinned(self):
        src = "#include <QString>\n" * 500 + _INC + "\n" + "int a;\n" * 500
        self.assertEqual(violations(src), [])
        self.assertEqual(scan_source(src), Scan([501], 502, (1, 1, 1)))

    def test_header_name_comparison_is_explicit_about_case_and_separators(self):
        for same in (HEADER, HEADER.lower(), HEADER.upper(), "qt/" + HEADER.swapcase(), "..\\qt\\" + HEADER.lower(), "a/../" + HEADER):
            self.assertTrue(is_converter_header(same), same)
        for other in ("", "x" + HEADER, HEADER + "x", HEADER[:-2], HEADER.replace("16", "32"), HEADER + "/", "PlaybackRgb16ToRgb8_h"):
            self.assertFalse(is_converter_header(other), other)

    def test_generated_programs_agree_with_the_construction_oracle(self):
        """Differential check. The oracle never runs the scanner. While emitting a program it records two facts: whether the
        include was placed while the prefix was still open, and whether another delimited mention was emitted anywhere."""
        rng = random.Random(1221)
        names = (HEADER, HEADER.lower(), HEADER.upper(), HEADER.swapcase(), "../qt/" + HEADER, "sub\\" + HEADER.lower())
        forms = ('#include "%s"\n', "#  include <%s>\n", '#include /* c\nd */ "%s"\r\n', '#include "%s" // it\'s "here"\n',
                 '/* a\nb */ #include "%s"\n', '#include "%s" /* x\ny */\n', '# /* c */ include"%s"\n')
        neutral = ("// don't \"quote\" {\n", "/* x\n#include \"H\"\n{ */\n", "#define Y 1\n", "#pragma once\r\n", "/* a */ /* b\nc */\n",
                   "\n", "#include <QString>\n", '#include "PlaybackRgb16ToRgb8Extra.h"\n', "#if A // it's\n#endif\n", "#\n",
                   "// see %s, below\n" % HEADER)
        enders = ("int a;\n", "namespace\n{\n}\n", 'extern "C" {\n}\n', '#define S "x"\n', '#pragma message("x")\n', "#if 1'000\n#endif\n",
                  '#define X R"(t)"\n', "#define L \\\n 1\n", "#define L \\ \n 1\n", "// note \\\n", "// note ??/\n", "// a\rb\n",
                  "/* a \\\t\nb */\n", "#include MACRO\n", "%:define A\n")
        tail = ('auto r = R"x(\n#include "H"\n{\n)x";\n', 'auto q = R""(\n)"";\n', '#define M R"y(\n)y"\n', "int n = 1'000;\n",
                "char c = '\"';\n", 'const char * s = "a\\\nb";\n', "int \\ \nb;\n", "int \u03c0 = 0;\n", "// a ??/\nb\n", "}\n",
                '#include "PlaybackRgb16ToRgb8.hpp"\n', "// %s, no delimiter\n" % HEADER)
        hiders = ("%s", _A1, _A2, _A3, "/* %s */", 'auto z = R"z(\n%s\n)z";', "int v = 1'000; // %s", "#if 0\n%s\n#endif")

        def duplicate():
            text = rng.choice(('#include "%s"', "#include <%s>", '#import "%s"', '#include "%s."', '"%s"')) % rng.choice(names)
            # right to left, so a splice never lands inside another one: "??/" + "\\" + newline would leave a stray backslash
            for at in sorted((rng.randrange(1, len(text)) for _ in range(rng.randrange(0, 3))), reverse=True):
                text = text[:at] + rng.choice(_SPLICES)[1] + text[at:]
            return rng.choice(hiders) % text + "\n"

        def build():
            parts = [rng.choice(neutral) for _ in range(rng.randrange(0, 5))]
            prefix_open = rng.random() >= 0.25
            if not prefix_open:
                parts.append(rng.choice(enders))
                parts.extend(rng.choice(neutral) for _ in range(rng.randrange(0, 3)))
            has_include = rng.random() < 0.9
            if has_include:
                parts.append(rng.choice(forms) % rng.choice(names))
            rest = [rng.choice(tail) for _ in range(rng.randrange(0, 8))]
            has_duplicate = rng.random() < 0.35
            if has_duplicate:
                rest.insert(rng.randrange(0, len(rest) + 1), duplicate())
            return "".join(parts + rest), has_include and prefix_open, has_duplicate

        mismatches, accepted = [], 0
        for index in range(600):
            src, placed_in_prefix, other_mention = build()
            expected = placed_in_prefix and not other_mention
            accepted += expected
            if (violations(src) == []) != expected:
                mismatches.append((index, placed_in_prefix, other_mention, src))
        self.assertGreaterEqual(accepted, 150)
        self.assertGreaterEqual(600 - accepted, 150)
        self.assertEqual(len(mismatches), 0, "of 600 programs disagree; first: %r" % (mismatches[:1],))


class MainWindowIncludeScopeTests(unittest.TestCase):
    def test_header_exists_and_still_demands_file_scope(self):
        text = re.sub(r"\s*//\s*|\s+", " ", HEADER_PATH.read_text(encoding="utf-8"))
        self.assertIn("Include it at file scope, never inside an anonymous namespace", text)

    def test_mainwindow_includes_the_converter_once_in_its_leading_include_block(self):
        self.assertEqual(violations(_mainwindow_source()), [])

    def test_mainwindow_scan_is_not_vacuous(self):
        # Guards the guard: the prefix must end (the file has code), and end after the converter include.
        scan = scan_source(_mainwindow_source())
        self.assertEqual(len(scan.prefix_includes), 1)
        self.assertIsNotNone(scan.prefix_end_line)
        self.assertGreater(scan.prefix_end_line, scan.prefix_includes[0])
        self.assertEqual(scan.mentions, (1, 1, 1))


if __name__ == "__main__":
    unittest.main()
