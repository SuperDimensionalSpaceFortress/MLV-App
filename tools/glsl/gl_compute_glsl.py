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
    r"^ERROR: 0:(\d+): '" + COMPILE_CONTROL_WORD + r"' : Reserved word\.[ \t]*$", re.M
)
GLSLANG_COMPILE_FAILED = 2  # glslang StandAlone EFailCompile; a crash or a usage error is not it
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
CPP_TOKEN = re.compile(r'"(?:[^"\\\n]|\\.)*"|[A-Za-z_]\w*|\d\w*|::|->|\+\+|--|\+=|-=|==|!=|<=|>=|&&|\|\||<<|>>|\S')
# Where the composed source goes, token for token: each unit's loop from its one shaderSpecs()
# call to its one compileComputeProgram() call (the Recon parity-probe swap is test-only and
# pinned verbatim), and the glShaderSource hand-off in GpuGlComputeContext.cpp.
CONSUMERS = {
    "amaze": (
        "const auto &specs = shaderSpecs(); for (int i = 0; i < kKernelCount; ++i) { QString log;"
        " m_programs[i] = ctx.compileComputeProgram( QString::fromLatin1(specs[static_cast<size_t>(i)].name),"
        " specs[static_cast<size_t>(i)].source, &log);"
    ),
    "recon": (
        "const auto &specs = shaderSpecs(); for (int i = 0; i < kKernelCount; ++i) { QString log;"
        " const ShaderSpec &spec = specs[static_cast<size_t>(i)]; const char *source = spec.source;"
        " #ifdef MLVAPP_GL_RECON_PARITY_PROBE if (m_invalidKernelForTest && i == kMean23)"
        ' source = "#version 430\\n#error intentional_recon_compile_failure\\n"; #endif'
        " m_programs[i] = ctx.compileComputeProgram(QString::fromLatin1(spec.name), source, &log);"
    ),
}
CONTEXT_HANDOFF = "const GLchar *srcPtr = glslSource; m_gl->glShaderSource(shader, 1, &srcPtr, nullptr);"
DEFAULT_CONTEXT_CPP = REPO_ROOT / "platform" / "qt" / "GpuGlComputeContext.cpp"
# A preprocessing number is consumed whole so the letters of `1.0e-5` or `0xffu` never read as
# words; then identifiers; then operators (the two-character ones #if needs); then any other
# single character.
GLSL_TOKEN = re.compile(
    r"(?P<num>\.?\d(?:[eE][+-]|[\w.])*)|(?P<word>[A-Za-z_]\w*)"
    r"|(?P<punct>##|&&|\|\||==|!=|<=|>=|<<|>>|\S)"
)
DIRECTIVE = re.compile(r"[ \t]*#[ \t]*([A-Za-z_]\w*)?")
PREDEFINED_NAMES = frozenset({"__LINE__", "__FILE__", "__VERSION__", "GL_core_profile"})
KNOWN_UNDEFINED = frozenset({"GL_ES"})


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


@dataclass(frozen=True)
class CppLex:
    raws: list[RawString]
    code: str  # comments and every literal's contents blanked (newlines kept): identifiers only
    nocomment: str  # comments blanked, literals intact


def _blank(chars: list[str], start: int, end: int) -> None:
    for index in range(start, end):
        if chars[index] != "\n":
            chars[index] = " "


def lex_cpp(text: str) -> CppLex:
    """A C++ lexer just deep enough to tell code from comments and literals: // and /* */
    comments, "..." and '...' literals, and raw strings (any delimiter other than GLSL fails
    closed). A raw-string opener inside a comment or an ordinary literal is not one."""
    found: list[RawString] = []
    code = list(text)
    nocomment = list(text)
    i, n = 0, len(text)
    while i < n:
        if text.startswith("//", i):
            end = text.find("\n", i)
            end = n if end < 0 else end
            _blank(code, i, end)
            _blank(nocomment, i, end)
            i = end
            continue
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                raise ExtractError(f"line {text.count(chr(10), 0, i) + 1}: comment /* is never closed")
            _blank(code, i, end + 2)
            _blank(nocomment, i, end + 2)
            i = end + 2
            continue
        match = RAW_OPEN.match(text, i)
        if match is not None:
            start = i
            while start > 0 and (text[start - 1].isalnum() or text[start - 1] == "_"):
                start -= 1
            if text[start:i] in ("", "u8", "u", "U", "L"):
                line = text.count("\n", 0, i) + 1
                if match.group(1) != DELIMITER:
                    raise ExtractError(
                        f"line {line}: raw-string delimiter {match.group(1)!r} is not {DELIMITER!r}"
                    )
                end = text.find(CLOSER, match.end())
                if end < 0:
                    raise ExtractError(f"line {line}: raw string R\"{DELIMITER}( is never closed")
                line_start = text.rfind("\n", 0, start) + 1
                after = end + len(CLOSER)
                line_end = text.find("\n", after)
                line_end = n if line_end < 0 else line_end
                found.append(RawString(text[line_start:start], text[match.end() : end], line, text[after:line_end], after))
                _blank(code, match.start() + 1, after)
                i = after
                continue
        quote = text[i]
        if quote == '"' or (quote == "'" and not (i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_"))):
            j = i + 1
            while j < n and text[j] != quote:
                if text[j] == "\n":
                    raise ExtractError(f"line {text.count(chr(10), 0, i) + 1}: unterminated {quote} literal")
                j += 2 if text[j] == "\\" else 1
            if j >= n:
                raise ExtractError(f"line {text.count(chr(10), 0, i) + 1}: unterminated {quote} literal")
            _blank(code, i + 1, j)
            i = j + 1
            continue
        i += 1
    return CppLex(found, "".join(code), "".join(nocomment))


def scan_raw_strings(text: str) -> list[RawString]:
    """Every raw string in order (outside comments); any delimiter other than GLSL fails closed."""
    return lex_cpp(text).raws


MACRO_LINE = re.compile(r"(?m)^[ \t]*#[ \t]*(define|undef)[ \t]+([A-Za-z_]\w*)")
INCLUDE_LINE = re.compile(r'(?m)^[ \t]*#[ \t]*include[ \t]*"([^"\n]+)"')
IDENT = re.compile(r"[A-Za-z_]\w*")


def _macro_names(lexed: CppLex) -> dict[str, int]:
    """C++ #define/#undef names outside comments and literals, with their first line."""
    names: dict[str, int] = {}
    for match in MACRO_LINE.finditer(lexed.code):
        names.setdefault(match.group(2), lexed.code.count("\n", 0, match.start()) + 1)
    return names


def _require_no_remap(names: dict[str, int], protected: set[str], where: str) -> None:
    """A C++ macro named after an identifier the composition uses (a kSrc body, the header,
    bodies, sources, push_back, ...) can swap what the driver gets without touching any line
    this tool pins, so any such #define or #undef refuses."""
    clash = sorted(set(names) & protected)
    if clash:
        raise ExtractError(
            f"{where}:{names[clash[0]]}: #define/#undef of {', '.join(clash)}, which the shader composition uses"
        )


INCLUDE_ROOTS = (REPO_ROOT / "platform" / "qt", REPO_ROOT / "src")


def _included_macro_names(cpp: Path, seen: set[Path] | None = None) -> dict[str, tuple[Path, int]]:
    """#define/#undef names from the project headers a .cpp includes with quotes, recursively.
    Like the compiler, a quoted include is looked up beside its includer first, then in the
    project include roots; one found in neither is a system header (e.g. "stdint.h")."""
    seen = set() if seen is None else seen
    names: dict[str, tuple[Path, int]] = {}
    lexed = lex_cpp(normalize_newlines(_read(cpp)))
    for match in INCLUDE_LINE.finditer(lexed.nocomment):
        candidates = [cpp.parent / match.group(1), *(root / match.group(1) for root in INCLUDE_ROOTS)]
        found = next((c.resolve() for c in candidates if c.is_file()), None)
        if found is None or found in seen:
            continue
        header = found
        seen.add(header)
        for name, line in _macro_names(lex_cpp(normalize_newlines(_read(header)))).items():
            names.setdefault(name, (header, line))
        for name, where in _included_macro_names(header, seen).items():
            names.setdefault(name, where)
    return names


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
    """Tokens of comment-free C++ (callers pass lex_cpp(...).nocomment slices or templates)."""
    return CPP_TOKEN.findall(text)


def _identifier_count(code: str, name: str) -> int:
    return sum(1 for match in IDENT.finditer(code) if match.group() == name)


def _check_consumer(nocomment: str, code: str, template: str, source: str) -> set[str]:
    """The loop from `const auto &specs = shaderSpecs();` to its compileComputeProgram call must
    be exactly `template`; shaderSpecs is named only by its definition and this call, and
    compileComputeProgram only here. Returns the identifiers the pinned region uses."""
    anchor = "const auto &specs = shaderSpecs();"
    start = nocomment.find(anchor)
    if start < 0 or nocomment.find(anchor, start + 1) >= 0:
        raise ExtractError(f"{source}: expected exactly one {anchor!r}")
    call = nocomment.find("compileComputeProgram", start)
    end = nocomment.find(";", call) if call >= 0 else -1
    if end < 0 or _cpp_tokens(nocomment[start : end + 1]) != _cpp_tokens(template):
        raise ExtractError(f"{source}: the loop that hands shaderSpecs() sources to compileComputeProgram differs from the pinned form")
    for name, expected in (("shaderSpecs", 2), ("compileComputeProgram", 1)):
        count = _identifier_count(code, name)
        if count != expected:
            raise ExtractError(f"{source}: {name} is named {count} times, expected {expected}")
    return set(IDENT.findall(code[start : end + 1]))


def check_context_handoff(text: str, source: str) -> set[str]:
    """GpuGlComputeContext::compileComputeProgram passes glslSource to glShaderSource through
    srcPtr unchanged, and never reassigns or advances glslSource."""
    lexed = lex_cpp(normalize_newlines(text))
    tokens = _cpp_tokens(lexed.nocomment)
    handoff = _cpp_tokens(CONTEXT_HANDOFF)
    hits = [i for i in range(len(tokens)) if tokens[i : i + len(handoff)] == handoff]
    if len(hits) != 1:
        raise ExtractError(f"{source}: expected exactly one `{CONTEXT_HANDOFF}`, found {len(hits)}")
    for name, expected in (("glShaderSource", 1), ("srcPtr", 2)):
        count = _identifier_count(lexed.code, name)
        if count != expected:
            raise ExtractError(f"{source}: {name} is named {count} times, expected {expected}")
    for index, token in enumerate(tokens):
        if token != "glslSource":
            continue
        after = tokens[index + 1] if index + 1 < len(tokens) else ""
        before = tokens[index - 1] if index > 0 else ""
        if after in ("=", "+=", "-=", "++", "--") or before in ("++", "--"):
            raise ExtractError(f"{source}: glslSource is modified ({before} glslSource {after})")
    return set(IDENT.findall(CONTEXT_HANDOFF)) | {"glslSource", "compileComputeProgram"}


def _check_composition(text: str, unit: Unit, source: str, table_start: int, table_end: int) -> set[str]:
    """Pin shaderSpecs() whole: its signature, then the bodies[] table, then exactly the
    composition below. Any extra statement (an append, a reorder, another literal) refuses.
    `text` is comment-free (lex_cpp(...).nocomment)."""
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
    return set(IDENT.findall(text[signature.start() : close + 1]))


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


def extract_unit(
    text: str,
    unit: Unit,
    source: str,
    *,
    consumer: str | None = None,
    foreign_macros: dict[str, tuple[Path, int]] | None = None,
    also_protected: set[str] = frozenset(),
) -> list[Kernel]:
    """The composed sources of one .cpp, in bodies[] order, exactly as the driver gets them.
    `consumer` pins the loop that hands them to compileComputeProgram; `foreign_macros` are
    #define/#undef names from the headers the .cpp includes."""
    text = normalize_newlines(text)
    lexed = lex_cpp(text)
    header: RawString | None = None
    bodies: dict[str, RawString] = {}
    for raw in lexed.raws:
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
        entries, table_start, table_end = _table_entries(lexed.nocomment)
        protected = _check_composition(lexed.nocomment, unit, source, table_start, table_end)
        if consumer is not None:
            protected |= _check_consumer(lexed.nocomment, lexed.code, consumer, source)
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

    # Each kSrc body and the header are named exactly twice in code (declaration plus table
    # entry, declaration plus composition): an assignment, a #define or any other use that could
    # swap the pointer before shaderSpecs() reads it refuses. Nor may a C++ macro, here or in an
    # included project header, be named after anything the composition or its consumer uses.
    for ident in [unit.header_ident, *bodies]:
        count = _identifier_count(lexed.code, ident)
        if count != 2:
            raise ExtractError(f"{source}: {ident} is named {count} times in code, expected 2 (declaration and one use)")
    protected |= {unit.header_ident, *bodies, "const", "char", "R"} | set(also_protected)
    _require_no_remap(_macro_names(lexed), protected, source)
    if foreign_macros:
        clash = sorted(set(foreign_macros) & protected)
        if clash:
            path, line = foreign_macros[clash[0]]
            raise ExtractError(
                f"{path.as_posix()}:{line}: #define/#undef of {', '.join(clash)}, which {source}'s shader composition uses"
            )
    return kernels


def _read(path: Path) -> str:
    try:
        return path.read_bytes().decode("utf-8")
    except (OSError, UnicodeDecodeError) as error:
        raise ExtractError(f"cannot read {path}: {error}") from None


def extract_all(amaze_cpp: Path, recon_cpp: Path, context_cpp: Path = DEFAULT_CONTEXT_CPP) -> list[Kernel]:
    handoff = check_context_handoff(_read(context_cpp), context_cpp.as_posix())
    kernels: list[Kernel] = []
    for cpp, unit in ((amaze_cpp, AMAZE), (recon_cpp, RECON)):
        kernels += extract_unit(
            _read(cpp),
            unit,
            cpp.as_posix(),
            consumer=CONSUMERS[unit.label],
            foreign_macros=_included_macro_names(cpp),
            also_protected=handoff,
        )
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
        left = f"; the partial staging dir {staging} could not be removed" if staging.exists() else ""
        raise ExtractError(f"cannot write {out_dir}: {error}{left}") from None
    return [out_dir / f"{kernel.name}.comp" for kernel in kernels]


def extract_legacy_kernel(text: str, header_macro: str, body_ident: str) -> Kernel:
    """Compose one kernel of the pre-r2-A32 layout, where each body was declared as
    `const char *kSrcX = <HEADER_MACRO> R"GLSL(...)GLSL";` and the header was
    `#define <HEADER_MACRO> R"GLSL(...)GLSL"`. Adjacent literals concatenate, so the driver got
    header text + body text. Used only to derive the negative-control fixture from history."""
    lexed = lex_cpp(normalize_newlines(text))
    raws = lexed.raws
    directives = [m.group(1) for m in MACRO_LINE.finditer(lexed.code) if m.group(2) in (header_macro, body_ident)]
    if directives != ["define"]:
        raise ExtractError(
            f"{header_macro}/{body_ident} must have exactly one #define (the header) and no #undef; found {directives}"
        )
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
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", word, re.ASCII):
            raise ExtractError(f"{word!r} is not a GLSL identifier")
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


def _expand(tokens: list[Tok], macros: dict[str, Macro], open_tail: bool = False) -> list[Tok]:
    """Expand macros with rescanning. `open_tail` means more source follows after a directive,
    so a function-like macro name left at the very end (directly or produced by an expansion)
    could still be invoked by a `(` the next chunk starts with: that refuses."""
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
            if not stack and open_tail:
                raise ExtractError(
                    f"line {tok.line}: function-like macro {tok.text} ends a chunk that a directive interrupts"
                )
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


def _is_defined(name: str, macros: dict[str, Macro], line: int) -> bool:
    """`defined NAME` / #ifdef NAME. The GLSL predefined macros are defined; GL_ES is not (this is
    desktop GLSL). Any other GL_* or __* name may be defined by the driver (an extension macro),
    which this tool cannot know, so testing one refuses."""
    if name in macros or name in PREDEFINED_NAMES:
        return True
    if name in KNOWN_UNDEFINED:
        return False
    if name.startswith("GL_") or "__" in name:
        raise ExtractError(f"line {line}: {name} may be defined by the driver; its test cannot be modeled")
    return False


def _predefined(logical_line: int, file_no: int, line: int) -> dict[str, Macro]:
    values = {"__LINE__": str(logical_line), "__FILE__": str(file_no), "__VERSION__": "430", "GL_core_profile": "1"}
    return {name: Macro(None, (Tok("num", value, line),)) for name, value in values.items()}


def _eval_if(tokens: list[Tok], macros: dict[str, Macro], line: int, logical_line: int | None = None, file_no: int = 0) -> int:
    """Evaluate a #if/#elif expression the way GLSL 4.30 specifies: `defined` first, then macro
    expansion; any identifier left over is an error (GLSL does not default it to 0)."""
    logical_line = line if logical_line is None else logical_line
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
            resolved.append(Tok("num", "1" if _is_defined(name, macros, line) else "0", line))
            continue
        resolved.append(tok)
        i += 1
    table = {**_predefined(logical_line, file_no, line), **macros}
    expr = _expand(resolved, table)
    for tok in expr:
        if tok.kind == "word":
            raise ExtractError(f"line {line}: undefined identifier {tok.text!r} in #if")
    try:
        return _Expr(expr, line).parse()
    except (RecursionError, ValueError, OverflowError) as error:
        raise ExtractError(f"line {line}: #if expression cannot be evaluated: {type(error).__name__}") from None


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
    line_delta = 0  # #line N makes the next physical line logical line N
    file_no = 0

    def active() -> bool:
        return all(frame[0] for frame in conditions)

    def flush(open_tail: bool = True) -> None:
        out.extend(_expand(pending, macros, open_tail=open_tail))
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
                taken = bool(_eval_if(rest, macros, line, line + line_delta, file_no))
            else:
                if len(rest) != 1 or rest[0].kind != "word":
                    raise ExtractError(f"line {line}: #{name} takes one name")
                defined = _is_defined(rest[0].text, macros, line)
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
                taken = not frame[1] and enclosing and bool(_eval_if(rest, macros, line, line + line_delta, file_no))
                frame[0], frame[1] = taken, frame[1] or taken
        elif not active():
            pass
        elif name == "define":
            flush()
            if not rest or rest[0].kind != "word":
                raise ExtractError(f"line {line}: #define without a macro name")
            macro_name = rest[0].text
            if macro_name.startswith("GL_") or "__" in macro_name:
                raise ExtractError(f"line {line}: #define {macro_name} uses a name GLSL reserves")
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
            if rest[0].text.startswith("GL_") or "__" in rest[0].text:
                raise ExtractError(f"line {line}: #undef {rest[0].text} uses a name GLSL reserves")
            macros.pop(rest[0].text, None)
        elif name == "line":
            numbers = _expand(rest, {**_predefined(line + line_delta, file_no, line), **macros})
            values = [t.text for t in numbers]
            if not 1 <= len(values) <= 2 or not all(re.fullmatch(r"[0-9]+", v) for v in values):
                raise ExtractError(f"line {line}: #line takes a line number and an optional source number")
            line_delta = int(values[0]) - (line + 1)
            if len(values) == 2:
                file_no = int(values[1])
        elif name in ("version", "extension", "pragma", "error", ""):
            pass  # no effect on the identifiers the parser sees; glslang `check` judges #error
        else:
            raise ExtractError(f"line {line}: unknown directive #{name}")
        pos = end + 1
    if conditions:
        raise ExtractError("an #if is never closed by #endif")
    flush(open_tail=False)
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


def load_control(fixture: Path) -> tuple[str, dict[str, int], str]:
    """A negative control and its provenance (<stem>.provenance.json beside it): the .cpp it came
    from, how its lines map back, and the sha256/bytes of the fixture, which must match the
    bytes read here (once; the checks use exactly these bytes). Anything unusable fails closed."""
    try:
        provenance = fixture.with_name(fixture.stem + ".provenance.json")
        data_bytes = fixture.read_bytes()
        data = json.loads(provenance.read_text(encoding="utf-8"))
        mapping = data["line_map"]
        values = {key: mapping[key] for key in ("header_cpp_line", "header_newlines", "body_cpp_line")}
        label_parts = (data["source_path"], data["source_revision"])
        pinned = (data["sha256"], data["bytes"])
        text = data_bytes.decode("utf-8")
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise ExtractError(f"negative control {fixture.as_posix()} has no usable provenance: {error}") from None
    if not all(isinstance(part, str) and part.strip() == part and part for part in label_parts):
        raise ExtractError(f"{provenance.name}: source_path and source_revision must be non-blank strings")
    if pinned != (hashlib.sha256(data_bytes).hexdigest(), len(data_bytes)):
        raise ExtractError(f"{provenance.name}: sha256/bytes do not match {fixture.as_posix()}")
    for key, value in values.items():
        if type(value) is not int or value < 1:
            raise ExtractError(f"{provenance.name}: line_map.{key} must be a positive integer, got {value!r}")
    if values["header_newlines"] >= text.count("\n"):
        raise ExtractError(f"{provenance.name}: line_map.header_newlines is not inside the fixture")
    return f"{label_parts[0]}@{label_parts[1]}", values, text


def load_line_map(fixture: Path) -> tuple[str, dict[str, int]]:
    label, values, _ = load_control(fixture)
    return label, values


def _map(line_map: dict[str, int], composed_line: int) -> int:
    return Kernel("", "", "", "", line_map["header_cpp_line"], line_map["header_newlines"], line_map["body_cpp_line"]).cpp_line(composed_line)


def _describe(finding: LintFinding) -> str:
    origin = {"": "", "#define": " (a macro name)"}.get(finding.via, f" (from macro {finding.via})")
    return f"{finding.word!r} is a layout-qualifier name used as an identifier{origin}: {finding.text}"


def lint(args: argparse.Namespace) -> int:
    kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
    negative = Path(args.negative_control)
    label, line_map, negative_text = load_control(negative)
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

    found = [f for f in lint_source(negative_text) if f.word == LINT_CONTROL_WORD]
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


def run_glslang(glslang: str, source: str) -> tuple[int, str]:
    """Compile `source` (these exact UTF-8 bytes, fed on stdin, so no file can be swapped between
    extraction and compilation) in glslang's default OpenGL mode."""
    try:
        result = subprocess.run(
            [glslang, "--stdin", "-S", "comp"],
            input=source.encode("utf-8"),
            capture_output=True,
            timeout=GLSLANG_TIMEOUT_SEC,
            check=False,
            creationflags=_NO_WINDOW,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        return -1, f"cannot run {glslang}: {error}"
    log = (result.stdout + result.stderr).decode("utf-8", errors="replace")
    return result.returncode, normalize_newlines(log).strip()


LINE_DIRECTIVE = re.compile(r"(?m)^[ \t]*#[ \t]*line\b")


def compile_control_verdict(code: int, log: str, fixture_text: str) -> tuple[bool, str]:
    """The glslang negative control passes only when glslang ran and exited 2 (EFailCompile),
    and reported its reserved-word error for `union` in source string 0 at a fixture line whose
    code (comments aside) holds `union` as a word. A crash, another error, an #error message
    naming the word, or a fixture whose line numbers #line could shift is not proof."""
    if code == 0:
        return False, "negative control compiled: the compiler is not strict"
    if code != GLSLANG_COMPILE_FAILED:
        return False, f"glslang exited {code}, not {GLSLANG_COMPILE_FAILED} (a compile failure): {log}"
    text = normalize_newlines(fixture_text)
    if LINE_DIRECTIVE.search(text) or "\\\n" in text:
        return False, "the control uses #line or a line continuation, so glslang's line numbers cannot be trusted"
    lines = _splice_and_strip(text)[0].split("\n")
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
    for kernel in kernels:
        if LINE_DIRECTIVE.search(kernel.text):
            raise ExtractError(f"{kernel.source}: {kernel.name} uses #line, so glslang's line numbers would not map back")
    negative = Path(args.negative_control)
    label, line_map, negative_text = load_control(negative)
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
    write_kernels(kernels, Path(args.out_dir))  # for inspection; glslang reads the same bytes from stdin
    print(f"glslang: {version[0] if version else '(no version output)'}")
    print(f"mode: {args.glslang} --stdin -S comp (OpenGL GLSL, no -V/-G/--target-env)")

    failures = 0
    for kernel in kernels:
        code, log = run_glslang(args.glslang, kernel.text)
        if code == 0:
            print(f"OK   {kernel.name} ({kernel.source})")
            continue
        failures += 1
        print(f"FAIL {kernel.name} ({kernel.source}) glslang exit {code}")
        print(log)
        for line in sorted({int(m.group(1)) for m in GLSLANG_LINE.finditer(log)}):
            print(f"  {kernel.name} line {line} -> {kernel.source}:{kernel.cpp_line(line)}")

    code, log = run_glslang(args.glslang, negative_text)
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
            if args.rename is not None:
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
    except (ExtractError, OSError, ValueError) as error:
        print(f"ERROR {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
