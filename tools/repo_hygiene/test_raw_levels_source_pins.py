"""RAW-LEVELS-AUTO-DETECT-1: source pins for the ONE RAW levels validate-and-fix step.

The GUI (MainWindow::setSliders) and batch (ReceiptApplier::applyToMlv via BatchRunner) must call the same resolver at the
same point: right after the dual-ISO sanitizer and before the levels reach the sliders / the pipeline. These pins fail if
a refactor drops the call, moves it after the levels are set, or forgets the policy at one of BatchRunner's two sites.
"""
import os
import re
import unittest

_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def _read(*parts):
    with open(os.path.join(_ROOT, *parts), encoding="utf-8") as handle:
        return handle.read()


def _function_body(source, signature):
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise AssertionError("unterminated body for %s" % signature)


class RawLevelsSourcePins(unittest.TestCase):
    def test_set_sliders_resolves_after_the_sanitizer_and_before_the_levels(self):
        body = _function_body(_read("platform", "qt", "MainWindow.cpp"), "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)")
        sanitizer = body.index("receiptSanitizeClipLocalDualIsoState( receipt, m_pMlvObject );")
        resolver = body.index("resolveRawLevelsForReceipt( receipt, false );")
        levels = body.index("ui->horizontalSliderRawBlack->setValue( receipt->rawBlack() );")
        self.assertLess(sanitizer, resolver)
        self.assertLess(resolver, levels)

    def test_gui_shim_calls_the_shared_resolver_with_the_shared_policy_builder(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        shim = _function_body(source, "void MainWindow::resolveRawLevelsForReceipt( ReceiptSettings *receipt, bool forceRemeasure )")
        self.assertIn("rawlevels::resolveReceiptRawLevels( receipt, m_pMlvObject, rawLevelsImportPolicy( forceRemeasure ) )", shim)
        self.assertIn('logInteractionEvent( QStringLiteral( "raw_levels.validate" ), rawlevels::formatRawLevelsFields( resolution ) )', shim)
        policy = _function_body(source, "rawlevels::Policy MainWindow::rawLevelsImportPolicy( bool forceRemeasure )")
        self.assertIn("rawlevels::importPolicy(", policy)
        self.assertIn('"rawLevelsValidateOnImport", true', policy)

    def test_apply_to_mlv_resolves_right_after_the_sanitizer(self):
        body = _function_body(_read("src", "batch", "ReceiptApplier.cpp"), "void ReceiptApplier::applyToMlv(ReceiptSettings *receipt,")
        sanitizer = body.index("receiptSanitizeClipLocalDualIsoState( receipt, mlvObject );")
        resolver = body.index("rawlevels::resolveReceiptRawLevels( receipt, mlvObject, *rawLevels )")
        levels = body.index("/* ---- Raw black / white levels ----")
        self.assertLess(sanitizer, resolver)
        self.assertLess(resolver, levels)
        self.assertIn('"[BATCH] RAW_LEVELS %1\\n"', body)

    def test_batch_runner_passes_the_policy_at_both_apply_sites(self):
        source = _read("src", "batch", "BatchRunner.cpp")
        calls = re.findall(r"ReceiptApplier::applyToMlv\(([^;]*)\);", source)
        self.assertEqual(2, len(calls), calls)
        for call in calls:
            self.assertIn("&rawLevelsPolicy", call)
        self.assertEqual(2, source.count("rawlevels::importPolicy( BatchContext::rawLevelsValidate() )"))

    def test_cli_flag_turns_validation_off(self):
        source = _read("platform", "qt", "main.cpp")
        self.assertIn('QStringLiteral("no-raw-levels-validate")', source)
        self.assertIn("BatchContext::setRawLevelsValidate(!parser.isSet(noRawLevelsValidateOpt));", source)

    def test_look_assist_raw_levels_log_format_is_unchanged(self):
        # tools/repo_hygiene/test_compare_look_assist_apply.py parses look_assist.apply.raw_levels
        source = _read("platform", "qt", "MainWindow.cpp")
        self.assertIn(
            'QStringLiteral("before_black=%1 before_white=%2 after_black=%3 after_white=%4 original_black=%5 original_white=%6 frame=%7")',
            source,
        )


if __name__ == "__main__":
    unittest.main()
