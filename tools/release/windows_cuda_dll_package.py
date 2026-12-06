"""Stage and check the CUDA playback backend DLL in the Windows release artifact.

WINDOWS-RELEASE-CUDA-DLL-PACKAGING-1. MLVApp.exe loads ``igpu_recon_cuda.dll`` from its own
directory unless MLVAPP_GPU_PLAYBACK_RECON_DLL / MLVAPP_GPU_RECON_DLL / MLVAPP_GPU_EXPORT_DLL
names another file (src/mlv/llrawproc/llrawproc.c, the DLL path resolver and the LoadLibraryA
call). A release tree without that file can only ever run the Playback backend setting's Auto on
the CPU for a user who sets no variable, so the Windows release workflow refuses to upload one.

Two commands, both pure Python (no pefile, no dumpbin), so the same code runs in the unit
tests on any OS and on the hosted Windows runner:

``stage``  resolves the freshly built DLL's whole PE import closure (normal and delay-load
           imports) against the given ``--runtime-dir`` directories (the MSVC CRT
           redistributables) first, and only then copies the DLL under its load name plus every
           resolved dependency into an empty output directory. A dependency found nowhere, or any
           later failure, leaves the output directory empty again.
``check``  refuses unless the staged directory holds ``igpu_recon_cuda.dll`` as an x86-64 PE32+
           DLL whose export table resolves every name in ``igpu_recon_cuda.def`` to a file-backed
           entry point it implements, inside a section marked executable (a forwarder, zero-fill
           data or a non-executable section is refused), and whose whole import closure is
           an exactly named Windows system DLL or API set, or a DLL staged beside it that exports
           every symbol imported from it by name (code, zero-fill data, or a forwarder whose
           target is resolved the same way). Only the imported names of a dependency are judged.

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
IMAGE_SCN_CNT_CODE = 0x00000020
IMAGE_SCN_MEM_EXECUTE = 0x20000000
PE32_PLUS_MAGIC = 0x20B
EXPORT_DIRECTORY = 0
IMPORT_DIRECTORY = 1
DELAY_IMPORT_DIRECTORY = 13
ORDINAL_FLAG64 = 1 << 63

# Module-definition statements that end an EXPORTS section; matched case-sensitively.
DEF_STATEMENTS = frozenset({"LIBRARY", "NAME", "DESCRIPTION", "STACKSIZE", "SECTIONS", "HEAPSIZE", "VERSION"})

MAX_SECTIONS = 96
MAX_DESCRIPTORS = 4096
MAX_EXPORT_NAMES = 65536
MAX_THUNKS = 65536
MAX_NAME_BYTES = 512
MAX_CLOSURE = 256
MAX_FORWARD_DEPTH = 16

# DLLs a Windows 10/11 x64 machine always has in System32, plus the NVIDIA driver's nvcuda.dll.
# nvcuda.dll ships with the display driver, never with an application: a machine without an
# NVIDIA driver fails LoadLibrary of the backend and the app keeps the CPU path, which is the
# designed fallback. Everything NOT listed here (vcruntime140.dll, msvcp140.dll, cudart64_*.dll,
# ...) must be staged beside the DLL.
SYSTEM_DLLS = frozenset(
    name.lower()
    for name in (
        "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
        "shell32.dll", "shlwapi.dll", "ole32.dll", "oleaut32.dll", "combase.dll", "ws2_32.dll",
        "winmm.dll", "version.dll", "setupapi.dll", "bcrypt.dll", "crypt32.dll", "psapi.dll",
        "dbghelp.dll", "comdlg32.dll", "opengl32.dll", "glu32.dll", "dxgi.dll", "d3d11.dll",
        "d3d12.dll", "ucrtbase.dll", "msvcrt.dll", "rpcrt4.dll", "secur32.dll", "cfgmgr32.dll",
        "imm32.dll", "uxtheme.dll", "dwmapi.dll", "winspool.drv", "iphlpapi.dll", "userenv.dll",
        "nvcuda.dll",
    )
)
# API sets are matched by EXACT name, never by prefix (key3 B2 on a25a9d19: a made-up
# api-ms-win-core-mlv-missing-l1-1-0.dll passed as "system"). These are the 15 Universal CRT
# contracts every Windows 10/11 x64 release carries (what msvcp140/vcruntime140 and a /MD build
# import), plus core contracts present since Windows 10 1507. Any other api-ms-/ext-ms- name is
# not assumed present and must be staged, which in practice means the build is refused.
SYSTEM_API_SETS = frozenset(
    [f"api-ms-win-crt-{family}-l1-1-0.dll" for family in (
        "conio", "convert", "environment", "filesystem", "heap", "locale", "math", "multibyte",
        "private", "process", "runtime", "stdio", "string", "time", "utility",
    )]
    + [f"api-ms-win-core-{contract}.dll" for contract in (
        "console-l1-1-0", "datetime-l1-1-0", "debug-l1-1-0", "errorhandling-l1-1-0", "fibers-l1-1-0",
        "file-l1-1-0", "file-l1-2-0", "file-l2-1-0", "handle-l1-1-0", "heap-l1-1-0", "interlocked-l1-1-0",
        "libraryloader-l1-1-0", "libraryloader-l1-2-0", "localization-l1-2-0", "memory-l1-1-0",
        "namedpipe-l1-1-0", "processenvironment-l1-1-0", "processthreads-l1-1-0", "processthreads-l1-1-1",
        "profile-l1-1-0", "rtlsupport-l1-1-0", "string-l1-1-0", "synch-l1-1-0", "synch-l1-2-0",
        "sysinfo-l1-1-0", "sysinfo-l1-2-0", "timezone-l1-1-0", "util-l1-1-0",
    )]
)


class PackageError(Exception):
    """A refusal: ``tag`` is a stable machine-readable reason, ``detail`` says what was seen."""

    def __init__(self, tag: str, detail: str) -> None:
        super().__init__(f"{tag} {detail}")
        self.tag = tag
        self.detail = detail


def is_system_dll(name: str) -> bool:
    lowered = name.lower()
    return lowered in SYSTEM_DLLS or lowered in SYSTEM_API_SETS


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
    """The few PE32+ facts the package check needs, parsed with bounds checks on every read.

    ``data`` is the one snapshot every later fact (exports, imports, digest, size) is taken from.
    """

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
        # (VirtualAddress, span, PointerToRawData, SizeOfRawData, Characteristics)
        self.sections: list[tuple[int, int, int, int, int]] = []
        table = optional + optional_size
        for index in range(section_count):
            header = table + index * 40
            virtual_size = _u32(data, header + 8, "section VirtualSize")
            virtual_address = _u32(data, header + 12, "section VirtualAddress")
            raw_size = _u32(data, header + 16, "section SizeOfRawData")
            raw_pointer = _u32(data, header + 20, "section PointerToRawData")
            section_flags = _u32(data, header + 36, "section Characteristics")
            self.sections.append((virtual_address, max(virtual_size, raw_size), raw_pointer, raw_size, section_flags))

    @property
    def is_dll(self) -> bool:
        return bool(self.characteristics & IMAGE_FILE_DLL)

    @property
    def sha256(self) -> str:
        return hashlib.sha256(self.data).hexdigest()

    def directory(self, index: int) -> tuple[int, int]:
        return self.directories[index] if index < len(self.directories) else (0, 0)

    def offset(self, rva: int, what: str) -> int:
        for virtual_address, span, raw_pointer, raw_size, _ in self.sections:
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

    def export_entries(self) -> dict[str, int]:
        """Exported name -> address-table RVA, read through the name and ordinal tables.

        Only the TABLES are validated here. What an entry RVA points at is judged per name, by
        ``export_kind``, for the names a caller needs: a real CRT DLL exports data objects whose
        RVA lies in the zero-fill tail of .data (fable B1 on a25a9d19: msvcp140.dll's
        ?_Clocptr@_Locimp@locale@std@@0PEAV123@EA at RVA 0x851a0, SizeOfRawData ends at 0x84c00),
        and that is not a malformed dependency.
        """
        rva, size = self.directory(EXPORT_DIRECTORY)
        if rva == 0 or size == 0:
            return {}
        base = self.offset(rva, "export directory")
        function_count = _u32(self.data, base + 20, "export NumberOfFunctions")
        name_count = _u32(self.data, base + 24, "export NumberOfNames")
        functions_rva = _u32(self.data, base + 28, "export AddressOfFunctions")
        names_rva = _u32(self.data, base + 32, "export AddressOfNames")
        ordinals_rva = _u32(self.data, base + 36, "export AddressOfNameOrdinals")
        if name_count > MAX_EXPORT_NAMES or function_count > MAX_EXPORT_NAMES:
            raise PackageError("malformed-pe", f"{self.label} declares {name_count} export names and {function_count} functions")
        entries: dict[str, int] = {}
        if not name_count:
            return entries
        name_table = self.offset(names_rva, "export name table")
        ordinal_table = self.offset(ordinals_rva, "export ordinal table")
        function_table = self.offset(functions_rva, "export address table")
        for index in range(name_count):
            name = self.ascii_at(_u32(self.data, name_table + index * 4, "export name RVA"), "export name")
            ordinal = _u16(self.data, ordinal_table + index * 2, "export name ordinal")
            if ordinal >= function_count:
                raise PackageError("malformed-pe", f"{self.label} export {name} has ordinal index {ordinal} past NumberOfFunctions {function_count}")
            entries.setdefault(name, _u32(self.data, function_table + ordinal * 4, "export address"))
        return entries

    def export_kind(self, name: str, entry: int) -> tuple[str, str]:
        """("code", "") for an entry point backed by file bytes in a section marked executable
        (IMAGE_SCN_MEM_EXECUTE or IMAGE_SCN_CNT_CODE), ("data", "") for one in a section's zero-fill
        tail or in a section that is not executable (key3 G2 on 976f7a36: .rdata/.data bytes were
        called code), ("forwarder", "<DLL>.<symbol>") for an RVA inside the export directory.

        Raises malformed-pe for a zero RVA or one outside every section.
        """
        if entry == 0:
            raise PackageError("malformed-pe", f"{self.label} export {name} has no entry point")
        directory_rva, directory_size = self.directory(EXPORT_DIRECTORY)
        if directory_rva <= entry < directory_rva + directory_size:
            target = self.ascii_at(entry, f"export {name} forwarder")
            dll, dot, symbol = target.rpartition(".")
            if not dot or not dll or not symbol:
                raise PackageError("malformed-pe", f"{self.label} export {name} forwarder {target!r} is not <DLL>.<symbol>")
            return "forwarder", target
        for virtual_address, span, _, raw_size, section_flags in self.sections:
            if virtual_address <= entry < virtual_address + span:
                if entry - virtual_address >= raw_size:
                    return "data", ""
                self.offset(entry, f"export {name} entry point")  # file-backed and inside the file
                if not section_flags & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE):
                    return "data", ""
                return "code", ""
        raise PackageError("malformed-pe", f"{self.label} export {name} entry point RVA 0x{entry:x} is in no section")

    def _thunk_symbols(self, thunk_rva: int, what: str) -> list[str]:
        """By-name symbols of one import thunk array (an ordinal import is recorded as #<n>)."""
        if thunk_rva == 0:
            return []
        base = self.offset(thunk_rva, what)
        symbols: list[str] = []
        for index in range(MAX_THUNKS + 1):
            if index == MAX_THUNKS:
                raise PackageError("malformed-pe", f"{self.label} {what} has no terminator within {MAX_THUNKS} entries")
            value = _u64(self.data, base + index * 8, what)
            if value == 0:
                break
            if value & ORDINAL_FLAG64:
                symbols.append(f"#{value & 0xFFFF}")
                continue
            if value > 0xFFFFFFFF:
                raise PackageError("malformed-pe", f"{self.label} {what} entry 0x{value:x} is neither an ordinal nor an RVA")
            symbols.append(self.ascii_at(int(value) + 2, "imported symbol name"))
        return symbols

    def imports(self) -> list[tuple[str, list[str]]]:
        """(DLL name, imported symbols) for every normal and delay-load import descriptor."""
        result: list[tuple[str, list[str]]] = []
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
                name = self.ascii_at(fields[3], "import DLL name")
                result.append((name, self._thunk_symbols(fields[0] or fields[4], f"import thunks of {name}")))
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
                name_ref, names_ref = fields[1], fields[4]
                if not fields[0] & 1:
                    # Version-1 descriptors hold virtual addresses, not RVAs.
                    name_ref -= self.image_base
                    names_ref = names_ref - self.image_base if names_ref else 0
                    if name_ref < 0 or names_ref < 0:
                        raise PackageError("malformed-pe", f"{self.label} delay import VA is below ImageBase")
                name = self.ascii_at(name_ref, "delay import DLL name")
                result.append((name, self._thunk_symbols(names_ref, f"delay import names of {name}")))
        return result


def read_def_exports(def_path: Path) -> list[str]:
    """The EXPORTS names of a module-definition file, in order (comments and ordinals ignored).

    The first export may share the EXPORTS line (``EXPORTS igpu_recon_create``); key3 B3 on
    a25a9d19 found that name silently dropped, which shrank the required-export list.

    Module-definition statements and identifiers are case sensitive, so a statement keyword is
    matched exactly (upper case) and never case-folded: ``version`` is an export name, and
    ``VERSION`` ends the section (fable B1 on 976f7a36: a case-folded match dropped the name and
    every later one).
    """
    names: list[str] = []
    in_exports = False
    for raw_line in def_path.read_text(encoding="utf-8-sig").splitlines():
        line = raw_line.split(";", 1)[0].strip()
        if not line:
            continue
        keyword, *rest = line.split(None, 1)
        if keyword == "EXPORTS":
            in_exports = True
            if not rest:
                continue
            line = rest[0].strip()
            keyword = ""
        if keyword in DEF_STATEMENTS:
            in_exports = False
            continue
        if in_exports:
            names.append(line.split()[0].split("=", 1)[0])
    if not names:
        raise PackageError("def-empty", f"{def_path} lists no EXPORTS")
    return names


def _load(path: Path, label: str) -> PeImage:
    """Read ``path`` ONCE; every later fact about it comes from the returned snapshot."""
    if path.is_symlink() or not path.is_file():
        raise PackageError("not-a-file", f"{label} is not a regular file: {path}")
    return PeImage(path.read_bytes(), label)


def _load_dependency(path: Path, owner: str) -> PeImage:
    """A staged dependency must be a DLL (its symbols are checked per importer, by name)."""
    image = _load(path, path.name)
    if not image.is_dll:
        raise PackageError("not-a-dll", f"{path.name} (imported by {owner}) PE header is not marked as a DLL")
    return image


def _imported_symbol_forwards(image: PeImage, entries: dict[str, int], owner: str, symbols: list[str]) -> list[tuple[str, str, str]]:
    """Verify ONLY the by-name symbols ``owner`` imports from ``image`` (fable B1 on a25a9d19).

    Each must be exported with an entry point inside the image (code, or data: a zero-fill tail
    or a non-executable section) or be a forwarder. Returns (target DLL, target symbol, forwarded name) for each
    forwarder, so the caller resolves the target through the closure instead of counting the
    forwarder string as an entry point (key3 B1 class sweep: ``_load_dependency``).
    """
    wanted = [symbol for symbol in symbols if not symbol.startswith("#")]
    missing = [symbol for symbol in wanted if symbol not in entries]
    if missing:
        raise PackageError("import-symbol-missing", f"{image.label} does not export {', '.join(missing[:8])} imported by {owner}")
    forwards: list[tuple[str, str, str]] = []
    for symbol in wanted:
        kind, target = image.export_kind(symbol, entries[symbol])
        if kind == "forwarder":
            dll, _, target_symbol = target.rpartition(".")
            if not dll.lower().endswith(".dll"):
                dll += ".dll"
            forwards.append((dll, target_symbol, symbol))
    return forwards


def _directory_index(directory: Path) -> dict[str, Path]:
    return {entry.name.lower(): entry for entry in directory.iterdir()}


def _resolve_closure(root: PeImage, root_name: str, locate) -> tuple[list[tuple[Path, PeImage]], set[str]]:
    """Walk the import closure of ``root``; ``locate(lower_name)`` returns a Path or None.

    Every dependency is read ONCE and every imported (DLL, symbol) pair is verified once. A
    forwarder's target joins the closure exactly like an import, and a forwarder chain longer
    than MAX_FORWARD_DEPTH (a loop the loader could never resolve) is refused.
    """
    system: set[str] = set()
    found: list[tuple[Path, PeImage]] = []
    loaded: dict[str, PeImage] = {root_name.lower(): root}
    entries: dict[str, dict[str, int]] = {}
    verified: set[tuple[str, str]] = set()
    edges: list[tuple[str, str, list[str], int]] = [(root_name, name, symbols, 0) for name, symbols in root.imports()]
    while edges:
        owner, name, symbols, depth = edges.pop(0)
        if depth > MAX_FORWARD_DEPTH:
            raise PackageError("forwarder-loop", f"{name}!{','.join(symbols)} (via {owner}) is more than {MAX_FORWARD_DEPTH} forwarders deep")
        lowered = name.lower()
        if is_system_dll(lowered):
            system.add(lowered)
            continue
        if lowered not in loaded:
            target = locate(lowered)
            if target is None:
                raise PackageError("import-unresolved", f"{name} (imported by {owner}) is neither a Windows system DLL nor available to stage")
            if len(found) >= MAX_CLOSURE:
                raise PackageError("closure-too-large", f"more than {MAX_CLOSURE} bundled dependencies")
            dependency = _load_dependency(target, owner)
            loaded[lowered] = dependency
            found.append((target, dependency))
            edges.extend((target.name, child, child_symbols, 0) for child, child_symbols in dependency.imports())
        image = loaded[lowered]
        # A forwarded symbol (depth > 0) is always followed, so a loop reaches the depth cap.
        todo = [symbol for symbol in symbols if depth or (lowered, symbol) not in verified]
        verified.update((lowered, symbol) for symbol in todo)
        if not any(not symbol.startswith("#") for symbol in todo):
            continue
        if lowered not in entries:
            entries[lowered] = image.export_entries()
        for dll, target_symbol, via in _imported_symbol_forwards(image, entries[lowered], owner, todo):
            edges.append((f"{image.label} (forwarding {via})", dll, [target_symbol], depth + 1))
    return found, system


def check_staged(staged_dir: Path, def_path: Path) -> dict[str, object]:
    """Refuse (PackageError) unless ``staged_dir`` carries a loadable backend DLL; return a report."""
    if not staged_dir.is_dir():
        raise PackageError("staged-dir-missing", f"not a directory: {staged_dir}")
    index = _directory_index(staged_dir)
    if DLL_NAME not in {entry.name for entry in staged_dir.iterdir()}:
        raise PackageError("dll-missing", f"{DLL_NAME} is not in the staged release tree {staged_dir}")
    image = _load(staged_dir / DLL_NAME, DLL_NAME)
    if not image.is_dll:
        raise PackageError("not-a-dll", f"{DLL_NAME} PE header is not marked as a DLL")
    required = read_def_exports(def_path)
    exported = image.export_entries()
    missing = [name for name in required if name not in exported]
    if missing:
        raise PackageError("exports-missing", f"{DLL_NAME} lacks {len(missing)} export(s) named in {def_path.name}: {', '.join(missing)}")
    for name in required:
        kind, target = image.export_kind(name, exported[name])
        if kind == "forwarder":
            # key3 B1 on a25a9d19: a forwarder string is not an entry point of this DLL.
            raise PackageError("export-forwarded", f"{DLL_NAME} export {name} (named in {def_path.name}) forwards to {target} instead of being implemented")
        if kind == "data":
            raise PackageError("export-not-code", f"{DLL_NAME} export {name} (named in {def_path.name}) points at data (zero-fill, or a section without IMAGE_SCN_MEM_EXECUTE), not code")
    found, system = _resolve_closure(image, DLL_NAME, index.get)
    return {
        "dll": DLL_NAME,
        "sha256": image.sha256,
        "bytes": len(image.data),
        "exports": len(exported),
        "required_exports": len(required),
        "system_imports": sorted(system),
        "bundled": [path.name for path, _ in found],
    }


def stage(dll: Path, def_path: Path, out_dir: Path, runtime_dirs: list[Path]) -> dict[str, object]:
    """Resolve the DLL's non-system import closure, then copy it all into an empty ``out_dir``.

    Nothing is written until the whole closure resolves, and any failure after the first copy
    attempts to remove EVERY file this call wrote, so a corrected retry starts from the same empty
    directory. The original failure is re-raised unchanged; a file that could not be removed is
    listed on it as ``cleanup_residue`` (key3 B5 on a25a9d19: the first unlink error used to stop
    the loop and replace the refusal tag with io-error).
    """
    source = _load(dll, str(dll))
    if not source.is_dll:
        raise PackageError("not-a-dll", f"{dll} PE header is not marked as a DLL")
    for runtime_dir in runtime_dirs:
        if not runtime_dir.is_dir():
            raise PackageError("runtime-dir-missing", f"not a directory: {runtime_dir}")
    indexes = [_directory_index(runtime_dir) for runtime_dir in runtime_dirs]

    def locate(lowered: str) -> Path | None:
        return next((index[lowered] for index in indexes if lowered in index), None)

    found, _ = _resolve_closure(source, DLL_NAME, locate)
    out_dir.mkdir(parents=True, exist_ok=True)
    if any(out_dir.iterdir()):
        raise PackageError("out-dir-not-empty", f"{out_dir} must be empty so the artifact holds only the backend closure")
    written: list[Path] = []
    try:
        for name, data in [(DLL_NAME, source.data)] + [(path.name, image.data) for path, image in found]:
            target = out_dir / name
            # Write the bytes that were parsed, never a second read of a path that may have changed.
            with open(target, "xb") as handle:
                written.append(target)
                handle.write(data)
        return check_staged(out_dir, def_path)
    except BaseException as failure:
        residue: list[str] = []
        for target in written:
            try:
                target.unlink(missing_ok=True)
            except OSError as cleanup_error:
                residue.append(f"{target} ({cleanup_error.__class__.__name__}: {cleanup_error})")
        if residue:
            failure.cleanup_residue = residue  # type: ignore[attr-defined]
        raise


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
    except (PackageError, OSError, UnicodeDecodeError) as exc:
        if isinstance(exc, PackageError):
            print(f"REFUSED {exc.tag} {exc.detail}")
        else:
            print(f"REFUSED io-error {exc}")
        for residue in getattr(exc, "cleanup_residue", []):
            print(f"CLEANUP-FAILED {residue}")
        return 3
    print(_report_line(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
