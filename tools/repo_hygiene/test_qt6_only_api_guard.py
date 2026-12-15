"""Guard the viewer double-click headers against Qt 6-only QMouseEvent API with no Qt 5 branch.

PLAYER-DOUBLECLICK-FULLSCREEN-1 r3 (PR 856, opus key3 r2 H1; CoS record 010675f): Qt 5 is a
documented, supported kit (docs/11-build-macos-linux.md; .github/workflows/macOS-Intel.yml builds
the macOS Intel release with qt@5), but no PR check compiles it, because that workflow runs only on
workflow_dispatch. ``QMouseEvent::position()`` / ``globalPosition()`` / ``scenePosition()`` exist
only in Qt 6.0+, so a call outside a ``QT_VERSION_CHECK(6, ...)`` branch breaks the Qt 5 build of
MainWindow.cpp unseen. This test reads the scoped headers' text and fails on any such call that is
not inside the Qt 6 arm of a version check (precedent: GpuWindowViewerInputForwarder.h).
"""
from __future__ import annotations

import bisect
import re
import sys
import unittest
from pathlib import Path
from typing import NamedTuple
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SCOPED_HEADERS = (
    ROOT / "platform" / "qt" / "ViewerDoubleClickFilter.h",
    ROOT / "platform" / "qt" / "ViewerDoubleClickPolicy.h",
)

# A member access of a Qt 6.0+ only QMouseEvent/QSinglePointEvent accessor: `->position`,
# `.position`, and the global/scene variants, with or without grouping parentheses before the call
# (r3 adversary A3: `(e->position)()`). `QMouseEvent::position()` does not match.
# A qualified member name (`e->QMouseEvent::position()`, pass 2 A2) names the same accessor.
# An identifier character: a word character, a combining mark, `$` (GCC/Clang accept it), or a universal
# character name (`Ω`, `\U000003A9`), so `positionΩ` and `positionq<U+0301>` are other names.
# Every non-ASCII character counts: identifiers take letters, marks (Mn and Mc) and digits from many scripts,
# and a lexical scan over-approximates by never ending a name at a non-ASCII character.
# C++23 adds the delimited `\u{41}` and the named `\N{LATIN CAPITAL LETTER A}` forms (pass 7 A5).
IDENT_CHAR = r"(?:[A-Za-z0-9_$\u0080-\U0010ffff]|\\u[0-9A-Fa-f]{4}|\\U[0-9A-Fa-f]{8}|\\u\{[0-9A-Fa-f]+\}|\\N\{[^{}\n]*\})"
# The name must not itself be a qualifier: `e->position::localPos()` is a member named localPos (pass 7 A8).
QT6_ONLY_CALL = re.compile(
    r"(?:->|\.)\s*(?:::\s*)?(?:" + IDENT_CHAR + r"+\s*::\s*)*(?:position|globalPosition|scenePosition)(?!" + IDENT_CHAR + r")(?!\s*::)"
)
# `%:` is the digraph spelling of `#` (pass 2 A3).
DIRECTIVE = re.compile(r"^\s*(?:#|%:)\s*(if|ifdef|ifndef|elif|elifdef|elifndef|else|endif)\b(.*)$")
PREPROCESSOR = re.compile(r"^\s*(?:#|%:)")
# #include / #import inject tokens a lexical scan cannot see, so nothing joins across one.
INCLUDE = re.compile(r"^\s*(?:#|%:)\s*(?:include|include_next|import)\b")
# The tail of the code before a barrier: a member operator, then the qualifier chain written so far
# (`e->`, `e.`, `e->QMouseEvent`, `e->QMouseEvent::`), which a later arm can complete with the name.
# Any identifier initial counts (`(?!\d)`, as QT6_ONLY_CALL's identifier characters do), not only an ASCII one.
DANGLING_MEMBER_TAIL = re.compile(
    r"(?:->|(?<!\.)\.)\s*(?:::\s*)?(?:(?!\d)" + IDENT_CHAR + r"+\s*::\s*)*(?:(?!\d)" + IDENT_CHAR + r"+\s*)?$"
)
# `1.` / `0x1.` / `1'000.` end in a floating-point dot; `1_event.` / `1_event$2.` (user-defined literals) do not:
# the whole identifier-and-digit run before the dot must be a plain number.
IDENT_RUN = re.compile(r"(?:" + IDENT_CHAR + r"|')+$")
PLAIN_NUMBER = re.compile(r"0[xX][\da-fA-F']*|\d[\d']*")
# A backslash, optional blanks (the compiler accepts them), and the newline: a line splice.
SPLICE = re.compile(r"\\[ \t\v\f]*\r?\n")
# `<...>` (and `"..."`, which has no escapes) is a header name, not code, only where the compiler lexes one
# (_opens_header_name): after `#include`, `#include_next`, `#import`, `#embed` and `#pragma GCC dependency` (pass 6
# A2), and in `#pragma include_alias(<a.h>, <b.h>)` (pass 7 A4); and as the operand of `__has_include(`,
# `__has_include_next(`, `__has_embed(` or a macro this file defines as one of them (pass 7 A4, pass 8 A10), only on
# an #if / #elif line, where the operator is evaluated: in code or a #define body the spelling is an ordinary name
# (pass 7 A5, pass 8 A2, pass 9 A3). The name must be a whole identifier (`pick$__has_include(` is an ordinary call).
# A line-start `import` is an ordinary name: this guard protects builds without C++20 modules, where
# `import < e->position().x();` is a comparison (pass 8 A1, pass 9 A1).
HEADER_DIRECTIVE_OPEN = re.compile(
    r"^\s*(?:#|%:)\s*(?:include|include_next|import|embed|pragma\s+GCC\s+dependency|pragma\s+include_alias\s*\((?:.*,)?)\s*$"
)
CONDITION_LINE = re.compile(r"^\s*(?:#|%:)\s*(?:if|elif)\b")
HEADER_PROBES = frozenset({"__has_include", "__has_include_next", "__has_embed"})
HEADER_OPERATOR_OPEN = re.compile(r"\(\s*$")
PROBE_ALIAS = re.compile(r"^\s*(?:#|%:)\s*define\s+(" + IDENT_CHAR + r"+)\s+(__has_(?:include|include_next|embed))\s*$")
UNDEF_NAME = re.compile(r"^\s*(?:#|%:)\s*undef\s+(" + IDENT_CHAR + r"+)")
# The live-prefix set of the dangling-access flow is capped. Past the cap the flow fails CLOSED, as it does for an
# #include it cannot read: the line is reported, never dropped (pass 6 A4).
MAX_LIVE_PREFIXES = 64
RAW_STRING_PREFIXES = ("R", "LR", "uR", "UR", "u8R")
RAW_STRING_OPEN = re.compile(r'([^()\\\s]{0,16})\(')  # a delimiter may hold a quote: R""(...)""
# Only the plain condition counts as a Qt 6 branch: a negated or compound one (r3 adversary A1:
# `!(...)`, `... || 1`, `... && 0`) is "other", so a call under it reads unguarded (fail closed).
QT6_CHECK = re.compile(
    r"QT_VERSION\s*(>=|<)\s*QT_VERSION_CHECK\s*\(\s*6\s*,\s*\d+\s*,\s*\d+\s*\)"
)


def _opens_header_name(code: str, aliases: dict[str, str]) -> bool:
    """True when `<` or `"` after `code` (the blanked code of the current logical line so far) starts a header name.
    `aliases` maps each macro the file has defined (and not undefined) so far as a probe to that probe. Where one is
    grammatical is decided on the lexed lines (comments and splices gone), never on the raw text."""
    if HEADER_DIRECTIVE_OPEN.search(code):
        return True
    opener = HEADER_OPERATOR_OPEN.search(code) if CONDITION_LINE.match(code) else None
    if not opener:
        return False
    # the whole identifier before `(`: an identifier character (`$`, a letter, a universal character name) extends it
    name = re.search("(?:" + IDENT_CHAR + r")+\s*$", code[: opener.start()])
    return bool(name) and (name.group(0).rstrip() in HEADER_PROBES or name.group(0).rstrip() in aliases)


def _logical_lines(text: str) -> list[tuple[int, str]]:
    """Return (physical start line, logical line) with backslash-newline splices joined, and
    comments and string/char literal contents blanked, so line numbers stay true (A2, A3)."""
    out: list[tuple[int, str]] = []
    current: list[str] = []
    start = line = 1
    state = "code"  # code | line_comment | block_comment | string | char | header
    if text.startswith("﻿"):
        text = text[1:]  # the compiler drops a leading byte order mark before it lexes the first line
    header_close = ">"  # the character that ends the current header name: `>` or `"`
    aliases: dict[str, str] = {}  # macros defined so far as `__has_include` and its kin (object-like only)
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        splice = SPLICE.match(text, i) if ch == "\\" else None
        if splice:  # splice: same logical line
            line += 1
            i = splice.end()
            continue
        if ch == "\n":
            if state in ("line_comment", "header"):
                state = "code"
            line += 1
            if state == "block_comment":
                i += 1
                continue
            logical = "".join(current)
            if (alias := PROBE_ALIAS.match(logical)) is not None:
                aliases[alias.group(1)] = alias.group(2)
            elif (undefined := UNDEF_NAME.match(logical)) is not None or (alias := DEFINE_NAME.match(logical)) is not None:
                aliases.pop((undefined or alias).group(1), None)  # undefined, or redefined as something else
            out.append((start, logical))
            current, start = [], line
            i += 1
            continue
        # The next character after any backslash-newline splices: `/\<newline>*` opens a block comment,
        # `/\<newline>/` a line comment and `*\<newline>/` closes one (the compiler removes splices
        # before it lexes comments).
        after = i + 1
        while (further := SPLICE.match(text, after)) is not None:
            after = further.end()
        nxt = text[after] if after < n else ""
        if state == "code":
            if ch in '<"' and _opens_header_name("".join(current), aliases):
                # a header name: `/*` inside it is not a comment opener, and a backslash is no escape
                state, header_close = "header", (">" if ch == "<" else '"')
                current.append(ch)
                i += 1
                continue
            # A splice-formed `/\<newline>*` opens a comment on a directive line too (pass 8 A4): a header name that
            # holds one is recognised above, not guessed from the line being a directive.
            if ch == "/" and nxt == "/":
                state = "line_comment"
                line += text.count("\n", i, after)
                i = after + 1
                continue
            if ch == "/" and nxt == "*":
                state = "block_comment"
                current.append(" ")
                line += text.count("\n", i, after)
                i = after + 1
                continue
            token = re.search(r"[\w'.]*$", "".join(current)).group(0)
            if ch == "'" and token[:1].isdigit():
                current.append(ch)  # a digit separator (1'000), not a char literal (pass 2 A1)
                i += 1
                continue
            if ch == '"' and re.search(r"\w*$", token).group(0) in RAW_STRING_PREFIXES:
                opened = RAW_STRING_OPEN.match(text, i + 1)
                close = text.find(")" + opened.group(1) + '"', opened.end()) if opened else -1
                if close >= 0:  # a raw string ends only at )delim" (pass 2 A1)
                    end = close + len(opened.group(1)) + 2
                    line += text.count("\n", i, end)
                    current.append('""')
                    i = end
                    continue
            if ch in "\"'":
                state = "string" if ch == '"' else "char"
            current.append(ch)
        elif state == "block_comment":
            if ch == "*" and nxt == "/":
                state = "code"
                line += text.count("\n", i, after)
                i = after + 1
                continue
        elif state == "header":
            if ch == header_close:
                state = "code"
                current.append(ch)
        elif state in ("string", "char"):
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == ('"' if state == "string" else "'"):
                state = "code"
                current.append(ch)
        i += 1
    out.append((start, "".join(current)))
    return out


def _code_tail(kinds: list[str], codes: list[str], index: int) -> str:
    """The code lines ending at `index`, back to the previous barrier (preprocessor lines are gone)."""
    parts: list[str] = []
    k = index
    while k >= 0 and kinds[k] in ("code", "pp"):  # no cap: blank lines cannot push the operator out
        if kinds[k] == "code":
            parts.append(codes[k])
        k -= 1
    return "\n".join(reversed(parts))


def _dangling_prefix(tail: str) -> str | None:
    """The member operator and the qualifier written so far when `tail` ends on them (`->`, `.`,
    `->QMouseEvent::`), so the name that completes the access is still to come; else None. A `.` that
    follows a number (`1.`) is a floating-point token."""
    match = DANGLING_MEMBER_TAIL.search(tail)
    if not match:
        return None
    if tail[match.start()] == ".":
        run = IDENT_RUN.search(tail[: match.start()])
        if run and PLAIN_NUMBER.fullmatch(run.group(0)):
            return None
    return match.group(0)


Literal = tuple[str, bool]  # (condition text, value it holds in this arm)
Origin = frozenset  # frozenset[Literal]: one conjunction of conditions
Alternatives = frozenset  # frozenset[Origin]: a prefix exists when ANY of these conjunctions holds
# Names a conditional may read that can change between two tests of the same text, besides the file's own #define / #undef.
UNSTABLE_NAMES = frozenset({"__COUNTER__", "__LINE__", "__INCLUDE_LEVEL__", "__TIME__", "__DATE__"})
VERSION_MACROS = frozenset({"QT_VERSION", "QT_VERSION_CHECK"})
DEFINE_NAME = re.compile(r"^\s*(?:#|%:)\s*(?:define|undef)\s+(" + IDENT_CHAR + r"+)")
IDENT_TOKEN = re.compile(IDENT_CHAR + r"+")
# Strings, characters and header names are blanked before a condition is read, so two conditions that differ only
# there read as one text; a probe's operand is blanked the same way, also behind an alias (an empty `<>` is left only
# by a blanked header name). Such a text is not comparable (pass 7 A1, pass 9 A7).
BLANKED_CONDITION = re.compile(r"['\"]|__has_|<>")
# Alternatives kept per live prefix; past it they collapse to what they share (a weaker origin: more joins, never fewer).
MAX_ALTERNATIVES = 8


def _canonical_prefix(held: str) -> str:
    """A live prefix reduced to the only things its future depends on: whether it already names an
    accessor, and whether it ends on the bare operator, on a scope operator or on an identifier. Two
    prefixes of one shape (`->A::`, `.B::C::`) behave identically against any text that follows, so the
    live set holds one of them: it is bounded by the number of shapes, not by the paths that built it (A4)."""
    matched = QT6_ONLY_CALL.match(held) is not None
    held = held.rstrip()
    if not matched and held in ("->", "."):
        return "->"
    name = "->position" if matched else "->Q"
    return name + "::" if held.endswith("::") else name


def _exclusive(first: Origin, second: Origin, volatile: frozenset[str]) -> bool:
    """True when `first` and `second` hold the same stable condition with opposite values, so no build
    reaches both (A3). A condition naming a macro the file defines or undefines, or a counter, may read
    differently at two places, and one whose text was blanked (a string, a header probe) may be another
    condition than it looks: those prove nothing, so the join stays (fail closed)."""
    for text, value in first:
        if (text, not value) in second and not BLANKED_CONDITION.search(text) and not (set(IDENT_TOKEN.findall(text)) & volatile):
            return True
    return False


def _narrow(alternatives: Alternatives, extra: Origin, volatile: frozenset[str]) -> Alternatives:
    """The alternatives that can hold together with `extra`, each joined with it; empty when none can."""
    return frozenset(alternative | extra for alternative in alternatives if not _exclusive(alternative, extra, volatile))


def _restrict(live: dict[str, Alternatives], extra: Origin, volatile: frozenset[str]) -> dict[str, Alternatives]:
    """The live prefixes that can exist where `extra` holds (a prefix re-entering a conditional arm)."""
    restricted: dict[str, Alternatives] = {}
    for key, alternatives in live.items():
        narrowed = _narrow(alternatives, extra, volatile)
        if narrowed:
            restricted[key] = narrowed
    return restricted


def _join(into: dict[str, Alternatives], key: str, alternatives: Alternatives) -> None:
    """Add a live prefix; one reached by several paths keeps each path (up to MAX_ALTERNATIVES, then what they share)."""
    merged = into[key] | alternatives if key in into else alternatives
    if len(merged) > MAX_ALTERNATIVES:
        merged = frozenset({frozenset.intersection(*merged)})
    into[key] = merged


def _union(*sets: dict[str, Alternatives]) -> dict[str, Alternatives]:
    merged: dict[str, Alternatives] = {}
    for live_set in sets:
        for key, alternatives in live_set.items():
            _join(merged, key, alternatives)
    return merged


class _Lines(NamedTuple):
    """The per-logical-line facts the dangling-access flow reads (all lists are indexed by line)."""

    kinds: list[str]  # "code", "cond", "incl" or "pp"
    codes: list[str]
    words: list[str]  # "if", "elif", "else" or "endif" for a conditional line, else ""
    guarded: list[bool]  # the line sits in a Qt 6 arm
    paths: list[Origin]  # the (condition, value) literals of every arm the line sits in
    closing: list[Origin]  # for an #endif: the negation of every condition of the group it closes
    volatile: frozenset[str]


def _completes(prefix: str, origin: Origin, lines: _Lines, index: int) -> bool:
    """True when the code after line `index` can finish `prefix` into a Qt 6-only accessor.

    The prefix is a set of live partial accesses carried forward through the conditionals that follow.
    Each live prefix has the shape that decides its future (_canonical_prefix) and the conditions it
    exists under (its alternatives: the paths that kept it alive). The code between two directives (a
    segment) is appended to each live prefix whose conditions can hold with the segment's own: if the
    result is an accessor it completes (unless the segment sits in a Qt 6 arm, which guards it), if it is
    still only an operator and a qualifier chain it stays live, otherwise that flow ended (the arm consumed
    the prefix into a complete expression). A prefix and a segment from mutually exclusive arms
    (`#if X` ... `#if X` / `#else`) never join; a prefix that re-enters an arm (the other arm of a group, or
    the code past a group whose arm consumed it) exists there only under that arm's own conditions. An arm
    with no code passes the prefix on; a conditional without a final #else also passes its entry set on; the
    live set after an #endif is the union over its arms. The other arms of the prefix's own conditional
    (its #else / #elif...) are alternatives, never a continuation.
    An #include outside a Qt 6 arm can supply anything, so it completes whatever is live (fail closed).
    The live set is capped at MAX_LIVE_PREFIXES; past it the answer is True (fail closed), never a guess.
    `words[k]` is "if", "elif" (#elif / #elifdef / #elifndef), "else" or "endif" for a conditional line."""
    kinds, codes, words, guarded, paths, closing, volatile = lines
    live: dict[str, Alternatives] = {_canonical_prefix(prefix): frozenset({origin})}
    frames: list[tuple[dict[str, Alternatives], dict[str, Alternatives], bool]] = []  # (live on entry, union of finished arms, saw #else)
    parked: dict[str, Alternatives] = {}  # the live set held while the prefix's own other arms are skipped
    skipping, skip_nest = False, 0
    segment: list[str] = []
    segment_guarded = False
    segment_path: Origin = frozenset()

    def settle() -> bool:
        nonlocal live, segment
        if not segment:
            return False
        text, segment = " ".join(segment), []
        extended: dict[str, Alternatives] = {}
        for held, alternatives in live.items():
            narrowed = _narrow(alternatives, segment_path, volatile)
            if not narrowed:
                continue  # this prefix exists only where this arm does not
            candidate = held + " " + text
            if not segment_guarded and QT6_ONLY_CALL.match(candidate):
                return True
            if DANGLING_MEMBER_TAIL.fullmatch(candidate):
                _join(extended, _canonical_prefix(candidate), narrowed)
        live = extended
        return len(live) > MAX_LIVE_PREFIXES

    for k in range(index + 1, len(kinds)):
        kind = kinds[k]
        if skipping:
            if kind == "cond":
                if words[k] == "if":
                    skip_nest += 1
                elif words[k] == "endif":
                    if skip_nest == 0:
                        skipping, live = False, parked
                    else:
                        skip_nest -= 1
            continue
        if kind == "pp":
            continue
        if kind == "code":
            if codes[k].strip():
                if not segment:
                    segment_guarded, segment_path = guarded[k], paths[k]
                segment.append(codes[k].strip())
            continue
        if settle():
            return True
        if kind == "incl":
            if guarded[k]:
                live = {}  # a Qt 6 arm's include is guarded and consumes whatever flows into it
            elif _restrict(live, paths[k], volatile):
                return True
            continue
        word = words[k]
        if word == "if":
            frames.append((live, {}, False))
        elif word in ("elif", "else"):
            if frames:
                entry, finished, saw_else = frames.pop()
                frames.append((entry, _union(finished, live), saw_else or word == "else"))
                live = _restrict(entry, paths[k], volatile)
            else:
                parked, skipping, skip_nest = live, True, 0
        elif frames:  # endif
            entry, finished, saw_else = frames.pop()
            live = _union(finished, live, {} if saw_else else _restrict(entry, paths[k] | closing[k], volatile))
        if len(live) > MAX_LIVE_PREFIXES:
            return True
        if not live and not frames:
            return False
    return settle()


def unguarded_qt6_calls(text: str) -> list[tuple[int, str]]:
    """Return (line number, line) for each Qt 6-only call outside a Qt 6 version arm."""
    # Each frame: [kind, arm]. kind "qt6ge" (#if QT_VERSION >= ...(6), "qt6lt" (#if QT_VERSION < ...(6)
    # or "other"; arm is "qt6" when the current arm compiles only on Qt 6, else "no".
    stack: list[list[str]] = []
    # Per logical line: its physical number, its code text ("" for a conditional directive), its kind
    # and whether it sits in a Qt 6 arm. The access is then matched over the newline-joined code, so
    # `e->\n position()` is seen; the report names the logical line (its physical start line) that
    # holds the member name.
    # kind: "code"; "cond" (#if/#else/#endif...: the arms are alternatives, so nothing joins across
    # it); "incl" (#include/#import: injects tokens this scan cannot see, so nothing joins across it
    # either); "pp" (#define, #pragma, `#`...: gone after preprocessing, so the tokens around it
    # join, while its own text is scanned alone).
    numbers: list[int] = []
    codes: list[str] = []
    kinds: list[str] = []
    in_qt6_arm: list[bool] = []
    words: list[str] = []  # for a conditional line: "if", "elif", "else" or "endif"; otherwise ""
    paths: list[Origin] = []  # per line: the (condition, value) literals of every arm it sits in
    closing: list[Origin] = []  # per line: for an #endif, the negation of every condition of the group it closes
    groups: list[tuple[list[Literal], Origin]] = []  # per open #if group: its conditions so far, and the current arm
    lexed = _logical_lines(text)
    # Names the file defines or undefines: a condition reading one may differ between two tests (_exclusive),
    # and a redefined QT_VERSION / QT_VERSION_CHECK says nothing about the Qt kit (pass 6 A5).
    volatile = UNSTABLE_NAMES | {m.group(1) for _, source in lexed for m in [DEFINE_NAME.match(source)] if m}
    for number, line in lexed:
        directive = DIRECTIVE.match(line)
        line_kind = "incl" if INCLUDE.match(line) else "pp" if PREPROCESSOR.match(line) else "code"
        word = ""
        close: Origin = frozenset()
        if directive:
            line_kind = "cond"
            keyword, rest = directive.group(1), directive.group(2)
            word = {"if": "if", "ifdef": "if", "ifndef": "if", "endif": "endif", "else": "else"}.get(keyword, "elif")
            condition = " ".join(rest.split())
            if keyword in ("ifdef", "elifdef", "ifndef", "elifndef"):
                literal: Literal = (f"defined({condition})", keyword in ("ifdef", "elifdef"))
            else:
                literal = (condition, True)
            if keyword in ("if", "ifdef", "ifndef"):
                groups.append(([literal], frozenset({literal})))
            elif keyword in ("elif", "elifdef", "elifndef") and groups:
                earlier = groups.pop()[0]
                groups.append((earlier + [literal], frozenset({(t, not v) for t, v in earlier} | {literal})))
            elif keyword == "else" and groups:
                earlier = groups.pop()[0]
                groups.append((earlier, frozenset((t, not v) for t, v in earlier)))
            elif keyword == "endif" and groups:
                # past the group, the arm that was not taken is its implicit #else: none of its conditions held
                close = frozenset((t, not v) for t, v in groups.pop()[0])
            if keyword in ("if", "ifdef", "ifndef"):
                check = QT6_CHECK.fullmatch(rest.strip()) if keyword == "if" else None
                if check and check.group(1) == ">=":
                    stack.append(["qt6ge", "qt6"])
                elif check:
                    stack.append(["qt6lt", "no"])
                else:
                    stack.append(["other", "no"])
            elif keyword in ("elif", "elifdef", "elifndef") and stack:
                # conservative: an #elif arm is never claimed as the Qt 6 arm. After `#if QT_VERSION < ...(6)`
                # the final #else runs only if that check failed, however many alternatives intervene, so it
                # stays a Qt 6 arm (pass 5 A9), but only while the version macros are the compiler's own: the
                # base never trusted an #else after an #elif, so a file that redefines QT_VERSION or
                # QT_VERSION_CHECK gets no more trust than the base gave (pass 6 A5).
                stack[-1][1] = "no"
                if stack[-1][0] == "qt6lt":
                    stack[-1][0] = "qt6lt_elif"
            elif keyword == "else" and stack:
                kind = stack[-1][0]
                trusted = kind == "qt6lt" or (kind == "qt6lt_elif" and not (VERSION_MACROS & volatile))
                stack[-1][1] = "qt6" if trusted else "no"
            elif keyword == "endif" and stack:
                stack.pop()
            line = ""
        numbers.append(number)
        codes.append(line)
        kinds.append(line_kind)
        words.append(word)
        in_qt6_arm.append(any(arm == "qt6" for _, arm in stack))
        paths.append(frozenset().union(*(arm for _, arm in groups)))
        closing.append(close)
    flow = _Lines(kinds, codes, words, in_qt6_arm, paths, closing, volatile)
    # The joined text: a "pp" line has no piece (its own text is scanned below) and a "cond" or
    # "incl" line is a `;` barrier, so a match never spans two arms of one #if or an #include.
    barriers = ("cond", "incl")
    offsets: list[int] = []
    pieces: list[str] = []
    position = 0
    for kind, code in zip(kinds, codes):
        offsets.append(position)
        piece = {"code": code + "\n", "cond": ";\n", "incl": ";\n", "pp": ""}[kind]
        pieces.append(piece)
        position += len(piece)
    spans: list[tuple[int, int]] = []  # (first line index, last line index) of each access
    for match in QT6_ONLY_CALL.finditer("".join(pieces)):
        spans.append((bisect.bisect_right(offsets, match.start()) - 1, bisect.bisect_right(offsets, match.end() - 1) - 1))
    for index, kind in enumerate(kinds):
        if kind in ("pp", "incl") and QT6_ONLY_CALL.search(codes[index]):
            spans.append((index, index))
        elif kind == "code" and codes[index].strip():
            # `e->` (or `e->QMouseEvent`) then a barrier: each arm, or the included file, may complete
            # it differently, so it is reported when any of them can (fail closed) unless it sits in a
            # Qt 6 arm. What the arms supply decides it, not a guess about the tokens before it.
            following = next(
                (kinds[k] for k in range(index + 1, len(kinds)) if kinds[k] in barriers or (kinds[k] == "code" and codes[k].strip())),
                "",
            )
            if following in barriers:
                prefix = _dangling_prefix(_code_tail(kinds, codes, index))
                if prefix is not None and _completes(prefix, paths[index], flow, index):
                    spans.append((index, index))
    found: list[tuple[int, str]] = []
    reported: set[int] = set()
    for first, last in sorted(spans, key=lambda span: (span[1], span[0])):
        if (in_qt6_arm[first] and in_qt6_arm[last]) or last in reported:
            continue  # guarded by a Qt 6 arm at both ends, or this line is already reported
        reported.add(last)
        parts = [codes[k].strip() for k in range(first, last + 1) if kinds[k] == "code" or first == last]
        found.append((numbers[last], " ".join(part for part in parts if part)))
    return found


class Qt6OnlyApiGuardTests(unittest.TestCase):
    def test_scoped_headers_exist(self) -> None:
        # A rename must not turn the guard below into a silent pass.
        for header in SCOPED_HEADERS:
            with self.subTest(header=header.name):
                self.assertTrue(header.is_file(), f"scoped header missing: {header}")

    def test_scoped_headers_have_no_unguarded_qt6_only_call(self) -> None:
        for header in SCOPED_HEADERS:
            with self.subTest(header=header.name):
                hits = unguarded_qt6_calls(header.read_text(encoding="utf-8"))
                self.assertFalse(
                    hits,
                    f"{header.name}: Qt 6-only QMouseEvent call outside a "
                    "`#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)` branch breaks the Qt 5 kit "
                    "(macOS-Intel.yml qt@5); add a #else using localPos()/windowPos()/screenPos(): "
                    + "; ".join(f"line {n}: {src}" for n, src in hits),
                )

    def test_scanner_flags_the_a32edb4a_shape(self) -> None:
        # The r2 head's own line: proves the guard bites on the defect it exists for.
        fixture = (
            "inline bool f( const QMouseEvent *mouse ) {\n"
            "    return gate.decide( button, modifiers, state( watched, mouse->position() ) );\n"
            "}\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])

    def test_scanner_flags_each_qt6_only_accessor_and_member_form(self) -> None:
        for call in ("e->position()", "e.position()", "e->globalPosition()", "e.scenePosition()"):
            with self.subTest(call=call):
                self.assertEqual(len(unguarded_qt6_calls(f"auto p = {call};\n")), 1)

    def test_scanner_accepts_the_guarded_shapes(self) -> None:
        ge_form = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "    return mouse->position();\n"
            "#else\n"
            "    return mouse->localPos();\n"
            "#endif\n"
        )
        lt_form = (
            "#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)\n"
            "    return mouse->localPos();\n"
            "#else\n"
            "    return mouse->position();\n"
            "#endif\n"
        )
        self.assertEqual(unguarded_qt6_calls(ge_form), [])
        self.assertEqual(unguarded_qt6_calls(lt_form), [])

    def test_scanner_flags_a_call_in_the_qt5_arm_or_after_the_branch(self) -> None:
        wrong_arm = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "    return mouse->localPos();\n"
            "#else\n"
            "    return mouse->position();\n"
            "#endif\n"
            "auto q = mouse->globalPosition();\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(wrong_arm)], [4, 6])

    def test_scanner_ignores_comments(self) -> None:
        fixture = (
            "// mouse->position() is Qt 6 only\n"
            "/* e.position() and\n"
            "   e->globalPosition() */\n"
            "auto p = mouse->localPos();\n"
        )
        self.assertEqual(unguarded_qt6_calls(fixture), [])

    def test_scanner_only_trusts_the_plain_version_condition(self) -> None:
        # r3 adversary A1: a negated or compound condition is not the Qt 6 arm (fail closed).
        for condition in (
            "!(QT_VERSION >= QT_VERSION_CHECK(6, 0, 0))",
            "QT_VERSION >= QT_VERSION_CHECK(6, 0, 0) || 1",
            "QT_VERSION < QT_VERSION_CHECK(6, 0, 0) && 0",
        ):
            with self.subTest(condition=condition):
                fixture = f"#if {condition}\nreturn e->position();\n#else\nreturn e->position();\n#endif\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2, 4])

    def test_scanner_sees_calls_next_to_comment_markers_in_string_literals(self) -> None:
        # r3 adversary A2: "//" or "/*" inside a string literal is not a comment.
        self.assertEqual(len(unguarded_qt6_calls('const char *s = "//"; auto p = e->position();\n')), 1)
        fixture = 'const char *a = "/*"; auto p = e->position(); const char *b = "*/";\n'
        self.assertEqual(len(unguarded_qt6_calls(fixture)), 1)
        self.assertEqual(len(unguarded_qt6_calls("char c = '\"'; auto p = e->position(); // \"\n")), 1)

    def test_scanner_sees_grouped_and_spliced_member_names(self) -> None:
        # r3 adversary A3: other legal spellings of the same call.
        for call in ("(e->position)()", "(e.globalPosition)()", "( e -> scenePosition ) ( )", "e->posi\\\ntion()"):
            with self.subTest(call=call):
                self.assertEqual(len(unguarded_qt6_calls(f"auto p = {call};\n")), 1)

    def test_scanner_sees_calls_after_digit_separators_and_raw_strings(self) -> None:
        # r3 adversary pass 2 A1: a digit separator is not a char literal; a raw string ends at )delim".
        for prefix in ("const int n = 1'000;", 'const char *s = R"("/*)";', 'auto s = u8R"x(")x";'):
            with self.subTest(prefix=prefix):
                self.assertEqual(len(unguarded_qt6_calls(f"{prefix} auto p = e->position();\n")), 1)
        self.assertEqual(unguarded_qt6_calls('auto s = R"(e->position())";\n'), [])

    def test_scanner_sees_qualified_member_calls(self) -> None:
        # r3 adversary pass 2 A2: `e->QMouseEvent::position()` names the same accessor.
        for call in ("e->QMouseEvent::position()", "e.QSinglePointEvent::globalPosition()", "e -> ::QMouseEvent :: scenePosition()"):
            with self.subTest(call=call):
                self.assertEqual(len(unguarded_qt6_calls(f"auto p = {call};\n")), 1)

    def test_scanner_reads_digraph_directives(self) -> None:
        # r3 adversary pass 2 A3: `%:` is the digraph spelling of `#`.
        mixed = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "return e->localPos();\n"
            "%:else\n"
            "return e->position();\n"
            "%:endif\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(mixed)], [4])
        guarded = (
            "%: if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "return e->position();\n"
            "%:else\n"
            "return e->localPos();\n"
            "%:endif\n"
            "auto q = e->position();\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(guarded)], [6])

    def test_scanner_sees_a_member_access_split_across_a_line_break(self) -> None:
        # QT-API-GUARD-LINE-BREAK-MEMBER-ACCESS-1: object, `.`/`->` and member name may be separated
        # by whitespace that includes newlines; the report names the logical line that holds the
        # member name (a logical line is numbered by its physical start line, as before).
        cases = {
            "arrow then newline": ("auto p = e->\n    position();\n", 2),
            "dot then newline": ("auto p = e.\n    globalPosition();\n", 2),
            "newline then arrow": ("auto p = e\n    ->scenePosition();\n", 2),
            "newline then dot": ("auto p = e\n    .position();\n", 2),
            "newline around the arrow": ("auto p = e\n    ->\n    position();\n", 3),
            "qualified name split after the scope operator": (
                "auto p = e->QMouseEvent::\n    position();\n",
                2,
            ),
            "qualified name split on every token": (
                "auto p = e->\n    QMouseEvent\n    ::\n    position();\n",
                4,
            ),
            # a logical line is reported at its physical start line, here the `/* more` line
            "blank lines and comments between": (
                "auto p = e->\n\n    // note\n    /* more\n       note */ position();\n",
                4,
            ),
            "after a statement on an earlier line": ("int a = 1;\nauto p = e->\n position();\n", 3),
        }
        for label, (fixture, line) in cases.items():
            with self.subTest(label=label):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [line])

    def test_split_member_access_reports_the_joined_source_text(self) -> None:
        hits = unguarded_qt6_calls("auto p = e->\n    position();\n")
        self.assertEqual(hits, [(2, "auto p = e-> position();")])

    def test_split_member_access_is_reported_once_per_line(self) -> None:
        fixture = "auto p = e->\n position(); auto q = e->globalPosition();\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])

    def test_split_member_access_follows_the_version_arm(self) -> None:
        guarded = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "    return mouse->\n"
            "        position();\n"
            "#else\n"
            "    return mouse->localPos();\n"
            "#endif\n"
        )
        self.assertEqual(unguarded_qt6_calls(guarded), [])
        wrong_arm = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "    return mouse->localPos();\n"
            "#else\n"
            "    return mouse->\n"
            "        position();\n"
            "#endif\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(wrong_arm)], [5])
        straddling = (
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "    auto a = mouse->\n"
            "#else\n"
            "    auto a = mouse->\n"
            "#endif\n"
            "        position();\n"
        )
        # the Qt 5 arm's dangling `->` is the reported line (it is never joined across the #endif)
        self.assertEqual([n for n, _ in unguarded_qt6_calls(straddling)], [4])

    def test_split_member_access_in_comments_and_literals_is_ignored(self) -> None:
        fixtures = {
            "line comment": "// auto p = e->\n// position();\nauto q = e->localPos();\n",
            "line comment then code": "// e->\nposition();\n",
            "block comment": "/* auto p = e->\n   position(); */\nauto q = e->localPos();\n",
            "string with a splice": 'const char *s = "e->\\\n position()";\n',
            "raw string": 'const char *s = R"(e->\nposition())";\n',
            "char literal": "char c = '.';\nposition();\n",
        }
        for label, fixture in fixtures.items():
            with self.subTest(label=label):
                self.assertEqual(unguarded_qt6_calls(fixture), [])

    def test_unrelated_neighbouring_lines_are_not_a_member_access(self) -> None:
        fixtures = {
            "statement end between": "auto a = e;\nposition();\n",
            "operator elsewhere": "auto a = x->y;\nposition = 3;\n",
            "directive between statements": "#define P e->\nposition();\n",
            "identifier before dot-free line": "int position = 0;\nposition++;\n",
        }
        for label, fixture in fixtures.items():
            with self.subTest(label=label):
                self.assertEqual(unguarded_qt6_calls(fixture), [])

    def test_split_access_is_not_joined_across_a_conditional_directive(self) -> None:
        # Adversary A1: the arms of an #if are alternatives, so tokens on both sides of a conditional
        # directive are never one expression.
        free_function = (
            "inline QPointF position() { return {}; }\n"
            "inline QPointF readPosition(const QMouseEvent *e) {\n"
            "    return\n"
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "        e->\n"
            "#endif\n"
            "        position();\n"
            "}\n"
        )
        self.assertEqual(unguarded_qt6_calls(free_function), [])
        # ...but an operator left dangling before a conditional, outside a Qt 6 arm, is reported
        # (fail closed): the Qt 5 arm below completes it with `position()`.
        qt5_arm_completes_it = (
            "inline QPointF readPosition(const QMouseEvent *e) {\n"
            "    return e->\n"
            "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
            "        pos();\n"
            "#else\n"
            "        position();\n"
            "#endif\n"
            "}\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(qt5_arm_completes_it)], [2])
        self.assertEqual(len(unguarded_qt6_calls("auto p = e->\n#if X\n#endif\n    position();\n")), 1)

    def test_split_access_sees_through_a_non_conditional_directive(self) -> None:
        # Adversary A2: #define / #pragma / the null directive are gone after preprocessing, so
        # the operator and the member name around them are one expression.
        for directive in ("#define MLV_REVIEW_MARKER 1", "%:define MLV_REVIEW_MARKER 1", "#", "#pragma once"):
            with self.subTest(directive=directive):
                fixture = f"inline auto f(const QMouseEvent *e) {{\n    return e->\n{directive}\n        position();\n}}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [4])
        # The directive's own text still stands alone: a `->` at the end of a #define body does not join.
        self.assertEqual(unguarded_qt6_calls("#define P e->\nposition();\n"), [])
        self.assertEqual(len(unguarded_qt6_calls("#define P e->position()\n")), 1)

    def test_a_qualified_access_dangling_before_a_conditional_fails_closed(self) -> None:
        # Adversary pass 2 A1: the operator, a qualifier and the member name may sit on separate
        # lines around a conditional; the Qt 5 arm completes it, so the tail before the barrier is judged.
        for operator in ("->", "."):
            for opener in ("#if QT_VERSION >= QT_VERSION_CHECK(6,0,0)", "#ifdef X", "#ifndef X", "%:if X"):
                with self.subTest(operator=operator, opener=opener):
                    fixture = (
                        "inline QPointF f(const QMouseEvent *e) {\n"
                        f"  return e{operator}\n"
                        "    QMouseEvent\n"
                        f"{opener}\n"
                        "    ::globalPosition();\n"
                        "#else\n"
                        "    ::position();\n"
                        "#endif\n"
                        "}\n"
                    )
                    self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [3])
        scope_alone = "auto p = e->QMouseEvent::\n#if X\n  position();\n#else\n  position();\n#endif\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls(scope_alone)], [1])

    def test_a_number_before_a_conditional_is_not_a_member_operator(self) -> None:
        # Adversary pass 2 A2: `1.` and `.5` are floating-point tokens, not `.` operators.
        for body in ("return 1.", "return 1. /* c */", "return 2.5", "return .5", "return 0x1p3", "auto n = 1'000."):
            with self.subTest(body=body):
                self.assertEqual(unguarded_qt6_calls(f"inline double f() {{\n  {body}\n#if FLAG\n    + 2\n#endif\n  ;\n}}\n"), [])

    def test_an_include_between_the_operator_and_the_name_is_unresolved_so_it_fails_closed(self) -> None:
        # Adversary pass 2 A3: an #include can inject any tokens; a lexical scanner cannot resolve
        # it, so it is a barrier like a conditional and a dangling operator before it is reported.
        for directive in ('#include "Member.inc"', "#include <Member.inc>", "%:include \"Member.inc\"", "#import <M>"):
            with self.subTest(directive=directive):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(f"return e->\n{directive}\n    position();\n")], [1])
        self.assertEqual(unguarded_qt6_calls('int a;\n#include "x.inc"\nposition();\n'), [])

    def test_split_and_same_line_spellings_get_the_same_verdict(self) -> None:
        # Adversary A3/A4 (DISTINGUISH): the guard matches the accessor NAME after `.` or `->`, so a
        # non-Qt `position`, a pack `Args... position` and a trailing return `-> position` are
        # reported on one line today. Joining must not change a verdict, only extend it to the split
        # spelling; a stricter rule would be a different card.
        pairs = (
            ("void pack(Args...\nposition) {}\n", "void pack(Args... position) {}\n"),
            ("using position = int;\nauto f() ->\nposition { return 0; }\n", "using position = int;\nauto f() -> position { return 0; }\n"),
            ("int g(const Knob &k) { return k.\nposition(); }\n", "int g(const Knob &k) { return k. position(); }\n"),
            ("int a = 1;\nposition();\n", "int a = 1; position();\n"),
        )
        for split, joined in pairs:
            with self.subTest(split=split):
                self.assertEqual(bool(unguarded_qt6_calls(split)), bool(unguarded_qt6_calls(joined)))

    def test_spliced_lines_keep_their_physical_line_numbers(self) -> None:
        fixture = "#define X a \\\n  b\nint y;\nauto p = e->position();\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [4])

    def test_a_header_name_split_by_a_splice_does_not_hide_live_code(self) -> None:
        # r2 / pass 3 A1: a `/` before a splice and a `*` after it is not a comment opener in the base
        # lexer, so live code after a split header-name probe stays visible (the base reports line 4).
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        for head in (
            "#if __has_include(<vendor/\\\n*types.h>)\n#endif\n",
            "#include <vendor/\\\n*types.h>\n",
            "#if __has_include(<vendor/\\\n*types.h>)\n#endif\n#include <a/\\\n*b.h>\n",
        ):
            with self.subTest(head=head):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + live)], [head.count("\n") + 1])

    def test_a_qualified_access_dangling_across_many_blank_lines_fails_closed(self) -> None:
        # r2 / pass 3 A2: blank lines between the operator and the qualifier are not code lines, so
        # no number of them may drop the operator from the tail judged before a barrier.
        for blanks in (0, 6, 7, 8, 30):
            for barrier in ("#if FLAG\n#endif\n", '#include "Member.inc"\n'):
                with self.subTest(blanks=blanks, barrier=barrier):
                    fixture = (
                        "inline QPointF f(const QMouseEvent *e) {\n"
                        "return e->\n" + "\n" * blanks + "QMouseEvent::\n" + barrier + "position();\n}\n"
                    )
                    self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [3 + blanks])

    def test_a_dangling_qualifier_may_start_with_any_identifier_character(self) -> None:
        # r2 / pass 3 A3: the full-access regex takes `\w+` qualifiers, so the dangling tail must too.
        for qualifier in ("Alias", "_Alias", "É", "Ωmega", "e1"):
            for operator in ("->", "."):
                with self.subTest(qualifier=qualifier, operator=operator):
                    fixture = (
                        f"inline QPointF f(const QMouseEvent *e) {{\nreturn e{operator}{qualifier}::\n"
                        "#if FLAG\n#endif\nposition();\n}\n"
                    )
                    self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])

    def test_a_trailing_return_type_is_not_a_dangling_member_prefix(self) -> None:
        # r2 / pass 3 A4: `-> int` after a parameter list is a trailing return type; no accessor name
        # occurs in these fixtures (the base returned []).
        for declarator in (
            "inline auto answer() -> int",
            "inline auto answer() const noexcept -> int",
            "inline auto answer(int a) & -> std::size_t",
            "inline auto answer() const & -> QMouseEvent",
            "auto answer = []() -> int",
            "auto answer = [](int a) mutable -> const Mouse",
        ):
            # (an #include after a dangling operator can supply anything, so it stays fail closed:
            # DISTINGUISH, a lexical scan cannot read the included file)
            with self.subTest(declarator=declarator):
                self.assertEqual(unguarded_qt6_calls(f"{declarator}\n#if FLAG\n#endif\n{{ return 1; }}\n"), [])
        # an object-then-arrow is still a dangling member operator and stays flagged
        for tail in ("return e->", "return e->QMouseEvent", "return e->QMouseEvent::", "return get()->", "return (*e)->QMouseEvent::"):
            with self.subTest(tail=tail):
                rest = "position();" if tail.endswith(("->", "::")) else "::position();"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(f"auto p =\n{tail}\n#if FLAG\n#endif\n{rest}\n")], [2])

    def test_a_dangling_operator_is_judged_by_what_the_arms_after_the_barrier_supply(self) -> None:
        # r2 pass 4 A1/A2: no `)`/keyword guess about a trailing return type; the scan asks whether the
        # code after the barrier completes the prefix into an accessor.
        for tail in ("return (e)->QMouseEvent", "return final->QMouseEvent", "return e->QMouseEvent", "return (*e)->"):
            with self.subTest(tail=tail):
                fixture = f"inline QPointF probe(const QMouseEvent *e) {{\n{tail}\n#if FLAG\n#endif\n::position();\n}}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])
        for fixture in (
            "inline auto answer() ->\n#if FLAG\nint\n#else\nlong\n#endif\n{ return 1; }\n",
            "inline auto answer() -> std::\n#if FLAG\nsize_t\n#else\nptrdiff_t\n#endif\n{ return 1; }\n",
            "return e->\n#if FLAG\n localPos();\n#else\n pos();\n#endif\n",
        ):
            with self.subTest(fixture=fixture):
                self.assertEqual(unguarded_qt6_calls(fixture), [])
        # a completion that only the Qt 6 arm supplies is guarded
        qt6_only = "return e->\n#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n position();\n#else\n localPos();\n#endif\n"
        self.assertEqual(unguarded_qt6_calls(qt6_only), [])

    def test_a_user_defined_literal_before_a_dot_is_not_a_floating_point_token(self) -> None:
        # r2 pass 4 A3: `1_event.` is a literal-operator call result, then a member dot.
        fixture = "inline QPointF probe() {\nreturn 1_event.\n#if FLAG\n#endif\nposition();\n}\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])

    def test_splice_formed_comment_markers_hide_a_split_access(self) -> None:
        # r2 pass 4 A4: `/<splice>*` opens a block comment and `/<splice>/` a line comment.
        for label, fixture in {
            "block opener": "/\\\n* mouse->\nposition(); */\n",
            "line opener": "/\\\n/ mouse->\nposition();\n",
        }.items():
            with self.subTest(label=label):
                self.assertEqual(unguarded_qt6_calls(fixture), [])
        self.assertEqual(len(unguarded_qt6_calls("/* note *\\\n/ auto p = e->position();\n")), 1)

    def test_header_names_are_not_comments_whether_or_not_they_are_split(self) -> None:
        # r2 pass 4 A7 (advisory, same lexer fault as pass 3 A1): `/*` inside `<...>` after an include
        # or a __has_include probe is a header-name character pair, so live code after it stays visible.
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        for head in (
            "#if __has_include(<vendor/*types.h>)\n#endif\n",
            "#if __has_include_next( <vendor/*types.h> )\n#endif\n",
            "#include <vendor/*types.h>\n",
            "%: include <vendor/*types.h>\n",
            "#import <vendor/*types.h>\n",
        ):
            with self.subTest(head=head):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + live)], [head.count("\n") + 1])
        # a `<` that is not a header name still lets a comment open
        self.assertEqual(unguarded_qt6_calls("int a = b </* e->\nposition(); */ c;\n"), [])

    def test_identifier_characters_beyond_ascii_are_part_of_the_name(self) -> None:
        # r2 pass 4 A5/A6: universal character names and combining marks continue an identifier.
        for qualifier in ("\\u03A9", "\\U000003A9", "q́", "A$"):
            with self.subTest(qualifier=qualifier):
                fixture = f"inline QPointF probe(const QMouseEvent *e) {{\nreturn e->{qualifier}::\n#if FLAG\n#endif\nposition();\n}}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])
        for suffix in ("\\u03A9", "\\U000003A9", "q́", "$x"):
            for gap in ("\n", " "):
                with self.subTest(suffix=suffix, gap=repr(gap)):
                    fixture = f"inline int probe(const Event *e) {{\nreturn e->{gap}position{suffix}();\n}}\n"
                    self.assertEqual(unguarded_qt6_calls(fixture), [])

    def test_a_dangling_prefix_flows_through_the_arms_and_empty_conditional_groups(self) -> None:
        # r2 pass 5 A1/A2/A3: the prefix is carried through each arm; an arm that consumes it into a
        # complete expression ends its flow, an empty arm passes it on, and the code after the #endif
        # continues only what some arm left live.
        head = "inline QPointF f(const QMouseEvent *e) {\n"
        for label, body, lines in (
            ("qualifier and name inside one arm", "return e->\n#if FLAG\nQMouseEvent::\nposition();\n#else\nlocalPos();\n#endif\n}\n", [2]),
            ("scope operator after the endif", "return e->QMouseEvent\n#if FLAG\n#endif\n::\nposition();\n}\n", [2]),
            ("empty groups between the tokens", "return e->\n#if A\n#endif\nQMouseEvent::\n#if B\n#endif\nposition();\n}\n", [2]),
            ("one empty arm passes it on", "return e->\n#if FLAG\n#else\nlocalPos();\n#endif\nposition();\n}\n", [2]),
            ("an arm without #else passes it on", "return e->\n#if FLAG\nlocalPos();\n#endif\nposition();\n}\n", [2]),
        ):
            with self.subTest(label=label):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + body)], lines)
        for label, body in (
            ("every arm consumes it", "e->\n#if FLAG\nlocalPos();\n#else\nlocalPos();\n#endif\nposition();\n}\n"),
            ("a nested group inside the arm", "e->\n#if FLAG\nlocalPos();\n#if INNER\n#endif\n#else\nlocalPos();\n#endif\nposition();\n}\n"),
            ("an empty include after the arms", 'e->\n#if FLAG\nlocalPos();\n#else\nlocalPos();\n#endif\n#include "Empty.inc"\n}\n'),
            ("a guarded include arm", 'return e->\n#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n#include "Position.inc"\n#else\nlocalPos()\n#endif\n;\n}\n'),
        ):
            with self.subTest(label=label):
                self.assertEqual(unguarded_qt6_calls("inline void position() {}\n" + head + body), [])

    def test_identifier_characters_cover_every_non_ascii_character(self) -> None:
        # r2 pass 5 A4/A5: a Devanagari vowel sign (a spacing mark, outside `\w`) continues an identifier.
        self.assertEqual(
            [n for n, _ in unguarded_qt6_calls("using Qा = QMouseEvent;\ninline QPointF f(const QMouseEvent* e) { return e->\nQा::\nposition(); }\n")],
            [4],
        )
        self.assertEqual(
            [n for n, _ in unguarded_qt6_calls("inline QPointF f(const QMouseEvent* e) {\nreturn e->Qा::\n#if FLAG\n#endif\nposition();\n}\n")],
            [2],
        )
        self.assertEqual(unguarded_qt6_calls("struct E { int positionा() const; };\ninline int f(const E* e) { return e->\npositionा(); }\n"), [])
        # a user-defined literal suffix with `$` or a mark before a digit is still one token before the dot
        for literal in ("1_event$2", "1_eventा2", "1_event\\u0041"):
            with self.subTest(literal=literal):
                fixture = f"inline QPointF f() {{\nreturn {literal}.\n#if FLAG\n#endif\nposition();\n}}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])

    def test_raw_string_delimiters_may_contain_a_quote(self) -> None:
        # r2 pass 5 A6: d-chars are any basic source character except space, parentheses, backslash and
        # control characters, so `R""(...)""` and `R"-"(...)-""` are valid raw strings.
        for opener, closer in (('R""(', ')""'), ('R"-"(', ')-""'), ('R"x"(', ')x""')):
            with self.subTest(opener=opener):
                self.assertEqual(unguarded_qt6_calls(f"const char *s = {opener}e->\nposition(){closer};\n"), [])

    def test_a_splice_with_trailing_blanks_or_crlf_is_a_splice_everywhere(self) -> None:
        # r2 pass 5 A7: GCC accepts blanks between the backslash and the newline (and CRLF line ends).
        self.assertEqual(unguarded_qt6_calls("/\\ \t\n* e->\nposition(); */\n"), [])
        self.assertEqual(unguarded_qt6_calls("/\\ \n/ e->\nposition();\n"), [])
        self.assertEqual(len(unguarded_qt6_calls("/* note *\\ \n/ auto p = e->position();\n")), 1)
        for call in ("e->pos\\ \t\nition()", "e->pos\\\r\nition()", "e->pos\\\t \nition()"):
            with self.subTest(call=call):
                self.assertEqual(len(unguarded_qt6_calls(f"auto p = {call};\n")), 1)

    def test_a_byte_order_mark_does_not_hide_the_first_directive(self) -> None:
        # r2 pass 5 A8: the compiler strips a leading U+FEFF before it lexes the first line.
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls("﻿#include <vendor/\\\n*types.h>\n" + live)], [3])
        self.assertEqual(unguarded_qt6_calls("﻿#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\nauto p = e->position();\n#endif\n"), [])

    def test_the_final_else_after_a_qt_below_6_check_stays_a_qt6_arm(self) -> None:
        # r2 pass 5 A9: the `< 6` check must fail for any later arm to run, however many alternatives intervene.
        for keyword in ("elif", "elifdef", "elifndef"):
            with self.subTest(keyword=keyword):
                fixture = (
                    "#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)\ninline int oldOnly() { return 0; }\n"
                    f"#{keyword} FLAG\ninline int alternate() {{ return 0; }}\n#else\n"
                    "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n#endif\n"
                )
                self.assertEqual(unguarded_qt6_calls(fixture), [])

    def test_c23_alternative_arm_directives_never_join_or_inherit_a_qt6_arm(self) -> None:
        # r2 / pass 3 A5 and A6: `#elifdef` / `#elifndef` are alternative arms like `#elif`.
        def arms(keyword: str) -> str:
            return (
                "struct E { int localPos() const { return 0; } };\n"
                "inline int position() { return 0; }\n"
                "inline int localPos() { return 0; }\n"
                "inline int f(const E *e) {\n"
                "return\n"
                "#if FLAG\n"
                " e->\n"
                f"#{keyword} ALT\n"
                " position() +\n"
                "#endif\n"
                " localPos();\n"
                "}\n"
            )

        # the first arm's `e->` is completed by `localPos()` after the #endif, never by the free call in
        # the second arm, so no spelling of the alternative arm reports anything
        for keyword in ("elif", "elifdef", "elifndef", "else"):
            with self.subTest(keyword=keyword, case="no join across the arm"):
                self.assertEqual(unguarded_qt6_calls(arms(keyword)), [])
            with self.subTest(keyword=keyword, case="the arm is not the Qt 6 arm"):
                fixture = (
                    "#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)\n"
                    f"#{keyword} FLAG\n"
                    "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
                    "#endif\n"
                )
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [3])

    def test_a_header_name_is_lexed_only_where_one_is_grammatical(self) -> None:
        # r3 / pass 6 A1: `__has_include` opens a header name only as a whole identifier, so
        # `pick$__has_include(` (a `$` identifier, GCC accepts it) is an ordinary call whose `<%` is
        # the brace digraph; the base reports the member access on line 2.
        for name in ("__has_include", "__has_include_next", "__has_embed"):
            with self.subTest(name=f"pick$ prefix, {name}"):
                fixture = (
                    f"inline QPointF pick${name}(std::initializer_list<QPointF> xs) {{ return *xs.begin(); }}\n"
                    f"inline QPointF f(const QMouseEvent *e) {{ return pick${name}(<% e->position() %>); }}\n"
                )
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])
            with self.subTest(name=f"UCN prefix, {name}"):
                fixture = f"inline QPointF f(const QMouseEvent *e) {{ return \\u00c9{name}(<% e->position() %>); }}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [1])

    def test_every_grammatical_header_name_context_hides_a_comment_opener(self) -> None:
        # r3 / pass 6 A2: `#pragma GCC dependency <...>`, `#embed <...>` and `__has_embed(<...>)` take a
        # header name too, so `/*` or `//` inside it (even across a splice) opens no comment. The live
        # call after the directive stays visible (the base reports it).
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        for head in (
            "#pragma GCC dependency <vendor/\\\n*types.h>\n",
            "%:pragma GCC dependency <vendor/\\ \n*types.h>\n",
            "#  pragma   GCC   dependency <vendor/*types.h>\n",
            "#pragma GCC dependency <vendor/\\\n/types.h>\n",
            "#embed <vendor/\\\n*data.bin>\n",
            "%: embed <vendor/*data.bin>\n",
            "#if __has_embed(<vendor/\\\n*data.bin>)\n#endif\n",
        ):
            with self.subTest(head=head):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + live)], [head.count("\n") + 1])
        # a `<` after other pragmas is a comparison or a template bracket, so a comment can open
        self.assertEqual(unguarded_qt6_calls("#pragma GCC diagnostic < /* e->\nposition(); */\n"), [])

    def test_a_dangling_prefix_never_joins_a_tail_from_a_mutually_exclusive_arm(self) -> None:
        # r3 / pass 6 A3: the prefix exists only when FLAG holds and the tail only when it does not, so
        # the two are never one expression (FLAG is the same unchanged macro at both tests; the base
        # returns []).
        fixture = (
            "inline QPointF position() { return {}; }\n"
            "inline QPointF f(const QMouseEvent *e) {\n"
            "return\n#if FLAG\ne->\n#endif\n#if FLAG\nlocalPos();\n#else\nposition();\n#endif\n}\n"
        )
        self.assertEqual(unguarded_qt6_calls(fixture), [])
        head = "inline QPointF f(const QMouseEvent *e) {\nreturn\n"
        # Exclusive only by the same condition text with opposite polarity (`#ifdef X` / `#ifndef X`, an
        # `#if X` and the `#else` of another `#if X`); anything else may both hold, so it joins and reports.
        for label, body, expected in (
            ("ifdef then ifndef", "#ifdef FLAG\ne->\n#endif\n#ifndef FLAG\nposition();\n#endif\n}\n", []),
            ("an elif arm that needs the same condition", "#if A\ne->\n#endif\n#if B\nlocalPos();\n#elif A\nposition();\n#endif\n}\n", [4]),
            ("a differently spelled negation", "#if A\ne->\n#endif\n#if !A\nposition();\n#endif\n}\n", [4]),
        ):
            with self.subTest(label=label):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + body)], expected)
        # the same arms are one expression when nothing makes them exclusive
        self.assertEqual(
            [n for n, _ in unguarded_qt6_calls(head + "#if FLAG\ne->\n#endif\nposition();\n}\n")],
            [4],
        )
        self.assertEqual(
            [n for n, _ in unguarded_qt6_calls(head + "#if FLAG\ne->\n#endif\n#if OTHER\nlocalPos();\n#else\nposition();\n#endif\n}\n")],
            [4],
        )
        # a macro that is defined or undefined anywhere in the file may differ between the two tests
        redefined = (
            "inline QPointF f(const QMouseEvent *e) {\nreturn\n#if FLAG\ne->\n#endif\n#undef FLAG\n"
            "#if FLAG\nlocalPos();\n#else\nposition();\n#endif\n}\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(redefined)], [4])

    def test_independent_conditional_groups_do_not_multiply_the_live_prefixes(self) -> None:
        # r3 / pass 6 A4: each group adds an equivalent qualifier on both arms, so the live set doubled per
        # group (4,096 strings at 12 groups, 2**32 at 32). The set is merged by what the future needs and
        # capped. The bound is asserted as work done (pattern calls), not as a timing.
        groups = 32
        fixture = (
            "struct E : QMouseEvent { using A = E; using B = E; };\n"
            "inline QPointF f(const E *e) {\nreturn e->E::\n"
            + "".join(f"#if B{i}\nA::\n#else\nB::\n#endif\n" for i in range(groups))
            + "localPos();\n}\n"
        )

        class Counting:
            def __init__(self, pattern: "re.Pattern[str]", budget: int) -> None:
                self.pattern, self.budget, self.calls = pattern, budget, 0

            def match(self, *args: object, **kwargs: object):
                self.calls += 1
                if self.calls > self.budget:
                    raise AssertionError(f"live prefix set is unbounded: more than {self.budget} candidate matches")
                return self.pattern.match(*args, **kwargs)

            def __getattr__(self, name: str):
                return getattr(self.pattern, name)

        counting = Counting(QT6_ONLY_CALL, 64 * groups)
        with mock.patch.object(sys.modules[__name__], "QT6_ONLY_CALL", counting):
            self.assertEqual(unguarded_qt6_calls(fixture), [])

    def test_a_live_prefix_set_over_the_cap_fails_closed(self) -> None:
        # r3 / pass 6 A4: past MAX_LIVE_PREFIXES the scan reports the line (as it does for an #include it
        # cannot read) instead of dropping prefixes or running on.
        fixture = "inline QPointF f(const QMouseEvent *e) {\nreturn e->\n#if FLAG\nQMouseEvent::\n#endif\nlocalPos();\n}\n"
        self.assertEqual(unguarded_qt6_calls(fixture), [])
        with mock.patch.object(sys.modules[__name__], "MAX_LIVE_PREFIXES", 1):
            self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [2])

    def test_the_final_else_after_an_elif_is_a_qt6_arm_only_when_the_version_macros_are_trusted(self) -> None:
        # r3 / pass 6 A5: with QT_VERSION or QT_VERSION_CHECK redefined in the file, the check says nothing
        # about the Qt kit, so the final #else (after an #elif) is not a Qt 6 arm (the base reports line 9).
        body = (
            "#if QT_VERSION < QT_VERSION_CHECK(6,0,0)\nint oldOnly;\n#elif 0\nint alt;\n#else\n"
            "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n#endif\n"
        )
        for label, prologue, epilogue in (
            (
                "QT_VERSION_CHECK overridden",
                '#pragma push_macro("QT_VERSION_CHECK")\n#undef QT_VERSION_CHECK\n#define QT_VERSION_CHECK(a,b,c) 0\n',
                '#pragma pop_macro("QT_VERSION_CHECK")\n',
            ),
            (
                "QT_VERSION overridden",
                '#pragma push_macro("QT_VERSION")\n#undef QT_VERSION\n#define QT_VERSION 0x060000\n',
                '#pragma pop_macro("QT_VERSION")\n',
            ),
        ):
            with self.subTest(label=label):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(prologue + body + epilogue)], [9])
        # trusted macros: the arm after the #elif is still Qt 6 only (pass 5 A9), and so is the plain form
        self.assertEqual(unguarded_qt6_calls(body), [])

    def test_a_condition_whose_text_was_blanked_proves_no_exclusivity(self) -> None:
        # r3 / pass 7 A1: string, character and header-name contents are blanked before a condition is read,
        # so `'A' == 'A'` and `'A' == 'B'` (or two different `__has_include(<...>)` probes) read as one text.
        # Such a condition is not comparable, so the two groups may both hold and the access joins (reported).
        head = "inline QPointF f(const QMouseEvent *e) {\nreturn\n"
        for label, first, second in (
            ("character literals", "'A' == 'A'", "'A' == 'B'"),
            ("string literals", '"a" == "a"', '"a" == "b"'),
            ("angle header probes", "__has_include(<a.h>)", "__has_include(<b.h>)"),
            ("quoted header probes", '__has_include("a.h")', '__has_include("b.h")'),
        ):
            with self.subTest(label=label):
                fixture = f"{head}#if {first}\ne->\n#endif\n#if {second}\nlocalPos();\n#else\nposition();\n#endif\n}}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [4])

    def test_a_splice_formed_comment_opener_on_a_directive_line_hides_nothing(self) -> None:
        # r3 / pass 7 A4: a header name a probe's name does not announce (a macro this file defines as
        # __has_include, #pragma include_alias) is still lexed as one, so a `/` and `*` joined by a splice inside it
        # open no comment and the live call stays visible. (A header-unit `import <...>;` is not one: this guard
        # protects builds without C++20 modules, where `import` is an ordinary name; see pass 8 A1 / pass 9 A1.)
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        for head in (
            "#define HAS_HEADER __has_include\n#if HAS_HEADER(<vendor/\\\n*types.h>)\n#endif\n",
            "#pragma include_alias(<vendor/\\\n*types.h>, <other.h>)\n",
            "#pragma include_alias(<other.h>, <vendor/\\\n*types.h>)\n",
        ):
            with self.subTest(head=head):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + live)], [head.count("\n") + 1])
        # a real comment opener that is not spliced still opens a comment on a directive line, and a spliced one
        # outside a directive line still does
        self.assertEqual(unguarded_qt6_calls("#if FLAG /* e->\nposition(); */\n#endif\n"), [])
        self.assertEqual(unguarded_qt6_calls("/\\\n* e->\nposition(); */\n"), [])

    def test_a_header_probe_name_the_file_redefines_or_escapes_is_not_a_probe(self) -> None:
        # r3 / pass 7 A5: `#undef __has_include` makes it an ordinary name, and `\u{41}` / `\N{...}` (C++23
        # delimited and named escapes) end in a brace but continue an identifier.
        tail = "inline QPointF f(const QMouseEvent *e) {\nreturn __has_include(<% e->position() %>);\n}\n"
        self.assertEqual(
            [n for n, _ in unguarded_qt6_calls("#undef __has_include\ninline QPointF __has_include(std::initializer_list<QPointF> x) { return *x.begin(); }\n" + tail)],
            [4],
        )
        for escape in ("\\u{41}", "\\N{LATIN CAPITAL LETTER A}", "\\u0041", "$"):
            with self.subTest(escape=escape):
                fixture = f"inline QPointF f(const QMouseEvent *e) {{ return {escape}__has_include(<% e->position() %>); }}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [1])
        # the real probe still hides a comment opener inside its header name
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls("#if __has_include(<vendor/*types.h>)\n#endif\n" + live)], [3])

    def test_a_prefix_survives_a_conditional_only_on_the_paths_that_did_not_consume_it(self) -> None:
        # r3 / pass 7 A6: when an arm consumes the prefix, the prefix continues past the group only where that arm
        # was not taken, so a later group's arm that needs the opposite condition never joins it. The origin of a
        # prefix is a disjunction of the paths that kept it alive.
        head = "inline QPointF position() { return {}; }\ninline QPointF f(const QMouseEvent *e) {\n"
        for label, body in (
            ("implicit else of the consuming group", "e->\n#if FLAG\nlocalPos();\n#endif\n#if FLAG\nposition();\n#else\nlocalPos();\n#endif\nreturn {};\n}\n"),
            ("explicit empty else", "e->\n#if FLAG\nlocalPos();\n#else\n#endif\n#if FLAG\nposition();\n#else\nlocalPos();\n#endif\nreturn {};\n}\n"),
            (
                "surviving paths are a disjunction",
                "e->\n#if A\nQMouseEvent::\n#elif B\nQMouseEvent::\n#else\nlocalPos();\n#endif\n"
                "#if A\nlocalPos();\n#elif B\nlocalPos();\n#else\nposition();\n#endif\n}\n",
            ),
        ):
            with self.subTest(label=label):
                self.assertEqual(unguarded_qt6_calls(head + body), [])
        # a path on which nothing consumed it still joins: the first group has no arm that is taken when FLAG is false
        still = "e->\n#if FLAG\nlocalPos();\n#endif\nposition();\n}\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls(head + still)], [3])

    def test_a_qualifier_named_like_the_accessor_is_not_the_accessor(self) -> None:
        # r3 / pass 7 A8: `e->position::localPos()` names the member after a scope operator, so `position` is a
        # qualifier there; the base returned [] on the split form, the head reported it.
        head = "using position = QMouseEvent;\ninline QPointF f(const QMouseEvent *e) {\n"
        for label, body in (
            ("split by a conditional", "return e->\n#if FLAG\n#endif\nposition::localPos();\n}\n"),
            ("one line", "return e->position::localPos();\n}\n"),
            ("scope operator on the next line", "return e->position\n::localPos();\n}\n"),
        ):
            with self.subTest(label=label):
                self.assertEqual(unguarded_qt6_calls(head + body), [])
        self.assertEqual(len(unguarded_qt6_calls("auto p = e->position ();\n")), 1)
        self.assertEqual(len(unguarded_qt6_calls("auto p = e->QMouseEvent::position();\n")), 1)

    def test_a_line_start_import_opens_a_header_name_only_in_an_import_declaration(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 8 A1: `import` is an ordinary variable here, so `<` is
        # less-than; reading `< e->` as a header name hid the call (the base reports line 4).
        fixture = "inline bool f(const QMouseEvent *e) {\n    int import = 0;\n    return\n    import < e->position().x();\n}\n"
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [4])
        self.assertEqual([n for n, _ in unguarded_qt6_calls("int import = 0;\nbool b = import < e->position().x();\n")], [2])
        # pass 9 A1: a variable template named `import` (`import < T >;`) is not a header-unit import either
        fixture = (
            "template<class T> constexpr bool import = true;\ninline bool f(const QMouseEvent& e) {\nreturn\n"
            "import < decltype(e.position()) >;\n}\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [4])

    def test_a_probe_operand_is_a_header_name_only_where_the_probe_is_evaluated(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 9 A3: a #define body is not evaluated, so the probe spelling there
        # takes ordinary tokens (`<%` is the brace digraph) and the access in it stays visible.
        fixture = (
            "#undef __has_include\n"
            "inline QPointF __has_include(std::initializer_list<QPointF> xs) { return *xs.begin(); }\n"
            "#define POS(e) __has_include(<% (e).position() %>)\n"
            "inline QPointF f(const QMouseEvent& e) { return POS(e); }\n"
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [3])
        # pass 9 A2: `(<` after a macro that is not a probe alias is ordinary tokens (`<:` is the `[` digraph), so a
        # real comment there stays a comment (the base returns [])
        for head in ("#define FLAG(x) 1\n#if FLAG(<: /*\n", "#define FLAG(x, y) 1\n#if FLAG(0, <: /*\n", "#if 0\n#elif FLAG(<: /*\n", "#pragma vendor (<: /*\n"):
            with self.subTest(head=head):
                self.assertEqual(unguarded_qt6_calls(head + " e->position();\n*/ :>)\n" + ("#endif\n" if "#if" in head else "")), [])
        # a function-like macro passing its argument on to the probe lexes it as ordinary tokens too
        self.assertEqual(unguarded_qt6_calls("#define HAS(x) __has_include(x)\n#if HAS(<a/*\n e->position();\n*/ >)\n#endif\n"), [])

    def test_a_blanked_alias_operand_proves_no_exclusivity(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 9 A7: two probes through an alias with different header names
        # blank to one text (`HAS_HEADER(<>)`), so they prove nothing about each other and the access joins.
        body = (
            "inline QPointF f(const QMouseEvent* e) {\nreturn\n#if HAS_HEADER(<vector>)\ne->\n#endif\n"
            "#if HAS_HEADER(<mlv_missing_7d5121.h>)\nlocalPos();\n#else\nposition();\n#endif\n}\n"
        )
        for head in ('#include "probe_alias.inc"\n', "#define HAS_HEADER __has_include\n"):
            with self.subTest(head=head):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + body)], [5])

    def test_an_escape_before_a_splice_in_a_literal_hides_no_live_code(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 9 A4: the base reports line 3 for `"a\\<newline>b"` (and the
        # character form); a literal must not be ended at the physical newline there.
        for opener, closer in (('const char *s = "a', 'b"'), ("const char c = '", "n'")):
            with self.subTest(opener=opener):
                fixture = f"inline QPointF f(const QMouseEvent* e) {{\n{opener}\\\\\n{closer}; return e->position();\n}}\n"
                self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [3])

    def test_a_header_probe_opens_a_header_name_only_on_a_directive_line(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 8 A2: whether the file undefines the probe is read from the
        # lexed directives, never the raw text: `#undef/**/__has_include` and a spliced `#un\<newline>def` are
        # missed by a raw check, and a raw string holding `#undef __has_include` is not a directive.
        body = (
            "inline QPointF __has_include(std::initializer_list<QPointF> xs) { return *xs.begin(); }\n"
            "inline QPointF f(const QMouseEvent *e) {\nreturn __has_include(<% e->position() %>);\n}\n"
        )
        for label, head in (("comment after the directive name", "#undef/**/__has_include\n"), ("spliced directive name", "#un\\\ndef __has_include\n")):
            with self.subTest(label=label):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + body)], [head.count("\n") + 3])
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        fixture = 'const char *s = R"(\n#undef __has_include\n)";\n#if __has_include(<vendor/*types.h>)\n#endif\n' + live
        self.assertEqual([n for n, _ in unguarded_qt6_calls(fixture)], [6])

    def test_a_splice_formed_comment_on_a_directive_line_is_a_comment(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 8 A4: `/\<newline>*` is a comment opener on a directive line
        # too (GNU preprocessing gives `int n = 1;`), and a macro name behind a comment on #undef / #define is
        # still redefined, so the final #else after an #elif is not trusted as a Qt 6 arm.
        mark = "\n".join(["#define MARK 1 /\\", "* comment", " e->", " position();", "*/", "int n = MARK;"]) + "\n"
        self.assertEqual(unguarded_qt6_calls(mark), [])
        override = "\n".join(
            [
                '#pragma push_macro("QT_VERSION_CHECK")',
                "#undef /\\",
                "* x */ QT_VERSION_CHECK",
                "#define /\\",
                "* x */ QT_VERSION_CHECK(a,b,c) 0",
            ]
        ) + "\n"
        tail = (
            "#if QT_VERSION < QT_VERSION_CHECK(6,0,0)\nint oldOnly;\n#elif 0\nint alt;\n#else\n"
            "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n#endif\n"
            '#pragma pop_macro("QT_VERSION_CHECK")\n'
        )
        self.assertEqual([n for n, _ in unguarded_qt6_calls(override + tail)], [11])
        self.assertEqual([n for n, _ in unguarded_qt6_calls("#undef/**/QT_VERSION_CHECK\n" + tail)], [7])

    def test_a_header_name_opens_no_literal_and_an_aliased_probe_takes_one(self) -> None:
        # QT-API-GUARD-HEADER-NAME-LEXING-1 / pass 8 A10: a quoted header name has no escapes (`"unused\"` ends at
        # its quote), and on an #if / #elif line `(<` or `,<` can only start a header name (a macro alias of the
        # probe), so `/*` inside it opens no comment.
        live = "inline QPointF f(const QMouseEvent *e) { return e->position(); }\n"
        for head in (
            '#if __has_include("unused\\")\n#endif\n',
            "#define HAS_HEADER __has_include\n#if HAS_HEADER(<vendor/*types.h>)\n#endif\n",
            "#define HAS_HEADER __has_include\n#if 0\n#elif HAS_HEADER(<vendor//types.h>)\n#endif\n",
            '#pragma message("a\\"b")\n',
        ):
            with self.subTest(head=head):
                self.assertEqual([n for n, _ in unguarded_qt6_calls(head + live)], [head.count("\n") + 1])
        # a string is still a string: its contents stay blanked, an escaped quote does not end it, and a splice joins it
        self.assertEqual(unguarded_qt6_calls('auto s = "x\\" e->position()";\n'), [])
        self.assertEqual(unguarded_qt6_calls('auto s = "x \\\n e->position()";\n'), [])


if __name__ == "__main__":
    unittest.main()
