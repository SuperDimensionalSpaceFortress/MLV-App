"""Unit tests for tools.glsl.gl_compute_glsl (stdlib only, no glslang needed)."""

from __future__ import annotations

import hashlib
import json
import re
import tempfile
import unittest
from pathlib import Path

from tools.glsl import gl_compute_glsl as g

UNIT = g.Unit("test", "kGlslTestCommonHeader", 2)
FIXTURE = g.REPO_ROOT / "tests" / "glsl" / "fixtures" / "amaze_k_tile_load_bayer16_ssbo_post_wb_pre_7f8741161.comp"
PROVENANCE = FIXTURE.with_name(FIXTURE.stem + ".provenance.json")


def snippet(
    *,
    table: str = '        { "k_a", kSrcA },\n        { "k_b", kSrcB }\n',
    extra: str = "",
    compose: str = "            out.push_back(std::string(kGlslTestCommonHeader) + body.source);\n",
) -> str:
    return (
        'const char kGlslTestCommonHeader[] = R"GLSL(\n#version 430\n#define X 1\n)GLSL";\n\n'
        'const char *kSrcA = R"GLSL(\nvoid main() { int a = X; }\n)GLSL";\n'
        'const char *kSrcB = R"GLSL(\nvoid main() { int b = X; }\n)GLSL";\n'
        + extra
        + "const std::vector<ShaderSpec> &shaderSpecs()\n{\n"
        "    static const ShaderSpec bodies[] = {\n" + table + "    };\n"
        "        for (const ShaderSpec &body : bodies)\n        {\n" + compose + "        }\n"
        "            out.push_back({ bodies[i].name, sources[i].c_str() });\n}\n"
    )


class SyntheticTests(unittest.TestCase):
    def extract(self, text: str) -> list[g.Kernel]:
        return g.extract_unit(text, UNIT, "t.cpp")

    def assert_refused(self, text: str, pattern: str) -> None:
        with self.assertRaisesRegex(g.ExtractError, pattern):
            self.extract(text)

    def test_composition_is_header_then_body_in_table_order(self) -> None:
        kernels = self.extract(snippet(table='        { "k_b", kSrcB },\n        { "k_a", kSrcA }\n'))
        self.assertEqual([k.name for k in kernels], ["k_b", "k_a"])
        self.assertEqual(kernels[1].text, "\n#version 430\n#define X 1\n\nvoid main() { int a = X; }\n")

    def test_cpp_line_mapping(self) -> None:
        kernel = self.extract(snippet())[0]
        cpp = snippet().split("\n")
        self.assertEqual(cpp[kernel.cpp_line(2) - 1], "#version 430")
        self.assertEqual(cpp[kernel.cpp_line(5) - 1], "void main() { int a = X; }")

    def test_crlf_is_normalized_to_lf(self) -> None:
        kernels = self.extract(snippet().replace("\n", "\r\n"))
        self.assertNotIn("\r", kernels[0].text)
        self.assertEqual(kernels, self.extract(snippet()))

    def test_orphan_body_is_refused(self) -> None:
        self.assert_refused(snippet(table='        { "k_a", kSrcA }\n'), "referenced by no table entry: kSrcB")

    def test_undefined_reference_is_refused(self) -> None:
        table = '        { "k_a", kSrcA },\n        { "k_b", kSrcB },\n        { "k_c", kSrcC }\n'
        self.assert_refused(snippet(table=table), "undefined identifier kSrcC")

    def test_duplicate_name_is_refused(self) -> None:
        self.assert_refused(snippet(table='        { "k_a", kSrcA },\n        { "k_a", kSrcB }\n'), "duplicated")

    def test_foreign_delimiter_is_refused(self) -> None:
        self.assert_refused(snippet(extra='const char *kOther = R"x(\nhi\n)x";\n'), "delimiter 'x'")
        self.assert_refused(snippet(extra='const char *kOther = R"(\nhi\n)";\n'), "delimiter ''")

    def test_unbound_raw_string_is_refused(self) -> None:
        self.assert_refused(snippet(extra='#define MACRO R"GLSL(\nhi\n)GLSL"\n'), "not bound")

    def test_changed_composition_line_is_refused(self) -> None:
        changed = "            out.push_back(std::string(kGlslTestCommonHeader) + \"\\n\" + body.source);\n"
        self.assert_refused(snippet(compose=changed), "composition line")
        self.assert_refused(snippet(compose=""), "composition line")

    def test_count_mismatch_is_refused(self) -> None:
        with self.assertRaisesRegex(g.ExtractError, "2 test kernels, expected 3"):
            g.extract_unit(snippet(), g.Unit("test", "kGlslTestCommonHeader", 3), "t.cpp")

    def test_missing_leading_version_is_refused(self) -> None:
        self.assert_refused(snippet().replace("(\n#version 430", "(#version 430", 1), "does not start with")

    def test_legacy_macro_layout_composes_header_then_body(self) -> None:
        legacy = (
            '#define HDR R"GLSL(\n#version 430\n)GLSL"\n'
            'const char *kSrcA = HDR R"GLSL(\nvoid main() {}\n)GLSL";\n'
        )
        self.assertEqual(g.extract_legacy_kernel(legacy, "HDR", "kSrcA"), "\n#version 430\n\nvoid main() {}\n")
        with self.assertRaises(g.ExtractError):
            g.extract_legacy_kernel(legacy, "HDR", "kSrcB")

    def test_out_dir_must_be_empty(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / "stale.comp").write_bytes(b"x")
            with self.assertRaisesRegex(g.ExtractError, "not empty"):
                g.write_kernels(self.extract(snippet()), out)


class RealFileTests(unittest.TestCase):
    def test_repo_sources_extract_28_and_19_unique_kernels(self) -> None:
        kernels = g.extract_all(g.DEFAULT_AMAZE_CPP, g.DEFAULT_RECON_CPP)
        amaze = [k for k in kernels if k.source.endswith("GpuGlComputeAmaze.cpp")]
        recon = [k for k in kernels if k.source.endswith("GpuGlComputeRecon.cpp")]
        self.assertEqual((len(amaze), len(recon)), (28, 19))
        self.assertEqual(len({k.name for k in kernels}), 47)
        for kernel in kernels:
            self.assertTrue(kernel.text.startswith("\n#version 430\n"), kernel.name)

    def test_written_bytes_match_the_manifest(self) -> None:
        kernels = g.extract_all(g.DEFAULT_AMAZE_CPP, g.DEFAULT_RECON_CPP)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "glsl"
            g.write_kernels(kernels, out)
            manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))["kernels"]
            self.assertEqual(len(manifest), 47)
            for entry in manifest:
                data = (out / f"{entry['name']}.comp").read_bytes()
                self.assertNotIn(b"\r", data)
                self.assertEqual(hashlib.sha256(data).hexdigest(), entry["sha256"])


class FixtureTests(unittest.TestCase):
    def test_fixture_matches_provenance_and_uses_packed(self) -> None:
        provenance = json.loads(PROVENANCE.read_text(encoding="utf-8"))
        data = FIXTURE.read_bytes()
        self.assertEqual(hashlib.sha256(data).hexdigest(), provenance["sha256"])
        self.assertEqual(len(data), provenance["bytes"])
        self.assertTrue(data.startswith(b"\n#version 430\n"))
        self.assertRegex(data.decode("utf-8"), re.compile(r"\bpacked\b"))


if __name__ == "__main__":
    unittest.main()
