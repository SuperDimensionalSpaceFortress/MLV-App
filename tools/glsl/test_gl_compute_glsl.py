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
FIXTURES = g.REPO_ROOT / "tests" / "glsl" / "fixtures"
FIXTURE = FIXTURES / "amaze_k_tile_load_bayer16_ssbo_post_wb_pre_7f8741161.comp"
PROVENANCE = FIXTURE.with_name(FIXTURE.stem + ".provenance.json")
UNION_FIXTURE = FIXTURES / "amaze_k_tile_load_bayer16_ssbo_post_wb_union_mutant_9e08bee9a.comp"
UNION_PROVENANCE = UNION_FIXTURE.with_name(UNION_FIXTURE.stem + ".provenance.json")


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
        kernel = g.extract_legacy_kernel(legacy, "HDR", "kSrcA")
        self.assertEqual(kernel.text, "\n#version 430\n\nvoid main() {}\n")
        self.assertEqual(kernel.line_map(), {"header_cpp_line": 1, "header_newlines": 2, "body_cpp_line": 4})
        self.assertEqual(legacy.split("\n")[kernel.cpp_line(4) - 1], "void main() {}")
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


    def test_repo_sources_pass_the_lint(self) -> None:
        for kernel in g.extract_all(g.DEFAULT_AMAZE_CPP, g.DEFAULT_RECON_CPP):
            self.assertEqual(g.lint_source(kernel.text), [], kernel.name)

    def test_repo_sources_use_the_allowed_qualifier_forms(self) -> None:
        # The lint is only proven not to over-flag if master actually exercises both forms.
        texts = [k.text for k in g.extract_all(g.DEFAULT_AMAZE_CPP, g.DEFAULT_RECON_CPP)]
        self.assertTrue(any(re.search(r"layout\(std430\b", t) for t in texts))
        self.assertTrue(any(re.search(r"^shared \w+ \w+", t, re.M) for t in texts))


WORDS = ("packed", "std140", "std430", "row_major", "column_major", "shared")


def lint_words(source: str) -> list[tuple[int, str]]:
    return [(f.line, f.word) for f in g.lint_source(source)]


class LintTests(unittest.TestCase):
    def test_denylist_is_exactly_the_six_names(self) -> None:
        self.assertEqual(sorted(g.LINT_DENYLIST), sorted(WORDS))

    def test_qualifier_uses_are_not_flagged(self) -> None:
        source = (
            "#version 430\n"
            "layout(local_size_x = 256) in;\n"
            "layout(std430, binding = 0) coherent buffer A { float f[]; };\n"
            "layout(std140, binding = 1) uniform B { layout(row_major) mat4 m; layout(column_major) mat4 n; };\n"
            "layout(packed, binding = 2) uniform C { float c; };\n"
            "layout(shared) uniform D { float d; };\n"
            "layout(\n  std430,\n  binding = (1 + 2)\n) buffer E { uint e[]; };\n"
            "shared float tile[256];\n"
            "shared uint maps[TILE_HALF];\n"
            "shared\nuint split;\n"
            "shared highp float precise_tile[4];\n"
            "shared Foo foos[4];\n"
            "void main() { tile[0] = 1.0e-5; maps[0] = 0xffu; }\n"
        )
        self.assertEqual(lint_words(source), [])

    def test_each_name_as_a_declared_identifier_is_flagged(self) -> None:
        for word in WORDS:
            forms = {
                "variable": f"void main() {{ uint {word} = 1u; }}",
                "global": f"uint {word};",
                "array": f"shared uint {word}[4];",
                "parameter": f"uint f(uint {word}) {{ return 0u; }}",
                "function": f"uint {word}(uint x) {{ return x; }}",
                "struct": f"struct {word} {{ float x; }};",
                "member": f"struct S {{ float {word}; }};",
                "block member": f"layout(std430) buffer B {{ uint {word}[]; }};",
                "block instance": f"layout(std430) buffer B {{ uint x[]; }} {word};",
                "declarator list": f"float a, {word};",
                "member access": f"void main() {{ s.{word} = 1; }}",
            }
            for form, source in forms.items():
                with self.subTest(word=word, form=form):
                    self.assertEqual(lint_words(source), [(1, word)])

    def test_comments_are_ignored_and_lines_are_kept(self) -> None:
        source = (
            "// uint packed = 1u;\n"
            "/* float std430;\n"
            "   shared; row_major */ float ok;\n"
            "float a; // column_major\n"
            "uint packed = 2u; /* std140 */\n"
        )
        self.assertEqual(lint_words(source), [(5, "packed")])

    def test_line_continuation_is_spliced_like_the_preprocessor(self) -> None:
        self.assertEqual(lint_words("float ok;\nuint pac\\\nked = 1u;\nfloat b;\n"), [(2, "packed")])
        # A // comment continued onto the next line swallows it.
        self.assertEqual(lint_words("// note \\\nuint packed;\nfloat c;\n"), [])

    def test_directives(self) -> None:
        self.assertEqual(lint_words("#version 430\n#error packed layout\n#pragma std430\nfloat x;\n"), [])
        self.assertEqual(lint_words("#define packed 1\n"), [(1, "packed")])
        self.assertEqual(lint_words("#define DECL uint std430;\n"), [(1, "std430")])
        self.assertEqual(lint_words("#define LDS layout(std430) buffer\n"), [])
        # A #define is its own span: `shared` at its end is not paired with the next line.
        self.assertEqual(lint_words("#define X shared\nfloat y;\n"), [(1, "shared")])

    def test_longer_identifiers_and_numbers_are_not_flagged(self) -> None:
        self.assertEqual(lint_words("uint packedPair; float std430x; int shared_count; float e = 1e5;\n"), [])

    def test_unclosed_comment_or_layout_fails_closed(self) -> None:
        with self.assertRaisesRegex(g.ExtractError, "never closed"):
            g.lint_source("float a; /* packed\n")
        with self.assertRaisesRegex(g.ExtractError, "layout\\( is never closed"):
            g.lint_source("layout(std430, binding = 0 buffer B { uint packed[]; };\n")


class CompileControlTests(unittest.TestCase):
    def test_only_a_quoted_union_error_passes(self) -> None:
        self.assertTrue(g.compile_control_verdict(2, "x.comp\nERROR: 0:196: 'union' : Reserved word.\n")[0])
        cases = {
            "compiled": (0, ""),
            "crashed": (-11, "ERROR: 0:1: 'union' : Reserved word."),
            "other error": (2, "ERROR: 0:3: 'foo' : undeclared identifier"),
            "path only": (2, "union_mutant.comp\nERROR: 0:3: 'foo' : syntax error\nERROR: union_mutant.comp:1: x"),
            "warning": (2, "WARNING: 0:1: 'union' : something"),
        }
        for label, (code, log) in cases.items():
            with self.subTest(label):
                self.assertFalse(g.compile_control_verdict(code, log)[0])


class FixtureTests(unittest.TestCase):
    def test_fixture_matches_provenance_and_uses_packed(self) -> None:
        provenance = json.loads(PROVENANCE.read_text(encoding="utf-8"))
        data = FIXTURE.read_bytes()
        self.assertEqual(hashlib.sha256(data).hexdigest(), provenance["sha256"])
        self.assertEqual(len(data), provenance["bytes"])
        self.assertTrue(data.startswith(b"\n#version 430\n"))
        self.assertRegex(data.decode("utf-8"), re.compile(r"\bpacked\b"))

    def test_packed_fixture_fails_the_lint_at_its_mapped_cpp_lines(self) -> None:
        label, line_map = g.load_line_map(FIXTURE)
        self.assertEqual(label, "platform/qt/GpuGlComputeAmaze.cpp@7f8741161^")
        found = g.lint_source(FIXTURE.read_text(encoding="utf-8"))
        self.assertEqual({f.word for f in found}, {"packed"})
        # r1 located the declaration and its one use at lines 259-260 of that revision.
        self.assertEqual([g._map(line_map, f.line) for f in found], [259, 260])
        self.assertTrue(found[0].text.startswith("uint packed = "), found[0].text)

    def test_union_fixture_is_the_master_kernel_with_one_rename(self) -> None:
        provenance = json.loads(UNION_PROVENANCE.read_text(encoding="utf-8"))
        data = UNION_FIXTURE.read_bytes()
        self.assertEqual(hashlib.sha256(data).hexdigest(), provenance["sha256"])
        self.assertEqual(len(data), provenance["bytes"])
        self.assertTrue(data.startswith(b"\n#version 430\n"))
        text = data.decode("utf-8")
        self.assertEqual(len(re.findall(r"\bunion\b", text)), provenance["mutation"]["occurrences"])
        restored, count = g.rename_identifier(text, "union", "packedPair")
        self.assertEqual(count, 2)
        self.assertEqual(hashlib.sha256(restored.encode("utf-8")).hexdigest(), provenance["source_kernel_sha256"])
        # The glslang control must not also trip the lint, so each check is proven by its own control.
        self.assertEqual(g.lint_source(text), [])
        label, line_map = g.load_line_map(UNION_FIXTURE)
        self.assertEqual(label, "platform/qt/GpuGlComputeAmaze.cpp@9e08bee9a7bdd256974464e5ca98c40ac58872f6")
        self.assertEqual(text.split("\n")[195].strip(), "uint union = inBayer16[uint(srcIdx) >> 1u];")
        self.assertEqual(g._map(line_map, 196), 312)

    def test_a_control_without_a_line_map_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / "x.comp"
            fixture.write_bytes(b"\n#version 430\nuint packed;\n")
            with self.assertRaisesRegex(g.ExtractError, "no usable line_map"):
                g.load_line_map(fixture)
            fixture.with_name("x.provenance.json").write_text('{"source_path": "a", "source_revision": "b"}')
            with self.assertRaisesRegex(g.ExtractError, "no usable line_map"):
                g.load_line_map(fixture)

    def test_rename_refuses_absent_or_colliding_names(self) -> None:
        with self.assertRaisesRegex(g.ExtractError, "does not occur"):
            g.rename_identifier("uint a;", "b", "union")
        with self.assertRaisesRegex(g.ExtractError, "already occurs"):
            g.rename_identifier("uint a; uint union;", "a", "union")


class CliTests(unittest.TestCase):
    def test_lint_cli_is_green_on_master_and_red_on_the_control(self) -> None:
        import contextlib
        import io

        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = g.main(["lint", "--negative-control", str(FIXTURE)])
        self.assertEqual(code, 0, out.getvalue())
        self.assertIn("47 kernels, 0 failure(s)", out.getvalue())
        self.assertRegex(out.getvalue(), r"NEGATIVE CONTROL OK: .* -> platform/qt/GpuGlComputeAmaze\.cpp@7f8741161\^:259: 'packed'")

        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = g.main(["lint", "--negative-control", str(UNION_FIXTURE)])
        self.assertEqual(code, 1, out.getvalue())
        self.assertIn("passed the lint", out.getvalue())


if __name__ == "__main__":
    unittest.main()
