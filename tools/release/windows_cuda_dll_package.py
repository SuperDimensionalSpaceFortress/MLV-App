"""Stage and check the CUDA playback backend DLL in the Windows release artifact.

WINDOWS-RELEASE-CUDA-DLL-PACKAGING-1. MLVApp.exe loads ``igpu_recon_cuda.dll`` from its own
directory (src/mlv/llrawproc/llrawproc.c, the default of the DLL path resolver and the
LoadLibraryA call). A release tree without that file can only ever run the Playback backend
setting's Auto on the CPU, so the Windows release workflow refuses to upload one.

Two commands, both pure Python (no pefile, no dumpbin), so the same code runs in the unit
tests on any OS and on the hosted Windows runner:

``stage``  copies the freshly built DLL into an output directory under its load name, then
           walks its PE import table (normal and delay-load imports) and copies every
           non-system dependency it finds in the given ``--runtime-dir`` directories (the MSVC
           CRT redistributables), recursively. A dependency found nowhere is a refusal.
``check``  refuses unless the staged directory holds ``igpu_recon_cuda.dll`` as an x86-64 PE32+
           DLL that exports every name in ``igpu_recon_cuda.def`` and whose whole import
           closure is either a Windows system DLL or a file staged beside it.

Exit codes: 0 OK, 2 usage, 3 REFUSED (one ``REFUSED <tag> <detail>`` line on stdout).
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import struct
import sys
from pathlib import Path

DLL_NAME = "igpu_recon_cuda.dll"

IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_FILE_DLL = 0x2000
PE32_PLUS_MAGIC = 0x20B
EXPORT_DIRECTORY = 0
IMPORT_DIRECTORY = 1
DELAY_IMPORT_DIRECTORY = 13

MAX_SECTIONS = 96
MAX_DESCRIPTORS = 4096
MAX_EXPORT_NAMES = 65536
MAX_NAME_BYTES = 512
MAX_CLOSURE = 256

# DLLs a Windows 10/11 x64 machine always has in System32, plus the NVIDIA driver's nvcuda.dll.
# nvcuda.dll ships with the display driver, never with an application: a machine without an
# NVIDIA driver fails LoadLibrary of the backend and the app keeps the CPU path, which is the
# designed fallback. Everything NOT listed here (vcruntime140.dll, msvcp140.dll, cudart64_*.dll,
# ...) must be staged beside the DLL.
SYSTEM_DLLS = frozenset(
    name.lower()
    for name in (
        "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
        "shell32.dll", "shlwapi.dll", "ole32.dll", "oleaut32.dll", "ws2_32.dll", "winmm.dll",
        "version.dll", "setupapi.dll", "bcrypt.dll", "crypt32.dll", "psapi.dll", "dbghelp.dll",
        "comdlg32.dll", "opengl32.dll", "glu32.dll", "dxgi.dll", "d3d11.dll", "d3d12.dll",
        "ucrtbase.dll", "msvcrt.dll", "rpcrt4.dll", "secur32.dll", "cfgmgr32.dll",
        "nvcuda.dll",
    )
)
SYSTEM_PREFIXES = ("api-ms-win-", "ext-ms-")


class PackageError(Exception):
    """A refusal: ``tag`` is a stable machine-readable reason, ``detail`` says what was seen."""

    def __init__(self, tag: str, detail: str) -> None:
        super().__init__(f"{tag} {detail}")
        self.tag = tag
        self.detail = detail


def is_system_dll(name: str) -> bool:
    lowered = name.lower()
    return lowered in SYSTEM_DLLS or lowered.startswith(SYSTEM_PREFIXES)


def _u16(data: bytes, offset: int, what: str) -> int:
    if offset < 0 or offset + 2 > len(data):
        raise PackageError("malformed-pe", f"{what} at 0x{offset:x} is past the end of the file")
    return struct.unpack_from("<H", data, offset)[0]


def _u32(data: bytes, offset: int, what: str) -> int:
    if offset < 0 or offset + 4 > len(data):
        raise PackageError("malformed-pe", f"{what} at 0x{offset:x} is past the end of the file")
    return struct.unpack_from("<I", data, offset)[0]


def _u64(data: bytes, offset: int, what: str) -> int:
    if offset < 0 or offset + 8 > len(data):
        raise PackageError("malformed-pe", f"{what} at 0x{offset:x} is past the end of the file")
    return struct.unpack_from("<Q", data, offset)[0]


class PeImage:
    """The few PE32+ facts the package check needs, parsed with bounds checks on every read."""

    def __init__(self, data: bytes, label: str) -> None:
        self.label = label
        self.data = data
        if len(data) < 64 or data[:2] != b"MZ":
            raise PackageError("not-pe", f"{label} has no MZ header")
        pe = _u32(data, 0x3C, "e_lfanew")
        if data[pe : pe + 4] != b"PE\0\0":
            raise PackageError("not-pe", f"{label} has no PE signature at 0x{pe:x}")
        self.machine = _u16(data, pe + 4, "Machine")
        section_count = _u16(data, pe + 6, "NumberOfSections")
        optional_size = _u16(data, pe + 20, "SizeOfOptionalHeader")
        self.characteristics = _u16(data, pe + 22, "Characteristics")
        optional = pe + 24
        self.magic = _u16(data, optional, "optional header Magic")
        if self.machine != IMAGE_FILE_MACHINE_AMD64:
            raise PackageError("wrong-machine", f"{label} machine is 0x{self.machine:04x}, expected 0x8664 (x86-64)")
        if self.magic != PE32_PLUS_MAGIC:
            raise PackageError("wrong-machine", f"{label} optional header magic is 0x{self.magic:x}, expected 0x20b (PE32+)")
        if section_count == 0 or section_count > MAX_SECTIONS:
            raise PackageError("malformed-pe", f"{label} declares {section_count} sections")
        if optional_size < 112:
            raise PackageError("malformed-pe", f"{label} optional header is {optional_size} bytes")
        self.image_base = _u64(data, optional + 24, "ImageBase")
        rva_count = _u32(data, optional + 108, "NumberOfRvaAndSizes")
        rva_count = min(rva_count, 16, (optional_size - 112) // 8)
        self.directories: list[tuple[int, int]] = []
        for index in range(rva_count):
            entry = optional + 112 + index * 8
            self.directories.append((_u32(data, entry, "data directory RVA"), _u32(data, entry + 4, "data directory size")))
        self.sections: list[tuple[int, int, int, int]] = []
        table = optional + optional_size
        for index in range(section_count):
            header = table + index * 40
            virtual_size = _u32(data, header + 8, "section VirtualSize")
            virtual_address = _u32(data, header + 12, "section VirtualAddress")
            raw_size = _u32(data, header + 16, "section SizeOfRawData")
            raw_pointer = _u32(data, header + 20, "section PointerToRawData")
            self.sections.append((virtual_address, max(virtual_size, raw_size), raw_pointer, raw_size))

    @property
    def is_dll(self) -> bool:
        return bool(self.characteristics & IMAGE_FILE_DLL)

    def directory(self, index: int) -> tuple[int, int]:
        return self.directories[index] if index < len(self.directories) else (0, 0)

    def offset(self, rva: int, what: str) -> int:
        for virtual_address, span, raw_pointer, raw_size in self.sections:
            if virtual_address <= rva < virtual_address + span:
                delta = rva - virtual_address
                if delta >= raw_size:
                    raise PackageError("malformed-pe", f"{self.label} {what} RVA 0x{rva:x} has no file bytes")
                position = raw_pointer + delta
                if position >= len(self.data):
                    raise PackageError("malformed-pe", f"{self.label} {what} RVA 0x{rva:x} maps past the end of the file")
                return position
        raise PackageError("malformed-pe", f"{self.label} {what} RVA 0x{rva:x} is in no section")

    def ascii_at(self, rva: int, what: str) -> str:
        start = self.offset(rva, what)
        end = self.data.find(b"\0", start, start + MAX_NAME_BYTES + 1)
        if end < 0:
            raise PackageError("malformed-pe", f"{self.label} {what} at RVA 0x{rva:x} is unterminated or longer than {MAX_NAME_BYTES} bytes")
        raw = self.data[start:end]
        if not raw or any(byte < 0x20 or byte > 0x7E for byte in raw):
            raise PackageError("malformed-pe", f"{self.label} {what} at RVA 0x{rva:x} is not a printable ASCII name")
        return raw.decode("ascii")

    def exports(self) -> list[str]:
        rva, size = self.directory(EXPORT_DIRECTORY)
        if rva == 0 or size == 0:
            return []
        base = self.offset(rva, "export directory")
        count = _u32(self.data, base + 24, "export NumberOfNames")
        names_rva = _u32(self.data, base + 32, "export AddressOfNames")
        if count > MAX_EXPORT_NAMES:
            raise PackageError("malformed-pe", f"{self.label} declares {count} export names")
        names: list[str] = []
        if count:
            table = self.offset(names_rva, "export name table")
            for index in range(count):
                names.append(self.ascii_at(_u32(self.data, table + index * 4, "export name RVA"), "export name"))
        return names

    def imports(self) -> list[str]:
        names: list[str] = []
        rva, size = self.directory(IMPORT_DIRECTORY)
        if rva and size:
            base = self.offset(rva, "import directory")
            for index in range(MAX_DESCRIPTORS + 1):
                if index == MAX_DESCRIPTORS:
                    raise PackageError("malformed-pe", f"{self.label} import directory has no terminator within {MAX_DESCRIPTORS} entries")
                entry = base + index * 20
                fields = [_u32(self.data, entry + field, "import descriptor") for field in range(0, 20, 4)]
                if not any(fields):
                    break
                names.append(self.ascii_at(fields[3], "import DLL name"))
        rva, size = self.directory(DELAY_IMPORT_DIRECTORY)
        if rva and size:
            base = self.offset(rva, "delay import directory")
            for index in range(MAX_DESCRIPTORS + 1):
                if index == MAX_DESCRIPTORS:
                    raise PackageError("malformed-pe", f"{self.label} delay import directory has no terminator within {MAX_DESCRIPTORS} entries")
                entry = base + index * 32
                fields = [_u32(self.data, entry + field, "delay import descriptor") for field in range(0, 32, 4)]
                if not any(fields):
                    break
                name_ref = fields[1]
                if not fields[0] & 1:
                    # Version-1 descriptors hold virtual addresses, not RVAs.
                    name_ref -= self.image_base
                    if name_ref < 0:
                        raise PackageError("malformed-pe", f"{self.label} delay import name VA is below ImageBase")
                names.append(self.ascii_at(name_ref, "delay import DLL name"))
        return names


def read_def_exports(def_path: Path) -> list[str]:
    """The EXPORTS names of a module-definition file, in order (comments and ordinals ignored)."""
    names: list[str] = []
    in_exports = False
    for raw_line in def_path.read_text(encoding="ascii").splitlines():
        line = raw_line.split(";", 1)[0].strip()
        if not line:
            continue
        keyword = line.split()[0].upper()
        if keyword == "EXPORTS":
            in_exports = True
            continue
        if keyword in {"LIBRARY", "NAME", "DESCRIPTION", "STACKSIZE", "SECTIONS", "HEAPSIZE", "VERSION"}:
            in_exports = False
            continue
        if in_exports:
            names.append(line.split()[0].split("=", 1)[0])
    if not names:
        raise PackageError("def-empty", f"{def_path} lists no EXPORTS")
    return names


def _load(path: Path, label: str) -> PeImage:
    if path.is_symlink() or not path.is_file():
        raise PackageError("not-a-file", f"{label} is not a regular file: {path}")
    return PeImage(path.read_bytes(), label)


def _directory_index(directory: Path) -> dict[str, Path]:
    return {entry.name.lower(): entry for entry in directory.iterdir()}


def check_staged(staged_dir: Path, def_path: Path) -> dict[str, object]:
    """Refuse (PackageError) unless ``staged_dir`` carries a loadable backend DLL; return a report."""
    if not staged_dir.is_dir():
        raise PackageError("staged-dir-missing", f"not a directory: {staged_dir}")
    index = _directory_index(staged_dir)
    dll_path = staged_dir / DLL_NAME
    if DLL_NAME not in {entry.name for entry in staged_dir.iterdir()}:
        raise PackageError("dll-missing", f"{DLL_NAME} is not in the staged release tree {staged_dir}")
    image = _load(dll_path, DLL_NAME)
    if not image.is_dll:
        raise PackageError("not-a-dll", f"{DLL_NAME} PE header is not marked as a DLL")
    required = read_def_exports(def_path)
    exported = set(image.exports())
    missing = [name for name in required if name not in exported]
    if missing:
        raise PackageError("exports-missing", f"{DLL_NAME} lacks {len(missing)} export(s) named in {def_path.name}: {', '.join(missing)}")
    system: set[str] = set()
    bundled: list[str] = []
    seen = {DLL_NAME}
    queue: list[tuple[str, PeImage]] = [(DLL_NAME, image)]
    while queue:
        owner, current = queue.pop(0)
        for name in current.imports():
            lowered = name.lower()
            if is_system_dll(lowered):
                system.add(lowered)
                continue
            if lowered in seen:
                continue
            target = index.get(lowered)
            if target is None:
                raise PackageError("import-unresolved", f"{name} (imported by {owner}) is neither a Windows system DLL nor staged in {staged_dir}")
            if len(seen) >= MAX_CLOSURE:
                raise PackageError("closure-too-large", f"more than {MAX_CLOSURE} bundled dependencies")
            seen.add(lowered)
            bundled.append(target.name)
            dependency = _load(target, target.name)
            queue.append((target.name, dependency))
    return {
        "dll": DLL_NAME,
        "sha256": hashlib.sha256(dll_path.read_bytes()).hexdigest(),
        "bytes": dll_path.stat().st_size,
        "exports": len(exported),
        "required_exports": len(required),
        "system_imports": sorted(system),
        "bundled": bundled,
    }


def stage(dll: Path, def_path: Path, out_dir: Path, runtime_dirs: list[Path]) -> dict[str, object]:
    """Copy the DLL and its non-system import closure into ``out_dir``, then check it."""
    source = _load(dll, str(dll))
    if not source.is_dll:
        raise PackageError("not-a-dll", f"{dll} PE header is not marked as a DLL")
    out_dir.mkdir(parents=True, exist_ok=True)
    if any(out_dir.iterdir()):
        raise PackageError("out-dir-not-empty", f"{out_dir} must be empty so the artifact holds only the backend closure")
    for runtime_dir in runtime_dirs:
        if not runtime_dir.is_dir():
            raise PackageError("runtime-dir-missing", f"not a directory: {runtime_dir}")
    shutil.copyfile(dll, out_dir / DLL_NAME)
    copied = {DLL_NAME}
    queue: list[tuple[str, PeImage]] = [(DLL_NAME, source)]
    while queue:
        owner, current = queue.pop(0)
        for name in current.imports():
            lowered = name.lower()
            if is_system_dll(lowered) or lowered in copied:
                continue
            found = next((candidate for runtime_dir in runtime_dirs for candidate in [_directory_index(runtime_dir).get(lowered)] if candidate is not None), None)
            if found is None:
                raise PackageError("import-unresolved", f"{name} (imported by {owner}) is not a system DLL and is in none of the runtime dirs {[str(d) for d in runtime_dirs]}")
            if len(copied) >= MAX_CLOSURE:
                raise PackageError("closure-too-large", f"more than {MAX_CLOSURE} bundled dependencies")
            dependency = _load(found, found.name)
            shutil.copyfile(found, out_dir / found.name)
            copied.add(lowered)
            queue.append((found.name, dependency))
    return check_staged(out_dir, def_path)


def _report_line(report: dict[str, object]) -> str:
    return (
        f"OK {report['dll']} sha256={report['sha256']} bytes={report['bytes']} "
        f"exports={report['exports']} required={report['required_exports']} "
        f"system_imports={','.join(report['system_imports']) or '-'} "  # type: ignore[arg-type]
        f"bundled={','.join(report['bundled']) or '-'}"  # type: ignore[arg-type]
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    stage_parser = commands.add_parser("stage", help="copy the DLL and its runtime closure into an empty directory, then check it")
    stage_parser.add_argument("--dll", required=True, type=Path)
    stage_parser.add_argument("--def", dest="def_path", required=True, type=Path)
    stage_parser.add_argument("--out-dir", required=True, type=Path)
    stage_parser.add_argument("--runtime-dir", action="append", default=[], type=Path)
    check_parser = commands.add_parser("check", help="refuse unless the staged release tree carries a loadable backend DLL")
    check_parser.add_argument("--staged-dir", required=True, type=Path)
    check_parser.add_argument("--def", dest="def_path", required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "stage":
            report = stage(args.dll, args.def_path, args.out_dir, list(args.runtime_dir))
        else:
            report = check_staged(args.staged_dir, args.def_path)
    except PackageError as exc:
        print(f"REFUSED {exc.tag} {exc.detail}")
        return 3
    except OSError as exc:
        print(f"REFUSED io-error {exc}")
        return 3
    print(_report_line(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
