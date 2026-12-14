"""Offline checks of the GL compute kernels (GL-COMPUTE-GLSL-OFFLINE-STRICT-COMPILE-1).

Each GL compute kernel lives in platform/qt as a C++ raw string R"GLSL( ... )GLSL". The driver
compiles std::string(<common header>) + <body> for every entry of the static bodies[] table in
shaderSpecs(), and GpuGlComputeContext::compileComputeProgram hands that string to glShaderSource
unchanged. This tool rebuilds those exact sources from the .cpp files and runs two checks, each
with its own negative control, so neither can pass by being blind:

* `check` compiles every kernel with glslangValidator in its default OpenGL GLSL mode
  (`-S comp`, never -V, -G or --target-env), so a reserved word or a syntax error fails CI
  without a GPU driver. Its negative control must fail with a glslang error naming `union`.
* `lint` (stdlib only) rejects a GLSL layout-qualifier name used as an identifier. Desktop
  GLSL 4.30 does not reserve these names and glslang accepts them, but a strict driver
  rejected `packed` (renamed to `packedPair` by 7f8741161). Its negative control must fail
  naming `packed` and the .cpp line it came from.

Any structural surprise fails closed: the tool refuses to guess what the driver would see.

    python -m tools.glsl.gl_compute_glsl extract --out-dir D
    python -m tools.glsl.gl_compute_glsl lint --negative-control F
    python -m tools.glsl.gl_compute_glsl check --glslang EXE --negative-control F --out-dir D

Exit codes: 0 green, 1 a kernel or the negative control failed, 2 a structural or usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_AMAZE_CPP = REPO_ROOT / "platform" / "qt" / "GpuGlComputeAmaze.cpp"
DEFAULT_RECON_CPP = REPO_ROOT / "platform" / "qt" / "GpuGlComputeRecon.cpp"

# Every composed source starts with the header's own first bytes: the newline right after
# R"GLSL( and the version line. The driver sees exactly these bytes.
LEADING = "\n#version 430\n"
DELIMITER = "GLSL"
CLOSER = ")" + DELIMITER + '"'
GLSLANG_TIMEOUT_SEC = 120

# The glslang negative control must fail with an error that quotes this token. glslang quotes
# the offending token ("ERROR: 0:196: 'union' : Reserved word."), so a fixture path that happens
# to contain the word cannot satisfy the check.
COMPILE_CONTROL_WORD = "union"
COMPILE_CONTROL_ERROR = re.compile(r"^ERROR: [^\n]*'" + COMPILE_CONTROL_WORD + r"'[^\n]*$", re.M)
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
TABLE_ENTRY = re.compile(r'\{\s*"([^"\\]*)"\s*,\s*([A-Za-z_]\w*)\s*\}')
KERNEL_NAME = re.compile(r"k_[a-z0-9_]+")
GLSLANG_LINE = re.compile(r"^(?:ERROR|WARNING): [^:\s]*:(\d+):", re.M)
# A preprocessing number is consumed whole so the letters of `1.0e-5` or `0xffu` never read as
# words; then identifiers; then any other single character.
LINT_TOKEN = re.compile(r"(?P<num>\.?\d(?:[eE][+-]|[\w.])*)|(?P<word>[A-Za-z_]\w*)|(?P<punct>\S)")
DIRECTIVE = re.compile(r"[ \t]*#[ \t]*([A-Za-z_]\w*)?")


class ExtractError(Exception):
    """The .cpp no longer has the shape this tool can reproduce byte-exactly."""


@dataclass(frozen=True)
class Unit:
    label: str
    header_ident: str
    expected_count: int


AMAZE = Unit("amaze", "kGlslAmazeCommonHeader", 28)
RECON = Unit("recon", "kGlslReconCommonHeader", 19)
UNITS = {AMAZE.label: AMAZE, RECON.label: RECON}


@dataclass(frozen=True)
class RawString:
    prefix: str  # the text on the opener's line before R"
    text: str
    line: int  # 1-based line of the R"GLSL( opener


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
        """Map a 1-based line of the composed source to its line in the .cpp file."""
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
    line: int  # 1-based line of the composed source
    word: str
    text: str  # that source line, stripped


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
        found.append(RawString(text[line_start : match.start()], text[match.end() : end], line))
        pos = end + len(CLOSER)


def _exactly_once(text: str, line: str) -> None:
    count = sum(1 for candidate in text.split("\n") if candidate.strip() == line)
    if count != 1:
        raise ExtractError(f"composition line {line!r} found {count} times, expected exactly 1")


def _table_entries(text: str) -> list[tuple[str, str]]:
    start = text.find(TABLE_OPEN)
    if start < 0 or text.find(TABLE_OPEN, start + 1) >= 0:
        raise ExtractError(f"expected exactly one {TABLE_OPEN!r}")
    body_start = start + len(TABLE_OPEN)
    end = text.find("};", body_start)
    if end < 0:
        raise ExtractError("the bodies[] table is never closed")
    block = text[body_start:end]
    entries = [(m.group(1), m.group(2)) for m in TABLE_ENTRY.finditer(block)]
    leftover = TABLE_ENTRY.sub("", block)
    if not re.fullmatch(r"[\s,]*", leftover):
        raise ExtractError(f"the bodies[] table holds text this tool cannot read: {leftover.strip()!r}")
    return entries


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
            header = raw
        elif body_match:
            ident = body_match.group(1)
            if ident in bodies:
                raise ExtractError(f"{source}:{raw.line}: {ident} is defined twice")
            bodies[ident] = raw
        else:
            raise ExtractError(
                f"{source}:{raw.line}: raw string is not bound to a header or kSrc declaration "
                f"(line starts {raw.prefix.strip()!r})"
            )
    if header is None:
        raise ExtractError(f"{source}: no {unit.header_ident} raw string")

    for line in (
        TABLE_OPEN,
        "for (const ShaderSpec &body : bodies)",
        f"out.push_back(std::string({unit.header_ident}) + body.source);",
        "out.push_back({ bodies[i].name, sources[i].c_str() });",
    ):
        try:
            _exactly_once(text, line)
        except ExtractError as error:
            raise ExtractError(f"{source}: {error}") from None

    kernels: list[Kernel] = []
    names: set[str] = set()
    used: set[str] = set()
    for name, ident in _table_entries(text):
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
    """Write <name>.comp (LF, UTF-8, byte-exact) and manifest.json into an empty directory."""
    if out_dir.exists() and any(out_dir.iterdir()):
        raise ExtractError(f"out-dir {out_dir} is not empty")
    out_dir.mkdir(parents=True, exist_ok=True)
    paths: list[Path] = []
    manifest = []
    for kernel in kernels:
        data = kernel.text.encode("utf-8")
        path = out_dir / f"{kernel.name}.comp"
        path.write_bytes(data)
        paths.append(path)
        manifest.append(
            {
                "name": kernel.name,
                "source": kernel.source,
                "body": kernel.body_ident,
                "bytes": len(data),
                "sha256": hashlib.sha256(data).hexdigest(),
            }
        )
    (out_dir / "manifest.json").write_text(
        json.dumps({"kernels": manifest}, indent=2) + "\n", encoding="utf-8", newline="\n"
    )
    return paths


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
    composed = headers[0].text + bodies[0].text
    if not composed.startswith(LEADING):
        raise ExtractError(f"{body_ident} does not start with {LEADING!r}")
    return Kernel(
        body_ident, "", body_ident, composed, headers[0].line, headers[0].text.count("\n"), bodies[0].line
    )


def rename_identifier(text: str, old: str, new: str) -> tuple[str, int]:
    """Rename every whole-word `old` to `new`; refuse when `old` is absent or `new` is present."""
    for word in (old, new):
        if not re.fullmatch(r"[A-Za-z_]\w*", word):
            raise ExtractError(f"{word!r} is not an identifier")
    if re.search(rf"\b{re.escape(new)}\b", text):
        raise ExtractError(f"{new!r} already occurs in the source")
    renamed, count = re.subn(rf"\b{re.escape(old)}\b", new, text)
    if count == 0:
        raise ExtractError(f"{old!r} does not occur in the source")
    return renamed, count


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


def _segments(code: str) -> list[tuple[int, int]]:
    """Split comment-free code into spans that are tokenized on their own: each #define line is
    one span (its tokens never pair with the code around it); every other directive (#version,
    #if, #pragma, #error ...) is dropped, since it declares no GLSL identifier; the code between
    directives forms the remaining spans."""
    spans: list[tuple[int, int]] = []
    start = 0
    pos = 0
    while pos <= len(code):
        end = code.find("\n", pos)
        end = len(code) if end < 0 else end
        directive = DIRECTIVE.match(code, pos, end)
        if directive is not None:
            if start < pos:
                spans.append((start, pos))
            if directive.group(1) == "define":
                spans.append((directive.end(), end))
            start = end
        pos = end + 1
    if start < len(code):
        spans.append((start, len(code)))
    return spans


def lint_source(text: str) -> list[LintFinding]:
    """Every use of a LINT_DENYLIST name as an identifier: a variable, parameter, function,
    struct, block, instance or member name, or a reference to one (a reference cannot exist
    without a declaration). Two uses are allowed: anything inside `layout( ... )`, and `shared`
    as a storage qualifier, i.e. directly followed by another word (a type or qualifier). A
    name is never directly followed by a word in valid GLSL, and `x.shared` is a member name."""
    text = normalize_newlines(text)
    code, lines = _splice_and_strip(text)
    source_lines = text.split("\n")
    findings: list[LintFinding] = []
    for start, end in _segments(code):
        tokens = [m for m in LINT_TOKEN.finditer(code, start, end)]
        index = 0
        while index < len(tokens):
            token = tokens[index]
            word = token.group("word")
            if word == "layout" and index + 1 < len(tokens) and tokens[index + 1].group() == "(":
                depth = 0
                index += 1
                while index < len(tokens):
                    depth += {"(": 1, ")": -1}.get(tokens[index].group(), 0)
                    if depth == 0:
                        break
                    index += 1
                if depth != 0:
                    raise ExtractError(f"line {lines[token.start()]}: layout( is never closed")
                index += 1
                continue
            if word in LINT_DENYLIST:
                after = tokens[index + 1] if index + 1 < len(tokens) else None
                before = tokens[index - 1].group() if index > 0 else ""
                qualifier = word == "shared" and before != "." and after is not None and after.group("word")
                if not qualifier:
                    line = lines[token.start()]
                    findings.append(LintFinding(line, word, source_lines[line - 1].strip()))
            index += 1
    return findings


def load_line_map(fixture: Path) -> tuple[str, dict[str, int]]:
    """The fixture's provenance (<stem>.provenance.json beside it) names the .cpp it came from
    and how its lines map back to that file; a negative control without one fails closed."""
    provenance = fixture.with_name(fixture.stem + ".provenance.json")
    try:
        data = json.loads(provenance.read_text(encoding="utf-8"))
        mapping = data["line_map"]
        values = {key: int(mapping[key]) for key in ("header_cpp_line", "header_newlines", "body_cpp_line")}
        label = f"{data['source_path']}@{data['source_revision']}"
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise ExtractError(f"negative control {fixture.as_posix()} has no usable line_map in {provenance.name}: {error}") from None
    return label, values


def _map(line_map: dict[str, int], composed_line: int) -> int:
    return Kernel("", "", "", "", line_map["header_cpp_line"], line_map["header_newlines"], line_map["body_cpp_line"]).cpp_line(composed_line)


def lint(args: argparse.Namespace) -> int:
    kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
    print(f"lint: layout-qualifier names used as identifiers ({', '.join(LINT_DENYLIST)})")
    failures = 0
    for kernel in kernels:
        found = lint_source(kernel.text)
        if not found:
            print(f"OK   {kernel.name} ({kernel.source})")
            continue
        failures += 1
        for finding in found:
            print(
                f"FAIL {kernel.name} line {finding.line} -> {kernel.source}:{kernel.cpp_line(finding.line)}: "
                f"{finding.word!r} is a layout-qualifier name used as an identifier: {finding.text}"
            )

    negative = Path(args.negative_control)
    label, line_map = load_line_map(negative)
    found = [f for f in lint_source(_read(negative)) if f.word == LINT_CONTROL_WORD]
    if not found:
        print(f"FAIL negative control {negative.as_posix()} passed the lint: no {LINT_CONTROL_WORD!r} identifier found")
        failures += 1
    else:
        first = found[0]
        print(
            f"NEGATIVE CONTROL OK: {negative.as_posix()} rejected: line {first.line} -> "
            f"{label}:{_map(line_map, first.line)}: {first.word!r} used as an identifier: {first.text}"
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
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        return -1, f"cannot run {glslang}: {error}"
    return result.returncode, (result.stdout + result.stderr).strip()


def compile_control_verdict(code: int, log: str) -> tuple[bool, str]:
    """The glslang negative control passes only when glslang ran, failed, and quoted `union`
    in an ERROR line. A crash (negative exit) or an unrelated error is not proof of strictness."""
    if code == 0:
        return False, "negative control compiled: the compiler is not strict"
    if code < 0:
        return False, f"glslang did not run or crashed (exit {code}): {log}"
    named = COMPILE_CONTROL_ERROR.search(log)
    if named is None:
        return False, f"failed (exit {code}) without an ERROR quoting {COMPILE_CONTROL_WORD!r}:\n{log}"
    return True, named.group(0).strip()


def check(args: argparse.Namespace) -> int:
    kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
    negative = Path(args.negative_control)
    label, line_map = load_line_map(negative)
    paths = write_kernels(kernels, Path(args.out_dir))
    try:
        version = subprocess.run(
            [args.glslang, "--version"], capture_output=True, text=True, timeout=60, check=True
        ).stdout.strip().splitlines()
    except (OSError, subprocess.SubprocessError) as error:
        print(f"ERROR cannot run {args.glslang} --version: {error}", file=sys.stderr)
        return 2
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
    ok, detail = compile_control_verdict(code, log)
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
    out.write_bytes(data)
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
    except ExtractError as error:
        print(f"ERROR {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
