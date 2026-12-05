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
        levels = body.index("setRawLevelSliders( receipt->rawBlack() != -1 ? receipt->rawBlack()")
        self.assertLess(sanitizer, resolver)
        self.assertLess(resolver, levels)

    # ---- adversary pass e490bb98: GUI findings, pinned at the source ----
    def test_a10_selected_rows_map_the_sort_proxy_to_source_rows(self):
        body = _function_body(_read("platform", "qt", "MainWindow.cpp"), "QList<int> MainWindow::rawLevelsSelectedRows()")
        self.assertIn("m_pProxyModel->mapToSource( index )", body)

    def test_a12_level_pairs_go_on_in_clamp_safe_order_everywhere(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        helper = _function_body(source, "void MainWindow::setRawLevelSliders( int blackX10, int white )")
        self.assertIn("white > ui->horizontalSliderRawBlack->value() / 10.0 + 1", helper)
        for signature in (
            "void MainWindow::restoreLookAssistBaseline( ReceiptSettings *receipt )",
            "void MainWindow::autoFixRawLevelsForRows( const QList<int> &rows )",
            "void MainWindow::revertRawLevelsForRows( const QList<int> &rows )",
        ):
            body = _function_body(source, signature)
            self.assertIn("setRawLevelSliders(", body, signature)
            self.assertNotIn("ui->horizontalSliderRawBlack->setValue( receipt->rawBlack() )", body, signature)

    def test_a13_one_field_paste_or_reset_never_pins_the_pair(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        self.assertIn(
            "if( paste && cdui->checkBoxRawBlackLevel->isChecked() && cdui->checkBoxRawWhiteLevel->isChecked() )", source
        )
        white = _function_body(source, "void MainWindow::on_horizontalSliderRawWhite_doubleClicked()")
        black = _function_body(source, "void MainWindow::on_horizontalSliderRawBlack_doubleClicked()")
        self.assertIn("rawlevels::SourceUser", white)
        self.assertIn("rawlevels::SourceUser", black)

    def test_a14_receipt_transfers_carry_the_provenance(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        self.assertIn("rawlevels::copyRawLevels( receipt, GET_RECEIPT( row ) );", source)
        self.assertIn("rawlevels::copyRawLevels( ACTIVE_RECEIPT, receipt );", source)
        self.assertNotIn("receipt->setRawBlack( GET_RECEIPT( row )->rawBlack() );", source)

    def test_a15_raw_level_actions_act_only_on_the_loaded_clips_receipt(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        for signature, site in (
            ("void MainWindow::markActiveRawLevelsSource( int source )", '"raw_levels.mark"'),
            ("void MainWindow::autoFixRawLevelsForRows( const QList<int> &rows )", '"raw_levels.autofix"'),
            ("void MainWindow::revertRawLevelsForRows( const QList<int> &rows )", '"raw_levels.revert"'),
        ):
            self.assertIn("receiptOwnedByLoadedClip( %s )" % site, _function_body(source, signature), signature)

    def test_a5_restricted_lossless_helpers_use_the_14bit_equivalent_white(self):
        for parts in (("src", "batch", "ReceiptApplier.cpp"), ("platform", "qt", "MainWindow.cpp")):
            source = _read(*parts)
            self.assertNotIn("&& originalWhite < 15000;", source, parts)
            self.assertIn("originalWhite * rawlevels::levelScale(", source, parts)

    def test_gui_shim_calls_the_shared_resolver_with_the_shared_policy_builder(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        shim = _function_body(source, "void MainWindow::resolveRawLevelsForReceipt( ReceiptSettings *receipt, bool forceRemeasure )")
        self.assertIn("rawlevels::resolveReceiptRawLevels( receipt, m_pMlvObject, rawLevelsImportPolicy( forceRemeasure ), reader )", shim)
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

    # ---- r2: adversary pass a054d98f, GUI / wiring findings pinned at the source ----
    def test_r2_a8_auto_button_is_added_to_the_grid_that_holds_the_nested_slider(self):
        ui = _read("platform", "qt", "MainWindow.ui")
        frame = ui.index('name="frameRawCorrection"')
        nested = ui.index('<layout class="QGridLayout" name="gridLayout_31">', frame)
        slider = ui.index('name="horizontalSliderRawWhite"', nested)
        # the slider is NOT a direct item of frameRawCorrection's top-level grid: a nested grid holds it
        self.assertLess(frame, nested)
        self.assertLess(nested, slider)
        body = _function_body(_read("platform", "qt", "MainWindow.cpp"), "void MainWindow::setupRawLevelsActions()")
        self.assertIn("rawlevels_ui::addButtonBesideSlider( ui->horizontalSliderRawWhite,", body)
        self.assertNotIn("qobject_cast<QGridLayout *>( parent->layout() )", body)
        helper = _read("platform", "qt", "RawLevelsAutoButton.h")
        self.assertIn("item->layout()", helper)  # the search descends into nested layouts

    def test_r2_a9_default_receipts_drop_clip_local_levels_and_provenance(self):
        gui = _function_body(_read("platform", "qt", "MainWindow.cpp"), "void MainWindow::resetReceiptWithDefault( ReceiptSettings *receipt )")
        self.assertIn("rawlevels::clearClipLocalRawLevels( receipt );", gui)
        batch = _read("src", "batch", "BatchRunner.cpp")
        self.assertEqual(2, batch.count("rawlevels::clearClipLocalRawLevels( &receipt );"))
        for route in ('"[BATCH] RECEIPT source=default path=%1\\n"', '"[BATCH] RECEIPT source=auto-default path=%1\\n"'):
            at = batch.index(route)
            self.assertIn("rawlevels::clearClipLocalRawLevels( &receipt );", batch[at - 400:at], route)

    def test_r2_a10_look_assist_checks_the_receipt_it_grades(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        body = _function_body(source, "void MainWindow::applyRawLevelsAutoFix( ReceiptSettings *graded )")
        self.assertIn("rawlevels::sourceOwnsLevels( graded->rawLevelsSource() )", body)
        self.assertNotIn("ACTIVE_RECEIPT", body)
        grade = _function_body(source, "void MainWindow::applyLookAssistToReceipt( ReceiptSettings *receipt,")
        self.assertIn("applyRawLevelsAutoFix( receipt );", grade)

    def test_r2_a17_gui_waits_for_the_renderer_only_inside_a_frame_read(self):
        shim = _function_body(_read("platform", "qt", "MainWindow.cpp"),
                              "void MainWindow::resolveRawLevelsForReceipt( ReceiptSettings *receipt, bool forceRemeasure )")
        reader = shim.index("const rawlevels::FrameReader reader = [")
        wait = shim.index("while( !m_pRenderThread->isIdle() && budget.elapsed() < rawlevels::kBudgetMs )")
        # r2 pass 3 A4: no read starts once the budget is spent
        self.assertIn("if( budget.elapsed() >= rawlevels::kBudgetMs ) return false;", shim)
        resolve = shim.index("rawlevels::resolveReceiptRawLevels(")
        self.assertLess(reader, wait)
        self.assertLess(wait, resolve)

    def test_r2_a18_slider_actions_bind_the_owner_at_the_action(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        body = _function_body(source, "void MainWindow::setupRawLevelsActions()")
        self.assertIn("ReceiptSettings *owner = rawLevelsActionOwner();", body)
        self.assertIn("const unsigned long long generation = m_clipOpenGeneration;", body)
        self.assertIn("markRawLevelsSourceForAction( rawlevels::SourceUser, owner, generation );", body)
        self.assertNotIn("[this]() { markActiveRawLevelsSource( rawlevels::SourceUser ); }", body)
        mark = _function_body(source, "void MainWindow::markRawLevelsSourceForAction( int source, ReceiptSettings *owner, unsigned long long generation )")
        self.assertIn("generation != m_clipOpenGeneration", mark)
        self.assertIn("rawLevelsActionOwner() != owner", mark)

    # ---- r3: adversary pass 3 (f89f0590), GUI / batch wiring findings pinned at the source ----
    def test_r3_a6_failed_auto_default_receipt_starts_over_from_defaults(self):
        batch = _read("src", "batch", "BatchRunner.cpp")
        at = batch.index('"[BATCH] WARNING default receipt failed to parse: %1 (using defaults)\\n"')
        source_none = batch.index('"[BATCH] RECEIPT source=none (using defaults)\\n"', at)
        self.assertIn("receipt = ReceiptSettings();", batch[at:source_none])

    def test_r3_a9_headless_look_assist_leaves_levels_alone_with_raw_fix_off(self):
        body = _function_body(_read("src", "batch", "ReceiptApplier.cpp"),
                              "static void applyHeadlessRawLevelsAutoFix( ReceiptSettings *receipt,")
        guard = body.index("if( !receipt->rawFixesEnabled() ) return;")
        self.assertLess(guard, body.index("headlessAutoCorrectRawBlackLevel( mlvObject )"))
        self.assertLess(guard, body.index("setMlvBlackLevel( mlvObject, black );"))

    def test_r3_a10_a_later_decision_drops_a_queued_slider_mark(self):
        source = _read("platform", "qt", "MainWindow.cpp")
        actions = _function_body(source, "void MainWindow::setupRawLevelsActions()")
        captured = actions.index("const unsigned long long serial = m_rawLevelsDecisionSerial;")
        check = actions.index("if( serial != m_rawLevelsDecisionSerial ) return;")
        mark = actions.index("markRawLevelsSourceForAction( rawlevels::SourceUser, owner, generation );")
        self.assertLess(captured, check)
        self.assertLess(check, mark)
        # every explicit decision bumps the serial BEFORE any early return, so a no-op decision still supersedes
        for signature in (
            "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)",
            "void MainWindow::markActiveRawLevelsSource( int source )",
            "void MainWindow::autoFixRawLevelsForRows( const QList<int> &rows )",
            "void MainWindow::revertRawLevelsForRows( const QList<int> &rows )",
        ):
            body = _function_body(source, signature)
            bump = body.index("++m_rawLevelsDecisionSerial;")
            self.assertLess(bump, body.index("return"), signature)
        for handler in ("void MainWindow::on_horizontalSliderRawWhite_doubleClicked()",
                        "void MainWindow::on_horizontalSliderRawBlack_doubleClicked()"):
            self.assertIn("markActiveRawLevelsSource(", _function_body(source, handler), handler)

    def test_r6_a10_a_numeric_raw_edit_belongs_to_the_clip_that_opened_the_editor(self):
        # pass 6 A10 (877fb79e): a FileOpen delivered during the dialog's modal loop opens clip B; the typed value of
        # clip A's editor must not reach B's sliders or mark B's receipt User.
        source = _read("platform", "qt", "MainWindow.cpp")
        for handler in ("void MainWindow::on_label_RawWhiteVal_doubleClicked()",
                        "void MainWindow::on_label_RawBlackVal_doubleClicked()"):
            body = _function_body(source, handler)
            captured = body.index("const unsigned long long generation = m_clipOpenGeneration;")
            modal = body.index("editSlider.exec();")
            check = body.index("if( generation != m_clipOpenGeneration ) return;")
            write = body.index("->setValue( editSlider.getValue() );")
            mark = body.index("markActiveRawLevelsSource(")
            self.assertLess(captured, modal, handler)
            self.assertLess(modal, check, handler)
            self.assertLess(check, write, handler)
            self.assertLess(check, mark, handler)

    def test_r6_pass7_a1_a_manual_decision_drops_a_queued_auto_fix(self):
        # pass 7 A1 (b6d19a48): a slider action, numeric entry or header reset made after an Auto-fix was queued owns the
        # pair; the queue marker is dropped where that decision is recorded, as Revert and a one-field paste do.
        body = _function_body(_read("platform", "qt", "MainWindow.cpp"), "void MainWindow::markActiveRawLevelsSource( int source )")
        source = body.index("receipt->setRawLevelsSource( source );")
        clear = body.index(
            "if( receipt->rawLevelsValidatorVersion() == rawlevels::kForcePendingVersion ) receipt->setRawLevelsValidatorVersion( 0 );")
        self.assertLess(source, clear)

    def test_look_assist_raw_levels_log_format_is_unchanged(self):
        # tools/repo_hygiene/test_compare_look_assist_apply.py parses look_assist.apply.raw_levels
        source = _read("platform", "qt", "MainWindow.cpp")
        self.assertIn(
            'QStringLiteral("before_black=%1 before_white=%2 after_black=%3 after_white=%4 original_black=%5 original_white=%6 frame=%7")',
            source,
        )


if __name__ == "__main__":
    unittest.main()
