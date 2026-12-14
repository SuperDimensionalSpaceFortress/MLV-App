"""Offline strict compile of the GL compute kernels (GL-COMPUTE-GLSL-OFFLINE-STRICT-COMPILE-1).

Each GL compute kernel lives in platform/qt as a C++ raw string R"GLSL( ... )GLSL". The driver
compiles std::string(<common header>) + <body> for every entry of the static bodies[] table in
shaderSpecs(), and GpuGlComputeContext::compileComputeProgram hands that string to glShaderSource
unchanged. This tool rebuilds those exact sources from the .cpp files and compiles each one with
glslangValidator in its default OpenGL GLSL mode (`-S comp`, never -V, -G or --target-env), so a
reserved word or a syntax error fails CI without a GPU driver.

Any structural surprise fails closed: the tool refuses to guess what the driver would see.

    python -m tools.glsl.gl_compute_glsl extract --out-dir D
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
NEGATIVE_CONTROL_WORD = "packed"
GLSLANG_TIMEOUT_SEC = 120

# Any raw-string opener, whatever its delimiter (a d-char sequence is at most 16 characters
# and excludes space, parentheses, backslash and control characters).
RAW_OPEN = re.compile(r'R"([^()\\\s"]{0,16})\(')
HEADER_DECL = re.compile(r"const char (kGlsl\w+CommonHeader)\[\] = ")
BODY_DECL = re.compile(r"const char \*(kSrc\w+) = ")
TABLE_OPEN = "static const ShaderSpec bodies[] = {"
TABLE_ENTRY = re.compile(r'\{\s*"([^"\\]*)"\s*,\s*([A-Za-z_]\w*)\s*\}')
KERNEL_NAME = re.compile(r"k_[a-z0-9_]+")
GLSLANG_LINE = re.compile(r"^(?:ERROR|WARNING): [^:\s]*:(\d+):", re.M)
NEGATIVE_CONTROL_ERROR = re.compile(r"^ERROR:.*\b" + NEGATIVE_CONTROL_WORD + r"\b.*$", re.M)


class ExtractError(Exception):
    """The .cpp no longer has the shape this tool can reproduce byte-exactly."""


@dataclass(frozen=True)
class Unit:
    label: str
    header_ident: str
    expected_count: int


AMAZE = Unit("amaze", "kGlslAmazeCommonHeader", 28)
RECON = Unit("recon", "kGlslReconCommonHeader", 19)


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


def extract_legacy_kernel(text: str, header_macro: str, body_ident: str) -> str:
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
    return composed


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


def check(args: argparse.Namespace) -> int:
    kernels = extract_all(Path(args.amaze_cpp), Path(args.recon_cpp))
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

    negative = Path(args.negative_control)
    code, log = run_glslang(args.glslang, negative)
    named = NEGATIVE_CONTROL_ERROR.search(log)
    if code == 0:
        print(f"FAIL negative control compiled: the compiler is not strict ({negative.as_posix()})")
        failures += 1
    elif named is None:
        print(
            f"FAIL negative control {negative.as_posix()} failed (exit {code}) without an error "
            f"naming {NEGATIVE_CONTROL_WORD!r}:"
        )
        print(log)
        failures += 1
    else:
        print(f"NEGATIVE CONTROL OK: {negative.as_posix()} rejected: {named.group(0).strip()}")

    print(f"{len(kernels)} kernels, {failures} failure(s)")
    return 1 if failures else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m tools.glsl.gl_compute_glsl", description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    def add_sources(p: argparse.ArgumentParser) -> None:
        p.add_argument("--amaze-cpp", default=str(DEFAULT_AMAZE_CPP))
        p.add_argument("--recon-cpp", default=str(DEFAULT_RECON_CPP))
        p.add_argument("--out-dir", required=True)

    add_sources(sub.add_parser("extract", help="write <kernel>.comp and manifest.json"))
    check_parser = sub.add_parser("check", help="extract, compile every kernel, prove strictness")
    add_sources(check_parser)
    check_parser.add_argument("--glslang", required=True)
    check_parser.add_argument("--negative-control", required=True)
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
        if args.command == "extract-legacy-kernel":
            composed = extract_legacy_kernel(_read(Path(args.cpp)), args.header_macro, args.body_ident)
            data = composed.encode("utf-8")
            Path(args.out).write_bytes(data)
            print(f"wrote {args.out} sha256={hashlib.sha256(data).hexdigest()} bytes={len(data)}")
            return 0
        return check(args)
    except ExtractError as error:
        print(f"ERROR {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
