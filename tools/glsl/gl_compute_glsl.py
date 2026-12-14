"""Offline checks of the GL compute kernels (GL-COMPUTE-GLSL-OFFLINE-STRICT-COMPILE-1).

Each GL compute kernel lives in platform/qt as a C++ raw string R"GLSL( ... )GLSL". The driver
compiles std::string(<common header>) + <body> for every entry of the static bodies[] table in
shaderSpecs(), and GpuGlComputeContext::compileComputeProgram hands that string to glShaderSource
unchanged. This tool rebuilds those exact sources from the .cpp files and runs two checks, each
with its own negative control, so neither can pass by being blind:

* `check` compiles every kernel with glslangValidator in its default OpenGL GLSL mode
  (`-S comp`, never -V, -G or --target-env), so a reserved word or a syntax error fails CI
  without a GPU driver. Its negative control must fail with glslang's own reserved-word error
  for `union`.
* `lint` (stdlib only) rejects a GLSL layout-qualifier name used as an identifier. Desktop
  GLSL 4.30 does not reserve these names and glslang accepts them, but a strict driver
  rejected `packed` (renamed to `packedPair` by 7f8741161). The lint runs the GLSL
  preprocessor first (macros, `##`, #if/#ifdef), so it judges the tokens the driver parses.
  Its negative control must fail naming `packed` and the .cpp line it came from.

Any structural surprise fails closed: the tool refuses to guess what the driver would see. The
whole shaderSpecs() function is pinned, so a change to how the sources are composed refuses.

    python -m tools.glsl.gl_compute_glsl extract --out-dir D
    python -m tools.glsl.gl_compute_glsl lint --negative-control F
    python -m tools.glsl.gl_compute_glsl check --glslang EXE --negative-control F --out-dir D

Exit codes: 0 green, 1 a kernel or the negative control failed, 2 a structural or usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

# MLV-LANE-CONSOLE-HIDDEN-1 standard one-liner: this module stays stdlib-only, so it does not import
# tools.repo_hygiene.hidden_spawn (whose package pulls in the closeout tooling).
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_AMAZE_CPP = REPO_ROOT / "platform" / "qt" / "GpuGlComputeAmaze.cpp"
DEFAULT_RECON_CPP = REPO_ROOT / "platform" / "qt" / "GpuGlComputeRecon.cpp"

# Every composed source starts with the header's own first bytes: the newline right after
# R"GLSL( and the version line. The driver sees exactly these bytes.
LEADING = "\n#version 430\n"
DELIMITER = "GLSL"
CLOSER = ")" + DELIMITER + '"'
GLSLANG_TIMEOUT_SEC = 120

# The glslang negative control must fail with glslang's reserved-word error for this token, on a
# fixture line that holds it ("ERROR: 0:196: 'union' : Reserved word."). Another error that
# merely mentions the word (an #error message, a path) is not proof of strictness.
COMPILE_CONTROL_WORD = "union"
COMPILE_CONTROL_ERROR = re.compile(
    r"^ERROR: \d+:(\d+): '" + COMPILE_CONTROL_WORD + r"' : Reserved word\.[ \t]*$", re.M
)
# The lint negative control must be rejected for this name.
LINT_CONTROL_WORD = "packed"

# Layout-qualifier names that desktop GLSL 4.30 does not reserve as keywords (glslang treats
# `packed` as an identifier from #version 140 on). A strict driver may still refuse them as
# names, so none may be used as an identifier. `shared` is also a storage qualifier in compute
# shaders; that use is allowed (see lint_source).
LINT_DENYLIST = ("packed", "std140", "std430", "row_major", "column_major", "shared")

# Any raw-string opener, whatever its delimiter (a d-char sequence is at most 16 characters
# and excludes space, parentheses, backslash and control characters).
RAW_OPEN = re.compile(r'R"([^()\\\s"]{0,16})\(')
HEADER_DECL = re.compile(r"const char (kGlsl\w+CommonHeader)\[\] = ")
BODY_DECL = re.compile(r"const char \*(kSrc\w+) = ")
TABLE_OPEN = "static const ShaderSpec bodies[] = {"
_ENTRY = r'\{\s*"([^"\\]*)"\s*,\s*([A-Za-z_]\w*)\s*\}'
TABLE_ENTRY = re.compile(_ENTRY)
_ENTRY_NC = r'\{\s*"[^"\\]*"\s*,\s*[A-Za-z_]\w*\s*\}'
TABLE_BLOCK = re.compile(rf"\s*(?:{_ENTRY_NC}\s*(?:,\s*{_ENTRY_NC}\s*)*,?\s*)?")
KERNEL_NAME = re.compile(r"k_[a-z0-9_]+")
GLSLANG_LINE = re.compile(r"^(?:ERROR|WARNING): [^:\s]*:(\d+):", re.M)
SPECS_SIGNATURE = re.compile(r"const std::vector<(\w+)::ShaderSpec> &(\w+)::shaderSpecs\(\)")
# The whole shaderSpecs() after the bodies[] table, token for token (comments and whitespace
# aside). HEADER_IDENT stands for the unit's common-header identifier.
SPECS_TAIL = (
    "}; static const std::vector<std::string> sources = []() { std::vector<std::string> out;"
    " for (const ShaderSpec &body : bodies) { out.push_back(std::string(HEADER_IDENT) + body.source); }"
    " return out; }(); static const std::vector<ShaderSpec> specs = []() {"
    " std::vector<ShaderSpec> out; for (size_t i = 0; i < sources.size(); ++i)"
    " { out.push_back({ bodies[i].name, sources[i].c_str() }); } return out; }(); return specs; }"
)
CPP_TOKEN = re.compile(r'"(?:[^"\\\n]|\\.)*"|[A-Za-z_]\w*|\d\w*|::|\+\+|&&|\|\||<<|>>|\S')
# A preprocessing number is consumed whole so the letters of `1.0e-5` or `0xffu` never read as
# words; then identifiers; then operators (the two-character ones #if needs); then any other
# single character.
GLSL_TOKEN = re.compile(
    r"(?P<num>\.?\d(?:[eE][+-]|[\w.])*)|(?P<word>[A-Za-z_]\w*)"
    r"|(?P<punct>##|&&|\|\||==|!=|<=|>=|<<|>>|\S)"
)
DIRECTIVE = re.compile(r"[ \t]*#[ \t]*([A-Za-z_]\w*)?")
PREDEFINED = {"__VERSION__": "430", "GL_core_profile": "1", "__FILE__": "0"}


class ExtractError(Exception):
    """The .cpp no longer has the shape this tool can reproduce byte-exactly."""


@dataclass(frozen=True)
class Unit:
    label: str
    header_ident: str
    expected_count: int
    cpp_class: str


AMAZE = Unit("amaze", "kGlslAmazeCommonHeader", 28, "GpuGlComputeAmaze")
RECON = Unit("recon", "kGlslReconCommonHeader", 19, "GpuGlComputeRecon")
UNITS = {AMAZE.label: AMAZE, RECON.label: RECON}


@dataclass(frozen=True)
class RawString:
    prefix: str  # the text on the opener's line before R"
    text: str
    line: int  # 1-based line of the R"GLSL( opener
    suffix: str  # the text after the closer, to the end of its line
    end: int  # offset just past the closer


@dataclass(frozen=True)
class Kernel:
    name: str
    source: str
    body_ident: str
    text: str
    header_line: int
    header_newlines: int
    body_line: int

    def cpp_line(self, composed_line: int) -> int:
        """Map a 1-based line of the composed source to its line in the .cpp file. The header
        always ends with a newline (enforced), so no composed line spans header and body."""
        if composed_line <= self.header_newlines:
            return self.header_line + composed_line - 1
        return self.body_line + composed_line - self.header_newlines - 1

    def line_map(self) -> dict[str, int]:
        return {
            "header_cpp_line": self.header_line,
            "header_newlines": self.header_newlines,
            "body_cpp_line": self.body_line,
        }


@dataclass(frozen=True)
class LintFinding:
    line: int  # 1-based line of the composed source (a macro's use site when expanded)
    word: str
    text: str  # that source line, stripped
    via: str = ""  # the macro whose expansion produced the name, if any


def normalize_newlines(text: str) -> str:
    """Translation phase 1: the C++ compiler maps CRLF (and a lone CR) to LF."""
    return text.replace("\r\n", "\n").replace("\r", "\n")


def scan_raw_strings(text: str) -> list[RawString]:
    """Every raw string in order; any delimiter other than GLSL fails closed."""
    found: list[RawString] = []
    pos = 0
    while True:
        match = RAW_OPEN.search(text, pos)
        if match is None:
            return found
        line = text.count("\n", 0, match.start()) + 1
        if match.group(1) != DELIMITER:
            raise ExtractError(
                f"line {line}: raw-string delimiter {match.group(1)!r} is not {DELIMITER!r}"
            )
        end = text.find(CLOSER, match.end())
        if end < 0:
            raise ExtractError(f"line {line}: raw string R\"{DELIMITER}( is never closed")
        line_start = text.rfind("\n", 0, match.start()) + 1
        after = end + len(CLOSER)
        line_end = text.find("\n", after)
        line_end = len(text) if line_end < 0 else line_end
        found.append(
            RawString(text[line_start : match.start()], text[match.end() : end], line, text[after:line_end], after)
        )
        pos = after


def _require_terminated(raw: RawString, source: str, what: str, terminator: str = ";") -> None:
    """Adjacent string literals concatenate, so `)GLSL" "more";` would change what the driver gets.
    The closer must be followed by exactly `terminator` (and optional space/comment) on its line."""
    rest = re.sub(r"//.*$", "", raw.suffix).strip()
    if rest != terminator:
        raise ExtractError(
            f"{source}:{raw.line}: {what} raw string is followed by {raw.suffix.strip()!r}, "
            f"expected {terminator!r} (another literal would be concatenated)"
        )


def _require_header_newline(header: RawString, source: str) -> None:
    if not header.text.endswith("\n"):
        raise ExtractError(f"{source}:{header.line}: the common header must end with a newline")


def _cpp_tokens(text: str) -> list[str]:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return CPP_TOKEN.findall(text)


def _check_composition(text: str, unit: Unit, source: str, table_start: int, table_end: int) -> None:
    """Pin shaderSpecs() whole: its signature, then the bodies[] table, then exactly the
    composition below. Any extra statement (an append, a reorder, another literal) refuses."""
    signatures = list(SPECS_SIGNATURE.finditer(text))
    if len(signatures) != 1:
        raise ExtractError(f"{source}: expected exactly one shaderSpecs() definition, found {len(signatures)}")
    signature = signatures[0]
    if signature.group(1) != unit.cpp_class or signature.group(2) != unit.cpp_class:
        raise ExtractError(f"{source}: shaderSpecs() belongs to {signature.group(2)}, expected {unit.cpp_class}")
    head = _cpp_tokens(text[signature.end() : table_start])
    if head != ["{"]:
        raise ExtractError(f"{source}: shaderSpecs() must open with the bodies[] table, found {' '.join(head)!r}")
    returns = text.find("return specs;", table_end)
    close = text.find("}", returns) if returns >= 0 else -1
    if close < 0:
        raise ExtractError(f"{source}: shaderSpecs() has no `return specs; }}` after the bodies[] table")
    tail = _cpp_tokens(text[table_end : close + 1])
    expected = [unit.header_ident if token == "HEADER_IDENT" else token for token in _cpp_tokens(SPECS_TAIL)]
    if tail != expected:
        raise ExtractError(
            f"{source}: shaderSpecs() composition differs from the pinned "
            f"`std::string({unit.header_ident}) + body.source` form"
        )


def _table_entries(text: str) -> tuple[list[tuple[str, str]], int, int]:
    start = text.find(TABLE_OPEN)
    if start < 0 or text.find(TABLE_OPEN, start + 1) >= 0:
        raise ExtractError(f"expected exactly one {TABLE_OPEN!r}")
    body_start = start + len(TABLE_OPEN)
    end = text.find("};", body_start)
    if end < 0:
        raise ExtractError("the bodies[] table is never closed")
    block = text[body_start:end]
    if not TABLE_BLOCK.fullmatch(block):
        leftover = TABLE_ENTRY.sub("", block)
        raise ExtractError(
            f"the bodies[] table is not a comma-separated list of {{ \"name\", kSrcX }} entries "
            f"(left over: {leftover.strip()!r})"
        )
    entries = [(m.group(1), m.group(2)) for m in TABLE_ENTRY.finditer(block)]
    return entries, start, end


def extract_unit(text: str, unit: Unit, source: str) -> list[Kernel]:
    """The composed sources of one .cpp, in bodies[] order, exactly as the driver gets them."""
    text = normalize_newlines(text)
    header: RawString | None = None
    bodies: dict[str, RawString] = {}
    for raw in scan_raw_strings(text):
        header_match = HEADER_DECL.fullmatch(raw.prefix)
        body_match = BODY_DECL.fullmatch(raw.prefix)
        if header_match:
            if header is not None or header_match.group(1) != unit.header_ident:
                raise ExtractError(
                    f"{source}:{raw.line}: unexpected header {header_match.group(1)!r}; "
                    f"expected one {unit.header_ident!r}"
                )
            _require_terminated(raw, source, unit.header_ident)
            header = raw
        elif body_match:
            ident = body_match.group(1)
            if ident in bodies:
                raise ExtractError(f"{source}:{raw.line}: {ident} is defined twice")
            _require_terminated(raw, source, ident)
            bodies[ident] = raw
        else:
            raise ExtractError(
                f"{source}:{raw.line}: raw string is not bound to a header or kSrc declaration "
                f"(line starts {raw.prefix.strip()!r})"
            )
    if header is None:
        raise ExtractError(f"{source}: no {unit.header_ident} raw string")
    _require_header_newline(header, source)

    try:
        entries, table_start, table_end = _table_entries(text)
        _check_composition(text, unit, source, table_start, table_end)
    except ExtractError as error:
        message = str(error)
        raise ExtractError(message if message.startswith(source) else f"{source}: {message}") from None

    kernels: list[Kernel] = []
    names: set[str] = set()
    used: set[str] = set()
    for name, ident in entries:
        if not KERNEL_NAME.fullmatch(name):
            raise ExtractError(f"{source}: kernel name {name!r} is not k_[a-z0-9_]+")
        if name in names:
            raise ExtractError(f"{source}: kernel name {name!r} is duplicated")
        if ident not in bodies:
            raise ExtractError(f"{source}: table entry {name!r} names undefined identifier {ident}")
        if ident in used:
            raise ExtractError(f"{source}: {ident} is referenced by more than one table entry")
        names.add(name)
        used.add(ident)
        body = bodies[ident]
        composed = header.text + body.text
        if not composed.startswith(LEADING):
            raise ExtractError(f"{source}: {name} does not start with {LEADING!r}")
        kernels.append(
            Kernel(name, source, ident, composed, header.line, header.text.count("\n"), body.line)
        )
    orphans = sorted(set(bodies) - used)
    if orphans:
        raise ExtractError(f"{source}: raw strings referenced by no table entry: {', '.join(orphans)}")
    if len(kernels) != unit.expected_count:
        raise ExtractError(
            f"{source}: {len(kernels)} {unit.label} kernels, expected {unit.expected_count}"
        )
    return kernels


def _read(path: Path) -> str:
    try:
        return path.read_bytes().decode("utf-8")
    except (OSError, UnicodeDecodeError) as error:
        raise ExtractError(f"cannot read {path}: {error}") from None


def extract_all(amaze_cpp: Path, recon_cpp: Path) -> list[Kernel]:
    kernels = extract_unit(_read(amaze_cpp), AMAZE, amaze_cpp.as_posix())
    kernels += extract_unit(_read(recon_cpp), RECON, recon_cpp.as_posix())
    seen: set[str] = set()
    for kernel in kernels:
        if kernel.name in seen:
            raise ExtractError(f"kernel name {kernel.name!r} appears in both translation units")
        seen.add(kernel.name)
    return kernels


def write_kernels(kernels: list[Kernel], out_dir: Path) -> list[Path]:
    """Write <name>.comp (LF, UTF-8, byte-exact) and manifest.json into a new or empty directory.
    Everything is written to a staging directory first and renamed into place, so a failure
    leaves no partial set behind and the next attempt is not refused as non-empty."""
    try:
        if out_dir.exists() and (not out_dir.is_dir() or any(out_dir.iterdir())):
            raise ExtractError(f"out-dir {out_dir} is not an empty directory")
        out_dir.parent.mkdir(parents=True, exist_ok=True)
        staging = Path(tempfile.mkdtemp(prefix=f".{out_dir.name}.staging-", dir=out_dir.parent))
    except OSError as error:
        raise ExtractError(f"cannot prepare out-dir {out_dir}: {error}") from None
    try:
        manifest = []
        for kernel in kernels:
            data = kernel.text.encode("utf-8")
            (staging / f"{kernel.name}.comp").write_bytes(data)
            manifest.append(
                {
                    "name": kernel.name,
                    "source": kernel.source,
                    "body": kernel.body_ident,
                    "bytes": len(data),
                    "sha256": hashlib.sha256(data).hexdigest(),
                }
            )
        (staging / "manifest.json").write_text(
            json.dumps({"kernels": manifest}, indent=2) + "\n", encoding="utf-8", newline="\n"
        )
        if out_dir.exists():
            out_dir.rmdir()
        staging.replace(out_dir)
    except OSError as error:
        shutil.rmtree(staging, ignore_errors=True)
        raise ExtractError(f"cannot write {out_dir}: {error}") from None
    return [out_dir / f"{kernel.name}.comp" for kernel in kernels]


def extract_legacy_kernel(text: str, header_macro: str, body_ident: str) -> Kernel:
    """Compose one kernel of the pre-r2-A32 layout, where each body was declared as
    `const char *kSrcX = <HEADER_MACRO> R"GLSL(...)GLSL";` and the header was
    `#define <HEADER_MACRO> R"GLSL(...)GLSL"`. Adjacent literals concatenate, so the driver got
    header text + body text. Used only to derive the negative-control fixture from history."""
    raws = scan_raw_strings(normalize_newlines(text))
    headers = [r for r in raws if r.prefix == f"#define {header_macro} "]
    bodies = [r for r in raws if r.prefix == f"const char *{body_ident} = {header_macro} "]
    if len(headers) != 1 or len(bodies) != 1:
        raise ExtractError(
            f"expected one `#define {header_macro} R\"GLSL(` and one "
            f"`const char *{body_ident} = {header_macro} R\"GLSL(`; "
            f"found {len(headers)} and {len(bodies)}"
        )
    _require_terminated(headers[0], "legacy", header_macro, terminator="")
    _require_terminated(bodies[0], "legacy", body_ident)
    _require_header_newline(headers[0], "legacy")
    composed = headers[0].text + bodies[0].text
    if not composed.startswith(LEADING):
        raise ExtractError(f"{body_ident} does not start with {LEADING!r}")
    return Kernel(
        body_ident, "", body_ident, composed, headers[0].line, headers[0].text.count("\n"), bodies[0].line
    )


def rename_identifier(text: str, old: str, new: str) -> tuple[str, int]:
    """Rename every whole-word `old` to `new`; refuse when `old` is absent, `new` is present, or a
    line continuation could split an occurrence the word match cannot see."""
    for word in (old, new):
        if not re.fullmatch(r"[A-Za-z_]\w*", word):
            raise ExtractError(f"{word!r} is not an identifier")
    if "\\\n" in normalize_newlines(text):
        raise ExtractError("the source has a line continuation; a rename could miss a spliced name")
    if re.search(rf"\b{re.escape(new)}\b", text):
        raise ExtractError(f"{new!r} already occurs in the source")
    renamed, count = re.subn(rf"\b{re.escape(old)}\b", new, text)
    if count == 0:
        raise ExtractError(f"{old!r} does not occur in the source")
    return renamed, count


# ---------------------------------------------------------------------------------------------
# GLSL preprocessor (the subset GLSL 4.30 defines) for the lint. It exists so the lint judges
# the token stream the driver parses: macros are expanded (object-like and function-like, with
# ## pasting), inactive #if/#ifdef branches are dropped, and a name built by pasting or hidden
# behind a macro is still seen. Anything it cannot model refuses (ExtractError), never passes.


@dataclass(frozen=True)
class Tok:
    kind: str  # "num", "word" or "punct"
    text: str
    line: int
    hide: frozenset[str] = frozenset()
    via: str = ""


@dataclass(frozen=True)
class Macro:
    params: tuple[str, ...] | None  # None for an object-like macro
    body: tuple[Tok, ...]


def _splice_and_strip(text: str) -> tuple[str, list[int]]:
    """Remove backslash-newline line continuations, then blank comments, keeping newlines.
    Returns the result and, for each of its characters, its 1-based line in `text`."""
    chars: list[str] = []
    lines: list[int] = []
    line = 1
    i = 0
    while i < len(text):
        if text.startswith("\\\n", i):
            line += 1
            i += 2
            continue
        chars.append(text[i])
        lines.append(line)
        if text[i] == "\n":
            line += 1
        i += 1
    spliced = "".join(chars)
    out: list[str] = []
    i = 0
    while i < len(spliced):
        if spliced.startswith("//", i):
            end = spliced.find("\n", i)
            end = len(spliced) if end < 0 else end
            out.append(" " * (end - i))
            i = end
        elif spliced.startswith("/*", i):
            end = spliced.find("*/", i + 2)
            if end < 0:
                raise ExtractError(f"line {lines[i]}: comment /* is never closed")
            out.append(re.sub(r"[^\n]", " ", spliced[i : end + 2]))
            i = end + 2
        else:
            out.append(spliced[i])
            i += 1
    return "".join(out), lines


def _tokens(code: str, lines: list[int], start: int, end: int) -> list[Tok]:
    found = []
    for match in GLSL_TOKEN.finditer(code, start, end):
        kind = match.lastgroup or "punct"
        found.append(Tok(kind, match.group(), lines[match.start()] if match.start() < len(lines) else 0))
    return found


def _paste(left: Tok, right: Tok) -> Tok:
    text = left.text + right.text
    match = GLSL_TOKEN.fullmatch(text)
    if match is None:
        raise ExtractError(f"line {left.line}: ## pastes {left.text!r} and {right.text!r} into no single token")
    return Tok(match.lastgroup or "punct", text, left.line, left.hide | right.hide, left.via or right.via)


def _apply_pastes(tokens: list[Tok], line: int) -> list[Tok]:
    out: list[Tok] = []
    i = 0
    while i < len(tokens):
        if tokens[i].text == "##":
            if not out or i + 1 >= len(tokens):
                raise ExtractError(f"line {line}: ## at the edge of a macro body")
            out[-1] = _paste(out[-1], tokens[i + 1])
            i += 2
            continue
        out.append(tokens[i])
        i += 1
    return out


def _collect_args(stack: list[Tok], name: Tok) -> list[list[Tok]]:
    """Pop `( a, b, ... )` off the reversed token stack; commas inside parentheses stay."""
    stack.pop()  # "("
    args: list[list[Tok]] = [[]]
    depth = 0
    while stack:
        tok = stack.pop()
        if tok.text == "(":
            depth += 1
        elif tok.text == ")":
            if depth == 0:
                return args
            depth -= 1
        elif tok.text == "," and depth == 0:
            args.append([])
            continue
        args[-1].append(tok)
    raise ExtractError(f"line {name.line}: the arguments of macro {name.text} are never closed")


def _expand(tokens: list[Tok], macros: dict[str, Macro]) -> list[Tok]:
    stack = list(reversed(tokens))
    out: list[Tok] = []
    while stack:
        tok = stack.pop()
        macro = macros.get(tok.text) if tok.kind == "word" and tok.text not in tok.hide else None
        if macro is None:
            out.append(tok)
            continue
        hide = tok.hide | {tok.text}
        via = tok.via or tok.text

        def place(body_tok: Tok) -> Tok:
            return Tok(body_tok.kind, body_tok.text, tok.line, body_tok.hide | hide, via)

        if macro.params is None:
            body = _apply_pastes([place(t) for t in macro.body], tok.line)
        else:
            if not stack or stack[-1].text != "(":
                out.append(tok)  # a function-like macro name without ( is an ordinary name
                continue
            args = _collect_args(stack, tok)
            if args == [[]] and not macro.params:
                args = []
            if len(args) != len(macro.params):
                raise ExtractError(
                    f"line {tok.line}: macro {tok.text} takes {len(macro.params)} argument(s), got {len(args)}"
                )
            raw = dict(zip(macro.params, args))
            body_list = list(macro.body)
            substituted: list[Tok] = []
            for index, body_tok in enumerate(body_list):
                if body_tok.kind == "word" and body_tok.text in raw:
                    pasted = (index > 0 and body_list[index - 1].text == "##") or (
                        index + 1 < len(body_list) and body_list[index + 1].text == "##"
                    )
                    arg = raw[body_tok.text]
                    replacement = arg if pasted else _expand(arg, macros)
                    if pasted and not arg:
                        raise ExtractError(f"line {tok.line}: ## with an empty macro argument")
                    substituted.extend(
                        Tok(t.kind, t.text, tok.line, t.hide | hide, via) for t in replacement
                    )
                else:
                    substituted.append(place(body_tok))
            body = _apply_pastes(substituted, tok.line)
        stack.extend(reversed(body))
    return out


def _eval_if(tokens: list[Tok], macros: dict[str, Macro], line: int) -> int:
    """Evaluate a #if/#elif expression the way GLSL 4.30 specifies: `defined` first, then macro
    expansion; any identifier left over is an error (GLSL does not default it to 0)."""
    resolved: list[Tok] = []
    i = 0
    while i < len(tokens):
        tok = tokens[i]
        if tok.text == "defined":
            if i + 1 < len(tokens) and tokens[i + 1].text == "(":
                if i + 3 >= len(tokens) or tokens[i + 3].text != ")" or tokens[i + 2].kind != "word":
                    raise ExtractError(f"line {line}: malformed defined(...)")
                name, i = tokens[i + 2].text, i + 4
            elif i + 1 < len(tokens) and tokens[i + 1].kind == "word":
                name, i = tokens[i + 1].text, i + 2
            else:
                raise ExtractError(f"line {line}: malformed defined")
            resolved.append(Tok("num", "1" if name in macros or name in PREDEFINED else "0", line))
            continue
        resolved.append(tok)
        i += 1
    table = dict(macros)
    for name, value in PREDEFINED.items():
        table.setdefault(name, Macro(None, (Tok("num", value, line),)))
    table.setdefault("__LINE__", Macro(None, (Tok("num", str(line), line),)))
    expr = _expand(resolved, table)
    for tok in expr:
        if tok.kind == "word":
            raise ExtractError(f"line {line}: undefined identifier {tok.text!r} in #if")
    return _Expr(expr, line).parse()


class _Expr:
    BINARY = [
        ("||",), ("&&",), ("|",), ("^",), ("&",), ("==", "!="), ("<", ">", "<=", ">="),
        ("<<", ">>"), ("+", "-"), ("*", "/", "%"),
    ]

    def __init__(self, tokens: list[Tok], line: int) -> None:
        self.tokens = [t.text for t in tokens]
        self.pos = 0
        self.line = line

    def fail(self, why: str) -> ExtractError:
        return ExtractError(f"line {self.line}: #if expression {' '.join(self.tokens)!r}: {why}")

    def parse(self) -> int:
        if not self.tokens:
            raise self.fail("empty")
        value = self.binary(0)
        if self.pos != len(self.tokens):
            raise self.fail(f"unexpected {self.tokens[self.pos]!r}")
        return value

    def peek(self) -> str | None:
        return self.tokens[self.pos] if self.pos < len(self.tokens) else None

    def binary(self, level: int) -> int:
        if level == len(self.BINARY):
            return self.unary()
        left = self.binary(level + 1)
        while self.peek() in self.BINARY[level]:
            op = self.tokens[self.pos]
            self.pos += 1
            right = self.binary(level + 1)
            left = self.apply(op, left, right)
        return left

    def apply(self, op: str, a: int, b: int) -> int:
        if op in ("/", "%"):
            if b == 0:
                raise self.fail("division by zero")
            quotient = abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)
            return quotient if op == "/" else a - quotient * b
        if op in ("<<", ">>"):
            if b < 0 or b > 63:
                raise self.fail("shift out of range")
            return a << b if op == "<<" else a >> b
        return {
            "||": lambda: int(bool(a) or bool(b)), "&&": lambda: int(bool(a) and bool(b)),
            "|": lambda: a | b, "^": lambda: a ^ b, "&": lambda: a & b,
            "==": lambda: int(a == b), "!=": lambda: int(a != b), "<": lambda: int(a < b),
            ">": lambda: int(a > b), "<=": lambda: int(a <= b), ">=": lambda: int(a >= b),
            "+": lambda: a + b, "-": lambda: a - b, "*": lambda: a * b,
        }[op]()

    def unary(self) -> int:
        tok = self.peek()
        if tok is None:
            raise self.fail("ends early")
        self.pos += 1
        if tok in ("+", "-", "~", "!"):
            value = self.unary()
            return {"+": value, "-": -value, "~": ~value, "!": int(not value)}[tok]
        if tok == "(":
            value = self.binary(0)
            if self.peek() != ")":
                raise self.fail("missing )")
            self.pos += 1
            return value
        match = re.fullmatch(r"(0[xX][0-9a-fA-F]+|0[0-7]*|[1-9][0-9]*)[uU]?", tok)
        if match is None:
            raise self.fail(f"{tok!r} is not an integer")
        digits = match.group(1)
        if digits[:2].lower() == "0x":
            return int(digits, 16)
        return int(digits, 8) if digits.startswith("0") and len(digits) > 1 else int(digits)


def preprocess(text: str) -> tuple[list[Tok], list[LintFinding]]:
    """The active, macro-expanded token stream of a GLSL source, plus a finding for every
    #define whose macro name is on the denylist (a declared name, even if never used)."""
    text = normalize_newlines(text)
    code, lines = _splice_and_strip(text)
    source_lines = text.split("\n")
    macros: dict[str, Macro] = {}
    conditions: list[list[bool]] = []  # [active, taken, else_seen] per open #if
    pending: list[Tok] = []
    out: list[Tok] = []
    named: list[LintFinding] = []

    def active() -> bool:
        return all(frame[0] for frame in conditions)

    def flush() -> None:
        if pending and pending[-1].kind == "word":
            macro = macros.get(pending[-1].text)
            if macro is not None and macro.params is not None:
                raise ExtractError(
                    f"line {pending[-1].line}: function-like macro {pending[-1].text} is followed by a directive"
                )
        out.extend(_expand(pending, macros))
        pending.clear()

    pos = 0
    while pos <= len(code):
        end = code.find("\n", pos)
        end = len(code) if end < 0 else end
        directive = DIRECTIVE.match(code, pos, end)
        if directive is None:
            if active():
                pending.extend(_tokens(code, lines, pos, end))
            pos = end + 1
            continue
        line = lines[pos] if pos < len(lines) else 0
        name = directive.group(1) or ""
        rest = _tokens(code, lines, directive.end(), end)
        if name in ("if", "ifdef", "ifndef"):
            enclosing = active()
            if not enclosing:
                taken = False
            elif name == "if":
                taken = bool(_eval_if(rest, macros, line))
            else:
                if len(rest) != 1 or rest[0].kind != "word":
                    raise ExtractError(f"line {line}: #{name} takes one name")
                defined = rest[0].text in macros or rest[0].text in PREDEFINED
                taken = defined if name == "ifdef" else not defined
            conditions.append([taken, taken or not enclosing, False])
        elif name in ("elif", "else", "endif"):
            if not conditions:
                raise ExtractError(f"line {line}: #{name} without #if")
            frame = conditions[-1]
            if name == "endif":
                conditions.pop()
            elif frame[2]:
                raise ExtractError(f"line {line}: #{name} after #else")
            elif name == "else":
                frame[0], frame[1], frame[2] = not frame[1], True, True
            else:
                enclosing = all(f[0] for f in conditions[:-1])
                taken = not frame[1] and enclosing and bool(_eval_if(rest, macros, line))
                frame[0], frame[1] = taken, frame[1] or taken
        elif not active():
            pass
        elif name == "define":
            flush()
            if not rest or rest[0].kind != "word":
                raise ExtractError(f"line {line}: #define without a macro name")
            macro_name = rest[0].text
            if macro_name in LINT_DENYLIST:
                named.append(LintFinding(line, macro_name, source_lines[line - 1].strip(), "#define"))
            name_end = directive.end() + code[directive.end() : end].find(macro_name) + len(macro_name)
            params: tuple[str, ...] | None = None
            body = rest[1:]
            if name_end < end and code[name_end] == "(":
                close = next((i for i, t in enumerate(rest) if t.text == ")"), None)
                if close is None:
                    raise ExtractError(f"line {line}: #define {macro_name}( is never closed")
                inner = rest[2:close]
                names = [t.text for t in inner[0::2]]
                if any(t.kind != "word" for t in inner[0::2]) or any(t.text != "," for t in inner[1::2]):
                    raise ExtractError(f"line {line}: #define {macro_name} has a parameter list this tool cannot read")
                params, body = tuple(names), rest[close + 1 :]
            macros[macro_name] = Macro(params, tuple(body))
        elif name == "undef":
            flush()
            if len(rest) != 1 or rest[0].kind != "word":
                raise ExtractError(f"line {line}: #undef takes one name")
            macros.pop(rest[0].text, None)
        elif name in ("version", "extension", "pragma", "line", "error", ""):
            pass  # no effect on the identifiers the parser sees; glslang `check` judges #error
        else:
            raise ExtractError(f"line {line}: unknown directive #{name}")
        pos = end + 1
    if conditions:
        raise ExtractError("an #if is never closed by #endif")
    flush()
    return out, named


def lint_source(text: str) -> list[LintFinding]:
    """Every use of a LINT_DENYLIST name as an identifier in the token stream the driver parses
    (after the preprocessor): a variable, parameter, function, struct, block, instance or member
    name, or a reference to one (a reference cannot exist without a declaration), plus a macro
    named after one. Two uses are allowed: anything inside `layout( ... )`, and `shared` as a
    storage qualifier, i.e. directly followed by another word (a type or qualifier). A name is
    never directly followed by a word in valid GLSL, and `x.shared` is a member name."""
    text = normalize_newlines(text)
    tokens, findings = preprocess(text)
    source_lines = text.split("\n")
    index = 0
    while index < len(tokens):
        token = tokens[index]
        if token.text == "layout" and token.kind == "word" and index + 1 < len(tokens) and tokens[index + 1].text == "(":
            depth = 0
            index += 1
            while index < len(tokens):
                depth += {"(": 1, ")": -1}.get(tokens[index].text, 0)
                if depth == 0:
                    break
                index += 1
            if depth != 0:
                raise ExtractError(f"line {token.line}: layout( is never closed")
            index += 1
            continue
        if token.kind == "word" and token.text in LINT_DENYLIST:
            after = tokens[index + 1] if index + 1 < len(tokens) else None
            before = tokens[index - 1].text if index > 0 else ""
            qualifier = token.text == "shared" and before != "." and after is not None and after.kind == "word"
            if not qualifier:
                findings.append(LintFinding(token.line, token.text, source_lines[token.line - 1].strip(), token.via))
        index += 1
    return sorted(findings, key=lambda f: (f.line, f.word))


def load_line_map(fixture: Path) -> tuple[str, dict[str, int]]:
    """The fixture's provenance (<stem>.provenance.json beside it) names the .cpp it came from
    and how its lines map back to that file; a negative control without one fails closed."""
    provenance = fixture.with_name(fixture.stem + ".provenance.json")
    try:
        data = json.loads(provenance.read_text(encoding="utf-8"))
        mapping = data["line_map"]
        values = {key: mapping[key] for key in ("header_cpp_line", "header_newlines", "body_cpp_line")}
        label_parts = (data["source_path"], data["source_revision"])
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise ExtractError(f"negative control {fixture.as_posix()} has no usable line_map in {provenance.name}: {error}") from None
    if not all(isinstance(part, str) and part for part in label_parts):
        raise ExtractError(f"{provenance.name}: source_path and source_revision must be non-empty strings")
    for key, value in values.items():
        if type(value) is not int or value < 1:
            raise ExtractError(f"{provenance.name}: line_map.{key} must be a positive integer, got {value!r}")
    return f"{label_parts[0]}@{label_parts[1]}", values


def _map(line_map: dict[str, int], composed_line: int) -> int:
    return Kernel("", "", "", "", line_map["header_cpp_line"], line_map["header_newlines"], line_map["body_cpp_line"]).cpp_line(composed_line)


def _describe(finding: LintFinding) -> str:
    origin = {"": "", "#define": " (a macro name)"}.get(finding.via, f" (from macro {finding.via})")
    return f"{finding.word!r} is a layout-qualifier name used as an identifier{origin}: {finding.text}"


def lint(args: argparse.Namespace) -> int:
    kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
    negative = Path(args.negative_control)
    label, line_map = load_line_map(negative)
    print(f"lint: layout-qualifier names used as identifiers ({', '.join(LINT_DENYLIST)})")
    failures = 0
    for kernel in kernels:
        found = lint_source(kernel.text)
        if not found:
            print(f"OK   {kernel.name} ({kernel.source})")
            continue
        failures += 1
        for finding in found:
            print(f"FAIL {kernel.name} line {finding.line} -> {kernel.source}:{kernel.cpp_line(finding.line)}: {_describe(finding)}")

    found = [f for f in lint_source(_read(negative)) if f.word == LINT_CONTROL_WORD]
    if not found:
        print(f"FAIL negative control {negative.as_posix()} passed the lint: no {LINT_CONTROL_WORD!r} identifier found")
        failures += 1
    else:
        first = found[0]
        print(
            f"NEGATIVE CONTROL OK: {negative.as_posix()} rejected: line {first.line} -> "
            f"{label}:{_map(line_map, first.line)}: {_describe(first)}"
        )
    print(f"{len(kernels)} kernels, {failures} failure(s)")
    return 1 if failures else 0


def run_glslang(glslang: str, path: Path) -> tuple[int, str]:
    try:
        result = subprocess.run(
            [glslang, "-S", "comp", str(path)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=GLSLANG_TIMEOUT_SEC,
            check=False,
            creationflags=_NO_WINDOW,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        return -1, f"cannot run {glslang}: {error}"
    return result.returncode, (result.stdout + result.stderr).strip()


def compile_control_verdict(code: int, log: str, fixture_text: str) -> tuple[bool, str]:
    """The glslang negative control passes only when glslang ran, failed, and reported its
    reserved-word error for `union` at a fixture line that holds `union` as a word. A crash
    (negative exit), another error, or an #error message naming the word is not proof."""
    if code == 0:
        return False, "negative control compiled: the compiler is not strict"
    if code < 0:
        return False, f"glslang did not run or crashed (exit {code}): {log}"
    lines = normalize_newlines(fixture_text).split("\n")
    for match in COMPILE_CONTROL_ERROR.finditer(log):
        number = int(match.group(1))
        if 1 <= number <= len(lines) and re.search(rf"\b{COMPILE_CONTROL_WORD}\b", lines[number - 1]):
            return True, match.group(0).strip()
    return False, (
        f"failed (exit {code}) without a reserved-word error for {COMPILE_CONTROL_WORD!r} "
        f"at a fixture line that holds it:\n{log}"
    )


def check(args: argparse.Namespace) -> int:
    kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
    negative = Path(args.negative_control)
    label, line_map = load_line_map(negative)
    negative_text = _read(negative)
    try:
        version = subprocess.run(
            [args.glslang, "--version"],
            capture_output=True,
            text=True,
            timeout=60,
            check=True,
            creationflags=_NO_WINDOW,
        ).stdout.strip().splitlines()
    except (OSError, subprocess.SubprocessError) as error:
        print(f"ERROR cannot run {args.glslang} --version: {error}", file=sys.stderr)
        return 2
    paths = write_kernels(kernels, Path(args.out_dir))
    print(f"glslang: {version[0] if version else '(no version output)'}")
    print(f"mode: {args.glslang} -S comp <file> (OpenGL GLSL, no -V/-G/--target-env)")

    failures = 0
    for kernel, path in zip(kernels, paths):
        code, log = run_glslang(args.glslang, path)
        if code == 0:
            print(f"OK   {kernel.name} ({kernel.source})")
            continue
        failures += 1
        print(f"FAIL {kernel.name} ({kernel.source}) glslang exit {code}")
        print(log)
        for line in sorted({int(m.group(1)) for m in GLSLANG_LINE.finditer(log)}):
            print(f"  {kernel.name} line {line} -> {kernel.source}:{kernel.cpp_line(line)}")

    code, log = run_glslang(args.glslang, negative)
    ok, detail = compile_control_verdict(code, log, negative_text)
    if ok:
        mapped = ", ".join(
            f"line {n} -> {label}:{_map(line_map, n)}"
            for n in sorted({int(m.group(1)) for m in GLSLANG_LINE.finditer(detail)})
        )
        print(f"NEGATIVE CONTROL OK: {negative.as_posix()} rejected: {detail} ({mapped})")
    else:
        print(f"FAIL negative control {negative.as_posix()}: {detail}")
        failures += 1

    print(f"{len(kernels)} kernels, {failures} failure(s)")
    return 1 if failures else 0


def _write_fixture(out: Path, kernel: Kernel, text: str) -> None:
    data = text.encode("utf-8")
    try:
        out.write_bytes(data)
    except OSError as error:
        raise ExtractError(f"cannot write {out}: {error}") from None
    print(f"wrote {out.as_posix()} sha256={hashlib.sha256(data).hexdigest()} bytes={len(data)}")
    print(f"source kernel sha256={hashlib.sha256(kernel.text.encode('utf-8')).hexdigest()}")
    print(f"line_map={json.dumps(kernel.line_map())}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m tools.glsl.gl_compute_glsl", description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    def add_sources(p: argparse.ArgumentParser, out_dir: bool = True) -> None:
        p.add_argument("--amaze-cpp", default=str(DEFAULT_AMAZE_CPP))
        p.add_argument("--recon-cpp", default=str(DEFAULT_RECON_CPP))
        if out_dir:
            p.add_argument("--out-dir", required=True)

    add_sources(sub.add_parser("extract", help="write <kernel>.comp and manifest.json"))
    check_parser = sub.add_parser("check", help="extract, compile every kernel, prove strictness")
    add_sources(check_parser)
    check_parser.add_argument("--glslang", required=True)
    check_parser.add_argument("--negative-control", required=True)
    lint_parser = sub.add_parser("lint", help="reject layout-qualifier names used as identifiers")
    add_sources(lint_parser, out_dir=False)
    lint_parser.add_argument("--negative-control", required=True)
    one = sub.add_parser("extract-kernel", help="write one kernel, optionally with one identifier renamed")
    one.add_argument("--cpp", required=True)
    one.add_argument("--unit", required=True, choices=sorted(UNITS))
    one.add_argument("--kernel", required=True)
    one.add_argument("--rename", metavar="OLD=NEW")
    one.add_argument("--out", required=True)
    legacy = sub.add_parser("extract-legacy-kernel", help="compose one kernel of the old macro layout")
    legacy.add_argument("--cpp", required=True)
    legacy.add_argument("--header-macro", required=True)
    legacy.add_argument("--body-ident", required=True)
    legacy.add_argument("--out", required=True)
    args = parser.parse_args(argv)

    try:
        if args.command == "extract":
            kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
            write_kernels(kernels, Path(args.out_dir))
            print(f"extracted {len(kernels)} kernels to {Path(args.out_dir).as_posix()}")
            return 0
        if args.command == "extract-kernel":
            cpp = Path(args.cpp)
            matches = [k for k in extract_unit(_read(cpp), UNITS[args.unit], cpp.as_posix()) if k.name == args.kernel]
            if len(matches) != 1:
                raise ExtractError(f"{cpp.as_posix()}: no kernel named {args.kernel!r}")
            text = matches[0].text
            if args.rename:
                old, sep, new = args.rename.partition("=")
                if not sep:
                    raise ExtractError("--rename takes OLD=NEW")
                text, count = rename_identifier(text, old, new)
                print(f"renamed {old} -> {new} ({count} occurrence(s))")
            _write_fixture(Path(args.out), matches[0], text)
            return 0
        if args.command == "extract-legacy-kernel":
            kernel = extract_legacy_kernel(_read(Path(args.cpp)), args.header_macro, args.body_ident)
            _write_fixture(Path(args.out), kernel, kernel.text)
            return 0
        if args.command == "lint":
            return lint(args)
        return check(args)
    except (ExtractError, OSError) as error:
        print(f"ERROR {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
