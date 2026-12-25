"""Unit tests for tools.glsl.gl_compute_glsl (stdlib only, no glslang needed)."""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.glsl import gl_compute_glsl as g

UNIT = g.Unit("test", "kGlslTestCommonHeader", 2, "GpuGlComputeTest")
FIXTURES = g.REPO_ROOT / "tests" / "glsl" / "fixtures"
FIXTURE = FIXTURES / "amaze_k_tile_load_bayer16_ssbo_post_wb_pre_7f8741161.comp"
PROVENANCE = FIXTURE.with_name(FIXTURE.stem + ".provenance.json")
UNION_FIXTURE = FIXTURES / "amaze_k_tile_load_bayer16_ssbo_post_wb_union_mutant_9e08bee9a.comp"
UNION_PROVENANCE = UNION_FIXTURE.with_name(UNION_FIXTURE.stem + ".provenance.json")
WORKFLOW = g.REPO_ROOT / ".github" / "workflows" / "tests.yml"
COMPOSE = "out.push_back(std::string(kGlslTestCommonHeader) + body.source);"


def snippet(
    *,
    table: str = '        { "k_a", kSrcA },\n        { "k_b", kSrcB }\n',
    extra: str = "",
    compose: str = COMPOSE,
    after_loop: str = "",
    body_b_closer: str = ')GLSL";',
    header_tail: str = "#define X 1\n",
) -> str:
    """A .cpp with the real shaderSpecs() shape (the tool pins it token for token)."""
    return (
        'const char kGlslTestCommonHeader[] = R"GLSL(\n#version 430\n' + header_tail + ')GLSL";\n\n'
        'const char *kSrcA = R"GLSL(\nvoid main() { int a = X; }\n)GLSL";\n'
        'const char *kSrcB = R"GLSL(\nvoid main() { int b = X; }\n' + body_b_closer + "\n"
        + extra
        + "const std::vector<GpuGlComputeTest::ShaderSpec> &GpuGlComputeTest::shaderSpecs()\n{\n"
        "    static const ShaderSpec bodies[] = {\n" + table + "    };\n"
        "    // each full source is the common header followed by its body\n"
        "    static const std::vector<std::string> sources = []()\n    {\n"
        "        std::vector<std::string> out;\n"
        "        for (const ShaderSpec &body : bodies)\n        {\n"
        "            " + compose + "\n"
        "        }\n" + after_loop + "        return out;\n    }();\n"
        "    static const std::vector<ShaderSpec> specs = []()\n    {\n"
        "        std::vector<ShaderSpec> out;\n"
        "        for (size_t i = 0; i < sources.size(); ++i)\n        {\n"
        "            out.push_back({ bodies[i].name, sources[i].c_str() });\n"
        "        }\n        return out;\n    }();\n    return specs;\n}\n"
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

    def test_table_entries_must_be_comma_separated(self) -> None:
        # Adversary A11: entries with no comma between them are not a valid initializer list.
        self.assert_refused(snippet(table='        { "k_a", kSrcA } { "k_b", kSrcB }\n'), "comma-separated")
        self.assert_refused(snippet(table='        { "k_a", kSrcA },, { "k_b", kSrcB }\n'), "comma-separated")
        self.assertEqual(len(self.extract(snippet(table='        { "k_a", kSrcA }, { "k_b", kSrcB },\n'))), 2)

    def test_foreign_delimiter_is_refused(self) -> None:
        self.assert_refused(snippet(extra='const char *kOther = R"x(\nhi\n)x";\n'), "delimiter 'x'")
        self.assert_refused(snippet(extra='const char *kOther = R"(\nhi\n)";\n'), "delimiter ''")

    def test_unbound_raw_string_is_refused(self) -> None:
        self.assert_refused(snippet(extra='#define MACRO R"GLSL(\nhi\n)GLSL"\n'), "not bound")

    def test_a_literal_concatenated_after_a_closer_is_refused(self) -> None:
        # Adversary A1: `)GLSL" "more";` makes the C++ compiler append "more" to what the driver gets.
        self.assert_refused(snippet(body_b_closer=')GLSL" "\\n#error offline_missed\\n";'), "concatenated")
        self.assert_refused(snippet(body_b_closer=')GLSL"'), "concatenated")  # literal on the next line
        header = snippet().replace(')GLSL";\n\nconst char *kSrcA', ')GLSL" "x";\n\nconst char *kSrcA', 1)
        self.assert_refused(header, "concatenated")
        self.assertEqual(len(self.extract(snippet(body_b_closer=')GLSL"; // trailing comment'))), 2)
        legacy = (
            '#define HDR R"GLSL(\n#version 430\n)GLSL" "x"\n'
            'const char *kSrcA = HDR R"GLSL(\nvoid main() {}\n)GLSL";\n'
        )
        with self.assertRaisesRegex(g.ExtractError, "concatenated"):
            g.extract_legacy_kernel(legacy, "HDR", "kSrcA")

    def test_any_change_to_the_composition_is_refused(self) -> None:
        # Adversary A2: an extra statement after the push keeps the four old lines but changes the bytes.
        appended = '        out.back().append("\\n#error offline_missed\\n");\n'
        self.assert_refused(snippet(after_loop=appended), "composition differs")
        self.assert_refused(snippet(compose='out.push_back(std::string(kGlslTestCommonHeader) + "\\n" + body.source);'), "composition differs")
        self.assert_refused(snippet(compose=""), "composition differs")
        self.assert_refused(snippet().replace("bodies[i].name, sources[i]", "bodies[i].name, sources[0]"), "composition differs")
        self.assert_refused(snippet().replace("    return specs;\n}", "    return specs;\n    foo();\n}"), "composition differs")
        self.assert_refused(snippet().replace("GpuGlComputeTest::shaderSpecs()", "Other::shaderSpecs()"), "shaderSpecs")
        self.assert_refused(snippet().replace("shaderSpecs()\n{\n", "shaderSpecs()\n{\n    prepare();\n"), "must open with")

    def test_a_body_swapped_outside_the_pinned_lines_is_refused(self) -> None:
        # Adversary pass 2 A1: a C++ macro or an assignment can swap what a table entry points at.
        runtime = 'const char *kRuntimeOnly = "\\n#error runtime_only\\n";\n'
        self.assert_refused(snippet(extra=runtime + "#define kSrcA kRuntimeOnly\n"), "kSrcA")
        self.assert_refused(snippet(extra="void f() { kSrcA = kSrcB; }\n"), "kSrcA is named 3 times")
        self.assert_refused(snippet(extra="#undef kGlslTestCommonHeader\n"), "kGlslTestCommonHeader is named 3 times")
        self.assert_refused(snippet(extra="#define push_back(x) push_back(x)\n"), "#define/#undef of push_back")
        with self.assertRaisesRegex(g.ExtractError, "h.h:3: #define/#undef of bodies"):
            g.extract_unit(snippet(), UNIT, "t.cpp", foreign_macros={"bodies": (Path("h.h"), 3)})
        # A macro unrelated to the composition is fine, and so is a raw string inside a comment (A13).
        self.assertEqual(len(self.extract(snippet(extra='#define UNRELATED 1\n// doc: R"x(note)x"\n/* R"y(z)y" */\n'))), 2)

    def test_the_consumer_loop_and_context_handoff_are_pinned(self) -> None:
        recon = g.CONSUMERS["recon"]
        code = "void f() {\n" + recon + "\n}\nconst std::vector<X> &X::shaderSpecs();\n"
        self.assertIn("compileComputeProgram", g._check_consumer(code, g.lex_cpp(code).code, recon, "r.cpp"))
        for label, changed in {
            "argument": code.replace("source, &log", 'source + 1, &log'),
            "swap": code.replace("const char *source = spec.source;", 'const char *source = spec.source; source = "x";'),
            "second call": code + "void g() { ctx.compileComputeProgram(a, b, c); }\n",
        }.items():
            with self.subTest(label):
                with self.assertRaises(g.ExtractError):
                    g._check_consumer(changed, g.lex_cpp(changed).code, recon, "r.cpp")
        context = "GLuint C::compileComputeProgram(const QString &k, const char *glslSource, QString *l)\n{\n    " + g.CONTEXT_HANDOFF + "\n}\n"
        g.check_context_handoff(context, "c.cpp")
        for label, changed in {
            "reassigned": context.replace("{\n", '{\n    glslSource = "x";\n', 1),
            "advanced": context.replace("{\n", "{\n    ++glslSource;\n", 1),
            "other pointer": context.replace("&srcPtr, nullptr", "&other, nullptr"),
            "second upload": context.replace("}\n", "    m_gl->glShaderSource(shader, 1, &x, nullptr);\n}\n"),
        }.items():
            with self.subTest(label):
                with self.assertRaises(g.ExtractError):
                    g.check_context_handoff(changed, "c.cpp")

    def test_count_mismatch_is_refused(self) -> None:
        with self.assertRaisesRegex(g.ExtractError, "2 test kernels, expected 3"):
            g.extract_unit(snippet(), g.Unit("test", "kGlslTestCommonHeader", 3, "GpuGlComputeTest"), "t.cpp")

    def test_missing_leading_version_is_refused(self) -> None:
        self.assert_refused(snippet().replace("(\n#version 430", "(#version 430", 1), "does not start with")

    def test_header_must_end_with_a_newline(self) -> None:
        # Adversary A8: otherwise one composed line spans header and body and maps to the wrong .cpp line.
        self.assert_refused(snippet(header_tail="#define X 1\nuint packed;"), "end with a newline")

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


class OutputTests(unittest.TestCase):
    def kernels(self) -> list[g.Kernel]:
        return g.extract_unit(snippet(), UNIT, "t.cpp")

    def test_out_dir_must_be_empty(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / "stale.comp").write_bytes(b"x")
            with self.assertRaisesRegex(g.ExtractError, "not an empty directory"):
                g.write_kernels(self.kernels(), out)

    def test_a_failed_write_leaves_nothing_and_a_retry_succeeds(self) -> None:
        # Adversary A6: a PermissionError mid-way used to escape uncaught and leave a partial set.
        real = Path.write_bytes
        calls = {"n": 0}

        def flaky(path: Path, data: bytes) -> int:
            calls["n"] += 1
            if calls["n"] == 2:
                raise PermissionError("denied")
            return real(path, data)

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "shaders"
            with mock.patch.object(Path, "write_bytes", flaky):
                with self.assertRaisesRegex(g.ExtractError, "cannot write .*denied"):
                    g.write_kernels(self.kernels(), out)
            self.assertFalse(out.exists())
            self.assertEqual(list(Path(tmp).iterdir()), [])
            paths = g.write_kernels(self.kernels(), out)
            self.assertEqual(sorted(p.name for p in out.iterdir()), ["k_a.comp", "k_b.comp", "manifest.json"])
            self.assertEqual(paths, [out / "k_a.comp", out / "k_b.comp"])

    def test_a_staging_dir_that_cannot_be_removed_is_reported(self) -> None:
        # Adversary pass 2 A11: name the leftover instead of failing silently.
        with tempfile.TemporaryDirectory() as tmp:
            with mock.patch.object(Path, "write_bytes", side_effect=PermissionError("denied")), mock.patch.object(g.shutil, "rmtree"):
                with self.assertRaisesRegex(g.ExtractError, "staging dir .* could not be removed"):
                    g.write_kernels(self.kernels(), Path(tmp) / "out")

    def test_check_refuses_a_missing_compiler_before_writing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "glsl"
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                code = g.main(
                    ["check", "--glslang", str(Path(tmp) / "no-such-glslang"), "--negative-control", str(UNION_FIXTURE), "--out-dir", str(out)]
                )
            self.assertEqual(code, 2, err.getvalue())
            self.assertFalse(out.exists())

    def test_an_os_error_in_the_cli_exits_2(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            err = io.StringIO()
            with mock.patch.object(Path, "write_bytes", side_effect=PermissionError("denied")):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                    code = g.main(["extract", "--out-dir", str(Path(tmp) / "x")])
            self.assertEqual(code, 2)
            self.assertIn("denied", err.getvalue())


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
        self.assertTrue(any(re.search(r"^#define \w+\(\w+\) ", t, re.M) for t in texts))  # function-like macros

    def test_a_packed_mutant_of_master_is_flagged_at_its_cpp_lines(self) -> None:
        amaze = [k for k in g.extract_all(g.DEFAULT_AMAZE_CPP, g.DEFAULT_RECON_CPP) if k.name == "k_tile_load_bayer16_ssbo_post_wb"][0]
        mutant, count = g.rename_identifier(amaze.text, "packedPair", "packed")
        self.assertEqual(count, 2)
        cpp = g.DEFAULT_AMAZE_CPP.read_text(encoding="utf-8").replace("\r\n", "\n").split("\n")
        for finding in g.lint_source(mutant):
            self.assertIn("packedPair", cpp[amaze.cpp_line(finding.line) - 1])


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

    def test_directives_that_declare_nothing_are_skipped(self) -> None:
        self.assertEqual(lint_words("#version 430\n#error packed layout\n#pragma std430\n#extension GL_X : enable\nfloat x;\n"), [])
        with self.assertRaisesRegex(g.ExtractError, "unknown directive #include"):
            g.lint_source("#include packed\n")

    def test_macros_are_expanded_before_the_lint(self) -> None:
        # Adversary A3: a name built by token pasting is what the driver parses.
        self.assertEqual(lint_words("#define JOIN(a, b) a ## b\nuint JOIN(pac, ked) = 1u;\n"), [(2, "packed")])
        self.assertEqual(lint_words("#define CAT packed ## Pair\nuint CAT = 1u;\n"), [])
        self.assertEqual(lint_words("#define P packed\nuint P;\n"), [(2, "packed")])
        self.assertEqual(lint_words("#define NAME(x) x\n#define DECL(t) t NAME(std430);\nDECL(uint)\n"), [(3, "std430")])
        found = g.lint_source("#define JOIN(a, b) a ## b\nuint JOIN(pac, ked) = 1u;\n")
        self.assertEqual(found[0].via, "JOIN")
        # A macro that is never used never reaches the parser.
        self.assertEqual(lint_words("#define DECL uint std430;\nfloat x;\n"), [])
        # A macro named after a qualifier is a declared name.
        self.assertEqual(lint_words("#define packed 1\n"), [(1, "packed")])
        # Recursion stops the way the preprocessor stops it.
        self.assertEqual(lint_words("#define A A packed\nuint A;\n"), [(2, "packed")])

    def test_qualifiers_behind_macros_and_directives_are_not_flagged(self) -> None:
        # Adversary A4: `shared` from a macro is still followed by its type once expanded.
        self.assertEqual(lint_words("#define SCRATCH shared\nSCRATCH uint slot[4];\n"), [])
        self.assertEqual(lint_words("#define LDS layout(std430) buffer\nLDS B { uint b[]; };\n"), [])
        self.assertEqual(lint_words("layout(\n#define Q 1\nstd430, binding = Q) buffer B { uint b[]; };\n"), [])
        self.assertEqual(lint_words("#define F0(idx) f0[int(gl_GlobalInvocationID.z) * 4 + (idx)]\nvoid main() { F0(1) = 2.0; }\n"), [])

    def test_inactive_branches_are_dropped(self) -> None:
        self.assertEqual(lint_words("#if 0\nuint packed;\n#endif\n"), [])
        self.assertEqual(lint_words("#if 1\nfloat a;\n#else\nuint packed;\n#endif\n"), [])
        self.assertEqual(lint_words("#if 0\nfloat a;\n#elif 2 > 1 && defined(X) == 0\nuint packed;\n#endif\n"), [(4, "packed")])
        self.assertEqual(lint_words("#ifdef X\nuint packed;\n#endif\n"), [])
        self.assertEqual(lint_words("#define X\n#ifdef X\nuint packed;\n#endif\n"), [(3, "packed")])
        self.assertEqual(lint_words("#ifndef X\nuint packed;\n#endif\n"), [(2, "packed")])
        self.assertEqual(lint_words("#if __VERSION__ >= 430\nuint std140;\n#endif\n"), [(2, "std140")])
        self.assertEqual(lint_words("#if 0\n#if 1\nuint packed;\n#endif\n#else\nfloat ok;\n#endif\n"), [])
        self.assertEqual(lint_words("#define N 3\n#if (N * 2) % 4 == 2 && !(N < 0)\nuint row_major;\n#endif\n"), [(3, "row_major")])
        self.assertEqual(lint_words("#if 0\n#define packed 1\n#endif\n"), [])

    def test_unmodeled_preprocessing_fails_closed(self) -> None:
        cases = {
            "undefined identifier": "#if UNKNOWN\n#endif\n",
            "unclosed if": "#if 1\nfloat a;\n",
            "endif without if": "#endif\n",
            "else after else": "#if 1\n#else\n#else\n#endif\n",
            "division by zero": "#if 1 / 0\n#endif\n",
            "float in if": "#if 1.5\n#endif\n",
            "unclosed arguments": "#define F(x) x\nuint F(packed;\n",
            "argument count": "#define F(x, y) x\nuint F(a);\n",
            "paste at edge": "#define P ## a\nuint P;\n",
            "bad paste": "#define P(a) a ## +\nuint P(x);\n",
            "invocation across a directive": "#define F(x) x\nuint F\n#define G 1\n(a);\n",
            "unclosed comment": "float a; /* packed\n",
            "unclosed layout": "layout(std430, binding = 0 buffer B { uint packed[]; };\n",
        }
        for label, source in cases.items():
            with self.subTest(label):
                with self.assertRaises(g.ExtractError):
                    g.lint_source(source)

    def test_predefined_macros_and_line_directives_follow_glsl(self) -> None:
        # Adversary pass 2 A2: __LINE__ is predefined, and #line moves __LINE__ and __FILE__.
        self.assertEqual(lint_words("#ifdef __LINE__\nuint packed;\n#endif\n"), [(2, "packed")])
        self.assertEqual(lint_words("#if defined(__LINE__)\nuint packed;\n#endif\n"), [(2, "packed")])
        self.assertEqual(lint_words("#line 200 7\n#if __LINE__ >= 200 && __FILE__ == 7\nuint packed;\n#endif\n"), [(3, "packed")])
        self.assertEqual(lint_words("#if __LINE__ == 1\nuint packed;\n#endif\n"), [(2, "packed")])
        self.assertEqual(lint_words("#ifdef GL_ES\nuint packed;\n#endif\n"), [])
        self.assertEqual(lint_words("#if __VERSION__ == 430 && GL_core_profile\nuint std430;\n#endif\n"), [(2, "std430")])
        cases = {
            "driver extension macro": "#ifdef GL_ARB_compute_shader\nuint packed;\n#endif\n",
            "driver macro in defined()": "#if defined(GL_NV_gpu_shader5)\n#endif\n",
            "reserved #define": "#define GL_FOO 1\n",
            "double underscore #define": "#define A__B 1\n",
            "reserved #undef": "#undef __LINE__\n",
            "bad #line": "#line x\n",
        }
        for label, source in cases.items():
            with self.subTest(label):
                with self.assertRaises(g.ExtractError):
                    g.lint_source(source)

    def test_a_macro_name_left_before_a_directive_refuses(self) -> None:
        # Adversary pass 2 A14: an object-like macro that expands to a function-like macro name
        # right before a directive could be invoked by the `(` after it.
        with self.assertRaisesRegex(g.ExtractError, "directive interrupts"):
            g.lint_source("#define F(x) packed\n#define A F\nuint A\n#define G 1\n(0);\n")
        # At the very end of the source there is nothing left to invoke it.
        self.assertEqual(lint_words("#define F(x) packed\nuint F"), [])

    def test_if_expressions_too_deep_or_too_long_refuse(self) -> None:
        # Adversary pass 2 A7: these used to escape as RecursionError / ValueError tracebacks.
        for source in ("#if " + "(" * 400 + "1" + ")" * 400 + "\n#endif\n", "#if " + "9" * 5000 + "\n#endif\n"):
            with self.assertRaisesRegex(g.ExtractError, "cannot be evaluated"):
                g.lint_source(source)

    def test_longer_identifiers_and_numbers_are_not_flagged(self) -> None:
        self.assertEqual(lint_words("uint packedPair; float std430x; int shared_count; float e = 1e5;\n"), [])


class CompileControlTests(unittest.TestCase):
    TEXT = "\n#version 430\nuint union = 1u;\n"

    def test_only_the_reserved_word_error_on_a_union_line_passes(self) -> None:
        self.assertTrue(g.compile_control_verdict(2, "x.comp\nERROR: 0:3: 'union' : Reserved word.\n", self.TEXT)[0])
        cases = {
            "compiled": (0, ""),
            "crashed": (-11, "ERROR: 0:3: 'union' : Reserved word."),
            "other error": (2, "ERROR: 0:3: 'foo' : undeclared identifier"),
            "path only": (2, "union_mutant.comp\nERROR: 0:3: 'foo' : syntax error\nERROR: union_mutant.comp:1: x"),
            "warning": (2, "WARNING: 0:3: 'union' : Reserved word."),
            # Adversary A5: a preprocessor #error whose message quotes the word.
            "#error message": (2, "ERROR: 0:2: '#error' : 'union'"),
            "quoted but other message": (2, "ERROR: 0:3: 'union' : undeclared identifier"),
            "reserved word on a line without union": (2, "ERROR: 0:2: 'union' : Reserved word."),
            "line out of range": (2, "ERROR: 0:99: 'union' : Reserved word."),
            # Adversary pass 2 A5: a Windows crash status is positive, and exit 1 is a usage error.
            "windows access violation": (3221225477, "ERROR: 0:3: 'union' : Reserved word."),
            "usage error": (1, "ERROR: 0:3: 'union' : Reserved word."),
            # Adversary pass 2 A6: another source string number.
            "source string 7": (2, "ERROR: 7:3: 'union' : Reserved word."),
        }
        for label, (code, log) in cases.items():
            with self.subTest(label):
                self.assertFalse(g.compile_control_verdict(code, log, self.TEXT)[0])

    def test_line_numbers_must_be_physical_and_point_at_code(self) -> None:
        # Adversary pass 2 A6: #line shifts glslang's numbers, and a comment is not code.
        log = "ERROR: 0:3: 'union' : Reserved word."
        self.assertFalse(g.compile_control_verdict(2, log, "\n#version 430\n// unrelated union\n#line 3\nuint union;\n")[0])
        self.assertFalse(g.compile_control_verdict(2, log, "\n#version 430\nfloat a; // union\n")[0])
        self.assertFalse(g.compile_control_verdict(2, log, "\n#version 430\nuint \\\nunion;\n")[0])

    def test_glslang_reads_the_exact_bytes_from_stdin(self) -> None:
        # Adversary pass 2 A4 (and A10): no file path reaches glslang, so nothing can be swapped
        # between extraction and compilation and no path can read as an option.
        seen = {}

        def fake_run(argv, **kwargs):
            seen["argv"], seen["input"] = argv, kwargs.get("input")
            return mock.Mock(returncode=0, stdout=b"", stderr=b"")

        with mock.patch.object(g.subprocess, "run", fake_run):
            self.assertEqual(g.run_glslang("glslang", self.TEXT), (0, ""))
        self.assertEqual(seen["argv"], ["glslang", "--stdin", "-S", "comp"])
        self.assertEqual(seen["input"], self.TEXT.encode("utf-8"))

    def test_check_compiles_from_memory_and_reports_the_control(self) -> None:
        fixture_text = UNION_FIXTURE.read_text(encoding="utf-8")
        inputs: list[bytes] = []

        def fake_run(argv, **kwargs):
            if argv[1:] == ["--version"]:
                return mock.Mock(returncode=0, stdout="Glslang Version: 11:16.7.0\n", stderr="")
            inputs.append(kwargs["input"])
            if kwargs["input"] == fixture_text.encode("utf-8"):
                return mock.Mock(returncode=2, stdout=b"stdin\nERROR: 0:196: 'union' : Reserved word.\n", stderr=b"")
            return mock.Mock(returncode=0, stdout=b"", stderr=b"")

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(g.subprocess, "run", fake_run):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = g.main(["check", "--glslang", "glslang", "--negative-control", str(UNION_FIXTURE), "--out-dir", str(Path(tmp) / "o")])
        self.assertEqual(code, 0, out.getvalue())
        self.assertEqual(len(inputs), 48)
        self.assertIn("NEGATIVE CONTROL OK", out.getvalue())
        self.assertIn(":312)", out.getvalue())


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
        self.assertTrue(g.compile_control_verdict(2, "ERROR: 0:196: 'union' : Reserved word.", text)[0])

    def test_a_control_without_a_usable_line_map_fails_closed(self) -> None:
        body = b"\n#version 430\nuint packed;\n"
        good = {
            "source_path": "a",
            "source_revision": "b",
            "line_map": {"header_cpp_line": 1, "header_newlines": 2, "body_cpp_line": 3},
            "sha256": hashlib.sha256(body).hexdigest(),
            "bytes": len(body),
        }
        bad = {
            # Adversary pass 2 A9: blank labels, a wrong hash, a header longer than the fixture.
            "blank path": {**good, "source_path": " "},
            "padded revision": {**good, "source_revision": " b"},
            "wrong sha256": {**good, "sha256": "0" * 64},
            "wrong bytes": {**good, "bytes": 1},
            "no sha256": {k: v for k, v in good.items() if k != "sha256"},
            "header past the end": {**good, "line_map": {**good["line_map"], "header_newlines": 99999}},
            "missing file": None,
            "no line_map": {"source_path": "a", "source_revision": "b"},
            # Adversary A7: wrong types used to be accepted or to raise uncaught.
            "null path": {**good, "source_path": None},
            "list revision": {**good, "source_revision": []},
            "bool line": {**good, "line_map": {**good["line_map"], "header_cpp_line": True}},
            "float line": {**good, "line_map": {**good["line_map"], "body_cpp_line": -1.75}},
            "zero line": {**good, "line_map": {**good["line_map"], "header_newlines": 0}},
            "overflow": json.dumps(good).replace('"header_cpp_line": 1', '"header_cpp_line": 1e309'),
        }
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / "x.comp"
            fixture.write_bytes(body)
            sidecar = fixture.with_name("x.provenance.json")
            sidecar.write_text(json.dumps(good), encoding="utf-8")
            self.assertEqual(g.load_line_map(fixture), ("a@b", good["line_map"]))
            for label, data in bad.items():
                with self.subTest(label):
                    if data is None:
                        sidecar.unlink(missing_ok=True)
                    else:
                        sidecar.write_text(data if isinstance(data, str) else json.dumps(data), encoding="utf-8")
                    with self.assertRaises(g.ExtractError):
                        g.load_line_map(fixture)
        # Adversary pass 2 A8: a path with no file name exits 2 instead of a traceback.
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            self.assertEqual(g.main(["lint", "--negative-control", "/"]), 2)

    def test_rename_refuses_absent_colliding_or_spliced_names(self) -> None:
        with self.assertRaisesRegex(g.ExtractError, "does not occur"):
            g.rename_identifier("uint a;", "b", "union")
        with self.assertRaisesRegex(g.ExtractError, "already occurs"):
            g.rename_identifier("uint a; uint union;", "a", "union")
        # Adversary A9: a continuation can split the name across lines.
        with self.assertRaisesRegex(g.ExtractError, "line continuation"):
            g.rename_identifier("uint packedPair;\nx = pac\\\nkedPair;\n", "packedPair", "union")
        # Adversary pass 2 A12: a non-ASCII name and an empty --rename= are refused.
        with self.assertRaisesRegex(g.ExtractError, "not a GLSL identifier"):
            g.rename_identifier("uint packedPair;", "packedPair", "péck")
        with tempfile.TemporaryDirectory() as tmp:
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                code = g.main(
                    ["extract-kernel", "--cpp", str(g.DEFAULT_AMAZE_CPP), "--unit", "amaze", "--kernel",
                     "k_tile_load_bayer16_ssbo_post_wb", "--rename=", "--out", str(Path(tmp) / "x.comp")]
                )
            self.assertEqual(code, 2, err.getvalue())
            self.assertFalse((Path(tmp) / "x.comp").exists())


EXPECTED_JOB = r"""
  glsl-offline-compile:
    name: GLSL Offline Compile
    runs-on: ubuntu-latest
    timeout-minutes: 10
    steps:
      - uses: actions/checkout@fbc6f3992d24b796d5a048ff273f7fcc4a7b6c09 # v5
        with:
          persist-credentials: false
          fetch-depth: 1

      - name: Set up Python
        uses: actions/setup-python@ece7cb06caefa5fff74198d8649806c4678c61a1 # v6
        with:
          python-version-file: ".python-version"

      - name: Run the GLSL tool unit tests
        shell: bash
        run: |
          set -euo pipefail
          python -m unittest discover -s tools/glsl -p "test_*.py" -t . -v

      - name: Lint kernel identifiers (negative control must be rejected naming packed)
        shell: bash
        run: |
          set -euo pipefail
          python -m tools.glsl.gl_compute_glsl lint \
            --negative-control tests/glsl/fixtures/amaze_k_tile_load_bayer16_ssbo_post_wb_pre_7f8741161.comp

      - name: Install pinned glslang 16.7.0
        shell: bash
        run: |
          set -euo pipefail
          tools_dir="${RUNNER_TEMP}/glslang"
          mkdir -p "${tools_dir}"
          curl --fail --location --retry 5 --retry-all-errors \
            --output "${tools_dir}/glslang-16.7.0-linux-x86_64-release.tar.gz" \
            "https://github.com/KhronosGroup/glslang/releases/download/16.7.0/glslang-16.7.0-linux-x86_64-release.tar.gz"
          cat > "${tools_dir}/SHA256SUMS" <<'EOF'
          d0b5b4e5c49555481787cbe609dc1852e5b3c2c077d2ff2c1c1286f2d8697b9c  glslang-16.7.0-linux-x86_64-release.tar.gz
          EOF
          (
            cd "${tools_dir}"
            sha256sum -c SHA256SUMS
            tar -xzf glslang-16.7.0-linux-x86_64-release.tar.gz bin/glslang
          )
          version_output="$("${tools_dir}/bin/glslang" --version)"
          printf '%s\n' "${version_output}"
          first_line="${version_output%%$'\n'*}"
          test "${first_line}" = "Glslang Version: 11:16.7.0"
          printf 'GLSLANG=%s\n' "${tools_dir}/bin/glslang" >> "${GITHUB_ENV}"

      - name: Compile every kernel with glslang (negative control must fail naming union)
        shell: bash
        run: |
          set -euo pipefail
          python -m tools.glsl.gl_compute_glsl check \
            --glslang "${GLSLANG}" \
            --negative-control tests/glsl/fixtures/amaze_k_tile_load_bayer16_ssbo_post_wb_union_mutant_9e08bee9a.comp \
            --out-dir "${RUNNER_TEMP}/glsl"
"""


class WorkflowJobTests(unittest.TestCase):
    """Adversary A10: the job and every step run unconditionally, with the pinned commands."""

    def job(self) -> str:
        text = WORKFLOW.read_text(encoding="utf-8").replace("\r\n", "\n")
        start = text.index("\n  glsl-offline-compile:\n")
        following = re.search(r"\n  [A-Za-z0-9_-]+:\n", text[start + 1 :])
        return text[start : start + 1 + following.start()] if following else text[start:]

    def test_the_job_has_no_condition_dependency_or_filter(self) -> None:
        job = self.job()
        self.assertIn("\n    name: GLSL Offline Compile\n", job)
        self.assertIn("\n    timeout-minutes: 10\n", job)
        for forbidden in (r"(?m)^\s+if:", r"(?m)^\s+needs:", r"(?m)^\s+continue-on-error:", r"(?m)^\s+paths(?:-ignore)?:"):
            self.assertNotRegex(job, forbidden)

    def test_the_job_is_exactly_the_pinned_text(self) -> None:
        # Adversary pass 2 A3: substring checks pass a step wrapped in an uncalled function or an
        # `echo sha256sum -c`. Every executable line is pinned verbatim (comment lines aside).
        active = [line for line in self.job().strip("\n").split("\n") if not line.lstrip().startswith("#")]
        self.assertEqual(active, EXPECTED_JOB.strip("\n").split("\n"))

    def test_the_steps_run_the_pinned_commands_in_order(self) -> None:
        job = self.job()
        commands = [
            'python -m unittest discover -s tools/glsl -p "test_*.py" -t . -v',
            "python -m tools.glsl.gl_compute_glsl lint \\\n            --negative-control " + FIXTURE.relative_to(g.REPO_ROOT).as_posix(),
            "d0b5b4e5c49555481787cbe609dc1852e5b3c2c077d2ff2c1c1286f2d8697b9c  glslang-16.7.0-linux-x86_64-release.tar.gz",
            "sha256sum -c SHA256SUMS",
            'test "${first_line}" = "Glslang Version: 11:16.7.0"',
            "python -m tools.glsl.gl_compute_glsl check \\\n            --glslang \"${GLSLANG}\" \\\n"
            "            --negative-control " + UNION_FIXTURE.relative_to(g.REPO_ROOT).as_posix(),
        ]
        positions = [job.find(command) for command in commands]
        self.assertNotIn(-1, positions, dict(zip(commands, positions)))
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(job.count("set -euo pipefail"), 4)
        self.assertEqual(job.count("shell: bash"), 4)
        active = "\n".join(line for line in job.split("\n") if not line.lstrip().startswith("#"))
        for forbidden in (" -V", " -G", "--target-env", "main-tot"):
            self.assertNotIn(forbidden, active)


class CliTests(unittest.TestCase):
    def test_lint_cli_is_green_on_master_and_red_on_the_control(self) -> None:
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
