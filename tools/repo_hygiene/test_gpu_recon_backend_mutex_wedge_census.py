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
import hashlib
import re
import time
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


LITERAL_OR_COMMENT_START = re.compile(r"[\"'/]")


def blank_comments(source: str, keep_newlines: bool = True) -> str:
    """The source with every C comment replaced by spaces (newlines kept), so offsets and line numbers stay the same.
    String and character literals are skipped whole, so a // inside one is not a comment.
    keep_newlines=False blanks the newlines inside a block comment too, as C reads it (a comment is blank space and ends no
    line, so it can carry a directive on to its next line); offsets stay the same."""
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
                if out[k] != "\n" or not keep_newlines:
                    out[k] = " "
            i = end
        elif source.startswith("//", i):
            end = source.find("\n", i)
            end = n if end < 0 else end
            for k in range(i, end):
                out[k] = " "
            i = end
        else:   # nothing but a quote or a slash starts a literal or a comment: go straight to the next one
            found = LITERAL_OR_COMMENT_START.search(source, i + 1)
            i = found.start() if found else n
    return "".join(out)


def blank_comments_in_layout(source: str) -> str:
    """r7: blank_comments for the readers that go by a line's column (a function's `{`, `}` and signature start at column
    0): a comment before a line's code leaves it at the column it had without the comment, and one after it leaves no
    blanks. Line numbers are kept."""
    joined = blank_comments(source, keep_newlines=False)   # a blanked newline: the next line starts inside a comment
    out, at = [], 0
    for line, bare in zip(source.split("\n"), blank_comments(source).split("\n")):
        lead = len(bare) - len(bare.lstrip(" "))
        cut = max((k + 1 for k in range(lead) if line[k] not in " \t"), default=0)   # past the last comment before the code
        if cut:
            inside = at > 0 and joined[at - 1] != "\n"
            indent = "" if inside else line[: len(line) - len(line.lstrip(" \t"))]
            rest = bare[cut:]
            bare = indent + (rest[1:] if rest.startswith(" ") else rest)
        out.append(bare.rstrip(" \t"))
        at += len(line) + 1
    return "\n".join(out)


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
    depends on something the census cannot evaluate (a name, a call, defined(...)).
    r1 adversary 376714ca:A1: a real C constant-expression parser (ternary, comparisons, arithmetic, precedence), with an
    unknown operand carried as None (Kleene logic), so `0 && 1 ? 1 : 1` is true and `1 == 0` is false. Any token it cannot
    parse makes the whole answer None."""
    tokens = re.findall(r"\s*(0[xX][0-9a-fA-F]+[uUlL]*|[0-9]+[uUlL]*|[A-Za-z_]\w*|&&|\|\||==|!=|<=|>=|<<|>>|[-+*/%<>!~&|^?:()]|\S)",
                        expr)
    pos = [0]

    def peek():
        return tokens[pos[0]] if pos[0] < len(tokens) else None

    def take():
        pos[0] += 1
        return tokens[pos[0] - 1]

    def primary():
        t = take() if peek() is not None else None
        if t is None:
            raise ValueError
        if t == "(":
            v = ternary()
            if take() != ")":
                raise ValueError
            return v
        if t in ("!", "-", "~", "+"):
            v = primary()
            # r2 (pass 3 A1): C negation and complement depend on the operand's type and width, which the census does not
            # know, so their value is unknown; `!` and unary `+` keep it exactly
            return None if v is None or t in ("-", "~") else {"!": int(not v), "+": v}[t]
        if re.fullmatch(r"0[xX][0-9a-fA-F]+[uUlL]*", t):
            return int(t.rstrip("uUlL"), 16)
        if re.fullmatch(r"[0-9]+[uUlL]*", t):
            digits = t.rstrip("uUlL")
            return int(digits, 8) if len(digits) > 1 and digits[0] == "0" else int(digits)
        if t in ("false", "FALSE"):
            return 0
        if t in ("true", "TRUE"):
            return 1
        if re.fullmatch(r"[A-Za-z_]\w*", t):
            if peek() == "(":   # a call or defined(X): unknown, its parentheses consumed
                depth = 0
                while True:
                    u = take()
                    depth += u == "("
                    depth -= u == ")"
                    if depth == 0:
                        break
            return None
        raise ValueError

    binary_levels = (("*", "/", "%"), ("+", "-"), ("<<", ">>"), ("<", ">", "<=", ">="), ("==", "!="), ("&",), ("^",), ("|",))

    def binary(level):
        if level < 0:
            return primary()
        v = binary(level - 1)
        while peek() in binary_levels[level]:
            op = take()
            w = binary(level - 1)
            # r2 (pass 3 A1): C arithmetic wraps, truncates and promotes by type (`3 % -2`, `0U - 1U`, `ULL + 1`, a
            # 64-bit division), so an arithmetic result is unknown; comparisons and bit operations of the non-negative
            # operands left (no negation reaches here) agree with C whatever the types
            if v is None or w is None or op in ("*", "/", "%", "+", "-", "<<", ">>"):
                v = None
                continue
            try:
                v = {"*": lambda: v * w, "/": lambda: int(v / w), "%": lambda: v % w, "+": lambda: v + w,
                     "-": lambda: v - w, "<<": lambda: v << w, ">>": lambda: v >> w, "<": lambda: int(v < w),
                     ">": lambda: int(v > w), "<=": lambda: int(v <= w), ">=": lambda: int(v >= w),
                     "==": lambda: int(v == w), "!=": lambda: int(v != w), "&": lambda: v & w, "^": lambda: v ^ w,
                     "|": lambda: v | w}[op]()
            except (ValueError, OverflowError, ZeroDivisionError):
                v = None
        return v

    def logical_and():
        v = binary(len(binary_levels) - 1)
        while peek() == "&&":
            take()
            w = binary(len(binary_levels) - 1)
            v = 0 if (v == 0 or w == 0) else (None if v is None or w is None else 1)
        return v

    def logical_or():
        v = logical_and()
        while peek() == "||":
            take()
            w = logical_and()
            v = 1 if ((v is not None and v != 0) or (w is not None and w != 0)) else (None if v is None or w is None else 0)
        return v

    def ternary():
        c = logical_or()
        if peek() != "?":
            return c
        take()
        a = ternary()
        if take() != ":":
            raise ValueError
        b = ternary()
        if c is None:
            return a if a == b else None
        return a if c != 0 else b

    try:
        v = ternary()
        if pos[0] != len(tokens):
            return None
    except (ValueError, IndexError, RecursionError):   # r2 (pass 3 A18): too deep to read is unknown, never a crash
        return None
    return None if v is None else v != 0


def blank_if0(code: str) -> str:
    """r11 (adversary A9 on 73f48105): code under `#if 0` never runs, so a guard there is no guard. Blanks each region of a
    conditional whose branch can never be taken, nesting counted, newlines kept. PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1
    (#962 A8): not only the spelling `#if 0` but every constant-false expression (`#if (0)`, `#if 0 && X`, `#if !1`, `#elif 0`)
    and an #else/#elif after a constant-true branch. A branch whose condition the census cannot evaluate stays live."""
    return conditional_scan(code)[0]


# r1 adversary 376714ca:A1: a guard (positive evidence) counts only on a line every enclosing conditional branch of which is
# known to be compiled: a constant-true branch, or the if-branch of one of these (the app is built for Windows only).
KNOWN_COMPILED_CONDITIONS = ("defined(_WIN32)", "_WIN32")


def conditional_scan(code: str):
    """(code with every never-compiled region blanked, set of 1-based lines on which a guard does not count). A region is
    blanked only when its branch is provably never taken; a guard counts only where every enclosing branch is known taken.
    A continued directive (backslash-newline) is read as unknown, never as dead."""
    out = list(code)
    offset = 0
    stack = []          # per open conditional: [parent_live, a true branch already taken, this branch live, this branch known]
    live, known = True, True
    guard_dead = set()
    for number, line in enumerate(code.split("\n"), 1):
        directive = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", line)
        kind = directive.group(1) if directive else None
        text = "" if not directive else ("?" if line.rstrip().endswith("\\") else directive.group(2).strip())
        blank = not live
        if kind in ("if", "ifdef", "ifndef"):
            value = const_value(text) if kind == "if" else (True if kind == "ifdef" and text == "_WIN32" else None)
            sure = value is True or (kind == "if" and " ".join(text.split()) in KNOWN_COMPILED_CONDITIONS)
            stack.append([live, value is True, live and value is not False, known, known and sure])
            live, known = stack[-1][2], stack[-1][4]
        elif kind == "elif" and stack:
            value = const_value(text)
            frame = stack[-1]
            frame[2] = frame[0] and not frame[1] and value is not False
            frame[4] = frame[3] and not frame[1] and value is True
            frame[1] = frame[1] or value is True
            live, known = frame[2], frame[4]
            blank = not frame[0]
        elif kind == "else" and stack:
            frame = stack[-1]
            frame[2] = frame[0] and not frame[1]
            frame[4] = False
            live, known = frame[2], frame[4]
            blank = not frame[0]
        elif kind == "endif" and stack:
            frame = stack.pop()
            live, known = frame[0], frame[3]
            blank = blank or not live
        if blank:
            for k in range(offset, offset + len(line)):
                out[k] = " "
        if not known or directive:
            guard_dead.add(number)
        offset += len(line) + 1
    return "".join(out), guard_dead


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


def ambiguous_macro_names(code: str):
    """r1 adversary 376714ca:A3: names the census cannot bind to one definition: defined more than once in the live code (a
    redefinition, or one definition per arm of an unknown conditional) or #undef'd anywhere."""
    counts = {}
    for m in DEFINE_RE.finditer(code):
        counts[m.group(1)] = counts.get(m.group(1), 0) + 1
    undefined = set(re.findall(r"^[ \t]*#[ \t]*undef[ \t]+([A-Za-z_]\w*)", code, re.MULTILINE))
    return {n for n, c in counts.items() if c > 1} | undefined


def splice_lines(source: str) -> str:
    """r1 adversary 376714ca:A4: translation phase 2. Each backslash-newline is removed (an identifier or a // comment split
    by one is whole again) and the newline it held is put back at the end of that logical line, so line counts stay."""
    out, carried, i = [], 0, 0
    while i < len(source):
        if source.startswith("\\\n", i):
            carried += 1
            i += 2
            continue
        if source[i] == "\n" and carried:
            out.append("\n" * carried)
            carried = 0
        out.append(source[i])
        i += 1
    out.append("\n" * carried)
    return "".join(out)


DIGRAPHS = (("%:%:", "##  "), ("%:", "# "), ("<%", "{ "), ("%>", " }"), ("<:", "[ "), (":>", " ]"))


def replace_digraphs(code: str) -> str:
    """r1 adversary 376714ca:A4: the digraphs read as the tokens they are (`%:%:` pastes like `##`), outside string and
    character literals, lengths kept."""
    out, i, n = [], 0, len(code)
    while i < n:
        c = code[i]
        if c in "\"'":
            j = i + 1
            while j < n and code[j] != c and code[j] != "\n":
                j += 2 if code[j] == "\\" else 1
            out.append(code[i:j + 1])
            i = j + 1
            continue
        for digraph, token in DIGRAPHS:
            if code.startswith(digraph, i):
                out.append(token)
                i += len(digraph)
                break
        else:
            out.append(c)
            i += 1
    return "".join(out)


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
    body = re.sub(r"(?<!#)#(?!#)\s*([A-Za-z_]\w*)(?!\s*#)", lambda m: '"' + values[m.group(1)] + '"' if m.group(1) in values else m.group(0), body)
    pieces = re.split(r"\s*##\s*", body)
    swapped = [IDENT_RE.sub(lambda m: values.get(m.group(0), m.group(0)), piece) for piece in pieces]
    return "".join(swapped)


class ExpansionTooLarge(Exception):
    """The macro expansion has produced more text than its budget: it fans out and does not settle."""


def expand_sensitive_macros(code: str, macros, names, depth: int = 0, budget=None) -> str:
    """Every use of a macro in `names` replaced by its expansion (rescanned), the newlines of the use kept after it.
    r4 (r2b B2): `budget` is a one-item list, the characters of expansion text this call tree may still produce; every
    expansion is charged BEFORE it is rescanned, so a chain that fans out (each level four uses of the next) stops after a
    bounded amount of work instead of after the whole 4^16-copy pass. Over budget raises ExpansionTooLarge."""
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
            if budget is not None:   # r4 (adversary 3b77d50b A3): charge what substitute() will build BEFORE it builds it
                uses = {p: len(re.findall(r"\b" + re.escape(p) + r"\b", body)) for p in params}
                budget[0] -= len(body) + 2 * len(re.findall(r"#", body)) + sum(uses[p] * len(a) for p, a in zip(params, args)) + 1
                if budget[0] < 0:
                    raise ExpansionTooLarge()
            expansion = substitute(params, body, args)
        if budget is not None and params is None:
            budget[0] -= len(expansion) + 1
            if budget[0] < 0:
                raise ExpansionTooLarge()
        expansion = expand_sensitive_macros(expansion, macros, names - {m.group(1)}, depth + 1, budget)
        out.append(code[at:m.start()])
        out.append(expansion + "\n" * code.count("\n", m.start(), end))
        at = end
    out.append(code[at:])
    return "".join(out)


GROUP_PASSES = 64   # r4 (r2b B2 sibling): each pass strips one layer over the whole unit, so the layers read are bounded


def drop_grouping_parens(code: str):
    """(code, settled): `((pthread_mutex_lock))(&m)`, `pthread_mutex_lock((&m))` and `&(m)` read as the plain spelling: a
    parenthesis pair that holds only a census name (or `&name`) and is no call's own argument list goes, newlines kept.
    settled is False when GROUP_PASSES passes were not enough (a deeper nest than any real code)."""
    def drop(m):
        before = code[max(0, m.start() - WINDOW): m.start()].rstrip()
        # r1 376714ca:A7: a grouped function name followed by its call, `if (1) (pthread_mutex_unlock)(&m)`, is a grouped
        # callee whatever precedes it (none of these names is a type, so it is never a cast)
        callee = m.group(1) is None and m.group(2) != MUTEX and code[m.end():].lstrip().startswith("(")
        if before and (before[-1].isalnum() or before[-1] in "_)]") and not callee:
            return m.group(0)   # a call's own argument list, `f (&m)` too
        # r1 376714ca:A15: the newlines before the name stay before it, so the row names the callee's own line
        lead = m.group(0)[: m.start(2) - m.start()].count("\n")
        return "\n" * lead + (m.group(1) or "").strip() + m.group(2) + "\n" * (m.group(0).count("\n") - lead)

    for _ in range(GROUP_PASSES):
        changed = GROUPED_NAME_RE.sub(drop, code)
        if changed == code:
            return code, True
        code = changed
    return code, GROUPED_NAME_RE.sub(drop, code) == code


MACRO_PASSES = 32
EXPANSION_LIMIT = 4   # r2 (pass 3 A19): an expanded view longer than this many times the unit has not settled
WINDOW = 4000  # characters read back from a site; anything farther reads as unknown, never as a pass


@functools.lru_cache(maxsize=8)   # census, helper_sites, the helper and the loop scan each read the same view of one source
def census_parts(source: str):
    """(view, guard_dead_lines, unresolved): the unit as the census reads it (lines spliced, digraphs read, comments and
    never-compiled regions blanked, the macros that can name a census name expanded until nothing changes, every preprocessor
    line blanked, grouping parentheses around a census name dropped; line numbers kept), the lines on which a guard does not
    count (see conditional_scan), and (line, what) for each macro use the census cannot resolve (r1 adversary 376714ca:A2/A3:
    a sensitive macro still named after expansion, one with two definitions or an #undef, an expansion that never settles)."""
    source = source[1:] if source.startswith("﻿") else source   # r4 (adversary 3b77d50b A2): the compiler drops a leading BOM
    code, guard_dead = conditional_scan(blank_comments_in_layout(replace_digraphs(splice_lines(source))))
    macros = unit_macros(code)
    names = sensitive_macros(macros)
    every_body = {}
    for m in DEFINE_RE.finditer(code):
        every_body.setdefault(m.group(1), []).append(m.group(3))
    reach = set(SENSITIVE_NAMES) | names
    ambiguous = {n for n in ambiguous_macro_names(code)
                 if n in reach or any("##" in b or set(IDENT_RE.findall(b)) & reach for b in every_body.get(n, []))}
    code = DIRECTIVE_LINE_RE.sub(lambda m: blank_span(m.group(0)), code)
    unresolved = []
    expandable = names - ambiguous
    for _ in range(MACRO_PASSES):
        try:
            expanded = expand_sensitive_macros(code, macros, expandable, 0, [EXPANSION_LIMIT * max(1, len(source))])
        except ExpansionTooLarge:   # r4 (r2b B2): the work is bounded as it is done, not after the pass
            unresolved.append((1, "a macro expansion that never settles (fans out past %dx the unit)" % EXPANSION_LIMIT))
            break
        if expanded == code:
            break
        if len(expanded) > EXPANSION_LIMIT * max(1, len(source)):
            # r2 (pass 3 A19): an expansion that keeps growing never settles; it is unresolved, never a pass or a hang
            unresolved.append((1, "a macro expansion that never settles (grew past %dx the unit)" % EXPANSION_LIMIT))
            break
        code = expanded
    left = names | ambiguous
    if left:
        for m in re.finditer(r"\b(" + "|".join(map(re.escape, sorted(left))) + r")\b", code):
            unresolved.append((code.count("\n", 0, m.start()) + 1, "a macro use the census cannot resolve: " + m.group(1)))
    for m in re.finditer(r"\bgoto\b", code):
        unresolved.append((code.count("\n", 0, m.start()) + 1, "a goto (the census follows no jumps)"))
    code, settled = drop_grouping_parens(code)
    if not settled:   # r4 (r2b B2 sibling): a nest deeper than GROUP_PASSES is reported, not read one layer per pass
        unresolved.append((1, "grouping parentheses nested deeper than %d" % GROUP_PASSES))
    return code, frozenset(guard_dead), tuple(unresolved)


def census_view(source: str) -> str:
    return census_parts(source)[0]


def block_heads(code: str, body_start: int, at: int):
    """The head of each block still open at offset at, from the function body (body_start, its '{') inwards: 'for(;;)',
    'if(<cond>)', 'while(<cond>)', 'else', 'do', or the raw text before the brace."""
    return [head for head, _ in open_blocks(code, body_start, at)[1:]]


def open_blocks(code: str, body_start: int, at: int):
    """(head, brace offset) of each block still open at offset at, from body_start inwards. String and character literals
    are skipped (r1 adversary 376714ca:A5: a "}" in a string closed a block). An `else` head names the condition of its if:
    'else:True' / 'else:False' / 'else:None', or 'else:?' when the if cannot be found."""
    opens, i = [], body_start
    while i < at:
        c = code[i]
        if c in "\"'":
            j = i + 1
            while j < at and code[j] != c and code[j] != "\n":
                j += 2 if code[j] == "\\" else 1
            i = j + 1
            continue
        if c == "{":
            opens.append(i)
        elif c == "}" and opens:
            opens.pop()
        i += 1
    return [(block_head(code, brace), brace) for brace in opens]


def block_head(code: str, brace: int) -> str:
    before = code[max(0, brace - WINDOW): brace].rstrip()   # a head (or the if of an else) farther back reads as unknown
    if before.endswith(")"):
        depth, i = 0, len(before) - 1
        while i >= 0:
            depth += before[i] == ")"
            depth -= before[i] == "("
            if depth == 0:
                break
            i -= 1
        keyword = re.search(r"(\w+)\s*$", before[:i])
        return (keyword.group(1) if keyword else "") + "(" + " ".join(before[i + 1:-1].split()) + ")"
    word = re.search(r"(\w+)\s*$", before)
    if word and word.group(1) == "else":
        prior = before[: word.start()].rstrip()
        if prior.endswith("}"):
            depth, i = 0, len(prior) - 1
            while i >= 0:
                depth += prior[i] == "}"
                depth -= prior[i] == "{"
                if depth == 0:
                    break
                i -= 1
            m = re.fullmatch(r"if\((.*)\)", block_head(code, i)) if i >= 0 else None
            if m:
                return "else:" + str(const_value(m.group(1)))
        return "else:?"
    return word.group(1) if word else before[-20:]


def head_is_dead(head: str) -> bool:
    """A block head whose block may never run: an if/while whose condition is constant false, a for whose condition is
    constant false (r1 376714ca:A5: `for (;0;)`), the else of a constant-true if, an else whose if the census cannot find."""
    m = re.fullmatch(r"(if|while)\((.*)\)", head)
    if m:
        return const_value(m.group(2)) is False
    m = re.fullmatch(r"for\((.*)\)", head)
    if m:
        parts = split_top_level(m.group(1), ";")
        return len(parts) != 3 or (parts[1].strip() != "" and const_value(parts[1]) is False)
    return head in ("else:True", "else:?")


LOOP_HEAD_RE = re.compile(r"(?:for|while)\(.*\)|do")


def statement_is_live(code: str, at: int, guard_dead=frozenset()) -> bool:
    """The statement at offset at stands on its own (not the body of a brace-less if/else/while/for), sits on a line every
    enclosing preprocessor branch of which is known compiled (guard_dead, see conditional_scan), and no block around it,
    inside its column-0 function, has a head that may never run it."""
    found = enclosing_function(code, at)
    if found is None or not guard_is_a_statement_of_its_own(code[found[1]: at + 1], at - found[1]):
        return False
    if code.count("\n", 0, at) + 1 in guard_dead:
        return False
    return not any(head_is_dead(h) for h in block_heads(code, found[1], at))


def inside_a_loop(code: str, at: int) -> bool:
    """r1 376714ca:A8: a block around offset at (inside its function) is a loop, so a one-shot trylock there retries."""
    found = enclosing_function(code, at)
    return found is None or any(LOOP_HEAD_RE.fullmatch(h) for h in block_heads(code, found[1], at))


def compact(text: str) -> str:
    return re.sub(r"\s+", "", text)


DECLARED_MUTEX_RE = re.compile(r"\bpthread_mutex_t\s+([A-Za-z_]\w*)\s*=")
ACQUIRE_CALL_RE = re.compile(r"\bpthread_mutex_(lock|trylock|timedlock)" + r"\s*(?:\)\s*)*" + r"\(")
MUTEX_DEFINITION = "staticpthread_mutex_t" + MUTEX + "=PTHREAD_MUTEX_INITIALIZER;"


CLOSE_PAREN_AT = re.compile(r"\s*\)")
TRYLOCK_TAIL_RE = re.compile(r"\s*\)\s*(==|!=)\s*0\s*([;)])|\s*\)\s*;")


def acquisition_callee_before(code: str, at: int):
    """r1 adversary 376714ca:A11: 'lock' / 'trylock' / 'unlock' when the text before offset at is `pthread_mutex_<x>(&` (any
    whitespace, grouping closers after the callee), else None. Reads back through the whole prefix, no fixed window."""
    before = code[max(0, at - WINDOW): at].rstrip()   # whitespace past WINDOW reads as unclassified (fails closed)
    if not before.endswith("&"):
        return None
    before = before[:-1].rstrip()
    if not before.endswith("("):
        return None
    before = before[:-1].rstrip()
    while before.endswith(")"):
        before = before[:-1].rstrip()
    m = re.search(r"\bpthread_mutex_(lock|trylock|unlock)$", before[-40:])
    return m.group(1) if m else None


def unresolved_mutex_uses(code: str, guard_dead=frozenset()):
    """(line, function, what) for each use the census cannot classify, in a census_view: every mention of the backend mutex
    that is not its definition or the plain `&mutex` argument of pthread_mutex_lock / trylock / unlock; every trylock of it
    that is not one of the shapes below; and every acquisition whose argument is not `&<a pthread_mutex_t of this unit>` or
    `&<object>-><member>` (a mutex reached through a name the unit cannot see may be this one)."""
    rows = []

    def row(at, what):
        found = enclosing_function(code, at)
        rows.append((code.count("\n", 0, at) + 1, found[0] if found else "<no column-0 function>", what))

    # r1 376714ca:A10: only a file-scope declaration names a mutex of the unit (a block-local one in another function is not
    # the name a call sees)
    declared = {m.group(1) for m in re.finditer(r"^static pthread_mutex_t ([A-Za-z_]\w*) = PTHREAD_MUTEX_INITIALIZER;", code,
                                                 re.MULTILINE) if enclosing_function(code, m.start()) is None}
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
        call = acquisition_callee_before(code, m.start())
        if not call or not CLOSE_PAREN_AT.match(code, m.end()):
            row(m.start(), "a use of the mutex the census cannot classify")
            continue
        if call != "trylock":
            continue
        stmt_start = max(code.rfind(c, 0, m.start()) for c in ";{}") + 1
        before = compact(code[stmt_start: m.start()])
        tail = TRYLOCK_TAIL_RE.match(code, m.end())
        after = compact(tail.group(0)) if tail else ""
        found = enclosing_function(code, m.start())
        at = stmt_start + len(code[stmt_start: m.start()]) - len(code[stmt_start: m.start()].lstrip())
        live = statement_is_live(code, at, guard_dead)
        shapes = (before == "returnpthread_mutex_trylock(&" and after == ");" and found is not None
                  and found[0] == "llrawproc_gpu_recon_lock_slice",
                  before == "while(pthread_mutex_trylock(&" and after == ")!=0)" and live and not inside_a_loop(code, at),
                  re.fullmatch(r"[A-Za-z_]\w*=pthread_mutex_trylock\(&", before) is not None and after == ")==0;" and live
                  and not inside_a_loop(code, at),
                  before == "if(pthread_mutex_trylock(&" and after == ")==0)" and live and not inside_a_loop(code, at))
        if not any(shapes):
            row(m.start(), "a trylock of the mutex in a shape the census cannot classify (or under a loop, or dormant)")
    return rows


def releases_without_a_live_acquisition(code: str, guard_dead=frozenset()):
    """(line, function) of the first release in each function that releases the backend mutex but takes it nowhere live: no
    blocking lock, no live trylock and no live refusing helper call (the helper itself gives back a slice it won). A function
    whose acquisition was made dormant (`#if (0)`, `if (0)`) is reported here even when it is not on MUST_BE_GUARDED.
    r1 376714ca:A7: a trylock counts only when its statement is live, and a grouped `(pthread_mutex_unlock)(&m)` is a release."""
    acquiring, first_release = set(), {}
    for m in re.finditer(r"\bpthread_mutex_(lock|trylock)\s*(?:\)\s*)*\(\s*&\s*" + MUTEX + r"\s*\)", code):
        found = enclosing_function(code, m.start())
        if not found:
            continue
        stmt_start = max(code.rfind(c, 0, m.start()) for c in ";{}") + 1
        at = stmt_start + len(code[stmt_start: m.start()]) - len(code[stmt_start: m.start()].lstrip())
        if m.group(1) == "lock" or statement_is_live(code, at, guard_dead):
            acquiring.add(found[0])
    for m in HELPER_REFUSING_CALL_RE.finditer(code):
        found = enclosing_function(code, m.start())
        if found and statement_is_live(code, m.start(), guard_dead) and guard_leaves(code, m.end()):
            acquiring.add(found[0])
    for m in re.finditer(r"\bpthread_mutex_unlock\s*(?:\)\s*)*\(\s*&\s*" + MUTEX + r"\s*\)", code):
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
    code, guard_dead, macro_rows = census_parts(source)
    rows = []
    for m in LOCK_RE.finditer(code):
        line = code.count("\n", 0, m.start()) + 1
        found = enclosing_function(code, m.start())
        if found is None:
            rows.append((line, "<no column-0 function>", "UNGUARDED"))
            continue
        name = found[0]
        rows.append((line, name, "allowlisted" if name in TEST_SEAM_ALLOWLIST else "UNGUARDED"))
    rows += [(line, name, "UNRESOLVED") for line, name, _ in unresolved_mutex_uses(code, guard_dead)]
    rows += [(line, name, "UNRESOLVED") for line, name in releases_without_a_live_acquisition(code, guard_dead)]
    rows += [(line, "<macro or jump>", "UNRESOLVED") for line, _ in macro_rows]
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
    # r1 376714ca:A6: and in the SAME for(;;) block as the slice that failed, with no continue/break/goto/return at that
    # block's own level between the slice and the exit, so every failed slice reaches it
    body = helper_body(source)
    if not body:
        return False
    code, guard_dead, _ = census_parts(source)
    first_line = code.count("\n", 0, code.find("static int " + HELPER + "(void)\n{")) + 1
    slice_at = body.find("llrawproc_gpu_recon_lock_slice(slice)")
    if slice_at < 0 or body.find("llrawproc_gpu_recon_lock_slice(", slice_at + 1) >= 0:
        return False
    slice_blocks = open_blocks(body, body.index("{"), slice_at)
    for m in HELPER_WEDGE_EXIT_RE.finditer(body):
        blocks = open_blocks(body, body.index("{"), m.start())
        if not (guard_is_a_statement_of_its_own(body, m.start()) and [h for h, _ in blocks[1:]] == ["for(;;)"]
                and blocks == slice_blocks and m.start() > slice_at
                and first_line + body.count("\n", 0, m.start()) not in guard_dead):
            continue
        between = body[slice_at: m.start()]
        for _ in range(GROUP_PASSES):   # r4: one nesting level per pass, so a deeper nest than any real helper is not read
            flat = re.sub(r"\{[^{}]*\}", "", between)
            if flat == between:
                break
            between = flat
        else:
            continue
        if not re.search(r"\b(continue|break|goto|return)\b", between):
            return True
    return False


def helper_sites(source: str):
    """(function, refuses) for every call of the helper outside its own body: refuses is True when the call is the
    condition of an `if(!helper())` whose statement returns, so no caller goes on without the mutex. #962 A8: and that `if`
    is live, a statement of its own under no constant-false block head (`if (0)` above it, braced or not, is no refusal)."""
    code, guard_dead, _ = census_parts(source)
    rows = []
    for m in HELPER_CALL_RE.finditer(code):
        found = enclosing_function(code, m.start())
        name = found[0] if found else "<no column-0 function>"
        if name == HELPER:
            continue
        # r1 376714ca:A11 sibling: the refusing `if` is read from the statement's start, not a fixed 40-character window
        stmt_start = max(code.rfind(c, 0, m.start()) for c in ";{}") + 1
        stmt_at = stmt_start + len(code[stmt_start: m.start()]) - len(code[stmt_start: m.start()].lstrip())
        r = HELPER_REFUSING_CALL_RE.match(code, stmt_at)
        refusing = r if r is not None and r.start() <= m.start() < r.end() else None
        rows.append((name, refusing is not None and statement_is_live(code, refusing.start(), guard_dead)
                     and guard_leaves(code, refusing.end())))
    return rows


BOUNDED_EXIT_RE = re.compile(r"if\(GetTickCount64\(\)>=deadline(?:\|\|llrpGpuPlaybackReconWedged\(\))?\)return-?[0-9]+;")


def unbounded_trylock_loops(source: str):
    """Lines of trylock loops that are not bounded. #962 A8: a loop is bounded only when it has a braced body whose FIRST
    statement is the live deadline exit `if(GetTickCount64() >= deadline[ || llrpGpuPlaybackReconWedged()]) return <n>;` (no
    `0 &&`, no `if (0) { }` around it, not under #if 0) and its function sets `const ULONGLONG deadline = GetTickCount64() + ...`
    before the loop. A trylock loop in any other shape is an UNRESOLVED census row (see unresolved_mutex_uses)."""
    # r1 376714ca:A9: pinned whole. The loop sits at its function's own level; its body is exactly the exit then Sleep(1);
    # (no longer pause after a passed check); its function declares `deadline` once, at its own level before the loop, as the
    # caller's own wait budget.
    code, guard_dead, _ = census_parts(source)
    bad = []
    for m in TRYLOCK_LOOP_RE.finditer(code):
        line = code.count("\n", 0, m.start()) + 1
        rest = code[m.end():]
        open_at = m.end() + len(rest) - len(rest.lstrip())
        found = enclosing_function(code, m.start())
        if open_at >= len(code) or code[open_at] != "{" or found is None or block_heads(code, found[1], m.start()):
            bad.append(line)
            continue
        close_at = code.find("}", open_at)
        body_ok = re.fullmatch(BOUNDED_EXIT_RE.pattern + r"Sleep\(1\);", compact(code[open_at + 1: close_at])) is not None
        function = code[found[1]: found[2]]
        declarations = [d for d in re.finditer(r"\bdeadline\s*=", function)]
        decl_ok = False
        if len(declarations) == 1:
            d_at = found[1] + declarations[0].start()
            stmt_start = max(code.rfind(c, 0, d_at) for c in ";{}") + 1
            stmt_end = code.find(";", d_at) + 1
            decl_ok = (compact(code[stmt_start: stmt_end]) == DEADLINE_DECLARATION and d_at < m.start()
                       and not block_heads(code, found[1], d_at) and line not in guard_dead)
        if not (body_ok and decl_ok):
            bad.append(line)
    return bad


DEADLINE_DECLARATION = "constULONGLONGdeadline=GetTickCount64()+(ULONGLONG)(wait_ms>0?wait_ms:0);"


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
                # r2 (advisory A21): any mention counts, so `name ()` and `(name)()` are calls too
                self.assertEqual(2, len(re.findall(r"\b" + name + r"\b", code)), name)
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


# PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 r2: THE GATE IS A DIGEST PIN, NOT A C EMULATION.
# r1 taught the text census more of the preprocessor and of C control flow, and each adversary pass found the next escape
# (C `%`, `#if` macro expansion, trigraphs, a later `#define`, `wait_ms` rewritten, `#define GetTickCount64() 0`). So the gate
# no longer decides whether changed code is safe. It refuses any change it has not reviewed:
#  - every top-level segment of llrawproc.c (a function, a declaration, with the directives before it) whose code
#    names the backend mutex, the helper, its wait and wake machinery or a test seam (PIN_NAMES) is pinned in WEDGE_PINS
#    by a digest of its line-spliced, whitespace-normalised code and of the #if/#elif/#else lines it sits under; a pinned
#    segment that changes, goes, repeats, or a new segment that names one of those names, reads RED;
#  - r7: comments are not pinned text. Code is what blank_comments leaves, each comment blank space as C reads it, so a
#    corrected comment stays green and code turned into a comment does not;
#  - r4: every #define, #undef and #pragma outside a pinned segment must be one of WEDGE_PINNED_DIRECTIVES (r2 pinned only those
#    naming an identifier a pinned segment uses, and a macro that names none still swallowed a pinned definition), so no
#    macro can change what a pinned segment compiles to; a definition of a PIN_DEFINITIONS name is named by its head, whatever
#    key it spells; a top-level segment that opens a parenthesis it does not close, and a directive kind this gate does not
#    read (#elifdef), read RED;
#  - the unit's #include lines are pinned (a new header could define such a macro);
#  - spellings the pin does not read are refused outright: trigraphs, digraphs, `##`, a byte order mark (in code); a
#    backslash-space or trigraph line splice and a bare CR (anywhere, a comment included: each moves where a comment ends);
#    a directive with an unterminated literal.
# Every row says "re-pin needed". To re-pin after a reviewed change: run this file with --print-pins, check that
# heuristic_findings (the r11-r1 census below, kept as the review aid) is [] on the new source, and paste the table.
# Out of scope (named, not read): the build's -D flags and the contents of the included headers.
# r4 (adversary 3b77d50b A1): the in-unit variables the wedge core reads (the wedge read, the probe wait, the address wait, the
# helper and its slice, the wake and the wait). A segment that names one is pinned: its initializer, its setters and its test
# hooks. test_r4_the_state_the_wedge_core_reads_is_pinned derives the list from the source, so a new one reads RED there.
WEDGE_STATE_NAMES = ("g_llrawproc_gpu_recon_address_wait_state", "g_llrawproc_gpu_recon_lock_busy_slices",
                     "g_llrawproc_gpu_recon_lock_last_timeout_ms", "g_llrawproc_gpu_recon_lock_test_cap_ms",
                     "g_llrawproc_gpu_recon_lock_wait_for_testing", "g_llrawproc_gpu_recon_probe_deadline_qpc",
                     "g_llrawproc_gpu_recon_release_epoch", "g_llrawproc_gpu_recon_wait_on_address",
                     "g_llrawproc_gpu_recon_wake_by_address", "g_llrawproc_gpu_recon_wedged", "llrawproc_wait_on_address_fn",
                     "llrawproc_wake_by_address_fn")
PIN_NAMES = (MUTEX, HELPER, "llrawproc_gpu_recon_lock_slice", "llrawproc_gpu_recon_wake_waiters",
             "llrawproc_gpu_recon_wait_for_release") + WEDGE_STATE_NAMES + tuple(sorted(TEST_SEAM_ALLOWLIST))
# r2: the definitions the helper and the waits depend on are pinned by name too, whatever their text names: the wedge read
# (made to answer 0, no wait ever leaves on a wedge), the probe wait's timeout and the address-wait resolver.
# r7: and the four functions whose code names no PIN_NAME (only their comments did, and comments are not read): three run
# with the backend mutex held by their caller, one reads the backend for telemetry.
PIN_DEFINITIONS = ("llrpGpuPlaybackReconWedged", "llrawproc_gpu_recon_wait_timeout_ms", "llrawproc_gpu_recon_address_wait",
                   "llrawproc_gpu_recon_release_token_locked", "llrawproc_gpu_recon_drain_deferred_releases_locked",
                   "llrawproc_gpu_recon_fill_backend_info", "llrawproc_gpu_stage_telemetry_capture")
# r7: refused in the code (comments blanked first) ...
REFUSED_SPELLINGS = ((re.compile(r"\?\?[=/'()!<>\-]"), "a trigraph"), (re.compile(r"%:|<%|%>|<:|:>"), "a digraph"),
                     (re.compile(r"##"), "a token paste"),
                     (re.compile("﻿"), "a byte order mark that is not the first character"))
# ... and these anywhere, a comment included: each one changes which characters are a comment
REFUSED_SPLICES = ((re.compile(r"\?\?/[ \t\f\v]*\n"), "a trigraph line splice"),
                   (re.compile(r"\\[ \t\f\v]+\n"), "a backslash-space line splice"),
                   (re.compile(r"\r"), "a carriage return that ends no line"))
NAMED_DIRECTIVE_RE = re.compile(r"#\s*(define|undef|pragma)\b\s*(.*)")
# r4: the directive kinds the pin reads; anything else (#elifdef, #elifndef, #ident, #assert ...) reads RED wherever it is
KNOWN_DIRECTIVE_KINDS = frozenset(("", "if", "ifdef", "ifndef", "elif", "else", "endif", "define", "undef", "pragma", "include",
                                   "include_next", "import", "error", "warning", "line"))


PIN_JOINING = set("+-*/%<>=!&|^.#:")   # two of these side by side can make another token (`+ +` is not `++`)


def pin_blank_matters(left: str, right: str) -> bool:
    word = lambda ch: ch.isalnum() or ch == "_"
    return ((word(left) or left in "\"'") and (word(right) or right in "\"'")) or (left in PIN_JOINING and right in PIN_JOINING)


def pin_line_text(text: str) -> str:
    """Each line with the blanks that cannot change a token dropped (r2, pass 3 A16: `&    m` is `&m`), one blank kept where
    it separates two words or two operator characters, string and character literals kept byte for byte, empty lines
    dropped. The newlines stay: a // comment and a directive end at one."""
    lines = []
    for raw in text.split("\n"):
        out, i, n, blank = [], 0, len(raw), False
        while i < n:
            c = raw[i]
            if c in " \t\f\v":
                blank, i = True, i + 1
                continue
            if c in "\"'":
                j = i + 1
                while j < n and raw[j] != c:
                    j += 2 if raw[j] == "\\" else 1
                token, i = raw[i:j + 1], j + 1
            else:
                token, i = c, i + 1
            if blank and out and (pin_blank_matters(out[-1][-1], token[0]) or
                                  (token == "(" and re.fullmatch(r"#define [A-Za-z_]\w*", "".join(out)))):
                out.append(" ")   # r4 (r2b H2): `#define NAME(x)` and `#define NAME (x)` are different macros
            blank = False
            out.append(token)
        if out:
            lines.append("".join(out))
    return "\n".join(lines)


def pin_lex(s: str):
    """(segments, directives, code, errors) of the spliced unit s: segments are (start, end) top-level spans, each ending at
    a top-level `;` or at the `}` that closes a top-level block; directives are (offset, kind, normalised text) for every
    preprocessor line (a `#` first on its logical line, comments before it count as blanks); code is s with comments,
    literals and directive lines blanked (offsets kept); errors are what the lexer could not close."""
    code, segments, directives, errors = list(s), [], [], []
    i, n, depth, seg_start, line_start, parens = 0, len(s), 0, 0, True, 0

    def close_segment(end):
        """r4 (r2b B1): a parenthesis opened in one top-level segment and closed in another is how a macro such as
        `#define EAT(...)` with `EAT( ;` ... `) ;` swallows a pinned definition between them; no real segment has one."""
        nonlocal seg_start, parens
        segments.append((seg_start, end))
        seg_start = end
        if parens:
            errors.append("%d unclosed ( in the segment ending at offset %d" % (parens, end))
            parens = 0

    def blank(a, b):
        for k in range(a, b):
            if code[k] != "\n":
                code[k] = " "

    while i < n:
        c = s[i]
        if c == "\n":
            line_start, i = True, i + 1
        elif c in " \t\f\v":
            i += 1
        elif s.startswith("/*", i):
            end = s.find("*/", i + 2)
            if end < 0:
                errors.append("an unterminated comment")
                blank(i, n)
                break
            blank(i, end + 2)
            i = end + 2   # a comment is one blank: the line-start state does not change
        elif s.startswith("//", i):
            end = s.find("\n", i)
            end = n if end < 0 else end
            blank(i, end)
            i = end
        elif c == "#" and line_start:
            j, text = i, []
            while j < n and s[j] != "\n":
                if s.startswith("/*", j):
                    end = s.find("*/", j + 2)
                    end = n if end < 0 else end + 2
                    text.append(" ")
                    j = end   # a comment inside a directive is one blank and may run on past newlines
                elif s.startswith("//", j):
                    end = s.find("\n", j)
                    j = n if end < 0 else end
                elif s[j] in "\"'":
                    k = j + 1
                    while k < n and s[k] not in (s[j], "\n"):
                        k += 2 if s[k] == "\\" else 1
                    if k >= n or s[k] != s[j]:   # r7: blank_comments would read on past this line; refuse, never guess
                        errors.append("an unterminated literal in a directive at offset %d" % j)
                    k = min(k + 1, n) if k < n and s[k] == s[j] else k
                    text.append(s[j:k])
                    j = k
                else:
                    text.append(s[j])
                    j += 1
            flat = re.sub(r"\s+", " ", "".join(text)).strip()
            kind = re.match(r"#\s*(\w*)", flat).group(1)
            directives.append((i, kind, flat))
            blank(i, j)
            i = j
        else:
            line_start = False
            if c in "\"'":
                j = i + 1
                while j < n and s[j] != c and s[j] != "\n":
                    j += 2 if s[j] == "\\" else 1
                if j >= n or s[j] != c:
                    errors.append("an unterminated literal at offset %d" % i)
                    j = min(j, n - 1)
                blank(i, j + 1)
                i = j + 1
                continue
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth < 0:
                    errors.append("a } that closes nothing at offset %d" % i)
                    depth = 0
                if depth == 0:
                    close_segment(i + 1)
            elif c == ";" and depth == 0:
                close_segment(i + 1)
            elif c == "(":
                parens += 1
            elif c == ")":
                parens -= 1
                if parens < 0:
                    errors.append("a ) that closes nothing at offset %d" % i)
                    parens = 0
            i += 1
    if depth:
        errors.append("%d unclosed {" % depth)
    if seg_start < n:
        close_segment(n)
    return segments, directives, "".join(code), errors


def pin_segment_head(code_text: str):
    """(identifiers of the head, key) of a segment: the head is the text before the first top-level { or =."""
    return IDENT_RE.findall(code_text[:pin_head_cut(code_text)]), pin_segment_key(code_text)


def pin_head_cut(code_text: str) -> int:
    depth = 0
    for k, c in enumerate(code_text):
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        elif depth == 0 and c in "{=":
            return k
    return len(code_text)


def pin_segment_key(code_text: str) -> str:
    """name{} for a segment holding a top-level block, name; otherwise; name = the identifier before the last top-level
    parenthesis before the first top-level { or =, or else the last identifier there."""
    depth, cut, last_open = 0, len(code_text), -1
    for k, c in enumerate(code_text):
        if c == "(":
            if depth == 0:
                last_open = k
            depth += 1
        elif c == ")":
            depth -= 1
        elif depth == 0 and c in "{=":
            cut = k
            break
    head = code_text[:cut]
    if last_open >= 0 and last_open < cut:
        names = IDENT_RE.findall(head[:last_open])
    else:
        names = IDENT_RE.findall(head)
    name = names[-1] if names else "?"
    return name + ("{}" if "{" in code_text else ";")


def pin_table(source: str):
    """(pins, pinned directives, includes, problems) of a unit: pins maps each segment key whose text names a PIN_NAME to
    its digest; problems are lexer errors and refused spellings (line, what)."""
    # r4 (adversary 3b77d50b A2): the compiler drops one leading UTF-8 BOM; read as a character it cleared the line-start
    # state, and the #define after it was not a directive. Any other U+FEFF is refused (REFUSED_SPELLINGS).
    text = source.replace("\r\n", "\n")
    text = text[1:] if text.startswith("﻿") else text
    problems = []
    s = text.replace("\\\n", "")
    # r7: a spelling inside a comment is none. Comments are blanked only when a spelling is there at all (blanking makes
    # none); splice_lines keeps the line count, so a paste split by a splice is read whole and its row names its line
    hit = any(pattern.search(s) for pattern, _ in REFUSED_SPELLINGS)
    for spellings, read in ((REFUSED_SPELLINGS, blank_comments(splice_lines(text)) if hit else ""), (REFUSED_SPLICES, text)):
        for pattern, what in spellings:
            for m in pattern.finditer(read):
                problems.append((read.count("\n", 0, m.start()) + 1, "a refused spelling (%s)" % what))
    # r7: comments are not pinned text. Same length as s, so every offset below reads both.
    uncommented = blank_comments(s, keep_newlines=False)
    segments, directives, code, errors = pin_lex(s)
    problems += [(0, "the lexer could not read the unit: " + e) for e in errors]
    stack, d, pins, seen = [], 0, {}, {}
    pinned_spans, segment_rows = [], []
    for start, end in segments:
        while d < len(directives) and directives[d][0] < start:
            _, kind, flat = directives[d]
            if kind in ("if", "ifdef", "ifndef"):
                stack.append([flat])
            elif kind in ("elif", "else") and stack:
                stack[-1].append(flat)
            elif kind == "endif" and stack:
                stack.pop()
            elif kind in ("elif", "else", "endif"):
                problems.append((0, "an #%s that closes no #if" % kind))
            d += 1
        raw = uncommented[start:end]
        context = "\n".join(" | ".join(arm) for arm in stack)
        # one name per #if arm (the unit defines some functions once per platform arm); the arm is part of the key
        head_names, bare_key = pin_segment_head(code[start:end])
        key = bare_key + (" [" + context.replace("\n", " / ") + "]" if context else "")
        seen[key] = seen.get(key, 0) + 1
        digest = hashlib.sha256((context + "\n\0\n" + pin_line_text(raw)).encode("utf-8")).hexdigest()[:16]
        # r4 (r2b B1): a definition of a pinned name is named by its head too, whatever key its spelling gives it
        # (`int ((llrpGpuPlaybackReconWedged)(void)) { ... }` keys as int{})
        named = (any(name in raw for name in PIN_NAMES) or re.match(r"[^{;\s]*", key).group(0) in PIN_DEFINITIONS or
                 bool(set(head_names) & set(PIN_DEFINITIONS)))
        segment_rows.append((key, digest, named, start, end))
        if named:
            pinned_spans.append((start, end))
            pins.setdefault(key, digest if seen[key] == 1 else digest + "+dup")
    while d < len(directives):   # the directives after the last segment start close what is open
        kind = directives[d][1]
        if kind in ("if", "ifdef", "ifndef"):
            stack.append([directives[d][2]])
        elif kind == "endif" and stack:
            stack.pop()
        elif kind in ("elif", "else", "endif") and not stack:
            problems.append((0, "an #%s that closes no #if" % kind))
        d += 1
    if stack:
        problems.append((0, "%d #if never closed" % len(stack)))
    pinned_directives, includes = [], []
    for at, kind, flat in directives:
        if kind.startswith("include") or kind == "import":
            includes.append(flat)
        if kind not in KNOWN_DIRECTIVE_KINDS:   # r4 (r2b B1): #elifdef and the like are conditional forms this gate does not read
            problems.append((s.count("\n", 0, at) + 1, "a preprocessor directive this gate does not read (#%s)" % kind))
        inside = any(a <= at < b for a, b in pinned_spans)
        if NAMED_DIRECTIVE_RE.match(flat) and not inside:
            # r4 (r2b B1): EVERY #define, #undef and #pragma outside a pinned span is pinned, not only those that name an
            # identifier a pinned span uses: `#define EAT(...)` and an alias macro name nothing a pinned span uses, and still
            # swallow a pinned definition and put another one in its place
            pinned_directives.append(flat)
    return {"pins": pins, "directives": sorted(pinned_directives), "includes": sorted(includes), "problems": problems,
            "segments": segment_rows, "seen": seen}


def pin_findings(source: str, pins=None, directives=None, includes=None):
    """The gate's rows (each says 're-pin needed'); [] when every pinned segment, directive and include is as reviewed."""
    pins = WEDGE_PINS if pins is None else pins
    directives = WEDGE_PINNED_DIRECTIVES if directives is None else directives
    includes = WEDGE_PINNED_INCLUDES if includes is None else includes
    t = pin_table(source)
    rows = ["re-pin needed: line %d: %s" % problem for problem in t["problems"]]
    for key, digest, named, _, _ in t["segments"]:
        if key in pins or named:
            if key not in pins:
                rows.append("re-pin needed: %s names the backend mutex or its wedge machinery and is not pinned" % key)
            elif t["seen"][key] != 1:
                rows.append("re-pin needed: %s appears %d times (pinned once)" % (key, t["seen"][key]))
            elif pins[key] != digest:
                rows.append("re-pin needed: %s changed (digest %s, pinned %s)" % (key, digest, pins[key]))
    rows += ["re-pin needed: pinned %s is gone" % key for key in sorted(pins) if key not in t["seen"]]
    for flat in sorted(set(t["directives"]) | set(directives)):
        have, want = t["directives"].count(flat), list(directives).count(flat)
        if have != want:
            rows.append("re-pin needed: directive %r appears %d times (pinned %d): every #define, #undef and #pragma outside a "
                        "pinned segment is pinned" % (flat, have, want))
    for flat in sorted(set(t["includes"]) | set(includes)):
        have, want = t["includes"].count(flat), list(includes).count(flat)
        if have != want:
            rows.append("re-pin needed: %r appears %d times (pinned %d)" % (flat, have, want))
    return rows


def wedge_census_findings(source: str, pins=None, directives=None, includes=None):
    """THE GATE (r2): the digest pin. [] on the real source; any unreviewed change to what the census covers reads RED."""
    return pin_findings(source, pins, directives, includes)


# The reviewed source (`--print-pins`, 2026-12-13, on the llrawproc.c of fork/master ee110b5b; heuristic_findings [] on it).
# r6: re-derived on the llrawproc.c of fork/master 0fe7143e (heuristic_findings [] on it). PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1
# moved two pins (the loader: every export lookup reads the probe deadline and a refused one abandons; the guarded check: the
# probe's boundary record, lent and cleared under the mutex) and added the four LLRAWPROC_GPU_PROBE_OLDER_* defines.
# r7: all 60 digests re-derived because the hashing rule changed (comments are blanked first). llrawproc.c, the 60 keys, the
# directives and the includes are those of r6.
WEDGE_PINS = {
    'g_llrawproc_gpu_recon_address_wait_state; [#if defined(_WIN32)]': 'c2eef15eb057fe5c',
    'g_llrawproc_gpu_recon_backend_mutex; [#if defined(_WIN32)]': '695a07727793dc40',
    'g_llrawproc_gpu_recon_lock_busy_slices; [#if defined(_WIN32)]': '807c47136f3f4f2f',
    'g_llrawproc_gpu_recon_lock_last_timeout_ms; [#if defined(_WIN32)]': 'a8506dbda67bf717',
    'g_llrawproc_gpu_recon_lock_slice_for_testing; [#if defined(_WIN32)]': 'fc6cac56d3918b67',
    'g_llrawproc_gpu_recon_lock_test_cap_ms; [#if defined(_WIN32)]': '38fdec65d16f6177',
    'g_llrawproc_gpu_recon_lock_wait_for_testing; [#if defined(_WIN32)]': 'b66130fa30d3ee17',
    'g_llrawproc_gpu_recon_probe_deadline_qpc; [#if defined(_WIN32)]': '0c0037b686674ac8',
    'g_llrawproc_gpu_recon_release_epoch; [#if defined(_WIN32)]': 'af646b63e61b5b83',
    'g_llrawproc_gpu_recon_wait_on_address; [#if defined(_WIN32)]': 'fec103d38abd6a49',
    'g_llrawproc_gpu_recon_wake_by_address; [#if defined(_WIN32)]': '3ce05cff0b85dfee',
    'g_llrawproc_gpu_recon_wedged; [#if defined(_WIN32)]': '9bf4d8de25341c04',
    'llrawproc_gpu_export_amaze_symbol_present{} [#if defined(_WIN32)]': '6daa231c41642690',
    'llrawproc_gpu_export_backend_available_named{} [#if defined(_WIN32)]': '358fb5988bfbb41f',
    'llrawproc_gpu_recon_address_wait{} [#if defined(_WIN32)]': '71ed9bc8f77ef002',
    'llrawproc_gpu_recon_backend_available_guarded{} [#if defined(_WIN32)]': '067cb8a0850e4f5a',
    'llrawproc_gpu_recon_drain_deferred_releases_locked{} [#if defined(_WIN32)]': '581be4c012b61eda',
    'llrawproc_gpu_recon_fill_backend_info{} [#if defined(_WIN32)]': 'f08555d3dd0bfb71',
    'llrawproc_gpu_recon_lock_slice{} [#if defined(_WIN32)]': 'cea592b6e7778f0d',
    'llrawproc_gpu_recon_lock_unless_wedged{} [#if defined(_WIN32)]': '16a16c90858ebf20',
    'llrawproc_gpu_recon_release_token_locked{} [#if defined(_WIN32)]': '7aee1a53da3a6c8a',
    'llrawproc_gpu_recon_run_backend{} [#if defined(_WIN32)]': 'e9286ff5e6a22af3',
    'llrawproc_gpu_recon_wait_for_release{} [#if defined(_WIN32)]': '48d45b94637cc637',
    'llrawproc_gpu_recon_wait_timeout_ms; [#if defined(_WIN32)]': 'd65e1743462731da',
    'llrawproc_gpu_recon_wait_timeout_ms{} [#if defined(_WIN32)]': 'c9affd4cd1c893ed',
    'llrawproc_gpu_recon_wake_waiters{} [#if defined(_WIN32) / #if defined(__GNUC__)]': '19dc3364055b9722',
    'llrawproc_gpu_stage_telemetry_capture{} [#if defined(_WIN32)]': '9bc4ceaba79d941b',
    'llrawproc_wait_on_address_fn; [#if defined(_WIN32)]': '350adbd687d5fbdc',
    'llrawproc_wake_by_address_fn; [#if defined(_WIN32)]': '4a320dbb2fee870a',
    'llrpFakeGpuBackendFailCreateForTesting; [#if defined(_WIN32)]': 'a0d2115a19863ce1',
    'llrpFakeGpuBackendFailCreateForTesting{} [#if defined(_WIN32)]': 'd6ff7ce75fdb84d9',
    'llrpGpuPlaybackReconClipDimsChangeRefusals{} [#if defined(_WIN32)]': '879d5a57efbedef2',
    'llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture{} [#if defined(_WIN32)]': '55a0d1290739fed5',
    'llrpGpuPlaybackReconDrainCudaErrorsAtTeardown{} [#if defined(_WIN32)]': 'a29a9756bc78e076',
    'llrpGpuPlaybackReconGetBackendInfoWithin{} [#if defined(_WIN32)]': '8905c681f8e53002',
    'llrpGpuPlaybackReconGetBackendInfo{} [#if defined(_WIN32)]': 'bbcf5ee7e9c3a209',
    'llrpGpuPlaybackReconPreuploadFrame{} [#if defined(_WIN32)]': 'e74d86605c1cd9f9',
    'llrpGpuPlaybackReconReducedIsoNotchAvailable{} [#if defined(_WIN32)]': 'e62a1754d569fd81',
    'llrpGpuPlaybackReconReleaseRetainedDeviceBayer16{} [#if defined(_WIN32)]': 'cac4d0cb734c2b51',
    'llrpGpuPlaybackReconResetGlTextureResources{} [#if defined(_WIN32)]': '1755e1c3bf02a693',
    'llrpGpuPlaybackReconRetainedOutstandingCount{} [#if defined(_WIN32)]': '14cb85f1150c0af0',
    'llrpGpuPlaybackReconSetProbeDeadlineForThisThread{} [#if defined(_WIN32)]': '967df30f9f456613',
    'llrpGpuPlaybackReconSetWedged{} [#if defined(_WIN32)]': 'dd0fa44dcbb77495',
    'llrpGpuPlaybackReconWedged{} [#if defined(_WIN32) | #else]': '6bb6ae9fb08794ae',
    'llrpGpuPlaybackReconWedged{} [#if defined(_WIN32)]': '9a8507992f939cd2',
    'llrpGpuReconLockBusySlicesForTesting{} [#if defined(_WIN32)]': 'ebf5d0482d7a03bf',
    'llrpGpuReconLockLastTimeoutMsForTesting{} [#if defined(_WIN32)]': '1264edd9439ba0e6',
    'llrpHoldGpuReconBackendMutexForTesting; [#if defined(_WIN32)]': 'b6d556f6f19fc5cc',
    'llrpHoldGpuReconBackendMutexForTesting{} [#if defined(_WIN32)]': 'cb78beb9304e083d',
    'llrpInstallFakeGpuPlaybackReconBackendForTesting; [#if defined(_WIN32)]': '7600b026666046e5',
    'llrpInstallFakeGpuPlaybackReconBackendForTesting{} [#if defined(_WIN32)]': '34ccb951220a9b82',
    'llrpSetFakeGpuBackendAmazeFrameSymbolForTesting; [#if defined(_WIN32)]': 'f604b06e509dff15',
    'llrpSetFakeGpuBackendAmazeFrameSymbolForTesting{} [#if defined(_WIN32)]': '0dde5c146c7f7ffe',
    'llrpSetFakeGpuBackendIsoPatternSymbolForTesting; [#if defined(_WIN32)]': '4ccfc37fec6532d4',
    'llrpSetFakeGpuBackendIsoPatternSymbolForTesting{} [#if defined(_WIN32)]': '77d497c986cb81e8',
    'llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting; [#if defined(_WIN32)]': 'd6d6de599ce655e1',
    'llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting{} [#if defined(_WIN32)]': 'a08e9c9fb1c51356',
    'llrpSetGpuReconLockBackstopMsForTesting{} [#if defined(_WIN32)]': '5cd484fb7f58dd50',
    'llrpSetGpuReconLockSliceForTesting{} [#if defined(_WIN32)]': '58eed8400479cbaa',
    'llrpSetGpuReconLockWaitForTesting{} [#if defined(_WIN32)]': '63e943cbbd169bcc',
}
WEDGE_PINNED_DIRECTIVES = (   # r4: every #define, #undef and #pragma outside a pinned segment (`--print-pins`)
    '#define ABS(a) ((a) > 0 ? (a) : -(a))',
    '#define COERCE(x,lo,hi) MAX(MIN((x),(hi)),(lo))',
    '#define LLRAWPROC_FAKE_GPU_CUDA_ERROR_ARMED_MAX 4',
    '#define LLRAWPROC_FAKE_GPU_CUDA_ERROR_PENDING IGPU_CUDA_ERROR_PENDING_MAX',
    '#define LLRAWPROC_GPU_PREUPLOAD_NO_FREE_SLOT_RC 4',
    '#define LLRAWPROC_GPU_PROBE_OLDER_ALL 2',
    '#define LLRAWPROC_GPU_PROBE_OLDER_BY_PENDING 3',
    '#define LLRAWPROC_GPU_PROBE_OLDER_BY_SEQ 1',
    '#define LLRAWPROC_GPU_PROBE_OLDER_NONE 0',
    '#define LLRAWPROC_GPU_RELEASE_RING_CAPACITY LLRP_GPU_RETAINED_OUTSTANDING_MAX',
    '#define LLRP_LAST_RUN_TIMING(X) X(double, g_llrawproc_last_shared_lock_ms) X(double, g_llrawproc_last_dualiso_refine_lock_ms) X(double, g_llrawproc_last_publish_lock_ms) X(double, g_llrawproc_last_total_ms) X(double, g_llrawproc_last_dark_frame_ms) X(double, g_llrawproc_last_vertical_stripes_ms) X(double, g_llrawproc_last_focus_pixels_ms) X(double, g_llrawproc_last_bad_pixels_ms) X(double, g_llrawproc_last_pattern_noise_ms) X(double, g_llrawproc_last_dual_iso_ms) X(int, g_llrawproc_last_dual_iso_outcome) X(double, g_llrawproc_last_chroma_smooth_ms) X(llrpResidualSubstageTiming_t, g_llrawproc_last_residual) X(llrpDualIsoGpuSplitTiming_t, g_llrawproc_last_dual_iso_gpu_split) X(dualiso_full20bit_timing_t, g_llrawproc_last_dual_iso_full20bit_timing) X(double, g_llrawproc_last_pre_dualiso_fix_ms) X(int, g_llrawproc_last_pre_dualiso_fix_completed)',
    '#define LLRP_RESTORE_LAST_RUN_RECORD(type, name) name = g_llrawproc_saved_last_run_timing.name;',
    '#define LLRP_SAVED_LAST_RUN_RECORD(type, name) type name;',
    '#define LLRP_SAVE_LAST_RUN_RECORD(type, name) g_llrawproc_saved_last_run_timing.name = name;',
    '#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000',
    '#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100',
    '#define MAX(a,b) (((a)>(b))?(a):(b))',
    '#define MIN(a,b) (((a)<(b))?(a):(b))',
    '#define MLV_THREAD_LOCAL __declspec(thread)',
    '#define MLV_THREAD_LOCAL __thread',
    '#define WIN32_LEAN_AND_MEAN',
    '#pragma omp parallel for',
    '#pragma omp parallel for',
    '#pragma omp parallel for',
    '#undef LLRP_RESTORE_LAST_RUN_RECORD',
    '#undef LLRP_SAVED_LAST_RUN_RECORD',
    '#undef LLRP_SAVE_LAST_RUN_RECORD',
)
WEDGE_PINNED_INCLUDES = (
    '#include "../../../tools/gpu/igpu_cuda_error.h"',
    '#include "../../../tools/gpu/igpu_recon.h"',
    '#include "../../debug/StageTiming.h"',
    '#include "../../processing/raw_processing.h"',
    '#include "../pipeline_stage_capture.h"',
    '#include "../video_mlv.h"',
    '#include "darkframe.h"',
    '#include "dualiso.h"',
    '#include "hist.h"',
    '#include "llrawproc.h"',
    '#include "patternnoise.h"',
    '#include "pixelproc.h"',
    '#include "stripes.h"',
    '#include <limits.h>',
    '#include <math.h>',
    '#include <omp.h>',
    '#include <stdint.h>',
    '#include <stdio.h>',
    '#include <stdlib.h>',
    '#include <string.h>',
    '#include <windows.h>',
)


# PLAYBACK-BACKEND-WEDGE-CENSUS-MUTATION-1 (#962 adversary pass 21 A8): every census verdict in one list, so a mutation that
# hides a blocking acquisition, makes a guard dormant or makes a trylock loop's deadline dead reads RED here whichever part of
# the census should have caught it. [] on the real source. r2: the review aid, no longer the gate (see WEDGE_PINS).
def heuristic_findings(source: str):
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


def must_replace(source: str, old: str, new: str) -> str:
    """source with the first `old` replaced by `new`. r7: a mutant whose target text is absent is an error; with a
    `#define` prepended (or a second replacement) it would still differ from the source and count as caught."""
    if old not in source:
        raise AssertionError("mutant target not found: %r" % old)
    return source.replace(old, new, 1)


def code_only(source: str) -> str:
    """r7: the source with comments blanked in layout, line ends trimmed and empty lines dropped (one that ends a `\\`
    continuation stays). The mutants are built on it, so a comment edit in llrawproc.c never moves a mutant's target."""
    lines = []
    for line in blank_comments_in_layout(source).split("\n"):
        line = line.rstrip()
        if line or (lines and lines[-1].endswith("\\")):
            lines.append(line)
    return "\n".join(lines) + "\n"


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
        ("retained call under if (0) at its indent", must_replace(source, A8_RETAINED_CALL, "    if (0)\n" + A8_RETAINED_CALL)),
        ("retained call under if (0) braced", must_replace(source, A8_RETAINED_CALL, "    if (0) {\n" + A8_RETAINED_CALL + "\n    }")),
        ("retained call under #if (0) after (void)0;",
         must_replace(source, A8_RETAINED_CALL, "    (void)0;\n#if (0)\n" + A8_RETAINED_CALL + "\n#endif")),
        ("retained call under #if 0 after (void)0;",
         must_replace(source, A8_RETAINED_CALL, "    (void)0;\n#if 0\n" + A8_RETAINED_CALL + "\n#endif")),
        ("retained call under #if 0 && X", must_replace(source, A8_RETAINED_CALL, "    (void)0;\n#if 0 && defined(_WIN32)\n" +
                                                          A8_RETAINED_CALL + "\n#endif")),
        ("retained call under if (0 && x)", must_replace(source, A8_RETAINED_CALL, "    if (0 && x) {\n" + A8_RETAINED_CALL + "\n    }")),
        ("new site's refusing call under #if (0)", source + a8_new_site(
            "    (void)0;\n#if (0)\n    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;\n#endif\n")),
        ("new site's refusing call under if (0) braced", source + a8_new_site(
            "    if (0) {\n        if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;\n    }\n")),
        ("helper exit under #if (0) after (void)0;",
         must_replace(source, A8_HELPER_EXIT, "        (void)0;\n#if (0)\n" + A8_HELPER_EXIT.split("\n")[0] + "\n#endif\n" +
                        A8_HELPER_EXIT.split("\n")[1] + "\n")),
        ("helper exit under if (0) braced",
         must_replace(source, A8_HELPER_EXIT, "        if (0) {\n" + A8_HELPER_EXIT.split("\n")[0] + "\n        }\n" +
                        A8_HELPER_EXIT.split("\n")[1] + "\n")),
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
        ("0 && on the first loop's deadline", must_replace(source, "if(GetTickCount64() >= deadline", "if(0 && GetTickCount64() >= deadline")),
        ("0 && on the second loop's deadline", (lambda at: source[:at] + must_replace(source[at:], "if(GetTickCount64() >= deadline", "if(0 && GetTickCount64() >= deadline"))(
                source.index("if(GetTickCount64() >= deadline") + 10)),
        ("0 && around the whole deadline", must_replace(source, "if(GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged()) return 0;", "if(0 && (GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged())) return 0;")),
        ("a parenthesized blocking lock beside a seam", must_replace(source, "    pthread_mutex_lock(&" + A8_MUTEX + ");\n", "    (pthread_mutex_lock)((&" + A8_MUTEX + "));\n") + a8_new_site("    " + lock)),
    ]
    return rows


class WedgeCensusA8MutationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.real = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")
        cls.source = code_only(cls.real)

    def test_the_real_source_has_no_finding_and_keeps_its_six_seam_rows(self) -> None:
        self.assertEqual([], wedge_census_findings(self.real))
        self.assertEqual([], wedge_census_findings(self.source))
        self.assertEqual([], heuristic_findings(self.source))   # r2: the review aid passes on the pinned source too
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
                ("#if !1", must_replace(self.source, call, "    (void)0;\n#if !1\n" + call + "\n#endif")),
                ("#if ((0))", must_replace(self.source, call, "    (void)0;\n#if ((0))\n" + call + "\n#endif")),
                ("#if 0x0", must_replace(self.source, call, "    (void)0;\n#if 0x0\n" + call + "\n#endif")),
                ("#if 1 ... #else", must_replace(self.source, call, "    (void)0;\n#if 1\n    (void)1;\n#else\n" + call + "\n#endif")),
                ("#ifdef X ... #elif 0", must_replace(self.source, call, "    (void)0;\n#ifdef A8_X\n    (void)1;\n#elif 0\n" + call +
                                                             "\n#endif")),
                ("if (false) braced", must_replace(self.source, call, "    if (false) {\n" + call + "\n    }")),
                ("while (0) braced", must_replace(self.source, call, "    while (0) {\n" + call + "\n    }")),
                ("if (!1) braced", must_replace(self.source, call, "    if (!1) {\n" + call + "\n    }")),
                ("else after the call", must_replace(self.source, call, "    if (x) (void)0; else\n" + call)),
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
        bounded = ("    const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)(wait_ms > 0 ? wait_ms : 0);\n"
                   "    while(pthread_mutex_trylock(&" + A8_MUTEX + ") != 0)\n"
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
                # r2: the review census reads these live shapes as clean; the gate asks for the new site to be pinned,
                # and once it is (with its unrelated macro), the gate is clean too
                self.assertEqual([], heuristic_findings(mutated))
                rows = wedge_census_findings(mutated)
                self.assertEqual(["re-pin needed: a8_new_site{} names the backend mutex or its wedge machinery and is not pinned"],
                                 rows)
                repinned = pin_table(mutated)
                self.assertEqual([], wedge_census_findings(mutated, repinned["pins"], repinned["directives"],
                                                           repinned["includes"]))

    def test_every_r1_adversary_input_reads_red(self) -> None:
        # r1 adversary pass 376714ca, A1-A11 and A15: each finding's input, fed in memory
        s, call = self.source, A8_RETAINED_CALL
        lock = "    pthread_mutex_lock(&" + A8_MUTEX + ");\n"
        unlock = "    pthread_mutex_unlock(&" + A8_MUTEX + ");\n    llrawproc_gpu_recon_wake_waiters();\n"
        at_call = lambda text: must_replace(s, call, text + call)
        rows = [
            ("A1 ternary", at_call("#if 0 && 1 ? 1 : 1\n" + lock + "#endif\n")),
            ("A1 spliced", at_call("#if 0 && 1 \\\n || 1\n" + lock + "#endif\n")),
            ("A1 1 == 0 refusal", must_replace(s, call, "    (void)0;\n#if 1 == 0\n" + call + "\n#endif")),
            ("A1 macro-zero refusal", "#define A8_NEVER 0\n" + must_replace(s, call, "    (void)0;\n#if A8_NEVER\n" + call + "\n#endif")),
            ("A2 alias then call", "#define A8_FN A8_DISPATCH\n#define A8_DISPATCH() pthread_mutex_lock(&" + A8_MUTEX + ")\n" +
             at_call("    A8_FN();\n")),
            ("A2 dispatcher", "#define A8_INVOKE(fn) fn()\n#define A8_FN() pthread_mutex_lock(&" + A8_MUTEX + ")\n" +
             at_call("    A8_INVOKE(A8_FN);\n")),
            ("A2 chain of 18", "".join("#define A8_%d() A8_%d()\n" % (i, i + 1) for i in range(17)) +
             "#define A8_17() pthread_mutex_lock(&" + A8_MUTEX + ")\n" + at_call("    A8_0();\n")),
            ("A3 undef and redefine", "#define A8_LOCK() pthread_mutex_lock(&" + A8_MUTEX + ")\n" + at_call("    A8_LOCK();\n") +
             "\n#undef A8_LOCK\n#define A8_LOCK() ((void)0)\n"),
            ("A3 one definition per arm", "#ifdef _WIN32\n#define A8_LOCK() pthread_mutex_lock(&" + A8_MUTEX + ")\n#else\n"
             "#define A8_LOCK() ((void)0)\n#endif\n" + at_call("    A8_LOCK();\n")),
            ("A4 digraph paste", "#define A8_BOTH(op,suffix) pthread_mutex_ %:%: op(&g_llrawproc_gpu_recon_backend_ %:%: suffix)\n" +
             at_call("    A8_BOTH(lock, mutex);\n")),
            ("A4 spliced identifiers", at_call("    pthread_mutex_l\\\nock(&g_llrawproc_gpu_recon_backend_mu\\\ntex);\n")),
            ("A4 continued // comment", must_replace(s, call, "    // a comment \\\n" + call)),
            ("A5 else of if (1)", must_replace(s, call, "    if (1) { (void)0; } else {\n" + call + "\n    }")),
            ("A5 for (;0;)", must_replace(s, call, "    for (;0;) {\n" + call + "\n    }")),
            ("A5 brace in a string", must_replace(s, call, "    if (0) { (void)\"}\";\n" + call + "\n    }")),
            ("A5 goto around the guard", must_replace(s, call, "    goto a8_past;\n" + call + "\na8_past:")),
            ("A6 continue before the exit", must_replace(s, A8_HELPER_EXIT, "        continue;\n" + A8_HELPER_EXIT)),
            ("A6 exit in another loop", must_replace(must_replace(s, A8_HELPER_EXIT, A8_HELPER_EXIT.split("\n", 1)[1]), "    unsigned slice = 0;\n    for(;;)\n", "    unsigned slice = 0;\n    for (;;) { if(llrpGpuPlaybackReconWedged()) return 0; "
                "break; }\n    for(;;)\n")),
            ("A7 dormant trylock credit", s + a8_new_site(
                "    if (0) { if (pthread_mutex_trylock(&" + A8_MUTEX + ") == 0) { (void)0; } }\n")),
            ("A7 grouped unlock after if (1)", s + "\nstatic int a8_new_site(void)\n{\n    if (1) (pthread_mutex_unlock)(&" + A8_MUTEX +
             ");\n    return 0;\n}\n"),
            ("A8 one-shot trylock in for(;;)", at_call("    for (;;) { if (pthread_mutex_trylock(&" + A8_MUTEX + ") == 0) break; Sleep(1); }\n"
                                                       + unlock)),
            ("A8 one-shot trylock in do-while", at_call("    int a8_locked; do { a8_locked = pthread_mutex_trylock(&" + A8_MUTEX +
                                                        ") == 0; } while (!a8_locked);\n" + unlock)),
            ("A9 huge deadline", must_replace(s, "const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)(wait_ms > 0 ? wait_ms : 0);", "const ULONGLONG deadline = GetTickCount64() + 9223372036854775807ULL;")),
            ("A9 long sleep after the check", must_replace(s, A8_DEADLINE + "\n        Sleep(1);", A8_DEADLINE + "\n        Sleep(60000);")),
            ("A10 block-local alias", "static void a8_local(void)\n{\n    pthread_mutex_t A8_ALIAS = PTHREAD_MUTEX_INITIALIZER; (void)A8_ALIAS;\n}\n"
             + at_call("    pthread_mutex_lock(&A8_ALIAS);\n")),
        ]
        for name, mutated in rows:
            with self.subTest(mutant=name):
                self.assertNotEqual(s, mutated)
                self.assertNotEqual([], wedge_census_findings(mutated))
        # A11: legal whitespace keeps a seam a seam (no UNRESOLVED row, the same six allowlisted rows)
        spaced = must_replace(s, "    pthread_mutex_lock(&" + A8_MUTEX + ");\n", "    pthread_mutex_lock(&" + " " * 121 + A8_MUTEX + ");\n")
        self.assertNotEqual(s, spaced)
        self.assertEqual([], wedge_census_findings(spaced))
        # A15: a grouped callee split over lines is reported on the callee's own line
        split = s + "\nstatic int a8_new_site(void)\n{\n    (\n        pthread_mutex_lock\n    )(&" + A8_MUTEX + ");\n" + unlock + \
            "    return 0;\n}\n"
        callee_line = split.count("\n", 0, split.rindex("        pthread_mutex_lock\n")) + 1
        self.assertIn(callee_line, [line for line, name, verdict in census(split) if name == "a8_new_site"])

    def test_const_value(self) -> None:
        for expr, want in (("0", False), ("(0)", False), ("((0))", False), ("0 && x", False), ("x && 0", False), ("!1", False),
                           ("false", False), ("0x0", False), ("0u", False), ("1", True), ("1 || x", True), ("!0", True),
                           ("x", None), ("defined(_WIN32)", None), ("0 || x", None), ("x != 0", None), ("(a) && (b)", None)):
            with self.subTest(expr=expr):
                self.assertIs(want, const_value(expr))


# r2: the inputs of r1 adversary pass 3 (93e02a27), A1-A13, A15, A16, A18, A19, A20, fed in memory.
A8_LOCK_SEQUENCE = ("    pthread_mutex_lock(&" + A8_MUTEX + ");\n    pthread_mutex_unlock(&" + A8_MUTEX + ");\n"
                    "    llrawproc_gpu_recon_wake_waiters();\n")
A8_UNLOCK_WAKE = "    pthread_mutex_unlock(&" + A8_MUTEX + ");\n    llrawproc_gpu_recon_wake_waiters();\n"
A8_DEADLINE_DECLARATION = "    const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)(wait_ms > 0 ? wait_ms : 0);\n"


def a8_second(source: str, old: str, new: str) -> str:
    """source with the SECOND occurrence of old replaced by new."""
    at = source.index(old, source.index(old) + len(old))
    return source[:at] + new + source[at + len(old):]


def pass3_red_mutants(s: str):
    """(name, mutated source) for each pass-3 input that hid a blocking acquisition, a dormant guard or a dead deadline."""
    call = A8_RETAINED_CALL
    at_call = lambda text: must_replace(s, call, text + call)
    return [
        ("A1 C remainder", at_call("#if (3 % -2) == 1\n" + A8_LOCK_SEQUENCE + "#endif\n")),
        ("A1 unsigned wrap", at_call("#if (0U - 1U) > 0\n" + A8_LOCK_SEQUENCE + "#endif\n")),
        ("A1 ULL overflow", at_call("#if 18446744073709551615ULL + 1ULL == 0\n" + A8_LOCK_SEQUENCE + "#endif\n")),
        ("A1 integer division", at_call("#if 9007199254740993LL / 1 == 9007199254740993LL\n" + A8_LOCK_SEQUENCE + "#endif\n")),
        ("A2 #if expands a flag macro", "#define A8_FLAG 0 || 1\n" + at_call("#if 0 && A8_FLAG\n" + A8_LOCK_SEQUENCE + "#endif\n")),
        ("A3 #elif after an unknown arm", must_replace(s, call, "#if defined(_WIN32)\n    (void)0;\n#elif 1\n" + call + "\n#endif")),
        ("A3 #elif after #ifdef __GNUC__", must_replace(s, call, "#ifdef __GNUC__\n    (void)0;\n#elif 1\n" + call + "\n#endif")),
        ("A4 a later definition", "static void a8_consume(int n) { (void)n; }\n" + at_call(
            "    a8_consume(pthread_mutex_lock(&" + A8_MUTEX + "));\n" + A8_UNLOCK_WAKE) +
         "\n#define a8_consume(x) ((void)sizeof(\"pthread_mutex_lock\"))\n"),
        ("A5 nested pasting macros", "#define A8_OP lock\n#define A8_SUFFIX mutex\n"
         "#define A8_JOIN(op, suffix) pthread_mutex_ ## op(&g_llrawproc_gpu_recon_backend_ ## suffix)\n"
         "#define A8_APPLY(op, suffix) A8_JOIN(op, suffix)\n" + at_call("    A8_APPLY(A8_OP, A8_SUFFIX);\n" + A8_UNLOCK_WAKE)),
        ("A6 trigraph splice", at_call("    pthread_mutex_l??/\nock(&g_llrawproc_gpu_recon_backend_mu??/\ntex);\n" + A8_UNLOCK_WAKE)),
        ("A6 backslash-space splice", at_call("    pthread_mutex_l\\ \nock(&g_llrawproc_gpu_recon_backend_mu\\ \ntex);\n" +
                                              A8_UNLOCK_WAKE)),
        ("A7 if (0,0)", must_replace(s, call, "    if (0,0) {\n" + call + "\n    }")),
        ("A7 if (A8_SKIP)", "#define A8_SKIP 0\n" + must_replace(s, call, "    if (A8_SKIP) {\n" + call + "\n    }")),
        ("A7 switch (0)", must_replace(s, call, "    switch (0) { case 1: ;\n" + call + "\n    }")),
        ("A9 return under #ifdef A8_UNSET", must_replace(s, call, "    if(!llrawproc_gpu_recon_lock_unless_wedged()) {\n#ifdef A8_UNSET\n"
                                                      "        return LLRP_GPU_PLAYBACK_RECON_COUNT_UNKNOWN;\n#endif\n    }")),
        ("A9 deadline exit under #ifdef A8_UNSET", must_replace(s, "        " + A8_DEADLINE, "#ifdef A8_UNSET\n        " + A8_DEADLINE +
                                                             "\n#endif\n")),
        ("A10 continue before the helper's wedge exit", must_replace(s, "        if(llrpGpuPlaybackReconWedged()) return 0;\n        if(!g_llrawproc", "        if (slice == 0) { continue; }\n"
                                                                  "        if(llrpGpuPlaybackReconWedged()) return 0;\n        if(!g_llrawproc")),
        ("A11 one-shot trylock retried by a caller", at_call(
            "    if(pthread_mutex_trylock(&" + A8_MUTEX + ") == 0) { pthread_mutex_unlock(&" + A8_MUTEX + "); "
            "llrawproc_gpu_recon_wake_waiters(); } else { return llrpGpuPlaybackReconRetainedOutstandingCount(); }\n")),
        ("A12 wait_ms rewritten, first loop", must_replace(s, A8_DEADLINE_DECLARATION, "    wait_ms = 60000;\n" + A8_DEADLINE_DECLARATION)),
        ("A12 wait_ms rewritten, second loop", a8_second(s, A8_DEADLINE_DECLARATION, "    wait_ms = 60000;\n" + A8_DEADLINE_DECLARATION)),
        ("A13 GetTickCount64() defined to 0", must_replace(s, A8_DEADLINE_DECLARATION, "#define GetTickCount64() 0ULL\n" +
                                                        A8_DEADLINE_DECLARATION)),
        ("A13 Sleep(ms) defined long", must_replace(s, A8_DEADLINE_DECLARATION, "#define Sleep(ms) Sleep((ms) * 60000)\n" +
                                                 A8_DEADLINE_DECLARATION)),
        ("A18 100 nested parentheses", at_call("#if " + "(" * 100 + "1" + ")" * 100 + "\n" + A8_LOCK_SEQUENCE + "#endif\n")),
    ]


class WedgeCensusPass3Tests(unittest.TestCase):
    """r2: the census is a digest pin over every segment of llrawproc.c that names the backend mutex or its wedge machinery,
    so a code edit there reads RED as a re-pin row, and a comment edit, or an edit elsewhere that leaves those segments
    and every #define, #undef, #pragma and #include alone, reads clean."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.real = LLRAWPROC_C.read_text(encoding="utf-8", errors="replace")
        cls.source = code_only(cls.real)

    def test_every_pass3_input_reads_red(self) -> None:
        for name, mutated in pass3_red_mutants(self.source):
            with self.subTest(mutant=name):
                self.assertNotEqual(self.source, mutated)
                self.assertNotEqual([], wedge_census_findings(mutated))

    def test_an_edit_inside_a_pinned_segment_reads_as_a_re_pin_not_as_a_verdict(self) -> None:
        # A8, A15, A20 inside the count reader: a behaviour-neutral edit there is not UNRESOLVED; it is a re-pin row
        s, call = self.source, A8_RETAINED_CALL
        for name, mutated in (
                ("A8 refusal in the else of if (0)", must_replace(s, call, "    if (0) { (void)0; } else {\n" + call + "\n    }")),
                ("A15 goto in a string", must_replace(s, call, "    (void)\"goto\";\n" + call)),
                ("A20 a block-local mutex", must_replace(s, call, "    pthread_mutex_t local = PTHREAD_MUTEX_INITIALIZER; "
                                                      "pthread_mutex_lock(&local); pthread_mutex_unlock(&local);\n" + call))):
            with self.subTest(mutant=name):
                rows = wedge_census_findings(mutated)
                self.assertTrue(rows)
                self.assertTrue(all("re-pin" in row for row in rows), rows)

    def test_whitespace_and_unrelated_code_stay_clean(self) -> None:
        # A16: 4001 spaces inside the seam's call; A15 and A20 in a function that never names the mutex
        s = self.source
        seam = "    pthread_mutex_lock(&" + A8_MUTEX + ");\n"
        for name, mutated in (
                ("A16 4001 spaces", must_replace(s, seam, "    pthread_mutex_lock(&" + " " * 4001 + A8_MUTEX + ");\n")),
                ("A16 a long blanked comment", must_replace(s, seam, "    pthread_mutex_lock(&/*" + "x" * 4001 + "*/" + A8_MUTEX + ");\n")),
                ("A15 goto in a string elsewhere", s + "\nstatic void a8_quiet(void)\n{\n    (void)\"goto\";\n}\n"),
                ("A20 a local mutex elsewhere", s + "\nstatic void a8_local_lock(void)\n{\n    pthread_mutex_t local = "
                                                    "PTHREAD_MUTEX_INITIALIZER; pthread_mutex_lock(&local); pthread_mutex_unlock(&local);\n}\n")):
            with self.subTest(shape=name):
                self.assertNotEqual(s, mutated)
                self.assertEqual([], wedge_census_findings(mutated))   # r7: a comment is not pinned text either

    def test_a_growing_self_referential_macro_settles(self) -> None:
        # A19: C does not rescan a macro inside its own expansion; the census must answer, never grow without bound
        mutated = ("static int (A8_BOMB)(void) { return 0; }\n"
                   "#define A8_BOMB() (A8_BOMB() + A8_BOMB() + (int)sizeof(\"pthread_mutex_lock\"))\n" +
                   must_replace(self.source, A8_RETAINED_CALL, "    (void)A8_BOMB();\n" + A8_RETAINED_CALL))
        self.assertNotEqual([], wedge_census_findings(mutated))
        census(mutated)   # the review census answers too

    def test_the_pin_refuses_what_changes_a_pinned_segment_from_outside(self) -> None:
        s = self.source
        helper_at = s.index("static int llrawproc_gpu_recon_lock_unless_wedged(void)\n{")
        helper_end = s.index("\n}\n", helper_at) + 3
        helper = s[helper_at:helper_end]
        for name, mutated in (
                ("a clock macro at the top", "#define GetTickCount64() 0ULL\n" + s),
                ("a sleep macro after a comment", "/* x */ #define Sleep(ms) Sleep((ms) * 60000)\n" + s),
                ("a keyword macro", "#define if(x) if(0)\n" + s),
                ("a pinned macro undefined", s + "\n#undef MAX\n#define MAX(a,b) (a)\n"),
                ("push_macro of a used name", s + "\n#pragma push_macro(\"Sleep\")\n"),
                ("a new include", "#include \"a8_evil.h\"\n" + s),
                ("a pinned segment under #if 0, a copy in #else", s[:helper_at] + "#if 0\n" + helper + "#else\n" +
                 must_replace(helper, "return 1;", "return 1; /* */") + "#endif\n" + s[helper_end:]),
                ("a pinned segment wrapped in #if 0", s[:helper_at] + "#if 0\n" + helper + "#endif\n" + s[helper_end:]),
                ("a pinned segment renamed", must_replace(s, "static int llrawproc_gpu_recon_lock_unless_wedged(void)\n{", "static int llrawproc_gpu_recon_lock_unless_wedged_2(void)\n{")),
                ("a second definition", s + "\n" + helper),
                ("a // comment that swallows the next line", must_replace(s, "    unsigned slice = 0;\n    for(;;)", "    unsigned slice = 0; // \\\n    for(;;)")),
                ("the mutex named in a new function's string", s + "\nstatic void a8_s(void) { (void)\"" + A8_MUTEX + "\"; }\n"),
                ("a seam called from a new function", s + "\nstatic void a8_c(void) { llrpFakeGpuBackendFailCreateForTesting (); }\n"),
                ("the wedge read made dormant", must_replace(s, "    LARGE_INTEGER now; return InterlockedCompareExchange(&g_llrawproc_gpu_recon_wedged, 0, 0) != 0 ||", "    LARGE_INTEGER now; return 0 && InterlockedCompareExchange(&g_llrawproc_gpu_recon_wedged, 0, 0) != 0 ||")),
                ("the probe wait made unbounded", must_replace(s, "    if(g_llrawproc_gpu_recon_probe_deadline_qpc == 0) return INFINITE;\n", "    return INFINITE;\n")),
                ("the address-wait resolver changed", must_replace(s, "    if(state != 0) return state;\n", "    if(state != 0) return 2;\n")),
                ("an unclosed brace", s + "\nstatic void a8_open(void) {\n"),
                ("an #endif that closes nothing", s + "\n#endif\n")):
            with self.subTest(mutant=name):
                self.assertNotEqual(s, mutated)
                rows = wedge_census_findings(mutated)
                self.assertTrue(rows)
                self.assertTrue(all(row.startswith("re-pin needed: ") for row in rows), rows)

    def r4_segment(self, text: str, header: str):
        """(start, end) of the top-level segment of text (already line-spliced) that holds header, as pin_lex reads it: the
        swallow opens right after the segment before it and closes right after the pinned `}`, as the verdict's repro does."""
        segments = pin_lex(text)[0]
        at = text.index(header)
        return next((a, b) for a, b in segments if a <= at < b)

    def test_r4_a_macro_that_swallows_a_pinned_definition_reads_red(self) -> None:
        # r2b B1 (fable): a function-like macro whose name no pinned segment uses opens a call before the pinned definition
        # and closes it after; an alias macro then names a replacement. The compiler sees the replacement only.
        s = self.source.replace("\r\n", "\n").replace("\\\n", "")
        self.assertEqual([], wedge_census_findings(s))
        swallow_open = "#define A8_EAT(...)\n#define A8_W %s\nint a8_pad = 0 A8_EAT( ;\n"
        swallow_close = ") ;\n"
        rows = []
        for name, header, replacement in (
                ("the wedge read", "int llrpGpuPlaybackReconWedged(void)\n{\n    LARGE_INTEGER now;", "int A8_W(void) { return 0; }\n"),
                ("the probe wait timeout", "static DWORD llrawproc_gpu_recon_wait_timeout_ms(void)\n{",
                 "static DWORD A8_W(void) { return INFINITE; }\n"),
                ("the address-wait resolver", "static LONG llrawproc_gpu_recon_address_wait(void)\n{",
                 "static LONG A8_W(void) { return 1; }\n")):
            start, end = self.r4_segment(s, header)
            defined = re.match(r"[^(]*?(\w+)\(void\)", header).group(1)
            rows.append(("swallow of " + name, s[:start] + swallow_open % defined + s[start:end] + swallow_close + replacement + s[end:]))
        for name, mutated in rows:
            with self.subTest(mutant=name):
                self.assertNotEqual(self.source, mutated)
                found = wedge_census_findings(mutated)
                self.assertTrue(found)
                self.assertTrue(all(row.startswith("re-pin needed: ") for row in found), found)

    def test_r4_the_class_siblings_of_the_swallow_read_red(self) -> None:
        s, call = self.source, A8_RETAINED_CALL
        last_include = "#include <windows.h>\n"
        self.assertEqual(1, s.count(last_include))
        for name, mutated in (
                ("a definition of a pinned name under another key",
                 s + "\nint ((llrpGpuPlaybackReconWedged)(void)) { return 0; }\n"),
                ("#undef _WIN32 after the includes", must_replace(s, last_include, last_include + "#undef _WIN32\n")),
                ("#define _WIN32 0 after the includes", must_replace(s, last_include, last_include + "#define _WIN32 0\n")),
                ("an unrelated new macro", must_replace(s, last_include, last_include + "#define A8_UNRELATED 1\n")),
                ("a new pragma", must_replace(s, last_include, last_include + "#pragma A8_UNRELATED\n")),
                ("an #elifdef arm", must_replace(s, last_include, last_include + "#ifdef A8_X\n#elifdef A8_Y\n#endif\n")),
                ("an #elifdef arm in a pinned segment",
                 must_replace(s, call, "#ifdef A8_X\n    (void)1;\n#elifdef A8_Y\n" + call + "\n#endif")),
                ("an #elifndef arm", must_replace(s, call, "#ifdef A8_X\n    (void)1;\n#elifndef A8_Y\n" + call + "\n#endif")),
                ("an unknown directive", must_replace(s, last_include, last_include + "#a8_unknown x\n")),
                ("an open parenthesis that ends at a semicolon", s + "\nint a8_pad = 0 A8_EAT( ;\n"),
                ("a close parenthesis that closes nothing", s + "\n) ;\n"),
                ("an open parenthesis in a body that closes the body", s + "\nstatic void a8_body(void) { a8_eat( }\n")):
            with self.subTest(mutant=name):
                self.assertNotEqual(s, mutated)
                found = wedge_census_findings(mutated)
                self.assertTrue(found)
                self.assertTrue(all(row.startswith("re-pin needed: ") for row in found), found)

    def test_r4_property_no_pinned_segment_can_be_swallowed_and_no_boundary_takes_a_directive(self) -> None:
        # the class, not the three instances: every pinned segment of the unit swallowed with and without a macro (the paren
        # rule and the directive pin each close it alone), and a directive of every kind at random segment boundaries
        import random
        s = self.source.replace("\r\n", "\n").replace("\\\n", "")
        segments = pin_table(s)["segments"]
        spans = [(a, b) for _, _, named, a, b in segments if named]
        self.assertGreaterEqual(len(spans), 40)
        for a, b in spans:
            for macro in ("#define A8_EAT(...)\n", ""):
                mutated = s[:a] + macro + "int a8_pad = 0 A8_EAT( ;\n" + s[a:b] + ") ;\n" + s[b:]
                with self.subTest(swallow=s[a:b].strip()[:48], macro=bool(macro)):
                    rows = wedge_census_findings(mutated)
                    self.assertTrue(rows)
                    self.assertTrue(all(row.startswith("re-pin needed: ") for row in rows), rows)
        rng = random.Random(20261214)
        ends = [b for _, _, _, _, b in segments]
        for k in range(30):
            at = ends[rng.randrange(len(ends))]
            line = ("#define A8_P%d 1\n", "#undef A8_P%d\n", "#pragma A8_P%d\n", "#elifdef A8_P%d\n", "#ident \"A8_P%d\"\n")[k % 5] % k
            with self.subTest(directive=line.strip(), at=at):
                self.assertTrue(wedge_census_findings(s[:at] + "\n" + line + s[at:]))

    def test_r4_the_state_the_wedge_core_reads_is_pinned(self) -> None:
        # r4 adversary 3b77d50b A1: the address-wait state's initializer and the probe deadline's setter named no PIN_NAME
        s = self.source.replace("\r\n", "\n").replace("\\\n", "")
        init = "static volatile LONG g_llrawproc_gpu_recon_address_wait_state = 0;"
        self.assertEqual(1, s.count(init))
        start, end = self.r4_segment(s, "void llrpGpuPlaybackReconSetProbeDeadlineForThisThread(long long sampled_qpc")
        rows = [("address-wait state starts resolved", must_replace(s, init, init.replace("= 0;", "= 1;"))),
                ("probe deadline setter never sets one", s[:start] + "void llrpGpuPlaybackReconSetProbeDeadlineForThisThread"
                 "(long long sampled_qpc, long long remaining_us) { g_llrawproc_gpu_recon_probe_deadline_qpc = 0; }\n" + s[end:])]
        rows += [("a new writer of " + name, s + "\nstatic void a8_w(void) { " + name + " = 0; }\n") for name in WEDGE_STATE_NAMES]
        for name, mutated in rows:
            with self.subTest(mutant=name):
                self.assertNotEqual(s, mutated)
                found = wedge_census_findings(mutated)
                self.assertTrue(found)
                self.assertTrue(all(row.startswith("re-pin needed: ") for row in found), found)
        # the list is derived, not remembered: every in-unit variable the wedge core reads is covered by a pinned name
        tab = pin_table(s)
        code = pin_lex(s)[2]
        core = {"llrpGpuPlaybackReconWedged", "llrawproc_gpu_recon_wait_timeout_ms", "llrawproc_gpu_recon_address_wait", HELPER,
                "llrawproc_gpu_recon_lock_slice", "llrawproc_gpu_recon_wake_waiters", "llrawproc_gpu_recon_wait_for_release",
                "llrpGpuPlaybackReconSetWedged"}
        variables = {m.group(1) for key, _, _, _, _ in tab["segments"] for m in [re.match(r"(\w+); ?", key)] if m}
        read = set()
        for key, _, _, a, b in tab["segments"]:
            if re.match(r"[^{;\s]*", key).group(0) in core:
                read |= set(IDENT_RE.findall(code[a:b]))
        for name in sorted(read & variables):
            with self.subTest(core_reads=name):
                self.assertTrue(any(p in name for p in PIN_NAMES + PIN_DEFINITIONS),
                                name + " is read by the wedge core and is not a pinned name")

    def test_r4_a_byte_order_mark_hides_no_directive(self) -> None:
        # r4 adversary 3b77d50b A2: a leading U+FEFF cleared the line-start state, so the #define after it was not a directive
        s = self.source.replace("\r\n", "\n").lstrip("﻿")
        hidden = "﻿#define QueryPerformanceCounter QueryPerformanceFrequency\n" + s
        found = wedge_census_findings(hidden)
        self.assertTrue(found)
        self.assertTrue(all(row.startswith("re-pin needed: ") for row in found), found)
        self.assertEqual([], wedge_census_findings("﻿" + s))   # the compiler drops a leading BOM, so does the gate
        self.assertTrue(wedge_census_findings(must_replace(s, "#include <windows.h>\n", "#include <windows.h>\n﻿#define A8_P 1\n")))
        # the review aid reads the unit the compiler reads
        self.assertEqual(census(s), census("﻿" + s))
        self.assertEqual(heuristic_findings(s), heuristic_findings("﻿" + s))
        spaced = "﻿#define A8_EAT(x) pthread_mutex_lock(&" + A8_MUTEX + ")\nstatic void a8_bom(void) { A8_EAT(0); }\n"
        self.assertNotEqual([], unguarded(census(spaced)))

    def test_r4_a_macro_substitution_is_charged_before_it_is_built(self) -> None:
        # r4 adversary 3b77d50b A3: A8_DUP(x) repeats its argument n times; the budget was charged after substitute() had
        # built the text, so n = 1024 built 50x the budget first
        import sys
        import unittest.mock as mock
        real = substitute
        for n in (256, 512, 1024):
            source = ("#define A8_DUP(x) (" + " + ".join(["x"] * n) + " + (int)sizeof(\"pthread_mutex_lock\"))\n"
                      "static int a8_cost(void) { return A8_DUP(" + "1+" * (n // 2) + "1); }\n")
            built = []

            def recording(*args, **kwargs):
                text = real(*args, **kwargs)
                built.append(len(text))
                return text

            with self.subTest(n=n):
                with mock.patch.object(sys.modules[__name__], "substitute", recording):
                    rows = census(source)
                self.assertTrue([r for r in rows if r[2] == "UNRESOLVED"], rows)
                self.assertLessEqual(max(built, default=0), EXPANSION_LIMIT * len(source), (n, built))

    def test_r4_a_macro_blank_before_the_parenthesis_is_pinned(self) -> None:
        # r2b H2: `#define NAME(args)` and `#define NAME (args)` are different macros; the digest of a pinned span keeps the blank
        s = self.source
        old = "#define LLRAWPROC_GPU_RESOLVE_TYPED(member, type, symbol)"
        self.assertEqual(1, s.count(old))
        mutated = must_replace(s, old, "#define LLRAWPROC_GPU_RESOLVE_TYPED (member, type, symbol)")
        found = wedge_census_findings(mutated)
        self.assertTrue(found)
        self.assertTrue(all(row.startswith("re-pin needed: ") for row in found), found)
        # other blank changes stay invisible (the whole point of the normalisation)
        self.assertEqual([], wedge_census_findings(must_replace(s, old, "#define   LLRAWPROC_GPU_RESOLVE_TYPED(member,   type, symbol)")))

    def test_r4_a_fan_out_macro_chain_costs_a_bounded_amount_of_work(self) -> None:
        # r2b B2 (fable): sixteen levels of `(F + F + F + F)` expand to 4^16 copies inside one pass. The expansion budget is
        # work done, so the number of expansion calls is the same whatever the chain's depth (scaling pin, not one wall clock).
        import sys
        import unittest.mock as mock
        real = expand_sensitive_macros

        def chain(levels: int) -> str:
            lines = ["#define A8_F%d (A8_F%d + A8_F%d + A8_F%d + A8_F%d)\n" % ((i,) + (i + 1,) * 4) for i in range(levels)]
            lines.append("#define A8_F%d ((int)sizeof(\"pthread_mutex_lock\"))\n" % levels)
            return "".join(lines) + "static int a8_fan(void) { return A8_F0; }\n"

        def run(source: str):
            state = {"calls": 0}

            def counted(*args, **kwargs):
                state["calls"] += 1
                if state["calls"] > 300000:
                    raise RuntimeError("the macro expansion fan-out is not bounded")
                return real(*args, **kwargs)

            with mock.patch.object(sys.modules[__name__], "expand_sensitive_macros", counted):
                return census(source), heuristic_findings(source), state["calls"]

        used = {}
        for levels in (6, 10, 14, 17, 20):
            with self.subTest(levels=levels):
                rows, findings, calls = run(chain(levels))
                used[levels] = calls
                self.assertTrue([r for r in rows if r[2] == "UNRESOLVED"], rows)
                self.assertTrue(findings)
        self.assertLessEqual(max(used.values()), 2 * min(used.values()) + 50, used)   # n, 2n, 4n of the fan-out: flat
        # the verdict's own input: sixteen fan-out-4 levels in front of the real unit
        rows, findings, calls = run(chain(16) + self.source)
        self.assertTrue(findings)
        self.assertLess(calls, 300000)

    def test_r4_deeply_nested_grouping_parentheses_settle_to_an_unresolved_row(self) -> None:
        # r2b B2 sibling: drop_grouping_parens strips one layer per pass over the whole unit; a deep nest is not read, it is
        # reported
        nest = 5000
        mutated = self.source + ("\nstatic void a8_nest(void)\n{\n    pthread_mutex_lock(&" + "(" * nest + A8_MUTEX + ")" * nest +
                                 ");\n}\n")
        started = time.monotonic()
        rows = census(mutated)
        self.assertLess(time.monotonic() - started, 30)
        self.assertTrue([r for r in rows if r[2] == "UNRESOLVED"], rows[-3:])
        # the same class in the review aid's brace strip (helper_leaves_on_the_wedge): a deep brace nest between the slice
        # and the wedge exit is not read, so the helper does not count as leaving on the wedge, and it answers in bounded time
        exit_line = "        if(llrpGpuPlaybackReconWedged()) return 0;\n"
        self.assertEqual(1, self.source.count(exit_line))
        deep = must_replace(self.source, exit_line, "        " + "{" * 20000 + "}" * 20000 + "\n" + exit_line)
        started = time.monotonic()
        self.assertFalse(helper_leaves_on_the_wedge(deep))
        self.assertLess(time.monotonic() - started, 30)

    def pinned_spans(self):
        """(unit, {pin key: (start, end)}) over the real, line-spliced source, comments kept. All 60 pins, or the tests
        built on it would pass over fewer segments than they claim."""
        unit = self.real.replace("\r\n", "\n").replace("\\\n", "")
        spans = {key: (a, b) for key, _, _, a, b in pin_table(unit)["segments"] if key in WEDGE_PINS}
        self.assertEqual(sorted(WEDGE_PINS), sorted(spans))
        self.assertEqual(60, len(spans))
        return unit, spans

    def assert_rows_name(self, key: str, rows) -> None:
        self.assertTrue(any(key in row for row in rows), (key, rows))
        self.assertTrue(all(row.startswith("re-pin needed: ") for row in rows), rows)

    def test_r7_correcting_a_comment_stays_green(self) -> None:
        # the r6 formal key's input: a correction to the comment above the waiter, no code changed. It and the rewording
        # quote no comment text, so correcting llrawproc.c's comments cannot turn this test red
        unit, spans = self.pinned_spans()
        waiter = spans["llrawproc_wait_on_address_fn; [#if defined(_WIN32)]"][0]
        reworded = "".join("z" if old.isalpha() and old != bare else old
                           for old, bare in zip(self.real, blank_comments(self.real)))
        for name, mutated in (
                ("a correction above the waiter",
                 self.real.replace("\r\n", "\n").replace("\\\n", "")[:waiter] + "\n/* past the yield slices: a timed wait "
                 "for a release */\n" + unit[waiter:]),
                ("every comment reworded", reworded),
                ("a comment naming the mutex in an unpinned function",
                 self.real + "\nstatic void a8_doc(void)\n{\n    /* never takes " + A8_MUTEX + " */\n}\n"),
                ("a paste and digraphs in a comment", "/* a ## b, %: <% <: :> %> and really??! */\n" + self.real),
                ("an apostrophe and a quote in comments", "// don't \" \n/* can't \" */\n" + self.real)):
            with self.subTest(mutant=name):
                self.assertNotEqual(self.real, mutated)
                self.assertEqual([], wedge_census_findings(mutated))

    def test_r7_a_comment_edit_in_each_of_the_60_segments_stays_green(self) -> None:
        # generated from the pins: a comment before the segment, one after its first word, one wrapped over two lines
        # there, one between every two words of its code (it must not join them) and a // comment at each line's end. One
        # kind of edit goes into all 60 at once (last segment first, so the offsets hold); a red row names its segment.
        unit, spans = self.pinned_spans()
        bare = pin_lex(unit)[2]   # comments, literals and directive lines blanked: a gap found here is code
        note = "/* " + A8_MUTEX + " ## 'x \" // */"
        edited = dict.fromkeys(("before", "inside", "wrapped", "between words", "line ends"), unit)
        words = 0
        for a, b in sorted(spans.values(), reverse=True):
            first = a + re.search(r"(?m)^[ \t]*[A-Za-z_]\w*", bare[a:b]).end()
            gaps = [k for k in range(a + 1, b - 1) if unit[k] == bare[k] == " " and bare[k - 1].isalnum() and bare[k + 1].isalnum()]
            words += bool(gaps)
            for name, at, text in (("before", a, "\n" + note + "\n"), ("inside", first, note),
                                   ("wrapped", first, "/* one\n   two ??! */")):
                edited[name] = edited[name][:at] + text + edited[name][at:]
            for at in reversed(gaps):
                edited["between words"] = edited["between words"][:at] + "/**/" + edited["between words"][at + 1:]
            edited["line ends"] = (edited["line ends"][:a] + re.sub(r"(?<![\\\n])(?=\n)", " // z", unit[a:b]) +
                                   edited["line ends"][b:])
        self.assertGreater(words, 40)
        for name, mutated in edited.items():
            with self.subTest(edit=name):
                self.assertNotEqual(unit, mutated)
                self.assertEqual([], wedge_census_findings(mutated))

    def test_r7_a_one_token_change_in_each_of_the_60_segments_reads_red(self) -> None:
        # generated from the pins: in each segment's own definition (its directives' preamble left alone), one name or
        # number changed and one operator or punctuator changed, both picked by a seeded generator
        import random
        rng = random.Random(20261223)
        unit, spans = self.pinned_spans()
        bare = pin_lex(unit)[2]   # comments, literals and directive lines blanked, offsets kept
        for k, (key, (a, b)) in enumerate(sorted(spans.items())):   # words and marks in turn: one gate run a segment
            marks = r"==|!=|<=|>=|&&|\|\||->|\+\+|--|[-+*/%<>=!&|^.,;?:(){}\[\]~]"
            found = rng.choice(list(IDENT_RE.finditer(bare[a:b]) if k % 2 == 0 else re.compile(marks).finditer(bare[a:b])))
            token = found.group(0)
            new = token + "0" if k % 2 == 0 else ("-" if token != "-" else "+")
            mutated = unit[: a + found.start()] + new + unit[a + found.end():]
            with self.subTest(segment=key, token=token, new=new, at=found.start()):
                self.assert_rows_name(key, wedge_census_findings(mutated))

    def test_r7_code_turned_into_a_comment_reads_red_in_each_of_the_60_segments(self) -> None:
        import random
        rng = random.Random(1079)
        unit, spans = self.pinned_spans()
        bare = pin_lex(unit)[2]
        for k, (key, (a, b)) in enumerate(sorted(spans.items())):   # the three ways in turn: one gate run a segment
            found = rng.choice(list(IDENT_RE.finditer(bare[a:b])))
            start, end = a + found.start(), a + found.end()
            line_start = unit.rfind("\n", 0, start) + 1
            line_start = len(bare) - len(bare[line_start:].lstrip())   # its first code: a comment may still be open before
            name, mutated = (("one token", unit[:start] + "/*" + unit[start:end] + "*/" + unit[end:]),
                             ("rest of the line", unit[:start] + "//" + unit[start:]),
                             ("the whole line", unit[:line_start] + "//" + unit[line_start:]))[k % 3]
            with self.subTest(segment=key, edit=name, token=found.group(0)):
                self.assert_rows_name(key, wedge_census_findings(mutated))

    def test_r7_a_comment_at_every_line_end_changes_no_census_row(self) -> None:
        # the review aid gates the real source too (H1): a comment before or after a function's signature, `{` or `}` must
        # not hide the function. Each non-blank line of code gets one after it, then one before it.
        lines = self.real.split("\n")
        bare = blank_comments(self.real).split("\n")
        after, before = list(lines), list(lines)
        for number, line in enumerate(lines):
            if not bare[number].strip() or (number and lines[number - 1].endswith("\\")):
                continue
            if not line.endswith("\\"):
                after[number] = line + " // a8"
            if line.lstrip()[:1] == bare[number].lstrip()[:1]:   # the line does not start inside a block comment
                before[number] = "/* a8 */ " + line
        for name, mutated in (("after", "\n".join(after)), ("before", "\n".join(before))):
            with self.subTest(comment=name):
                self.assertNotEqual(self.real, mutated)
                self.assertEqual([], wedge_census_findings(mutated))
                self.assertEqual([], heuristic_findings(mutated))
                self.assertEqual(census(self.real), census(mutated))
                self.assertEqual(code_only(self.real), code_only(mutated))

    def test_r7_property_blank_comments_blanks_exactly_the_comments(self) -> None:
        # exact oracle: the unit is built from pieces, each known to be code or a comment, so what must be left is known
        import random
        rng = random.Random(1079962)
        code = ("int x", "a / b", "p->q", " ", "\n", ";", "{", "}", '"/* kept */"', '"// kept"', '"a\\"/*"', "'\"'", "'/'",
                "'\\''", '"\\\\"', "#define N 1", "return 0;")
        comments = ("/* x */", "/**/", "/* a\nb */", "/* // ' \" */", "/*/ x */", "// y\n", "// /* \" '\n", "//\n")
        for k in range(400):
            pieces = [rng.choice((code, comments)) for _ in range(rng.randrange(1, 12))]
            pieces = [(rng.choice(group), group is comments) for group in pieces]
            source = "".join(text for text, _ in pieces)
            for keep in (True, False):
                want = ""
                for text, is_comment in pieces:
                    tail = "\n" if is_comment and text.startswith("//") else ""
                    body = text[: len(text) - len(tail)]
                    if is_comment:
                        body = "".join(c if c == "\n" and keep else " " for c in body)
                    want += body + tail
                with self.subTest(case=k, keep_newlines=keep, source=source):
                    self.assertEqual(want, blank_comments(source, keep_newlines=keep))

    def test_r7_a_comment_marker_in_a_string_is_text_and_a_splice_in_a_comment_is_refused(self) -> None:
        s, call = self.source, A8_RETAINED_CALL
        for opening in ("/*", "//"):
            one = must_replace(s, call, "    (void)\"" + opening + " a\";\n" + call)
            two = must_replace(one, opening + " a", opening + " b")
            table = pin_table(one)
            with self.subTest(marker=opening):
                self.assertNotEqual([], wedge_census_findings(two, table["pins"], table["directives"], table["includes"]))
        for name, mutated in (
                ("a backslash-space splice ending a comment", must_replace(s, call, "    // a \\ \n" + call)),
                ("a trigraph splice ending a comment", must_replace(s, call, "    // a ??/\n" + call)),
                ("a bare CR in a comment", must_replace(s, call, "    // a \r" + call)),
                ("a paste split by a splice", "#define A8_P(a) a #\\\n# a\n" + s),
                ("an unterminated literal in a directive", "#if 0\n#error don't\n#endif\n" + s)):
            with self.subTest(mutant=name):
                self.assertTrue(any("refused spelling" in row or "lexer" in row for row in wedge_census_findings(mutated)))

    def test_r7_a_comment_that_carries_a_directive_on_to_the_next_line_is_read_as_c_reads_it(self) -> None:
        # a comment is one blank and ends no line: "#define X 1 /* c\n */ + 2" is one directive, "... /* c */\n + 2" is not
        call = A8_RETAINED_CALL
        apart = must_replace(self.source, call, "#define A8_N 1 /* c */\n + 2\n" + call)
        joined = must_replace(self.source, call, "#define A8_N 1 /* c\n */ + 2\n" + call)
        table = pin_table(apart)
        self.assertNotEqual([], wedge_census_findings(joined, table["pins"], table["directives"], table["includes"]))

    def test_property_any_edit_inside_a_pinned_segment_reads_red(self) -> None:
        # the gate's claim as a property: a deterministic sample of single-character insertions and deletions at
        # non-blank code characters (self.source holds no comment) inside pinned segments, each one RED
        import random
        t = pin_table(self.source)
        text = self.source.replace("\r\n", "\n").replace("\\\n", "")
        self.assertEqual(text, self.source.replace("\\\n", ""))
        spans = [(a, b) for key, _, named, a, b in t["segments"] if named]
        self.assertGreaterEqual(len(spans), 30)
        rng = random.Random(20261213)
        for k in range(24):
            a, b = spans[rng.randrange(len(spans))]
            at = rng.randrange(a, b)
            while text[at].isspace():
                at = rng.randrange(a, b)
            mutated = text[:at] + ("" if k % 2 else "x") + text[at + (k % 2):]
            with self.subTest(edit=k, offset=at, kind="delete" if k % 2 else "insert"):
                self.assertNotEqual([], wedge_census_findings(mutated))

    def test_property_const_value_agrees_with_c_or_says_unknown(self) -> None:
        # exact oracle: fully parenthesised comparisons, bit and logical operators of small non-negative integers mean the
        # same in Python as in C; any arithmetic or negation is unknown (None), never a guessed truth value
        import random
        rng = random.Random(962)

        c_ops = {"==": lambda a, b: int(a == b), "!=": lambda a, b: int(a != b), "<": lambda a, b: int(a < b),
                 ">": lambda a, b: int(a > b), "<=": lambda a, b: int(a <= b), ">=": lambda a, b: int(a >= b),
                 "&": lambda a, b: a & b, "|": lambda a, b: a | b, "^": lambda a, b: a ^ b,
                 "&&": lambda a, b: int(bool(a) and bool(b)), "||": lambda a, b: int(bool(a) or bool(b)),
                 "+": lambda a, b: a + b, "-": lambda a, b: a - b, "*": lambda a, b: a * b,
                 "%": lambda a, b: None if b == 0 else a - b * int(a / b)}   # C int: % truncates toward zero

        def gen(depth):
            """(expression, its exact C int value or None when undefined)"""
            if depth == 0 or rng.random() < 0.3:
                v = rng.randrange(0, 4)
                return str(v), v
            op = rng.choice(sorted(c_ops) + ["!"])
            if op == "!":
                e, v = gen(depth - 1)
                return "(!" + e + ")", None if v is None else int(not v)
            (e1, v1), (e2, v2) = gen(depth - 1), gen(depth - 1)
            v = None if v1 is None or v2 is None else c_ops[op](v1, v2)
            return "(" + e1 + " " + op + " " + e2 + ")", v

        exact = 0
        for _ in range(500):
            expr, value = gen(4)
            if value is None:
                continue   # a % by zero somewhere: undefined in C
            got = const_value(expr)
            with self.subTest(expr=expr):
                if re.search(r"[-+%*]", expr):
                    self.assertIn(got, (None, bool(value)))   # unknown, or the C answer (decided by && / || alone)
                else:
                    self.assertIs(bool(value), got)
                    exact += 1
        self.assertGreater(exact, 50)


def print_pins() -> None:
    """The pin tables of the current llrawproc.c, ready to paste over WEDGE_PINS and the two lists after it."""
    t = pin_table(LLRAWPROC_C.read_text(encoding="utf-8", errors="replace"))
    for line, what in t["problems"]:
        print("# PROBLEM line %d: %s" % (line, what))
    print("WEDGE_PINS = {")
    for key in sorted(t["pins"]):
        print("    %r: %r," % (key, t["pins"][key]))
    print("}")
    print("WEDGE_PINNED_DIRECTIVES = (")
    for flat in t["directives"]:
        print("    %r," % flat)
    print(")")
    print("WEDGE_PINNED_INCLUDES = (")
    for flat in t["includes"]:
        print("    %r," % flat)
    print(")")


if __name__ == "__main__":
    import sys
    if "--print-pins" in sys.argv:
        print_pins()
        sys.exit(0)
    unittest.main()
