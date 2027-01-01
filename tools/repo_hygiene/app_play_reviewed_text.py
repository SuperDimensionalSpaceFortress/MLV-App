"""APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1 r9 (HUB-TICK 20261203T2119Z): the pinned capture's code is compared with the text that was reviewed.

A frame-pinned capture (``--target-presented-frames``) is judged on a few members and helpers. Rounds r1-r8 tried to recognise every C++ spelling
that could break them, and each review found another spelling. This module does not classify code. It compares TOKEN TEXT (comments and
whitespace removed, literals kept) with a digest of the text a reviewer read. Any change is a finding, whatever the spelling.

Four closed checks, all against ``app_play_reviewed_text.json``:

* ``regions``: the exact text of the code the capture depends on, and of each helper it passes its members to;
* ``exits``: in the two long functions, the guard text of every return / throw / break / continue / goto and directive line;
* ``names``: every statement that names a protected member (so a new use, a removed use and an edited use are all findings);
* ``callees``: how often each accepted helper name is written (so a second declaration of one is a finding).

To re-review a change, run this and read the diff it prints::

    py -3 -m tools.repo_hygiene.app_play_reviewed_text --repin --base fork/master

It prints the old and new text and the new JSON entries. It never writes the pin: a person pastes the entries after reading the diff.
"""

from __future__ import annotations

import argparse
import difflib
import functools
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PIN_FILE = Path(__file__).with_suffix(".json")
REPIN_COMMAND = "py -3 -m tools.repo_hygiene.app_play_reviewed_text --repin --base fork/master"

MAIN = "platform/qt/MainWindow.cpp"
MAIN_HEADER = "platform/qt/MainWindow.h"
RANGE = "platform/qt/PlaybackFrameRange.h"
END_OF_DIRECTIVE = "¶"
REVIEWED_MACROS = ("ACTIVE_RECEIPT",)   # macros the pinned text uses: the one definition of each is a region

# id -> (path, function or "", first tokens, last tokens). Inside a function the region starts at its first tokens, which must occur once.
# Last tokens: a token text (the first one after the start), "{}" (the closing brace of the next block), "$" (the end of the function).
# A region with a function and no first tokens starts at the function's signature, so every earlier exit in it is pinned too.
REGIONS: dict[str, tuple[str, str, str, str]] = {
    "begin": (MAIN, "beginPlaybackSmokeTelemetry", "", "m_playbackSmokeLastPresentedFrame = - 1 ;"),
    "present": (MAIN, "notePlaybackSmokePresentedFrame", "", "m_playbackSmokePinnedWindow . notePresent ( static_cast < int64_t > ( displayFrame ) ) ;"),
    "present-stop": (MAIN, "notePlaybackSmokePresentedFrame",
                     "if ( m_playbackSmokeTargetPresentedFrames > 0 && m_playbackSmokePresentedFrames >= m_playbackSmokeTargetPresentedFrames", "$"),
    "finish": (MAIN, "finishPlaybackSmokeTelemetry", "", "m_playbackSmokeActive = false ;"),
    "acquire": (MAIN, "drawFrameReady", "", "m_playbackSmokeTargetPresentedFrames > 0 ) ;"),
    "engine-holds": (MAIN, "playbackHandling", "", "m_playRequiredSourceFrames ) ) return ;"),
    "smoke-target": (MAIN, "runGuiPlaybackSmoke", "", "m_playbackSmokeTargetPresentedFrames = qMax ( 0 , options . targetPresentedFrames ) ;"),
    "smoke-loop": (MAIN, "runGuiPlaybackSmoke", "beginMeasuredDispatchLoop ( ) ;", "endMeasuredDispatchLoop ( ) ;"),
    "smoke-verdict": (MAIN, "runGuiPlaybackSmoke", "contactSheetEndFrame = contactSheetLoopCutOutFrame ; }", "return 11 ; }"),
    "programmaticPlay": (MAIN, "programmaticPlay", "", "$"),
    "programmaticPlayState": (MAIN, "programmaticPlayState", "", "$"),
    "programmaticPlayConsumed": (MAIN, "programmaticPlayConsumed", "", "$"),
    "isolateAutomationPacing": (MAIN, "isolateAutomationPacing", "", "$"),
    "measuredDispatchBegin": (MAIN, "measuredDispatchBegin", "", "$"),
    "measuredDispatchCounting": (MAIN, "measuredDispatchCounting", "", "$"),
    "getFramerate": (MAIN, "getFramerate", "", "$"),
    "playbackPaceGuardFps": (MAIN, "playbackPaceGuardFps", "", "$"),
    "bool01": (MAIN, "", "static QString bool01 (", "{}"),
    "mlvappPlaybackUnpacedRequested": (MAIN, "", "static bool mlvappPlaybackUnpacedRequested (", "{}"),
    **{f"#define {name}": (MAIN, "", f"define {name}", END_OF_DIRECTIVE) for name in REVIEWED_MACROS},
    **{name: (RANGE, "", f"{kind} {name}{tail}", "{}") for kind, tail, names in (
        ("inline bool", " (", ("sourceFrameInsideAdmittedWindow", "pinnedUnpacedHoldReached", "pacedMeasuredHoldApplies", "pacedMeasuredHoldReached",
                               "measuredPlayLoopShouldStop", "playbackAcquiresOldestReadyFirst", "presentedTransitionInfersLoopWrap",
                               "contactSheetInPassTargetsAreSourceFrames")),
        ("inline int64_t", " (", ("pinnedCaptureObservedFrames", "pinnedWindowFirstFrame", "pinnedWindowShownCount", "pinnedPresentStopCount",
                                  "pinnedWindowObservedFrames", "contactSheetInPassTargetSourceFrames")),
        ("inline double", " (", ("pacedMeasuredHoldLanding", "fpsExcludingGrabCost")),
        ("inline PlayStopState", " (", ("evaluatePlayStop",)),
        ("struct", " {", ("PinnedWindowPresents", "SourceFrameAdvanceCounter"))) for name in names},
    "kMeasuredPlayMaxFramesInFlight": (RANGE, "", "constexpr int64_t kMeasuredPlayMaxFramesInFlight =", ";"),
    "fpsAfterFirstPresent": ("platform/qt/PlaybackNativePaceGuard.h", "", "inline double fpsAfterFirstPresent (", "{}"),
    "guardPaceFps": ("platform/qt/PlaybackNativePaceGuard.h", "", "inline double guardPaceFps (", "{}"),
    "presentationLoopWraps": ("platform/qt/PlaybackSourceAdvanceTracker.h", "", "inline int presentationLoopWraps (", "{}"),
    "PlaybackGateCounters": ("platform/qt/PlaybackGatePolicy.h", "", "struct PlaybackGateCounters {", "{}"),
    "IntervalScope": ("platform/qt/GuiHopWaitSplit.h", "", "class IntervalScope {", "{}"),
    # by-value declarations whose bodies live in another .cpp: a body cannot write its caller's argument, so the declaration is the contract
    "setGuiTraceActive": ("platform/qt/PlaybackDueWake.h", "", "void setGuiTraceActive (", ";"),
    "resetSwapTelemetry": ("platform/qt/GpuDisplayWindow.h", "", "static void resetSwapTelemetry (", ";"),
    "gpuPresentEventSetContext": ("platform/qt/GpuPreviewProcessing.h", "", "void gpuPresentEventSetContext (", ";"),
}
PIN_PATHS = frozenset(path for path, _, _, _ in REGIONS.values()) | {MAIN_HEADER}
# The two functions with unpinned text between their regions. Every exit up to the end of the function's last region is pinned with its guards.
EXIT_FUNCTIONS = ("notePlaybackSmokePresentedFrame", "runGuiPlaybackSmoke")
EXIT_TOKENS = frozenset({"return", "throw", "break", "continue", "goto", "co_return", "asm", "__asm__", "__asm", "#", "%:"})

# Every statement that names one of these is pinned. ``displayFrame`` is a parameter, so it is read in its own function only.
NAMES = (
    "m_playbackSmokeTargetPresentedFrames", "m_playbackSmokeLastPresentedFrame", "m_playbackSmokePinnedWindow", "m_playbackSmokePresentedFrames",
    "m_automationPacingIsolated", "m_pacedMeasuredHoldSession", "m_playbackSmokeActive", "m_playbackSmokeSessionId", "m_playRequiredSourceFrames",
    "m_sourceAdvance", "m_playRequestedSeconds", "m_playPaceFps", "m_automationVerdict", "displayFrame")
NAME_FUNCTION = {"displayFrame": "notePlaybackSmokePresentedFrame"}
# Helpers the protected members are passed to. Each written occurrence is counted in MainWindow.cpp and in every scanned header.
CALLEES = (
    "qMax", "qMin", "qAbs", "bool01", "arm", "setGuiTraceActive", "pinnedPresentStopCount", "pinnedWindowObservedFrames",
    "pinnedUnpacedHoldReached", "pacedMeasuredHoldReached", "pacedMeasuredHoldApplies", "measuredPlayLoopShouldStop", "pacedMeasuredHoldLanding",
    "playbackAcquiresOldestReadyFirst", "presentedTransitionInfersLoopWrap", "presentationLoopWraps", "fpsExcludingGrabCost",
    "fpsAfterFirstPresent", "contactSheetInPassTargetsAreSourceFrames", "contactSheetInPassTargetSourceFrames", "guardPaceFps",
    "hopPresentInterval", "IntervalScope", "gpuPresentEventSetContext", "resetSwapTelemetry", "evaluatePlayStop", "m_window",
    "PlaybackGateCounters", "sourceFrameInsideAdmittedWindow", "pinnedCaptureObservedFrames", "pinnedWindowFirstFrame", "pinnedWindowShownCount",
    "PinnedWindowPresents", "notePresent", "mlvappPlaybackUnpacedRequested", "programmaticPlayConsumed")
# Qt members that telemetry calls thousands of times as ``x.arg( )``. A call is written after ``.`` or ``->``; a declaration cannot be. So only
# the occurrences written any other way are counted, and the tree has none.
MEMBER_CALLEES = ("arg", "insert")

_TOKEN = re.compile(
    r'(?:u8|[uUL])?R"(?P<d>[^()\\ ]{0,16})\(.*?\)(?P=d)"\w*|(?:u8|[uUL])?"(?:\\.|[^"\\\n])*"\w*|(?:u8|[uUL])?\'(?:\\.|[^\'\\\n])+\'\w*'
    r"|[A-Za-z_]\w*|\.?[0-9](?:[eEpP][+-]|'[0-9A-Za-z_]|[0-9A-Za-z_.])*"
    r"|<<=|>>=|\.\.\.|->\*|::|->|\.\*|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^]=|##|%:|<%|%>|<:|:>|\S", re.S)
_DIRECTIVE_LINE = re.compile(r"(?m)^([ \t\f\v]*(?:#|%:|\?\?=)[^\n]*)$")
_SPLICE = re.compile(r"\\[ \t\f\v]*\r?\n|\?\?/")
_CONDITIONAL = re.compile(r"(?<= )(?:#|%:|\? \? =) (if|ifdef|ifndef|elif|else|endif)\b[^¶]*")
_BRACE = re.compile(r"(?<= )[{}](?= )")
_BOUNDARY = re.compile(r"(?<= )[;{}](?= )")


@functools.lru_cache(maxsize=48)
def canonical(text: str) -> str:
    """The token text: every token between single spaces. White space inside a literal becomes a control character, so a token holds no space;
    the end of a directive line is a token (``¶``), because a line break ends a directive."""
    from tools.repo_hygiene.app_play_scan import strip_cpp
    code = _DIRECTIVE_LINE.sub(rf"\1 {END_OF_DIRECTIVE}", strip_cpp(text)[1])
    tokens = (match.group(0) for match in _TOKEN.finditer(code))
    return " " + " ".join(re.sub(r"\s", "\x01", token) if token[-1:] in "\"'" or '"' in token else token for token in tokens) + " "


def digest(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def chunks_of(text: str) -> list[str]:
    """The text in short pieces (a piece ends at ``;``, ``{`` or ``}``), for the diff and for naming what changed."""
    return [piece for piece in re.split(r"(?<= [;{}]) ", text.strip()) if piece]


def _mark(chunk: str) -> str:
    return digest(chunk)[:6]


def pin_of(pieces: list[str]) -> dict:
    return {"sha256": digest("\n".join(pieces)), "marks": " ".join(_mark(piece) for piece in pieces)}


def _token_before(code: str, space: int) -> str:
    """The token that ends at the space at ``space``."""
    return code[code.rfind(" ", 0, space) + 1:space]


def _block_end(code: str, start: int) -> int:
    depth = 0
    for brace in _BRACE.finditer(code, start):
        depth += 1 if brace.group(0) == "{" else -1
        if depth == 0:
            return brace.end()
        if depth < 0:
            return -1
    return -1


@functools.lru_cache(maxsize=64)
def function_span(code: str, function: str) -> tuple[int, int] | None:
    """(start of the declaration, end of the body) of the one ``MainWindow::function(`` in the token text, None unless there is exactly one."""
    anchor = f" MainWindow :: {function} ( "
    if code.count(anchor) != 1:
        return None
    at = code.index(anchor)
    previous = max(code.rfind(" ; ", 0, at + 1), code.rfind(" } ", 0, at + 1), code.rfind(" { ", 0, at + 1), code.rfind(f" {END_OF_DIRECTIVE} ", 0, at + 1))
    end = _block_end(code, at)
    return (max(previous, 0), end) if end > 0 else None


@functools.lru_cache(maxsize=48)
def _conditionals(code: str) -> tuple[tuple[int, str], ...]:
    """(offset, the conditional-compilation lines open after it), in order."""
    stack: list[str] = []
    out = []
    for match in _CONDITIONAL.finditer(code):
        word, line = match.group(1), match.group(0).strip()
        if word in ("if", "ifdef", "ifndef"):
            stack.append(line)
        elif word == "endif":
            if stack:
                stack.pop()
        elif stack:
            stack[-1] += " / " + line
        out.append((match.start(), " | ".join(stack)))
    return tuple(out)


def _open_conditionals(code: str, offset: int) -> str:
    current = ""
    for at, text in _conditionals(code):
        if at >= offset:
            break
        current = text
    return current


def region_span(code: str, function: str, first: str, last: str) -> tuple[int, int] | str:
    """(start, end) of a region in the token text, or the reason it cannot be found."""
    low, high = 0, len(code)
    if function:
        span = function_span(code, function)
        if span is None:
            return f"MainWindow::{function} is defined {code.count(f' MainWindow :: {function} ( ')}x (must be exactly once)"
        low, high = span
    start = low
    if first:
        found = code.count(f" {first} ", low, high)
        if found != 1:
            return f"its first text occurs {found}x (must be exactly once): {first}"
        start = code.index(f" {first} ", low, high)
    if last == "$":
        return start, high
    if last == "{}":
        end = _block_end(code, start)
        if end < 0:
            return "its block has no end"
        return start, end + 2 if code.startswith(" ; ", end) else end
    end = code.find(f" {last} ", start, high)
    return f"its last text is gone: {last}" if end < 0 else (start, end + len(last) + 1)


def region_pieces(code: str, region: str) -> list[str] | str:
    """The pinned pieces of a region: where it stands (open directives, open brackets, the token before it) and its text."""
    _, function, first, last = REGIONS[region]
    span = region_span(code, function, first, last)
    if isinstance(span, str):
        return span
    start, end = span
    where = f"[directives: {_open_conditionals(code, start)}]"
    if function and first:
        inside = code[function_span(code, function)[0]:start].split()
        where += f" [open: {inside.count('{') - inside.count('}')} {inside.count('(') - inside.count(')')} {inside.count('[') - inside.count(']')}]"
    if first:
        where += f" [after: {_token_before(code, start)}]"
    return [where, *chunks_of(code[start:end])]


def exit_pieces(code: str, function: str) -> list[str] | str:
    """Every exit token (and directive line) from the function's start to the end of its last region, each with the text of the blocks around it
    and of its own statement up to the exit: an added exit and an edited guard both change the list."""
    span = function_span(code, function)
    if span is None:
        return f"MainWindow::{function} is not defined exactly once"
    ends = [region_span(code, owner, first, last) for _, owner, first, last in REGIONS.values() if owner == function]
    known = [found[1] for found in ends if not isinstance(found, str)]
    if not known:
        return "no region of the function was found"
    tokens = code[span[0]:max(known)].split()
    out: list[str] = []
    heads: list[tuple[str, int, int]] = []   # (the text before the block, its statement's start, the brackets open around it)
    start = brackets = 0
    for index, token in enumerate(tokens):
        if token in "([":
            brackets += 1
        elif token in ")]":
            brackets -= 1
        elif token == "{":
            heads.append((" ".join(tokens[start:index]), start, brackets))
            start, brackets = index + 1, 0
        elif token == "}":
            if heads:
                _, outer, brackets = heads.pop()
                start = outer if brackets else index + 1
        elif token == ";" and brackets == 0:
            start = index + 1
        if token in EXIT_TOKENS:
            out.append(" > ".join([*(head for head, _, _ in heads[1:]), " ".join(tokens[start:index + 1])]))
    return out


def name_pieces(code: str, name: str) -> list[str]:
    """Every statement (with the ``;`` / ``{`` / ``}`` on both sides) that names ``name``, one entry for each time it is written."""
    low, high = 0, len(code)
    if name in NAME_FUNCTION:
        span = function_span(code, NAME_FUNCTION[name])
        if span is None:
            return ["the function is not defined exactly once"]
        low, high = span
    out = []
    at = code.find(f" {name} ", low, high)
    while at >= 0:
        before = max(code.rfind(f" {mark} ", 0, at + 1) for mark in ";{}")
        after = _BOUNDARY.search(code, at + len(name) + 1)
        out.append(code[max(before, 0):after.end() if after else len(code)].strip())
        at = code.find(f" {name} ", at + len(name) + 1, high)
    return out


def callee_count(code: str, name: str) -> int:
    count, at = 0, code.find(f" {name} ")
    while at >= 0:
        if name not in MEMBER_CALLEES or _token_before(code, at) not in (".", "->"):
            count += 1
        at = code.find(f" {name} ", at + len(name) + 1)
    return count


def _callee_paths(sources: dict[str, str]) -> list[str]:
    return [path for path in sources if path == MAIN or path.endswith(".h")]


def current(sources: dict[str, str]) -> tuple[dict[str, dict[str, list[str] | str]], dict[str, dict[str, int]]]:
    """(entry group -> entry id -> pieces or the reason there are none, callee -> path -> count) of ``sources``."""
    code = {path: canonical(text) for path, text in sources.items() if text}
    entries: dict[str, dict[str, list[str] | str]] = {"regions": {}, "exits": {}, "names": {}}
    for region, (path, _, _, _) in REGIONS.items():
        if path in code:
            entries["regions"][region] = region_pieces(code[path], region)
    if MAIN in code:
        for function in EXIT_FUNCTIONS:
            entries["exits"][function] = exit_pieces(code[MAIN], function)
    for path in code:
        for name in NAMES:
            if name in NAME_FUNCTION and path != MAIN:
                continue
            pieces = name_pieces(code[path], name)
            if pieces:
                entries["names"][f"{name} @ {path}"] = pieces
    counts: dict[str, dict[str, int]] = {}
    for path in _callee_paths(code):
        for name in (*CALLEES, *MEMBER_CALLEES):
            found = callee_count(code[path], name)
            if found:
                counts.setdefault(name, {})[path] = found
    return entries, counts


@functools.lru_cache(maxsize=1)
def pinned() -> dict:
    return json.loads(PIN_FILE.read_text(encoding="utf-8"))


def _path_of(group: str, entry: str) -> str:
    return REGIONS[entry][0] if group == "regions" and entry in REGIONS else entry.split(" @ ")[1] if group == "names" else MAIN


def scan_reviewed_text(sources: dict[str, str]) -> list[str]:
    """One finding for each entry that differs from the reviewed text (an entry whose file is not in ``sources`` is not read)."""
    pins = pinned()
    entries, counts = current(sources)
    problems: list[str] = []
    for path, text in sources.items():
        if path in (MAIN, MAIN_HEADER, RANGE):
            for splice in _SPLICE.finditer(text):
                problems.append(f"{path}:{text.count(chr(10), 0, splice.start()) + 1}: pinned-capture: a line splice joins lines before the token "
                                "text is read")
    for group, found in entries.items():
        reviewed = pins[group]
        for entry in sorted(set(found) | {entry for entry in reviewed if sources.get(_path_of(group, entry))}):
            pieces, pin = found.get(entry, []), reviewed.get(entry)
            label = f"{_path_of(group, entry)}: pinned-capture {group}: `{entry}`"
            if isinstance(pieces, str):
                problems.append(f"{label}: {pieces}. Re-review it, give REGIONS the new first or last text, then re-pin it: {REPIN_COMMAND}")
                continue
            if pin is not None and pin_of(pieces)["sha256"] == pin["sha256"]:
                continue
            marks = pin["marks"].split() if pin else []
            now = [_mark(piece) for piece in pieces]
            matcher = difflib.SequenceMatcher(None, marks, now, autojunk=False)
            changed = [(a0, a1, b0, b1) for tag, a0, a1, b0, b1 in matcher.get_opcodes() if tag != "equal"]
            new = [piece for _, _, b0, b1 in changed for piece in pieces[b0:b1]]
            problems.append(f"{label}: the text is not the reviewed text ({len(now)} pieces, reviewed {len(marks)}; {len(new)} new or edited"
                            + (f", first: `{new[0][:160]}`" if new else "") + f", {sum(a1 - a0 for a0, a1, _, _ in changed)} reviewed pieces gone). "
                            f"Re-review it, then re-pin it: {REPIN_COMMAND}")
    for name in sorted(set(counts) | set(pins["callees"])):
        reviewed_paths = pins["callees"].get(name, {})
        for path in sorted({p for p in (*counts.get(name, {}), *reviewed_paths) if sources.get(p)}):
            is_now, was = counts.get(name, {}).get(path, 0), reviewed_paths.get(path, 0)
            if is_now != was:
                problems.append(f"{path}: pinned-capture callees: `{name}` is written {is_now}x, reviewed {was}x (a second declaration of a helper "
                                f"changes what a reviewed call does). Re-review it, then re-pin it: {REPIN_COMMAND}")
    return problems


def pinned_identifiers(sources: dict[str, str]) -> frozenset[str]:
    """Every identifier of the pinned regions: a ``#define`` of one rewrites reviewed text without touching it."""
    found: set[str] = set(NAMES) | set(CALLEES)
    for region, (path, function, first, last) in REGIONS.items():
        text = sources.get(path, "")
        span = region_span(canonical(text), function, first, last) if text else "absent"
        if not isinstance(span, str):
            found.update(token for token in canonical(text)[span[0]:span[1]].split() if re.fullmatch(r"[A-Za-z_]\w*", token))
    return frozenset(found)


def build(sources: dict[str, str]) -> dict:
    """The pin file's content for ``sources`` (the caller has reviewed them)."""
    entries, counts = current(sources)
    out: dict = {"schema": "app-play-reviewed-text.v1"}
    for group, found in entries.items():
        out[group] = {}
        for entry, pieces in sorted(found.items()):
            if isinstance(pieces, str):
                raise ValueError(f"{group} {entry}: {pieces}")
            out[group][entry] = pin_of(pieces)
    out["callees"] = {name: dict(sorted(paths.items())) for name, paths in sorted(counts.items())}
    return out


def _git_sources(base: str, paths) -> dict[str, str]:
    out = {}
    for path in paths:
        shown = subprocess.run(["git", "-C", str(ROOT), "show", f"{base}:{path}"], capture_output=True)
        out[path] = shown.stdout.decode("utf-8", "replace").replace("\r\n", "\n") if shown.returncode == 0 else ""
    return out


def repin_report(sources: dict[str, str], base_sources: dict[str, str]) -> list[str]:
    """What changed, as lines: each entry that differs from its pin, the text diff against the base and the new JSON entry."""
    pins = pinned()
    (entries, counts), (old_entries, _) = current(sources), current(base_sources)
    lines: list[str] = []
    for group, found in entries.items():
        for entry in sorted(set(found) | set(pins[group])):
            pieces = found.get(entry, [])
            if isinstance(pieces, str):
                lines.append(f"{group} {entry}: {pieces}")
                continue
            if entry in pins[group] and pins[group][entry]["sha256"] == pin_of(pieces)["sha256"]:
                continue
            before = old_entries[group].get(entry, [])
            lines.append(f"=== {group} {entry}")
            lines.extend(difflib.unified_diff([before] if isinstance(before, str) else before, pieces, "base", "now", lineterm="", n=2))
            lines.append(f'"{group}": ' + json.dumps({entry: pin_of(pieces)} if pieces else {entry: "remove this entry"}, ensure_ascii=False))
    for name in sorted(set(counts) | set(pins["callees"])):
        if counts.get(name, {}) != pins["callees"].get(name, {}):
            lines.append(f"=== callees {name}: reviewed {pins['callees'].get(name, {})}")
            lines.append('"callees": ' + json.dumps({name: dict(sorted(counts.get(name, {}).items()))}))
    return lines


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Print what differs from the reviewed text. Nothing is written.")
    parser.add_argument("--repin", action="store_true", required=True, help="print the text diff and the new pin entries")
    parser.add_argument("--base", default="fork/master", help="the git ref the diff is taken against")
    parser.add_argument("--full", action="store_true", help="print the whole new pin file instead of the diff")
    options = parser.parse_args(argv)
    from tools.repo_hygiene.test_playback_clip_length_gate import _load_play_sources
    sources = _load_play_sources()
    reconfigure = getattr(sys.stdout, "reconfigure", None)
    if reconfigure:
        reconfigure(encoding="utf-8")
    if options.full:
        print(json.dumps(build(sources), indent=1, ensure_ascii=False))
        return 0
    lines = repin_report(sources, _git_sources(options.base, sources))
    print("\n".join(lines) if lines else "Nothing differs from the reviewed text.")
    return 1 if lines else 0


if __name__ == "__main__":
    raise SystemExit(main())
