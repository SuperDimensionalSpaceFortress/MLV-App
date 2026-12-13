"""WINDOWS-RELEASE-CUDA-DLL-PACKAGING-1: the Windows release tree must carry igpu_recon_cuda.dll.

tools/release/windows_cuda_dll_package.py is what the Windows release workflow runs on the staged
MLVApp tree before upload. These tests feed it synthetic PE32+ images built here (no binary is
committed), so they run on any OS:

* RED: a staged tree without the DLL is refused (``dll-missing``), as is a text marker file, a DLL
  missing an export the .def names or whose export table resolves no entry point, and a DLL whose
  import closure is not staged, is not a DLL, or lacks an imported symbol.
* GREEN: a staged tree with a well-formed x86-64 DLL exporting every .def name and importing only
  system DLLs (or DLLs staged beside it that export what is imported) passes.
* The parser never crashes: every truncation and seeded byte flips of a good image either pass
  or raise the typed refusal, nothing else.
* The workflow wiring is pinned: Windows.yml builds the DLL from the repo's own script with the
  NVIDIA-sourced, sha256-pinned CUDA archives on a VS 2022 image and runs ``check`` before the
  artifact upload.
"""

from __future__ import annotations

import hashlib
import io
import json
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

from tools.release import windows_cuda_dll_package as pkg

ROOT = Path(__file__).resolve().parents[2]
DEF_PATH = ROOT / "tools" / "gpu" / "backend" / "igpu_recon_cuda.def"
AMAZE_DEF_PATH = ROOT / "tools" / "gpu" / "backend" / "igpu_amaze_debayer_cuda.def"
GPU_DEBAYER_CPP = ROOT / "platform" / "qt" / "GpuDebayer.cpp"
WINDOWS_WORKFLOW = ROOT / ".github" / "workflows" / "Windows.yml"

SECTION_RVA = 0x1000
SECTION_RAW = 0x200

Import = "str | tuple[str, list[str]]"


def make_pe(
    exports: list[str] = (),  # type: ignore[assignment]
    imports: list = ("KERNEL32.dll",),  # type: ignore[assignment]
    delay_imports: list = (),  # type: ignore[assignment]
    *,
    machine: int = 0x8664,
    magic: int = 0x20B,
    dll: bool = True,
    delay_va_form: bool = False,
    export_tables: bool = True,
    image_base: int = 0x180000000,
    data_exports: list[str] = (),  # type: ignore[assignment]
    forwarders: dict[str, str] | None = None,
    section_flags: int = 0x60000020,
    name_order: str = "sorted",
    size_of_image: "int | None" = None,
) -> bytes:
    """A minimal PE32+ image: one section holding code, the export and the import directories.

    An import is a DLL name or a (DLL name, [symbol, ...]) pair; symbols become hint/name thunks.
    ``data_exports`` point into a zero-fill tail of the section (VirtualSize > SizeOfRawData),
    the layout of msvcp140.dll's data exports; ``forwarders`` maps a name to a ``DLL.symbol``
    string stored inside the export directory, the PE forwarder form. ``section_flags`` is the
    one section's Characteristics (default: CNT_CODE | MEM_EXECUTE | MEM_READ). The name table is
    written in byte order, as the PE format requires (``name_order`` "given" keeps the caller's
    order and "reversed" inverts the sorted one, with the ordinal table following each name);
    ``size_of_image`` overrides the honest SizeOfImage. An import symbol "#<n>" is an ordinal
    import; ``("by-name", "#2")`` is a hint/name entry whose literal name starts with a hash.
    """
    forwarders = dict(forwarders or {})
    body = bytearray()

    def put(blob: bytes, align: int = 4) -> int:
        while len(body) % align:
            body.append(0)
        at = len(body)
        body.extend(blob)
        return SECTION_RVA + at

    def string(text: str) -> int:
        return put(text.encode("ascii") + b"\0", 1)

    def thunks(symbols: list, va: bool = False) -> int:
        if not symbols:
            return 0
        rvas = []
        for symbol in symbols:
            if isinstance(symbol, tuple):
                rvas.append(put(struct.pack("<H", 0) + symbol[1].encode("ascii") + b"\0", 2))
            elif symbol.startswith("#"):
                rvas.append((1 << 63) | int(symbol[1:]))
            else:
                rvas.append(put(struct.pack("<H", 0) + symbol.encode("ascii") + b"\0", 2))
        table = put(b"".join(struct.pack("<Q", rva) for rva in rvas) + b"\0" * 8, 8)
        return image_base + table if va else table

    def split(entry) -> tuple[str, list[str]]:
        return (entry, []) if isinstance(entry, str) else (entry[0], list(entry[1]))

    code = put(b"\xc3" * 16)
    export_rva = export_size = 0
    functions = 0
    all_names = list(exports) + list(data_exports) + list(forwarders)
    forwarder_rvas: list[int] = []
    if all_names:
        name_rvas = [string(name) for name in all_names]
        order = list(range(len(all_names)))
        if name_order != "given":
            order.sort(key=lambda index: all_names[index].encode("ascii"), reverse=name_order == "reversed")
        names_table = put(b"".join(struct.pack("<I", name_rvas[index]) for index in order))
        if export_tables:
            functions = put(b"\0" * 4 * len(all_names))  # filled in once the tail is known
            ordinals = put(b"".join(struct.pack("<H", index) for index in order), 2)
        else:
            ordinals = 0
        export_rva = put(struct.pack("<IIHHIIIIIII", 0, 0, 0, 0, string("igpu_recon_cuda.dll"), 1, len(all_names), len(all_names), functions, names_table, ordinals))
        forwarder_rvas = [string(target) for target in forwarders.values()]
        export_size = SECTION_RVA + len(body) - export_rva
    import_rva = import_size = 0
    if imports:
        rows = []
        for entry in imports:
            name, symbols = split(entry)
            table = thunks(symbols)
            rows.append(struct.pack("<IIIII", table, 0, 0, string(name), table))
        descriptors = b"".join(rows) + b"\0" * 20
        import_rva = put(descriptors)
        import_size = len(descriptors)
    delay_rva = delay_size = 0
    if delay_imports:
        rows = []
        for entry in delay_imports:
            name, symbols = split(entry)
            name_rva = string(name)
            table = thunks(symbols, va=delay_va_form)
            if delay_va_form:
                rows.append(struct.pack("<IIIIIIII", 0, image_base + name_rva, 0, 0, table, 0, 0, 0))
            else:
                rows.append(struct.pack("<IIIIIIII", 1, name_rva, 0, 0, table, 0, 0, 0))
        descriptors = b"".join(rows) + b"\0" * 32
        delay_rva = put(descriptors)
        delay_size = len(descriptors)
    while len(body) % 0x200:
        body.append(0)
    raw_size = len(body)
    virtual_size = raw_size + (0x100 + 16 * len(data_exports) if data_exports else 0)
    if functions:
        entries = [code] * len(exports) + [SECTION_RVA + raw_size + 16 * index for index in range(len(data_exports))] + forwarder_rvas
        at = functions - SECTION_RVA
        body[at : at + 4 * len(entries)] = b"".join(struct.pack("<I", entry) for entry in entries)

    directories = [(0, 0)] * 16
    directories[0] = (export_rva, export_size)
    directories[1] = (import_rva, import_size)
    directories[13] = (delay_rva, delay_size)
    optional = bytearray(240)
    struct.pack_into("<H", optional, 0, magic)
    struct.pack_into("<Q", optional, 24, image_base)
    struct.pack_into("<II", optional, 32, 0x1000, 0x200)
    honest_image_size = (SECTION_RVA + max(virtual_size, raw_size) + 0xFFF) & ~0xFFF
    struct.pack_into("<I", optional, 56, honest_image_size if size_of_image is None else size_of_image)
    struct.pack_into("<I", optional, 60, SECTION_RAW)
    struct.pack_into("<I", optional, 108, 16)
    for index, (rva, size) in enumerate(directories):
        struct.pack_into("<II", optional, 112 + index * 8, rva, size)
    characteristics = 0x0022 | (0x2000 if dll else 0)
    coff = struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, len(optional), characteristics)
    section = struct.pack("<8sIIIIIIHHI", b".rdata", virtual_size, SECTION_RVA, raw_size, SECTION_RAW, 0, 0, 0, 0, section_flags)
    dos = bytearray(64)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 64)
    headers = bytes(dos) + b"PE\0\0" + coff + bytes(optional) + section
    return headers + b"\0" * (SECTION_RAW - len(headers)) + bytes(body)


def def_exports() -> list[str]:
    return pkg.read_def_exports(DEF_PATH)


class _Tmp(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.staged = self.tmp / "MLVApp"
        self.staged.mkdir()
        (self.staged / "MLVApp.exe").write_bytes(make_pe(imports=["KERNEL32.dll"], dll=False))

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def refused(self, tag: str) -> pkg.PackageError:
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.check_staged(self.staged, DEF_PATH)
        self.assertEqual(caught.exception.tag, tag, str(caught.exception))
        return caught.exception

    def put_backend(self, imports: list = ("KERNEL32.dll",), **kwargs) -> bytes:  # type: ignore[assignment]
        data = make_pe(def_exports(), imports, **kwargs)
        (self.staged / "igpu_recon_cuda.dll").write_bytes(data)
        return data


class CheckStagedTests(_Tmp):
    def test_def_file_is_the_export_contract(self) -> None:
        names = def_exports()
        self.assertIn("igpu_recon_create", names)
        self.assertIn("igpu_recon_cuda_error_pending_word", names)
        self.assertNotIn("igpu_recon_cuda", names)  # the LIBRARY line is not an export

    def test_adversary_a9_a_utf8_def_comment_is_read(self) -> None:
        copy = self.tmp / "utf8.def"
        copy.write_text("; café\n" + DEF_PATH.read_text(encoding="ascii"), encoding="utf-8")
        self.assertEqual(pkg.read_def_exports(copy), def_exports())

    def test_red_a_staged_tree_without_the_dll_is_refused(self) -> None:
        self.refused("dll-missing")

    def test_red_a_text_marker_named_like_the_dll_is_refused(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_text("marker\n", encoding="ascii")
        self.refused("not-pe")

    def test_red_a_directory_named_like_the_dll_is_refused(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").mkdir()
        self.refused("not-a-file")

    def test_green_a_well_formed_dll_with_every_def_export_passes(self) -> None:
        data = self.put_backend(["KERNEL32.dll", "api-ms-win-crt-runtime-l1-1-0.dll"])
        report = pkg.check_staged(self.staged, DEF_PATH)
        self.assertEqual(report["required_exports"], len(def_exports()))
        self.assertEqual(report["bundled"], [])
        self.assertIn("kernel32.dll", report["system_imports"])
        self.assertEqual(report["sha256"], hashlib.sha256(data).hexdigest())

    def test_red_a_missing_export_is_refused_and_named(self) -> None:
        names = [name for name in def_exports() if name != "igpu_recon_run"]
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(names))
        self.assertIn("igpu_recon_run", self.refused("exports-missing").detail)

    def test_adversary_a3_export_names_without_address_or_ordinal_tables_are_refused(self) -> None:
        self.put_backend(export_tables=False)
        self.assertIn("RVA 0x0", self.refused("malformed-pe").detail)

    def test_red_an_x86_or_pe32_or_non_dll_image_is_refused(self) -> None:
        for kwargs, tag in (({"machine": 0x14C}, "wrong-machine"), ({"magic": 0x10B}, "wrong-machine"), ({"dll": False}, "not-a-dll")):
            with self.subTest(kwargs=kwargs):
                self.put_backend(**kwargs)
                self.refused(tag)

    def test_red_an_unstaged_runtime_import_is_refused_green_once_staged(self) -> None:
        self.put_backend(["KERNEL32.dll", ("VCRUNTIME140.dll", ["memcpy"])])
        self.assertIn("VCRUNTIME140.dll", self.refused("import-unresolved").detail)
        (self.staged / "vcruntime140.dll").write_bytes(make_pe(["memcpy"], ["KERNEL32.dll"]))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["vcruntime140.dll"])

    def test_adversary_a4_a_staged_dependency_must_be_a_dll_exporting_the_imported_symbols(self) -> None:
        self.put_backend([("MSVCP140.dll", ["?_Xlength_error@std@@YAXPEBD@Z"])])
        (self.staged / "msvcp140.dll").write_bytes(make_pe([], ["KERNEL32.dll"], dll=False))
        self.refused("not-a-dll")
        (self.staged / "msvcp140.dll").write_bytes(make_pe(["other"], ["KERNEL32.dll"]))
        self.assertIn("?_Xlength_error@std@@YAXPEBD@Z", self.refused("import-symbol-missing").detail)
        (self.staged / "msvcp140.dll").write_bytes(make_pe(["?_Xlength_error@std@@YAXPEBD@Z"], ["KERNEL32.dll"]))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["msvcp140.dll"])

    def test_red_a_transitive_import_must_be_staged_too(self) -> None:
        self.put_backend([("MSVCP140.dll", ["f"])])
        (self.staged / "MSVCP140.dll").write_bytes(make_pe(["f"], [("VCRUNTIME140.dll", ["g"])]))
        self.assertIn("imported by MSVCP140.dll", self.refused("import-unresolved").detail)
        (self.staged / "VCRUNTIME140.dll").write_bytes(make_pe(["g"], ["KERNEL32.dll"]))
        self.assertEqual(sorted(pkg.check_staged(self.staged, DEF_PATH)["bundled"]), ["MSVCP140.dll", "VCRUNTIME140.dll"])

    def test_red_a_dynamic_cudart_import_must_be_staged(self) -> None:
        self.put_backend(["cudart64_12.dll"])
        self.refused("import-unresolved")

    def test_red_delay_imports_count_in_both_descriptor_forms(self) -> None:
        for va_form in (False, True):
            with self.subTest(va_form=va_form):
                self.put_backend(["KERNEL32.dll"], delay_imports=[("cudart64_12.dll", ["cudaMalloc"])], delay_va_form=va_form, image_base=0x10000000)
                self.assertIn("cudart64_12.dll", self.refused("import-unresolved").detail)
                (self.staged / "cudart64_12.dll").write_bytes(make_pe(["other"], ["KERNEL32.dll"]))
                self.assertIn("cudaMalloc", self.refused("import-symbol-missing").detail)
                (self.staged / "cudart64_12.dll").unlink()

    def test_adversary_a5_only_crt_and_core_api_sets_and_real_system_dlls_bypass_staging(self) -> None:
        self.put_backend(["api-ms-win-mlv-missing-l1-1-0.dll"])
        self.refused("import-unresolved")
        self.put_backend(["ext-ms-win-mlv-missing-l1-1-0.dll"])
        self.refused("import-unresolved")
        self.put_backend(["combase.dll", "api-ms-win-core-synch-l1-2-0.dll", "nvcuda.dll", "OPENGL32.dll"])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])

    def test_adversary_a8_the_report_describes_the_bytes_that_were_parsed(self) -> None:
        data = self.put_backend()
        original = pkg._load

        def load_then_replace(path: Path, label: str) -> pkg.PeImage:
            image = original(path, label)
            if label == pkg.DLL_NAME:
                path.write_bytes(b"marker\n")
            return image

        with mock.patch.object(pkg, "_load", load_then_replace):
            report = pkg.check_staged(self.staged, DEF_PATH)
        self.assertEqual(report["sha256"], hashlib.sha256(data).hexdigest())
        self.assertEqual(report["bytes"], len(data))

    def test_adversary_a13_the_closure_cap_admits_exactly_max_closure_dependencies(self) -> None:
        def build(count: int) -> None:
            for old in self.staged.glob("f*.dll"):
                old.unlink()
            names = [f"f{index:03d}.dll" for index in range(count)]
            self.put_backend(names)
            for name in names:
                (self.staged / name).write_bytes(make_pe(["x"], ["KERNEL32.dll"]))

        build(pkg.MAX_CLOSURE)
        self.assertEqual(len(pkg.check_staged(self.staged, DEF_PATH)["bundled"]), pkg.MAX_CLOSURE)
        build(pkg.MAX_CLOSURE + 1)
        self.refused("closure-too-large")


MSVCP_DATA_EXPORT = "?_Clocptr@_Locimp@locale@std@@0PEAV123@EA"
SYSTEM32 = Path(r"C:\Windows\System32")


class KeyR1BlockerTests(_Tmp):
    """r2 rows: each fails on a25a9d19 and passes on the fix (fable B1, key3 B1-B3, B5)."""

    def test_fable_b1_a_crt_shaped_dependency_with_data_exports_in_a_zero_fill_tail_is_admitted(self) -> None:
        # msvcp140.dll exports data objects past SizeOfRawData of .data; a25a9d19 called it malformed-pe.
        self.put_backend([("MSVCP140.dll", ["_Mtx_lock", MSVCP_DATA_EXPORT])])
        (self.staged / "msvcp140.dll").write_bytes(make_pe(["_Mtx_lock", "_Xtime_get_ticks"], ["KERNEL32.dll"], data_exports=[MSVCP_DATA_EXPORT, "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A"]))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["msvcp140.dll"])

    def test_fable_b1_stage_admits_the_crt_shaped_dependency(self) -> None:
        built = self.tmp / "build" / "igpu_recon_cuda.dll"
        built.parent.mkdir()
        built.write_bytes(make_pe(def_exports(), [("MSVCP140.dll", ["_Mtx_lock"])]))
        crt = self.tmp / "crt"
        crt.mkdir()
        (crt / "msvcp140.dll").write_bytes(make_pe(["_Mtx_lock"], ["KERNEL32.dll"], data_exports=[MSVCP_DATA_EXPORT]))
        self.assertEqual(pkg.stage(built, DEF_PATH, self.tmp / "out", [crt])["bundled"], ["msvcp140.dll"])

    @unittest.skipUnless((SYSTEM32 / "msvcp140.dll").is_file() and (SYSTEM32 / "vcruntime140_1.dll").is_file(), "needs a real MSVC CRT (Windows)")
    def test_fable_b1_stage_admits_the_real_msvcp140_closure(self) -> None:
        crt = self.tmp / "crt"
        crt.mkdir()
        for name in ("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"):
            (crt / name).write_bytes((SYSTEM32 / name).read_bytes())
        built = self.tmp / "build" / "igpu_recon_cuda.dll"
        built.parent.mkdir()
        built.write_bytes(make_pe(def_exports(), ["KERNEL32.dll", ("MSVCP140.dll", ["_Mtx_lock", "_Mtx_unlock", "_Xtime_get_ticks", MSVCP_DATA_EXPORT]), ("VCRUNTIME140.dll", ["memcpy"])]))
        report = pkg.stage(built, DEF_PATH, self.tmp / "out", [crt])
        self.assertEqual(sorted(report["bundled"]), ["msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"])

    def test_key3_b1_a_forwarded_def_export_is_not_an_entry_point(self) -> None:
        names = [name for name in def_exports() if name != "igpu_recon_run"]
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(names, forwarders={"igpu_recon_run": "absent.igpu_recon_run"}))
        self.assertIn("absent.igpu_recon_run", self.refused("export-forwarded").detail)

    def test_key3_b1_sibling_a_forwarded_dependency_symbol_resolves_through_the_closure(self) -> None:
        self.put_backend([("helper.dll", ["f"])])
        (self.staged / "helper.dll").write_bytes(make_pe(["other"], ["KERNEL32.dll"], forwarders={"f": "absent.g"}))
        self.assertIn("absent.dll", self.refused("import-unresolved").detail)
        (self.staged / "absent.dll").write_bytes(make_pe(["other"], ["KERNEL32.dll"]))
        self.assertIn("absent.dll does not export g", self.refused("import-symbol-missing").detail)
        (self.staged / "absent.dll").write_bytes(make_pe(["g"], ["KERNEL32.dll"]))
        self.assertEqual(sorted(pkg.check_staged(self.staged, DEF_PATH)["bundled"]), ["absent.dll", "helper.dll"])

    def test_key3_b1_sibling_a_forwarder_to_a_system_dll_is_admitted_and_a_loop_is_refused(self) -> None:
        self.put_backend([("helper.dll", ["f"])])
        (self.staged / "helper.dll").write_bytes(make_pe([], ["KERNEL32.dll"], forwarders={"f": "KERNEL32.HeapAlloc"}))
        self.assertIn("kernel32.dll", pkg.check_staged(self.staged, DEF_PATH)["system_imports"])
        (self.staged / "helper.dll").write_bytes(make_pe([], ["KERNEL32.dll"], forwarders={"f": "loop.f"}))
        (self.staged / "loop.dll").write_bytes(make_pe([], ["KERNEL32.dll"], forwarders={"f": "helper.f"}))
        self.refused("forwarder-loop")

    def test_key3_b2_a_made_up_api_set_is_not_a_system_dll(self) -> None:
        for name in ("api-ms-win-core-mlv-missing-l1-1-0.dll", "api-ms-win-crt-mlv-missing-l1-1-0.dll"):
            with self.subTest(name=name):
                self.put_backend([name])
                self.assertIn(name, self.refused("import-unresolved").detail)
        self.put_backend(["api-ms-win-crt-runtime-l1-1-0.dll", "api-ms-win-crt-heap-l1-1-0.dll", "api-ms-win-core-synch-l1-2-0.dll"])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])

    def test_key3_b3_an_export_on_the_exports_line_is_required(self) -> None:
        same_line = self.tmp / "same-line.def"
        same_line.write_text("LIBRARY igpu_recon_cuda\nEXPORTS igpu_recon_create\n    igpu_recon_run\n", encoding="ascii")
        self.assertEqual(pkg.read_def_exports(same_line), ["igpu_recon_create", "igpu_recon_run"])
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(["igpu_recon_run"]))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.check_staged(self.staged, same_line)
        self.assertEqual(caught.exception.tag, "exports-missing")
        self.assertIn("igpu_recon_create", caught.exception.detail)

    def test_key3_b5_rollback_attempts_every_unlink_and_keeps_the_original_refusal(self) -> None:
        built = self.tmp / "igpu_recon_cuda.dll"
        built.write_bytes(make_pe(def_exports(), [("VCRUNTIME140.dll", ["memcpy"])]))
        crt = self.tmp / "crt"
        crt.mkdir()
        (crt / "vcruntime140.dll").write_bytes(make_pe(["memcpy"], ["KERNEL32.dll"]))
        narrow = self.tmp / "narrow.def"
        narrow.write_text("EXPORTS\n    igpu_recon_not_built\n", encoding="ascii")
        out = self.tmp / "out"
        original_unlink = Path.unlink

        def locked_backend(path: Path, missing_ok: bool = False) -> None:
            if path.name == pkg.DLL_NAME and path.parent == out:
                raise PermissionError(13, "held open by a scanner", str(path))
            original_unlink(path, missing_ok=missing_ok)

        with mock.patch.object(Path, "unlink", locked_backend):
            with self.assertRaises(pkg.PackageError) as caught:
                pkg.stage(built, narrow, out, [crt])
            self.assertEqual(caught.exception.tag, "exports-missing")
            self.assertEqual(sorted(p.name for p in out.iterdir()), [pkg.DLL_NAME])  # vcruntime140.dll was still removed
            self.assertEqual(len(caught.exception.cleanup_residue), 1)
            self.assertIn(pkg.DLL_NAME, caught.exception.cleanup_residue[0])
            stdout = io.StringIO()
            for leftover in out.iterdir():
                original_unlink(leftover)
            with redirect_stdout(stdout):
                code = pkg.main(["stage", "--dll", str(built), "--def", str(narrow), "--out-dir", str(out), "--runtime-dir", str(crt)])
        lines = stdout.getvalue().splitlines()
        self.assertEqual(code, 3)
        self.assertTrue(lines[0].startswith("REFUSED exports-missing "), lines)
        self.assertTrue(lines[1].startswith("CLEANUP-FAILED ") and pkg.DLL_NAME in lines[1], lines)


STATEMENT_KEYWORDS = ("LIBRARY", "NAME", "DESCRIPTION", "STACKSIZE", "SECTIONS", "HEAPSIZE", "VERSION")
IMAGE_SCN_CNT_CODE = 0x00000020
IMAGE_SCN_MEM_EXECUTE = 0x20000000
DATA_ONLY_FLAGS = 0x40000040  # CNT_INITIALIZED_DATA | MEM_READ: no MEM_EXECUTE, no CNT_CODE


class KeyR2BlockerTests(_Tmp):
    """r3: fable B1 (case-folded .def statement keywords) and key3 / CoS G2 (check cannot tell code from data)."""

    def test_fable_b1_a_keyword_like_export_name_in_another_case_does_not_end_the_exports_section(self) -> None:
        text = "LIBRARY igpu_recon_cuda\nEXPORTS\n    igpu_recon_create\n    version\n    igpu_recon_run\n"
        path = self.tmp / "keyword-like.def"
        path.write_text(text, encoding="ascii")
        self.assertEqual(pkg.read_def_exports(path), ["igpu_recon_create", "version", "igpu_recon_run"])
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(["igpu_recon_create"]))
        with self.assertRaises(pkg.PackageError) as caught:  # the false OK the fable repro produced
            pkg.check_staged(self.staged, path)
        self.assertEqual(caught.exception.tag, "exports-missing")
        self.assertIn("version", caught.exception.detail)
        self.assertIn("igpu_recon_run", caught.exception.detail)

    def test_fable_b1_every_statement_keyword_in_lower_and_title_case_is_an_export_name(self) -> None:
        for keyword in STATEMENT_KEYWORDS:
            for spelling in (keyword.lower(), keyword.title(), keyword[:1].lower() + keyword[1:]):
                with self.subTest(spelling=spelling):
                    path = self.tmp / f"{spelling}.def"
                    path.write_text(f"EXPORTS\n    first\n    {spelling}\n    last\n", encoding="ascii")
                    self.assertEqual(pkg.read_def_exports(path), ["first", spelling, "last"])
                    same_line = self.tmp / f"{spelling}-same-line.def"
                    same_line.write_text(f"EXPORTS {spelling}\n    last\n", encoding="ascii")
                    self.assertEqual(pkg.read_def_exports(same_line), [spelling, "last"])

    def test_fable_b1_an_uppercase_statement_still_ends_the_exports_section(self) -> None:
        for keyword in STATEMENT_KEYWORDS:
            with self.subTest(keyword=keyword):
                path = self.tmp / f"{keyword}.def"
                path.write_text(f"EXPORTS\n    first\n{keyword} something\n    not_an_export\n", encoding="ascii")
                self.assertEqual(pkg.read_def_exports(path), ["first"])

    def test_key3_g2_a_required_export_in_a_non_executable_section_is_refused_export_not_code(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), section_flags=DATA_ONLY_FLAGS))
        error = self.refused("export-not-code")
        self.assertIn("igpu_recon_create", error.detail)
        stdout = io.StringIO()
        with redirect_stdout(stdout):
            code = pkg.main(["check", "--staged-dir", str(self.staged), "--def", str(DEF_PATH)])
        self.assertEqual(code, 3)
        self.assertTrue(stdout.getvalue().startswith("REFUSED export-not-code "), stdout.getvalue())
        self.assertIn("export igpu_recon_create ", stdout.getvalue())

    def test_key3_g2_an_executable_or_code_section_still_passes(self) -> None:
        for flags in (0x60000020, IMAGE_SCN_MEM_EXECUTE, IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE | 0x40000000):
            with self.subTest(flags=hex(flags)):
                (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), section_flags=flags))
                self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["required_exports"], len(def_exports()))

    def test_key3_g2_a_required_export_in_a_zero_fill_tail_is_refused_export_not_code(self) -> None:
        names = [name for name in def_exports() if name != "igpu_recon_run"]
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(names, data_exports=["igpu_recon_run"]))
        self.assertIn("igpu_recon_run", self.refused("export-not-code").detail)

    def test_key3_g2_a_dependency_symbol_in_a_data_section_is_still_admitted(self) -> None:
        self.put_backend([("helper.dll", ["g_table"])])
        (self.staged / "helper.dll").write_bytes(make_pe(["g_table"], ["KERNEL32.dll"], section_flags=DATA_ONLY_FLAGS))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["helper.dll"])


OPTIONAL_HEADER = 64 + 24  # make_pe: e_lfanew is 64 and the COFF header is 20 bytes after "PE\0\0"


def _cut_raw_data_at(image: "pkg.PeImage", file_offset: int) -> None:
    """Make the image's one section end its file-backed bytes at ``file_offset`` (the zero-fill tail begins there)."""
    virtual_address, span, raw_pointer, _, flags = image.sections[0]
    image.sections[0] = (virtual_address, max(span, file_offset - raw_pointer), raw_pointer, file_offset - raw_pointer, flags)


def _file_offset(rva: int) -> int:
    return SECTION_RAW + rva - SECTION_RVA


class KeyR4AdversaryTests(_Tmp):
    """r4: adversary pass on 635def78 (A1-A8). Each test fails on d1981281's module and passes on the fix."""

    def refused_with(self, tag: str, *needles: str) -> pkg.PackageError:
        error = self.refused(tag)
        for needle in needles:
            self.assertIn(needle, error.detail)
        return error

    def test_a1_cnt_code_without_mem_execute_is_not_an_executable_entry_point(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), section_flags=0x40000020))
        self.refused_with("export-not-code", "igpu_recon_create", "IMAGE_SCN_MEM_EXECUTE")

    def test_a2_size_of_image_must_cover_every_section(self) -> None:
        for size in (0, 0x1000, SECTION_RVA, SECTION_RVA + 0x200 - 1):
            with self.subTest(size_of_image=size):
                (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), size_of_image=size))
                self.refused_with("malformed-pe", "SizeOfImage")
        self.put_backend()
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["required_exports"], len(def_exports()))

    def test_a2_the_same_rule_holds_for_a_staged_dependency_and_for_stage(self) -> None:
        self.put_backend([("helper.dll", ["f"])])
        (self.staged / "helper.dll").write_bytes(make_pe(["f"], size_of_image=0))
        self.refused_with("malformed-pe", "SizeOfImage")
        built = self.tmp / "built.dll"
        built.write_bytes(make_pe(def_exports(), size_of_image=0))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.stage(built, DEF_PATH, self.tmp / "out", [])
        self.assertEqual(caught.exception.tag, "malformed-pe")

    def test_a3_export_names_must_be_in_the_sorted_order_the_loader_searches(self) -> None:
        for order in ("reversed", "given"):
            with self.subTest(order=order):
                (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports(), name_order=order))
                self.refused_with("malformed-pe", "sorted")
        self.put_backend()
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["exports"], len(def_exports()))

    def test_a3_a_duplicate_export_name_is_refused(self) -> None:
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(def_exports() + ["igpu_recon_run"]))
        self.refused_with("malformed-pe", "sorted")

    def test_a4_a_name_may_not_run_past_the_file_backed_bytes_of_its_section(self) -> None:
        data = make_pe(def_exports())
        start = data.index(b"igpu_recon_abi_version\0")
        image = pkg.PeImage(data, "straddle")
        _cut_raw_data_at(image, start + 1)
        with self.assertRaises(pkg.PackageError) as caught:
            image.ascii_at(SECTION_RVA + start - SECTION_RAW, "export name")
        self.assertEqual(caught.exception.tag, "malformed-pe")

    def test_a4_table_records_may_not_straddle_the_end_of_the_file_backed_bytes(self) -> None:
        data = make_pe(def_exports(), [("VCRUNTIME140.dll", ["memcpy"])])
        for what, cut in (
            ("export directory header", lambda image: _file_offset(image.directory(0)[0]) + 10),
            ("export name table", lambda image: _file_offset(struct.unpack_from("<I", data, _file_offset(image.directory(0)[0]) + 32)[0]) + 2),
            ("export ordinal table", lambda image: _file_offset(struct.unpack_from("<I", data, _file_offset(image.directory(0)[0]) + 36)[0]) + 1),
            ("export address table", lambda image: _file_offset(struct.unpack_from("<I", data, _file_offset(image.directory(0)[0]) + 28)[0]) + 2),
            ("import descriptor", lambda image: _file_offset(image.directory(1)[0]) + 12),
        ):
            with self.subTest(what=what):
                image = pkg.PeImage(data, "straddle")
                _cut_raw_data_at(image, cut(image))
                with self.assertRaises(pkg.PackageError) as caught:
                    image.export_entries()
                    image.imports()
                self.assertEqual(caught.exception.tag, "malformed-pe")

    def test_a4_an_import_thunk_array_may_not_straddle_the_end_of_the_file_backed_bytes(self) -> None:
        data = make_pe(def_exports(), [("VCRUNTIME140.dll", ["memcpy", "memset"])])
        image = pkg.PeImage(data, "straddle")
        descriptor = _file_offset(image.directory(1)[0])
        first_thunk = struct.unpack_from("<I", data, descriptor)[0]
        _cut_raw_data_at(image, _file_offset(first_thunk) + 12)
        with self.assertRaises(pkg.PackageError) as caught:
            image.imports()
        self.assertEqual(caught.exception.tag, "malformed-pe")

    def test_a4_a_directory_size_that_ends_before_a_descriptor_refuses(self) -> None:
        data = bytearray(make_pe(def_exports(), [("VCRUNTIME140.dll", ["memcpy"])], [("nvcuda.dll", ["cuInit"])]))
        for index, name in ((1, "import"), (13, "delay import")):
            with self.subTest(directory=name):
                patched = bytearray(data)
                struct.pack_into("<I", patched, OPTIONAL_HEADER + 112 + index * 8 + 4, 1)
                with self.assertRaises(pkg.PackageError) as caught:
                    pkg.PeImage(bytes(patched), "small").imports()
                self.assertEqual(caught.exception.tag, "malformed-pe")

    def test_a6_an_ordinal_import_must_exist_in_the_staged_dependency(self) -> None:
        for delay in (False, True):
            with self.subTest(delay=delay):
                imports = [("helper.dll", ["#2"])]
                self.put_backend(*([] if delay else [imports]), **({"delay_imports": imports} if delay else {}))
                (self.staged / "helper.dll").write_bytes(make_pe(["f"]))
                self.refused_with("import-symbol-missing", "#2")
                (self.staged / "helper.dll").write_bytes(make_pe(["f", "g"]))
                self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["helper.dll"])
                (self.staged / "helper.dll").unlink()

    def test_a6_a_forwarder_to_an_ordinal_is_resolved_not_skipped(self) -> None:
        self.put_backend([("shim.dll", ["f"])])
        (self.staged / "shim.dll").write_bytes(make_pe([], forwarders={"f": "helper.#2"}))
        (self.staged / "helper.dll").write_bytes(make_pe(["f"]))
        self.refused_with("import-symbol-missing", "#2")
        (self.staged / "helper.dll").write_bytes(make_pe(["f", "g"]))
        self.assertEqual(sorted(pkg.check_staged(self.staged, DEF_PATH)["bundled"]), ["helper.dll", "shim.dll"])

    def test_a6_a_by_name_import_that_starts_with_a_hash_is_refused_as_ambiguous(self) -> None:
        self.put_backend([("helper.dll", [("by-name", "#2")])])
        (self.staged / "helper.dll").write_bytes(make_pe(["f", "g"]))
        self.refused_with("malformed-pe", "#2")

    def test_a6_generated_ordinal_imports_match_an_exact_oracle(self) -> None:
        rng = random.Random(20261206)
        for _ in range(150):
            count = rng.randint(1, 6)
            wanted = sorted(rng.sample(range(0, count + 4), rng.randint(1, 3)))
            (self.staged / "helper.dll").write_bytes(make_pe([f"x{index}" for index in range(count)]))
            self.put_backend([("helper.dll", [f"#{ordinal}" for ordinal in wanted])])
            absent = [ordinal for ordinal in wanted if not 1 <= ordinal <= count]
            if absent:
                self.assertIn(f"#{absent[0]}", self.refused("import-symbol-missing").detail)
            else:
                self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["helper.dll"])

    def test_a7_the_abi_names_the_application_resolves_do_not_depend_on_the_def_file(self) -> None:
        trimmed = self.tmp / "trimmed.def"
        trimmed.write_text("".join(line for line in DEF_PATH.read_text(encoding="ascii").splitlines(keepends=True) if "igpu_recon_abi_version" not in line), encoding="ascii")
        (self.staged / "igpu_recon_cuda.dll").write_bytes(make_pe(pkg.read_def_exports(trimmed)))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.check_staged(self.staged, trimmed)
        self.assertEqual(caught.exception.tag, "def-abi-missing")
        self.assertIn("igpu_recon_abi_version", caught.exception.detail)

    def test_a7_the_pinned_abi_names_are_exactly_the_mandatory_symbols_llrawproc_resolves(self) -> None:
        source = (ROOT / "src" / "mlv" / "llrawproc" / "llrawproc.c").read_text(encoding="utf-8", errors="replace")
        resolved = dict(re.findall(r'LLRAWPROC_GPU_RESOLVE_TYPED\((\w+),\s*\w+,\s*"(igpu_recon_\w+)"\)', source))
        guard = MANDATORY_POINTER_GUARD_RE.search(source)
        self.assertIsNotNone(guard, "the mandatory-pointer guard moved: re-pin REQUIRED_ABI_EXPORTS")
        mandatory = set(re.findall(r"!g->(\w+)", guard.group(1)))
        self.assertEqual(set(pkg.REQUIRED_ABI_EXPORTS), {resolved[member] for member in mandatory})
        self.assertTrue(set(pkg.REQUIRED_ABI_EXPORTS) <= set(def_exports()))

    def test_a7_the_mandatory_pointer_guard_regex_does_not_backtrack_on_a_guard_it_cannot_match(self) -> None:
        import time

        def best_of(text_fn) -> float:
            runs = []
            for _ in range(3):
                text = text_fn()
                start = time.perf_counter()
                self.assertIsNone(MANDATORY_POINTER_GUARD_RE.search(text))
                runs.append(time.perf_counter() - start)
            return min(runs)

        # The r5 regex took 0.012 s at 16 operands and 0.2 s at 20 (x2 per operand). Doubling the input
        # here may at most multiply the time by a small constant, across all non-matching input classes.
        classes = (
            ("missing_or_no_close", lambda n: "#undef LLRAWPROC_GPU_RESOLVE_TYPEDif(!g->0" + " !g->0" * n),
            ("or_no_close", lambda n: "#undef LLRAWPROC_GPU_RESOLVE_TYPED if(!g->a" + " || !g->a" * n),
            ("spaces_only", lambda n: "#undef LLRAWPROC_GPU_RESOLVE_TYPED if(!g->a" + " " * n),
            ("brace_spaces_only", lambda n: "#undef LLRAWPROC_GPU_RESOLVE_TYPED if(!g->a){" + " " * n),
            ("long_ident", lambda n: "#undef LLRAWPROC_GPU_RESOLVE_TYPED if(!g->" + "a" * n),
        )
        for label, builder in classes:
            with self.subTest(input_class=label):
                small, middle, large = best_of(lambda: builder(100)), best_of(lambda: builder(200)), best_of(lambda: builder(400))
                self.assertLess(middle, 16 * small + 0.01)
                self.assertLess(large, 16 * middle + 0.01)
                self.assertLess(large, 1.0)
        # and the real guard still parses to the exact mandatory-pointer list
        for text, expected in (
            ("#undef LLRAWPROC_GPU_RESOLVE_TYPED\n    if(!g->a || !g->b ||\n       !g->c)\n    {\n        llrawproc_gpu_export_backend_mark_unavailable(", "!g->a || !g->b ||\n       !g->c"),
            ("#undef LLRAWPROC_GPU_RESOLVE_TYPED\n    if(!g->a || !g->b)\n    {\n        if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; } llrawproc_gpu_export_backend_mark_unavailable(", "!g->a || !g->b"),
            ("#undef LLRAWPROC_GPU_RESOLVE_TYPED if(!g->a){llrawproc_gpu_export_backend_mark_unavailable", "!g->a"),
        ):
            match = MANDATORY_POINTER_GUARD_RE.search(text)
            self.assertIsNotNone(match)
            self.assertEqual(match.group(1), expected)
        self.assertIsNone(MANDATORY_POINTER_GUARD_RE.search("#undef LLRAWPROC_GPU_RESOLVE_TYPED if(!g->a !g->b){llrawproc_gpu_export_backend_mark_unavailable"))

    def test_a8_the_release_tree_is_checked_again_right_before_the_artifact_upload(self) -> None:
        text = WINDOWS_WORKFLOW.read_text(encoding="utf-8")
        final = _step(text, "Check the CUDA playback backend in the upload tree")
        self.assertRegex(final, r"windows_cuda_dll_package check --staged-dir \"\$\{\{ env\.SOURCE_DIR \}\}\\build\\MLVApp\"")
        self.assertNotRegex(final, r"(?m)^\s+(if|continue-on-error)\s*:")
        self.assertLess(text.find("name: Generate single-build release evidence"), text.find("name: Check the CUDA playback backend in the upload tree"))
        self.assertEqual(text.find("name: Save build artifact") - text.find("name: Check the CUDA playback backend in the upload tree"), len(final), "no step sits between the final check and the upload")


# The llrawproc.c guard `if(!g->a || !g->b ...) { [if(llrpGpuPlaybackReconWedged()) { llrawproc_gpu_export_backend_abandon(g); return 0; }] llrawproc_gpu_export_backend_mark_unavailable`. Every
# separator is mandatory (`||` between operands), so each input has one way to match: the r5 form
# `(?:!g->\w+\s*(?:\|\|)?\s*)+` let the same text split between the two `\s*` and the optional `||`
# (CodeQL py/redos, exponential backtracking on a guard whose `||` is missing).
MANDATORY_POINTER_GUARD_RE = re.compile(
    r"#undef LLRAWPROC_GPU_RESOLVE_TYPED\s*if\((!g->\w+(?:\s*\|\|\s*!g->\w+)*)\s*\)\s*\{\s*"
    r"(?:if\(llrpGpuPlaybackReconWedged\(\)\)\s*\{\s*llrawproc_gpu_export_backend_abandon\(g\);\s*return 0;\s*\}\s+)?"
    r"llrawproc_gpu_export_backend_mark_unavailable")

WIN11_ONLY = "GetMachineTypeAttributes"  # kernel32.dll; Microsoft documents it from Windows 11 (build 22000)


class KeyR5SystemImportBaselineTests(_Tmp):
    """r5 rows (adversary r4 A5): a system DLL is judged by (DLL, symbol), never by DLL name alone.

    Each fails on 24b4a9c8, which accepted ``kernel32.dll!GetMachineTypeAttributes`` (a Windows 11
    only entry point) in every position because the basename was on the allow-list.
    """

    def refused_with(self, tag: str, text: str) -> None:
        self.assertIn(text, self.refused(tag).detail)

    def test_a5_a_normal_system_import_outside_the_baseline_is_refused_and_named(self) -> None:
        self.put_backend([("KERNEL32.dll", [WIN11_ONLY])])
        self.refused_with("system-import-unbaselined", f"kernel32.dll!{WIN11_ONLY}")

    def test_a5_a_delay_load_system_import_outside_the_baseline_is_refused(self) -> None:
        self.put_backend(["KERNEL32.dll"], delay_imports=[("KERNEL32.dll", [WIN11_ONLY])])
        self.refused_with("system-import-unbaselined", f"kernel32.dll!{WIN11_ONLY}")

    def test_a5_a_staged_dependencys_system_import_is_judged_the_same_way(self) -> None:
        self.put_backend([("helper.dll", ["f"])])
        (self.staged / "helper.dll").write_bytes(make_pe(["f"], [("KERNEL32.dll", [WIN11_ONLY])]))
        self.refused_with("system-import-unbaselined", f"kernel32.dll!{WIN11_ONLY}")

    def test_a5_a_forwarder_into_a_system_dll_is_judged_by_its_target_symbol(self) -> None:
        self.put_backend([("shim.dll", ["f"])])
        (self.staged / "shim.dll").write_bytes(make_pe([], forwarders={"f": f"KERNEL32.{WIN11_ONLY}"}))
        self.refused_with("system-import-unbaselined", f"kernel32.dll!{WIN11_ONLY}")
        (self.staged / "shim.dll").write_bytes(make_pe([], forwarders={"f": "KERNEL32.Sleep"}))
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], ["shim.dll"])

    def test_a5_an_ordinal_import_from_a_system_dll_cannot_be_verified_and_is_refused(self) -> None:
        for delay in (False, True):
            with self.subTest(delay=delay):
                imports = [("KERNEL32.dll", ["#5"])]
                self.put_backend(*([] if delay else [imports]), **({"delay_imports": imports} if delay else {}))
                self.refused_with("system-import-ordinal", "kernel32.dll!#5")

    def test_a5_every_system_contract_is_closed_world_not_only_kernel32(self) -> None:
        for dll in ("api-ms-win-crt-stdio-l1-1-0.dll", "api-ms-win-core-synch-l1-2-0.dll", "ucrtbase.dll", "nvcuda.dll", "OPENGL32.dll"):
            with self.subTest(dll=dll):
                self.put_backend([(dll, ["mlv_not_a_baselined_symbol"])])
                self.refused_with("system-import-unbaselined", f"{dll.lower()}!mlv_not_a_baselined_symbol")

    def test_a5_the_baseline_names_only_listed_system_dlls_in_lower_case(self) -> None:
        self.assertTrue(pkg.SYSTEM_IMPORT_BASELINE)
        for dll, symbols in pkg.SYSTEM_IMPORT_BASELINE.items():
            with self.subTest(dll=dll):
                self.assertEqual(dll, dll.lower())
                self.assertTrue(pkg.is_system_dll(dll))
                self.assertTrue(symbols and all(symbol and not symbol.startswith("#") for symbol in symbols))

    def test_a5_the_whole_baseline_is_admitted_in_both_descriptor_kinds(self) -> None:
        normal = [(dll, sorted(symbols)) for dll, symbols in pkg.SYSTEM_IMPORT_BASELINE.items()]
        for kwargs in ({"imports": normal}, {"imports": ["KERNEL32.dll"], "delay_imports": normal}):
            with self.subTest(kind=sorted(kwargs)):
                self.put_backend(**kwargs)
                report = pkg.check_staged(self.staged, DEF_PATH)
                self.assertEqual(set(report["system_imports"]), set(pkg.SYSTEM_IMPORT_BASELINE) | {"kernel32.dll"})

    def test_a5_generated_system_imports_match_an_exact_set_oracle(self) -> None:
        rng = random.Random(20261206)
        pool = {dll: sorted(symbols) for dll, symbols in pkg.SYSTEM_IMPORT_BASELINE.items()}
        dlls = sorted(pool)
        for case in range(150):
            dll = rng.choice(dlls)
            wanted = set(rng.sample(pool[dll], rng.randint(1, min(6, len(pool[dll])))))
            stray = {f"MlvStray{case}_{n}" for n in range(rng.randint(0, 2))}
            symbols = sorted(wanted | stray)
            rng.shuffle(symbols)
            delay = rng.random() < 0.5
            self.put_backend(["KERNEL32.dll"] if delay else [(dll, symbols)], **({"delay_imports": [(dll, symbols)]} if delay else {}))
            if stray:
                self.assertIn(f"{dll}!{sorted(stray)[0]}", self.refused("system-import-unbaselined").detail)
            else:
                self.assertIn(dll, pkg.check_staged(self.staged, DEF_PATH)["system_imports"])

    def test_r7_crt_locale_wsetlocale_is_baselined(self) -> None:
        self.put_backend([("api-ms-win-crt-locale-l1-1-0.dll", ["_wsetlocale"])])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])
        self.put_backend([("api-ms-win-crt-locale-l1-1-0.dll", ["_mlv_unbaselined_locale_symbol"])])
        self.refused_with("system-import-unbaselined", "api-ms-win-crt-locale-l1-1-0.dll!_mlv_unbaselined_locale_symbol")

    def test_r8_crt_math_and_kernel32_msvc14_symbols_are_baselined(self) -> None:
        math_syms = ["_dsign", "_fdclass", "_fdsign", "_ldsign", "lgamma", "lgammaf", "lgammal", "powf"]
        k32_syms = ["InitializeConditionVariable", "SetEndOfFile", "SetFilePointerEx", "SleepConditionVariableCS"]
        self.put_backend([("api-ms-win-crt-math-l1-1-0.dll", math_syms), ("KERNEL32.dll", k32_syms)])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])
        self.put_backend([("api-ms-win-crt-math-l1-1-0.dll", ["_mlv_unbaselined_math_symbol"])])
        self.refused_with("system-import-unbaselined", "api-ms-win-crt-math-l1-1-0.dll!_mlv_unbaselined_math_symbol")
        self.put_backend([("KERNEL32.dll", ["MlvUnbaselinedKernel32Symbol"])])
        self.refused_with("system-import-unbaselined", "kernel32.dll!MlvUnbaselinedKernel32Symbol")

    def test_r9_crt_runtime_and_string_cuda_backend_symbols_are_baselined(self) -> None:
        self.put_backend([
            ("api-ms-win-crt-runtime-l1-1-0.dll", ["_invoke_watson"]),
            ("api-ms-win-crt-string-l1-1-0.dll", ["strlen", "wcslen"]),
        ])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])
        self.put_backend([("api-ms-win-crt-runtime-l1-1-0.dll", ["_mlv_unbaselined_runtime_symbol"])])
        self.refused_with("system-import-unbaselined", "api-ms-win-crt-runtime-l1-1-0.dll!_mlv_unbaselined_runtime_symbol")
        self.put_backend([("api-ms-win-crt-string-l1-1-0.dll", ["_mlv_unbaselined_string_symbol"])])
        self.refused_with("system-import-unbaselined", "api-ms-win-crt-string-l1-1-0.dll!_mlv_unbaselined_string_symbol")

    def test_r10_crt_convert_wcstod_wcstof_and_multi_dll_error_reporting(self) -> None:
        convert_syms = ["strtol", "strtold", "strtoll", "strtoul", "strtoull", "wcstod", "wcstof", "wcstol", "wcstold", "wcstoll", "wcstoul", "wcstoull"]
        self.put_backend([("api-ms-win-crt-convert-l1-1-0.dll", convert_syms)])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])
        self.put_backend([
            ("api-ms-win-crt-convert-l1-1-0.dll", ["_mlv_unbaselined_convert_symbol"]),
            ("KERNEL32.dll", ["_MlvUnbaselinedSecondDllSymbol"]),
        ])
        detail = self.refused("system-import-unbaselined").detail
        self.assertIn("api-ms-win-crt-convert-l1-1-0.dll!_mlv_unbaselined_convert_symbol", detail)
        self.assertIn("kernel32.dll!_MlvUnbaselinedSecondDllSymbol", detail)

    def test_r10_fifo_precedence_and_64_entry_cap(self) -> None:
        # Unbaselined before ordinal -> unbaselined wins
        self.put_backend([("KERNEL32.dll", ["_MlvMissing"]), ("USER32.dll", ["#5"])])
        self.refused_with("system-import-unbaselined", "kernel32.dll!_MlvMissing")
        # Ordinal before unbaselined -> ordinal wins
        self.put_backend([("USER32.dll", ["#5"]), ("KERNEL32.dll", ["_MlvMissing"])])
        self.refused_with("system-import-ordinal", "user32.dll!#5")
        # Unbaselined before unresolved dependency -> unbaselined wins
        self.put_backend([("KERNEL32.dll", ["_MlvMissing"]), "absent_dep.dll"])
        self.refused_with("system-import-unbaselined", "kernel32.dll!_MlvMissing")
        # Unresolved dependency before unbaselined -> import-unresolved wins
        self.put_backend(["absent_dep.dll", ("KERNEL32.dll", ["_MlvMissing"])])
        self.refused_with("import-unresolved", "absent_dep.dll")
        # >64 violations split across 2 consecutive system descriptors: cap=64 raises immediately before trailing edge
        k32_syms = [f"_MlvA_{idx:02d}" for idx in range(40)]
        nt_syms = [f"_MlvB_{idx:02d}" for idx in range(30)]
        self.put_backend([("KERNEL32.dll", k32_syms), ("NTDLL.dll", nt_syms), ("USER32.dll", ["#5"]), "absent_after_cap.dll"])
        classified: list[str] = []
        real_is_system_dll = pkg.is_system_dll
        with mock.patch.object(pkg, "is_system_dll", side_effect=lambda n: classified.append(n) or real_is_system_dll(n)):
            detail = self.refused("system-import-unbaselined").detail
        expected = [f"kernel32.dll!_MlvA_{idx:02d} imported by igpu_recon_cuda.dll" for idx in range(40)] + [
            f"ntdll.dll!_MlvB_{idx:02d} imported by igpu_recon_cuda.dll" for idx in range(24)
        ]
        self.assertEqual(detail, f"{', '.join(expected)} is not in the Windows 10 baseline (SYSTEM_IMPORT_BASELINE)")
        self.assertNotIn("_MlvB_24", detail)
        self.assertEqual(classified, ["kernel32.dll", "ntdll.dll"])

    def test_r11_kernel32_vs2026_msvcp_vcruntime_symbols_are_baselined(self) -> None:
        k32_syms = [
            "CopyFile2", "CreateFile2", "FlsAlloc", "FlsFree",
            "FlsGetValue", "FlsSetValue", "GetLogicalProcessorInformationEx",
        ]
        self.put_backend([("KERNEL32.dll", k32_syms)])
        self.assertEqual(pkg.check_staged(self.staged, DEF_PATH)["bundled"], [])
        self.put_backend([("KERNEL32.dll", ["_MlvUnbaselinedKernel32Symbol"])])
        self.refused_with("system-import-unbaselined", "kernel32.dll!_MlvUnbaselinedKernel32Symbol")


@unittest.skipUnless(shutil.which("pwsh"), "needs PowerShell 7")
class BuildScriptCudaRootGuardTests(unittest.TestCase):
    """key3 B4: build-backend-dll.ps1 refuses a -CudaRoot cmd would re-expand, before any toolchain lookup."""

    SCRIPT = ROOT / "tools" / "gpu" / "backend" / "build-backend-dll.ps1"

    def run_script(self, cuda_root: Path) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(self.SCRIPT), "-CudaRoot", str(cuda_root), "-SkipHarness"],
            capture_output=True, text=True, timeout=120, check=False,
        )

    def test_key3_b4_percent_and_bang_in_cuda_root_are_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for leaf in ("CUDA%OS%v12.6", "CUDA!OS!v12.6", "CUDA^v12.6"):
                with self.subTest(leaf=leaf):
                    root = Path(tmp) / leaf
                    root.mkdir()
                    result = self.run_script(root)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("-CudaRoot must not contain", result.stdout + result.stderr)
            plain = Path(tmp) / "CUDAv12.6"
            plain.mkdir()
            result = self.run_script(plain)
            self.assertNotEqual(result.returncode, 0)  # no nvcc there; the guard itself admits it
            self.assertNotIn("-CudaRoot must not contain", result.stdout + result.stderr)


class DefParserOracleTests(unittest.TestCase):
    """Property (FIX-ROUND-CLASS-SWEEP-1 item 4): generated .def texts against the generator's own name list."""

    def test_generated_def_files_parse_to_exactly_the_generated_names(self) -> None:
        rng = random.Random(20261205)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "gen.def"
            for _ in range(400):
                names = [f"f{rng.randrange(10**6)}_{index}" for index in range(rng.randint(1, 6))]
                for index in range(len(names)):  # fable B1: names equal to a statement keyword in another case
                    if rng.random() < 0.4:
                        spelling = rng.choice(STATEMENT_KEYWORDS)
                        names[index] = "".join(char.lower() if rng.random() < 0.5 else char for char in spelling)
                        if names[index] in STATEMENT_KEYWORDS:  # all upper case is a real statement, not a name
                            names[index] = spelling.title()
                lines = [rng.choice(["", "LIBRARY igpu_recon_cuda", "; header comment"])]
                rendered = []
                for name in names:
                    entry = name
                    if rng.random() < 0.3:
                        entry += f"=internal_{name}"
                    if rng.random() < 0.3:
                        entry += f" @{rng.randint(1, 99)}"
                    if rng.random() < 0.2:
                        entry += " ; trailing comment"
                    rendered.append(entry)
                if rng.random() < 0.5:  # key3 B3: the first export shares the EXPORTS line
                    lines.append("EXPORTS" + rng.choice([" ", "\t", "  "]) + rendered[0])
                    rendered = rendered[1:]
                else:
                    lines.append("EXPORTS")
                lines += [rng.choice(["    ", "\t", ""]) + entry for entry in rendered]
                path.write_text("\n".join(lines) + "\n", encoding="ascii")
                self.assertEqual(pkg.read_def_exports(path), names, path.read_text(encoding="ascii"))


class ExportKindOracleTests(unittest.TestCase):
    """Property: every generated export layout classifies exactly as built (code, data tail, forwarder)."""

    def test_generated_export_layouts_classify_as_built(self) -> None:
        rng = random.Random(1013)
        for _ in range(200):
            code = [f"c{index}" for index in range(rng.randint(0, 5))]
            data = [f"d{index}" for index in range(rng.randint(0, 5))]
            forwards = {f"w{index}": f"T{index}.s{index}" for index in range(rng.randint(0, 3))}
            if not (code or data or forwards):
                continue
            flags = rng.choice([0x60000020, IMAGE_SCN_MEM_EXECUTE, IMAGE_SCN_CNT_CODE, DATA_ONLY_FLAGS, 0xC0000040, 0x40000000, 0])
            executable = bool(flags & IMAGE_SCN_MEM_EXECUTE)  # adversary r4 A1: CNT_CODE alone is a label, not permission to run
            image = pkg.PeImage(make_pe(code, data_exports=data, forwarders=forwards, section_flags=flags), "gen")
            entries = image.export_entries()
            self.assertEqual(set(entries), set(code) | set(data) | set(forwards))
            for name in code:
                self.assertEqual(image.export_kind(name, entries[name]), ("code" if executable else "data", ""), hex(flags))
            for name in data:
                self.assertEqual(image.export_kind(name, entries[name]), ("data", ""))
            for name, target in forwards.items():
                self.assertEqual(image.export_kind(name, entries[name]), ("forwarder", target))


class ParserNeverCrashesTests(unittest.TestCase):
    """Property: any prefix or byte-flipped variant of a good image is OK or a typed refusal."""

    def outcome(self, data: bytes) -> str:
        try:
            image = pkg.PeImage(data, "fuzz")
            for name, entry in image.export_entries().items():
                image.export_kind(name, entry)
            image.imports()
        except pkg.PackageError as exc:
            return exc.tag
        return "ok"

    def good(self) -> bytes:
        return make_pe(
            def_exports(), ["KERNEL32.dll", ("VCRUNTIME140.dll", ["memcpy", "memset"])], [("nvcuda.dll", ["cuInit"])],
            data_exports=["?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A"], forwarders={"fwd": "NTDLL.RtlAllocateHeap"},
        )

    def test_every_truncation_is_typed(self) -> None:
        good = self.good()
        self.assertEqual(self.outcome(good), "ok")
        for length in range(len(good)):
            self.outcome(good[:length])  # raises nothing untyped

    def test_seeded_byte_flips_are_typed(self) -> None:
        good = self.good()
        rng = random.Random(20261205)
        for _ in range(3000):
            mutated = bytearray(good)
            for _ in range(rng.randint(1, 4)):
                mutated[rng.randrange(len(mutated))] = rng.randrange(256)
            self.outcome(bytes(mutated))


class StageTests(_Tmp):
    def crt(self, files: dict[str, bytes]) -> Path:
        crt = self.tmp / "crt"
        crt.mkdir(exist_ok=True)
        for name, data in files.items():
            (crt / name).write_bytes(data)
        return crt

    def test_stage_copies_the_runtime_closure_and_checks_it(self) -> None:
        built = self.tmp / "build" / "igpu_recon_cuda.dll"
        built.parent.mkdir()
        built.write_bytes(make_pe(def_exports(), ["KERNEL32.dll", ("VCRUNTIME140.dll", ["memcpy"]), ("VCRUNTIME140_1.dll", ["__CxxFrameHandler4"])]))
        crt = self.crt({
            "vcruntime140.dll": make_pe(["memcpy"], ["KERNEL32.dll"]),
            "vcruntime140_1.dll": make_pe(["__CxxFrameHandler4"], [("VCRUNTIME140.dll", ["memcpy"])]),
            "msvcp140.dll": make_pe(["x"], ["KERNEL32.dll"]),
        })
        out = self.tmp / "out"
        report = pkg.stage(built, DEF_PATH, out, [crt])
        self.assertEqual(sorted(p.name for p in out.iterdir()), ["igpu_recon_cuda.dll", "vcruntime140.dll", "vcruntime140_1.dll"])
        self.assertEqual(sorted(report["bundled"]), ["vcruntime140.dll", "vcruntime140_1.dll"])
        self.assertEqual((out / "igpu_recon_cuda.dll").read_bytes(), built.read_bytes())

    def test_stage_refuses_a_dependency_found_nowhere(self) -> None:
        built = self.tmp / "igpu_recon_cuda.dll"
        built.write_bytes(make_pe(def_exports(), ["cudart64_12.dll"]))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.stage(built, DEF_PATH, self.tmp / "out", [])
        self.assertEqual(caught.exception.tag, "import-unresolved")

    def test_adversary_a6_a_failed_stage_leaves_the_out_dir_empty_for_the_retry(self) -> None:
        built = self.tmp / "igpu_recon_cuda.dll"
        built.write_bytes(make_pe(def_exports(), [("VCRUNTIME140.dll", ["memcpy"])]))
        crt = self.crt({})
        out = self.tmp / "out"
        with self.assertRaises(pkg.PackageError):
            pkg.stage(built, DEF_PATH, out, [crt])
        self.assertFalse(out.exists() and any(out.iterdir()))
        # a failure AFTER copies started (the final check refuses: the DEF names an export the DLL lacks)
        narrow = self.tmp / "narrow.def"
        narrow.write_text("EXPORTS\n    igpu_recon_not_built\n", encoding="ascii")
        (crt / "vcruntime140.dll").write_bytes(make_pe(["memcpy"], ["KERNEL32.dll"]))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.stage(built, narrow, out, [crt])
        self.assertEqual(caught.exception.tag, "exports-missing")
        self.assertEqual(list(out.iterdir()), [])
        self.assertEqual(pkg.stage(built, DEF_PATH, out, [crt])["bundled"], ["vcruntime140.dll"])

    def test_stage_refuses_a_non_empty_out_dir(self) -> None:
        built = self.tmp / "igpu_recon_cuda.dll"
        built.write_bytes(make_pe(def_exports()))
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.stage(built, DEF_PATH, self.staged, [])
        self.assertEqual(caught.exception.tag, "out-dir-not-empty")


class CliTests(_Tmp):
    def run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-m", "tools.release.windows_cuda_dll_package", *args],
            cwd=ROOT, capture_output=True, text=True, timeout=120, check=False,
        )

    def test_cli_red_then_green(self) -> None:
        red = self.run_cli("check", "--staged-dir", str(self.staged), "--def", str(DEF_PATH))
        self.assertEqual(red.returncode, 3, red.stdout + red.stderr)
        self.assertTrue(red.stdout.startswith("REFUSED dll-missing "), red.stdout)
        self.put_backend()
        green = self.run_cli("check", "--staged-dir", str(self.staged), "--def", str(DEF_PATH))
        self.assertEqual(green.returncode, 0, green.stdout + green.stderr)
        self.assertRegex(green.stdout, r"^OK igpu_recon_cuda\.dll sha256=[0-9a-f]{64} ")


def _step(text: str, name: str) -> str:
    match = re.search(rf"(?ms)^    - name: {re.escape(name)}\n.*?(?=^    - |^  \S|\Z)", text)
    assert match is not None, f"no step named {name!r}"
    return match.group(0)


class WindowsWorkflowWiringTests(unittest.TestCase):
    """The release workflow builds the DLL from this repo and refuses to upload a tree without it."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.text = WINDOWS_WORKFLOW.read_text(encoding="utf-8")

    def test_cuda_archives_are_nvidia_sourced_and_sha256_pinned_on_the_same_line(self) -> None:
        install = _step(self.text, "Install CUDA 12.6.3 compiler components from NVIDIA redist archives")
        for component, sha in (
            ("cuda_nvcc-windows-x86_64-12.6.85-archive.zip", "3fb9f76b87c37d02f947354be89b718ad5f2c76b6ab47995265bfa3a068a5e14"),
            ("cuda_cudart-windows-x86_64-12.6.77-archive.zip", "7a313bc0c93b1a50bb03aa9783a199ae70c3b66e2d8084da65e8254a8577b925"),
            ("cuda_cuobjdump-windows-x86_64-12.6.77-archive.zip", "b9207c09a5d6b34e6bdd8ff2093b3d101ef85f08b34c8ba8d710050b522661ae"),
            ("cuda_cccl-windows-x86_64-12.6.77-archive.zip", "469b783b6731964170b3d27ae214e97e2a63ec93c57ace3ed4052e6d01261f2e"),
        ):
            with self.subTest(component=component):
                lines = [line for line in install.splitlines() if component in line]
                self.assertEqual(len(lines), 1, f"the install step names {component} once")
                self.assertTrue(f'Sha256 = "{sha}"' in lines[0], f"{component} is pinned to {sha} on its own line")
                self.assertFalse(lines[0].lstrip().startswith("#"), component)
        self.assertTrue('if ($observed -ne $archive.Sha256) { throw' in install, "the downloaded hash is compared and refused")
        for url in re.findall(r"https://[^\s'\"]+", self.text):
            if "cuda" in url.lower():
                self.assertTrue(url.startswith("https://developer.download.nvidia.com/compute/cuda/redist/"), url)

    def test_cuda_job_runs_on_the_vs2022_image_cuda_12_6_supports(self) -> None:
        # adversary A2: windows-latest is the VS 2026 image, whose MSVC STL rejects CUDA 12.6 (STL1002).
        job = re.search(r"(?ms)^  cuda-backend:\n(.*?)(?=^  \S|\Z)", self.text)
        self.assertIsNotNone(job)
        self.assertRegex(job.group(1), r"(?m)^    runs-on: windows-2022$")

    def test_dll_is_built_by_the_tracked_backend_script(self) -> None:
        build = _step(self.text, "Build the CUDA playback backend DLL")
        lines = [line for line in build.splitlines() if "tools\\gpu\\backend\\build-backend-dll.ps1" in line]
        self.assertEqual(len(lines), 1, "the build step runs build-backend-dll.ps1 once")
        self.assertFalse(lines[0].lstrip().startswith("#"))
        self.assertTrue("-SkipHarness" in lines[0] and '-CudaRoot "$env:CUDA_ROOT"' in lines[0], lines[0])

    def test_check_runs_on_the_staged_tree_before_the_upload_and_is_unconditional(self) -> None:
        check = self.text.find("tools.release.windows_cuda_dll_package check")
        evidence = self.text.find("name: Generate single-build release evidence")
        upload = self.text.find("name: Save build artifact")
        self.assertGreater(check, 0)
        self.assertLess(check, evidence)
        self.assertLess(check, upload)
        for name in (
            "Install CUDA 12.6.3 compiler components from NVIDIA redist archives",
            "Build the CUDA playback backend DLL",
            "Collect the backend DLL and its compiler's MSVC runtime",
            "Upload the CUDA playback backend",
            "Download the CUDA playback backend",
            "Install the CUDA playback backend",
            "Check the CUDA playback backend in the release tree",
        ):
            with self.subTest(step=name):
                self.assertNotRegex(_step(self.text, name), r"(?m)^\s+(if|continue-on-error)\s*:")
        check_step = _step(self.text, "Check the CUDA playback backend in the release tree")
        self.assertTrue('--staged-dir "${{ env.SOURCE_DIR }}\\build\\MLVApp"' in check_step, "check runs on the renamed release tree")
        self.assertIn("--dll-name igpu_amaze_debayer_cuda.dll", check_step)
        self.assertIn("igpu_amaze_debayer_cuda.arch.json", check_step)
        for token in ("--require-arch sm_61", "--require-arch sm_75", "--require-arch sm_86", "--require-arch sm_89", "--require-arch compute_89"):
            self.assertIn(token, check_step)
        upload_check_step = _step(self.text, "Check the CUDA playback backend in the upload tree")
        self.assertIn("--dll-name igpu_amaze_debayer_cuda.dll", upload_check_step)
        self.assertIn("igpu_amaze_debayer_cuda.arch.json", upload_check_step)

    def test_amaze_dll_is_built_collected_and_staged_in_windows_workflow(self) -> None:
        build = _step(self.text, "Build the CUDA playback backend DLL")
        lines = [line for line in build.splitlines() if "tools\\gpu\\backend\\amaze-debayer-dll.ps1" in line]
        self.assertEqual(len(lines), 1, "the build step runs amaze-debayer-dll.ps1 once")
        self.assertFalse(lines[0].lstrip().startswith("#"))
        self.assertTrue(
            "-SkipHarness" in lines[0] and '-CudaRoot "$env:CUDA_ROOT"' in lines[0] and "-Arch portable" in lines[0],
            lines[0],
        )
        collect = _step(self.text, "Collect the backend DLL and its compiler's MSVC runtime")
        self.assertIn("igpu_amaze_debayer_cuda.dll", collect)
        self.assertIn("igpu_amaze_debayer_cuda.arch.json", collect)
        install = _step(self.text, "Install the CUDA playback backend")
        self.assertIn("--dll-name igpu_amaze_debayer_cuda.dll", install)
        self.assertIn("igpu_amaze_debayer_cuda.def", install)


class AmazeDebayerPackagingTests(_Tmp):
    """Universal public Windows release also stages and verifies igpu_amaze_debayer_cuda.dll."""

    def amaze_exports(self) -> list[str]:
        return pkg.read_def_exports(AMAZE_DEF_PATH)

    def test_amaze_abi_pins_match_gpu_debayer_cpp_loader(self) -> None:
        source = GPU_DEBAYER_CPP.read_text(encoding="utf-8")
        resolved = set(re.findall(r'resolveAmazeDebayerSymbol\s*\([^,]+,\s*"(igpu_amaze_debayer_[a-z0-9_]+)"', source))
        self.assertEqual(set(pkg.REQUIRED_AMAZE_ABI_EXPORTS), resolved)
        def_names = set(self.amaze_exports())
        self.assertTrue(resolved.issubset(def_names))

    def test_amaze_red_then_green_stage_and_check(self) -> None:
        with self.assertRaises(pkg.PackageError) as missing:
            pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME)
        self.assertEqual(missing.exception.tag, "dll-missing")

        built = self.tmp / "build" / pkg.AMAZE_DLL_NAME
        built.parent.mkdir()
        built.write_bytes(make_pe(self.amaze_exports(), ["KERNEL32.dll", ("VCRUNTIME140.dll", ["memcpy"])]))
        crt = self.tmp / "crt"
        crt.mkdir()
        (crt / "vcruntime140.dll").write_bytes(make_pe(["memcpy"], ["KERNEL32.dll"]))
        out = self.tmp / "out-amaze"
        report = pkg.stage(built, AMAZE_DEF_PATH, out, [crt], dll_name=pkg.AMAZE_DLL_NAME)
        self.assertEqual(report["dll"], pkg.AMAZE_DLL_NAME)
        self.assertEqual(report["bundled"], ["vcruntime140.dll"])
        self.assertEqual(report["required_exports"], len(self.amaze_exports()))

    def test_hash_bound_arch_sidecar_verification(self) -> None:
        data = make_pe(self.amaze_exports(), ["KERNEL32.dll"])
        (self.staged / pkg.AMAZE_DLL_NAME).write_bytes(data)
        sha = hashlib.sha256(data).hexdigest()
        sidecar = self.tmp / "igpu_amaze_debayer_cuda.arch.json"
        req = ["sm_61", "sm_75", "sm_86", "sm_89", "compute_89"]

        def write_sidecar(**overrides: object) -> None:
            payload: dict[str, object] = {
                "schema": "mlvapp.cuda-backend-architecture-sidecar.v1",
                "detector": "cuobjdump",
                "detectionReliable": True,
                "backend": {"fileName": pkg.AMAZE_DLL_NAME, "length": len(data), "sha256": sha},
                "elfTokens": ["sm_61", "sm_75", "sm_86", "sm_89"],
                "ptxTokens": ["compute_89"],
                "tokens": ["compute_89", "sm_61", "sm_75", "sm_86", "sm_89"],
            }
            payload.update(overrides)
            sidecar.write_text(json.dumps(payload), encoding="utf-8")

        # Missing sidecar -> refused
        with self.assertRaises(pkg.PackageError) as c1:
            pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME, arch_sidecar=sidecar, required_arches=req)
        self.assertEqual(c1.exception.tag, "arch-sidecar-missing")

        # Hash mismatch -> refused
        write_sidecar(backend={"fileName": pkg.AMAZE_DLL_NAME, "length": len(data), "sha256": "0" * 64})
        with self.assertRaises(pkg.PackageError) as c2:
            pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME, arch_sidecar=sidecar, required_arches=req)
        self.assertEqual(c2.exception.tag, "arch-sidecar-hash-mismatch")

        # Missing sm_61 SASS -> refused
        write_sidecar(elfTokens=["sm_75", "sm_86", "sm_89"], tokens=["compute_89", "sm_75", "sm_86", "sm_89"])
        with self.assertRaises(pkg.PackageError) as c3:
            pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME, arch_sidecar=sidecar, required_arches=req)
        self.assertEqual(c3.exception.tag, "arch-missing")
        self.assertIn("sm_61", c3.exception.detail)

        # Missing compute_89 PTX -> refused
        write_sidecar(ptxTokens=[], tokens=["sm_61", "sm_75", "sm_86", "sm_89"])
        with self.assertRaises(pkg.PackageError) as c4:
            pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME, arch_sidecar=sidecar, required_arches=req)
        self.assertEqual(c4.exception.tag, "arch-missing")
        self.assertIn("compute_89", c4.exception.detail)

        # Combined tokens without separate elfTokens/ptxTokens -> refused (no cubin vs PTX conflation)
        sidecar.write_text(json.dumps({
            "schema": "mlvapp.cuda-backend-architecture-sidecar.v1",
            "detector": "cuobjdump",
            "detectionReliable": True,
            "backend": {"fileName": pkg.AMAZE_DLL_NAME, "length": len(data), "sha256": sha},
            "tokens": ["compute_89", "sm_61", "sm_75", "sm_86", "sm_89"],
        }), encoding="utf-8")
        with self.assertRaises(pkg.PackageError) as c5:
            pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME, arch_sidecar=sidecar, required_arches=req)
        self.assertEqual(c5.exception.tag, "arch-sidecar-malformed")

        # Good hash + all 5 portable arches -> PASS
        write_sidecar()
        report = pkg.check_staged(self.staged, AMAZE_DEF_PATH, dll_name=pkg.AMAZE_DLL_NAME, arch_sidecar=sidecar, required_arches=req)
        self.assertEqual(report["arches"], ["compute_89", "sm_61", "sm_75", "sm_86", "sm_89"])

    def test_unknown_dll_name_is_refused(self) -> None:
        with self.assertRaises(pkg.PackageError) as caught:
            pkg.check_staged(self.staged, DEF_PATH, dll_name="unknown_cuda.dll")
        self.assertEqual(caught.exception.tag, "unknown-dll-name")

    def test_amaze_portable_arch_list_matches_recon_portable_arch_list(self) -> None:
        recon_text = (ROOT / "tools" / "gpu" / "backend" / "build-backend-dll.ps1").read_text(encoding="utf-8")
        amaze_text = (ROOT / "tools" / "gpu" / "backend" / "amaze-debayer-dll.ps1").read_text(encoding="utf-8")
        arch_re = re.compile(r"Equals\('portable'[^}]*?\$requestedArchitectures\s*=\s*@\(([^)]+)\)", re.DOTALL)
        recon_match = arch_re.search(recon_text)
        amaze_match = arch_re.search(amaze_text)
        self.assertIsNotNone(recon_match)
        self.assertIsNotNone(amaze_match)
        self.assertEqual(recon_match.group(1), amaze_match.group(1))
        for token in ("'sm_61'", "'sm_75'", "'sm_86'", "'sm_89'", "'compute_89'"):
            self.assertIn(token, amaze_match.group(1))

    def test_amaze_script_uses_unique_batch_cmd_v_off_and_vcvars_check(self) -> None:
        amaze_text = (ROOT / "tools" / "gpu" / "backend" / "amaze-debayer-dll.ps1").read_text(encoding="utf-8")
        self.assertIn('amaze_debayer_dll_$cmdId.cmd', amaze_text)
        self.assertIn('cmd /d /v:off /c', amaze_text)
        self.assertIn('VCVARS64_FAILED', amaze_text)
        self.assertIn("Assert-CmdSafeBuildPath -Value $cudaRoot -Label 'discovered CUDA toolkit root'", amaze_text)


@unittest.skipUnless(shutil.which("pwsh"), "needs PowerShell 7")
class AmazeBuildScriptCudaRootGuardTests(unittest.TestCase):
    """amaze-debayer-dll.ps1 applies the same -CudaRoot/-Dir cmd-expansion guard as build-backend-dll.ps1."""

    SCRIPT = ROOT / "tools" / "gpu" / "backend" / "amaze-debayer-dll.ps1"

    def run_script(self, *extra_args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(self.SCRIPT), *extra_args, "-SkipHarness"],
            capture_output=True, text=True, timeout=120, check=False,
        )

    def test_percent_bang_and_caret_in_cuda_root_are_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for leaf in ("CUDA%OS%v12.6", "CUDA!OS!v12.6", "CUDA^v12.6"):
                with self.subTest(leaf=leaf):
                    root = Path(tmp) / leaf
                    root.mkdir()
                    result = self.run_script("-CudaRoot", str(root))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("-CudaRoot must not contain", result.stdout + result.stderr)
            plain = Path(tmp) / "CUDAv12.6"
            plain.mkdir()
            result = self.run_script("-CudaRoot", str(plain))
            self.assertNotEqual(result.returncode, 0)
            self.assertNotIn("-CudaRoot must not contain", result.stdout + result.stderr)

    def test_percent_and_caret_in_dir_are_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for leaf in ("dir%OS%bad", "dir^bad"):
                with self.subTest(leaf=leaf):
                    d = Path(tmp) / leaf
                    d.mkdir()
                    result = self.run_script("-Dir", str(d))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("-Dir must not contain", result.stdout + result.stderr)

    def test_realistic_cuda126_cuobjdump_ptx_target_sm89_normalizes_to_compute89(self) -> None:
        # Real CUDA 12.6 cuobjdump --dump-ptx prints `arch = sm_89` and `.target sm_89` for compute_89 PTX.
        # Verify BOTH build-backend-dll.ps1 and amaze-debayer-dll.ps1 normalize PTX `.target sm_89` to `compute_89`
        # while keeping ELF cubin `sm_*` strictly separate from PTX `compute_*`.
        for script_name, fn_elf, fn_ptx in (
            ("amaze-debayer-dll.ps1", "Get-AmazeCudaArchTokensFromText", "Get-AmazeCudaPtxTokensFromText"),
            ("build-backend-dll.ps1", "Get-CudaArchitectureTokensFromText", "Get-CudaPtxArchitectureTokensFromText"),
        ):
            with self.subTest(script=script_name):
                text = (ROOT / "tools" / "gpu" / "backend" / script_name).read_text(encoding="utf-8")
                m_elf = re.search(rf"function {fn_elf}\s*\{{.*?\n\}}", text, re.S)
                m_ptx = re.search(rf"function {fn_ptx}\s*\{{.*?\n\}}", text, re.S)
                self.assertIsNotNone(m_elf)
                self.assertIsNotNone(m_ptx)
                ps = (
                    m_elf.group(0) + "\n" + m_ptx.group(0) + "\n"
                    "$elf = @(\n"
                    "  'ELF file    1: igpu_amaze_debayer_cuda.1.sm_61.cubin',\n"
                    "  'ELF file    2: igpu_amaze_debayer_cuda.2.sm_75.cubin',\n"
                    "  'ELF file    3: igpu_amaze_debayer_cuda.3.sm_86.cubin',\n"
                    "  'ELF file    4: igpu_amaze_debayer_cuda.4.sm_89.cubin'\n"
                    ")\n"
                    "$ptx = @(\n"
                    "  'Fatbin ptx code:',\n"
                    "  '================',\n"
                    "  'arch = sm_89',\n"
                    "  'code version = [8,5]',\n"
                    "  '.version 8.5',\n"
                    "  '.target sm_89',\n"
                    "  '.address_size 64'\n"
                    ")\n"
                    f"$e = @(({fn_elf} -Text $elf) | Where-Object {{ $_ -like 'sm_*' }})\n"
                    f"$p = @({fn_ptx} -Text $ptx)\n"
                    "Write-Output ('ELF=' + ($e -join ','))\n"
                    "Write-Output ('PTX=' + ($p -join ','))\n"
                )
                res = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True, text=True, timeout=60, check=False)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn("ELF=sm_61,sm_75,sm_86,sm_89", res.stdout)
                self.assertIn("PTX=compute_89", res.stdout)


if __name__ == "__main__":
    unittest.main()
