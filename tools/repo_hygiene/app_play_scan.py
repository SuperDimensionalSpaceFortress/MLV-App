"""PLAYBACK-CLIP-LENGTH-ENFORCE-2 round 2: the static class scan over the app's C++ for programmatic Play.

A pure function over ``{path: text}`` so a test can MUTATE the real sources in memory and require the scan to go
red (a scan that passes on a deliberately broken tree is worthless).

What changed from round 1 (sol hardening): the allowlist is no longer "any line carrying an ``allowlisted:``
comment". The scan strips comments and string literals with a real tokenizer (a ``//`` inside a string cannot hide
code, a block comment cannot carry an exemption), matches over the WHOLE file (a line break between
``actionPlay`` and ``->trigger`` cannot split a match), and treats EVERY use of the Play / Loop action as
unreviewed unless it is one of a short list of safe forms or sits inside one of the PINNED helper bodies whose
exact text is compared with a pinned string. Adding an exemption therefore means editing this file, in review.

ENFORCE-3 (sol r2 hardening, owner rule 2026-10-01 "20 s means 20 s of source frames"): the scan now also pins

* the COMPLETE request expression of every ``programmaticPlay(`` call (not a prefix: ``playGateMinPlayWindowSeconds() / 20.0``
  or ``playGateMinPlayWindowSeconds() - 19`` no longer pass),
* EVERY automation stop site by enclosing function and count -- a raw ``actionPlay->setChecked( false )``,
  ``on_actionPlay_triggered( false )`` or ``programmaticStop(`` inserted anywhere (``playbackClock.restart()`` or
  not) changes a pinned count and is reported,
* the exact text of the statements that make each stop wait for the engine's source-frame count
  (``programmaticPlayState`` / ``programmaticPlayConsumed``), and the hold loops themselves (no extra ``break``, no
  stop call inside them),
* that no wall clock decides a Play (``playHoldReachedFloor`` is gone; no ``while`` mixes ``elapsed()`` and the
  Play action), and that the engine tick feeds the counter and the gate is given the engine's real pace.

ENFORCE-3 round 2 (fable H2) adds the WRITE PINS: ``m_sourceAdvance`` and ``m_playRequiredSourceFrames`` -- the two
values every automation stop and every receipt is judged by -- may be WRITTEN only at the reviewed sites below, by
function and count; any other write, escape by pointer / reference / swap, or extra ``noteEngineTick`` fails the scan.
The same scan covers the process-level pins in ``main.cpp`` (run-scoped settings isolation before the first
QSettings, the autoplay verdict as the exit code) and the settings factory (no raw ``QSettings( UserScope, ...)``
anywhere in ``platform/qt`` outside ``AutomationSettings.h``).

Violations are returned as ``path:line: message`` strings; an empty list means the class is closed.
"""

from __future__ import annotations

import functools
import re

PLAY_SOURCES = ("platform/qt/MainWindow.cpp", "platform/qt/main.cpp")
# ENFORCE-4: the header is scanned for the pinned members only (see PINNED_HEADER_USES), never by the whole-text Play scans.
HEADER_SOURCE = "platform/qt/MainWindow.h"

# Every programmaticPlay( call site, with how many times it may appear and the COMPLETE (whitespace-normalised)
# REQUESTED-window expression it passes. A NEW site, a duplicated site, or ANY change to the request expression --
# not just its first token -- fails the scan.
REVIEWED_PROGRAMMATIC_PLAY_SITES = {
    "autoplay": (1, "autoplaySeconds"),                                          # MLVAPP_AUTOPLAY_* hook (normal GUI)
    "profile-look-assist-settle": (1, "playGateMinPlayWindowSeconds()"),      # HFR-10S-1: the clip's own floor
    "profile-exercise-play-action": (1, "playGateMinPlayWindowSeconds()"),
    "gui-smoke-measured": (1, "playback_frame_range::smokePlayRequestSeconds( options.durationMs, "
                              "options.targetPresentedFrames, presentedTargetFps )"),
}

# Every programmaticStop( call site (an automation mode that ENDS a Play) and how many times.
REVIEWED_PROGRAMMATIC_STOP_SITES = {
    "profile-look-assist-settle": 1,       # after the hold loop: programmaticPlayState != Continue (source frames consumed)
    "gui-smoke-stress-switch": 1,          # only once programmaticPlayConsumed() (the engine counted the source frames)
    "gui-smoke-measured-early-end": 1,     # a Play that did not consume them is a typed failure, never a pass
    "auto-session-smoke": 2,               # MLVAPP_AUTO_SESSION_SMOKE_DIR end-of-clip/session stop
}

# ENFORCE-3: EVERY place that stops a Play, by enclosing MainWindow function: (raw ``actionPlay->setChecked( false )``,
# ``on_actionPlay_triggered( false )``, ``programmaticStop(``). A count that differs -- or a function that is not
# listed -- is a new stop site and fails the scan until it is reviewed HERE. The user-input handlers (close, open,
# export, import, session, show-file) stop Play because the USER did something (a resize no longer does:
# PLAYER-FULLSCREEN-KEEPS-PLAYING-1, ResizePlaybackPolicy.h, so resizeEvent is unlisted); the three automation entries
# (the autoplay poll in the constructor, the smoke, the profile) and the two engine stops are pinned separately below.
REVIEWED_PLAY_STOPS = {
    "MainWindow::MainWindow": (1, 1, 0),                              # autoplay poll lambda: after programmaticPlayState
    "MainWindow::closeEvent": (1, 1, 0),
    "MainWindow::on_actionStop_triggered": (1, 1, 0),   # user input: the Stop button seeks to cut in, then pauses
    "MainWindow::showFileInEditor": (1, 0, 0),
    "MainWindow::openDngFolderDialog": (1, 0, 0),
    "MainWindow::on_actionOpen_triggered": (1, 0, 0),
    "MainWindow::on_actionOpenSession_triggered": (1, 0, 0),
    "MainWindow::on_actionSaveSession_triggered": (1, 0, 0),
    "MainWindow::on_actionSaveAsSession_triggered": (1, 0, 0),
    "MainWindow::on_actionSaveSessionMetadata_triggered": (1, 0, 0),
    "MainWindow::on_actionImportReceipt_triggered": (1, 0, 0),
    "MainWindow::on_actionExportReceipt_triggered": (1, 0, 0),
    "MainWindow::on_actionExport_triggered": (1, 0, 0),
    "MainWindow::on_actionExportCurrentFrame_triggered": (1, 0, 0),
    "MainWindow::on_actionExportSettings_triggered": (1, 0, 0),
    "MainWindow::on_actionFcpxmlImportAssistant_triggered": (1, 0, 0),
    "MainWindow::on_actionUseDefaultReceipt_triggered": (1, 0, 0),
    "MainWindow::playbackHandling": (1, 0, 0),                        # the engine reached the last frame (no Loop)
    "MainWindow::notePlaybackSmokePresentedFrame": (1, 0, 0),         # presented-frames target AND programmaticPlayConsumed()
    # post-measurement stop + the --visual-capture-dir tail's pause (PLAYBACK-VISUAL-INSPECTION-1: only after the
    # measured state is Reached and its session is closed); stress switch; early-end
    "MainWindow::runGuiPlaybackSmoke": (2, 0, 2),
    "MainWindow::runHeadlessPlaybackProfile": (1, 0, 1),              # play-action post-hold stop; settle stop
    "MainWindow::maybeStartAutoSessionSmokeFromEnv": (0, 0, 2),       # auto-session-smoke stops
    "MainWindow::programmaticPlay": (0, 0, 1),                        # a refused already-running Play is stopped
}

# ENFORCE-3: the statements that make every automation stop WAIT for the engine's source-frame count, pinned as
# exact (comment-stripped, whitespace-normalised) text that must occur exactly once in the named function. Changing
# one -- adding a wall-clock alternative, an extra exit condition, a different request -- means editing this table.
PINNED_STOP_STATEMENTS = {
    "MainWindow::MainWindow": (
        "const playback_frame_range::PlayStopState autoplayState = programmaticPlayState( autoplayClock->elapsed(), "
        "playback_frame_range::playSafetyMs( m_playRequestedSeconds, automationPlayPaceMode() ) ); "
        "if( autoplayState == playback_frame_range::PlayStopState::Continue ) return; autoplayPoll->stop(); "
        "autoplayPoll->deleteLater(); if( ui->actionPlay->isChecked() ) { ui->actionPlay->setChecked( false ); "
        "on_actionPlay_triggered( false ); }",
        "isolateAutomationPacing( \"autoplay\" );",
        # ENFORCE-4: the autoplay verdict is a fail-closed latch -- armed failing when the hook is requested (before
        # the clip opens), cleared ONLY by resolve( Reached ) after the engine consumed the window.
        "if( qEnvironmentVariableIntValue( \"MLVAPP_AUTOPLAY_SECONDS\" ) > 0 ) m_automationVerdict.armPending(); "
        "if( argc > 1 ) {",
        "m_automationVerdict.resolve( autoplayState );",
        # r2 (fable H3): the refusal exits with qApp->exit( 14 ) -- never qApp->quit(), which in Qt 6 sends the close event
        # (and, before r2, its blocking save-session prompt) -- so an unattended refused autoplay really exits non-zero.
        "m_automationVerdict.fail(); if( autoplayExit ) QTimer::singleShot( 400, this, [](){ "
        "qApp->exit( playback_frame_range::AutomationVerdictLatch::kFailExitCode ); } ); return;",
    ),
    # r2 (fable H3): an automation run never blocks on the save-session prompt (the latch is sticky: armed() outlives a
    # Reached verdict). Without this guard qApp->quit() / a close event waits on a dialog nobody can answer.
    "MainWindow::closeEvent": (
        "if( !m_automationVerdict.armed() && ui->actionAskForSavingOnQuit->isChecked() && SESSION_CLIP_COUNT != 0 ) {",
    ),
    # r2 (sol BLOCKER): every receipt the app writes echoes the launcher's per-run nonce, so a launcher can tell this
    # run's receipt from a stale one. The summary line carries run_nonce= (last field) and the profile JSON carries
    # metadata.run_nonce; both come from automationRunNonce() (the sanitised MLVAPP_RUN_NONCE).
    "MainWindow::finishPlaybackSmokeTelemetry": (
        "\"run_nonce=%80\" )",
        ".arg( automationRunNonce() );",
    ),
    "MainWindow::runHeadlessPlaybackProfile": (
        "const qint64 autoSettleSafetyMs = playback_frame_range::playSafetyMs( m_playRequestedSeconds, automationPlayPaceMode() ); "
        "playback_frame_range::PlayStopState autoSettleState = playback_frame_range::PlayStopState::Continue; "
        "while( ( autoSettleState = programmaticPlayState( autoSettleClock.elapsed(), autoSettleSafetyMs ) ) "
        "== playback_frame_range::PlayStopState::Continue ) { qApp->processEvents( QEventLoop::AllEvents ); "
        "sleepGuiThreadForSmokeRunner( 10 ); } programmaticStop( \"profile-look-assist-settle\" ); "
        "if( autoSettleState != playback_frame_range::PlayStopState::Reached )",
        "&& !m_lastLookAssistDiagnosticsValid && playback_frame_range::lookAssistSettleNeedsOwnPlay( "
        "m_programmaticPlayLedger.admitted ) ) {",
        "const qint64 playActionSafetyMs = playback_frame_range::playSafetyMs( m_playRequestedSeconds, automationPlayPaceMode() ); "
        "while( ( playActionState = programmaticPlayState( playActionClock.elapsed(), playActionSafetyMs ) ) "
        "== playback_frame_range::PlayStopState::Continue ) { qApp->processEvents( QEventLoop::AllEvents ); "
        "sleepGuiThreadForSmokeRunner( 10 ); } playActionEndedEarly = playActionState == playback_frame_range::PlayStopState::EndedEarly;",
        "isolateAutomationPacing( \"profile-entry\" );",
        # r2 (sol BLOCKER): the profile JSON echoes the launcher's per-run nonce (see finishPlaybackSmokeTelemetry below).
        "metadata.insert( QStringLiteral(\"run_nonce\"), automationRunNonce() );",
    ),
    "MainWindow::runGuiPlaybackSmoke": (
        "measuredState = programmaticPlayState( playbackClock.elapsed(), measuredSafetyMs ); "
        # REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1: the stop decision is the pure predicate (a frame-pinned capture's
        # Reached waits for its presented count; the timeout, early-end and pace stops, and an unpinned play, are unchanged).
        "if( playback_frame_range::measuredPlayLoopShouldStop( measuredState, "
        "options.exerciseClipLifecycleStress && !stressAttempted, "
        # r8: the count is the distinct admitted-window frames shown, the one the present path and the exit-11 check use.
        "m_playbackSmokeTargetPresentedFrames, playback_frame_range::pinnedPresentStopCount( m_playbackSmokePinnedWindow ), "
        # r3 (Grok G1(b)): and how far the timeline has run, so the wait never runs on past the admitted window.
        "m_playRequiredSourceFrames, ui->actionPlay->isChecked(), m_sourceAdvance.consumed() ) ) { break; }",
        "if( measuredState != playback_frame_range::PlayStopState::Reached ) { "
        "m_playbackSmokeFullscreenLossLatchArmed = false; programmaticStop( \"gui-smoke-measured-early-end\" );",
        "&& programmaticPlayConsumed() && ( playbackClock.elapsed() >= qMax( 0, options.stressSwitchAtMs ) "
        "|| !ui->actionPlay->isChecked() ) )",
        "isolateAutomationPacing( \"gui-smoke-entry\" );",
    ),
    "MainWindow::notePlaybackSmokePresentedFrame": (
        "if( m_playbackSmokeTargetPresentedFrames > 0 && m_playbackSmokePresentedFrames >= m_playbackSmokeTargetPresentedFrames "
        "&& programmaticPlayConsumed() && ui->actionPlay->isChecked() )",
    ),
    "MainWindow::checkPlayableWindow": (
        "return playback_frame_range::evaluatePlayableWindow( ui->horizontalSliderPosition->value(), "
        "ui->spinBoxCutIn->value(), ui->spinBoxCutOut->value(), totalFrames, fps, requestedSeconds, "
        "playback_frame_range::minPlayWindowSeconds( fps ), !f3CutRangeRepairDisabledByEnvironment(), "
        "enginePaceFps > 0.0 ? enginePaceFps : -1.0, automationPlayPaceMode() );",
        "const double enginePaceFps = haveClip ? getPlaybackFramerate() : 0.0;",
        "const double fps = playGateNativeFps();",
    ),
    # PLAYBACK-CLIP-LENGTH-HFR-10S-1 (owner amendment 2026-10-15): the settle / play-action requests and the smoke's clip-aware
    # floors read the floor through these two helpers; their bodies are the ONE derivation (minPlayWindowSeconds of the loaded
    # clip's NATIVE fps, 0 -- the 20 s floor -- without a clip). A constant or another fps source here fails the scan.
    "MainWindow::playGateNativeFps": (
        "return ( m_fileLoaded && m_pMlvObject ) ? static_cast<double>( getMlvFramerate( m_pMlvObject ) ) : 0.0;",
    ),
    "MainWindow::playGateMinPlayWindowSeconds": (
        "return playback_frame_range::minPlayWindowSeconds( playGateNativeFps() );",
    ),
    "MainWindow::programmaticPlay": (
        "m_sourceAdvance = playback_frame_range::SourceFrameAdvanceCounter(); "
        "m_playRequiredSourceFrames = verdict.requiredFrames;",
        "const bool alreadyPlaying = ui->actionPlay->isChecked();",
        'if( alreadyPlaying && verdict.ok ) { verdict.ok = false; verdict.reason = "PLAY_ALREADY_RUNNING"; }',
    ),
    "MainWindow::getFramerate": (
        "if( m_fpsOverride && !m_automationPacingIsolated ) return m_frameRate;",
    ),
    "MainWindow::programmaticPlayState": (
        # MERGE-MASTER r11 (ADV-A1b): the observation is noted in the Play's pace history, and the stop decision judges
        # the pace with it (playback_frame_range::playPaceProjectsPastBudget).
        "m_playPaceHistory.note( m_sourceAdvance.consumed(), elapsedMs );",
        "return playback_frame_range::evaluatePlayStop( m_sourceAdvance.consumed(), m_playRequiredSourceFrames, "
        "ui->actionPlay->isChecked(), elapsedMs, safetyMs, automationPlayPaceMode(), m_playPaceHistory );",
    ),
    "MainWindow::programmaticPlayConsumed": (
        "return m_playRequiredSourceFrames > 0 && m_sourceAdvance.consumed() >= m_playRequiredSourceFrames;",
    ),
    "MainWindow::isolateAutomationPacing": (
        "m_automationPacingIsolated = true; if( !ui->actionDropFrameMode->isChecked() ) "
        "ui->actionDropFrameMode->setChecked( true );",
    ),
}

# ENFORCE-3: the loops an automation stop waits in. Each header must occur once in the function; the loop body
# (up to its matching brace) holds exactly this many ``break``s and NO call that stops or starts Play.
PINNED_WAIT_LOOPS = {
    "MainWindow::runGuiPlaybackSmoke": (("for( ;; )", 1),),
    "MainWindow::runHeadlessPlaybackProfile": (
        ("while( ( autoSettleState = programmaticPlayState(", 0),
        ("while( ( playActionState = programmaticPlayState(", 0),
    ),
}
_STOP_OR_START_IN_LOOP = re.compile(r"setChecked|programmaticStop|programmaticPlay\s*\(|\btrigger\s*\(|on_actionPlay_")

# ENFORCE-3: the engine tick feeds the source-frame counter exactly where the position advances (the Loop wrap, the
# non-drop step, the drop-frame step), and the gate is told the engine's pace.
PINNED_TICK_FEEDS = {"MainWindow::playbackHandling": 3}

# Entry points that must force Loop OFF (the autoplay hook is a lambda in the MainWindow constructor).
LOOP_OFF_ENTRY_MARKERS = (
    'forceLoopOffForAutomation( "autoplay" )',
    'forceLoopOffForAutomation( "profile-entry" )',
    'forceLoopOffForAutomation( "profile-look-assist-settle" )',
    'forceLoopOffForAutomation( "profile-exercise-play-action" )',
    'forceLoopOffForAutomation( "gui-smoke-entry" )',
    'forceLoopOffForAutomation( "gui-smoke-measured" )',
)

# The ONLY places the app may trigger / toggle the Play or Loop action programmatically. Each entry pins the
# enclosing function's signature, the exact (comment-stripped, whitespace-normalised) body, and how many
# trigger-class uses it holds. programmaticPlay's body is large, so it is pinned structurally (see the scan).
PINNED_HELPER_BODIES = {
    "void MainWindow::programmaticStop(":
        "{ Q_UNUSED( site ); if( ui->actionPlay->isChecked() ) ui->actionPlay->trigger(); }",
    "void MainWindow::forceLoopOffForAutomation(":
        '{ if( !ui->actionLoop->isChecked() ) return; logInteractionEvent( QStringLiteral("automation.loop_forced_off"), '
        'QStringLiteral("site=%1").arg( QString::fromLatin1( site ) ) ); ui->actionLoop->trigger(); }',
    # Multi-clip sequential playback (AutoPlayNext across user session clips, AutoSessionSmoke across 5-66 clips)
    # cannot call programmaticPlay() for clips 2..N because ProgrammaticPlayLedger enforces one play per process.
    "void MainWindow::uncheckLoopForAutoPlayNext(":
        '{ if( ui->actionLoop->isChecked() ) ui->actionLoop->setChecked( false ); }',
    "void MainWindow::startPlayForAutoPlayNext(":
        '{ if( !ui->actionPlay->isChecked() ) ui->actionPlay->trigger(); }',
    "void MainWindow::startPlayForAutoSessionSmoke(":
        '{ if( !ui->actionPlay->isChecked() ) ui->actionPlay->trigger(); }',
    # PLAYER-FULLSCREEN-CONTROL-BAR-1 r3 (reviewed; key3 owes a look): the fullscreen control bar's Play button. It is
    # USER input like the toolbar button and the context menu (_PLAY_SAFE_BEFORE): the trigger runs only for a mouse
    # event the bar took (the CPU bar widget's own events, or a GL-window event routed from eventFilter), mapped through
    # hitTest / onMouse / route / actionOf. The WHOLE body is pinned, not the one statement, so a second trigger, a
    # changed mapping or a trigger reached without a bar event changes the pin and goes back to review. The bar reads
    # the play state only through isChecked() (no connect on the action: fullscreenBarSyncPlayState).
    "bool MainWindow::fullscreenBarInput(":
        "{ Qt::MouseButton button = Qt::NoButton; Qt::MouseButtons buttons = Qt::NoButton; bool pressCreatedDoubleClick = "
        "false; if( const QMouseEvent *mouse = dynamic_cast<const QMouseEvent *>( event ) ) { button = mouse->button(); "
        "buttons = mouse->buttons(); pressCreatedDoubleClick = mouse->flags().testFlag( Qt::MouseEventCreatedDoubleClick ); "
        "} else if( const QWheelEvent *wheel = dynamic_cast<const QWheelEvent *>( event ) ) { buttons = wheel->buttons(); } "
        "const fullscreen_bar::Part part = fullscreen_bar::hitTest( layout, devicePos ); fullscreen_bar::Action action = "
        "fullscreen_bar::Action::None; if( fromWidget && event->type() == QEvent::Wheel && !fullscreen_bar::claims( "
        "m_fullscreenBarInput, fullscreenBarShown(), event->type(), button, buttons, part ) ) return false; if( fromWidget "
        ") action = fullscreen_bar::onMouse( &m_fullscreenBarInput, event->type(), button, buttons, part ); else if( "
        "!fullscreen_bar::route( &m_fullscreenBarInput, fullscreenBarShown(), event->type(), button, buttons, part, "
        "&action ) ) return false; action = fullscreen_bar::actionOf( action, event->type(), pressCreatedDoubleClick ); "
        "switch( action ) { case fullscreen_bar::Action::TogglePlay: ui->actionPlay->trigger(); "
        "fullscreenBarSyncPlayState(); break; case fullscreen_bar::Action::PrevFrame: ui->actionPreviousFrame->trigger(); "
        "break; case fullscreen_bar::Action::NextFrame: ui->actionNextFrame->trigger(); break; case "
        "fullscreen_bar::Action::ExitFullscreen: ui->actionFullscreen->trigger(); break; case fullscreen_bar::Action::Seek: "
        "{ QSlider *slider = ui->horizontalSliderPosition; const int total = slider->maximum() - slider->minimum() + 1; "
        "slider->setValue( slider->minimum() + fullscreen_bar::seekFrameAt( layout, devicePos.x(), total ) ); "
        # PLAYBACK-INFO-DF-DROPPED-COUNT-1 r3: the seek restarts the overlay's dropped count; it only READS the play state
        "restartDropFrameRunCount( ui->actionPlay->isChecked() ); break; } "
        "case fullscreen_bar::Action::None: break; } return true; }",
}
PROGRAMMATIC_PLAY_SIGNATURE = "bool MainWindow::programmaticPlay("

def _word(word: str) -> str:
    r"""``\bword`` for a literal that starts with a word character, spelled so that the pattern BEGINS with the literal.

    CI-UBUNTU-PLAY-GATE-CLASS-COST-1: a leading ``\b`` hides the literal from the regex engine, which then tries every
    offset of a 2 MB text. ``word(?<!\wword)`` matches at exactly the same offsets and lets it search for the literal."""
    literal = re.escape(word)
    return literal + r"(?<!\w" + literal + ")"


# Safe, reviewed forms: what may follow an occurrence of the action name.
_PLAY_SAFE_AFTER = re.compile(r"\s*->\s*(?:isChecked\s*\(\s*\)|setChecked\s*\(\s*false\s*\))")
# The context menu lists the action for the USER to click (user input is never gated).
_PLAY_SAFE_BEFORE = re.compile(r"addAction\s*\(\s*ui\s*->\s*$")
_LOOP_SAFE_AFTER = re.compile(r"\s*->\s*isChecked\s*\(\s*\)")
_LOOP_SAFE_BEFORE = re.compile(r"addAction\s*\(\s*ui\s*->\s*$")
# Handler calls that start Play: anything but a literal false (the definition / declaration take `bool`).
_HANDLER_START = re.compile(_word("on_actionPlay_") + r"(?:triggered|toggled)\s*\(\s*(?!false\b|bool\b)\S")
_SET_PLAYING = re.compile(_word("setPlaying") + r"\s*\(")
_INVOKE_METHOD = re.compile(_word("invokeMethod") + r"\s*\([^;]*?\w*[Aa]ctionPlay\w*")
# The QKeyEvent TYPE, used as anything but a pointer or a reference to an event Qt already delivered (a handler
# parameter, a cast of the filter's event) -- so every construction spelling is caught without listing spellings:
# parentheses, braces, an array declarator, a template argument (r2 adversary A1 and pass 2 A2). An owning smart
# pointer of a key event is caught too, on purpose (fail-closed: review it here). A type ALIAS of it, pointer or
# not, is caught as well, since an alias can construct one without naming the type.
# r3 (adversary pass on c1216855 A3, advisory): `QKeyEvent const *` / `QKeyEvent const &` is a pointer / reference too.
# r5 (adversary pass on f422d164 A3, advisory): `volatile` qualifies a pointer / reference like `const` does.
_KEY_EVENT_REF_TAIL = r"\s*(?:(?:const|volatile)\b\s*)*[*&]"
_KEY_SYNTH = re.compile(_word("QKeyEvent") + r"\b(?!" + _KEY_EVENT_REF_TAIL + r")"
                        r"|(?:" + _word("using") + r"\s+\w+\s*=|" + _word("typedef") + r"\b)[^;]*\bQKeyEvent\b"
                        r"|" + _word("Key_Space") + r"\b|" + _word("QTest") + r"\s*::\s*key\w*|" + _word("keyClick") + r"\s*\(")
# r5 (adversary pass on f422d164 A2): the pointer / reference exemption hid `std::remove_pointer_t<QKeyEvent*> press{...}`,
# a type trait that names the OBJECT type.
# r6 (adversary pass on 4adb9c0d A1 A2, HUB RULING HUB-TICK 20261118T1142Z): r5 decided the exemption with a backward text
# walk that GUESSED the template context, and every stop character it knew (a C-style cast's `(`, a `{` inside a balanced
# group) let one more spelling scan clean. The rule is inverted and fail-closed: a `QKeyEvent` pointer / reference is a
# delivered-event read ONLY where it is matched POSITIVELY (_key_event_ref_is_delivered_read): (a) a function or lambda
# parameter declarator, or (b) a statement that is exactly a named cast of a delivered event. Everything else -- a
# template argument, a decltype, a C-style cast, a member, a local, a default argument -- is flagged, reviewed here.
_KEY_EVENT_REF = re.compile(_word("QKeyEvent") + r"\b(?=" + _KEY_EVENT_REF_TAIL + r")")
_CLOSE_OF = {"(": ")", "[": "]", "{": "}"}
_CV = r"(?:(?:const|volatile)\b\s*)*"
_ACCESS_LABELS = re.compile(
    r"^\s*(?:(?:(?:public|protected|private)(?:\s+(?:slots|Q_SLOTS))?|signals|Q_SIGNALS)\s*:(?!:)\s*)*")
# A depth-filtered prefix: nested ( ) [ ] { } groups are shown as an empty pair, so only the statement's own tokens remain.
_FUNC_NAME = r"[\w\s:~]*[\w~]"                    # `void StatusDialog::keyPressEvent`, `bool eventFilter`, `~X`
_LAMBDA_INTRO = r"(?:[\w\s:]*=\s*)?\[\]"           # `auto inspect = []` (captures are a nested group)
_DECL_SPECS = (r"(?:\s*(?:(?:const|volatile|override|final|noexcept|mutable|Q_DECL_OVERRIDE)\b|noexcept\s*\(\)"
               r"|->\s*[\w:]+\s*[*&]?))*")
_CTOR_INIT = r"(?:\s*:\s*[\w:]+\s*(?:\(\)|\{\})(?:\s*,\s*[\w:]+\s*(?:\(\)|\{\}))*)?"
_PARAM_LIST_OWNER = re.compile(rf"(?:{_FUNC_NAME}|{_LAMBDA_INTRO})")
# A parenthesis after one of these is an operand, not a parameter list (GCC's __typeof__ even takes a type).
_NOT_A_PARAM_LIST_OWNER = re.compile(
    r"\b(?:decltype|typeof|__typeof__|__typeof|sizeof|alignof|_Alignof|__alignof__|typeid|noexcept|return|throw|co_return"
    r"|co_yield|co_await|new|delete|if|for|while|switch|catch|case|static_assert|requires|operator)$")
# What a brace that opens a BLOCK follows: a function / lambda head, a class / namespace head, a control statement, or
# nothing (a bare block). A brace after anything else (`int{}`, `decltype(0){}`, `+[]{` in a template argument) is an
# expression, so it neither ends a statement nor counts as a plain block context.
_BLOCK_PREFIX = re.compile(
    rf"(?:|(?:class|struct|union|namespace|enum)\b[\w\s:,]*|(?:else\s+)?(?:if|for|while|switch|catch)\s*\(\)"
    rf"|else|do|try|(?:{_FUNC_NAME}|{_LAMBDA_INTRO})\s*\(\){_DECL_SPECS}{_CTOR_INIT})")
# A function body of any return type (`inline QList<ActionBinding> bindings() { ... }`) also ENDS a statement, so the
# next declaration's prefix starts after it. It is not thereby a plain block context: that is _BLOCK_PREFIX, strictly.
_FUNCTION_BODY_HEAD = re.compile(rf"\(\){_DECL_SPECS}{_CTOR_INIT}$")
# (a) one parameter: cv QKeyEvent cv [*&] cv name, nothing else (no default argument, no template, no array).
_KEY_EVENT_PARAM = re.compile(rf"\s*(?:(?:const|volatile)\s+)*QKeyEvent\s*{_CV}[*&]\s*{_CV}(?P<name>\w+)?\s*")
_PARAM_LIST_END = re.compile(
    r"\s*(?:[{;]|=\s*(?:0|default|delete)\b|->|(?:const|volatile|override|final|noexcept|mutable|Q_DECL_OVERRIDE)\b)")
# The members a delivered key event is READ through (r6 adversary pass on c1f09601 A1: anything else -- clone() -- may
# build one). A new member is reviewed here.
_KEY_EVENT_READ_MEMBERS = (r"(?:key|modifiers|accept|ignore|setAccepted|isAccepted|type|text|isAutoRepeat|count|spontaneous"
                           r"|nativeScanCode|nativeVirtualKey|nativeModifiers|keyCombination|matches)\b")
_KEY_EVENT_READ_USE = re.compile(rf"\s*(?:->|\.)\s*{_KEY_EVENT_READ_MEMBERS}\s*\(")   # `.` for a reference
# The one reviewed hand-on: `QDialog::keyPressEvent( event )` (the callee is matched just before its opening parenthesis).
_BASE_KEY_HANDLER_CALL = re.compile(r"\b\w+\s*::\s*(?:keyPressEvent|keyReleaseEvent)\s*$")
# (b) the whole statement: `[cv] QKeyEvent|auto cv* name = <named cast><cv QKeyEvent cv*>( ... );`, the same cast
# assigned to a name, or the cast read through one reviewed member (`return static_cast<QKeyEvent*>( e )->key();`).
# The cast operand is a nested group, scanned on its own (a ref inside it has a parenthesis as its context: flagged).
_KEY_EVENT_CAST = (rf"(?:static_cast|dynamic_cast|reinterpret_cast|const_cast|qobject_cast)\s*<\s*(?:(?:const|volatile)\s+)*"
                   rf"QKeyEvent\s*{_CV}[*&]\s*{_CV}>\s*\(\)")
_KEY_EVENT_CAST_STATEMENT = re.compile(
    rf"\s*(?:(?:(?:const|volatile)\s+)*(?:QKeyEvent|auto)\s*{_CV}[*&]\s*{_CV}(?P<name>\w+)\s*=\s*{_KEY_EVENT_CAST}"
    rf"|(?P<assigned>\w+)\s*=\s*{_KEY_EVENT_CAST}"
    rf"|(?:return\s+|[\w\s:]*\w\s*=\s*)?{_KEY_EVENT_CAST}\s*->\s*{_KEY_EVENT_READ_MEMBERS}\s*\(\))\s*")
# r8: the one operand a named cast of a delivered key event may have -- the delivered event's own identifier.
_BARE_IDENTIFIER = re.compile(r"\s*[A-Za-z_]\w*\s*")
# r6 adversary pass on c1f09601 A1: a type-of operator computes a type from an EXPRESSION, so it can name the object type
# of a delivered key event with no QKeyEvent spelled. No scanned source uses one; a new use is reviewed here.
_TYPE_OF_OPERATOR = re.compile("(?:" + "|".join(map(_word, ("decltype", "typeof", "__typeof__", "__typeof"))) + r")\b")


class _Brackets:
    """The ( ) [ ] { } structure of one comment- and literal-blanked file (preprocessor lines blanked too).

    Angle brackets are NOT tracked: `<` is also a comparison. Nothing here guesses a template context; the exemption is
    granted only on a positive structural match, so any structure this cannot read (an unbalanced file, an unknown
    prefix) leaves the reference flagged."""

    def __init__(self, blank: str) -> None:
        self.text = _DIRECTIVE_LINE.sub(lambda m: " " * len(m.group(0)), blank)
        self.closer: dict[int, int] = {}
        self.opener: dict[int, int] = {}
        self.parent: dict[int, int] = {}
        self.broken = False
        self._prefix_memo: dict[int, tuple[str, list[int]]] = {}
        stack: list[int] = []
        for i, c in enumerate(self.text):
            if c in "([{":
                self.parent[i] = stack[-1] if stack else -1
                stack.append(i)
            elif c in ")]}":
                if not stack or _CLOSE_OF[self.text[stack[-1]]] != c:
                    self.broken = True
                    return
                self.closer[stack[-1]] = i
                self.opener[i] = stack.pop()
        self.broken = bool(stack)

    def enclosing(self, pos: int) -> int:
        """The innermost opener whose group holds `pos` (-1 at file level)."""
        i = pos - 1
        while i >= 0:
            c = self.text[i]
            if c in ")]}":
                i = self.opener[i] - 1
                continue
            if c in "([{":
                return i
            i -= 1
        return -1

    def items(self, start: int, end: int) -> list[tuple[str, int]]:
        """The tokens of [start, end) at that depth: a nested group becomes its empty pair."""
        out: list[tuple[str, int]] = []
        i = start
        while i < end:
            c = self.text[i]
            if c in "([{":
                out.append((c + _CLOSE_OF[c], i))
                i = self.closer[i] + 1
                continue
            out.append((c, i))
            i += 1
        return out

    def prefix(self, pos: int) -> str:
        """The depth-filtered text of the statement that `pos` sits in, from its start up to `pos`.

        A statement starts after its parent opener, a `;`, or a `{ }` group whose own prefix makes it a BLOCK."""
        parent = self.enclosing(pos)
        buf: list[str] = []
        for token, at in self.items(parent + 1, pos):
            if token == ";":
                buf = []
            elif token == "{}" and (_BLOCK_PREFIX.fullmatch(head := _ACCESS_LABELS.sub("", "".join(buf)).strip())
                                    or _FUNCTION_BODY_HEAD.search(head)):
                buf = []
            else:
                buf.append(token)
        return _ACCESS_LABELS.sub("", "".join(buf)).strip()

    def block_context(self, opener: int) -> bool:
        """True when `opener` and every group around it is a BLOCK brace (never a ( ) or [ ] or an expression brace)."""
        while opener != -1:
            if self.text[opener] != "{" or not _BLOCK_PREFIX.fullmatch(self.prefix(opener)):
                return False
            opener = self.parent[opener]
        return True


def _key_event_ref_is_delivered_read(brackets: _Brackets, pos: int) -> tuple[str, int, int] | None:
    """The binding of the `QKeyEvent` pointer / reference at `pos` when it is one of the two reviewed delivered-event reads
    -- (bound name or "", scope start, scope end) -- or None when it is anything else (flagged)."""
    if brackets.broken:
        return None
    text = brackets.text
    parent = brackets.enclosing(pos)
    # (a) a parameter declarator: the innermost group is a parameter list owned by a named function or a lambda, in a
    # plain block context, and the list is followed by what follows a declarator.
    if parent != -1 and text[parent] == "(":
        close = brackets.closer[parent]
        tokens = brackets.items(parent + 1, close)
        flat = "".join(token for token, _ in tokens)
        if "=" in flat or not _PARAM_LIST_END.match(text, close + 1):
            return None
        index = next((k for k, (_, at) in enumerate(tokens) if at == pos), None)
        if index is None:
            return None
        before = "".join(token for token, _ in tokens[:index])
        angle = before.replace("->", "")
        if angle.count("<") != angle.count(">"):     # a comma inside a template argument list is not a parameter break
            return None
        start = before.rfind(",") + 1
        rest = "".join(token for token, _ in tokens[index:])
        end = rest.find(",")
        segment = before[start:] + (rest if end < 0 else rest[:end])
        param = _KEY_EVENT_PARAM.fullmatch(segment)
        if not param:
            return None
        owner = brackets.prefix(parent)
        if not _PARAM_LIST_OWNER.fullmatch(owner) or _NOT_A_PARAM_LIST_OWNER.search(owner):
            return None
        outer = brackets.enclosing(parent)
        if not brackets.block_context(outer):
            return None
        # The parameter's scope is the body that follows the list (none for a declaration).
        for token, at in brackets.items(close + 1, brackets.closer[outer] if outer != -1 else len(text)):
            if token == ";":
                return param.group("name") or "", at, at
            if token == "{}":
                return param.group("name") or "", at, brackets.closer[at]
        return None
    # (b) a named-cast statement in a plain block context.
    if parent != -1 and not brackets.block_context(parent):
        return None
    scope_end = brackets.closer[parent] if parent != -1 else len(text)
    tail: list[tuple[str, int]] = []
    for token, at in brackets.items(pos, scope_end):
        if token == ";":
            statement = _KEY_EVENT_CAST_STATEMENT.fullmatch(brackets.prefix(pos) + "".join(t for t, _ in tail))
            if not statement or not _cast_operand_is_bare_identifier(brackets, tail):
                return None
            return statement.group("name") or statement.group("assigned") or "", at, scope_end
        tail.append((token, at))
    return None


def _cast_operand_is_bare_identifier(brackets: _Brackets, tail: list[tuple[str, int]]) -> bool:
    """r8 (sol r7 blocker): the named-cast statement collapses the cast's operand to an empty `()`, so a cast whose operand
    PRODUCES an event (`static_cast<QKeyEvent*>( event->clone() )`, `( cloneOf( event ) )`) matched as a read of the delivered
    event. The cast is exempt only when its operand is the bare delivered-event identifier: a call, a member access, a
    nested cast, a dereference, a subscript, a qualified name, a grouping or an empty operand is never exempt. `tail` is the
    statement's depth-filtered tokens from the QKeyEvent reference to the `;`; the operand group is the `()` that follows the
    cast's closing `>` (the statement shape was already matched, so there is exactly one such group)."""
    operands = 0
    previous = ""
    for token, at in tail:
        if token == "()" and previous == ">":
            operands += 1
            if not _BARE_IDENTIFIER.fullmatch(brackets.text, at + 1, brackets.closer[at]):
                return False
        if not token.isspace():
            previous = token
    return operands == 1


def _scan_key_event_reads(path: str, blank: str) -> list[str]:
    """r6: every QKeyEvent pointer / reference is a reviewed delivered-event read, and what a read binds is only READ.

    r6 adversary pass on c1f09601 A1: an exempt read bound a name, and a later statement built a key event from it with no
    QKeyEvent spelled (`std::remove_pointer_t<decltype(keyType)> press{...}`, or a lambda that returns its parameter). The
    class is "a delivered key event used to build one", closed fail-closed: a name a read binds is used, in its scope, only
    as `name->` one of the reviewed read members, or as a whole call argument (handing the event on); a dereference, a
    copy, a subscript, a clone, an alias or a return is flagged."""
    problems: list[str] = []
    brackets = None
    bindings: set[tuple[str, int, int]] = set()
    for match in _KEY_EVENT_REF.finditer(blank):
        brackets = brackets or _Brackets(blank)
        binding = _key_event_ref_is_delivered_read(brackets, match.start())
        if binding is None:
            problems.append(f"{path}:{_line_of(blank, match.start())}: synthesized key event (the Play shortcut is Space)")
        elif binding[0]:
            bindings.add(binding)
    for name, start, end in sorted(bindings, key=lambda b: b[1]):
        for use in re.compile(rf"\b{re.escape(name)}\b").finditer(blank, start, end):
            if _KEY_EVENT_READ_USE.match(blank, use.end()):
                continue
            # r6 adversary pass on a91a899d A1 A2: "a whole call argument" took grouping parentheses `(keyEvent)->clone()`
            # for a call and let any callee -- a generic lambda that clones -- take the event. Handing it on is allowed ONLY
            # as the single argument of a qualified base key handler.
            group = brackets.enclosing(use.start())
            if (group != -1 and brackets.text[group] == "(" and blank[group + 1:brackets.closer[group]].strip() == name
                    and _BASE_KEY_HANDLER_CALL.search(blank, max(0, group - 200), group)):
                continue
            problems.append(f"{path}:{_line_of(blank, use.start())}: synthesized key event (the delivered key event `{name}` is "
                            "used as anything but a reviewed member read or the argument of a base key handler: a copy, a "
                            "clone or a type computed from it builds a key event)")
    return problems
# r3 (adversary pass on fce56625 A2, advisory): a module-qualified include (<QtGui/QKeyEvent>) is an include too.
_KEY_EVENT_INCLUDE = re.compile(r'#\s*include\s*[<"]\s*(?:\w+/)*QKeyEvent\s*[>"]')
# PLAYER-STANDARD-SHORTCUT-MAP-1: Space is BOUND as the Play shortcut in the one player key table
# (PlayerShortcutBinding::bindings(), handed to QAction::setShortcuts(); before, MainWindow.ui carried it). A binding is
# not an event. Only the ``Key_Space`` inside the exact (comment-stripped, whitespace-normalised) table STATEMENT
# pinned here, at the reviewed path and EXACT count, is exempt from the synthesized-key scan. r2 adversary A1: keying
# on the bare ``QKeySequence( Qt::Key_Space )`` expression let it move into a lambda or a modified-Space sequence and
# still pass. A second binding, a binding in another file, the expression outside its statement, a modified-Space
# sequence or a QKeyEvent / QTest call built with Key_Space still fails.
PINNED_KEY_SPACE_BINDINGS = {
    "platform/qt/PlayerShortcutBinding.h": (
        'table << ActionBinding{ QStringLiteral( "actionPlay" ), '
        '{ { QKeySequence( Qt::Key_Space ), KeyKind::Primary } } };', 1),
}
_SPACE_BINDING = re.compile(_word("QKeySequence") + r"\s*\(\s*Qt\s*::\s*Key_Space\s*\)")


def _statement_pattern(statement: str) -> re.Pattern[str]:
    """A whole-token regex for a pinned, whitespace-normalised statement: whitespace may vary, nothing else."""
    tokens = re.findall(r'"(?:[^"\\]|\\.)*"|\w+|[^\w\s]', statement)   # a string literal is one token
    return re.compile(r"(?<!\w)" + r"\s*".join(re.escape(token) for token in tokens))
# r2 adversary pass 2 A1: a macro over a token of the pinned statement (``#define QKeySequence(key) ...``) changes the
# binding while the text still matches. Any #define of one of those identifiers, in any scanned source, fails.
SPACE_BINDING_STATEMENT_IDENTIFIERS = frozenset(
    token for statement, _ in PINNED_KEY_SPACE_BINDINGS.values() for token in re.findall(r"[A-Za-z_]\w*", statement))
# r3 (adversary pass on fce56625 A1): a form feed and a vertical tab are whitespace to the preprocessor too.
_DEFINE = re.compile(r"^[ \t\f\v]*#[ \t\f\v]*define[ \t\f\v]+([A-Za-z_]\w*)", re.MULTILINE)
# r3 (adversary pass 3 A1, HUB RULING HUB-TICK 20261118T1142Z): a digraph `%:define` or a spliced `#de\<nl>fine` re-spelled
# that macro. The scan guards against an accidental or refactor-made synthesized Play key, not deliberate obfuscation, so
# the class is closed with one fail-closed rule instead of a preprocessor: in the ONE pinned key-table file a directive
# other than the include guard, an #include and the reviewed Windows-only key (`#ifdef Q_OS_WIN` / `#endif`, by exact
# count) fails, and so does any digraph %:, any trigraph, or any line ending in a backslash, anywhere in the file
# (comments and literals included: a spliced comment swallows the next line). Other files keep the _DEFINE check only.
KEY_TABLE_SOURCE = "platform/qt/PlayerShortcutBinding.h"
KEY_TABLE_REVIEWED_DIRECTIVES = {
    "#ifndef PLAYERSHORTCUTBINDING_H": 1, "#define PLAYERSHORTCUTBINDING_H": 1, "#ifdef Q_OS_WIN": 1, "#endif": 2}
_DIRECTIVE_LINE = re.compile(r"^[ \t\f\v]*#.*$", re.MULTILINE)
# r3 (adversary pass on c1216855 A1): a quoted include of an unscanned fragment carried a macro over the statement.
# r5 (adversary pass on f422d164 A1): the r3 SHAPE rule (any Qt-looking or lowercase extensionless name) still admitted an
# extensionless project fragment (<shortcut_compat>) that no loader scans. The key table now includes ONLY these headers,
# by exact name (what platform/qt/PlayerShortcutBinding.h includes today): a new include is a change reviewed here.
KEY_TABLE_REVIEWED_INCLUDES = frozenset({
    "QAbstractButton", "QAbstractItemView", "QAbstractSlider", "QAbstractSpinBox", "QAction", "QApplication", "QComboBox",
    "QCoreApplication", "QDebug", "QDialog", "QDialogButtonBox", "QDockWidget", "QEvent", "QHeaderView", "QKeyEvent",
    "QKeySequence", "QLineEdit", "QList", "QMenu", "QPlainTextEdit", "QPointer", "QShortcut", "QStringList",
    "QTableWidget", "QTextEdit", "QVBoxLayout", "QWidget", "algorithm", "cmath"})
_INCLUDE_DIRECTIVE = re.compile(r"#\s*include\s*<\s*(\w+)\s*>")
# r3 (adversary pass on fce56625 A1): a form feed / vertical tab before `#` hid a directive. Fail-closed on the class:
# ANY control character but tab, newline and carriage return, anywhere in the key table.
_PREPROCESSOR_RESPELL = re.compile(r"%:|\?\?[=/'()!<>\-]|\\[ \t\r]*$|[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]", re.MULTILINE)
# r3 (adversary pass 3 A2, same ruling): a grouped `(qApp->notify)( w, e )` or `(QCoreApplication::sendEvent)(...)` escaped
# a `name(` match. EVERY identifier mention of a dispatch name is counted against the pinned sites: a call, a grouping, a
# member pointer alike.
_EVENT_POST = re.compile("(" + "|".join(map(_word, ("postEvent", "sendEvent", "sendSpontaneousEvent", "notify"))) + r")\b")
# The event dispatches that exist today: MyApplication's event filter forwarding to the main window, and the two
# Look Assist analysis holds, which re-post at landing a clone of an event the user or the OS already delivered
# (LookAssistAnalysisPump.h: held input; MainWindow.cpp: a held FileOpen). Neither makes up an event.
# r3: the two local std::function callables NAMED notify are mentions too, pinned by file and count (reviewed: neither
# dispatches a QEvent): FocusPixelMapManager.cpp's download-ready callback (parameter, capture, call) and
# SyncDownloadWaiter.h's resolve callable (declaration, hand-off to connectReady).
PINNED_EVENT_SITES = {
    ("platform/qt/MyApplication.h", "sendEvent"): 1,
    ("platform/qt/LookAssistAnalysisPump.h", "postEvent"): 1,
    ("platform/qt/MainWindow.cpp", "postEvent"): 1,
    ("platform/qt/FocusPixelMapManager.cpp", "notify"): 3,
    ("platform/qt/SyncDownloadWaiter.h", "notify"): 2,
    # PLAYER-FULLSCREEN-CONTROL-BAR-1 r3 (reviewed; key3 owes a look): FullscreenControlBarWidget::forwardWheelToView
    # hands a wheel the bar does not take (a gesture begun elsewhere) to the view's viewport: a QWheelEvent cloned from
    # the one Qt just delivered, same global position and deltas. It makes up no event and never a key event.
    ("platform/qt/FullscreenControlBar.cpp", "sendEvent"): 1,
}


def _scan_key_table_preprocessor(path: str, text: str, keep: str) -> list[str]:
    """r3 A1: the fail-closed preprocessor rule for the one pinned key-table file."""
    problems: list[str] = []
    for match in _PREPROCESSOR_RESPELL.finditer(text):
        problems.append(f"{path}:{_line_of(text, match.start())}: a digraph %:, a trigraph or a line splice in the key "
                        "table (fail-closed: the preprocessor can re-spell the reviewed binding)")
    seen: dict[str, int] = {}
    for match in _DIRECTIVE_LINE.finditer(keep):
        directive = re.sub(r"^#\s*", "#", _normalise(match.group(0)))
        include = _INCLUDE_DIRECTIVE.fullmatch(directive)
        if include and include.group(1) in KEY_TABLE_REVIEWED_INCLUDES:
            continue
        if directive in KEY_TABLE_REVIEWED_DIRECTIVES:
            seen[directive] = seen.get(directive, 0) + 1
            continue
        problems.append(f"{path}:{_line_of(keep, match.start())}: preprocessor directive `{directive}` in the key table "
                        "(only the include guard, an #include of a header in KEY_TABLE_REVIEWED_INCLUDES and the reviewed "
                        "#ifdef Q_OS_WIN / #endif are allowed)")
    for directive, expected in KEY_TABLE_REVIEWED_DIRECTIVES.items():
        if seen.get(directive, 0) != expected:
            problems.append(f"{path}: reviewed preprocessor directive `{directive}` x{seen.get(directive, 0)}, pinned "
                            f"x{expected} (a directive change is reviewed in app_play_scan.py KEY_TABLE_REVIEWED_DIRECTIVES)")
    return problems
_ACTION_PLAY = re.compile(_word("actionPlay") + r"\b")
_ACTION_LOOP = re.compile(_word("actionLoop") + r"\b")
_GATED_CALL = re.compile(_word("programmaticPlay") + r'\s*\(\s*"([^"]+)"\s*,')
_WALL_CLOCK_PLAY_LOOP = re.compile(_word("while") + r"\s*\([^{;]*\belapsed\s*\(\s*\)[^{;]*\bactionPlay\b"
                                   r"|" + _word("while") + r"\s*\([^{;]*\bactionPlay\b[^{;]*\belapsed\s*\(\s*\)")
_STOP_CALL = re.compile(r'programmaticStop\s*\(\s*"([^"]+)"')


_DIGITS = "0123456789"
# C++14 [lex.ppnumber]: pp-number: digit | . digit | pp-number (digit | identifier-nondigit | ' digit | ' nondigit | e+ | e- | p+ | p- | .)
_PP_NUMBER = re.compile(r"\.?[0-9](?:[eEpP][+-]|'[0-9A-Za-z_]|[0-9A-Za-z_.])*")


# CI-UBUNTU-PLAY-GATE-CLASS-COST-1: the only characters that can start a comment, a literal or a number. Every run of
# other characters is copied to both outputs as it is, in one slice.
_STRIP_STOP = re.compile(r"""[/R"'0-9.]""")
# Inside a literal, only the closing quote, a backslash or a newline changes anything.
_LITERAL_STOP = {'"': re.compile(r'["\\\n]'), "'": re.compile(r"['\\\n]")}
_NOT_NEWLINE = re.compile(r"[^\n]")


# CI-UBUNTU-PLAY-GATE-CLASS-COST-1: the result depends on the text alone, so it is kept for the process KEYED ON THE TEXT
# (never on a path: the tests feed mutated texts under the real paths). A scan reads about 30 distinct texts; the bound
# leaves room for those and drops the one-off mutants.
# The key is a plain str, which every reader and test hands in (a str subclass with its own equality is not an input).
@functools.lru_cache(maxsize=48)
def strip_cpp(text: str) -> tuple[str, str]:
    """(code with comments removed and string/char literals BLANKED, code with comments removed and literals kept).

    Both keep every newline so offsets map to line numbers. A tokenizer, not a regex: ``//`` inside a string is
    not a comment, ``/*`` inside a string is not a comment, escapes and raw strings are honoured.
    """
    blank: list[str] = []
    keep: list[str] = []
    i, n = 0, len(text)
    while i < n:
        stop = _STRIP_STOP.search(text, i)
        upto = stop.start() if stop else n
        if upto > i:
            blank.append(text[i:upto])
            keep.append(text[i:upto])
            i = upto
            continue
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            newline = text.find("\n", i)
            i = n if newline < 0 else newline
            continue
        if c == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            newlines = "\n" * text.count("\n", i, end)
            blank.append(newlines)
            keep.append(newlines)
            blank.append(" ")
            keep.append(" ")
            i = end
            continue
        if c == "R" and nxt == '"':   # raw string R"delim( ... )delim"
            m = re.compile(r'R"([^()\\ ]{0,16})\(').match(text, i)
            if m:
                close = ")" + m.group(1) + '"'
                end = text.find(close, m.end())
                end = n if end < 0 else end + len(close)
                blank.append(_NOT_NEWLINE.sub(" ", text[i:end]))
                keep.append(text[i:end])
                i = end
                continue
        # r7 (sol r6 blocker): a C++14 digit separator (`1'000`, `0x1'000`, `1'000.5f`) is part of the number, never a
        # character-literal opener. A pp-number begins at a digit (or `.digit`) that does not continue an identifier, so
        # `u8'x'` / `L'x'` (the digit 8 continues the identifier u8) stay literals; it is consumed whole, as [lex.ppnumber].
        if (c in _DIGITS or (c == "." and nxt != "" and nxt in _DIGITS)) and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            number = _PP_NUMBER.match(text, i)
            blank.append(number.group(0))
            keep.append(number.group(0))
            i = number.end()
            continue
        if c in "\"'":
            quote = c
            j = i + 1
            while j < n:
                stop = _LITERAL_STOP[quote].search(text, j)
                if stop is None:
                    j = n
                    break
                j = stop.start()
                if text[j] == quote:
                    break
                if text[j] == "\\":
                    j += 1
                if j < n and text[j] == "\n":
                    break   # unterminated: stop at the line end rather than swallow the file
                j += 1
            j = min(n, j + 1)
            blank.append(quote)
            blank.append(_NOT_NEWLINE.sub(" ", text[i + 1:j - 1]))
            blank.append(quote)
            keep.append(text[i:j])
            i = j
            continue
        blank.append(c)
        keep.append(c)
        i += 1
    return "".join(blank), "".join(keep)


def _line_of(code: str, offset: int) -> int:
    return code.count("\n", 0, offset) + 1


def _call_second_argument(keep: str, open_paren: int) -> str:
    """The (normalised) text of the SECOND top-level argument of the call whose '(' is at ``open_paren``."""
    depth = 0
    commas: list[int] = []
    end = len(keep)
    for index in range(open_paren, len(keep)):
        ch = keep[index]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
            if depth == 0:
                end = index
                break
        elif ch == "," and depth == 1:
            commas.append(index)
    if not commas:
        return ""
    return _normalise(keep[commas[0] + 1:end])


_FUNCTION_START = re.compile(r"(?m)^(?:[A-Za-z_][^\n;{}()]*?\s)?(?:MainWindow)::(~?\w+)\s*\(")


_PARENS = re.compile(r"[()]")
_BRACES = re.compile(r"[{}]")
_BODY_OR_END = re.compile(r"[{;]")


def _group_close(code: str, start: int, brackets: re.Pattern[str], opener: str) -> int:
    """The offset at which the depth counted from ``start`` returns to 0 on a closing bracket, len(code) when it never does."""
    depth = 0
    for match in brackets.finditer(code, start):
        if match.group(0) == opener:
            depth += 1
        else:
            depth -= 1
            if depth == 0:
                return match.start()
    return len(code)


# CI-UBUNTU-PLAY-GATE-CLASS-COST-1: kept for the process, keyed on the blanked text itself (four scans of one text ask for it).
# A plain str, as for strip_cpp.
@functools.lru_cache(maxsize=8)
def _function_spans(blank: str) -> tuple[tuple[int, int, str], ...]:
    spans: list[tuple[int, int, str]] = []
    for match in _FUNCTION_START.finditer(blank):
        index = _group_close(blank, match.end() - 1, _PARENS, "(")
        body = _BODY_OR_END.search(blank, index + 1)
        if body is None or body.group(0) == ";":
            continue
        end = _group_close(blank, body.start(), _BRACES, "{")
        spans.append((body.start(), end + 1, "MainWindow::" + match.group(1)))
    return tuple(spans)


def function_spans(blank: str) -> list[tuple[int, int, str]]:
    """(body start, body end, 'MainWindow::name') of every column-0 MainWindow:: definition in comment-stripped code."""
    return list(_function_spans(blank))


def _enclosing(spans: list[tuple[int, int, str]], offset: int) -> str:
    for start, end, name in spans:
        if start <= offset < end:
            return name
    return "<file scope>"


def _matching_brace(code: str, open_brace: int) -> int:
    depth = 0
    for index in range(open_brace, len(code)):
        if code[index] == "{":
            depth += 1
        elif code[index] == "}":
            depth -= 1
            if depth == 0:
                return index
    return len(code)


def _normalise(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


def function_span(code: str, signature: str) -> tuple[int, int] | None:
    """(start, end) offsets of the body of the function whose definition starts with ``signature``."""
    at = code.find(signature)
    if at < 0:
        return None
    brace = code.find("{", at)
    if brace < 0:
        return None
    depth = 0
    for index in range(brace, len(code)):
        if code[index] == "{":
            depth += 1
        elif code[index] == "}":
            depth -= 1
            if depth == 0:
                return brace, index + 1
    return None


def function_body(text: str, signature: str) -> str:
    """The comment-stripped body (literals kept) of a function, '' when absent."""
    _, keep = strip_cpp(text)
    span = function_span(keep, signature)
    return keep[span[0]:span[1]] if span else ""


def scan_app_play_sources(sources: dict[str, str]) -> list[str]:
    problems: list[str] = []
    site_counts: dict[str, int] = {}
    site_args: dict[str, list[str]] = {}
    stop_counts: dict[str, int] = {}
    event_counts: dict[tuple[str, str], int] = {}

    main_window_text = sources.get("platform/qt/MainWindow.cpp", "")
    main_blank, main_keep = strip_cpp(main_window_text)
    allowed_spans: list[tuple[int, int, str]] = []   # spans in MainWindow.cpp where a trigger-class use is pinned

    # ---- the pinned helper bodies and the structurally pinned gate --------------------------------------
    for signature, expected in PINNED_HELPER_BODIES.items():
        span = function_span(main_keep, signature)
        if span is None:
            problems.append(f"pinned helper not found: {signature}")
            continue
        actual = _normalise(main_keep[span[0]:span[1]])
        if actual != expected:
            problems.append(f"pinned helper body changed (re-review it, then update the pin): {signature} => {actual}")
        allowed_spans.append((span[0], span[1], signature))

    gate_span = function_span(main_keep, PROGRAMMATIC_PLAY_SIGNATURE)
    if gate_span is None:
        problems.append("MainWindow::programmaticPlay not found")
    else:
        body = main_keep[gate_span[0]:gate_span[1]]
        normalised = _normalise(body)
        trigger_count = len(re.findall(r"actionPlay\s*->\s*trigger\s*\(", body))
        if trigger_count != 1:
            problems.append(f"programmaticPlay must hold exactly one Play trigger, found {trigger_count}")
        trigger_at = body.find("actionPlay->trigger()")
        # The gate, in order: evaluate the window, THEN (and only for a Play that is not already running with a
        # passing window) admit to the ledger, THEN trigger. Exact statements are pinned so a `false &&` or a
        # commented-out guard cannot survive.
        # Distinguish the initial short-window refusal from the recheck after
        # the GUI event pump. Either call alone would mask removal of the other.
        ordered = ("auto verdict = checkPlayableWindow( site, requestedSeconds );",
                   "if( verdict.ok ) { lookReady = waitForAutomatedLookAssist( site );",
                   "if( lookReady ) verdict = checkPlayableWindow( site, requestedSeconds );",
                   "if( alreadyPlaying && verdict.ok ) {",
                   "if( !m_programmaticPlayLedger.admit( verdict ) )")
        # Pin the continuous path from entry through the second check. Finding
        # each line separately also matches a dead branch around either check.
        entry = ("{ QScopedValueRollback<QElapsedTimer> playBudget( m_automatedLookWaitTimer ); "
                 + ordered[0] + " bool lookReady = true; " + ordered[1] + " " + ordered[2])
        # Match the continuous decision path. Counting assignments alone misses
        # an unreachable refusal or a later write through an alias of verdict.ok.
        admission = (entry
                     + " if( lookReady && !m_preparedSmokeGrade.isEmpty()"
                     " && m_preparedSmokeGrade != automatedGradeSnapshot() ) {"
                     ' m_lastPlayGateRefusalMessage = QStringLiteral("LOOK_ASSIST_TARGET_CHANGED");'
                     " lookReady = false; } if( lookReady && !automatedLookBudgetAvailable() ) {"
                     ' m_lastPlayGateRefusalMessage = QStringLiteral("LOOK_ASSIST_TIMEOUT");'
                     " lookReady = false; } } const bool alreadyPlaying = ui->actionPlay->isChecked();"
                     ' if( !lookReady ) { verdict.ok = false; verdict.reason = "LOOK_ASSIST_NOT_READY"; } '
                     + ordered[3] + ' verdict.ok = false; verdict.reason = "PLAY_ALREADY_RUNNING"; } '
                     + ordered[4] + " {")
        if not normalised.startswith(admission):
            problems.append("programmaticPlay must preserve the readiness result through admission")
        # A return token anywhere before Play cannot prove either refusal
        # exits. Pin both branches and the path between them, including the
        # synchronous reservation trace that can consume the remaining time.
        refusals = _normalise("""
            if( alreadyPlaying ) programmaticStop( site );
            reportPlayRefusal( site, verdict, lookReady );
            return false;
        }
        logInteractionEvent(
            QStringLiteral("play_gate.reserved"),
            QStringLiteral("site=%1 clip_seconds=%2 playable_seconds=%3 required_seconds=%4 position=%5 cut_in=%6 cut_out=%7 required_source_frames=%8 playable_frames=%9 pace_fps=%10 pace_mode=%11")
                .arg( QString::fromLatin1( site ) )
                .arg( verdict.clipSeconds, 0, 'f', 3 )
                .arg( verdict.playableSeconds, 0, 'f', 3 )
                .arg( verdict.requiredSeconds, 0, 'f', 3 )
                .arg( ui->horizontalSliderPosition->value() )
                .arg( ui->spinBoxCutIn->value() )
                .arg( ui->spinBoxCutOut->value() )
                .arg( static_cast<qlonglong>( verdict.requiredFrames ) )
                .arg( verdict.playableFrames )
                .arg( verdict.paceFps, 0, 'f', 3 )
                .arg( automationPlayPaceMode() == playback_frame_range::PlayPaceMode::MeasuredInformational
                      ? QStringLiteral( "informational" ) : QStringLiteral( "gated" ) ) );
        if( !automatedLookBudgetAvailable() )
        {
            --m_programmaticPlayLedger.admitted;
            recordAutomatedLookRefusal( site, QStringLiteral("LOOK_ASSIST_TIMEOUT") );
            return false;
        }
        """)
        if not normalised.startswith(admission + " " + refusals):
            problems.append("programmaticPlay must exit both the ledger refusal and the final timeout")
        if not normalised.startswith(entry):
            problems.append("programmaticPlay must contain the live initial and post-wait window checks at entry")
        last = -1
        for needed in ordered:
            at = normalised.find(needed)
            if at < 0 or at < last:
                problems.append(f"programmaticPlay must contain, in order, the statement: {needed}")
            last = max(last, at)
        trigger_norm = normalised.find("actionPlay->trigger()")
        if trigger_norm < 0 or trigger_norm < last:
            problems.append("programmaticPlay must trigger Play only AFTER the window check and the ledger admission")
        if "return false" not in body[:trigger_at if trigger_at > 0 else len(body)]:
            problems.append("programmaticPlay has no refusal path before the Play trigger")
        # An already-running Play must not be adopted before the window is evaluated (fable ALREADY-PLAYING-1).
        early_return = re.search(r"actionPlay\s*->\s*isChecked\s*\(\s*\)\s*\)\s*return\s+true", body)
        if early_return:
            problems.append("programmaticPlay returns true for an already-running Play without evaluating the window")
        allowed_spans.append((gate_span[0], gate_span[1], PROGRAMMATIC_PLAY_SIGNATURE))

    # ---- every file: the whole-text scans ----------------------------------------------------------------
    for path, text in sources.items():
        if path == HEADER_SOURCE:
            continue
        blank, keep = (main_blank, main_keep) if path == "platform/qt/MainWindow.cpp" else strip_cpp(text)
        spans = allowed_spans if path == "platform/qt/MainWindow.cpp" else []

        def inside_pinned(offset: int) -> bool:
            return any(start <= offset < end for start, end, _ in spans)

        for match in _ACTION_PLAY.finditer(blank):
            if _PLAY_SAFE_AFTER.match(blank, match.end()) or _PLAY_SAFE_BEFORE.search(blank[max(0, match.start() - 40):match.start()]):
                continue
            if inside_pinned(match.start()):
                continue
            problems.append(
                f"{path}:{_line_of(blank, match.start())}: unreviewed use of the Play action (a trigger, an alias,"
                f" a connect, anything but isChecked()/setChecked(false) outside the pinned helpers): "
                f"{_normalise(blank[match.start():match.start() + 70])}")
        for match in _ACTION_LOOP.finditer(blank):
            if _LOOP_SAFE_AFTER.match(blank, match.end()) or _LOOP_SAFE_BEFORE.search(blank[max(0, match.start() - 40):match.start()]):
                continue
            if inside_pinned(match.start()):
                continue
            problems.append(
                f"{path}:{_line_of(blank, match.start())}: unreviewed use of the Loop action (anything but isChecked()"
                f" outside the one pinned unchecker): {_normalise(blank[match.start():match.start() + 70])}")
        for match in _HANDLER_START.finditer(blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: direct call of the Play handler that is not a stop")
        for match in _SET_PLAYING.finditer(blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: setPlaying( call")
        for match in _INVOKE_METHOD.finditer(keep):
            problems.append(f"{path}:{_line_of(keep, match.start())}: invokeMethod naming the Play action")
        # blank and keep are offset-aligned (literals are blanked in place), so a span found in keep -- where the
        # statement's "actionPlay" literal is still visible -- is a span in blank.
        space_bindings = len(_SPACE_BINDING.findall(blank))
        pinned_statement, reviewed_bindings = PINNED_KEY_SPACE_BINDINGS.get(path, ("", 0))
        statement_spans = ([(m.start(), m.end()) for m in _statement_pattern(pinned_statement).finditer(keep)]
                           if pinned_statement else [])
        # r5 (sol r4 blocker): the exact-count checks fail ZERO too. A pinned path has reviewed_bindings > 0, so a deleted or
        # retargeted binding (count 0) is a mismatch; a path that is not pinned has reviewed_bindings == 0 as before.
        if space_bindings != reviewed_bindings:
            problems.append(f"{path}: {space_bindings} Space shortcut binding(s), {reviewed_bindings} reviewed "
                            "(a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)")
        if pinned_statement and len(statement_spans) != reviewed_bindings:
            problems.append(f"{path}: the reviewed Space binding statement x{len(statement_spans)}, pinned "
                            f"x{reviewed_bindings} (a new binding is reviewed in app_play_scan.py PINNED_KEY_SPACE_BINDINGS)")
        bindings_reviewed = space_bindings == reviewed_bindings == len(statement_spans)
        for match in _DEFINE.finditer(blank):
            if match.group(1) in SPACE_BINDING_STATEMENT_IDENTIFIERS:
                problems.append(f"{path}:{_line_of(blank, match.start())}: #define of {match.group(1)}, a token of the "
                                "reviewed Space binding statement")
        if path == KEY_TABLE_SOURCE:
            problems.extend(_scan_key_table_preprocessor(path, text, keep))
        include_spans = [(m.start(), m.end()) for m in _KEY_EVENT_INCLUDE.finditer(blank)]
        for match in _KEY_SYNTH.finditer(blank):
            if bindings_reviewed and match.group(0) == "Key_Space" and any(
                    start <= match.start() < end for start, end in statement_spans):
                continue
            if any(start <= match.start() < end for start, end in include_spans):
                continue
            problems.append(f"{path}:{_line_of(blank, match.start())}: synthesized key event (the Play shortcut is Space)")
        problems.extend(_scan_key_event_reads(path, blank))
        for match in _TYPE_OF_OPERATOR.finditer(blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: type-of operator {match.group(0)} (a type computed from "
                            "an expression can name a delivered key event's type with no QKeyEvent spelled; reviewed in "
                            "app_play_scan.py)")
        for match in _EVENT_POST.finditer(blank):
            key = (path, match.group(1))
            event_counts[key] = event_counts.get(key, 0) + 1
        for match in _GATED_CALL.finditer(keep):
            site_counts[match.group(1)] = site_counts.get(match.group(1), 0) + 1
            site_args.setdefault(match.group(1), []).append(_call_second_argument(keep, match.start() + match.group(0).index("(")))
        for match in _WALL_CLOCK_PLAY_LOOP.finditer(blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: a wait loop decides a Play on a wall clock (elapsed() with the Play action); "
                            "automation waits on programmaticPlayState (the engine's source-frame count)")
        for match in re.finditer(_word("playHoldReachedFloor") + r"\b", blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: playHoldReachedFloor is the retired wall-clock predicate")
        for match in _STOP_CALL.finditer(keep):
            stop_counts[match.group(1)] = stop_counts.get(match.group(1), 0) + 1

    for key, count in event_counts.items():
        if PINNED_EVENT_SITES.get(key, 0) != count:
            problems.append(f"event dispatch {key[1]} in {key[0]} x{count}: not a pinned site (the Play shortcut can be synthesized)")
    # r5 (fable key3 r4, APP-PLAY-SCAN-VANISHED-EVENT-PIN-1): a pinned site in a scanned file whose mentions all vanished has no
    # observed count, so the loop above never saw it. Iterate the pinned table too: zero is a count other than the pinned one.
    for (pinned_path, pinned_name), pinned_count in PINNED_EVENT_SITES.items():
        if pinned_path in sources and (pinned_path, pinned_name) not in event_counts:
            problems.append(f"event dispatch {pinned_name} in {pinned_path} x0, pinned x{pinned_count} (a pinned site vanished: "
                            "re-review it in app_play_scan.py PINNED_EVENT_SITES)")

    # ---- the reviewed site tables ------------------------------------------------------------------------
    reviewed_counts = {site: count for site, (count, _) in REVIEWED_PROGRAMMATIC_PLAY_SITES.items()}
    if site_counts != reviewed_counts:
        problems.append(f"programmaticPlay sites {sorted(site_counts.items())} != reviewed {sorted(reviewed_counts.items())}")
    for site, (_, expression) in REVIEWED_PROGRAMMATIC_PLAY_SITES.items():
        for argument in site_args.get(site, []):
            if argument != expression:
                problems.append(f"programmaticPlay site {site}: requested window `{argument}` must be exactly `{expression}`")
    if stop_counts != REVIEWED_PROGRAMMATIC_STOP_SITES:
        problems.append(f"programmaticStop sites {sorted(stop_counts.items())} != reviewed "
                        f"{sorted(REVIEWED_PROGRAMMATIC_STOP_SITES.items())}")
    for marker in LOOP_OFF_ENTRY_MARKERS:
        if marker not in main_keep:
            problems.append(f"missing Loop-off at an automation entry: {marker}")
    problems.extend(_scan_stop_sites(main_blank, main_keep))
    problems.extend(_scan_counter_writes(main_blank, main_keep))
    problems.extend(_scan_counter_macros(sources, main_blank))
    problems.extend(_scan_budget_writes(main_blank))
    problems.extend(_scan_verdict_latch(main_blank))
    problems.extend(_scan_header_members(sources.get(HEADER_SOURCE, "")))
    problems.extend(_scan_main_pins(sources.get("platform/qt/main.cpp", "")))
    # Interactive handlers are never gated.
    for signature in ("void MainWindow::on_actionPlay_triggered(bool checked)",
                      "void MainWindow::on_actionPlay_toggled(bool checked)"):
        span = function_span(main_keep, signature)
        if span and "programmaticPlay(" in main_keep[span[0]:span[1]]:
            problems.append(f"{signature} is a user-input handler and must not be gated")
    return problems


def _scan_stop_sites(blank: str, keep: str) -> list[str]:
    """ENFORCE-3: every Play stop by enclosing function, the pinned wait statements, the wait loops, the tick feeds."""
    problems: list[str] = []
    if not blank:
        return problems
    spans = function_spans(blank)
    counts: dict[str, list[int]] = {}
    patterns = (
        re.compile(_word("actionPlay") + r"\s*->\s*setChecked\s*\(\s*false\s*\)"),
        re.compile(_word("on_actionPlay_triggered") + r"\s*\(\s*false\s*\)"),
        re.compile(_word("programmaticStop") + r'(?<!::programmaticStop)\s*\('),
    )
    for slot, pattern in enumerate(patterns):
        for match in pattern.finditer(blank):
            counts.setdefault(_enclosing(spans, match.start()), [0, 0, 0])[slot] += 1
    for function, found in sorted(counts.items()):
        expected = REVIEWED_PLAY_STOPS.get(function)
        if expected is None:
            problems.append(f"unreviewed Play stop in {function}: raw setChecked(false) x{found[0]}, "
                            f"on_actionPlay_triggered(false) x{found[1]}, programmaticStop x{found[2]}")
        elif tuple(found) != expected:
            problems.append(f"Play stop sites in {function} are {tuple(found)} but the reviewed pin is {expected}")
    for function, expected in REVIEWED_PLAY_STOPS.items():
        if function not in counts and any(expected):
            problems.append(f"reviewed Play stop site vanished from {function} (pin {expected})")

    by_name = {name: (start, end) for start, end, name in spans}
    for function, statements in PINNED_STOP_STATEMENTS.items():
        span = by_name.get(function)
        if span is None:
            problems.append(f"pinned stop function not found: {function}")
            continue
        body = _normalise(keep[span[0]:span[1]])
        for statement in statements:
            occurrences = body.count(statement)
            if occurrences != 1:
                problems.append(f"{function}: pinned stop statement occurs {occurrences}x (must be exactly once): {statement[:110]}...")

    for function, loops in PINNED_WAIT_LOOPS.items():
        span = by_name.get(function)
        if span is None:
            problems.append(f"pinned wait-loop function not found: {function}")
            continue
        body = keep[span[0]:span[1]]
        for header, breaks in loops:
            at = body.find(header)
            if at < 0 or body.count(header) != 1:
                problems.append(f"{function}: wait loop `{header}` must occur exactly once")
                continue
            open_brace = body.find("{", at)
            region = body[at:_matching_brace(body, open_brace) + 1]
            found_breaks = len(re.findall(r"\bbreak\s*;", region))
            if found_breaks != breaks:
                problems.append(f"{function}: wait loop `{header}` holds {found_breaks} break(s), pinned {breaks}")
            if _STOP_OR_START_IN_LOOP.search(region):
                problems.append(f"{function}: wait loop `{header}` contains a call that stops or starts Play")

    for function, feeds in PINNED_TICK_FEEDS.items():
        span = by_name.get(function)
        found = keep[span[0]:span[1]].count("m_sourceAdvance.noteEngineTick(") if span else -1
        if found != feeds:
            problems.append(f"{function}: the engine tick feeds the source-frame counter {found}x, pinned {feeds}")
    return problems


# ENFORCE-3 round 2 (fable H2): the WRITE PINS. m_sourceAdvance (the engine's source-frame count) and
# m_playRequiredSourceFrames (what the admitted Play must consume) decide every stop and every receipt, so they may be
# written only here, by enclosing function and kind: ``reset`` = ``m_sourceAdvance = SourceFrameAdvanceCounter();``,
# ``begin`` = ``m_sourceAdvance.begin(``, ``tick`` = ``m_sourceAdvance.noteEngineTick(``, ``required`` =
# ``m_playRequiredSourceFrames = verdict.requiredFrames;``. Reads (``.consumed()``, ``.startFrame``) are free. HFR-NATIVE-60FPS-FULLRES-1 r30 fix
# iteration 2 (adversary A1 on aa598479): ``.armed`` and ``.highWater`` are read at ONE reviewed site only, PINNED_COUNTER_READS -- the conform line's
# engine_target, ``m_sourceAdvance.armed ? m_sourceAdvance.highWater : -1 )``, a prvalue (int64_t vs int) nothing can write through. Any other use of
# them (a parenthesised or shift-assigned write included) stays unreviewed.
PINNED_COUNTER_WRITES = {
    "MainWindow::programmaticPlay": {"reset": 1, "required": 1},   # only a newly admitted Play
    "MainWindow::on_actionPlay_toggled": {"begin": 1},                          # the FIRST Play start arms the counter
    "MainWindow::playbackHandling": {"tick": 3},                                # the three engine position advances
}
# r31 (Dot M2 on aa598479, the class): ONE write-operator rule for every write check below -- `=` (not `==`), every compound assignment
# including `<<=` / `>>=`, `++`, `--` -- and closing parentheses before the operator do not hide it (`(m_sourceAdvance.startFrame) <<= 1;`).
_WRITE_OP = r"(?:\s*\))*\s*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--)"
_ADV_USE = re.compile(_word("m_sourceAdvance") + r"\b")
_ADV_READ = re.compile(r"\s*\.\s*(?:consumed\s*\(\s*\)|startFrame\b(?!" + _WRITE_OP + r"))")
PINNED_COUNTER_READS = {"MainWindow::finishPlaybackSmokeTelemetry": 1,   # the conform line's engine_target
                        "MainWindow::playbackHandling": 1}               # r3: the paced hold landing clamp's high-water mark
_ADV_PINNED_READ = re.compile(_word("m_sourceAdvance") + r"\s*\.\s*armed\s*\?\s*m_sourceAdvance\s*\.\s*highWater\s*:\s*-\s*1\s*\)")
# GUI-SMOKE-PACED-STOP-STARVATION-1 r3 (hub ruling HUB-TICK 20261127T1152Z, adversary A1 on 8b386cb9): the paced hold's landing clamp needs the
# counter's real high-water mark. Its one reviewed read is the THIRD argument of the guarded landing call, an int64_t taken by value, matched only
# by this expression and only inside playbackHandling; any other .highWater / .armed use there (a plain read, a second call, another argument
# position, the conform line's expression) stays unreviewed. r6 (the fork/master merge of #905, which removed sourcePositionBeforeDropTick and
# feeds the counter dropFrameTick.correctedStart): the landing's tick start is that same correctedStart.
_ADV_PINNED_HOLD_READ = re.compile(_word("playback_frame_range") + r"::pacedMeasuredHoldLanding\s*\(\s*dropFrameTick\s*\.\s*correctedStart\s*,"
                                   r"\s*dropFrameTick\s*,\s*m_sourceAdvance\s*\.\s*highWater\s*,")
# each reviewed read is matched only by its own pinned expression, in its own function
PINNED_COUNTER_READ_EXPRESSIONS = {"MainWindow::finishPlaybackSmokeTelemetry": _ADV_PINNED_READ,
                                   "MainWindow::playbackHandling": _ADV_PINNED_HOLD_READ}
_ADV_BEGIN = re.compile(r"\s*\.\s*begin\s*\(")
_ADV_TICK = re.compile(r"\s*\.\s*noteEngineTick\s*\(")
_ADV_RESET = re.compile(r"\s*=(?!=)\s*playback_frame_range::SourceFrameAdvanceCounter\s*\(\s*\)\s*;")
_REQ_USE = re.compile(_word("m_playRequiredSourceFrames") + r"\b")
_REQ_WRITE_AFTER = re.compile(_WRITE_OP)
_REQ_ASSIGN_OK = re.compile(r"\s*=\s*verdict\.requiredFrames\s*;")
_ESCAPE_BEFORE = re.compile(r"(?:(?<!&)&\s*(?:\w+\s*=\s*)?|\b(?:swap|exchange|move)\s*\(\s*|\+\+\s*|--\s*)$")


# GUI-SMOKE-PACED-STOP-STARVATION-1 r3 fix iteration 1 (adversary A1 on ab3873f1, and A2, its pre-existing sibling at the conform line): a macro
# over a token of a reviewed or free counter read turns the read into a write while the text still matches --
# `#define pacedMeasuredHoldLanding(a,b,c,d,e) pacedMeasuredHoldLanding(a,b,(c)=0,d,e)` zeroed the high-water mark through the landing's
# pinned argument, `#define highWater highWater += 1500` moved it through the conform line's. As for the Space binding (_DEFINE above): any
# #define of an identifier the counter pins rely on -- the counter and the requirement, every counter member, the pinned read expressions'
# tokens, the required write's `verdict.requiredFrames` -- fails, in any scanned source (the header MainWindow.cpp includes too). A macro
# BODY that uses the counter is already an unreviewed use (directive lines are scanned like code).
COUNTER_MACRO_IDENTIFIERS = frozenset({
    "m_sourceAdvance", "m_playRequiredSourceFrames", "SourceFrameAdvanceCounter", "playback_frame_range",
    "armed", "startFrame", "highWater", "forwardSteps", "wrapOrBackwardTicks", "beginsIgnored", "externalJumpRebases",
    "begin", "noteEngineTick", "consumed",
    "pacedMeasuredHoldLanding", "correctedStart", "dropFrameTick", "verdict", "requiredFrames"})


# r3 fix iteration 2 (adversary A1 on 60e25099): the digraph `%:define` and a line-spliced `#de\<nl>fine` re-spelled that macro past
# _DEFINE. Fail-closed on the spelling, the way the key table's rule is: the text is read as translation phases 1-2 read it (the
# trigraph `??=` and the digraph `%:` are `#`, a backslash-newline splice -- trailing blanks allowed, as GCC allows them -- joins the
# lines), comments and literals are blanked, and then the word `define` followed by a protected name ANYWHERE fails -- with or
# without a `#`, across any whitespace (a block comment between `#` and `define` blanks to whitespace, newlines included).
_COUNTER_RESPELL_SPLICE = re.compile(r"\\[ \t\f\v]*\r?\n")
_COUNTER_DEFINE_ANYWHERE = re.compile(_word("define") + r"\s+([A-Za-z_]\w*)")

# r4 (adversary A1 on f7e81e1a, and advisory A3, its sibling at the reset): the pinned landing call and the pinned reset name
# `playback_frame_range::`, and a namespace alias (`namespace playback_frame_range = ::hold_override;`) made that qualifier resolve to an
# override -- one taking the high-water mark by reference and writing it, or returning an armed counter -- while the text still matched.
# A qualified name resolves through the qualifier's own declaration only, so the qualifier is the thing to pin: outside the namespace's
# own opening (`namespace playback_frame_range {`) in its defining header, every `playback_frame_range` token in a scanned source must be
# followed by `::`. An alias, a reopened namespace, a type alias, a local type or a variable of that name fails.
_QUALIFIER_DEFINING_SOURCE = "platform/qt/PlaybackFrameRange.h"
_QUALIFIER_TOKEN = re.compile(_word("playback_frame_range") + r"(?!\w)")
_QUALIFIER_QUALIFIES = re.compile(r"\s*::")
_QUALIFIER_OPENING = re.compile(r"(?<!\w)namespace\s+(playback_frame_range)\s*\{")
# r4 fix iteration 2 (adversary A1 on ebdc7a65): a SECOND opening at the end of the defining header added a mutable overload that the pinned
# call then selected. The header opens the namespace ONCE (only its first opening is exempt), and names each pinned callee ONCE: a second
# pacedMeasuredHoldLanding is an overload, a second SourceFrameAdvanceCounter can be a function that hides the counter's class name.
# (Adversary A2 on ebdc7a65: the trigraph `??/` is a backslash in translation phase 1, so it splices a line like `\` does.)
_QUALIFIER_PINNED_CALLEES = ("pacedMeasuredHoldLanding", "SourceFrameAdvanceCounter")


def _scan_counter_macros(sources: dict[str, str], main_blank: str) -> list[str]:
    problems: list[str] = []
    for path, text in sources.items():
        normalised = _COUNTER_RESPELL_SPLICE.sub("", text.replace("??=", "#").replace("??/", "\\").replace("%:", "#"))
        blank = main_blank if path == "platform/qt/MainWindow.cpp" and normalised == text else strip_cpp(normalised)[0]
        for match in _COUNTER_DEFINE_ANYWHERE.finditer(blank):
            if match.group(1) in COUNTER_MACRO_IDENTIFIERS:
                problems.append(f"{path}:{_line_of(blank, match.start())}: #define of {match.group(1)}, a token the source-frame "
                                "counter's pinned reads and writes rely on")
        first_opening = _QUALIFIER_OPENING.search(blank) if path == _QUALIFIER_DEFINING_SOURCE else None
        openings = {first_opening.start(1)} if first_opening else set()
        if path == _QUALIFIER_DEFINING_SOURCE:
            for callee in _QUALIFIER_PINNED_CALLEES:
                named = len(re.findall(r"(?<!\w)" + callee + r"(?!\w)", blank))
                if named != 1:
                    problems.append(f"{path}: names the pinned callee {callee} {named}x in playback_frame_range, pinned 1 (an overload or a "
                                    "hiding function redirects the source-frame counter's pinned call)")
        for match in _QUALIFIER_TOKEN.finditer(blank):
            if _QUALIFIER_QUALIFIES.match(blank, match.end()) or match.start() in openings:
                continue
            problems.append(f"{path}:{_line_of(blank, match.start())}: rebinds playback_frame_range (not followed by ::), the qualifier the "
                            f"source-frame counter's pinned calls resolve through: {_normalise(blank[match.start():match.start() + 60])}")
    return problems


def _scan_counter_writes(blank: str, keep: str) -> list[str]:
    problems: list[str] = []
    if not blank:
        return problems
    spans = function_spans(blank)
    found: dict[str, dict[str, int]] = {}

    def note(function: str, kind: str) -> None:
        found.setdefault(function, {}).setdefault(kind, 0)
        found[function][kind] += 1

    # r30 fix iteration 2: the uses inside the pinned read expression, at most PINNED_COUNTER_READS per function
    # (r3: each reviewed function by its own expression; an expression in any other function reviews nothing)
    reviewed_reads: set[int] = set()
    for pinned_function, expression in PINNED_COUNTER_READ_EXPRESSIONS.items():
        reads_seen = 0
        for read in expression.finditer(blank):
            if _enclosing(spans, read.start()) != pinned_function:
                continue
            reads_seen += 1
            if reads_seen <= PINNED_COUNTER_READS.get(pinned_function, 0):
                reviewed_reads.update(use.start() for use in _ADV_USE.finditer(blank, read.start(), read.end()))

    for match in _ADV_USE.finditer(blank):
        function = _enclosing(spans, match.start())
        before = blank[max(0, match.start() - 12):match.start()]
        after = blank[match.end():match.end() + 80]
        line = _line_of(blank, match.start())
        if _ESCAPE_BEFORE.search(before):
            problems.append(f"platform/qt/MainWindow.cpp:{line}: m_sourceAdvance escapes by pointer / reference / swap / "
                            f"increment in {function}; the counter may only be read or written at the pinned sites")
        elif match.start() in reviewed_reads:
            continue
        elif _ADV_READ.match(after):
            continue
        elif _ADV_BEGIN.match(after):
            note(function, "begin")
        elif _ADV_TICK.match(after):
            note(function, "tick")
        elif _ADV_RESET.match(after):
            note(function, "reset")
        else:
            problems.append(f"platform/qt/MainWindow.cpp:{line}: unreviewed use of m_sourceAdvance in {function}: "
                            f"{_normalise(blank[match.start():match.start() + 70])}")
    for match in _REQ_USE.finditer(blank):
        function = _enclosing(spans, match.start())
        before = blank[max(0, match.start() - 24):match.start()]
        after = blank[match.end():match.end() + 60]
        line = _line_of(blank, match.start())
        if _ESCAPE_BEFORE.search(before):
            problems.append(f"platform/qt/MainWindow.cpp:{line}: m_playRequiredSourceFrames escapes by pointer / reference / "
                            f"swap / increment in {function}")
        elif _REQ_WRITE_AFTER.match(after):
            if _REQ_ASSIGN_OK.match(after):
                note(function, "required")
            else:
                problems.append(f"platform/qt/MainWindow.cpp:{line}: m_playRequiredSourceFrames written in {function} other "
                                f"than `= verdict.requiredFrames;`: {_normalise(blank[match.start():match.start() + 70])}")
    for function, kinds in sorted(found.items()):
        expected = PINNED_COUNTER_WRITES.get(function)
        if expected is None:
            problems.append(f"unreviewed write of the source-frame counter / requirement in {function}: {dict(sorted(kinds.items()))}")
        elif kinds != expected:
            problems.append(f"source-frame counter writes in {function} are {dict(sorted(kinds.items()))} but the reviewed pin is {expected}")
    for function, expected in PINNED_COUNTER_WRITES.items():
        if function not in found:
            problems.append(f"reviewed source-frame counter write site vanished from {function} (pin {expected})")
    return problems


# ENFORCE-4 (fable hardening COUNTER-PIN-SCOPE-1): the SAFETY BUDGET (m_playRequestedSeconds, which every wait derives
# its wall-clock net from) and the engine pace (m_playPaceFps, which the admission and the receipt oracle read) are
# written only for a newly admitted programmaticPlay request, each from the
# gate's own values. Anywhere else -- a stray `m_playRequestedSeconds = 3600;` after the gate -- fails the scan.
# member -> (the only allowed assignment, {function: count})
PINNED_BUDGET_WRITES = {
    "m_playRequestedSeconds": (re.compile(r"\s*=\s*requestedSeconds\s*;"), {"MainWindow::programmaticPlay": 1}),
    "m_playPaceFps": (re.compile(r"\s*=\s*verdict\.paceFps\s*;"), {"MainWindow::programmaticPlay": 1}),
}
_SCALAR_WRITE_AFTER = re.compile(_WRITE_OP)   # r31: the shared rule (a parenthesised budget write is a write too)


def _scan_budget_writes(blank: str) -> list[str]:
    problems: list[str] = []
    if not blank:
        return problems
    spans = function_spans(blank)
    for member, (allowed, pins) in PINNED_BUDGET_WRITES.items():
        found: dict[str, int] = {}
        for match in re.finditer(_word(member) + r"\b", blank):
            function = _enclosing(spans, match.start())
            line = _line_of(blank, match.start())
            before = blank[max(0, match.start() - 24):match.start()]
            after = blank[match.end():match.end() + 60]
            if _ESCAPE_BEFORE.search(before):
                problems.append(f"platform/qt/MainWindow.cpp:{line}: {member} escapes by pointer / reference / swap / increment in {function}")
            elif _SCALAR_WRITE_AFTER.match(after):
                if allowed.match(after):
                    found[function] = found.get(function, 0) + 1
                else:
                    problems.append(f"platform/qt/MainWindow.cpp:{line}: {member} written in {function} other than the reviewed "
                                    f"assignment: {_normalise(blank[match.start():match.start() + 70])}")
        if found != pins:
            problems.append(f"{member} writes are {dict(sorted(found.items()))} but the reviewed pin is {pins}")
    return problems


# ENFORCE-4 (fable COUNTER-PIN-SCOPE-1): the pins above scan MainWindow.cpp; the HEADER is scanned too. In
# platform/qt/MainWindow.h every use of a pinned member is its declaration or a read-only accessor -- an inline method
# that assigns the budget, the pace, the counter or the latch from the header would otherwise escape every write pin.
PINNED_HEADER_USES = {
    "m_sourceAdvance": (re.compile(r"\s*;"), 1),                                            # the declaration
    "m_playRequiredSourceFrames": (re.compile(r"\s*=\s*0\s*;"), 1),
    "m_playRequestedSeconds": (re.compile(r"\s*=\s*0\.0\s*;"), 1),
    "m_playPaceFps": (re.compile(r"\s*=\s*0\.0\s*;"), 1),
    "m_automationVerdict": (re.compile(r"\s*;|\s*\.\s*exitCode\s*\(\s*\)\s*;"), 2),      # the declaration + the exit-code accessor
}


def _scan_header_members(text: str) -> list[str]:
    problems: list[str] = []
    if not text:
        return problems
    blank, _ = strip_cpp(text)
    for member, (allowed, expected) in PINNED_HEADER_USES.items():
        found = 0
        for match in re.finditer(_word(member) + r"\b", blank):
            after = blank[match.end():match.end() + 40]
            if allowed.match(after) and not _ESCAPE_BEFORE.search(blank[max(0, match.start() - 24):match.start()]):
                found += 1
            else:
                problems.append(f"platform/qt/MainWindow.h:{_line_of(blank, match.start())}: {member} used in the header other than "
                                f"its declaration / read-only accessor: {_normalise(blank[match.start():match.start() + 70])}")
        if found != expected:
            problems.append(f"platform/qt/MainWindow.h: {member} has {found} reviewed use(s), pinned {expected}")
    return problems


# ENFORCE-4 (fable/sol r2 blocker, AUTOPLAY-VERDICT-LATCH-FAIL-CLOSED-1): the autoplay verdict LATCH. It may be ARMED
# failing once (the request, in the MainWindow constructor), FAILED once (the refusal), RESOLVED once (the poll, from
# the engine's PlayStopState) and READ (.exitCode() / .pending()); the retired `m_automationVerdictExitCode` int -- which
# started at 0 and was set only by the poll timer, so a close beat it -- may not come back. Anything else (an
# assignment, an escape, a second resolve, a clear) fails the scan.
PINNED_LATCH_CALLS = {"armPending": 1, "fail": 1, "resolve": 1}
_LATCH_USE = re.compile(_word("m_automationVerdict") + r"\b")
_LATCH_READ = re.compile(r"\s*\.\s*(?:exitCode|pending|armed)\s*\(\s*\)")
_LATCH_CALL = re.compile(r"\s*\.\s*(armPending|fail|resolve)\s*\(")


def _scan_verdict_latch(blank: str) -> list[str]:
    problems: list[str] = []
    if not blank:
        return problems
    spans = function_spans(blank)
    for match in re.finditer(_word("m_automationVerdictExitCode") + r"\b", blank):
        problems.append(f"platform/qt/MainWindow.cpp:{_line_of(blank, match.start())}: the retired int verdict "
                        "m_automationVerdictExitCode (set only by a timer) is back; use the fail-closed AutomationVerdictLatch")
    calls: dict[str, int] = {}
    for match in _LATCH_USE.finditer(blank):
        function = _enclosing(spans, match.start())
        line = _line_of(blank, match.start())
        before = blank[max(0, match.start() - 12):match.start()]
        after = blank[match.end():match.end() + 60]
        if _ESCAPE_BEFORE.search(before):
            problems.append(f"platform/qt/MainWindow.cpp:{line}: m_automationVerdict escapes by pointer / reference / swap in {function}")
        elif _LATCH_READ.match(after):
            continue
        elif _LATCH_CALL.match(after):
            call = _LATCH_CALL.match(after).group(1)
            if function != "MainWindow::MainWindow":
                problems.append(f"platform/qt/MainWindow.cpp:{line}: m_automationVerdict.{call}() in {function}; the latch is driven "
                                "only by the autoplay hook in the MainWindow constructor")
            calls[call] = calls.get(call, 0) + 1
        else:
            problems.append(f"platform/qt/MainWindow.cpp:{line}: unreviewed use of m_automationVerdict in {function}: "
                            f"{_normalise(blank[match.start():match.start() + 70])}")
    if calls != PINNED_LATCH_CALLS:
        problems.append(f"m_automationVerdict calls are {dict(sorted(calls.items()))} but the reviewed pin is {PINNED_LATCH_CALLS}")
    return problems


# main.cpp: the process-level pins. Each statement (comment-stripped, whitespace-normalised, literals kept) must occur
# exactly once in main.cpp.
PINNED_MAIN_STATEMENTS = (
    # an automation run opens a RUN-SCOPED settings store before anything reads a setting (and fails closed without one);
    # IN-APP-BATCH-PROCESSING-1: --receipt-parity builds a MainWindow, so it is an automation run too
    "const bool automationRun = hasPlaybackProfileFlag(argc, argv) || hasGuiPlaybackSmokeFlag(argc, argv) "
    "|| hasReceiptParityFlag(argc, argv) "
    "|| qEnvironmentVariableIntValue(\"MLVAPP_AUTOPLAY_SECONDS\") > 0;",
    "automationSettingsDir = automation_settings::isolate( QString::fromLocal8Bit(qgetenv(\"MLVAPP_AUTOMATION_SETTINGS_DIR\")), "
    "&automationSettingsDirCreated);",
    "if (automationSettingsDir.isEmpty()) {",
    # the autoplay hook's verdict is the process exit code even when the app is closed by hand
    "const int guiExitCode = a.exec(); return guiExitCode != 0 ? guiExitCode : w.automationVerdictExitCode();",
)


def _scan_main_pins(text: str) -> list[str]:
    if not text:
        return []
    _, keep = strip_cpp(text)
    body = _normalise(keep)
    # qt-style call spacing differs: compare with every space after "(" and before ")" collapsed on both sides.
    squash = lambda s: re.sub(r"\(\s+", "(", re.sub(r"\s+\)", ")", s))
    haystack = squash(body)
    problems = []
    for statement in PINNED_MAIN_STATEMENTS:
        occurrences = haystack.count(squash(statement))
        if occurrences != 1:
            problems.append(f"platform/qt/main.cpp: pinned statement occurs {occurrences}x (must be exactly once): {statement[:100]}...")
    isolate_at = haystack.find("automation_settings::isolate(")
    install_at = haystack.find("CrashForensics::install(")
    if isolate_at < 0 or install_at < 0 or isolate_at > install_at:
        problems.append("platform/qt/main.cpp: the run-scoped settings store must be opened BEFORE CrashForensics::install "
                        "(the first QSettings anywhere)")
    return problems


# Every QSettings in platform/qt opens through automation_settings::openAppSettings(); a raw
# QSettings( UserScope|SystemScope, ... ) would read the venue's store in an automation run.
_RAW_APP_SETTINGS = re.compile(r"\bQSettings\s*(?:\w+\s*)?\(\s*QSettings\s*::\s*(?:User|System)Scope\b")


def find_raw_app_settings(files: dict[str, str]) -> list[str]:
    """rel path -> source text of platform/qt files; returns ``path:line`` of every raw app-settings construction
    outside platform/qt/AutomationSettings.h (the one factory)."""
    offenders: list[str] = []
    for rel, text in sorted(files.items()):
        if rel.endswith("AutomationSettings.h"):
            continue
        blank, _ = strip_cpp(text)
        for match in _RAW_APP_SETTINGS.finditer(blank):
            offenders.append(f"{rel}:{_line_of(blank, match.start())}")
    return offenders
