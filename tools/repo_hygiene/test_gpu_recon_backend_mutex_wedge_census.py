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


def split_top_level(expr: str, op: str):
    """expr split on op where op sits outside every parenthesis."""
    parts, depth, start, i = [], 0, 0, 0
    while i < len(expr):
        c = expr[i]
        depth += c == "("
        depth -= c == ")"
        if depth == 0 and expr.startswith(op, i):
            parts.append(expr[start:i])
            i += len(op)
            start = i
            continue
        i += 1
    parts.append(expr[start:])
    return parts


def const_value(expr: str):
    """PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 (#962 A8): True or False when a C condition (or an #if expression) has a
    constant truth value whatever its unknown names hold: `0`, `(0)`, `0 && x`, `!1`, `false`, `1 || x`. None when it
    depends on something the census cannot evaluate (a name, a call, defined(...))."""
    e = expr.strip()
    while e.startswith("(") and e.endswith(")"):
        depth = 0
        for i, c in enumerate(e):
            depth += c == "("
            depth -= c == ")"
            if depth == 0:
                break
        if i != len(e) - 1:
            break
        e = e[1:-1].strip()
    for op, absorbing in (("||", True), ("&&", False)):
        parts = split_top_level(e, op)
        if len(parts) > 1:
            values = [const_value(p) for p in parts]
            if absorbing in values:
                return absorbing
            return (not absorbing) if all(v is (not absorbing) for v in values) else None
    if e.startswith("!") and not e.startswith("!="):
        inner = const_value(e[1:])
        return None if inner is None else not inner
    m = re.fullmatch(r"(0[xX][0-9a-fA-F]+|[0-9]+)[uUlL]*", e)
    if m:
        return int(m.group(1), 16 if m.group(1)[1:2] in ("x", "X") else 10) != 0
    if e in ("false", "FALSE"):
        return False
    if e in ("true", "TRUE"):
        return True
    return None


def blank_if0(code: str) -> str:
    """r11 (adversary A9 on 73f48105): code under `#if 0` never runs, so a guard there is no guard. Blanks each region of a
    conditional whose branch can never be taken, nesting counted, newlines kept. PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1
    (#962 A8): not only the spelling `#if 0` but every constant-false expression (`#if (0)`, `#if 0 && X`, `#if !1`, `#elif 0`)
    and an #else/#elif after a constant-true branch. A branch whose condition the census cannot evaluate stays live."""
    out = list(code)
    offset = 0
    stack = []          # per open conditional: [parent_live, a constant-true branch already taken, this branch live]
    live = True
    for line in code.split("\n"):
        directive = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", line)
        kind = directive.group(1) if directive else None
        blank = not live
        if kind in ("if", "ifdef", "ifndef"):
            value = const_value(directive.group(2)) if kind == "if" else None
            stack.append([live, value is True, live and value is not False])
            live = stack[-1][2]
        elif kind == "elif" and stack:
            value = const_value(directive.group(2))
            frame = stack[-1]
            frame[2] = frame[0] and not frame[1] and value is not False
            frame[1] = frame[1] or value is True
            live = frame[2]
            blank = not frame[0]
        elif kind == "else" and stack:
            frame = stack[-1]
            frame[2] = frame[0] and not frame[1]
            live = frame[2]
            blank = not frame[0]
        elif kind == "endif" and stack:
            live = stack.pop()[0]
            blank = blank or not live
        if blank:
            for k in range(offset, offset + len(line)):
                out[k] = " "
        offset += len(line) + 1
    return "".join(out)


# PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 (#962 adversary pass 21 A8): the census reads the unit the way the compiler does
# for every name it cares about. Grouping parentheses around one of them are dropped, a macro defined in the unit that names one
# (or pastes tokens) is expanded, and every mention of the mutex the census cannot classify is a row of its own (UNRESOLVED).
SENSITIVE_NAMES = ("pthread_mutex_lock", "pthread_mutex_trylock", "pthread_mutex_unlock", "pthread_mutex_timedlock",
                   "g_llrawproc_gpu_recon_backend_mutex", "llrawproc_gpu_recon_lock_unless_wedged",
                   "llrpGpuPlaybackReconWedged", "GetTickCount64")
MUTEX = "g_llrawproc_gpu_recon_backend_mutex"
IDENT_RE = re.compile(r"[A-Za-z_]\w*")
DEFINE_RE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)(\([^)\n]*\))?((?:[^\n\\]|\\[^\n]|\\\n)*)", re.MULTILINE)
DIRECTIVE_LINE_RE = re.compile(r"^[ \t]*#(?:[^\n\\]|\\[^\n]|\\\n)*", re.MULTILINE)
GROUPED_NAME_RE = re.compile(r"\(\s*(&\s*)?(" + "|".join(SENSITIVE_NAMES) + r")\s*\)")


def blank_span(text: str) -> str:
    return "".join("\n" if c == "\n" else " " for c in text)


def unit_macros(code: str):
    """{name: (params or None, body)} for every #define in the code (continuations joined)."""
    macros = {}
    for m in DEFINE_RE.finditer(code):
        params = None
        if m.group(2) is not None:
            params = [p.strip() for p in m.group(2)[1:-1].split(",") if p.strip()]
        macros[m.group(1)] = (params, " ".join(m.group(3).replace("\\\n", " ").split()))
    return macros


def sensitive_macros(macros):
    """The macros whose expansion can name a census name: the body names one, pastes tokens, or uses such a macro."""
    found = {n for n, (_, body) in macros.items()
             if "##" in body or set(IDENT_RE.findall(body)) & set(SENSITIVE_NAMES)}
    while True:
        more = {n for n, (_, body) in macros.items() if n not in found and set(IDENT_RE.findall(body)) & found}
        if not more:
            return found
        found |= more


def call_arguments(text: str, open_at: int):
    """(arguments, index after the closing parenthesis) of the call whose '(' is at open_at, or None when unbalanced."""
    depth, start, args = 0, open_at + 1, []
    for i in range(open_at, len(text)):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                args.append(text[start:i])
                return [a.strip() for a in args] if any(a.strip() for a in args) or len(args) > 1 else [], i + 1
        elif c == "," and depth == 1:
            args.append(text[start:i])
            start = i + 1
    return None


def substitute(params, body: str, args) -> str:
    """The body with each parameter replaced by its argument, `#p` made a string and `a ## b` pasted."""
    values = dict(zip(params, args))
    body = re.sub(r"#\s*([A-Za-z_]\w*)(?!\s*#)", lambda m: '"' + values[m.group(1)] + '"' if m.group(1) in values else m.group(0), body)
    pieces = re.split(r"\s*##\s*", body)
    swapped = [IDENT_RE.sub(lambda m: values.get(m.group(0), m.group(0)), piece) for piece in pieces]
    return "".join(swapped)


def expand_sensitive_macros(code: str, macros, names, depth: int = 0) -> str:
    """Every use of a macro in `names` replaced by its expansion (rescanned), the newlines of the use kept after it."""
    if not names or depth > 16:
        return code
    out, at = [], 0
    for m in re.finditer(r"\b(" + "|".join(map(re.escape, sorted(names))) + r")\b", code):
        if m.start() < at:
            continue
        params, body = macros[m.group(1)]
        end = m.end()
        if params is None:
            expansion = body
        else:
            rest = code[end:]
            open_at = end + (len(rest) - len(rest.lstrip()))
            if open_at >= len(code) or code[open_at] != "(":
                continue
            parsed = call_arguments(code, open_at)
            if parsed is None:
                continue
            args, end = parsed
            expansion = substitute(params, body, args)
        expansion = expand_sensitive_macros(expansion, macros, names - {m.group(1)}, depth + 1)
        out.append(code[at:m.start()])
        out.append(expansion + "\n" * code.count("\n", m.start(), end))
        at = end
    out.append(code[at:])
    return "".join(out)


def drop_grouping_parens(code: str) -> str:
    """`((pthread_mutex_lock))(&m)`, `pthread_mutex_lock((&m))` and `&(m)` read as the plain spelling: a parenthesis pair that
    holds only a census name (or `&name`) and is no call's own argument list goes, newlines kept."""
    def drop(m):
        before = code[:m.start()].rstrip()
        if before and (before[-1].isalnum() or before[-1] in "_)]"):
            return m.group(0)   # a call's own argument list, `f (&m)` too
        return (m.group(1) or "").strip() + m.group(2) + "\n" * m.group(0).count("\n")

    while True:
        changed = GROUPED_NAME_RE.sub(drop, code)
        if changed == code:
            return code
        code = changed


@functools.lru_cache(maxsize=8)   # census, helper_sites, the helper and the loop scan each read the same view of one source
def census_view(source: str) -> str:
    """The unit as the census reads it: comments and dead conditional regions blanked, the macros that can name a census name
    expanded, every preprocessor line blanked, grouping parentheses around a census name dropped. Line numbers are kept."""
    code = blank_if0(blank_comments(source))
    macros = unit_macros(code)
    code = DIRECTIVE_LINE_RE.sub(lambda m: blank_span(m.group(0)), code)
    code = expand_sensitive_macros(code, macros, sensitive_macros(macros))
    return drop_grouping_parens(code)


def block_heads(code: str, body_start: int, at: int):
    """The head of each block still open at offset at, from the function body (body_start, its '{') inwards: 'for(;;)',
    'if(<cond>)', 'while(<cond>)', 'else', 'do', or the raw text before the brace."""
    opens = []
    for i in range(body_start, at):
        if code[i] == "{":
            opens.append(i)
        elif code[i] == "}" and opens:
            opens.pop()
    heads = []
    for brace in opens[1:]:
        before = code[:brace].rstrip()
        if before.endswith(")"):
            depth, i = 0, len(before) - 1
            while i >= 0:
                depth += before[i] == ")"
                depth -= before[i] == "("
                if depth == 0:
                    break
                i -= 1
            keyword = re.search(r"(\w+)\s*$", before[:i])
            heads.append((keyword.group(1) if keyword else "") + "(" + " ".join(before[i + 1:-1].split()) + ")")
        else:
            word = re.search(r"(\w+)\s*$", before)
            heads.append(word.group(1) if word else before[-20:])
    return heads


def head_is_dead(head: str) -> bool:
    """A block head that never runs its block: an if/while whose condition is constant false."""
    m = re.fullmatch(r"(if|while)\((.*)\)", head)
    return bool(m) and const_value(m.group(2)) is False


def statement_is_live(code: str, at: int) -> bool:
    """The statement at offset at stands on its own (not the body of a brace-less if/else/while/for) and no block around it,
    inside its column-0 function, has a constant-false head."""
    found = enclosing_function(code, at)
    if found is None or not guard_is_a_statement_of_its_own(code, at):
        return False
    return not any(head_is_dead(h) for h in block_heads(code, found[1], at))


def compact(text: str) -> str:
    return re.sub(r"\s+", "", text)


DECLARED_MUTEX_RE = re.compile(r"\bpthread_mutex_t\s+([A-Za-z_]\w*)\s*=")
ACQUIRE_CALL_RE = re.compile(r"\bpthread_mutex_(lock|trylock|timedlock)" + r"\s*(?:\)\s*)*" + r"\(")
MUTEX_DEFINITION = "staticpthread_mutex_t" + MUTEX + "=PTHREAD_MUTEX_INITIALIZER;"


def unresolved_mutex_uses(code: str):
    """(line, function, what) for each use the census cannot classify, in a census_view: every mention of the backend mutex
    that is not its definition or the plain `&mutex` argument of pthread_mutex_lock / trylock / unlock; every trylock of it
    that is not one of the shapes below; and every acquisition whose argument is not `&<a pthread_mutex_t of this unit>` or
    `&<object>-><member>` (a mutex reached through a name the unit cannot see may be this one)."""
    rows = []

    def row(at, what):
        found = enclosing_function(code, at)
        rows.append((code.count("\n", 0, at) + 1, found[0] if found else "<no column-0 function>", what))

    declared = set(DECLARED_MUTEX_RE.findall(code))
    for m in ACQUIRE_CALL_RE.finditer(code):
        parsed = call_arguments(code, m.end() - 1)
        arg = compact(parsed[0][0]) if parsed and parsed[0] else ""
        ok = re.fullmatch(r"&([A-Za-z_]\w*)", arg) and arg[1:] in declared
        ok = ok or re.fullmatch(r"&[A-Za-z_]\w*(?:->|\.)[A-Za-z_]\w*", arg)
        if not ok:
            row(m.start(), "acquisition of an unresolved mutex: " + (arg or "?"))
    for m in re.finditer(r"\b" + MUTEX + r"\b", code):
        line_start = code.rfind("\n", 0, m.start()) + 1
        line_end = code.find("\n", m.end())
        if compact(code[line_start: line_end if line_end >= 0 else len(code)]) == MUTEX_DEFINITION:
            continue
        call = re.search(r"\bpthread_mutex_(lock|trylock|unlock)\s*(?:\)\s*)*\(\s*&\s*$", code[max(0, m.start() - 120): m.start()])
        if not call or not re.match(r"\s*\)", code[m.end():]):
            row(m.start(), "a use of the mutex the census cannot classify")
            continue
        if call.group(1) != "trylock":
            continue
        stmt_start = max(code.rfind(c, 0, m.start()) for c in ";{}") + 1
        before = compact(code[stmt_start: m.start()])
        after = compact(code[m.end(): m.end() + 16])
        found = enclosing_function(code, m.start())
        shapes = (before == "returnpthread_mutex_trylock(&" and after.startswith(");") and found is not None
                  and found[0] == "llrawproc_gpu_recon_lock_slice",
                  before == "while(pthread_mutex_trylock(&" and after.startswith(")!=0)"),
                  re.fullmatch(r"[A-Za-z_]\w*=pthread_mutex_trylock\(&", before) is not None and after.startswith(")==0;"),
                  before == "if(pthread_mutex_trylock(&" and after.startswith(")==0)"))
        if not any(shapes):
            row(m.start(), "a trylock of the mutex in a shape the census cannot classify")
    return rows


def releases_without_a_live_acquisition(code: str):
    """(line, function) of the first release in each function that releases the backend mutex but takes it nowhere live: no
    blocking lock, no trylock and no live refusing helper call (the helper itself gives back a slice it won). A function whose
    acquisition was made dormant (`#if (0)`, `if (0)`) is reported here even when it is not on MUST_BE_GUARDED."""
    acquiring, first_release = set(), {}
    for m in re.finditer(r"\bpthread_mutex_(lock|trylock)\s*\(\s*&\s*" + MUTEX + r"\s*\)", code):
        found = enclosing_function(code, m.start())
        if found:
            acquiring.add(found[0])
    for m in HELPER_REFUSING_CALL_RE.finditer(code):
        found = enclosing_function(code, m.start())
        if found and statement_is_live(code, m.start()) and guard_leaves(code, m.end()):
            acquiring.add(found[0])
    for m in re.finditer(r"\bpthread_mutex_unlock\s*\(\s*&\s*" + MUTEX + r"\s*\)", code):
        found = enclosing_function(code, m.start())
        name = found[0] if found else "<no column-0 function>"
        first_release.setdefault(name, code.count("\n", 0, m.start()) + 1)
    return [(line, name) for name, line in first_release.items() if name not in acquiring and name != HELPER]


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
    the test seams every blocking lock is UNGUARDED, and the app takes the mutex through HELPER instead.
    PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 (#962 A8): the census reads census_view (grouping parentheses dropped, the unit's
    macros expanded, every constant-false #if region blanked), and fails closed: a use of the mutex it cannot classify, an
    acquisition of a mutex it cannot name, and a function that releases the mutex with no live acquisition are each an
    UNRESOLVED row."""
    code = census_view(source)
    rows = []
    for m in LOCK_RE.finditer(code):
        line = code.count("\n", 0, m.start()) + 1
        found = enclosing_function(code, m.start())
        if found is None:
            rows.append((line, "<no column-0 function>", "UNGUARDED"))
            continue
        name = found[0]
        rows.append((line, name, "allowlisted" if name in TEST_SEAM_ALLOWLIST else "UNGUARDED"))
    rows += [(line, name, "UNRESOLVED") for line, name, _ in unresolved_mutex_uses(code)]
    rows += [(line, name, "UNRESOLVED") for line, name in releases_without_a_live_acquisition(code)]
    return rows


def helper_body(source: str) -> str:
    """The helper's body in census_view (comments and dead #if regions blanked), or '' when it is missing."""
    code = census_view(source)
    at = code.find("static int " + HELPER + "(void)\n{")
    if at < 0:
        return ""
    return code[at: code.index("\n}\n", at)]


def helper_leaves_on_the_wedge(source: str) -> bool:
    """The helper's loop reads the wedge between slices and gives up with 0: a statement of its own that returns, directly in
    the helper's for(;;) block (#962 A8: inside an `if (0) { }` or any other block of its own it may never run)."""
    body = helper_body(source)
    return any(guard_is_a_statement_of_its_own(body, m.start()) and block_heads(body, body.index("{"), m.start()) == ["for(;;)"]
               for m in HELPER_WEDGE_EXIT_RE.finditer(body))


def helper_sites(source: str):
    """(function, refuses) for every call of the helper outside its own body: refuses is True when the call is the
    condition of an `if(!helper())` whose statement returns, so no caller goes on without the mutex. #962 A8: and that `if`
    is live, a statement of its own under no constant-false block head (`if (0)` above it, braced or not, is no refusal)."""
    code = census_view(source)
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
        rows.append((name, refusing is not None and statement_is_live(code, refusing.start())
                     and guard_leaves(code, refusing.end())))
    return rows


BOUNDED_EXIT_RE = re.compile(r"if\(GetTickCount64\(\)>=deadline(?:\|\|llrpGpuPlaybackReconWedged\(\))?\)return-?[0-9]+;")


def unbounded_trylock_loops(source: str):
    """Lines of trylock loops that are not bounded. #962 A8: a loop is bounded only when it has a braced body whose FIRST
    statement is the live deadline exit `if(GetTickCount64() >= deadline[ || llrpGpuPlaybackReconWedged()]) return <n>;` (no
    `0 &&`, no `if (0) { }` around it, not under #if 0) and its function sets `const ULONGLONG deadline = GetTickCount64() + ...`
    before the loop. A trylock loop in any other shape is an UNRESOLVED census row (see unresolved_mutex_uses)."""
    code = census_view(source)
    bad = []
    for m in TRYLOCK_LOOP_RE.finditer(code):
        line = code.count("\n", 0, m.start()) + 1
        rest = code[m.end():]
        open_at = m.end() + len(rest) - len(rest.lstrip())
        found = enclosing_function(code, m.start())
        if open_at >= len(code) or code[open_at] != "{" or found is None:
            bad.append(line)
            continue
        first = code[open_at + 1: code.find(";", open_at) + 1]
        sets_deadline = "constULONGLONGdeadline=GetTickCount64()+" in compact(code[found[1]: m.start()])
        if not (BOUNDED_EXIT_RE.fullmatch(compact(first)) and sets_deadline):
            bad.append(line)
    return bad


def unguarded(rows):
    return [f"llrawproc.c:{line} {name}" for line, name, verdict in rows if verdict in ("UNGUARDED", "UNRESOLVED")]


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


def detach_seam_passed(text: str) -> bool:
    """The file's one bounded-wait worker detaches through detachOrKeep with its test seam passed (r15 Grok G9), as a
    statement whose result is discarded: the caller waits on its shared state whether the worker was detached or kept
    (r15 adversary pass 27 A10: a caller that returned early on a kept worker dropped its answer). r15 A10 too: #if 0
    is blanked, and the file holds no other detachOrKeep(worker ...) call, so a live call without the seam beside a dead
    one with it is RED."""
    code = blank_if0(blank_comments(text))
    seamed = re.findall(r"\(\s*void\s*\)\s*detachOrKeep\s*\(\s*worker\s*,\s*g_beforeDetachForTesting\s*\.\s*load\s*\("
                        r"\s*\)\s*\)\s*;", code)
    return len(seamed) == 1 and len(re.findall(r"\bdetachOrKeep\b", code)) == 1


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
    (seam create, late load, exports resolved late, before create, late create, late ABI call) remain."""
    code = blank_if0(blank_comments(llrawproc))
    at = code.index("static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, const char * backend_name_override)\n{")
    body = code[at: code.index("\n}\n", at)]
    problems = []
    abandons = 0
    for m in re.finditer(r"if\(\s*llrpGpuPlaybackReconWedged\(\)\s*\)\s*\{([^{}]*)\}", body):
        block = m.group(1)
        if LOADER_TEARDOWN_RE.search(block):
            problems.append("wedged branch tears down: " + " ".join(block.split()))
        if re.search(r"\bllrawproc_gpu_export_backend_abandon\(g\);", block):
            abandons += 1
    if abandons < 6:
        problems.append(f"{abandons} wedged abandons in the loader, 6 expected")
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

    def test_no_bounded_wait_worker_detaches_a_temporary_thread(self) -> None:
        # r14 (adversary pass 25 A1 on 471437e3): the probe (whose stuck create holds this mutex) and the card read ran on
        # `std::thread(...).detach()`. A detach that threw left the temporary joinable, and its destructor called std::terminate
        # in the unwind before the catch. Each worker is now a heap handle passed to detachOrKeep, which keeps it on a failure.
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            with self.subTest(file=rel):
                text = blank_comments((REPO_ROOT / rel).read_text(encoding="utf-8"))
                self.assertIsNone(re.search(r"\)\s*\.\s*detach\s*\(\s*\)", text))
                self.assertEqual(1, len(re.findall(r"=\s*new\s+std::thread\s*\(", text)))
                self.assertEqual(1, len(re.findall(r"\bdetachOrKeep\s*\(\s*worker\b", text)))
        helper = blank_comments((REPO_ROOT / "platform" / "qt" / "DetachedThread.h").read_text(encoding="utf-8"))
        caught = helper.index("catch( const std::system_error & )")
        self.assertLess(helper.index("worker->detach();"), caught)
        self.assertLess(caught, helper.index("return false;"))
        self.assertLess(helper.index("return false;"), helper.index("delete worker;"))

    def test_each_bounded_wait_worker_passes_its_failed_detach_seam(self) -> None:
        # r15 (Grok G9 on 457da1a1): the behavioral rows (AProbeThreadWhoseDetachFailsStillAnswersTheStart and
        # ACardReadWhoseDetachFailsStillAnswersAndItsSeamFired) count the seam's calls; this pins the call shape too, so a
        # site that drops the seam reads RED here before any build.
        for rel in ("platform/qt/PlaybackBackend.cpp", "platform/qt/GpuCardIdentity.cpp"):
            with self.subTest(file=rel):
                text = (REPO_ROOT / rel).read_text(encoding="utf-8")
                self.assertTrue(detach_seam_passed(text))
                self.assertIn("void setBeforeDetachForTesting(", " ".join(text.replace("( ", "(").split()))

    def test_a_dropped_or_commented_detach_seam_is_reported(self) -> None:
        for rel, call in (("platform/qt/PlaybackBackend.cpp", "detachOrKeep( worker, g_beforeDetachForTesting.load() )"),
                          ("platform/qt/GpuCardIdentity.cpp", "detachOrKeep(worker, g_beforeDetachForTesting.load())")):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertEqual(1, text.count(call), rel)
            # r15 (adversary pass 27 A10 on aa73021f): a live call without the seam beside a dead one with it, and a kept
            # worker whose caller returns instead of waiting on its answer
            live_and_dead = text.replace("(void)" + call, "(void)detachOrKeep(worker);\n#if 0\n    (void)" + call + ";\n#endif\n")
            returns_early = text.replace("(void)" + call, "if( !" + call + " ) return {}")
            self.assertNotEqual(text, live_and_dead, rel)
            for name, mutated in (("dropped", text.replace(call, "detachOrKeep(worker)")),
                                  ("nullptr", text.replace(call, "detachOrKeep(worker, nullptr)")),
                                  ("commented", text.replace(call, "detachOrKeep(worker /* , g_beforeDetachForTesting.load() */)")),
                                  ("live beside #if 0", live_and_dead),
                                  ("returns on a kept worker", returns_early)):
                with self.subTest(file=rel, mutant=name):
                    self.assertFalse(detach_seam_passed(mutated))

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


# PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 (#962 adversary pass 21 A8): every census verdict in one list, so a mutation that
# hides a blocking acquisition, makes a guard dormant or makes a trylock loop's deadline dead reads RED here whichever part of
# the census should have caught it. [] on the real source.
def wedge_census_findings(source: str):
    findings = list(unguarded(census(source)))
    refusing = {}
    for name, refuses in helper_sites(source):
        refusing.setdefault(name, set()).add(refuses)
        if not refuses:
            findings.append("helper call does not refuse: " + name)
    findings += ["no live refusing helper call in " + n for n in MUST_BE_GUARDED if refusing.get(n) != {True}]
    if not helper_leaves_on_the_wedge(source):
        findings.append("the helper never leaves on the wedge")
    findings += ["unbounded trylock loop at llrawproc.c:%d" % line for line in unbounded_trylock_loops(source)]
    return findings


A8_MUTEX = "g_llrawproc_gpu_recon_backend_mutex"
A8_RETAINED_CALL = "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN;"
A8_HELPER_EXIT = "        if(llrpGpuPlaybackReconWedged()) return 0;\n        if(!g_llrawproc_gpu_recon_lock_slice_for_testing)\n"
A8_DEADLINE = "if(GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged()) return 0;"


def a8_new_site(body: str, prelude: str = "") -> str:
    """A function appended to the unit that takes and releases the backend mutex as `body` says."""
    return (prelude + "\nstatic int a8_new_site(void)\n{\n" + body +
            "    pthread_mutex_unlock(&" + A8_MUTEX + ");\n    llrawproc_gpu_recon_wake_waiters();\n    return 0;\n}\n")


def a8_mutants(source: str):
    """(name, mutated source) for every A8 variant and its class siblings; each one must read RED."""
    lock = "pthread_mutex_lock(&" + A8_MUTEX + ");\n"
    spin = "    {\n        Sleep(1);\n    }\n"
    rows = [
        # (a) a dormant guard: the retained-count refusing call or the helper's own wedge exit never runs
        ("retained call under if (0) at its indent", source.replace(A8_RETAINED_CALL, "    if (0)\n" + A8_RETAINED_CALL, 1)),
        ("retained call under if (0) braced", source.replace(A8_RETAINED_CALL, "    if (0) {\n" + A8_RETAINED_CALL + "\n    }", 1)),
        ("retained call under #if (0) after (void)0;",
         source.replace(A8_RETAINED_CALL, "    (void)0;\n#if (0)\n" + A8_RETAINED_CALL + "\n#endif", 1)),
        ("retained call under #if 0 after (void)0;",
         source.replace(A8_RETAINED_CALL, "    (void)0;\n#if 0\n" + A8_RETAINED_CALL + "\n#endif", 1)),
        ("retained call under #if 0 && X", source.replace(A8_RETAINED_CALL, "    (void)0;\n#if 0 && defined(_WIN32)\n" +
                                                          A8_RETAINED_CALL + "\n#endif", 1)),
        ("retained call under if (0 && x)", source.replace(A8_RETAINED_CALL, "    if (0 && x) {\n" + A8_RETAINED_CALL + "\n    }", 1)),
        ("new site's refusing call under #if (0)", source + a8_new_site(
            "    (void)0;\n#if (0)\n    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;\n#endif\n")),
        ("new site's refusing call under if (0) braced", source + a8_new_site(
            "    if (0) {\n        if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;\n    }\n")),
        ("helper exit under #if (0) after (void)0;",
         source.replace(A8_HELPER_EXIT, "        (void)0;\n#if (0)\n" + A8_HELPER_EXIT.split("\n")[0] + "\n#endif\n" +
                        A8_HELPER_EXIT.split("\n")[1] + "\n", 1)),
        ("helper exit under if (0) braced",
         source.replace(A8_HELPER_EXIT, "        if (0) {\n" + A8_HELPER_EXIT.split("\n")[0] + "\n        }\n" +
                        A8_HELPER_EXIT.split("\n")[1] + "\n", 1)),
        # (b) grouping parentheses around the callee or the argument
        ("((pthread_mutex_lock))(&M)", source + a8_new_site("    ((pthread_mutex_lock))(&" + A8_MUTEX + ");\n")),
        ("pthread_mutex_lock((&M))", source + a8_new_site("    pthread_mutex_lock((&" + A8_MUTEX + "));\n")),
        ("pthread_mutex_lock(&(M))", source + a8_new_site("    pthread_mutex_lock(&(" + A8_MUTEX + "));\n")),
        # (c) a macro defined in the unit, or one the unit cannot see
        ("RECON_LOCK(m) defined in the unit", source + a8_new_site("    RECON_LOCK(&" + A8_MUTEX + ");\n",
                                                                   "\n#define RECON_LOCK(m) pthread_mutex_lock(m)\n")),
        ("multi-line RECON_LOCK(m)", source + a8_new_site("    RECON_LOCK(&" + A8_MUTEX + ");\n",
                                                          "\n#define RECON_LOCK(m) \\\n    pthread_mutex_lock(m)\n")),
        ("object-like callee macro", source + a8_new_site("    RECON_LOCK_FN(&" + A8_MUTEX + ");\n",
                                                          "\n#define RECON_LOCK_FN pthread_mutex_lock\n")),
        ("object-like mutex macro", source + a8_new_site("    pthread_mutex_lock(&THE_RECON_MUTEX);\n",
                                                         "\n#define THE_RECON_MUTEX " + A8_MUTEX + "\n")),
        ("token-pasted callee", source + a8_new_site("    RECON_VIA(lock, &" + A8_MUTEX + ");\n",
                                                     "\n#define RECON_VIA(op, m) pthread_mutex_##op(m)\n")),
        ("RECON_LOCK(m) the unit cannot see", source + a8_new_site("    RECON_LOCK(&" + A8_MUTEX + ");\n")),
        ("a mutex alias the unit cannot see", source + a8_new_site("    pthread_mutex_lock(&RECON_MUTEX_FROM_A_HEADER);\n")),
        ("a pointer alias of the mutex", source + a8_new_site("    pthread_mutex_t * p = &" + A8_MUTEX + ";\n    pthread_mutex_lock(p);\n")),
        # (d) a trylock loop the census did not recognise, or whose deadline is dead
        ("while((trylock(&M)) != 0)", source + a8_new_site("    while((pthread_mutex_trylock(&" + A8_MUTEX + ")) != 0)\n" + spin)),
        ("while(trylock(&M))", source + a8_new_site("    while(pthread_mutex_trylock(&" + A8_MUTEX + "))\n" + spin)),
        ("while(0 != trylock(&M))", source + a8_new_site("    while(0 != pthread_mutex_trylock(&" + A8_MUTEX + "))\n" + spin)),
        ("for(;trylock(&M) != 0;)", source + a8_new_site("    for(;pthread_mutex_trylock(&" + A8_MUTEX + ") != 0;)\n" + spin)),
        ("do {} while(trylock(&M) != 0)", source + a8_new_site(
            "    do\n    {\n        Sleep(1);\n    } while(pthread_mutex_trylock(&" + A8_MUTEX + ") != 0);\n")),
        ("deadline exit under #if 0 in the loop", source + a8_new_site(
            "    const ULONGLONG deadline = GetTickCount64() + 10;\n    while(pthread_mutex_trylock(&" + A8_MUTEX + ") != 0)\n    {\n"
            "#if 0\n        " + A8_DEADLINE + "\n#endif\n        Sleep(1);\n    }\n")),
        ("deadline exit under if (0) braced in the loop", source + a8_new_site(
            "    const ULONGLONG deadline = GetTickCount64() + 10;\n    while(pthread_mutex_trylock(&" + A8_MUTEX + ") != 0)\n    {\n"
            "        if (0) { " + A8_DEADLINE + " }\n        Sleep(1);\n    }\n")),
        ("a deadline exit with no deadline set", source + a8_new_site(
            "    while(pthread_mutex_trylock(&" + A8_MUTEX + ") != 0)\n    {\n        " + A8_DEADLINE + "\n        Sleep(1);\n    }\n")),
        # (e) the real loops' deadline conditions prefixed with a constant false
        ("0 && on the first loop's deadline", source.replace("if(GetTickCount64() >= deadline", "if(0 && GetTickCount64() >= deadline", 1)),
        ("0 && on the second loop's deadline", (lambda at: source[:at] + source[at:].replace(
            "if(GetTickCount64() >= deadline", "if(0 && GetTickCount64() >= deadline", 1))(
                source.index("if(GetTickCount64() >= deadline") + 10)),
        ("0 && around the whole deadline", source.replace(
            "if(GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged()) return 0;",
            "if(0 && (GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged())) return 0;", 1)),
        ("a parenthesized blocking lock beside a seam", source.replace(
            "    pthread_mutex_lock(&" + A8_MUTEX + ");\n", "    (pthread_mutex_lock)((&" + A8_MUTEX + "));\n", 1) + a8_new_site("    " + lock)),
    ]
    return rows


class WedgeCensusA8MutationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.source = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")

    def test_the_real_source_has_no_finding_and_keeps_its_six_seam_rows(self) -> None:
        self.assertEqual([], wedge_census_findings(self.source))
        rows = census(self.source)
        self.assertEqual(sorted(TEST_SEAM_ALLOWLIST), sorted(name for _, name, _ in rows))
        self.assertEqual({"allowlisted"}, {verdict for _, _, verdict in rows})

    def test_every_a8_mutation_reads_red(self) -> None:
        for name, mutated in a8_mutants(self.source):
            with self.subTest(mutant=name):
                self.assertNotEqual(self.source, mutated)
                self.assertNotEqual([], wedge_census_findings(mutated))

    def test_the_class_siblings_of_a8_read_red(self) -> None:
        # the same classes in other spellings: every constant-false conditional, a spaced macro use, a timed lock
        call = A8_RETAINED_CALL
        for name, mutated in (
                ("#if !1", self.source.replace(call, "    (void)0;\n#if !1\n" + call + "\n#endif", 1)),
                ("#if ((0))", self.source.replace(call, "    (void)0;\n#if ((0))\n" + call + "\n#endif", 1)),
                ("#if 0x0", self.source.replace(call, "    (void)0;\n#if 0x0\n" + call + "\n#endif", 1)),
                ("#if 1 ... #else", self.source.replace(call, "    (void)0;\n#if 1\n    (void)1;\n#else\n" + call + "\n#endif", 1)),
                ("#ifdef X ... #elif 0", self.source.replace(call, "    (void)0;\n#ifdef A8_X\n    (void)1;\n#elif 0\n" + call +
                                                             "\n#endif", 1)),
                ("if (false) braced", self.source.replace(call, "    if (false) {\n" + call + "\n    }", 1)),
                ("while (0) braced", self.source.replace(call, "    while (0) {\n" + call + "\n    }", 1)),
                ("if (!1) braced", self.source.replace(call, "    if (!1) {\n" + call + "\n    }", 1)),
                ("else after the call", self.source.replace(call, "    if (x) (void)0; else\n" + call, 1)),
                ("spaced macro use", self.source + a8_new_site("    RECON_LOCK (&" + A8_MUTEX + ");\n",
                                                               "\n#define RECON_LOCK(m) pthread_mutex_lock(m)\n")),
                ("macro through a macro", self.source + a8_new_site("    OUTER(&" + A8_MUTEX + ");\n",
                                                                    "\n#define INNER(m) pthread_mutex_lock(m)\n#define OUTER(m) INNER(m)\n")),
                ("timed lock", self.source + a8_new_site("    pthread_mutex_timedlock(&" + A8_MUTEX + ", &when);\n")),
                ("mutex passed to a function", self.source + a8_new_site("    take_it(&" + A8_MUTEX + ");\n")),
                ("lock through a function pointer", self.source + a8_new_site("    (*g_lock)(&" + A8_MUTEX + ");\n"))):
            with self.subTest(mutant=name):
                self.assertNotEqual(self.source, mutated)
                self.assertNotEqual([], wedge_census_findings(mutated))

    def test_live_shapes_stay_clean(self) -> None:
        # the fail-closed rules do not report what is live: a guard under a live or unknown conditional, a bounded loop,
        # the refusing helper call, a grouped but live refusal
        bounded = ("    const ULONGLONG deadline = GetTickCount64() + 10;\n    while(pthread_mutex_trylock(&" + A8_MUTEX + ") != 0)\n"
                   "    {\n        " + A8_DEADLINE + "\n        Sleep(1);\n    }\n")
        refusing = "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;\n"
        for name, mutated in (
                ("bounded loop", self.source + a8_new_site(bounded)),
                ("refusing call", self.source + a8_new_site(refusing)),
                ("refusing call under #if 1", self.source + a8_new_site("    (void)0;\n#if 1\n" + refusing + "#endif\n")),
                ("refusing call under #ifdef", self.source + a8_new_site("    (void)0;\n#ifdef _WIN32\n" + refusing + "#endif\n")),
                ("refusing call in a live block", self.source + a8_new_site("    if (x) {\n    " + refusing + "    }\n")),
                ("grouped refusing call", self.source + a8_new_site(
                    "    if(!((llrawproc_gpu_recon_lock_unless_wedged))()) return 0;\n")),
                ("an unrelated macro", self.source + a8_new_site(refusing, "\n#define A8_UNRELATED(x) ((x) + 1)\n"))):
            with self.subTest(shape=name):
                self.assertEqual([], wedge_census_findings(mutated))

    def test_const_value(self) -> None:
        for expr, want in (("0", False), ("(0)", False), ("((0))", False), ("0 && x", False), ("x && 0", False), ("!1", False),
                           ("false", False), ("0x0", False), ("0u", False), ("1", True), ("1 || x", True), ("!0", True),
                           ("x", None), ("defined(_WIN32)", None), ("0 || x", None), ("x != 0", None), ("(a) && (b)", None)):
            with self.subTest(expr=expr):
                self.assertIs(want, const_value(expr))


if __name__ == "__main__":
    unittest.main()
