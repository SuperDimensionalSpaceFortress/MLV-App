"""PLAYBACK-BACKEND-SETTING-UI-1 r11 (Grok G4 on ac39795e): the backend-mutex wedge census.

A startup CUDA probe that timed out may hold g_llrawproc_gpu_recon_backend_mutex for good (a driver stuck in create).
PlaybackBackend then marks the session wedged (llrpGpuPlaybackReconSetWedged). r10 guarded SOME acquisitions of that mutex
with llrpGpuPlaybackReconWedged(); the playback session summary's two counts (read on the window's thread at every Stop) were
not, so the first Play then Stop of a wedged CPU session still froze the window.

This census lists EVERY blocking acquisition ``pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex)`` in llrawproc.c and
fails unless the function that holds it leaves on a wedged session first (a top-level ``if(llrpGpuPlaybackReconWedged())``
that returns, before the lock), or the function is on TEST_SEAM_ALLOWLIST below with the reason no app thread reaches it.
A new lock site fails here instead of turning up a round later as a review finding. The bounded trylock loops are checked
too: each one ends on a deadline.

r13 (adversary pass 22 A2 on 864085d3): a wedge check BEFORE a blocking lock is not enough. A caller that passed it just
before the probe got stuck waited in pthread_mutex_lock for good, because setting the wedge cannot wake that call. So outside
the test seams there is no blocking acquisition at all: every app site takes the mutex through
llrawproc_gpu_recon_lock_unless_wedged (timed slices that read the wedge between them) and refuses when it answers 0.
"""

import functools
import re
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
LLRAWPROC_C = REPO_ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c"

LOCK = "pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex)"
TRYLOCK_LOOP = "while(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) != 0)"
# r11 (adversary A6 on 115f56f4): whitespace inside a call or a condition never hides a site from the census.
# r11 (adversary A9 on 73f48105): a parenthesized callee, (pthread_mutex_lock)(&...), is a call too.
# r15 (adversary pass 27 A9 on aa73021f): any number of parentheses around the callee, ((pthread_mutex_lock))(&...), too.
CALLEE_CLOSE = r"\s*(?:\)\s*)*"
LOCK_RE = re.compile(r"\bpthread_mutex_lock" + CALLEE_CLOSE + r"\(\s*&\s*g_llrawproc_gpu_recon_backend_mutex\s*\)")
TRYLOCK_LOOP_RE = re.compile(r"\bwhile\s*\(\s*\(*\s*pthread_mutex_trylock" + CALLEE_CLOSE +
                             r"\(\s*&\s*g_llrawproc_gpu_recon_backend_mutex\s*\)\s*!=\s*0\s*\)")
WEDGE_GUARD = re.compile(r"^    if\s*\(\s*llrpGpuPlaybackReconWedged\s*\(\s*\)\s*\)", re.MULTILINE)
# r13 (pass 22 A2): the one app route to the mutex, and the refusing call shape every app site uses
HELPER = "llrawproc_gpu_recon_lock_unless_wedged"
HELPER_CALL_RE = re.compile(r"\b" + HELPER + CALLEE_CLOSE + r"\(\s*\)")   # r15 A9: a parenthesized call is a site
HELPER_REFUSING_CALL_RE = re.compile(r"\bif\s*\(\s*!\s*" + HELPER + r"\s*\(\s*\)\s*\)")
HELPER_WEDGE_EXIT_RE = re.compile(r"\bif\s*\(\s*llrpGpuPlaybackReconWedged\s*\(\s*\)\s*\)\s*return\s+0\s*;")

# Functions that take the mutex blocking with no wedge check. Each is a test seam: only tests call it, never the app (the
# test below proves no file under platform/ or src/ other than its own definition names it).
TEST_SEAM_ALLOWLIST = {
    "llrpInstallFakeGpuPlaybackReconBackendForTesting": "test seam: installs or removes the in-process fake backend",
    "llrpFakeGpuBackendFailCreateForTesting": "test seam: the fake backend's create-failure branch",
    "llrpHoldGpuReconBackendMutexForTesting": "test seam: holds the mutex as a stuck backend call would",
    "llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting": "test seam: swaps one fake-backend function pointer",
    "llrpSetFakeGpuBackendIsoPatternSymbolForTesting": "test seam: swaps one fake-backend function pointer",
    "llrpSetFakeGpuBackendAmazeFrameSymbolForTesting": "test seam: swaps one fake-backend function pointer",
}

# The sites Grok G4 named (and r10's own), which must stay guarded, not move to the allowlist.
MUST_BE_GUARDED = (
    "llrpGpuPlaybackReconGetBackendInfo",
    "llrawproc_gpu_export_amaze_symbol_present",
    "llrawproc_gpu_recon_backend_available_guarded",
    "llrawproc_gpu_recon_run_backend",
    "llrpGpuPlaybackReconResetGlTextureResources",
    "llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture",
    "llrpGpuPlaybackReconReleaseRetainedDeviceBayer16",
    "llrpGpuPlaybackReconRetainedOutstandingCount",
    "llrpGpuPlaybackReconClipDimsChangeRefusals",
    "llrpGpuPlaybackReconReducedIsoNotchAvailable",
)


def blank_comments(source: str) -> str:
    """The source with every C comment replaced by spaces (newlines kept), so offsets and line numbers stay the same.
    String and character literals are skipped whole, so a // inside one is not a comment."""
    out = list(source)
    i, n = 0, len(source)
    while i < n:
        c = source[i]
        if c in "\"'":
            j = i + 1
            while j < n and source[j] != c:
                j += 2 if source[j] == "\\" else 1
            i = j + 1
        elif source.startswith("/*", i):
            end = source.find("*/", i + 2)
            end = n if end < 0 else end + 2
            for k in range(i, end):
                if out[k] != "\n":
                    out[k] = " "
            i = end
        elif source.startswith("//", i):
            end = source.find("\n", i)
            end = n if end < 0 else end
            for k in range(i, end):
                out[k] = " "
            i = end
        else:
            i += 1
    return "".join(out)


def blank_if0(code: str) -> str:
    """r11 (adversary A9 on 73f48105): code under `#if 0` never runs, so a guard there is no guard. Blanks each `#if 0`
    region up to its matching #else/#elif/#endif (nesting counted), newlines kept."""
    out = list(code)
    lines = code.split("\n")
    offset = 0
    depth = 0          # > 0 while inside an #if 0 region
    for line in lines:
        stripped = line.strip()
        directive = re.match(r"#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", stripped)
        if depth == 0:
            if directive and directive.group(1) == "if" and directive.group(2).strip() == "0":
                depth = 1
        else:
            if directive and directive.group(1) in ("if", "ifdef", "ifndef"):
                depth += 1
            elif directive and directive.group(1) == "endif":
                depth -= 1
            elif directive and directive.group(1) in ("else", "elif") and depth == 1:
                depth = 0
            if depth > 0 or (directive and directive.group(1) == "endif" and depth == 0):
                for k in range(offset, offset + len(line)):
                    out[k] = " "
        offset += len(line) + 1
    return "".join(out)


def guard_is_a_statement_of_its_own(before: str, guard_start: int) -> bool:
    """The guard is not the body of a brace-less if/else/while/for above it: the code before it ends a statement or a
    block (';', '{' or '}'), or opens the function."""
    head = before[:guard_start].rstrip()
    return head == "" or head[-1] in ";{}"


def enclosing_function(source: str, at: int):
    """(name, body_start, body_end) of the column-0 function body holding offset at, or None."""
    open_at = source.rfind("\n{\n", 0, at)
    if open_at < 0:
        return None
    close_at = source.find("\n}\n", open_at + 2)
    if close_at < 0 or close_at < at:
        return None
    # the signature's first line: the nearest line above the "{" that starts in column 0
    line_end = open_at
    while True:
        line_start = source.rfind("\n", 0, line_end) + 1
        line = source[line_start:line_end]
        if line and not line[0].isspace():
            break
        if line_start == 0:
            return None
        line_end = line_start - 1
    match = re.search(r"(\w+)\s*\(", line)
    if not match:
        return None
    return match.group(1), open_at + 1, close_at + 1


def guard_leaves(body: str, guard_end: int) -> bool:
    """True when the statement the guard controls always returns: one `return ...;`, or a braced block whose LAST
    statement is an unconditional `return ...;` (r11 adversary A6: a block holding only `if(flag) return 0;` may fall
    through to the lock, so it is no guard)."""
    rest = body[guard_end:].lstrip()
    if rest.startswith("{"):
        depth = 0
        for i, c in enumerate(rest):
            depth += c == "{"
            depth -= c == "}"
            if depth == 0:
                inner = rest[1:i]
                if "{" in inner:
                    # the last statement must sit at the block's own level: take what follows the last nested block
                    inner = inner[inner.rfind("}") + 1:]
                statements = [s.strip() for s in inner.split(";") if s.strip()]
                return bool(statements) and re.match(r"return\b", statements[-1]) is not None
        return False
    statement = rest.split(";", 1)[0]
    return re.match(r"return\b", statement) is not None


def census(source: str):
    """One row per blocking lock: (line, function, verdict), verdict 'allowlisted' or 'UNGUARDED'. r13 (pass 22 A2): a
    wedge guard before the lock no longer makes a site 'guarded' (the waiter it let through still waits for good); outside
    the test seams every blocking lock is UNGUARDED, and the app takes the mutex through HELPER instead."""
    code = blank_if0(blank_comments(source))
    rows = []
    for m in LOCK_RE.finditer(code):
        line = code.count("\n", 0, m.start()) + 1
        found = enclosing_function(code, m.start())
        if found is None:
            rows.append((line, "<no column-0 function>", "UNGUARDED"))
            continue
        name = found[0]
        rows.append((line, name, "allowlisted" if name in TEST_SEAM_ALLOWLIST else "UNGUARDED"))
    return rows


def helper_body(source: str) -> str:
    """The helper's body with comments and #if 0 regions blanked, or '' when it is missing."""
    code = blank_if0(blank_comments(source))
    at = code.find("static int " + HELPER + "(void)\n{")
    if at < 0:
        return ""
    return code[at: code.index("\n}\n", at)]


def helper_leaves_on_the_wedge(source: str) -> bool:
    """The helper's loop reads the wedge between slices and gives up with 0: a statement of its own that returns."""
    body = helper_body(source)
    return any(guard_is_a_statement_of_its_own(body, m.start()) for m in HELPER_WEDGE_EXIT_RE.finditer(body))


def helper_sites(source: str):
    """(function, refuses) for every call of the helper outside its own body: refuses is True when the call is the
    condition of an `if(!helper())` whose statement returns, so no caller goes on without the mutex."""
    code = blank_if0(blank_comments(source))
    rows = []
    for m in HELPER_CALL_RE.finditer(code):
        found = enclosing_function(code, m.start())
        name = found[0] if found else "<no column-0 function>"
        if name == HELPER:
            continue
        refusing = None
        for r in HELPER_REFUSING_CALL_RE.finditer(code, max(0, m.start() - 40), m.end() + 2):
            if r.start() <= m.start() < r.end():
                refusing = r
        rows.append((name, refusing is not None and guard_leaves(code, refusing.end())))
    return rows


def unbounded_trylock_loops(source: str):
    """Lines of trylock loops whose body has no deadline exit."""
    code = blank_comments(source)
    bad = []
    for m in TRYLOCK_LOOP_RE.finditer(code):
        body = code[m.end(): code.find("}", m.end()) + 1]
        if "GetTickCount64() >= deadline" not in body or "return" not in body:
            bad.append(code.count("\n", 0, m.start()) + 1)
    return bad


def unguarded(rows):
    return [f"llrawproc.c:{line} {name}" for line, name, verdict in rows if verdict == "UNGUARDED"]


# r15 (Grok G10 on 457da1a1): the split-timing rendezvous (tests/pipeline/test_dualiso_gpu_split_timing.cpp) accepts a
# run seen in DelayExecution (KWAIT_REASON 4), which any Sleep produces. That proves "the run is in the backend-lock wait,
# its timer started" only while nothing between the arrival count and the helper can pause: the one statement there is
# the wait timer's start (mlv_stage_timing_now reads QPC and never blocks).
ARRIVAL_COUNT = "InterlockedIncrement(&g_llrawproc_gpu_recon_lock_arrivals);"
ARRIVAL_TO_LOCK_STATEMENTS = ["const double split_lock_start_s = mlv_stage_timing_now()"]
PAUSE_RE = re.compile(r"\b(Sleep\w*|SwitchToThread|sched_yield|usleep|nanosleep|WaitFor\w+|pthread_\w+)" + CALLEE_CLOSE + r"\(")
# r15 (adversary pass 27 A8 on aa73021f): the timer read is pinned by what it MAY call, not by a list of pauses, so a
# parenthesized (Sleep)(70) or any other new call inside it reads RED.
CALLEE_RE = re.compile(r"\b([A-Za-z_]\w*)" + CALLEE_CLOSE + r"\(")
TIMER_ALLOWED_CALLS = {"QueryPerformanceFrequency", "QueryPerformanceCounter", "omp_get_wtime", "clock_gettime",
                       "if", "return", "defined", "sizeof"}


def timer_calls_outside_the_allowlist(body: str):
    """Every callee in mlv_stage_timing_now's body (comments and #if 0 blanked) that is not on TIMER_ALLOWED_CALLS."""
    return sorted({m.group(1) for m in CALLEE_RE.finditer(blank_if0(blank_comments(body)))} - TIMER_ALLOWED_CALLS)


def arrival_to_lock_statements(source: str):
    """The statements between the arrival count and the refusing helper call that follows it (comments and #if 0
    blanked, whitespace collapsed), or None when the arrival count is not exactly one statement in the file or no
    refusing helper call follows it in the same function."""
    code = blank_if0(blank_comments(source))
    if code.count(ARRIVAL_COUNT) != 1:
        return None
    start = code.index(ARRIVAL_COUNT) + len(ARRIVAL_COUNT)
    found = enclosing_function(code, start)
    refusing = HELPER_REFUSING_CALL_RE.search(code, start)
    if found is None or refusing is None or refusing.start() > found[2]:
        return None
    region = code[start: refusing.start()]
    return [" ".join(s.split()) for s in region.split(";") if s.strip()]


SPLICE_RE = re.compile(r"\\[ \t\f\v]*\n")
RAW_LITERAL_RE = re.compile(r'(?<!\w)(?:u8|[uUL])?R"[^()\\\s"]*\(')
NOT_CODE_RE = re.compile(r"(?P<comment>//[^\n]*|/\*.*?(?:\*/|\Z))"
                         r'|(?P<literal>(?:u8|[uUL])?R"(?P<mark>[^()\\\s"]*)\(.*?\)(?P=mark)"'
                         r'|(?:u8|[uUL])?"(?:\\.|[^"\\\n])*"' r"|(?:u8|[uUL])?'(?:\\.|[^'\\\n])*')"
                         r"|\d(?:'?[\w.])*|[A-Za-z_]\w*", re.DOTALL)   # numbers and names whole: 1'000 opens no literal
CONDITIONAL_RE = re.compile(r"\s*#\s*(ifdef|ifndef|if|elifdef|elifndef|elif|else|endif)\b(.*)")


def tokens(code: str) -> str:
    """The code with one blank between two tokens, so that the layout does not count."""
    return " ".join(re.findall(r"\w+|[^\w\s]", code))


def hides_from_live_code(text: str, is_cpp: bool = True) -> bool:
    """True for a construct live_code does not model: the trigraphs for a backslash and a #, the digraph for a # where it can
    start a directive (first on its line, or after a comment: the same two signs in a format string are text), a raw literal in
    a file with split lines (a raw literal keeps them) or outside C++ (where it need not be one), a comment sign inside the <>
    of a directive. The callers then trust nothing that live_code blanks (adversary 38c5e8b2:A1)."""
    joined = SPLICE_RE.sub("", text)
    raw = RAW_LITERAL_RE.search(joined) is not None
    return (raw and (not is_cpp or joined != text)
            or re.search(r"\?\?[/=]|(?:^|\*/)[ \t\f\v]*%:|^[ \t\f\v]*#[^\n]*<[^>\n]*/[/*]", joined, re.MULTILINE) is not None)


def joined_lines(text: str):
    """(code, lines): the text with each line that ends in a backslash joined to the next one; lines[k] is the line of text
    where line k of code starts."""
    joined, lines = [], [1]
    for number, line in enumerate(text.split("\n"), 2):
        cut = line.rstrip(" \t\f\v")
        if cut.endswith("\\"):
            joined.append(cut[:-1])
        else:
            joined.append(line + "\n")
            lines.append(number)
    return "".join(joined), lines


INTEGER_LITERAL_RE = re.compile(r"(0[xX][0-9a-fA-F](?:'?[0-9a-fA-F])*|0[bB][01](?:'?[01])*|0(?:'?[0-7])*|[1-9](?:'?[0-9])*)"
                                r"(?:[uU](?:ll|LL|[lLzZ])?|(?:ll|LL|[lLzZ])[uU]?)?")


def literal_truth(condition: str):
    """False or True for a condition that is one integer literal (any base, suffix, digit separator, parentheses), else None."""
    match = INTEGER_LITERAL_RE.fullmatch(condition.strip("() \t\f\v"))
    if match is None:
        return None
    digits = match.group(1).replace("'", "")
    return int(digits, 0 if digits[:2].lower() in ("0x", "0b") else 8 if digits[0] == "0" else 10) != 0


def live_code(text: str):
    """THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1 (adversary c96ab451:A1, A2): (code, lines, conditions). code is the text with
    split lines joined, and comments, the inside of literals, branches behind a zero literal (#if 0, #elif 0L) or after a
    nonzero one, and the conditional directives themselves blank. lines[k] is the line of text where line k of code starts, conditions[k] the
    conditions around it. Every other condition counts as on. hides_from_live_code names what this does not model."""
    def blank(match):
        found = match.group()
        if match.group("comment"):
            return re.sub(r"[^\n]", " ", found)
        if match.group("literal"):
            quote = min(found.index(q) for q in "\"'" if q in found) + 1
            return found[:quote] + re.sub(r"[^\n]", " ", found[quote:-1]) + found[-1]
        return found

    joined, lines = joined_lines(text)
    out, conditions, groups = [], [], []   # a group is one open #if: [its label, may be on, an earlier branch is surely on]
    for line in NOT_CODE_RE.sub(blank, joined).split("\n"):
        directive = CONDITIONAL_RE.match(line)
        if directive:
            word, condition = directive.group(1), tokens(directive.group(2)).strip("( )")
            value = literal_truth(directive.group(2)) if word in ("if", "elif") else None
            defined = re.fullmatch(r"(! )?defined (?:\( (\w+) \)|(\w+))", tokens(directive.group(2)))
            if word == "if" and defined:   # `#if defined( X )` is the same condition as `#ifdef X`
                word, condition = "ifndef" if defined.group(1) else "ifdef", defined.group(2) or defined.group(3)
            if word in ("if", "ifdef", "ifndef"):
                groups.append([f"{word} {condition}", value is not False, value is True])
            elif word == "endif":
                del groups[-1:]
            elif groups:
                label, _, taken = groups[-1]
                groups[-1] = [f"{label} / {word} {condition}".rstrip(), not taken and value is not False, taken or value is True]
        live = not directive and all(on for _, on, _ in groups)
        out.append(line if live else " " * len(line))
        conditions.append(tuple(label for label, _, _ in groups))
    return "\n".join(out), lines, conditions


def matching_close(code: str, open_at: int) -> int:
    """The offset of the bracket that closes the one at open_at (string and character literals skipped), or -1."""
    left = code[open_at]
    right = {"(": ")", "{": "}"}[left]
    depth, i = 0, open_at
    while i < len(code):
        c = code[i]
        if c in "\"'":
            i += 1
            while i < len(code) and code[i] != c:
                i += 2 if code[i] == "\\" else 1
        elif c == left:
            depth += 1
        elif c == right:
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


REFUSED_START_RE = re.compile(r"\bif\s*(\()\s*!\s*startDetached\s*\(\s*\[")
HOOK_AFTER_START_RE = re.compile(r"\s*if\s*\(\s*void\s*\(\s*\*\s*(\w+)\s*\)\s*\(\s*void\s*\)\s*=\s*"
                                 r"g_beforeDetachForTesting\s*\.\s*load\s*\(\s*\)\s*\)\s*\1\s*\(\s*\)\s*;")


# What each caller does when no thread was started, token for token (adversary c96ab451:A4, 38c5e8b2:A4): any jump that skips the
# return makes the caller wait out its whole limit for a thread that does not exist.
REFUSED_START_BLOCKS = {
    "platform/qt/PlaybackBackend.cpp": 'probe.cuda = runProbe ? Probe::Cuda::Unavailable : Probe::Cuda::NotProbed; '
                                       'probe.reason = QStringLiteral( "probe thread not started" ); return probe;',
    "platform/qt/GpuCardIdentity.cpp": "return BoundedDxgiRead();",
}


def helper_starts(code: str):
    """The places that name the helper startDetached: not a member or a class function of that name (QProcess::startDetached)."""
    return [m for m in re.finditer(r"\bstartDetached\b", code)
            if not re.search(r"(?:\.|->|\w\s*::)\s*$", code[max(0, m.start() - 200): m.start()])]


def detach_seam_passed(rel: str, text: str) -> bool:
    """THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1: the file starts its one bounded-wait worker with one startDetached( call, as
    the condition of an `if( !startDetached( ... ) )` whose braces hold exactly the block above, and the next statement, under
    the same conditions as the start, runs the test hook. The hook is what holds the starter in the shared-record row, so without
    it that row proves nothing. Only live code counts, and any other startDetached in it is RED, so a live call without the hook
    beside a dead one with it is RED."""
    code, _, conditions = live_code(text)
    start = REFUSED_START_RE.search(code)
    if hides_from_live_code(text) or start is None or len(helper_starts(code)) != 1:
        return False
    condition_end = matching_close(code, start.start(1))
    call_end = matching_close(code, code.index("(", code.index("startDetached", start.start())))
    if call_end < 0 or code[call_end + 1: condition_end].strip():   # the call is the whole condition
        return False
    brace = re.compile(r"\s*\{").match(code, condition_end + 1) if condition_end >= 0 else None
    block_end = matching_close(code, brace.end() - 1) if brace else -1
    if block_end < 0 or tokens(code[brace.end(): block_end]) != tokens(live_code(REFUSED_START_BLOCKS[rel])[0]):
        return False
    hook = HOOK_AFTER_START_RE.match(code, block_end + 1)
    if hook is None:
        return False
    first, last = code.count("\n", 0, condition_end), code.count("\n", 0, hook.end())
    return set(conditions[first: last + 1]) == {conditions[code.count("\n", 0, start.start())]}


# THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1: a detach after the start. pthread_detach, thrd_detach and std::thread::detach count
# wherever they stand. A plain detach counts where the text shows that the receiver is a std::thread or std::jthread: many Qt
# value classes have a detach() of their own. What the text cannot decide is green. Limits: a template or generic-lambda
# parameter; an expression with no declaration to read; a member of a header that is reached only through another header;
# member declarations of one name that disagree; a header that is not found beside the file; a macro whose definition a use
# reaches only through another header; a bare detach() inside a class derived from std::thread; a name that a macro pastes
# together (de ## tach).
LATE_DETACH_RE = re.compile(r"\b(?:pthread_|thrd_)?detach\b")
CODE_TOKEN_RE = re.compile(r"""\d(?:'?\w)*|"[^"\n]*"|'[^'\n]*'|\w+|->|::|&&|\S""")
THREAD_ALIAS_RE = re.compile(r"\busing\s+(\w+)\s*=\s*(?:::\s*)?std\s*::\s*j?thread\s*;|\btypedef\s+(?:::\s*)?std\s*::\s*j?thread\s+(\w+)\s*;")
BARE_THREAD_RE = re.compile(r"\busing\s+(?:namespace\s+std|std\s*::\s*j?thread)\s*;")
INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"\n]+)"', re.MULTILINE)
DEFINE_RE = re.compile(r"[ \t]*#[ \t]*define[ \t]+(\w+)(?:\(([^)\n]*)\))?")
# words that are no type, and words that may stand before one
NOT_A_TYPE = frozenset("return delete throw case goto else new co_return co_await co_yield sizeof operator using typedef "
                       "namespace auto class struct union enum public private protected".split())
SPECIFIERS = frozenset("static const constexpr mutable volatile thread_local extern inline struct class typename unsigned signed".split())
ELEMENT_OF = frozenset("back front at get value load begin end rbegin data emplace emplace_back".split())


class ThreadNames:
    """What the live code of one file says about its names: "thread" (a std::thread, or a reference or pointer to one),
    "holder" (a container, array or smart pointer of them) or "other"."""

    def __init__(self, code: str, aliases=frozenset()):
        found = list(CODE_TOKEN_RE.finditer(code))
        self.words = [m.group() for m in found]
        self.at = {m.start(): i for i, m in enumerate(found)}
        self.starts = [m.start() for m in found]
        self.aliases = set(aliases) | {a or b for a, b in THREAD_ALIAS_RE.findall(code)}
        if BARE_THREAD_RE.search(code):
            self.aliases |= {"thread", "jthread"}
        self.locals, self.members = {}, {}   # name -> [(token, last token of its scope, kind)], name -> {kinds}
        self.pair, opened = {}, []
        for i, word in enumerate(self.words):
            if word in ("(", "[", "{"):
                opened.append(i)
            elif word in (")", "]", "}") and opened:
                self.pair[i] = opened[-1]
                self.pair[opened.pop()] = i
        self._declared = False   # read at the first name that is asked for: a temporary needs none, and a big file takes time

    def declare(self):
        if not self._declared:
            self._declared = True
            self._declare_all()

    def word(self, i: int) -> str:
        return self.words[i] if 0 <= i < len(self.words) else ""

    def is_name(self, i: int) -> bool:
        return re.fullmatch(r"[A-Za-z_]\w*", self.word(i)) is not None

    def is_thread_type(self, i: int) -> bool:
        return self.is_thread_name(i) and self.word(i + 1) != "::"   # std::thread::id is another type

    def is_thread_name(self, i: int) -> bool:
        if self.word(i) in ("thread", "jthread") and self.word(i - 1) == "::":
            return self.word(i - 2) == "std"
        return self.word(i) in self.aliases and self.word(i - 1) not in ("::", ".", "->")

    def _skip(self, i: int) -> int:
        while self.word(i) in ("*", "&", "&&", "const"):
            i += 1
        return i

    def _end_of_expression(self, i: int) -> int:
        while i < len(self.words) and self.words[i] not in (";", ",", ")", "]", "}"):
            i = self.pair.get(i, i) + 1
        return i

    def _declare_all(self):
        # the written types first: an auto may take its type from a member that the class names further down
        for inferred in (False, True):
            opened = []
            for i, word in enumerate(self.words):
                if word in ("(", "[", "{"):
                    opened.append(i)
                    if inferred and word == "[":
                        self._declare_captures(i, opened)
                elif word in (")", "]", "}"):
                    del opened[-1:]
                elif inferred:
                    if word == "auto":
                        self._declare_auto(i, opened)
                elif self.is_thread_type(i):
                    self._declare_thread(i, opened)
                elif self.is_name(i) and word not in NOT_A_TYPE:
                    self._declare_other(i, opened)

    def _declare_thread(self, i: int, opened):
        k, depth = i - 1, 0
        while k >= 0 and self.words[k] not in (";", "{", "}", "(", ")"):
            depth += {"<": 1, ">": -1}.get(self.words[k], 0)
            k -= 1
        kind, p = "thread", i + 1
        if depth > 0:   # a template argument: the name stands after the outermost >
            kind = "holder"
            while depth > 0 and self.word(p) not in ("", ";", "{", "}"):
                depth += {"<": 1, ">": -1}.get(self.word(p), 0)
                p += 1
        p = self._skip(p)
        while self.is_name(p) and self.word(p + 1) == "::":
            p += 2
        in_brackets = bool(opened) and self.words[opened[-1]] != "{"
        while self.is_name(p):
            self._declare(p, "holder" if self.word(p + 1) == "[" else kind, opened)
            q = p + 1
            if self.word(q) in ("(", "[", "{"):
                q = self.pair.get(q, q) + 1
            if self.word(q) == "=":
                q = self._end_of_expression(q + 1)
            if in_brackets or self.word(q) != ",":
                break
            p = self._skip(q + 1)

    def _declare_other(self, i: int, opened):
        k = i - 1
        while self.word(k) == "::" or self.word(k + 1) == "::" or self.word(k) in SPECIFIERS:
            k -= 1
        if self.word(k) not in ("", ";", "{", "}", "(", ",", "[", ":"):
            return
        p = i + 1
        if self.word(p) == "<":
            depth = 0
            while self.word(p) not in ("", ";", "{", "}"):
                depth += {"<": 1, ">": -1}.get(self.word(p), 0)
                p += 1
                if depth == 0:
                    break
            if any(self.is_thread_type(n) for n in range(i + 1, p)):
                return   # a holder of threads: _declare_thread names it
        if self.word(p) == "&&":
            return
        p = self._skip(p)
        if self.is_name(p) and self.word(p) not in NOT_A_TYPE and self.word(p + 1) in (";", "=", ",", ")", "[", "(", "{", ":"):
            self._declare(p, "other", opened)

    def _declare_auto(self, i: int, opened):
        p = self._skip(i + 1)
        if not self.is_name(p):
            return
        sign = self.word(p + 1)
        if sign in ("=", ":"):
            kind = self.kind_of(self._end_of_expression(p + 2) - 1, p)
            if sign == ":":
                kind = "thread" if kind == "holder" else None
        elif sign in ("(", "{") and p + 1 in self.pair:
            kind = self.kind_of(self.pair[p + 1] - 1, p)
        else:
            return
        self._declare(p, kind or "other", opened)

    def _declare_captures(self, i: int, opened):
        close = self.pair.get(i)
        if close is None or self.word(close + 1) not in ("(", "{"):
            return
        p = i + 1
        while p < close:
            p = self._skip(p)
            if self.is_name(p) and self.word(p + 1) == "=":
                self._declare(p, self.kind_of(self._end_of_expression(p + 2) - 1, p) or "other", opened)
            p = self._end_of_expression(p) + 1

    def _brace(self, i: int) -> str:
        k, head = i - 1, []
        while k >= 0 and self.words[k] not in (";", "{", "}"):
            head.append(self.words[k])
            k -= 1
        if "(" not in head and ("namespace" in head or "extern" in head):
            return "transparent"
        return "class" if {"class", "struct", "union"} & set(head) and not {"(", "="} & set(head) else "block"

    def _declare(self, p: int, kind: str, opened):
        end = len(self.words)
        if opened and self.words[opened[-1]] != "{":   # a parameter, a for or a capture: to the end of the body after it
            k = self.pair.get(opened[-1], end) + 1
            initializers = False
            while k < len(self.words) and self.words[k] not in (";", "}"):
                initializers = initializers or self.words[k] == ":"
                if self.words[k] == "{" and not (initializers and (self.is_name(k - 1) or self.word(k - 1) == ">")):
                    break
                k = max(self.pair.get(k, k), k) + 1   # never backwards: a ) of an outer group has its pair behind it
            end = self.pair.get(k, k) if self.word(k) == "{" else k
        else:
            for brace in reversed([o for o in opened if self.words[o] == "{"]):
                what = self._brace(brace)
                if what == "class":
                    self.members.setdefault(self.words[p], set()).add(kind)
                    return
                if what == "block":
                    end = self.pair.get(brace, end)
                    break
        rows = self.locals.setdefault(self.words[p], [])
        if not (kind == "other" and rows and rows[-1][0] == p):
            rows.append((p, end, kind))

    def include(self, header):
        """The members and the file-scope names of a header that this file includes."""
        header.declare()
        for name, kinds in header.members.items():
            self.members.setdefault(name, set()).update(kinds)
        for name, rows in header.locals.items():
            for _, end, kind in rows:
                if end == len(header.words):
                    self.members.setdefault(name, set()).add(kind)

    def lookup(self, name: str, use: int, through_member: bool = False):
        self.declare()
        if not through_member:
            seen = [(p, kind) for p, end, kind in self.locals.get(name, ()) if p <= use <= end]
            if seen:
                return max(seen, key=lambda row: row[0])[1]
        kinds = self.members.get(name, set())
        return next(iter(kinds)) if len(kinds) == 1 else None

    def kind_of(self, j: int, use: int):
        """The kind of the expression that ends at token j, or None where the text does not say."""
        word = self.word(j)
        if word in (")", "]", "}"):
            opener = self.pair.get(j)
            if opener is None:
                return None
            before = opener - 1
            if word == "]":   # an element of a container or an array, also of new std::thread[ n ]
                return "thread" if self.kind_of(before, use) in ("holder", "thread") else None
            if self.word(before) == ">":   # make_unique<std::thread>( ... ), static_cast<std::thread &&>( ... )
                depth, k = 0, before
                while k >= 0:
                    depth += {">": 1, "<": -1}.get(self.words[k], 0)
                    if depth == 0:
                        break
                    k -= 1
                return "thread" if any(self.is_thread_type(n) for n in range(k, before)) else None
            if self.is_name(before) and self.word(before) not in NOT_A_TYPE | {"if", "while", "for", "switch"}:
                name = self.word(before)
                if self.is_thread_type(before):
                    return "thread"
                if word == "}":
                    return None
                if name in ("move", "forward"):
                    return self.kind_of(j - 1, use)
                if name in ELEMENT_OF and self.word(before - 1) in (".", "->"):
                    return "thread" if self.kind_of(before - 2, use) == "holder" else None
                return self.lookup(name, use, self.word(before - 1) in (".", "->"))   # a function that returns a thread
            if word != ")":
                return None
            kind = self.kind_of(j - 1, use)
            if kind == "holder" and self.word(opener + 1) == "*":
                return "thread"
            return kind
        if not self.is_name(j):
            return None
        if self.is_thread_type(j):
            return "thread"   # new std::thread
        member = self.word(j - 1) in (".", "->", "::")
        if member and word in ("first", "second") and self.kind_of(j - 2, use) in ("thread", "holder"):
            return "thread"   # a pair that holds a thread, also the entry of a map of threads
        return self.lookup(word, use, member)

    def is_late_detach(self, i: int) -> bool:
        if self.word(i) != "detach":
            return True   # pthread_detach, thrd_detach
        sign = self.word(i - 1)
        if sign == "::":
            return self.is_thread_name(i - 2)
        if sign not in (".", "->"):
            return False
        kind = self.kind_of(i - 2, i)
        return kind == "thread" or (kind == "holder" and sign == "->")

    def arguments(self, opener: int):
        """The last token of each argument of the call that opens at token opener."""
        close, k, last = self.pair.get(opener, opener), opener + 1, []
        while k < close:
            k = self._end_of_expression(k)
            last.append(k - 1)
            k += 1
        return last


def defined_macro(code: str, at: int):
    """(name, parameters) of the #define whose line holds offset at, or None."""
    match = DEFINE_RE.match(code, code.rfind("\n", 0, at) + 1)
    if match is None:
        return None
    return match.group(1), [p.strip() for p in (match.group(2) or "").split(",")]


def macro_uses_on_threads(names, macro, receiver: str):
    """The tokens of the file at which the macro is used with a std::thread as the receiver of its detach."""
    name, parameters = macro
    uses = []
    for u, word in enumerate(names.words):
        if word != name or names.word(u - 1) == "define":
            continue
        if receiver in parameters:
            given = names.arguments(u + 1) if names.word(u + 1) == "(" else []
            index = parameters.index(receiver)
            kind = names.kind_of(given[index], u) if index < len(given) else None
        else:
            kind = names.lookup(receiver, u)
        if kind in ("thread", "holder"):
            uses.append(u)
    return uses


@functools.lru_cache(maxsize=None)
def header_code(text: str) -> str:
    """live_code of a header, kept: many files include the same one, and MainWindow.cpp's are read once for each of its mutants."""
    return live_code(text)[0]


def late_detaches_in_live_code(code: str, text: str, folder):
    """The offsets in code at which a std::thread is detached after its start."""
    headers = []
    if folder is not None:
        for name in INCLUDE_RE.findall(text.replace("\r\n", "\n")):
            path = folder / name
            if path.is_file():
                headers.append(header_code(path.read_text(encoding="utf-8", errors="replace")))
    aliases = frozenset(a or b for header in headers for a, b in THREAD_ALIAS_RE.findall(header))
    names = ThreadNames(code, aliases)
    for header in headers:
        names.include(ThreadNames(header, aliases))
    found = []
    for m in LATE_DETACH_RE.finditer(code):
        i = names.at.get(m.start())
        if i is None:
            continue
        if names.is_late_detach(i):
            found.append(m.start())
        else:
            macro = defined_macro(code, m.start())
            if macro and names.word(i - 1) in (".", "->") and macro_uses_on_threads(names, macro, names.word(i - 2)):
                found.append(m.start())
    for header in headers:   # a macro of an included header, used here on a thread: reported where it is used
        for m in re.finditer(r"(\w+)\s*(?:\.|->)\s*detach\b", header):
            macro = defined_macro(header, m.start())
            if macro:
                found += [names.starts[u] for u in macro_uses_on_threads(names, macro, m.group(1))]
    return sorted(set(found))
# Every other file is read, whatever its name is: C also includes .inc files (38c5e8b2:A3).
LATE_DETACH_NO_SOURCE = (".md", ".htm", ".html", ".blend", ".gif", ".icns", ".ico", ".png", ".ttf", ".xz", ".zip")
# Each row covers one thread (adversary c96ab451:A3, 38c5e8b2:A2): the conditions around the statement, how it starts, how it
# ends, the reason. Tokens count, the layout does not.
LATE_DETACH_EXCEPTIONS = {
    "platform/qt/main.cpp": [(
        ("ifdef Q_OS_UNIX",),
        "std::thread( [parent]() { for( ;; ) { if( static_cast<qint64>( ::getppid() ) != parent ) { ::kill( 0, SIGKILL ); "
        "::_exit( 130 ); } std::this_thread::sleep_for( std::chrono::milliseconds( 250 ) ); } } ).detach", ".detach",
        "Unix only (the winpthreads record is a Windows matter), and the thread's function never returns")],
    "platform/qt/MainWindow.cpp": [(
        (), "std::thread([this, workDeadline = automatedLookWorkDeadline(), mlvObj, thumbCopy, processedThumbCopy, statsCopy,",
        "QMetaObject::invokeMethod( this, [this, landAsyncResult]() { m_lookAssistPump.runOrHold( landAsyncResult ); }, "
        "Qt::QueuedConnection ); }).detach",
        "the Look Assist worker, own card LOOK-ASSIST-WORKER-DETACHED-START-1")],
}


def statement_start(code: str, at: int) -> int:
    """The offset where the statement that holds offset at starts (code comes from live_code, so no literal holds a bracket)."""
    depth, i = 0, at
    while i > 0:
        c = code[i - 1]
        if depth == 0 and (c in ";([{" or (c == "}" and not re.match(r"\s*(?:\.|->)", code[i: i + 200]))):
            break
        depth += (c in ")]}") - (c in "([{")
        i -= 1
    return i


def late_detach_sites(text: str, is_cpp: bool = True, folder=None):
    """[(line, conditions, tokens of the statement up to the name)] for each detach of a started thread. winpthreads recycles the
    record of a thread that is detached after its function has ended, while the thread is still leaving: the next thread then
    shares it. folder is where the quoted includes of the text are read. In a file that hides_from_live_code nothing is blanked
    and no receiver is judged: a name in a comment counts too."""
    text = text.replace("\r\n", "\n")
    if "detach" not in SPLICE_RE.sub("", text.replace("??/", "\\")):   # before any blanking: that makes a scan of the tree slow
        return []
    if hides_from_live_code(text, is_cpp):
        code, lines = joined_lines(text.replace("??/", "\\"))
        return [(lines[code.count("\n", 0, m.start())], ("a construct that can hide code",), m.group())
                for m in LATE_DETACH_RE.finditer(code)]
    code, lines, conditions = live_code(text)
    sites = []
    for at in late_detaches_in_live_code(code, text, folder):
        k = code.count("\n", 0, at)
        m = LATE_DETACH_RE.search(code, at)
        end = m.end() if m and m.start() == at else code.find("\n", at)   # a macro of a header, at its use
        sites.append((lines[k], conditions[k], tokens(code[statement_start(code, at): end])))
    return sites


def late_detach_faults(rel: str, text: str):
    """Each late detach in the file that no exception covers, and each exception that covers none. A row covers one site."""
    rows, faults = list(LATE_DETACH_EXCEPTIONS.get(rel, ())), []
    for line, conditions, statement in late_detach_sites(text, rel.endswith((".cc", ".cpp")), (REPO_ROOT / rel).parent):
        row = next((r for r in rows if r[0] == conditions and statement.startswith(tokens(r[1])) and statement.endswith(tokens(r[2]))), None)
        if row:
            rows.remove(row)
        else:
            faults.append(f"{rel}:{line} {statement[:120]} {' '.join(conditions)}".rstrip())
    return faults + [f"{rel}: stale exception, {row[-1]}" for row in rows]


def loader_steps_missing_a_wedge_read(llrawproc: str):
    """r16 (adversary pass 27 A2 on aa73021f): in the recon loader, each DLL load and the backend create is preceded, on its
    own line, by a wedge read: the metadata read before the load can outlast the probe's deadline, after which the GUI has
    wedged the session. Returns the steps without one."""
    code = blank_if0(blank_comments(llrawproc))
    at = code.index("static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, const char * backend_name_override)\n{")
    body = code[at: code.index("\n}\n", at)]
    missing = []
    for step in ("g->dll = LoadLibraryExW(", "g->dll = LoadLibraryA(", "g->backend = g->create(backend_name);"):
        where = body.find(step)
        if where < 0:
            missing.append(step + " (gone)")
            continue
        line_start = body.rfind("\n", 0, where) + 1
        prev_start = body.rfind("\n", 0, line_start - 1) + 1
        if "llrpGpuPlaybackReconWedged()" not in body[prev_start: where]:
            missing.append(step)
    return missing


def loader_late_returns_missing_a_wedge_read(llrawproc: str):
    """PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 6a14e44d:A3): the loader read the wedge (and the probe thread's deadline)
    before the DLL load and before the create, but a load or a create that RETURNED after the deadline went on: the load to
    module-path and export resolution and the pending-word callbacks, the create to the backend's ABI call. Each late return is
    followed by a wedge read before the next DLL call: right after the load's failure branch (before GetModuleFileNameA), on the
    line of each create (the DLL's and the test seam's) after the create, and in the pending-word callback's condition. Returns
    what is missing."""
    code = blank_if0(blank_comments(llrawproc))
    at = code.index("static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, const char * backend_name_override)\n{")
    body = code[at: code.index("\n}\n", at)]
    missing = []
    resolve = body.find("if(!GetModuleFileNameA(g->dll")
    if resolve < 0:
        missing.append("GetModuleFileNameA (gone)")
    else:
        prev = [line for line in body[:resolve].split("\n")[:-1] if line.strip()][-1:]
        if not prev or "llrpGpuPlaybackReconWedged()" not in prev[0]:
            missing.append("no wedge read between the load's return and the export resolution")
    for create in ("g->backend = g->create(backend_name);",
                   "g->backend = (igpu_recon_backend *)g_llrawproc_gpu_create_for_testing(backend_name);"):
        where = body.find(create)
        if where < 0:
            missing.append(create + " (gone)")
            continue
        rest = body[where + len(create): body.find("\n", where)]
        # r23 (adversary 25cc9c1e:A1): the read is unconditional. It used to be `if(g->backend && wedged)`, so a create that
        # returned NULL after the deadline went on to create_failed, whose release drained and unloaded the DLL.
        if not re.match(r"\s*if\(llrpGpuPlaybackReconWedged\(\)\)\s*\{[^{}]*\breturn 0;", rest):
            missing.append("no wedge read after: " + create)
    pending = body.find("resolved.typed(IGPU_CUDA_ERROR_CHANNEL_RENDER)")
    cond = body.rfind("if(resolved.typed && g->drain_cuda_errors", 0, pending) if pending >= 0 else -1
    if pending < 0 or cond < 0:
        missing.append("the pending-word callback (gone)")
    elif "!llrpGpuPlaybackReconWedged()" not in body[cond: body.find("\n", cond)]:
        missing.append("no wedge read before the pending-word callback")
    return missing


LOADER_TEARDOWN_RE = re.compile(r"\bllrawproc_gpu_export_backend_(?:release|create_failed|mark_unavailable)\s*\(|\bFreeLibrary\s*\(|->\s*destroy\s*\(")


def loader_wedged_branches_that_tear_down(llrawproc: str):
    """PLAYBACK-BACKEND-SETTING-UI-1 r23 (adversary 25cc9c1e:A1): every wedged branch of the recon loader abandons what it
    loaded (llrawproc_gpu_export_backend_abandon: no destroy, no error drain, no FreeLibrary) instead of releasing it. A late
    load used to be released (FreeLibrary runs the DLL's process detach) and a late NULL create went to create_failed (error
    drain and FreeLibrary). Returns each wedged branch that tears down, plus a count problem when fewer than the six abandons
    (seam create, late load, exports resolved late, before create, late create, late ABI call) remain.
    PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r8 (adversary 301908d5:A1): an export lookup refused past the deadline sets
    lookup_refused (only a deadline read sets it), and its branch is a wedged branch too: seven abandons."""
    code = blank_if0(blank_comments(llrawproc))
    at = code.index("static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, const char * backend_name_override)\n{")
    body = code[at: code.index("\n}\n", at)]
    problems = []
    abandons = 0
    for m in re.finditer(r"if\(\s*(?:llrpGpuPlaybackReconWedged\(\)|lookup_refused)\s*\)\s*\{([^{}]*)\}", body):
        block = m.group(1)
        if LOADER_TEARDOWN_RE.search(block):
            problems.append("wedged branch tears down: " + " ".join(block.split()))
        if re.search(r"\bllrawproc_gpu_export_backend_abandon\(g\);", block):
            abandons += 1
    if abandons < 7:
        problems.append(f"{abandons} wedged abandons in the loader, 7 expected")
    helper = re.search(r"static void llrawproc_gpu_export_backend_abandon\(llrawprocGpuExportBackend_t \* g\)\s*\{([^{}]*)\}", code)
    if not helper:
        problems.append("the abandon helper (gone)")
    elif LOADER_TEARDOWN_RE.search(helper.group(1)) or not re.search(r"\bg->unavailable = 1;", helper.group(1)):
        problems.append("the abandon helper tears down or marks nothing unavailable")
    return problems


def amaze_entries_missing_a_wedge_read(debayer: str):
    """r16 (adversary pass 27 A3 on aa73021f): the AMaZE live runtime's ensure() refuses a loaded runtime once the session
    is wedged (it returned the cached result before its wedge read), and each entry that never calls ensure() reads the
    wedge right after its suppression check. Returns what is missing."""
    code = blank_if0(blank_comments(debayer))
    missing = []
    at = code.index("bool ensure(QString *outReason = nullptr)")
    ensure = code[at: code.index("attempted = true;", at)]
    wedged = ensure.find("if ( attempted && llrpGpuPlaybackReconWedged() )")
    cached = ensure.find("if ( attempted )\n")
    if wedged < 0 or cached < 0 or wedged > cached:
        missing.append("ensure: the attempted branch answers before the wedge read")
    suppressed = 'if ( llrpGpuCudaSuppressed() ) return fail("cuda_suppressed");'
    starts = [m.start() for m in re.finditer(re.escape(suppressed), code)]
    if len(starts) < 4:
        missing.append(f"no-ensure entries: {len(starts)} found, 4 expected")
    for s in starts:
        nxt = code[s + len(suppressed): code.find("\n", code.find("\n", s) + 1)]
        if 'if ( llrpGpuPlaybackReconWedged() ) return fail("cuda_probe_timed_out");' not in nxt:
            missing.append("no-ensure entry at offset %d" % s)
    return missing


def bounded_wait_is_steady_polled(text: str) -> bool:
    """r16 (adversary pass 28 A1 on 62bcf2f0): the file's bounded wait on its worker is the one steady poll, and nothing in it
    is a timed condition wait (wait_until / wait_for), whose steady deadline MinGW libstdc++ hands to the wall clock."""
    code = blank_if0(blank_comments(text))
    if re.search(r"\.\s*wait_(?:until|for)\s*\(", code) or re.search(r"\bcondition_variable\b", code):
        return False
    return len(re.findall(r"\bsteady_poll\s*::\s*waitSteadyPolled\s*\(", code)) == 1


LOCK_TAKE_RE = re.compile(r"\b(?:lock_guard|unique_lock|scoped_lock)\s*<[^>]*>\s*(?:\w+\s*)?[({]([^)}]*)[)}]"
                          r"|(?<!if\( answered \) )(?<!if \(answered\) )\b\w+\s*\.\s*lock\s*\(\s*\)")


def bounded_wait_misses_its_deadline_on_a_held_publication_mutex(text: str):
    """r17 (adversary f117acbd:A1): the poll's peek took the worker's publication mutex, so a worker paused while holding it
    (at 9999 ms of a 10000 ms probe) kept the window's thread past the deadline, and the no-answer path then locked it again
    before it returned. The peek reads an atomic finished flag with no lock, and no lock is taken (a deferred unique_lock is
    not a take) between the poll and the `!answered` exit. Returns the reasons it misses; [] when it holds."""
    code = blank_if0(blank_comments(text))
    at = code.find("steady_poll::waitSteadyPolled(")
    if at < 0:
        return ["no steady poll"]
    end = code.find("deadline", at)
    peek = code[at:end]
    reasons = []
    if LOCK_TAKE_RE.search(peek):
        reasons.append("the peek takes a lock")
    if not re.search(r"\bfinished\s*\.\s*load\s*\(\s*std::memory_order_acquire\s*\)", peek):
        reasons.append("the peek reads no atomic finished flag")
    exit_at = re.search(r"\bif\s*\(\s*!\s*answered\b", code[end:])
    if not exit_at:
        reasons.append("no !answered exit")
    else:
        for m in LOCK_TAKE_RE.finditer(code[end: end + exit_at.start()]):
            if "defer_lock" not in (m.group(1) or ""):
                reasons.append("a lock before the !answered exit")
    if not re.search(r"\bstd::atomic\s*<\s*bool\s*>\s*finished\b", code):
        reasons.append("finished is not std::atomic<bool>")
    # the worker publishes finished after it lets the mutex go: the store follows the closing brace of its lock scope
    store = re.search(r"\}\s*(?:run|read)\s*->\s*finished\s*\.\s*store\s*\(\s*true\s*,\s*std::memory_order_release\s*\)", code)
    if not store:
        reasons.append("finished is not stored (release) after the worker's lock scope")
    return reasons


# r18 (adversary 383db220:A6): each blocking stage a bounded worker starts, and the file it is in
BOUNDED_WORKER_STAGES = (
    ("platform/qt/PlaybackBackend.cpp", "const int installed = installedCheck ? installedCheck() : llrpGpuPlaybackReconBackendInstalled();"),
    ("platform/qt/PlaybackBackend.cpp", "usable = llrpGpuPlaybackReconProbeBackend("),
    # r20 (adversary a3ad0e1d:A7): the read's answer is a core::CardRead (the cards and their completion)
    ("platform/qt/GpuCardIdentity.cpp", "core::CardRead cards = enumerateNvidiaCards(deadline);"),
    ("platform/qt/GpuCardIdentity.cpp", "HMODULE dll = LoadLibraryExW(L\"dxgi.dll\""),
    # r19 (adversary 6a14e44d:A3): the export resolution after a load that may have returned late
    ("platform/qt/GpuCardIdentity.cpp", "const CreateFactoryFn createFactory ="),
    ("platform/qt/GpuCardIdentity.cpp", "if (FAILED(createFactory(kIidDxgiFactory1"),
    ("platform/qt/GpuCardIdentity.cpp", "const HRESULT found = factory->EnumAdapters1(i, &adapter);"),
    # r18 (adversary a3ad0e1d:A1): the adapter's own driver reads
    ("platform/qt/GpuCardIdentity.cpp", "bool readable = SUCCEEDED(adapter->GetDesc1(&desc));"),
    ("platform/qt/GpuCardIdentity.cpp", "readable = SUCCEEDED(adapter->CheckInterfaceSupport(kIidDxgiDevice, &version));"),
)
DEADLINE_READ_RE = re.compile(r"^\s*if\s*\(\s*(?:std::chrono::steady_clock::now\(\)\s*>=\s*deadline|pastDeadline\(deadline\))\s*\)"
                              r"\s*(?:return\b[^;]*;|break;|\{[^{}]*\b(?:return|break)\b[^{}]*\})")
# r18 (adversary a3ad0e1d:A1): the probe worker hands the loader its deadline right before the probe (the loader's wedge reads
# before LoadLibrary and create then refuse on that thread once it has come)
PROBE_DEADLINE_HANDOFF = "llrpGpuPlaybackReconSetProbeDeadlineForThisThread("
LOADER_WEDGED_READS_PROBE_DEADLINE = ("g_llrawproc_gpu_recon_probe_deadline_qpc != 0 && QueryPerformanceCounter(&now) && "
                                      "now.QuadPart >= g_llrawproc_gpu_recon_probe_deadline_qpc")


def preset_on_observes_after_its_environment(text: str):
    """r13 (pass 24 A1) and r18 (adversary a3ad0e1d:A3): in profilingPresetChanged the latched-timeout wedge comes first, then
    (preset on) every observeCuda, and only then the preset's environment; the preset-off branch takes it off. `text` has its
    comments blanked. Returns what is out of order."""
    at = text.find("void profilingPresetChanged( bool presetOn )\n{")
    if at < 0:
        return ["no profilingPresetChanged"]
    body = text[at: text.index("\n}\n", at)]
    wedge = body.find("if( presetOn && g_probeTimedOut.load() ) llrpGpuPlaybackReconSetWedged( 1 );")
    on = body.find("if( presetOn )\n    {")
    ret = body.find("return;", on) if on >= 0 else -1
    branch = body[on: ret] if on >= 0 and ret > on else ""
    env_on = branch.find("CrashForensics::applyCudaPlaybackProfilingEnvironment( true );")
    observes = [m.start() for m in re.finditer(r"observeCuda\(\s*true\s*\)", branch)]
    missing = []
    if wedge < 0 or on < 0 or wedge > on:
        missing.append("the latched-timeout wedge does not come before the preset-on branch")
    if env_on < 0:
        missing.append("the preset-on branch applies no environment")
    elif not observes or max(observes) > env_on:
        missing.append("an observeCuda comes after the preset's environment")
    if body.find("CrashForensics::applyCudaPlaybackProfilingEnvironment( presetOn );") >= 0 and (
            body.find("CrashForensics::applyCudaPlaybackProfilingEnvironment( presetOn );") < on):
        missing.append("the environment goes on before the preset-on branch")
    if body.find("CrashForensics::applyCudaPlaybackProfilingEnvironment( false );", ret if ret > 0 else 0) < 0:
        missing.append("the preset-off branch does not take the environment off")
    return missing


def bounded_worker_stages_missing_a_deadline_read(rel: str, text: str):
    """r18 (adversary 383db220:A6): a bounded worker started a fresh blocking stage after its shared deadline (the probe after
    metadata answered at 10002 ms of a 10000 ms wait, a card read first scheduled late). One of the two code lines right before
    each stage reads the deadline and leaves. Returns what is missing."""
    code = blank_if0(blank_comments(text))
    missing = []
    for file_rel, stage in BOUNDED_WORKER_STAGES:
        if file_rel != rel:
            continue
        at = code.find(stage)
        if at < 0:
            missing.append("stage not found: %s" % stage)
            continue
        before = [line for line in code[:at].split("\n")[:-1] if line.strip()][-2:]
        if not any(DEADLINE_READ_RE.search(line) for line in before):
            missing.append("no deadline read before: %s" % stage)
        if "llrpGpuPlaybackReconProbeBackend(" in stage and not (before and PROBE_DEADLINE_HANDOFF in before[-1]):
            missing.append("the probe's deadline is not handed to the loader right before it")
    return missing


def probe_deadline_handoff_problems(line: str):
    """r18 (adversary 6a14e44d:A1): the setter used to sample the loader's clock itself, after the caller had measured what
    was left, so a worker paused in between moved the loader's deadline later than the waiter's. The handoff line samples
    llrpGpuPlaybackReconProbeClockNow() in a statement of its own, before the measure, and passes that sample."""
    problems = []
    sample = re.search(r"const long long (\w+) = llrpGpuPlaybackReconProbeClockNow\(\);", line)
    measure = line.find("deadline - std::chrono::steady_clock::now()")
    if not sample:
        problems.append("no clock sample in a statement of its own")
    elif measure < 0 or sample.end() > measure:
        problems.append("the clock is not sampled before what is left is measured")
    elif not re.search(r"llrpGpuPlaybackReconSetProbeDeadlineForThisThread\(\s*" + sample.group(1) + r"\s*,", line):
        problems.append("the sample is not what the setter is handed")
    return problems


def loader_wedge_read_ignores_the_probe_deadline(source: str):
    """r18 (adversary a3ad0e1d:A1): llrpGpuPlaybackReconWedged() (the read before LoadLibrary and before create) answers 1 on a
    probe thread past its handed-over deadline. Returns what is missing."""
    code = blank_if0(blank_comments(source))
    at = code.find("int llrpGpuPlaybackReconWedged(void)\n{")
    if at < 0:
        return ["no llrpGpuPlaybackReconWedged"]
    body = code[at: code.index("\n}\n", at)]
    missing = []
    if LOADER_WEDGED_READS_PROBE_DEADLINE not in body:
        missing.append("the wedge read ignores the probe thread's deadline")
    if not re.search(r"static MLV_THREAD_LOCAL LONGLONG g_llrawproc_gpu_recon_probe_deadline_qpc = 0;", code):
        missing.append("the probe deadline is not thread-local")
    return missing


def amaze_creates_or_run_gate_missing_a_wedge_read(debayer: str):
    """r17 (adversary f117acbd:A3): an AMaZE entry that passed its first wedge read and then loaded the DLL created a CUDA backend
    after the recon probe timed out, and the run gate read only suppression. Every CUDA create goes through
    createAmazeUnlessWedged, which reads the wedge right before it, and the run gate reads the wedge. Returns what is missing."""
    code = blank_if0(blank_comments(debayer))
    missing = []
    helper_at = code.find("igpu_amaze_debayer_backend * createAmazeUnlessWedged(GpuAmazeDebayerRuntime & runtime)\n{")
    helper = code[helper_at: code.index("\n}\n", helper_at)] if helper_at >= 0 else ""
    if not re.search(r"\{\s*if \( llrpGpuPlaybackReconWedged\(\) \) return nullptr;\s*return runtime\.create\(\"cuda\"\);\s*$", helper):
        missing.append("createAmazeUnlessWedged: no wedge read right before the create")
    for m in re.finditer(r"\bcreate\s*\(\s*\"cuda\"\s*\)", code):
        if not (helper_at >= 0 and helper_at <= m.start() < helper_at + len(helper)):
            missing.append("a CUDA create outside createAmazeUnlessWedged at line %d" % (code.count("\n", 0, m.start()) + 1))
    sites = len(re.findall(r"\bcreateAmazeUnlessWedged\s*\(\s*runtime\s*\)", code))
    if sites < 4:
        missing.append("createAmazeUnlessWedged: %d create sites, 4 expected" % sites)
    gate_at = code.find("bool enterAmazeRunUnlessCudaSuppressed(GpuAmazeDebayerRuntime * runtime, bool telemetry)\n{")
    gate = code[gate_at: code.index("\n}\n", gate_at)] if gate_at >= 0 else ""
    if "return !llrpGpuCudaSuppressed() && !llrpGpuPlaybackReconWedged();" not in gate:
        missing.append("run gate: reads no wedge")
    return missing


PREUPLOAD_ENTRY = "int llrpGpuPlaybackReconPreuploadFrame("


def preupload_missing_a_wedge_read(source: str):
    """r17 (adversary 43ca31af:A1): the async H2D preupload read only suppression, at entry and again under the lock or bypass
    claim, so a wedged session with a backend configured before the wedge still called preupload_frame (cudaSetDevice,
    cudaMemcpyAsync). Both reads take the wedge too. Returns what is missing."""
    code = blank_if0(blank_comments(source))
    at = code.find(PREUPLOAD_ENTRY)
    while at >= 0 and code.find("\n{", at) > code.find(";", at):   # skip the declaration
        at = code.find(PREUPLOAD_ENTRY, at + 1)
    if at < 0:
        return ["no preupload entry"]
    body = code[at: code.index("\n}\n", at)]
    missing = []
    if "    if(llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged()) return 0;" not in body:
        missing.append("entry: no wedge read")
    if "    suppressed = llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged();" not in body:
        missing.append("re-check under the lock or claim: no wedge read")
    if body.find("preupload_frame(") >= 0 and body.find("preupload_frame(") < body.find("suppressed = "):
        missing.append("a preupload call before the re-check")
    return missing


LAYOUT_TOKEN_RE = re.compile(r"""(?P<skip>//[^\n]*|/\*.*?\*/|\s+)|"(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])*'|\w+|->|::|&&|\|\||[=!<>+\-]=|\+\+|--|.""",
                             re.DOTALL)
# (name, what stands between two tokens): sol r1 blocker 2, a layout change in healthy product code fails no fixture
LAYOUTS = (("tight", ""), ("one blank", " "), ("one token on each line", "\n            "), ("a comment between two tokens", " /* c */ "))


def source_tokens(text: str):
    return [(m.group(), m.start(), m.end()) for m in LAYOUT_TOKEN_RE.finditer(text) if not m.group("skip")]


def part_spans(text: str, parts):
    """The (start, end) offsets of each part in text, found by tokens with comments skipped. A part stands there once, or it
    is the first of its places after the part named before it (the end of a condition follows its start)."""
    have = source_tokens(text)
    words = [word for word, _, _ in have]
    spans = []
    for part in parts:
        want = [word for word, _, _ in source_tokens(part)]
        found = [(have[i][1], have[i + len(want) - 1][2]) for i, word in enumerate(words)
                 if word == want[0] and words[i: i + len(want)] == want]
        if len(found) > 1 and spans:
            found = [span for span in found if span[0] >= spans[-1][1]][:1]
        if len(found) != 1:
            raise AssertionError(f"{len(found)} places for {part!r}")
        spans.append(found[0])
    return spans


def with_canonical(text: str, parts):
    """The text with the place of each part replaced by the part as written here, so that a mutant can be built from it."""
    for (start, end), part in sorted(zip(part_spans(text, parts), parts), reverse=True):
        while start > 0 and text[start - 1] in " \t":
            start -= 1
        if part.endswith("\n"):
            end = re.compile(r"(?:[ \t]*(?://[^\n]*)?\n)?").match(text, end).end()
        lead = "" if start == 0 or text[start - 1] == "\n" else "\n"
        text = text[:start] + lead + part + text[end:]
    return text


def laid_out(text: str, parts, separator: str):
    """The text with the tokens of each part's place joined by separator (a blank keeps two words apart)."""
    for start, end in sorted(part_spans(text, parts), reverse=True):
        words = [word for word, _, _ in source_tokens(text[start:end])]
        joined = words[0]
        for word in words[1:]:
            joined += (separator or (" " if re.match(r"\w\w", joined[-1] + word[0]) else "")) + word
        text = text[:start] + joined + text[end:]
    return text


class BackendMutexWedgeCensusTests(unittest.TestCase):
    def test_r18_no_bounded_worker_starts_a_stage_after_its_deadline(self) -> None:
        # r18 (adversary 383db220:A6): see bounded_worker_stages_missing_a_deadline_read. Behavioral row:
        # PlaybackBackendApply.AProbeWorkerStartsNoProbeAfterTheDeadlineEvenBeforeTheWaiterWedges
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(file=rel):
                self.assertEqual([], bounded_worker_stages_missing_a_deadline_read(rel, text))
            reads = [m.group(0) for line in text.split("\n") for m in [DEADLINE_READ_RE.search(line)] if m]
            self.assertGreaterEqual(len(reads), 2)
            for k, read in enumerate(reads):
                with self.subTest(file=rel, mutant="deadline read %d dropped" % k):
                    mutated = text.replace(read, "", 1)
                    self.assertNotEqual(text, mutated)
                    self.assertNotEqual([], bounded_worker_stages_missing_a_deadline_read(rel, mutated))
            with self.subTest(file=rel, mutant="deadline read only in a comment"):
                commented = text
                for read in reads:
                    commented = commented.replace(read, "// " + read.strip(), 1)
                self.assertNotEqual([], bounded_worker_stages_missing_a_deadline_read(rel, commented))
        # r18 (adversary a3ad0e1d:A1): the probe's deadline reaches the loader's own stage reads
        pb = (REPO_ROOT / "platform/qt/PlaybackBackend.cpp").read_text(encoding="utf-8")
        handoff = [line for line in pb.split("\n") if PROBE_DEADLINE_HANDOFF in line]
        self.assertEqual(1, len(handoff), handoff)
        # r18 (adversary 6a14e44d:A1): the loader's clock is sampled before what is left is measured, and handed over with it
        self.assertEqual([], probe_deadline_handoff_problems(handoff[0]))
        self.assertNotEqual([], probe_deadline_handoff_problems(
            "llrpGpuPlaybackReconSetProbeDeadlineForThisThread( std::max<long long>( 0, std::chrono::duration_cast<"
            "std::chrono::microseconds>( deadline - std::chrono::steady_clock::now() ).count() ) );"))   # the 6a14e44d line
        self.assertNotEqual([], probe_deadline_handoff_problems(
            "llrpGpuPlaybackReconSetProbeDeadlineForThisThread( std::max<long long>( 0, std::chrono::duration_cast<std::chrono::"
            "microseconds>( deadline - std::chrono::steady_clock::now() ).count() ), llrpGpuPlaybackReconProbeClockNow() );"))
        self.assertNotEqual([], bounded_worker_stages_missing_a_deadline_read("platform/qt/PlaybackBackend.cpp",
                                                                              pb.replace(handoff[0] + "\n", "", 1)))
        lr = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")
        self.assertEqual([], loader_wedge_read_ignores_the_probe_deadline(lr))
        self.assertNotEqual([], loader_wedge_read_ignores_the_probe_deadline(
            lr.replace(" || (" + LOADER_WEDGED_READS_PROBE_DEADLINE + ")", "", 1)))

    def test_r19_no_dll_call_after_a_load_or_create_that_returned_late(self) -> None:
        # r19 (adversary 6a14e44d:A3): see loader_late_returns_missing_a_wedge_read. Behavioral row (the create, swept):
        # PlaybackBackendApply.ACreateThatReturnsAfterTheProbeDeadlineIsNeverUsedAcrossEveryLatenessAndMargin
        lr = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")
        self.assertEqual([], loader_late_returns_missing_a_wedge_read(lr))
        late_load = ("if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; /* r19 (6a14e44d:A3): "
                     "a load that returned after the deadline resolves no export and calls no DLL function; r23 (25cc9c1e:A1): "
                     "nor its unload (process detach) */ }")
        # r23 (adversary 25cc9c1e:A1): the create rows read the wedge whatever the create returned, and abandon
        late_create = "g->backend = g->create(backend_name); if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }"
        late_seam = ("g->backend = (igpu_recon_backend *)g_llrawproc_gpu_create_for_testing(backend_name); "
                     "if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }")
        pending = "if(resolved.typed && g->drain_cuda_errors && !llrpGpuPlaybackReconWedged())"
        for name, mutated in (("load", lr.replace(late_load, "", 1)),
                              ("create", lr.replace(late_create, "g->backend = g->create(backend_name);", 1)),
                              ("seam create", lr.replace(late_seam, late_seam.split(" if(")[0], 1)),
                              ("create read only a backend (the r19 shape)", lr.replace(
                                  late_create, late_create.replace("if(llrpGpuPlaybackReconWedged())",
                                                                   "if(g->backend && llrpGpuPlaybackReconWedged())"), 1)),
                              ("seam read only a backend (the r19 shape)", lr.replace(
                                  late_seam, late_seam.replace("if(llrpGpuPlaybackReconWedged())",
                                                               "if(g->backend && llrpGpuPlaybackReconWedged())"), 1)),
                              ("pending word", lr.replace(pending, "if(resolved.typed && g->drain_cuda_errors)", 1)),
                              ("load guard in a comment", lr.replace(late_load, "/* " + late_load.replace("*/", "") + " */", 1))):
            with self.subTest(mutant=name):
                self.assertNotEqual(lr, mutated)
                self.assertNotEqual([], loader_late_returns_missing_a_wedge_read(mutated))

    def test_r23_a_wedged_loader_branch_abandons_and_never_tears_down(self) -> None:
        # r23 (adversary 25cc9c1e:A1): see loader_wedged_branches_that_tear_down. Behavioral row (a late NULL and a late
        # backend, teardowns counted): PlaybackBackendApply.ACreateThatReturnsAfterTheDeadlineRunsNoTeardownWhateverItReturns
        lr = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")
        self.assertEqual([], loader_wedged_branches_that_tear_down(lr))
        abandon = "{ llrawproc_gpu_export_backend_abandon(g); return 0;"
        starts = [m.start() for m in re.finditer(re.escape(abandon), lr)]
        self.assertGreaterEqual(len(starts), 6)
        # mutants: each abandon put back as a release (the r19-r22 shape), and the helper made to unload
        for i, s in enumerate(starts):
            mutated = lr[:s] + "{ llrawproc_gpu_export_backend_release(g); return 0;" + lr[s + len(abandon):]
            with self.subTest(mutant=f"abandon {i} released"):
                self.assertNotEqual([], loader_wedged_branches_that_tear_down(mutated))
        for name, old, new in (
                ("helper unloads", "g->attempted = 1; g->unavailable = 1; }", "g->attempted = 1; g->unavailable = 1; FreeLibrary(g->dll); }"),
                ("helper marks nothing", "g->attempted = 1; g->unavailable = 1; }", "g->attempted = 1; }"),
                ("late NULL to create_failed", "{ llrawproc_gpu_export_backend_abandon(g); return 0; } llrawproc_gpu_export_backend_create_failed(",
                 "{ llrawproc_gpu_export_backend_create_failed(g, dll_path, backend_name); return 0; } llrawproc_gpu_export_backend_create_failed(")):
            mutated = lr.replace(old, new, 1)
            with self.subTest(mutant=name):
                self.assertNotEqual(lr, mutated)
                self.assertNotEqual([], loader_wedged_branches_that_tear_down(mutated))

    def test_r17_no_amaze_cuda_create_or_run_after_the_wedge(self) -> None:
        # r17 (adversary f117acbd:A3): see amaze_creates_or_run_gate_missing_a_wedge_read
        debayer = (REPO_ROOT / "platform" / "qt" / "GpuDebayer.cpp").read_text(encoding="utf-8")
        self.assertEqual([], amaze_creates_or_run_gate_missing_a_wedge_read(debayer))
        for name, mutated in (
                ("bare create", debayer.replace("createAmazeUnlessWedged(runtime);   // r17 (adversary f117acbd:A3)",
                                                "runtime.create(\"cuda\");", 1)),
                ("helper reads no wedge", debayer.replace("    if ( llrpGpuPlaybackReconWedged() ) return nullptr;\n", "", 1)),
                ("gate reads suppression only", debayer.replace(
                    "return !llrpGpuCudaSuppressed() && !llrpGpuPlaybackReconWedged();", "return !llrpGpuCudaSuppressed();", 1))):
            with self.subTest(mutant=name):
                self.assertNotEqual(debayer, mutated)
                self.assertNotEqual([], amaze_creates_or_run_gate_missing_a_wedge_read(mutated))

    def test_r17_the_preupload_reads_the_wedge_at_entry_and_under_the_lock(self) -> None:
        # r17 (adversary 43ca31af:A1): see preupload_missing_a_wedge_read
        self.assertEqual([], preupload_missing_a_wedge_read(self.source))
        for name, mutated in (
                ("entry", self.source.replace("if(llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged()) return 0;",
                                              "if(llrpGpuCudaSuppressed()) return 0;", 1)),
                ("re-check", self.source.replace("suppressed = llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged();",
                                                 "suppressed = llrpGpuCudaSuppressed();", 1))):
            with self.subTest(mutant=name):
                self.assertNotEqual(self.source, mutated)
                self.assertEqual(1, len(preupload_missing_a_wedge_read(mutated)))

    def test_r17_a_bounded_read_of_a_free_mutex_answers_in_a_wedged_session(self) -> None:
        # r17 (adversary f117acbd:A2, DISTINGUISHED): the wedge bounds WAITING on the mutex a stuck probe holds; a wedged session
        # still reads the backend info and drains at teardown when the mutex is free (pipeline row
        # AProbeThatAnswersAfterTheWaitLeavesTheSessionWedgedUnderItsCpuLabel pins it). So no wedge give-back follows a won
        # trylock: the statement after each bounded loop is the drain.
        code = blank_if0(blank_comments(self.source))
        loops = list(TRYLOCK_LOOP_RE.finditer(code))
        self.assertEqual(2, len(loops))
        for m in loops:
            close_at = code.index("\n    }\n", code.index("{", m.end())) + len("\n    }\n")
            with self.subTest(line=code.count("\n", 0, m.start()) + 1):
                self.assertTrue(code[close_at:].lstrip().startswith("llrawproc_gpu_recon_drain_deferred_releases_locked();"))

    def test_r17_each_bounded_wait_answers_by_its_deadline_while_the_worker_holds_its_publication_mutex(self) -> None:
        # r17 (adversary f117acbd:A1): see bounded_wait_misses_its_deadline_on_a_held_publication_mutex
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            with self.subTest(file=rel):
                self.assertEqual([], bounded_wait_misses_its_deadline_on_a_held_publication_mutex(text))
                self.assertTrue(bounded_wait_is_steady_polled(text))

    def test_r17_a_locked_peek_or_a_lock_before_the_timeout_exit_is_reported(self) -> None:
        for rel, var in (("platform/qt/PlaybackBackend.cpp", "run"), ("platform/qt/GpuCardIdentity.cpp", "read")):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            load = var + "->finished.load( std::memory_order_acquire )" if var == "run" else \
                var + "->finished.load(std::memory_order_acquire)"
            self.assertIn(load, text)
            exit_at = re.search(r"\bif\s*\(\s*!\s*answered\b", text).start()
            for name, mutated in (
                    ("lock in the peek", text.replace(load, "(std::lock_guard<std::mutex>(" + var + "->mutex), " + load + ")", 1)),
                    ("lock_guard statement in the peek", text.replace(
                        "return " + load, "std::lock_guard<std::mutex> peek(" + var + "->mutex);\n        return " + load, 1)),
                    ("lock before the exit", text[:exit_at] + "std::unique_lock<std::mutex> held(" + var + "->mutex);\n    "
                     + text[exit_at:]),
                    ("plain bool flag", re.sub(r"std::atomic\s*<\s*bool\s*>\s*finished\s*\{\s*false\s*\}", "bool finished = false",
                                               text, count=1)),
                    ("store inside the lock scope", re.sub(r"\}(\s*(?://[^\n]*\n\s*)*)(" + var + r"\s*->\s*finished\s*\.\s*store)",
                                                           r"\1\2", text, count=1)),
                    ("an unconditional lock before the exit", text.replace("if( answered ) lock.lock();", "lock.lock();", 1)
                     if var == "run" else text[:exit_at] + "lock.lock();\n    " + text[exit_at:])):
                with self.subTest(file=rel, mutant=name):
                    self.assertNotEqual(text, mutated)
                    self.assertNotEqual([], bounded_wait_misses_its_deadline_on_a_held_publication_mutex(mutated))

    @classmethod
    def setUpClass(cls) -> None:
        cls.source = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")

    def test_every_blocking_backend_lock_is_wedge_guarded_or_an_allowlisted_test_seam(self) -> None:
        # r13 (pass 22 A2): only the test seams still block; each app site goes through the helper
        rows = census(self.source)
        self.assertGreaterEqual(len(rows), len(TEST_SEAM_ALLOWLIST), rows)
        self.assertEqual([], unguarded(rows), "\n".join(f"{l} {n} {v}" for l, n, v in rows))

    def test_the_sites_g4_named_are_guarded_not_allowlisted(self) -> None:
        # r13 (pass 22 A2): guarded now means "takes the mutex only through the helper and refuses on its 0"
        verdicts = {}
        for _, name, verdict in census(self.source):
            verdicts.setdefault(name, set()).add(verdict)
        helper = {}
        for name, refuses in helper_sites(self.source):
            helper.setdefault(name, set()).add(refuses)
        for name in MUST_BE_GUARDED:
            with self.subTest(name=name):
                self.assertNotIn(name, verdicts, name)            # no blocking lock left in it
                self.assertEqual({True}, helper.get(name), name)  # and the helper, refusing on 0

    def test_every_helper_call_refuses_when_the_helper_gives_up(self) -> None:
        rows = helper_sites(self.source)
        self.assertGreaterEqual(len(rows), len(MUST_BE_GUARDED), rows)
        self.assertEqual([], [name for name, refuses in rows if not refuses], rows)

    def test_the_helper_reads_the_wedge_between_slices(self) -> None:
        self.assertTrue(helper_leaves_on_the_wedge(self.source))
        body = helper_body(self.source)
        self.assertIn("for(;;)", body)
        self.assertNotRegex(body, LOCK_RE)   # never a blocking lock inside it

    def test_the_wait_reads_no_wall_clock(self) -> None:
        # r13 (adversary pass 23 A1 on 9927a2dd): pthread_mutex_timedlock takes an absolute CLOCK_REALTIME deadline, so a
        # wall clock stepped back after it was read stretched one 20 ms slice by the step (60 s in the finding) before the
        # wedge was read again. The helper and its slice wait only on relative, monotonic waits.
        code = blank_if0(blank_comments(self.source))
        at = code.find("static int llrawproc_gpu_recon_lock_slice(unsigned slice)\n{")
        self.assertGreater(at, 0)
        region = code[at: code.index("\n}\n", code.index("static int " + HELPER + "(void)\n{")) + 3]
        for wall in ("pthread_mutex_timedlock", "clock_gettime", "CLOCK_REALTIME", "GetSystemTime", "time("):
            with self.subTest(wall=wall):
                self.assertNotIn(wall, region)
        self.assertIn("pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex)", region)

    def test_the_preset_wedges_a_latched_timeout_before_it_turns_cuda_on(self) -> None:
        # r13 (adversary pass 24 A1 on 5d5683ca): profilingPresetChanged applied the preset's CUDA environment first and only
        # then reached observeCuda, which turns a latched timeout into the wedge. A render worker scheduled in between read
        # MLVAPP_GPU_PLAYBACK_RECON and entered backend creation unwedged. The wedge now comes before the environment.
        # r18 (adversary a3ad0e1d:A3): and every observeCuda of the preset-on branch comes before the preset's environment goes
        # on, so a render worker cannot enter a stuck create before the probe's timeout wedges the session.
        text = blank_comments((REPO_ROOT / "platform" / "qt" / "PlaybackBackend.cpp").read_text(encoding="utf-8"))
        self.assertEqual([], preset_on_observes_after_its_environment(text))
        bad = text.replace("        CrashForensics::applyCudaPlaybackProfilingEnvironment( true );\n", "", 1).replace(
            "    if( presetOn )\n    {\n", "    if( presetOn )\n    {\n        CrashForensics::applyCudaPlaybackProfilingEnvironment( true );\n", 1)
        self.assertNotEqual(text, bad)
        self.assertNotEqual([], preset_on_observes_after_its_environment(bad))
        old = text.replace("        CrashForensics::applyCudaPlaybackProfilingEnvironment( true );\n", "", 1).replace(
            "    CrashForensics::applyCudaPlaybackProfilingEnvironment( false );\n", "", 1).replace(
            "    Session &s = session();\n", "    CrashForensics::applyCudaPlaybackProfilingEnvironment( presetOn );\n    Session &s = session();\n", 1)
        self.assertNotEqual([], preset_on_observes_after_its_environment(old))

    def test_each_bounded_wait_worker_is_created_detached_by_the_one_helper(self) -> None:
        # THREAD-DETACH-AND-UNBOUNDED-WAITS-1188-1: the probe and the card read were started as a std::thread and detached
        # afterwards. A worker that had ended by then shared its thread record with the next thread.
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            with self.subTest(file=rel):
                code = live_code((REPO_ROOT / rel).read_text(encoding="utf-8"))[0]
                self.assertIsNone(re.search(r"\bstd\s*::\s*j?thread\b(?!\s*::)|\bpthread_create\b", code))
                self.assertEqual(1, len(helper_starts(code)))
        helper = live_code((REPO_ROOT / "platform" / "qt" / "DetachedThread.h").read_text(encoding="utf-8"))[0]
        at = re.search(r"\bbool\s+startDetached\s*\(", helper).start()
        body = tokens(helper[at: matching_close(helper, helper.index("{", at))])
        self.assertIn(tokens("const bool started = pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_DETACHED ) == 0 "
                             "&& pthread_create( &thread, &attr, detachedThreadEntry<Body>, owned.get() ) == 0;"), body)
        self.assertEqual(1, len(re.findall(r"\bpthread_create\b", helper)))

    def test_each_bounded_wait_worker_handles_a_refused_start_and_runs_its_hook(self) -> None:
        # The rows in tests/pipeline/test_cache_thread_detach.cpp show the behaviour; this pins the call shape too, so a site
        # that drops the hook or ignores a refused start reads RED here before any build.
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            with self.subTest(file=rel):
                text = (REPO_ROOT / rel).read_text(encoding="utf-8")
                self.assertTrue(detach_seam_passed(rel, text))
                self.assertRegex(text, r"\bvoid\s+setBeforeDetachForTesting\s*\(")

    def test_a_dropped_or_commented_detach_seam_is_reported(self) -> None:
        for rel, hook, start, end, leave in (
                ("platform/qt/PlaybackBackend.cpp", "    if( void ( *hook )( void ) = g_beforeDetachForTesting.load() ) hook();\n",
                 "    if( !startDetached( [", "        } ) )\n    {\n",
                 '        probe.reason = QStringLiteral( "probe thread not started" );\n        return probe;\n'),
                ("platform/qt/GpuCardIdentity.cpp", "    if (void (*hook)(void) = g_beforeDetachForTesting.load()) hook();\n",
                 "    if (!startDetached([", "        }))\n    {\n", "        return BoundedDxgiRead();   // no thread: unknown\n")):
            real = (REPO_ROOT / rel).read_text(encoding="utf-8")
            parts = (hook, start, end, leave)
            # healthy code in another layout stays green, and what is built from it stays red
            for layout, separator in (("as it is", None),) + LAYOUTS:
                healthy = real if separator is None else laid_out(real, parts, separator)
                with self.subTest(file=rel, healthy=layout):
                    self.assertTrue(detach_seam_passed(rel, healthy))
                    self._assert_the_seam_mutants_are_red(rel, layout, with_canonical(healthy, parts), *parts)

    def _assert_the_seam_mutants_are_red(self, rel, layout, text, hook, start, end, leave) -> None:
            self.assertTrue(detach_seam_passed(rel, text))
            ignored = text.replace(start, start.replace("if( !", "(void)( ").replace("if (!", "(void)(")).replace(end, end.replace("    {\n", "    ;\n    {\n"))
            for name, mutated in (("hook dropped", text.replace(hook, "")),
                                  ("an added condition", text.replace(end, end.replace(")\n    {", " && skip )\n    {"))),
                                  ("hook only in a comment", text.replace(hook, "    // " + hook.strip() + "\n")),
                                  ("hook only in #if 0", text.replace(hook, "#if 0\n" + hook + "#endif\n")),
                                  ("hook loaded, never run", text.replace(hook, hook.replace(" hook();", " (void)hook;"))),
                                  ("a second start", text.replace(hook, hook + "    (void)startDetached( []() {} );\n")),
                                  ("a live start beside one in #if 0",
                                   text.replace(hook, "    (void)startDetached( []() {} );\n#if 0\n" + hook + "#endif\n")),
                                  ("a hook that only an #elif 0 holds", text.replace(hook, "#if 0\n#elif 0\n" + hook + "#endif\n")),
                                  ("a jump past the return",
                                   text.replace(leave, "        goto afterRefusal;\n" + leave).replace(hook, hook + "afterRefusal:\n")),
                                  ("a jump out of a loop around it",   # adversary 38c5e8b2:A4
                                   text.replace(start, "    do {\n" + start).replace(leave, "        if (skip) break;\n" + leave)
                                   .replace(hook, hook + "    } while (false);\n")),
                                  ("hook under a condition that is off", text.replace(hook, "#ifdef TEST_HOOK_IS_OFF\n" + hook + "#endif\n")),
                                  ("false ignored", ignored),
                                  ("false seen, goes on", text.replace(leave, "        ;\n"))):
                with self.subTest(file=rel, layout=layout, mutant=name):
                    self.assertNotEqual(text, mutated)
                    self.assertFalse(detach_seam_passed(rel, mutated))

    def test_no_product_source_detaches_a_thread_after_its_start(self) -> None:
        faults, seen = [], set()
        for folder in ("platform/qt", "src"):
            for path in sorted((REPO_ROOT / folder).rglob("*")):
                if path.suffix.lower() not in LATE_DETACH_NO_SOURCE and path.is_file():
                    rel = path.relative_to(REPO_ROOT).as_posix()
                    seen.add(rel)
                    faults += late_detach_faults(rel, path.read_text(encoding="utf-8", errors="replace"))
        self.assertEqual([], faults, "create the thread detached (platform/qt/DetachedThread.h, add_mlv_cache_thread)")
        self.assertLessEqual(set(LATE_DETACH_EXCEPTIONS) | {"src/processing/raw_processing_8bit_kernel.inc"}, seen)

    def test_a_late_detach_is_found_in_every_spelling(self) -> None:
        # the two split ones: adversary c96ab451:A1
        for late in ("std::thread( work ).detach();", "worker->detach();", "worker -> detach ( );", "t\n    .detach();",
                     "(*worker).detach();", "pthread_detach(thread);", "(pthread_detach)(thread);", "(void)pthread_detach( pthread_self() );",
                     "std::for_each(a, b, std::mem_fn(&std::thread::detach));", "thrd_detach(thread);", "t. /* now */ detach();",
                     "if( started ) pthread_de\\\ntach(thread);", "t.de\\\ntach();", "t.de\\ \f\v \ntach();", "print(\"//\"); t.detach();",
                     "wait(1'000); t.detach(); wait(2'000);"):
            with self.subTest(late=late):
                self.assertEqual(1, len(late_detach_sites("void f( std::thread t, std::thread * worker, pthread_t thread )\n{\n    "
                                                          + late + "\n}\n")))
        self.assertEqual([1, 5], [line for line, _, _ in late_detach_sites(
            "#define LET_GO( t ) t.detach()\nint a = \\\n1;\nstd::thread t;\nt.detach();\nvoid g() { LET_GO( t ); }\n")])
        for start, end in (("#if 0\n#else\n", "#endif\n"), ("#if 0\n#elif A\n", "#endif\n"), ("#if A\n#else\n", "#endif\n"), ("#if 1\n", "#else\n#endif\n"),
                           ("#if 0\n#if A\n#endif\n#endif\n", ""), ("#if 0\n#elifdef A\n", "#endif\n"),
                           ("#undef true\n#if true\n#else\n", "#endif\n")):
            with self.subTest(live=start):
                self.assertEqual([start.count("\n") + 2], [line for line, _, _ in late_detach_sites("std::thread t;\n" + start + "t.detach();\n" + end)])

    def test_a_late_detach_is_judged_by_its_receiver(self) -> None:
        # sol r1 blocker 1 on 58b40031: a detach() of a Qt value class is no detach of a thread
        for healthy in ("void f( const QByteArray &bytes )\n{\n    QByteArray copy = bytes; copy.detach();\n}\n",
                        "void f()\n{\n    m_image.detach();\n}\n", "std::thread t;\nvoid f() { QImage t; t.detach(); }\n",
                        "QVector<std::thread *> v;\nvoid f() { v.detach(); }\n", "QString::detach();\n",
                        "std::map<std::thread::id, QImage> images;\nvoid f() { images[ id ].detach(); }\n"):
            with self.subTest(healthy=healthy):
                self.assertEqual([], late_detach_sites(healthy))
        for late in (  # the helper as it was before the repair
                     "inline bool detachOrKeep( std::thread * worker, void ( *beforeDetach )( void ) = nullptr )\n{\n"
                     "    try { worker->detach(); } catch( const std::system_error & ) { return false; }\n}\n",
                     "using Worker = std::thread;\nWorker w;\nvoid f() { w.detach(); }\n",
                     "void f() { std::thread * all = new std::thread[ 4 ]; all[ 1 ].detach(); }\n",
                     "std::vector<std::thread> v;\nvoid f() { v.emplace_back( w ).detach(); }\n",
                     "std::vector<std::thread> v;\nvoid f() { v.data()[ 0 ].detach(); }\n",
                     "std::pair<std::thread, int> p;\nvoid f() { p.first.detach(); }\n",
                     "#define LET_GO worker->detach()\nvoid f( std::thread * worker ) { LET_GO; }\n"):
            with self.subTest(late=late):
                self.assertEqual(1, len(late_detach_sites(late)))
        # a member that only the header declares, and the receivers that the product has today
        member = '#include "MainWindow.h"\nvoid MainWindow::f() { m_playbackPrepThread.detach(); }\n'
        self.assertEqual(1, len(late_detach_faults("platform/qt/Other.cpp", member)))
        for rel, anchor, late in (("platform/qt/avir/ThreadPool.h", "for(std::thread &worker: workers)", " worker.detach();"),
                                  ("src/batch/ReceiptApplier.cpp", "std::vector<std::thread> threads;", " threads[ 0 ].detach();"),
                                  ("src/batch/ReceiptApplier.cpp", "std::vector<std::thread> threads;", " for( auto & t : threads ) t.detach();")):
            with self.subTest(rel=rel, late=late):
                text = (REPO_ROOT / rel).read_text(encoding="utf-8", errors="replace")
                self.assertEqual([], late_detach_faults(rel, text))
                after = text.index(anchor) + len(anchor)
                after = text.index("{", after) + 1 if anchor.startswith("for") else after
                self.assertEqual(1, len(late_detach_faults(rel, text[:after] + late + text[after:])))

    def test_generated_receivers_and_literals_answer_as_their_types_and_values_do(self) -> None:
        # the oracle is exact: a site exactly for a std::thread or std::jthread, and code exactly under a nonzero literal
        forms = (  # (declaration of x, the detach), {T} is the type
            ("{T} x;", "x.detach();"), ("{T} a, x;", "x.detach();"), ("{T} x( w );", "x.detach();"), ("{T} * x = nullptr;", "x->detach();"),
            ("{T} * x = nullptr;", "(*x).detach();"), ("{T} & x = y;", "x.detach();"), ("{T} && x = y;", "std::move( x ).detach();"),
            ("std::vector<{T}> x;", "x[ 0 ].detach();"), ("std::vector<{T}> x;", "x.back().detach();"),
            ("std::vector<{T}> x;", "x.front().detach();"), ("std::vector<{T}> x;", "x.at( 0 ).detach();"),
            ("std::vector<{T}> x;", "for( auto & e : x ) e.detach();"), ("std::vector<{T}> x;", "for( {T} & e : x ) e.detach();"),
            ("std::vector<{T} *> x;", "for( auto * e : x ) e->detach();"), ("std::array<{T}, 4> x;", "x[ 1 ].detach();"),
            ("{T} x[ 4 ];", "x[ 1 ].detach();"), ("std::map<int, {T}> x;", "for( auto & e : x ) e.second.detach();"),
            ("std::unique_ptr<{T}> x;", "x->detach();"), ("std::unique_ptr<{T}> x;", "(*x).detach();"),
            ("auto x = std::make_unique<{T}>( w );", "x->detach();"), ("{T} s; auto x = std::move( s );", "x.detach();"),
            ("auto x = {T}( w );", "x.detach();"), ("auto * x = new {T}( w );", "x->detach();"),
            ("{T} s;", "auto g = [ x = std::move( s ) ]() mutable { x.detach(); };"), ("{T} x;", "auto g = [ &x ]() { x.detach(); };"),
            ("", "{T}( w ).detach();"), ("", "{T}{ w }.detach();"), ("", "( {T}( w ) ).detach();"))
        scopes = ("void f()\n{{\n    {0}\n    {1}\n}}\n", "struct A {{ void f() {{ {1} }} {0} }};\n",
                  "struct A {{ {0} void f(); }};\nvoid A::f() {{ {1} }}\n")
        for kind, late in (("std::thread", 1), ("std::jthread", 1), ("QByteArray", 0), ("QImage", 0), ("QString", 0)):
            for declaration, use in forms:
                declaration, use = declaration.replace("{T}", kind), use.replace("{T}", kind)
                for scope in scopes:
                    if scope is not scopes[0] and ("=" in declaration or "(" in declaration or not declaration or "s;" in declaration):
                        continue   # no member declaration
                    text = scope.format(declaration, use)
                    with self.subTest(text=text):
                        self.assertEqual(late, len(late_detach_sites(text)))
            parameter = f"void f( {kind} & x ) {{ x.detach(); }}\nvoid g() {{ x.detach(); }}\n"
            with self.subTest(text=parameter):
                self.assertEqual(late, len(late_detach_sites(parameter)))
        suffixes = ("", "u", "U", "l", "L", "ll", "LL", "z", "uz", "ul", "uL", "Ull", "ULL", "lu", "LLu")
        for value in (0, 1, 8, 10, 255):
            spellings = [str(value), "0" + format(value, "o"), "0x" + format(value, "X"), "0X0" + format(value, "x"), "0b" + format(value, "b")]
            if value == 0:
                spellings += ["0x0'0", "00'0", "0B0'0"]
            for number in spellings:
                for suffix in suffixes:
                    for condition in (number + suffix, f"( {number}{suffix} )"):
                        text = f"std::thread t;\n#if {condition}\nt.detach();\n#else\n\nt.detach();\n#endif\n"
                        with self.subTest(condition=condition):
                            self.assertEqual([3 if value else 6], [line for line, _, _ in late_detach_sites(text)])

    def test_a_construct_that_can_hide_code_makes_every_name_count(self) -> None:
        # adversary 38c5e8b2:A1: a reader that blanks code by its own rules must not be trusted where the compiler has others
        late = "t.detach();\n"
        for hiding in ("#if 0\n%:else\n" + late + "#endif\n", "#if 0\n??=else\n" + late + "#endif\n", "t.de??/\ntach();\n",
                       'static const char s[] = R"x(\n)x\\\n" /* still in the raw literal\n)x";\n' + late + "// */\n",
                       "#include <a/*b>\n" + late + "/* */\n", "#if __has_include( <a/\\\n*b> )\n" + late + "#endif /* */\n"):
            for text in (hiding, hiding.replace("\n", "\r\n")):
                with self.subTest(hiding=text):
                    self.assertEqual(1, len(late_detach_sites(text)))
                    self.assertFalse(detach_seam_passed("platform/qt/GpuCardIdentity.cpp", text))
        in_c = 'std::thread t;\nf(R"(");\n' + late + 'f(")");\n'   # two plain literals after a macro R in C, one raw literal in C++
        self.assertEqual((1, []), (len(late_detach_sites(in_c, False)), late_detach_sites(in_c)))

    def test_a_detach_that_never_runs_is_no_late_detach(self) -> None:
        # adversary c96ab451:A2: text in a literal, and a branch behind #elif 0, read as calls
        for dead in ("// t.detach();\n", "/* t.detach();\n t.detach(); */\n", "// a comment \\\nt.detach();\n",
                     'static constexpr char kThreadExample[] = "worker.detach()";\n', 'auto a = R"x(t.detach(); ")" )x";\n',
                     'auto a = u8"\\"t.detach()";\n', "#if 0\nt.detach();\n#endif\n", "#if 0\nint a;\n#elif 0\nt.detach();\n#endif\n",
                     "#if ( 0 )\n#if A\n#else\nt.detach();\n#endif\n#endif\n", "#if 1\n#else\nt.detach();\n#endif\n",
                     "#if 1\n#elif A\nt.detach();\n#endif\n", "pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);",
                     "m_pRenderThread->detachClipBeforeFree();", "plan.detachSliders = true;", "startDetached( work );"):
            with self.subTest(dead=dead):
                self.assertEqual([], late_detach_sites("std::thread t, worker;\n" + dead))   # declared: only the deadness answers

    def test_an_exception_covers_only_its_own_thread(self) -> None:
        # adversary c96ab451:A3: a count per file let a new late detach take the place of the excepted one
        other = "    std::thread([] {}).detach();\n"
        for rel, start, end in (("platform/qt/main.cpp", "    std::thread( [parent]() {\n", "    } ).detach();\n"),
                                ("platform/qt/MainWindow.cpp", "        std::thread([this,\n                     workDeadline = ",
                                 "        }).detach();\n")):
            real = (REPO_ROOT / rel).read_text(encoding="utf-8")
            for layout, separator in LAYOUTS:
                with self.subTest(file=rel, healthy=layout):
                    relaid = laid_out(real, (start, end), separator)
                    self.assertNotEqual(real, relaid)
                    self.assertEqual([], late_detach_faults(rel, relaid))
            text = with_canonical(real, (start, end))
            self.assertEqual([], late_detach_faults(rel, text))
            new_end = end.replace(".detach()", "")
            repaired = text.replace(start, start.replace("std::thread(", "startDetached(")).replace(end, new_end)
            self.assertEqual(1, len(late_detach_faults(rel, repaired)))
            self.assertIn("stale exception", late_detach_faults(rel, repaired)[0])
            self.assertEqual([], late_detach_faults(rel, text.replace(start, start.replace("thread(", "thread ("))))   # layout only
            for name, mutated in (("a second one beside it", text.replace(end, end + other)),
                                  ("another one in its place", repaired.replace(new_end, new_end + other)),
                                  ("another one on Windows", other.join(("#ifdef Q_OS_WIN\n", "#endif\n")) + repaired),
                                  ("one that starts the same in its place",   # adversary 38c5e8b2:A2
                                   repaired.replace(new_end, new_end + text[text.index(start): text.index("{", text.index(start))]
                                                    + "{ }).detach();\n")),
                                  ("the same one under another condition",
                                   text.replace(start, "#ifdef OTHER\n" + start).replace(end, end + "#endif\n"))):
                with self.subTest(file=rel, mutant=name):
                    self.assertEqual(1, len([f for f in late_detach_faults(rel, mutated) if "stale exception" not in f]))

    def test_each_bounded_wait_worker_is_waited_for_on_the_steady_clock_only(self) -> None:
        # r16 (adversary pass 28 A1 on 62bcf2f0, card PLAYBACK-BACKEND-PROBE-WAIT-WALL-CLOCK-1): the probe and the card read
        # waited with condition_variable::wait_until on a steady deadline, which MinGW libstdc++ (no pthread_cond_clockwait)
        # turns into a wall-clock deadline: a wall clock stepped back stretched the window thread's wait by the step. The
        # behavioral sweep is PlaybackBackendApply.TheBoundedWaitFollowsTheSteadyClockAcrossEveryDeadlineFinishSliceAndWallStep.
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            with self.subTest(file=rel):
                self.assertTrue(bounded_wait_is_steady_polled((REPO_ROOT / rel).read_text(encoding="utf-8")))
        helper = blank_if0(blank_comments((REPO_ROOT / "platform" / "qt" / "DetachedThread.h").read_text(encoding="utf-8")))
        at = helper.index("bool waitSteadyPolled(")
        body = helper[at: helper.index("\n}\n", at)]
        for wall in ("wait_until", "wait_for", "system_clock", "GetSystemTime", "time(", "timedlock", "clock_gettime"):
            with self.subTest(wall=wall):
                self.assertNotIn(wall, body)
        # r18 (adversary 383db220:A1): finished() is read before the clock and an answer is accepted only when seen by the
        # deadline; the old exit (`if( t >= deadline ) return finished();`) and the old `if( finished() ) return true;` accepted
        # one published after it (an oversleeping waiter, or a caller trusting a stamp taken before the release store)
        self.assertIn("const bool done = finished();", body)
        self.assertIn("if( done ) return t <= deadline;", body)
        self.assertIn("if( t >= deadline ) return false;", body)
        self.assertLess(body.index("const bool done = finished();"), body.index("= now();"))
        self.assertNotIn("return finished();", body)
        self.assertNotIn("if( finished() ) return true;", body)
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            with self.subTest(file=rel, stamp="finishedAt"):
                self.assertNotIn("finishedAt", blank_comments((REPO_ROOT / rel).read_text(encoding="utf-8")))
        # r16 (adversary pass on 818f15a6 A1): exactly what is left, in the steady clock's own units, capped at a slice; no
        # rounding of what is left (a round-up to whole ms asked for up to 1 ms past a fractional deadline)
        self.assertIn("const Duration left = deadline - t;", body)
        self.assertIn("sleep( left < slice ? left : slice );", body)
        for rounding in ("duration_cast<std::chrono::milliseconds>( left )", "++ms", "ceil"):
            with self.subTest(rounding=rounding):
                self.assertNotIn(rounding, body)
        self.assertIn("std::this_thread::sleep_for( span );", helper)

    def test_the_slice_that_takes_the_mutex_reads_the_wedge_and_every_bounded_read_leaves_on_it(self) -> None:
        # r16 (adversary pass 28 A2 on 62bcf2f0): a waiter paused after a busy slice read "not wedged"; the GUI thread set the
        # wedge and the probe let go before its next trylock, which then returned 1 without reading the wedge. The winning
        # slice now reads it and lets the mutex go. A6: the two bounded raw loops (the field log's describe and the teardown
        # drain) read only their clock deadline and could spend their whole wait on the stalled probe after the wedge.
        code = blank_if0(blank_comments(self.source))
        body = helper_body(self.source)
        # r21 (adversary 48141834:A3): the give-back wakes the other waiters too (a probe's own deadline wedges only it)
        self.assertIn("if(llrawproc_gpu_recon_lock_slice(slice) == 0) { if(!llrpGpuPlaybackReconWedged()) return 1; "
                      "pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex); llrawproc_gpu_recon_wake_waiters(); return 0; }", body)
        self.assertNotIn("if(llrawproc_gpu_recon_lock_slice(slice) == 0) return 1;", body)
        loops = re.findall(r"while\(pthread_mutex_trylock\(&g_llrawproc_gpu_recon_backend_mutex\) != 0\)\s*\{\s*([^\n]*)\n", code)
        self.assertEqual(2, len(loops), loops)
        for first in loops:
            with self.subTest(loop=first):
                self.assertRegex(first, r"^if\(GetTickCount64\(\) >= deadline \|\| llrpGpuPlaybackReconWedged\(\)\) return -?[01];")

    def test_no_fresh_load_create_or_amaze_run_after_the_wedge(self) -> None:
        # r16 (adversary pass 27 A2 and A3 on aa73021f): see loader_steps_missing_a_wedge_read and
        # amaze_entries_missing_a_wedge_read
        self.assertEqual([], loader_steps_missing_a_wedge_read(self.source))
        debayer = (REPO_ROOT / "platform" / "qt" / "GpuDebayer.cpp").read_text(encoding="utf-8")
        self.assertEqual([], amaze_entries_missing_a_wedge_read(debayer))
        # mutants: each wedge read dropped is reported
        for name, mutated in (("load", self.source.replace("if(llrpGpuPlaybackReconWedged()) { return 0; } g->dll = LoadLibraryExW(",
                                                            "g->dll = LoadLibraryExW(", 1)),
                              ("create", self.source.replace(   # r23 (25cc9c1e:A1): the read before create now abandons
                                  "if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }   /* r16 (aa73021f:A2)",
                                  "/* r16 (aa73021f:A2)", 1))):
            with self.subTest(mutant=name):
                self.assertNotEqual(self.source, mutated)
                self.assertNotEqual([], loader_steps_missing_a_wedge_read(mutated))
        for name, mutated in (("ensure", debayer.replace("if ( attempted && llrpGpuPlaybackReconWedged() )", "if ( false )", 1)),
                              ("kick", debayer.replace(
                                  'if ( llrpGpuPlaybackReconWedged() ) return fail("cuda_probe_timed_out");', "", 1))):
            with self.subTest(mutant=name):
                self.assertNotEqual(debayer, mutated)
                self.assertNotEqual([], amaze_entries_missing_a_wedge_read(mutated))

    def test_a_timed_condition_wait_put_back_is_reported(self) -> None:
        for rel, timed in (("platform/qt/PlaybackBackend.cpp",
                            "run->done.wait_until( lock, deadline, [&run]() { return run->finished; } )"),
                           ("platform/qt/GpuCardIdentity.cpp",
                            "read->done.wait_until(lock, deadline, [&read]() { return read->finished; })")):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            at = text.index("steady_poll::waitSteadyPolled(")
            for name, mutated in (("wait_until beside the poll", text[:at] + "(void)" + timed + ";\n    " + text[at:]),
                                  ("wait_for slices", text[:at] + "(void)" + timed.replace("wait_until", "wait_for") + ";\n    "
                                   + text[at:]),
                                  ("poll removed", text.replace("steady_poll::waitSteadyPolled(", "pollGone(", 1)),
                                  ("poll only in #if 0", text.replace("steady_poll::waitSteadyPolled(",
                                                                      "pollGone(\n#if 0\nsteady_poll::waitSteadyPolled(\n#endif\n", 1)),
                                  ("a condition variable back", text.replace("std::mutex mutex;",
                                                                             "std::mutex mutex;\n    std::condition_variable done;", 1))):
                with self.subTest(file=rel, mutant=name):
                    self.assertNotEqual(text, mutated)
                    self.assertFalse(bounded_wait_is_steady_polled(mutated))

    def test_nothing_pauses_between_the_arrival_count_and_the_backend_lock(self) -> None:
        # r15 (Grok G10 on 457da1a1): see ARRIVAL_TO_LOCK_STATEMENTS
        statements = arrival_to_lock_statements(self.source)
        self.assertEqual(ARRIVAL_TO_LOCK_STATEMENTS, statements)
        self.assertEqual([], [s for s in statements if PAUSE_RE.search(s)])
        code = blank_if0(blank_comments(self.source))
        found = enclosing_function(code, code.index(ARRIVAL_COUNT))
        self.assertEqual("llrawproc_gpu_recon_run_backend", found[0])
        # ...and the timer read itself never pauses
        timing = blank_comments((REPO_ROOT / "src" / "debug" / "StageTiming.h").read_text(encoding="utf-8"))
        at = timing.index("static inline double mlv_stage_timing_now(void)\n{")
        body = timing[timing.index("{", at): timing.index("\n}\n", at)]
        self.assertIsNone(PAUSE_RE.search(body), body)
        self.assertEqual([], timer_calls_outside_the_allowlist(body))   # r15 A8: only the clock reads it already makes
        self.assertIn("QueryPerformanceCounter(&counter)", body)

    def test_a_pause_inside_the_timer_read_is_reported(self) -> None:
        # r15 (adversary pass 27 A8 on aa73021f): a parenthesized (Sleep)(70) slipped past the pause list
        timing = (REPO_ROOT / "src" / "debug" / "StageTiming.h").read_text(encoding="utf-8")
        at = timing.index("static inline double mlv_stage_timing_now(void)\n{")
        body = timing[timing.index("{", at): timing.index("\n}\n", at)]
        anchor = "    if (!QueryPerformanceCounter(&counter))"
        self.assertEqual(1, body.count(anchor))
        for pause in ("(Sleep)(70);", "((Sleep))(70);", "Sleep(70);", "SleepEx(70, FALSE);", "SwitchToThread();",
                      "note_it();", "(*g_pause)();"):
            with self.subTest(pause=pause):
                mutated = body.replace(anchor, "    " + pause + "\n" + anchor)
                self.assertNotEqual([], timer_calls_outside_the_allowlist(mutated))
        # an allowed name under #if 0 or in a comment is no call, and a disallowed one there is ignored too
        self.assertEqual([], timer_calls_outside_the_allowlist(body.replace(anchor, "#if 0\n    Sleep(70);\n#endif\n" + anchor)))

    def test_a_multiply_parenthesized_lock_or_helper_call_is_still_a_site(self) -> None:
        # r15 (adversary pass 27 A9 on aa73021f): LOCK_RE consumed at most one closing parenthesis
        call = "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;   /* r13 (pass 22 A2): wedged while it waited */\n"
        self.assertGreaterEqual(self.source.count(call), 1)
        for lock in ("((pthread_mutex_lock))(&g_llrawproc_gpu_recon_backend_mutex);",
                     "(((pthread_mutex_lock)))( & g_llrawproc_gpu_recon_backend_mutex );"):
            with self.subTest(lock=lock):
                added = self.source + ("\nstatic int a_new_site(void)\n{\n    " + lock + "\n"
                                       "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
                self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])
        # a parenthesized helper call that goes on without the mutex is found and reported as not refusing
        added = self.source + ("\nstatic int a_new_site(void)\n{\n    (void)((llrawproc_gpu_recon_lock_unless_wedged))();\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertIn(("a_new_site", False), helper_sites(added))
        loop = "while(((pthread_mutex_trylock))(&g_llrawproc_gpu_recon_backend_mutex) != 0)"
        spin = self.source + ("\nstatic int a_spin(void)\n{\n    " + loop + "\n    {\n        Sleep(1);\n    }\n"
                              "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual(len(unbounded_trylock_loops(self.source)) + 1, len(unbounded_trylock_loops(spin)))

    def test_a_pause_between_the_arrival_count_and_the_backend_lock_is_reported(self) -> None:
        timer = "    const double split_lock_start_s = mlv_stage_timing_now();\n"
        anchor = ARRIVAL_COUNT + "\n" + timer
        self.assertEqual(1, self.source.count(anchor))
        for pause in ("Sleep(1);", "SleepEx(1, FALSE);", "SwitchToThread();", "Sleep (0);", "note_it();"):
            for where, mutated in (("before the timer", self.source.replace(anchor, ARRIVAL_COUNT + "\n    " + pause + "\n" + timer)),
                                   ("after the timer", self.source.replace(anchor, anchor + "    " + pause + "\n"))):
                with self.subTest(pause=pause, where=where):
                    self.assertNotEqual(ARRIVAL_TO_LOCK_STATEMENTS, arrival_to_lock_statements(mutated))
        # a second arrival count, or the helper call gone from the function, is no pin at all
        self.assertIsNone(arrival_to_lock_statements(self.source.replace(anchor, ARRIVAL_COUNT + "\n" + anchor)))
        commented = self.source.replace(anchor, "    /* " + ARRIVAL_COUNT + " */\n" + timer)
        self.assertIsNone(arrival_to_lock_statements(commented))

    def test_a_helper_whose_wedge_read_is_dead_or_gone_is_reported(self) -> None:
        wedge_exit = "        if(llrpGpuPlaybackReconWedged()) return 0;\n"
        after = "        if(!g_llrawproc_gpu_recon_lock_slice_for_testing)\n"
        exit_line = wedge_exit + after
        self.assertEqual(1, self.source.count(exit_line))
        for name, mutated in (("removed", self.source.replace(exit_line, after)),
                              ("#if 0", self.source.replace(exit_line, "#if 0\n" + wedge_exit + "#endif\n" + after)),
                              ("commented", self.source.replace(exit_line, "        /* " + wedge_exit.strip() + " */\n" + after))):
            with self.subTest(mutant=name):
                self.assertFalse(helper_leaves_on_the_wedge(mutated))

    def test_a_helper_call_that_goes_on_without_the_mutex_is_reported(self) -> None:
        call = "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN;"
        self.assertEqual(1, self.source.count(call))
        for name, mutated in (("ignored", self.source.replace(call, "    (void)llrawproc_gpu_recon_lock_unless_wedged();")),
                              ("not returning", self.source.replace(call, "    if(!llrawproc_gpu_recon_lock_unless_wedged()) note_it();"))):
            with self.subTest(mutant=name):
                bad = [n for n, refuses in helper_sites(mutated) if not refuses]
                self.assertEqual(["llrpGpuPlaybackReconRetainedOutstandingCount"], bad)

    def test_every_allowlisted_seam_is_a_lock_site_and_no_app_file_calls_it(self) -> None:
        names = {name for _, name, verdict in census(self.source) if verdict == "allowlisted"}
        self.assertEqual(set(TEST_SEAM_ALLOWLIST), names, "a stale or missing allowlist row")
        for name, reason in TEST_SEAM_ALLOWLIST.items():
            self.assertTrue(reason.strip(), name)
            self.assertTrue(name.endswith("ForTesting"), name)
        code = blank_comments(self.source)
        for name in TEST_SEAM_ALLOWLIST:
            with self.subTest(name=name):
                # its prototype and its definition, nothing else in llrawproc.c
                self.assertEqual(2, len(re.findall(r"\b" + name + r"\(", code)), name)
        callers = []
        for folder in ("platform", "src"):
            for path in sorted((REPO_ROOT / folder).rglob("*")):
                if path.suffix not in (".c", ".cpp", ".h", ".hpp", ".mm") or path == LLRAWPROC_C:
                    continue
                text = blank_comments(path.read_text(encoding="utf-8", errors="replace"))
                callers += [f"{path.relative_to(REPO_ROOT).as_posix()} {n}" for n in TEST_SEAM_ALLOWLIST if n in text]
        self.assertEqual([], callers)

    def test_every_trylock_loop_on_the_backend_mutex_ends_on_a_deadline(self) -> None:
        self.assertEqual([], unbounded_trylock_loops(self.source))
        self.assertGreaterEqual(len(TRYLOCK_LOOP_RE.findall(self.source)), 2)

    # The census catches what it is for (mutants of the real source).
    def test_a_removed_guard_is_reported(self) -> None:
        # r13 (pass 22 A2): the helper call put back to a blocking lock is reported even with its wedge guard in place
        call = "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN;"
        self.assertEqual(1, self.source.count(call))
        rows = census(self.source.replace(call, "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);"))
        self.assertTrue(any("llrpGpuPlaybackReconRetainedOutstandingCount" in u for u in unguarded(rows)), rows)

    def test_a_new_unguarded_lock_site_is_reported(self) -> None:
        added = self.source + ("\nstatic int a_new_site(void)\n{\n"
                               "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    def test_a_nested_a_non_returning_or_a_commented_guard_does_not_count(self) -> None:
        for guard in ("    if(x)\n    {\n        if(llrpGpuPlaybackReconWedged()) return 0;\n    }\n",
                      "    if(llrpGpuPlaybackReconWedged()) note_it();\n",
                      "    /* if(llrpGpuPlaybackReconWedged()) return 0; */\n",
                      "    // if(llrpGpuPlaybackReconWedged()) return 0;\n"):
            with self.subTest(guard=guard):
                added = self.source + ("\nstatic int a_new_site(void)\n{\n" + guard +
                                       "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                                       "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
                self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    def test_a_guard_after_the_lock_does_not_count(self) -> None:
        added = self.source + ("\nstatic int a_new_site(void)\n{\n"
                               "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                               "    if(llrpGpuPlaybackReconWedged()) return 0;\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    def test_a_braced_returning_guard_before_a_blocking_lock_is_still_reported(self) -> None:
        # r13 (pass 22 A2): was "counts"; a caller past the guard still waits for good in the lock below it
        added = self.source + ("\nstatic int a_new_site(int * rc_out)\n{\n"
                               "    if(llrpGpuPlaybackReconWedged())\n    {\n        if(rc_out) *rc_out = -3;\n        return 0;\n    }\n"
                               "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    def test_an_unbounded_trylock_loop_is_reported(self) -> None:
        for loop in (TRYLOCK_LOOP, "while (pthread_mutex_trylock( &g_llrawproc_gpu_recon_backend_mutex ) != 0)"):
            with self.subTest(loop=loop):
                added = self.source + ("\nstatic int a_spin(void)\n{\n    " + loop + "\n    {\n        Sleep(1);\n    }\n"
                                       "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
                self.assertEqual(1, len(unbounded_trylock_loops(added)))

    # r11 (adversary A6 on 115f56f4): a spaced lock call is still a site, and a guard block whose only return is
    # conditional is no guard.
    def test_a_spaced_lock_call_is_still_a_site(self) -> None:
        for lock in ("pthread_mutex_lock (&g_llrawproc_gpu_recon_backend_mutex);",
                     "pthread_mutex_lock( & g_llrawproc_gpu_recon_backend_mutex );"):
            with self.subTest(lock=lock):
                added = self.source + ("\nstatic int a_new_site(void)\n{\n    " + lock + "\n"
                                       "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
                self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    def test_a_guard_block_whose_return_is_conditional_does_not_count(self) -> None:
        for block in ("    if(llrpGpuPlaybackReconWedged())\n    {\n        if(flag) return 0;\n    }\n",
                      "    if(llrpGpuPlaybackReconWedged())\n    {\n        if(flag) { return 0; }\n    }\n",
                      "    if(llrpGpuPlaybackReconWedged())\n    {\n        note_it();\n    }\n"):
            with self.subTest(block=block):
                added = self.source + ("\nstatic int a_new_site(int flag)\n{\n" + block +
                                       "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                                       "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
                self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    # r11 (adversary A9 on 73f48105): a guard under #if 0, a guard that is the body of an if(0), and a parenthesized lock
    # call, each on the real retained-count site.
    def test_a_dead_or_conditional_guard_and_a_parenthesized_lock_are_reported(self) -> None:
        # r13 (pass 22 A2): the guard that matters is now the helper's own wedge exit between slices
        guard = "        if(llrpGpuPlaybackReconWedged()) return 0;\n        if(!g_llrawproc_gpu_recon_lock_slice_for_testing)\n"
        self.assertEqual(1, self.source.count(guard))
        for name, mutated in (("#if 0", self.source.replace(guard, "#if 0\n" + guard + "#endif\n")),
                              ("if (0)", self.source.replace(guard, "        if (0)\n" + guard))):
            with self.subTest(mutant=name):
                self.assertFalse(helper_leaves_on_the_wedge(mutated))
        added = self.source + ("\nstatic int a_new_site(void)\n{\n"
                               "    (pthread_mutex_lock)(&g_llrawproc_gpu_recon_backend_mutex);\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    # r11 (adversary A2 on 73f48105): the under-lock availability check reads the wedge first, so a caller that waited on
    # the lock through the wedge refuses once it gets it.
    def test_the_under_lock_availability_check_reads_the_wedge_first(self) -> None:
        code = blank_comments(self.source)
        at = code.index("static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, "
                        "const char * backend_name_override)\n{")
        body = code[at: code.index("\n}\n", at)]
        wedge = body.find("if(llrpGpuPlaybackReconWedged()) return 0;")
        self.assertGreater(wedge, 0)
        self.assertLess(wedge, body.index("g_llrawproc_fake_gpu_backend_installed"))
        self.assertLess(wedge, body.index("LoadLibrary"))

    def test_a_spaced_guard_before_a_blocking_lock_is_still_reported(self) -> None:
        # r13 (pass 22 A2): was "counts"
        added = self.source + ("\nstatic int a_new_site(void)\n{\n"
                               "    if (llrpGpuPlaybackReconWedged ()) return 0;\n"
                               "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual(["a_new_site"], [u.split(" ", 1)[1] for u in unguarded(census(added))])

    def test_a_new_site_through_the_refusing_helper_is_clean(self) -> None:
        added = self.source + ("\nstatic int a_new_site(void)\n{\n"
                               "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;\n"
                               "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n")
        self.assertEqual([], unguarded(census(added)))
        self.assertIn(("a_new_site", True), helper_sites(added))


# r21 (Grok CoS G8 on 471437e3, option b): past its yield slices the helper sleeps on the release count (WaitOnAddress),
# which every release of the backend mutex and every wedge set bumps and wakes, instead of a Sleep(1) poll that could sleep
# through a release. A release that does not wake the waiters, or a wedge set that does not, leaves an ordinary waiter
# asleep with no timeout. r21 (adversary 48141834:A3): no release is exempt, the helper's give-back included.
WAKE = "llrawproc_gpu_recon_wake_waiters();"
UNLOCK_RE = re.compile(r"\bpthread_mutex_unlock" + CALLEE_CLOSE + r"\(\s*\(*\s*&\s*g_llrawproc_gpu_recon_backend_mutex\s*\)*\s*\)\s*\)*\s*;")
# r21 (adversary a60c26df:A1): a loader call (GetModuleHandle, GetProcAddress, LoadLibrary) takes the loader lock, which a
# probe stuck inside a DLL load holds, so it counts as a lock here; so does the resolver that makes those calls.
LOCK_TAKING_RE = re.compile(r"\b(Acquire\w*SRWLock\w*|EnterCriticalSection|pthread_mutex_(?:lock|timedlock)|pthread_cond_\w+|"
                            r"WaitFor\w+|SleepConditionVariable\w*|Sleep\w*|GetModuleHandle\w*|GetProcAddress|LoadLibrary\w*|"
                            r"llrawproc_gpu_recon_address_wait)" + CALLEE_CLOSE + r"\(")


def unlocks_without_a_wake(source: str):
    """Lines of each release of the backend mutex whose next statement is not the wake."""
    code = blank_if0(blank_comments(source))
    missing = []
    for m in UNLOCK_RE.finditer(code):
        following = code[m.end():].lstrip()
        if not following.startswith(WAKE):
            missing.append(code.count("\n", 0, m.start()) + 1)
    return missing


def function_body(code: str, signature: str) -> str:
    at = code.find(signature)
    return "" if at < 0 else code[at: code.index("\n}\n", at)]


class BackendLockReleaseWakeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")

    def test_every_release_of_the_backend_mutex_wakes_the_waiters(self) -> None:
        self.assertEqual([], unlocks_without_a_wake(self.source))
        # the count is real: the app's releases are many and each one is followed by the wake
        self.assertGreaterEqual(len(UNLOCK_RE.findall(blank_if0(blank_comments(self.source)))), 20)

    def test_a_release_without_its_wake_is_reported(self) -> None:
        code = self.source
        site = "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    " + WAKE + "\n"
        self.assertGreaterEqual(code.count(site), 10)
        for name, mutated in (("dropped", code.replace(site, "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n", 1)),
                              ("commented", code.replace(site, "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                                                               "    /* " + WAKE + " */\n", 1)),
                              ("under #if 0", code.replace(site, "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                                                                 "#if 0\n    " + WAKE + "\n#endif\n", 1)),
                              ("a new bare release", code + "\nstatic void a_release(void)\n{\n"
                                                            "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n}\n")):
            with self.subTest(mutant=name):
                self.assertNotEqual(code, mutated)
                self.assertEqual(1, len(unlocks_without_a_wake(mutated)))

    def test_the_wedge_set_wakes_the_waiters(self) -> None:
        code = blank_if0(blank_comments(self.source))
        body = function_body(code, "void llrpGpuPlaybackReconSetWedged(int wedged)\n{")
        self.assertIn("InterlockedExchange(&g_llrawproc_gpu_recon_wedged, wedged ? 1 : 0);", body)
        self.assertIn("if(wedged) " + WAKE, body)
        self.assertLess(body.index("InterlockedExchange(&g_llrawproc_gpu_recon_wedged"), body.index(WAKE))

    def test_past_the_yield_slices_the_helper_waits_for_a_release_and_never_sleeps(self) -> None:
        body = helper_body(self.source)
        self.assertNotRegex(body, r"\bSleep\w*\s*\(")
        self.assertIn("if(slice < LLRAWPROC_GPU_RECON_LOCK_YIELD_SLICES) SwitchToThread();", body)
        self.assertIn("else llrawproc_gpu_recon_wait_for_release(released);", body)
        # the release count is read before the attempt, so a release between the attempt and the wait is not lost
        read = body.index("const LONG released = InterlockedCompareExchange(&g_llrawproc_gpu_recon_release_epoch, 0, 0);")
        self.assertLess(read, body.index("llrawproc_gpu_recon_lock_slice(slice) == 0"))
        code = blank_if0(blank_comments(self.source))
        wait = function_body(code, "static void llrawproc_gpu_recon_wait_for_release(LONG released)\n{")
        flat = " ".join(wait.split())
        # one WaitOnAddress on the release count against the value read before the attempt (it compares atomically with the
        # sleep), after a wedge read, with the computed timeout
        self.assertIn("LONG compare = released;", flat)
        self.assertIn("if(llrpGpuPlaybackReconWedged()) return;", flat)
        self.assertIn("timeout = llrawproc_gpu_recon_wait_timeout_ms();", flat)
        self.assertIn("(volatile VOID *)&g_llrawproc_gpu_recon_release_epoch, &compare, sizeof(compare), timeout);", flat)
        wake = function_body(code, "static void llrawproc_gpu_recon_wake_waiters(void)\n{")
        self.assertLess(wake.index("InterlockedIncrement(&g_llrawproc_gpu_recon_release_epoch);"),
                        wake.index("(PVOID)&g_llrawproc_gpu_recon_release_epoch"))
        for wall in ("pthread_cond_timedwait", "pthread_mutex_timedlock", "clock_gettime", "GetSystemTime", "time("):
            with self.subTest(wall=wall):
                self.assertNotIn(wall, wait)
        # r21 (48141834:A1): an ordinary waiter has no timeout; a probe thread sleeps at most what is left of its deadline
        timeout = function_body(code, "static DWORD llrawproc_gpu_recon_wait_timeout_ms(void)\n{")
        self.assertIn("if(g_llrawproc_gpu_recon_probe_deadline_qpc == 0) return INFINITE;", timeout)
        self.assertIn("left = g_llrawproc_gpu_recon_probe_deadline_qpc - now.QuadPart;", timeout)
        self.assertIn("if(left <= 0) return 0;", timeout)
        self.assertNotRegex(timeout, r"\b(GetSystemTime|time\(|clock_gettime|GetTickCount)")

    def test_the_wake_path_takes_no_lock(self) -> None:
        # r21 (adversary 48141834:A2): the GUI thread sets the wedge; an SRW gate in the wake let a waiter descheduled inside
        # it hold the GUI up. Neither the wake nor the setter around it may take a lock or wait.
        code = blank_if0(blank_comments(self.source))
        for signature in ("static void llrawproc_gpu_recon_wake_waiters(void)\n{",
                          "void llrpGpuPlaybackReconSetWedged(int wedged)\n{"):
            with self.subTest(function=signature.split("(")[0]):
                body = function_body(code, signature)
                self.assertTrue(body, signature)
                self.assertIsNone(LOCK_TAKING_RE.search(body), body)
        # a60c26df:A1: the loader lookups run once at process start, and the wake reads only their published result;
        # advisory a60c26df:A10: once resolved, the wake always calls WakeByAddressAll on the release count
        wake = " ".join(function_body(code, "static void llrawproc_gpu_recon_wake_waiters(void)\n{").split())
        self.assertIn("if(InterlockedCompareExchange(&g_llrawproc_gpu_recon_address_wait_state, 0, 0) == 1) "
                      "((llrawproc_wake_by_address_fn)InterlockedCompareExchangePointer(&g_llrawproc_gpu_recon_wake_by_address, "
                      "NULL, NULL))( (PVOID)&g_llrawproc_gpu_recon_release_epoch);", wake)
        self.assertIn("__attribute__((constructor)) static void llrawproc_gpu_recon_resolve_address_wait_at_start(void)\n{\n"
                      "    (void)llrawproc_gpu_recon_address_wait();\n}", code)
        timeout = function_body(code, "static DWORD llrawproc_gpu_recon_wait_timeout_ms(void)\n{")
        self.assertIn("left = left * 1000 / freq.QuadPart;", timeout)   # a60c26df:A3: rounded down, never past the deadline
        # a lookup put back on the wake path is reported
        lookup = function_body(code, "static void llrawproc_gpu_recon_wake_waiters(void)\n{").replace(
            "InterlockedIncrement(", "(void)GetProcAddress(GetModuleHandleW(L\"kernelbase.dll\"), \"WakeByAddressAll\");\n    InterlockedIncrement(", 1)
        self.assertIsNotNone(LOCK_TAKING_RE.search(lookup))
        wake_at = code.index("static void llrawproc_gpu_recon_wake_waiters(void)\n{")
        gate = code[:wake_at] + "static void llrawproc_gpu_recon_wake_waiters(void)\n{\n    AcquireSRWLockExclusive(&g_gate);\n" + \
            code[wake_at + len("static void llrawproc_gpu_recon_wake_waiters(void)\n{\n"):]
        self.assertIsNotNone(LOCK_TAKING_RE.search(function_body(gate, "static void llrawproc_gpu_recon_wake_waiters(void)\n{")))

    def test_a_sleep_poll_put_back_is_reported(self) -> None:
        wait_call = "            else llrawproc_gpu_recon_wait_for_release(released);\n"
        self.assertEqual(1, self.source.count(wait_call))
        mutated = self.source.replace(wait_call, "            else Sleep(1);\n")
        self.assertRegex(helper_body(mutated), r"\bSleep\w*\s*\(")


if __name__ == "__main__":
    unittest.main()
