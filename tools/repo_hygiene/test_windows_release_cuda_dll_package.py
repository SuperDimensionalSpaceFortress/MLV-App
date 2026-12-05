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
import random
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.release import windows_cuda_dll_package as pkg

ROOT = Path(__file__).resolve().parents[2]
DEF_PATH = ROOT / "tools" / "gpu" / "backend" / "igpu_recon_cuda.def"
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
) -> bytes:
    """A minimal PE32+ image: one section holding code, the export and the import directories.

    An import is a DLL name or a (DLL name, [symbol, ...]) pair; symbols become hint/name thunks.
    """
    body = bytearray()

    def put(blob: bytes, align: int = 4) -> int:
        while len(body) % align:
            body.append(0)
        at = len(body)
        body.extend(blob)
        return SECTION_RVA + at

    def string(text: str) -> int:
        return put(text.encode("ascii") + b"\0", 1)

    def thunks(symbols: list[str], va: bool = False) -> int:
        if not symbols:
            return 0
        rvas = [put(struct.pack("<H", 0) + symbol.encode("ascii") + b"\0", 2) for symbol in symbols]
        table = put(b"".join(struct.pack("<Q", rva) for rva in rvas) + b"\0" * 8, 8)
        return image_base + table if va else table

    def split(entry) -> tuple[str, list[str]]:
        return (entry, []) if isinstance(entry, str) else (entry[0], list(entry[1]))

    code = put(b"\xc3" * 16)
    export_rva = export_size = 0
    if exports:
        name_rvas = [string(name) for name in exports]
        names_table = put(b"".join(struct.pack("<I", rva) for rva in name_rvas))
        if export_tables:
            functions = put(b"".join(struct.pack("<I", code) for _ in exports))
            ordinals = put(b"".join(struct.pack("<H", index) for index in range(len(exports))), 2)
        else:
            functions = ordinals = 0
        export_rva = put(struct.pack("<IIHHIIIIIII", 0, 0, 0, 0, string("igpu_recon_cuda.dll"), 1, len(exports), len(exports), functions, names_table, ordinals))
        export_size = 40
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

    directories = [(0, 0)] * 16
    directories[0] = (export_rva, export_size)
    directories[1] = (import_rva, import_size)
    directories[13] = (delay_rva, delay_size)
    optional = bytearray(240)
    struct.pack_into("<H", optional, 0, magic)
    struct.pack_into("<Q", optional, 24, image_base)
    struct.pack_into("<II", optional, 32, 0x1000, 0x200)
    struct.pack_into("<I", optional, 108, 16)
    for index, (rva, size) in enumerate(directories):
        struct.pack_into("<II", optional, 112 + index * 8, rva, size)
    characteristics = 0x0022 | (0x2000 if dll else 0)
    coff = struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, len(optional), characteristics)
    section = struct.pack("<8sIIIIIIHHI", b".rdata", len(body), SECTION_RVA, len(body), SECTION_RAW, 0, 0, 0, 0, 0x60000020)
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


class ParserNeverCrashesTests(unittest.TestCase):
    """Property: any prefix or byte-flipped variant of a good image is OK or a typed refusal."""

    def outcome(self, data: bytes) -> str:
        try:
            image = pkg.PeImage(data, "fuzz")
            image.exports()
            image.imports()
        except pkg.PackageError as exc:
            return exc.tag
        return "ok"

    def good(self) -> bytes:
        return make_pe(def_exports(), ["KERNEL32.dll", ("VCRUNTIME140.dll", ["memcpy", "memset"])], [("nvcuda.dll", ["cuInit"])])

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


if __name__ == "__main__":
    unittest.main()
