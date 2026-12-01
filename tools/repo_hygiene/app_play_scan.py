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

import bisect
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
        "if( alreadyPlaying && verdict.ok ) { m_sourceAdvance = playback_frame_range::SourceFrameAdvanceCounter(); "
        "m_sourceAdvance.begin( ui->horizontalSliderPosition->value() ); m_playRequiredSourceFrames = verdict.requiredFrames; "
        "m_playRequestedSeconds = requestedSeconds; m_playPaceFps = verdict.paceFps; return true; }",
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
        "slider->setValue( slider->minimum() + fullscreen_bar::seekFrameAt( layout, devicePos.x(), total ) ); break; } "
        "case fullscreen_bar::Action::None: break; } return true; }",
}
PROGRAMMATIC_PLAY_SIGNATURE = "bool MainWindow::programmaticPlay("

# Safe, reviewed forms: what may follow an occurrence of the action name.
_PLAY_SAFE_AFTER = re.compile(r"\s*->\s*(?:isChecked\s*\(\s*\)|setChecked\s*\(\s*false\s*\))")
# The context menu lists the action for the USER to click (user input is never gated).
_PLAY_SAFE_BEFORE = re.compile(r"addAction\s*\(\s*ui\s*->\s*$")
_LOOP_SAFE_AFTER = re.compile(r"\s*->\s*isChecked\s*\(\s*\)")
_LOOP_SAFE_BEFORE = re.compile(r"addAction\s*\(\s*ui\s*->\s*$")
# Handler calls that start Play: anything but a literal false (the definition / declaration take `bool`).
_HANDLER_START = re.compile(r"\bon_actionPlay_(?:triggered|toggled)\s*\(\s*(?!false\b|bool\b)\S")
_SET_PLAYING = re.compile(r"\bsetPlaying\s*\(")
_INVOKE_METHOD = re.compile(r"\binvokeMethod\s*\([^;]*?\w*[Aa]ctionPlay\w*")
# The QKeyEvent TYPE, used as anything but a pointer or a reference to an event Qt already delivered (a handler
# parameter, a cast of the filter's event) -- so every construction spelling is caught without listing spellings:
# parentheses, braces, an array declarator, a template argument (r2 adversary A1 and pass 2 A2). An owning smart
# pointer of a key event is caught too, on purpose (fail-closed: review it here). A type ALIAS of it, pointer or
# not, is caught as well, since an alias can construct one without naming the type.
# r3 (adversary pass on c1216855 A3, advisory): `QKeyEvent const *` / `QKeyEvent const &` is a pointer / reference too.
# r5 (adversary pass on f422d164 A3, advisory): `volatile` qualifies a pointer / reference like `const` does.
_KEY_EVENT_REF_TAIL = r"\s*(?:(?:const|volatile)\b\s*)*[*&]"
_KEY_SYNTH = re.compile(r"\bQKeyEvent\b(?!" + _KEY_EVENT_REF_TAIL + r")|(?:\busing\s+\w+\s*=|\btypedef\b)[^;]*\bQKeyEvent\b|\bKey_Space\b"
                        r"|\bQTest\s*::\s*key\w*|\bkeyClick\s*\(")
# r5 (adversary pass on f422d164 A2): the pointer / reference exemption hid `std::remove_pointer_t<QKeyEvent*> press{...}`,
# a type trait that names the OBJECT type.
# r6 (adversary pass on 4adb9c0d A1 A2, HUB RULING HUB-TICK 20261118T1142Z): r5 decided the exemption with a backward text
# walk that GUESSED the template context, and every stop character it knew (a C-style cast's `(`, a `{` inside a balanced
# group) let one more spelling scan clean. The rule is inverted and fail-closed: a `QKeyEvent` pointer / reference is a
# delivered-event read ONLY where it is matched POSITIVELY (_key_event_ref_is_delivered_read): (a) a function or lambda
# parameter declarator, or (b) a statement that is exactly a named cast of a delivered event. Everything else -- a
# template argument, a decltype, a C-style cast, a member, a local, a default argument -- is flagged, reviewed here.
_KEY_EVENT_REF = re.compile(r"\bQKeyEvent\b(?=" + _KEY_EVENT_REF_TAIL + r")")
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
_TYPE_OF_OPERATOR = re.compile(r"\b(?:decltype|typeof|__typeof__|__typeof)\b")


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
_SPACE_BINDING = re.compile(r"\bQKeySequence\s*\(\s*Qt\s*::\s*Key_Space\s*\)")


def _statement_pattern(statement: str) -> re.Pattern[str]:
    """A whole-token regex for a pinned, whitespace-normalised statement: whitespace may vary, nothing else."""
    tokens = re.findall(r'"(?:[^"\\]|\\.)*"|\w+|[^\w\s]', statement)   # a string literal is one token
    return re.compile(r"(?<!\w)" + r"\s*".join(re.escape(token) for token in tokens))
# r2 adversary pass 2 A1: a macro over a token of the pinned statement (``#define QKeySequence(key) ...``) changes the
# binding while the text still matches. Any #define of one of those identifiers, in any scanned source, fails.
SPACE_BINDING_STATEMENT_IDENTIFIERS = frozenset(
    token for statement, _ in PINNED_KEY_SPACE_BINDINGS.values() for token in re.findall(r"[A-Za-z_]\w*", statement))
# r3 (adversary pass on fce56625 A1): a form feed and a vertical tab are whitespace to the preprocessor too.
_DEFINE = re.compile(r"^[ \t\f\v]*(?:#|%:|\?\?=)[ \t\f\v]*define[ \t\f\v]+([A-Za-z_]\w*)", re.MULTILINE)   # r8 (A5 sibling): `%:define` / `??=define`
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
_EVENT_POST = re.compile(r"\b(postEvent|sendEvent|sendSpontaneousEvent|notify)\b")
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
_ACTION_PLAY = re.compile(r"\bactionPlay\b")
_ACTION_LOOP = re.compile(r"\bactionLoop\b")
_GATED_CALL = re.compile(r'\bprogrammaticPlay\s*\(\s*"([^"]+)"\s*,')
_WALL_CLOCK_PLAY_LOOP = re.compile(r"\bwhile\s*\([^{;]*\belapsed\s*\(\s*\)[^{;]*\bactionPlay\b|\bwhile\s*\([^{;]*\bactionPlay\b[^{;]*\belapsed\s*\(\s*\)")
_STOP_CALL = re.compile(r'programmaticStop\s*\(\s*"([^"]+)"')


_DIGITS = "0123456789"
# C++14 [lex.ppnumber]: pp-number: digit | . digit | pp-number (digit | identifier-nondigit | ' digit | ' nondigit | e+ | e- | p+ | p- | .)
_PP_NUMBER = re.compile(r"\.?[0-9](?:[eEpP][+-]|'[0-9A-Za-z_]|[0-9A-Za-z_.])*")
_PLAIN_RUN = re.compile(r"[^/\"'R0-9.]+")


@functools.lru_cache(maxsize=24)
def strip_cpp(text: str) -> tuple[str, str]:
    """(code with comments removed and string/char literals BLANKED, code with comments removed and literals kept).

    Both keep every newline so offsets map to line numbers. A tokenizer, not a regex: ``//`` inside a string is
    not a comment, ``/*`` inside a string is not a comment, escapes and raw strings are honoured.

    r6 (sol r5 B2): a pure function of its text, memoised -- one full scan strips the same source 49 times (every sub-scan re-reads
    MainWindow.cpp and the headers), which was most of the scan's 2.3 s and, times the ~250 scans of the regression file, the weight
    that pushed the merged Ubuntu shard over its headroom. The result is a tuple of immutable strings, so sharing it is safe.
    """
    blank: list[str] = []
    keep: list[str] = []
    i, n = 0, len(text)
    while i < n:
        # r6 (B2): a run of characters that no rule below treats specially (not `/`, a quote, `R`, a digit or `.`) is copied whole; each of
        # them would have reached the final `blank.append(c); keep.append(c)` one at a time, so the result is the same, ~4x faster
        run = _PLAIN_RUN.match(text, i)
        if run:
            blank.append(run.group(0))
            keep.append(run.group(0))
            i = run.end()
            continue
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if c == "/" and nxt == "*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            for ch in text[i:end]:
                if ch == "\n":
                    blank.append("\n")
                    keep.append("\n")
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
                for ch in text[i:end]:
                    blank.append("\n" if ch == "\n" else " ")
                    keep.append(ch)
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
            while j < n and text[j] != quote:
                if text[j] == "\\":
                    j += 1
                if j < n and text[j] == "\n":
                    break   # unterminated: stop at the line end rather than swallow the file
                j += 1
            j = min(n, j + 1)
            blank.append(quote)
            blank.extend("\n" if ch == "\n" else " " for ch in text[i + 1:j - 1])
            blank.append(quote)
            keep.append(text[i:j])
            i = j
            continue
        blank.append(c)
        keep.append(c)
        i += 1
    return "".join(blank), "".join(keep)


@functools.lru_cache(maxsize=24)
def _newline_offsets(code: str) -> tuple[int, ...]:
    return tuple(match.start() for match in re.finditer("\n", code))


def _line_of(code: str, offset: int) -> int:
    """The 1-based line of ``offset``. r6 (B2): a bisect over the cached newline offsets, not a count from the start of a 2 MB file for each of
    the ~340 uses of one scan (the offset may exceed the text: every newline before it counts, as ``code.count("\\n", 0, offset)`` did)."""
    if offset < 0:   # fix iteration 1 (A7): a negative end counts from the end of the text, as str.count reads it
        return code.count("\n", 0, offset) + 1
    return bisect.bisect_left(_newline_offsets(code), offset) + 1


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


_BRACE = re.compile(r"[{}]")
_FUNCTION_START = re.compile(r"(?m)^(?:[A-Za-z_][^\n;{}()]*?\s)?(?:MainWindow)::(~?\w+)\s*\(")


def function_spans(blank: str) -> list[tuple[int, int, str]]:
    """(body start, body end, 'MainWindow::name') of every column-0 MainWindow:: definition in comment-stripped code.

    r6 (sol r5 B2): memoised on the text (a scan asks five times for the same file); every caller gets its own list."""
    return list(_function_spans_of(blank))


@functools.lru_cache(maxsize=24)
def _function_spans_of(blank: str) -> tuple[tuple[int, int, str], ...]:
    spans: list[tuple[int, int, str]] = []
    for match in _FUNCTION_START.finditer(blank):
        depth = 0
        index = match.end() - 1
        while index < len(blank):
            if blank[index] == "(":
                depth += 1
            elif blank[index] == ")":
                depth -= 1
                if depth == 0:
                    break
            index += 1
        cursor = index + 1
        while cursor < len(blank) and blank[cursor] not in "{;":
            cursor += 1
        if cursor >= len(blank) or blank[cursor] == ";":
            continue
        depth = 0
        end = len(blank)
        for brace in _BRACE.finditer(blank, cursor):   # r6 (B2): jump brace to brace, not character to character; no close -> end of text
            depth += 1 if brace.group(0) == "{" else -1
            if depth == 0:
                end = brace.start()
                break
        spans.append((cursor, end + 1, "MainWindow::" + match.group(1)))
    return tuple(spans)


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
        ordered = ("checkPlayableWindow( site, requestedSeconds );",
                   "if( alreadyPlaying && verdict.ok ) {",
                   "if( !m_programmaticPlayLedger.admit( verdict ) )")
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

        for match in _lead_finditer(_ACTION_PLAY, blank):
            if _PLAY_SAFE_AFTER.match(blank, match.end()) or _PLAY_SAFE_BEFORE.search(blank[max(0, match.start() - 40):match.start()]):
                continue
            if inside_pinned(match.start()):
                continue
            problems.append(
                f"{path}:{_line_of(blank, match.start())}: unreviewed use of the Play action (a trigger, an alias,"
                f" a connect, anything but isChecked()/setChecked(false) outside the pinned helpers): "
                f"{_normalise(blank[match.start():match.start() + 70])}")
        for match in _lead_finditer(_ACTION_LOOP, blank):
            if _LOOP_SAFE_AFTER.match(blank, match.end()) or _LOOP_SAFE_BEFORE.search(blank[max(0, match.start() - 40):match.start()]):
                continue
            if inside_pinned(match.start()):
                continue
            problems.append(
                f"{path}:{_line_of(blank, match.start())}: unreviewed use of the Loop action (anything but isChecked()"
                f" outside the one pinned unchecker): {_normalise(blank[match.start():match.start() + 70])}")
        for match in _lead_finditer(_HANDLER_START, blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: direct call of the Play handler that is not a stop")
        for match in _lead_finditer(_SET_PLAYING, blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: setPlaying( call")
        for match in _lead_finditer(_INVOKE_METHOD, keep):
            problems.append(f"{path}:{_line_of(keep, match.start())}: invokeMethod naming the Play action")
        # blank and keep are offset-aligned (literals are blanked in place), so a span found in keep -- where the
        # statement's "actionPlay" literal is still visible -- is a span in blank.
        space_bindings = sum(1 for _ in _lead_finditer(_SPACE_BINDING, blank))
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
        for match in _lead_finditer(_GATED_CALL, keep):
            site_counts[match.group(1)] = site_counts.get(match.group(1), 0) + 1
            site_args.setdefault(match.group(1), []).append(_call_second_argument(keep, match.start() + match.group(0).index("(")))
        for match in _WALL_CLOCK_PLAY_LOOP.finditer(blank):
            problems.append(f"{path}:{_line_of(blank, match.start())}: a wait loop decides a Play on a wall clock (elapsed() with the Play action); "
                            "automation waits on programmaticPlayState (the engine's source-frame count)")
        for match in _word_matches(blank, "playHoldReachedFloor"):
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
    problems.extend(_scan_pinned_capture(main_blank, main_keep, sources.get(PINNED_CAPTURE_HEADER, ""), sources.get(HEADER_SOURCE, ""),
                                         main_window_text))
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
        re.compile(r"\bactionPlay\s*->\s*setChecked\s*\(\s*false\s*\)"),
        re.compile(r"\bon_actionPlay_triggered\s*\(\s*false\s*\)"),
        re.compile(r'(?<!::)\bprogrammaticStop\s*\('),
    )
    for slot, pattern in enumerate(patterns):
        for match in _lead_finditer(pattern, blank):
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
    "MainWindow::programmaticPlay": {"reset": 2, "begin": 1, "required": 2},   # the admitted Play + the adopted running Play
    "MainWindow::on_actionPlay_toggled": {"begin": 1},                          # the FIRST Play start arms the counter
    "MainWindow::playbackHandling": {"tick": 3},                                # the three engine position advances
}
# r31 (Dot M2 on aa598479, the class): ONE write-operator rule for every write check below -- `=` (not `==`), every compound assignment
# including `<<=` / `>>=`, `++`, `--` -- and closing parentheses before the operator do not hide it (`(m_sourceAdvance.startFrame) <<= 1;`).
_WRITE_OP = r"(?:\s*\))*\s*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\+\+|--|\b(?:and|or|xor)_eq\b)"   # r6 (A4): `and_eq` / `or_eq` / `xor_eq` are `&=` `|=` `^=`
_ADV_USE = re.compile(r"\bm_sourceAdvance\b")
_ADV_READ = re.compile(r"\s*\.\s*(?:consumed\s*\(\s*\)|startFrame\b(?!" + _WRITE_OP + r"))")
PINNED_COUNTER_READS = {"MainWindow::finishPlaybackSmokeTelemetry": 1,   # the conform line's engine_target
                        "MainWindow::playbackHandling": 1}               # r3: the paced hold landing clamp's high-water mark
_ADV_PINNED_READ = re.compile(r"\bm_sourceAdvance\s*\.\s*armed\s*\?\s*m_sourceAdvance\s*\.\s*highWater\s*:\s*-\s*1\s*\)")
# GUI-SMOKE-PACED-STOP-STARVATION-1 r3 (hub ruling HUB-TICK 20261127T1152Z, adversary A1 on 8b386cb9): the paced hold's landing clamp needs the
# counter's real high-water mark. Its one reviewed read is the THIRD argument of the guarded landing call, an int64_t taken by value, matched only
# by this expression and only inside playbackHandling; any other .highWater / .armed use there (a plain read, a second call, another argument
# position, the conform line's expression) stays unreviewed. r6 (the fork/master merge of #905, which removed sourcePositionBeforeDropTick and
# feeds the counter dropFrameTick.correctedStart): the landing's tick start is that same correctedStart.
_ADV_PINNED_HOLD_READ = re.compile(r"\bplayback_frame_range::pacedMeasuredHoldLanding\s*\(\s*dropFrameTick\s*\.\s*correctedStart\s*,"
                                   r"\s*dropFrameTick\s*,\s*m_sourceAdvance\s*\.\s*highWater\s*,")
# each reviewed read is matched only by its own pinned expression, in its own function
PINNED_COUNTER_READ_EXPRESSIONS = {"MainWindow::finishPlaybackSmokeTelemetry": _ADV_PINNED_READ,
                                   "MainWindow::playbackHandling": _ADV_PINNED_HOLD_READ}
_ADV_BEGIN = re.compile(r"\s*\.\s*begin\s*\(")
_ADV_TICK = re.compile(r"\s*\.\s*noteEngineTick\s*\(")
_ADV_RESET = re.compile(r"\s*=(?!=)\s*playback_frame_range::SourceFrameAdvanceCounter\s*\(\s*\)\s*;")
_REQ_USE = re.compile(r"\bm_playRequiredSourceFrames\b")
_REQ_WRITE_AFTER = re.compile(_WRITE_OP)
_REQ_ASSIGN_OK = re.compile(r"\s*=\s*verdict\.requiredFrames\s*;")
# APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1 r3 (fable B2, the class): a reference to the member is ANY binding of it that is not a by-value read --
# `&m`, `&alias = m`, `&alias{ m }`, `&alias( m )`, `auto &&alias = m`, `static_cast<T &>( m )`, `std::addressof( m )` / `std::tie( m )` / `ref( m )`.
# The windows that feed this regex are 90 characters (the longest spelling is `const playback_frame_range::Foo &captureAlias{ (`).
_REFERENCE_TYPE_WORD = r"(?:\bauto|\bconst|\bint|\bunsigned|\blong|\bshort|\bchar|\bbool|\bdouble|\bfloat|\bq\w*int\w*|\b\w+_t|>)"
# r6 (sol r5 B1, the class: a binding spelled through the object): the operand may be QUALIFIED -- `this->m`, `( this )->m`, `( *this ).m`, `::m`,
# `Class::m` -- and parenthesised (`( m )`), and a reference DECLARATOR may itself be parenthesised (`int ( &alias ) = m`, `int ( &&alias ){ m }`).
# `_OPERAND_QUALIFIER` is everything that may sit between the binding token and the member name; every alternative below ends in it.
#
# r6 fix iteration 1 (adversary A1, A2, A6): the qualifier is ANY object path (`self->m`, `this[0].m`, `other.m`: a pointer copy of `this` or
# another MainWindow reaches the same member); a reference declarator bound to ANY expression that holds the member (`bool &a = cond ? m : m`,
# `uint64_t &a = f( m )`) is an escape up to the end of its statement; a cast to a reference holds it through whatever call it wraps
# (`const_cast<T &>( qMax( m, 0 ) ) = 0`). Long identifiers cannot push the declarator out of the window (_collapsed_before).
_OPERAND_QUALIFIER = (r"(?:\(\s*)*(?:\*?\s*\w+\s*(?:\)\s*)*(?:\[[^\]]*\]\s*)?(?:->|\.)\s*)*(?:\w+\s*::\s*)*(?:\(\s*)*")
# r8 fix iteration 2 (adversary pass 8 A4): the operand of a unary `&` may be any parenthesised expression -- `&( 0, m )`, `&( c ? m : m )`.
_UNARY_ADDRESS_OF = r"(?:^|[=(,{;:?!|<>+\-*/%^~]|\breturn)\s*&\s*\([^;{}]*"
_ESCAPE_BEFORE = re.compile(
    r"(?:" + _UNARY_ADDRESS_OF + r"|(?<!&)&\s*(?:\w+\s*::\s*)*(?:(?:\(\s*)*\w+\s*(?:\)\s*)*[={(]\s*)?" + _OPERAND_QUALIFIER +
    r"|(?<!&)&\s*\w+\s*(?:=(?!=)|\{|\()[^;{}]*"
    r"|\(\s*&\s*\w+\s*\)\s*(?:=(?!=)|\{|\()[^;{}]*"
    # r7 (fable r6 blocker 2, adversary A1): a forwarding reference is bound to ANY expression like the single-`&` declarators above
    # (`auto &&a = ( 0, m )`, `auto &&a = cond ? m : m`), not only to an object path: the tail runs to the end of the statement.
    r"|" + _REFERENCE_TYPE_WORD + r"\s*(?:\(\s*)*&&\s*\w+\s*(?:\)\s*)*[={(][^;{}]*"
    r"|&\s*>\s*\([^;{}]*"
    r"|\b(?:swap|exchange|move|ref|addressof|tie|forward|qSwap|qExchange)\s*\(\s*" + _OPERAND_QUALIFIER +
    r"|\+\+\s*" + _OPERAND_QUALIFIER + r"|--\s*" + _OPERAND_QUALIFIER + r")$")
_ESCAPE_WINDOW = 90
_WORD_RUN_CAP = 40


@functools.lru_cache(maxsize=64)
def _tail_of(pattern: re.Pattern) -> re.Pattern | None:
    """``pattern`` without its leading ``\\b``: a pattern that starts with a literal name, which the regex engine can skip to. ``None`` for any
    other pattern (no leading boundary, a group or class first, a top-level alternative): those are searched as they are."""
    source = pattern.pattern
    if not isinstance(source, str) or not source.startswith("\\b") or not (source[2:3].isalnum() or source[2:3] == "_"):
        return None
    depth, escaped, in_class = 0, False, False
    for char in source[2:]:   # a top-level alternative would leave its other branches without the boundary
        if escaped:
            escaped = False
        elif char == "\\":
            escaped = True
        elif in_class:
            in_class = char != "]"
        elif char == "[":
            in_class = True
        elif char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
        elif char == "|" and depth == 0:
            return None
    return re.compile(source[2:], pattern.flags)


def _lead_finditer(pattern: re.Pattern, text: str, start: int = 0, end: int | None = None):
    """``pattern.finditer(text, start, end)`` for a ``pattern`` that begins ``\\b<name character>`` with no top-level ``|``, found literal-first.
    r7 (fable r6 blocker 1): a leading ``\\b`` gives the regex engine no literal to skip to, so each such pattern cost 10-20 ms over the 2 MB
    source, many times in every one of the ~430 scans the regression file runs; the literal first is 30x faster. The leading boundary is
    checked by hand (the character before is not a name character), and a rejected candidate restarts one character on, so no match the
    boundary regex finds can be skipped. The oracle test in the regression file checks it against the regex."""
    tail = _tail_of(pattern)
    limit = len(text) if end is None else end
    if tail is None:
        yield from pattern.finditer(text, start, limit)
        return
    position = start
    while position <= limit:
        found = tail.search(text, position, limit)
        if found is None:
            return
        at = found.start()
        if at and (text[at - 1].isalnum() or text[at - 1] == "_"):
            position = at + 1
            continue
        yield found
        position = found.end() if found.end() > at else at + 1


@functools.lru_cache(maxsize=64)
def _word_pattern(word: str) -> re.Pattern:
    return re.compile(rf"\b{re.escape(word)}\b")


def _word_matches(text: str, word: str, start: int = 0, end: int | None = None):
    """``re.finditer(rf"\\b{word}\\b", text, start, end)`` for a ``word`` that starts with a name character (every pinned member does)."""
    return _lead_finditer(_word_pattern(word), text, start, end)


def _collapsed_before(code: str, start: int, limit: int = _ESCAPE_WINDOW) -> str:
    """The ``limit`` characters before ``start`` with every run of whitespace (comments are already blank) collapsed to ONE space, however
    long the run. r3 (adversary A3): a fixed raw-character window lost the declarator to 91 padding spaces, so `uint64_t &v{ <91 spaces>
    displayFrame }` read as a plain read; the window counts collapsed characters, not raw ones."""
    out: list[str] = []
    index, previous_space, word_run = start - 1, False, 0
    while index >= 0 and len(out) < limit:
        char = code[index]
        if char.isspace():
            if not previous_space:
                out.append(" ")
            previous_space = True
            word_run = 0
        else:
            # r6 fix iteration 1 (adversary A1): the same padding class with an IDENTIFIER -- `uint64_t &<100 letters> = displayFrame;` pushed the
            # `&` out of the window. A run of more than _WORD_RUN_CAP name characters keeps its nearest _WORD_RUN_CAP, whatever its length.
            word_run = word_run + 1 if (char.isalnum() or char == "_") else 0
            if word_run <= _WORD_RUN_CAP:
                out.append(char)
            previous_space = False
        index -= 1
    return "".join(reversed(out))


def _collapsed_after(code: str, end: int, limit: int) -> str:
    """The ``limit`` characters from ``end`` on, whitespace runs collapsed to one space (the same padding class as _collapsed_before: a write
    operator pushed past a fixed window by blanks was read as no write)."""
    out: list[str] = []
    index, size, previous_space = end, len(code), False
    while index < size and len(out) < limit:
        char = code[index]
        if char.isspace():
            if not previous_space:
                out.append(" ")
            previous_space = True
        else:
            out.append(char)
            previous_space = False
        index += 1
    return "".join(out)


# r8 (adversary A1 on a2e68825, the class: a declarator whose initialiser outgrows the 90-character window): a reference declarator is bound
# to ANY expression up to the end of its statement, so the declarator is looked for in the whole statement before the member, not in a window
# that 32 padding terms (`auto &&a = ( 0, 0, ... displayFrame )`) push it out of. The statement starts after the last `;`, a `}`, or a `{`
# that opens a block (after `)`, `;`, `{`, `}`, `:`, `else`, `do`, `try`); a braced initialiser's `{` is NOT a boundary (`uint64_t &a{ 0, ... m }`).
#
# r8 fix iteration 2 (adversary pass 8 A3, A4): the statement may hold a NESTED block (`auto &&a = ( [] {}(), displayFrame )`: a `}` that is
# followed by `()`, `)`, `,`, `.`, `?`, `:` or an operator continues the expression, so the walk skips back over that block instead of stopping
# at it), may be longer than any fixed cap (a statement with no boundary within _STATEMENT_CAP characters is refused as unreviewable, not read
# as a plain use), and an address-of operand may be any parenthesised expression (`&( 0, displayFrame )`, `&( c ? m : m )`). A unary `&`
# follows an operator, `(`, `,`, `{`, `;`, `:`, `?` or `return` (a binary `a & ( b )` follows an operand and stays a read; _UNARY_ADDRESS_OF is
# defined above _ESCAPE_BEFORE, which uses it too).
_STATEMENT_DECLARATOR = re.compile(
    r"(?<!&)&\s*\w+\s*(?:=(?!=)|\{|\()"
    r"|\(\s*&\s*\w+\s*\)\s*(?:=(?!=)|\{|\()"
    r"|" + _REFERENCE_TYPE_WORD + r"\s*(?:\(\s*)*&&\s*\w+\s*(?:\)\s*)*[={(]"
    r"|" + _UNARY_ADDRESS_OF +
    r"|&\s*>\s*\(")
_STATEMENT_CAP = 20000
_BLOCK_BRACE_BEFORE = re.compile(r"(?:[);{}:]|\belse|\bdo|\btry)\s*$")
_CONTINUES_AFTER_BRACE = re.compile(r"\s*(?:[),.\]?:]|->|\(\s*\)|==|!=|\|\||&&)")


def _statement_start(code: str, start: int) -> int | None:
    """The offset where the statement holding ``start`` begins, or None when no boundary lies within _STATEMENT_CAP characters (fail closed)."""
    low = max(0, start - _STATEMENT_CAP)
    position = start
    while True:
        semicolon, close, brace = code.rfind(";", low, position), code.rfind("}", low, position), code.rfind("{", low, position)
        best = max(semicolon, close, brace)
        if best < 0:
            return None if low > 0 else 0
        if best == semicolon:
            return best + 1
        if best == close:
            if not _CONTINUES_AFTER_BRACE.match(code, best + 1):
                return best + 1
            depth, index = 0, best
            while index >= low:
                if code[index] == "}":
                    depth += 1
                elif code[index] == "{":
                    depth -= 1
                    if depth == 0:
                        break
                index -= 1
            if index < low:
                return None
            position = index
            continue
        if _BLOCK_BRACE_BEFORE.search(code[max(0, best - 8):best]):
            return best + 1
        position = best   # a braced initialiser belongs to the statement


def _escapes(code: str, start: int) -> bool:
    """Is the pinned name at ``start`` the operand of a pointer / reference / swap / increment? The 90-character window of ``_ESCAPE_BEFORE``
    plus (r8, A1) a reference declarator anywhere earlier in the same statement; a statement too long to read is an escape."""
    if _ESCAPE_BEFORE.search(_collapsed_before(code, start)):
        return True
    first = _statement_start(code, start)
    if first is None:
        return True
    if first >= start:
        return False
    return _STATEMENT_DECLARATOR.search(_collapsed_before(code[first:start], start - first, _STATEMENT_CAP)) is not None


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
    "pacedMeasuredHoldLanding", "correctedStart", "dropFrameTick", "verdict", "requiredFrames",
    # APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1: the pinned capture's inputs and the helpers it reads them through (a macro over any of
    # them rewrites a pinned statement while its text still matches)
    "m_playbackSmokeTargetPresentedFrames", "m_playbackSmokePinnedWindow", "m_playbackSmokeLastPresentedFrame",
    "m_playbackSmokePresentedFrames", "PinnedWindowPresents", "sourceFrameInsideAdmittedWindow", "pinnedWindowFirstFrame",
    "pinnedPresentStopCount", "pinnedWindowObservedFrames", "pinnedUnpacedHoldReached", "pinnedCaptureObservedFrames",
    "pinnedWindowShownCount", "measuredPlayLoopShouldStop", "pacedMeasuredHoldReached", "pacedMeasuredHoldApplies",
    "notePresent", "arm", "displayFrame",
    "m_automationPacingIsolated", "m_pacedMeasuredHoldSession", "m_playbackSmokeActive", "m_playbackSmokeSessionId"})


# r3 fix iteration 2 (adversary A1 on 60e25099): the digraph `%:define` and a line-spliced `#de\<nl>fine` re-spelled that macro past
# _DEFINE. Fail-closed on the spelling, the way the key table's rule is: the text is read as translation phases 1-2 read it (the
# trigraph `??=` and the digraph `%:` are `#`, a backslash-newline splice -- trailing blanks allowed, as GCC allows them -- joins the
# lines), comments and literals are blanked, and then the word `define` followed by a protected name ANYWHERE fails -- with or
# without a `#`, across any whitespace (a block comment between `#` and `define` blanks to whitespace, newlines included).
_COUNTER_RESPELL_SPLICE = re.compile(r"\\[ \t\f\v]*\r?\n")
_COUNTER_DEFINE_ANYWHERE = re.compile(r"(?<!\w)define\s+([A-Za-z_]\w*)")

# r4 (adversary A1 on f7e81e1a, and advisory A3, its sibling at the reset): the pinned landing call and the pinned reset name
# `playback_frame_range::`, and a namespace alias (`namespace playback_frame_range = ::hold_override;`) made that qualifier resolve to an
# override -- one taking the high-water mark by reference and writing it, or returning an armed counter -- while the text still matched.
# A qualified name resolves through the qualifier's own declaration only, so the qualifier is the thing to pin: outside the namespace's
# own opening (`namespace playback_frame_range {`) in its defining header, every `playback_frame_range` token in a scanned source must be
# followed by `::`. An alias, a reopened namespace, a type alias, a local type or a variable of that name fails.
_QUALIFIER_DEFINING_SOURCE = "platform/qt/PlaybackFrameRange.h"
_QUALIFIER_TOKEN = re.compile(r"(?<!\w)playback_frame_range(?!\w)")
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
            elif match.group(1) in _pinned_capture_macro_tokens():
                # r3 (fable H4): the pinned-capture token set is every identifier of a pinned statement, so it holds generic words
                # (`frames`, `state`, `now`); name the set the word belongs to rather than blaming the source-frame counter.
                problems.append(f"{path}:{_line_of(blank, match.start())}: #define of {match.group(1)}, an identifier that a pinned-capture "
                                "statement, declaration or ledger member in app_play_scan.py uses (a macro over it rewrites the pinned text; "
                                "rename the macro, or review the token)")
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
        after = _collapsed_after(blank, match.end(), 80)
        line = _line_of(blank, match.start())
        if _escapes(blank, match.start()):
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
        after = _collapsed_after(blank, match.end(), 60)
        line = _line_of(blank, match.start())
        if _escapes(blank, match.start()):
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
# written only at the two reviewed programmaticPlay sites (the adopted running Play, the admitted Play), each from the
# gate's own values. Anywhere else -- a stray `m_playRequestedSeconds = 3600;` after the gate -- fails the scan.
# member -> (the only allowed assignment, {function: count})
PINNED_BUDGET_WRITES = {
    "m_playRequestedSeconds": (re.compile(r"\s*=\s*requestedSeconds\s*;"), {"MainWindow::programmaticPlay": 2}),
    "m_playPaceFps": (re.compile(r"\s*=\s*verdict\.paceFps\s*;"), {"MainWindow::programmaticPlay": 2}),
}
_SCALAR_WRITE_AFTER = re.compile(_WRITE_OP)   # r31: the shared rule (a parenthesised budget write is a write too)


def _scan_budget_writes(blank: str) -> list[str]:
    problems: list[str] = []
    if not blank:
        return problems
    spans = function_spans(blank)
    for member, (allowed, pins) in PINNED_BUDGET_WRITES.items():
        found: dict[str, int] = {}
        for match in _word_matches(blank, member):
            function = _enclosing(spans, match.start())
            line = _line_of(blank, match.start())
            after = _collapsed_after(blank, match.end(), 60)
            if _escapes(blank, match.start()):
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
    # APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1: the pinned capture's inputs are declared here and nothing else touches them.
    "m_playbackSmokeTargetPresentedFrames": (re.compile(r"\s*=\s*0\s*;"), 1),
    "m_playbackSmokeLastPresentedFrame": (re.compile(r"\s*=\s*-1\s*;"), 1),
    "m_playbackSmokePresentedFrames": (re.compile(r"\s*=\s*0\s*;"), 1),
    "m_playbackSmokePinnedWindow": (re.compile(r"\s*;"), 1),
    "m_automationPacingIsolated": (re.compile(r"\s*=\s*false\s*;"), 1),
    "m_pacedMeasuredHoldSession": (re.compile(r"\s*=\s*0\s*;"), 1),
    "m_playbackSmokeActive": (re.compile(r"\s*=\s*false\s*;"), 1),
    "m_playbackSmokeSessionId": (re.compile(r"\s*=\s*0\s*;"), 1),
}


def _scan_header_members(text: str) -> list[str]:
    problems: list[str] = []
    if not text:
        return problems
    blank, _ = strip_cpp(text)
    for member, (allowed, expected) in PINNED_HEADER_USES.items():
        found = 0
        for match in _word_matches(blank, member):
            after = _collapsed_after(blank, match.end(), 40)
            if allowed.match(after) and not _escapes(blank, match.start()):
                found += 1
            else:
                problems.append(f"platform/qt/MainWindow.h:{_line_of(blank, match.start())}: {member} used in the header other than "
                                f"its declaration / read-only accessor: {_normalise(blank[match.start():match.start() + 70])}")
        if found != expected:
            problems.append(f"platform/qt/MainWindow.h: {member} has {found} reviewed use(s), pinned {expected}")
    return problems


# APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1 (#881 REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1: Grok G7 PR comment 7066092549, adversary pass 6 A5
# and pass 7 A6): the pinned capture's INPUTS. A frame-pinned capture (--target-presented-frames) is judged on the PinnedWindowPresents ledger:
# the present path arms it from the counter's start frame, the admitted requirement and the target, then notes every presented source frame;
# the stop, the measured-play loop, the unpaced / paced holds and the exit-11 check all read the target and the ledger. #881's scan pinned
# the loop's call text only, so two mutations left it clean -- the membership test replaced with `true` / the target zeroed before its use,
# and a sibling member (the counter's start frame) handed over where the presented frame belongs. Three layers close the class, each
# fail-closed (a legitimate change means editing THIS table, in review):
#   1. PINNED_CAPTURE_STATEMENTS: the exact (comment-stripped, whitespace-normalised) statements that read the inputs, once, by function.
#      A constant, a sibling member, a dead guard or a neighbour-statement inserted INTO a pinned statement changes it.
#   2. PINNED_CAPTURE_MEMBERS: a use ledger per input -- every use by enclosing function and kind (write kinds with their one allowed
#      right-hand side; the decision-relevant reads counted). A `= 0;` / `*= 0;` / reset inserted BEFORE a use leaves the pinned statement
#      intact but adds a write; a use swapped for a sibling member moves a count. The header declarations are pinned in PINNED_HEADER_USES.
#   3. PINNED_CAPTURE_HEADER_STATEMENTS: the ledger and its pure helpers in PlaybackFrameRange.h (the membership test, arm, notePresent,
#      the shown / stop / observed counts, the holds) by exact definition, scanned whenever that header is in the scanned sources.
# The identifiers they rely on are also protected from a #define (COUNTER_MACRO_IDENTIFIERS above).
PINNED_CAPTURE_STATEMENTS = {
    "MainWindow::runGuiPlaybackSmoke": (
        "m_playbackSmokeTargetPresentedFrames = qMax( 0, options.targetPresentedFrames );",
        "contactSheetEndFrame = contactSheetLoopCutOutFrame; } const playback_frame_range::PinnedWindowPresents &pinnedWindow = "
        "m_playbackSmokePinnedWindow; const int64_t pinnedObservedFrames = playback_frame_range::pinnedWindowObservedFrames( "
        "m_playbackSmokeTargetPresentedFrames, pinnedWindow ); if( m_playbackSmokeTargetPresentedFrames > 0 && pinnedObservedFrames "
        "!= m_playbackSmokeTargetPresentedFrames ) {",
        "<< static_cast<qlonglong>( pinnedWindow.repeats ) << \").\\n\"; return 11; } if( options.exerciseClipLifecycleStress && "
        "!stressAttempted )",
    ),
    "MainWindow::playbackHandling": (
        "const bool pacedHoldArmed = m_pacedMeasuredHoldSession != 0 && m_playbackSmokeActive && m_pacedMeasuredHoldSession == "
        "m_playbackSmokeSessionId;",
        "if( playback_frame_range::pacedMeasuredHoldReached( m_automationPacingIsolated, mlvappPlaybackUnpacedRequested(), "
        "pacedHoldArmed, m_playbackSmokeTargetPresentedFrames, m_sourceAdvance.consumed(), m_playRequiredSourceFrames ) ) { "
        "notePacedMeasuredHold(); return; }",
        "const bool pacedHoldClampArmed = playback_frame_range::pacedMeasuredHoldApplies( m_automationPacingIsolated, "
        "mlvappPlaybackUnpacedRequested(), pacedHoldArmed, m_playbackSmokeTargetPresentedFrames, m_playRequiredSourceFrames );",
        "if( m_automationPacingIsolated && mlvappPlaybackUnpacedRequested() && programmaticPlayConsumed() && "
        "playback_frame_range::pinnedUnpacedHoldReached( m_playbackSmokeTargetPresentedFrames, m_sourceAdvance.consumed(), "
        "m_playRequiredSourceFrames ) ) return;",
    ),
    "MainWindow::notePlaybackSmokePresentedFrame": (
        # the present path: the last presented frame, the raw count, the arm (guard, start frame, requirement, target) and the note
        "m_playbackSmokeLastPresentedTime = now; m_playbackSmokeLastPresentedFrame = static_cast<int>( displayFrame ); "
        "++m_playbackSmokePresentedFrames; if( m_playbackSmokeTargetPresentedFrames > 0 && m_sourceAdvance.consumed() > 0 ) "
        "m_playbackSmokePinnedWindow.arm( playback_frame_range::pinnedWindowFirstFrame( m_sourceAdvance.startFrame ), "
        "m_playRequiredSourceFrames, m_playbackSmokeTargetPresentedFrames ); m_playbackSmokePinnedWindow.notePresent( "
        "static_cast<int64_t>( displayFrame ) ); const auto avgSmokeMs = [this]( double sum ) -> double",
        # the stop: the distinct pinned-window frames shown, never raw presents alone
        "&& ui->actionPlay->isChecked() ) { if( playback_frame_range::pinnedPresentStopCount( m_playbackSmokePinnedWindow ) < "
        "m_playbackSmokeTargetPresentedFrames ) return; m_playbackInternalSliderAdvance = true;",
    ),
    "MainWindow::drawFrameReady": (
        "ui->actionDropFrameMode->isChecked(), m_playbackSmokeTargetPresentedFrames > 0 );",
    ),
}

_ANY = "any"
# A write of the member itself: `=` / a compound assignment (closing parentheses may precede it) or a post-increment ADJACENT to it. Unlike
# _WRITE_OP, a `) ++other;` after a flag read (`if( m_flag ) ++counter;`) is not a write of the member.
_CAPTURE_SELF_WRITE = re.compile(r"(?:\s*\))*\s*(?:(?:[-+*/%&|^]|<<|>>)?=(?!=)|\b(?:and|or|xor)_eq\b)|\s*(?:\+\+|--)")
_CAPTURE_FIELD_WRITE = re.compile(r"\s*(?:\.|->)\s*\w+(?:\s*\[[^\]]*\])*" + _WRITE_OP)
_CAPTURE_UNREVIEWED_CALL = re.compile(r"\s*(?:\.|->)\s*(?!arm\b|notePresent\b|armed\b)\w+\s*\(")
# member -> (kinds, pins). A kind is (name, before regex or None, after regex or None); a use matching none is a `read` unless it is a write
# (an assignment, a compound assignment, ++ / --, a field write, a call that is not arm / notePresent / armed) or an escape (&, swap, move).
# pins: {function: {kind: count | "any"}}; the "*" function holds the kinds that are free everywhere (a telemetry read).
PINNED_CAPTURE_MEMBERS = {
    "m_playbackSmokeTargetPresentedFrames": (
        (("assign", None, re.compile(r"\s*=\s*qMax\(\s*0\s*,\s*options\.targetPresentedFrames\s*\)\s*;")),),
        {"MainWindow::runGuiPlaybackSmoke": {"assign": 1, "read": 5},      # the one write; the loop, the exit-11 check and its message
         "MainWindow::playbackHandling": {"read": 3},                       # the paced / unpaced holds
         "MainWindow::notePlaybackSmokePresentedFrame": {"read": 5},        # the arm, the stop
         "MainWindow::drawFrameReady": {"read": 1},                         # oldest-ready-first acquisition
         "MainWindow::finishPlaybackSmokeTelemetry": {"read": _ANY}},       # the receipt echoes it
    ),
    "m_playbackSmokeLastPresentedFrame": (
        (("reset", None, re.compile(r"\s*=\s*-1\s*;")),
         ("present", None, re.compile(r"\s*=\s*static_cast<int>\(\s*displayFrame\s*\)\s*;"))),
        {"MainWindow::runGuiPlaybackSmoke": {"read": 3},                    # the contact sheet's end frame and the not-met message
         "MainWindow::beginPlaybackSmokeTelemetry": {"reset": 1},
         "MainWindow::notePlaybackSmokePresentedFrame": {"read": 1, "present": 1},
         "MainWindow::finishPlaybackSmokeTelemetry": {"read": _ANY}},
    ),
    "m_playbackSmokePinnedWindow": (
        (("bind", re.compile(r"const\s+playback_frame_range::PinnedWindowPresents\s*&\s*\w+\s*=\s*$"), re.compile(r"\s*;")),
         ("reset", None, re.compile(r"\s*=\s*playback_frame_range::PinnedWindowPresents\s*\(\s*\)\s*;")),
         ("arm", None, re.compile(r"\s*\.\s*arm\s*\(")),
         ("note", None, re.compile(r"\s*\.\s*notePresent\s*\("))),
        {"MainWindow::runGuiPlaybackSmoke": {"read": 1, "bind": 1},         # the loop's stop count; the const binding the exit-11 check reads
         "MainWindow::beginPlaybackSmokeTelemetry": {"reset": 1},
         "MainWindow::notePlaybackSmokePresentedFrame": {"arm": 1, "note": 1, "read": 1}},
    ),
    "m_playbackSmokePresentedFrames": (
        (("increment", re.compile(r"\+\+\s*$"), re.compile(r"\s*;")),
         ("reset", None, re.compile(r"\s*=\s*0\s*;"))),
        {"MainWindow::beginPlaybackSmokeTelemetry": {"reset": 1},
         "MainWindow::notePlaybackSmokePresentedFrame": {"increment": 1},
         "*": {"read": _ANY}},                                              # the raw count is read all over the telemetry
    ),
    # The sibling inputs the sweep (RUN\sibling-sweep.md) found open: what the holds, the pacing and the requirement are decided on.
    "m_automationPacingIsolated": (
        (("isolate", None, re.compile(r"\s*=\s*true\s*;")),),
        {"MainWindow::isolateAutomationPacing": {"isolate": 1},
         "MainWindow::runHeadlessPlaybackProfile": {"read": 1},
         "MainWindow::runGuiPlaybackSmoke": {"read": 2},
         "MainWindow::playbackHandling": {"read": 3},                       # the paced / unpaced holds and the clamp
         "MainWindow::writeSettings": {"read": 1},
         "MainWindow::getFramerate": {"read": 1},
         "MainWindow::playbackPaceGuardFps": {"read": 1},
         "MainWindow::finishPlaybackSmokeTelemetry": {"read": _ANY}},
    ),
    "m_pacedMeasuredHoldSession": (
        (("arm", None, re.compile(r"\s*=\s*\(\s*options\.exerciseClipLifecycleStress\s*\|\|\s*!\s*m_playbackSmokeActive\s*\)\s*\?\s*0"
                                  r"\s*:\s*m_playbackSmokeSessionId\s*;")),
         ("clear", None, re.compile(r"\s*=\s*0\s*;"))),
        {"MainWindow::runGuiPlaybackSmoke": {"arm": 1, "clear": 1},
         "MainWindow::finishPlaybackSmokeTelemetry": {"clear": 1},
         "MainWindow::measuredDispatchBegin": {"read": 1},
         "MainWindow::playbackHandling": {"read": 2}},
    ),
    "m_playbackSmokeActive": (
        (("begin", None, re.compile(r"\s*=\s*true\s*;")), ("end", None, re.compile(r"\s*=\s*false\s*;"))),
        {"MainWindow::beginPlaybackSmokeTelemetry": {"begin": 1},
         "MainWindow::finishPlaybackSmokeTelemetry": {"end": 1},
         "*": {"read": _ANY}},                                              # the flag is read all over the present path
    ),
    # r3 (fable B3): the operands of the present-path statements that had no ledger. `displayFrame` is notePlaybackSmokePresentedFrame's by-value
    # parameter (PINNED_CAPTURE_SCOPES; its type is pinned by PINNED_CAPTURE_SIGNATURES): no write of any kind, reads free. The session id is
    # advanced twice in beginPlaybackSmokeTelemetry (`++`, then `if( == 0 ) ++`, the pinned depths) and read everywhere else.
    "displayFrame": (
        (),
        {"MainWindow::notePlaybackSmokePresentedFrame": {"read": _ANY}},
    ),
    "m_playbackSmokeSessionId": (
        (("advance", re.compile(r"\+\+\s*$"), re.compile(r"\s*;")),),
        {"MainWindow::beginPlaybackSmokeTelemetry": {"advance": 2},
         "*": {"read": _ANY}},
    ),
    "m_playRequiredSourceFrames": (
        (("admit", None, re.compile(r"\s*=\s*verdict\.requiredFrames\s*;")),),
        # Writes only. Its reads stay free (r31, test_playback_launcher_receipt_oracle: a plain read injected into the smoke is clean by
        # contract), so a read swapped for a sibling / a constant is the open successor (APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-2).
        {"MainWindow::programmaticPlay": {"admit": 2},
         "*": {"read": _ANY}},
    ),
}

# PlaybackFrameRange.h: the ledger and its pure helpers, by exact definition (comment-stripped, whitespace-normalised).
PINNED_CAPTURE_HEADER = "platform/qt/PlaybackFrameRange.h"
PINNED_CAPTURE_HEADER_STATEMENTS = (
    "inline bool sourceFrameInsideAdmittedWindow( int64_t sourceFrame, bool counterArmed, int64_t windowStartFrame, "
    "int64_t requiredSourceFrames ) { return counterArmed && requiredSourceFrames > 0 && sourceFrame >= windowStartFrame && "
    "static_cast<uint64_t>( sourceFrame ) - static_cast<uint64_t>( windowStartFrame ) < static_cast<uint64_t>( requiredSourceFrames ); }",
    "inline int64_t pinnedCaptureObservedFrames( int64_t targetPresentedFrames, int64_t presentedFrames, int64_t windowPresentedFrames ) "
    "{ if( windowPresentedFrames == presentedFrames ) return presentedFrames; return windowPresentedFrames == targetPresentedFrames ? "
    "presentedFrames : windowPresentedFrames; }",
    "inline int64_t pinnedWindowFirstFrame( int64_t counterStartFrame ) { return counterStartFrame + 1; }",
    "struct PinnedWindowPresents { int64_t windowStart = 0; int64_t windowFrames = 0; int64_t target = 0; int64_t identityFrame = -1; "
    "std::vector<unsigned char> seen; int64_t distinct = 0; int64_t outside = 0; int64_t repeats = 0; int64_t lastFrame = -1; "
    "bool armed() const { return windowFrames > 0; } void arm( int64_t firstFrame, int64_t frames, int64_t targetFrames ) { "
    "if( armed() || frames <= 0 || targetFrames <= 0 ) return; windowStart = firstFrame; windowFrames = frames; target = targetFrames; "
    "identityFrame = firstFrame + ( targetFrames < frames ? targetFrames : frames ) - 1; seen.assign( static_cast<size_t>( frames ), 0 ); "
    "} void notePresent( int64_t sourceFrame ) { lastFrame = sourceFrame; if( armed() && sourceFrame == windowStart - 1 && distinct == 0 "
    "&& outside == 0 ) { ++repeats; return; } if( !sourceFrameInsideAdmittedWindow( sourceFrame, armed(), windowStart, windowFrames ) ) "
    "{ ++outside; return; } unsigned char &shown = seen[static_cast<size_t>( sourceFrame - windowStart )]; if( shown ) { ++repeats; "
    "return; } shown = 1; ++distinct; } };",
    "inline int64_t pinnedWindowShownCount( const PinnedWindowPresents &w ) { if( !w.armed() || w.distinct < w.target || w.lastFrame == "
    "w.identityFrame ) return w.distinct; return w.target - 1; }",
    "inline int64_t pinnedPresentStopCount( const PinnedWindowPresents &w ) { if( w.armed() && w.outside > 0 ) return w.target; "
    "return pinnedWindowShownCount( w ); }",
    "inline int64_t pinnedWindowObservedFrames( int64_t targetPresentedFrames, const PinnedWindowPresents &w ) { return "
    "pinnedCaptureObservedFrames( targetPresentedFrames, w.distinct + w.outside, pinnedWindowShownCount( w ) ); }",
    "inline bool pinnedUnpacedHoldReached( int64_t targetPresentedFrames, int64_t consumedSourceFrames, int64_t requiredSourceFrames ) "
    "{ return targetPresentedFrames <= 0 || consumedSourceFrames > requiredSourceFrames; }",
    "inline bool pacedMeasuredHoldApplies( bool automationIsolated, bool unpacedRequested, bool armedForOpenSession, "
    "int64_t targetPresentedFrames, int64_t requiredSourceFrames ) { return automationIsolated && !unpacedRequested && "
    "armedForOpenSession && targetPresentedFrames <= 0 && requiredSourceFrames > 0; }",
    "inline bool pacedMeasuredHoldReached( bool automationIsolated, bool unpacedRequested, bool armedForOpenSession, "
    "int64_t targetPresentedFrames, int64_t consumedSourceFrames, int64_t requiredSourceFrames ) { return pacedMeasuredHoldApplies( "
    "automationIsolated, unpacedRequested, armedForOpenSession, targetPresentedFrames, requiredSourceFrames ) && "
    "consumedSourceFrames >= requiredSourceFrames; }",
    "inline bool measuredPlayLoopShouldStop( PlayStopState state, bool stressPending, int64_t targetPresentedFrames, "
    "int64_t presentedFrames, int64_t requiredSourceFrames, bool playStillRunning, int64_t consumedSourceFrames ) { switch( state ) { "
    "case PlayStopState::SafetyTimeout: case PlayStopState::EndedEarly: case PlayStopState::PaceTooSlow: return true; case "
    "PlayStopState::Reached: if( stressPending ) return false; return !( targetPresentedFrames > 0 && presentedFrames < "
    "targetPresentedFrames && targetPresentedFrames <= requiredSourceFrames && playStillRunning && ( consumedSourceFrames < "
    "requiredSourceFrames || consumedSourceFrames - requiredSourceFrames < kMeasuredPlayMaxFramesInFlight ) ); case "
    "PlayStopState::Continue: break; } return false; }",
)


PINNED_CAPTURE_DECLARATIONS = (
    "int m_playbackSmokeTargetPresentedFrames = 0;",
    "int m_playbackSmokeLastPresentedFrame = -1;",
    "int m_playbackSmokePresentedFrames = 0;",
    "playback_frame_range::PinnedWindowPresents m_playbackSmokePinnedWindow;",
    "bool m_automationPacingIsolated = false;",
    "uint64_t m_pacedMeasuredHoldSession = 0;",
    "bool m_playbackSmokeActive = false;",
    "uint64_t m_playbackSmokeSessionId = 0;",
)
# How many times each pinned helper's NAME appears in PlaybackFrameRange.h (its definition plus the pinned helpers' own calls).
PINNED_CAPTURE_HEADER_NAME_COUNTS = {
    "sourceFrameInsideAdmittedWindow": 2, "pinnedCaptureObservedFrames": 2, "pinnedWindowFirstFrame": 1, "pinnedWindowShownCount": 3,
    "pinnedPresentStopCount": 1, "pinnedWindowObservedFrames": 1, "pinnedUnpacedHoldReached": 1, "pacedMeasuredHoldApplies": 2,
    "pacedMeasuredHoldReached": 1, "measuredPlayLoopShouldStop": 1, "PinnedWindowPresents": 4,
}
# Statement texts that begin in the middle of a statement (a stream chain, a condition tail, an argument tail): the control context is
# pinned for the statements that begin at a statement boundary only.
_CAPTURE_FRAGMENT_STARTS = ("<<", "&&", "ui->")
# (function, index into PINNED_CAPTURE_STATEMENTS[function]) -> the number of control constructs that govern the statement (default 0).
PINNED_CAPTURE_STATEMENT_DEPTHS: dict[tuple[str, int], int] = {
    ("MainWindow::runGuiPlaybackSmoke", 1): 1,          # starts inside `if( contactSheetSpanWrapped ) {` (the pin includes its closing brace)
    ("MainWindow::playbackHandling", 0): 1,             # the hold statements sit in the engine tick's reviewed enclosing block
    ("MainWindow::playbackHandling", 1): 1,
    ("MainWindow::playbackHandling", 2): 1,
    ("MainWindow::playbackHandling", 3): 1,
    # r3 (fable B1): the statements that begin mid-statement, walked like the rest (measured on the real tree, reviewed)
    ("MainWindow::notePlaybackSmokePresentedFrame", 1): 1,   # `&& ui->actionPlay->isChecked() ) {...` inside the stop condition's `if(`
    ("MainWindow::drawFrameReady", 0): 2,                    # the acquisition call's argument tail, inside two control blocks
    ("MainWindow::runGuiPlaybackSmoke", 2): 1,               # the exit-11 message's tail, inside the verdict's `if( ... ) {`
}
# (member, function, kind) -> the control depth of each write of that kind (default: 0 each).
PINNED_CAPTURE_WRITE_DEPTHS: dict[tuple[str, str, str], tuple[int, ...]] = {
    ("m_playbackSmokePinnedWindow", "MainWindow::notePlaybackSmokePresentedFrame", "arm"): (1,),    # `if( target > 0 && consumed() > 0 ) arm(...)`
    ("m_playRequiredSourceFrames", "MainWindow::programmaticPlay", "admit"): (0, 1),                # the admitted Play; the adopted running Play
    ("m_playbackSmokeSessionId", "MainWindow::beginPlaybackSmokeTelemetry", "advance"): (0, 1),     # `++id;` then `if( id == 0 ) ++id;`
}

_CAPTURE_ESCAPE_BEFORE = _ESCAPE_BEFORE
# r3 (fable B3): a pinned statement's local operand (`displayFrame`, a by-value parameter) has no member to ledger, so it is scoped to its one
# function; a use inside another function is another variable. A DECLARATION of the name in that function (a shadowing local) is refused.
PINNED_CAPTURE_SCOPES = {"displayFrame": "MainWindow::notePlaybackSmokePresentedFrame"}
PINNED_CAPTURE_SIGNATURES = (
    "void MainWindow::notePlaybackSmokePresentedFrame( uint64_t displayFrame, const RenderFrameThread::ReadyFrame &readyFrame, "
    "const PresentationRequestContext &requestContext )",)
_CAPTURE_SHADOW_DECL = re.compile(r"(?:[\w>]\s*[*&]*\s+|[\w>]\s*[*&]+\s*)$")
# r3 (fable B2): a pinned member read inside a call's argument list is a by-value read only when the callee takes it by value. The callees
# the real tree passes them to (surveyed by RUN\survey_callees.py) are reviewed here; any other callee, and any callee that is not a plain
# name (a lambda, a call result, a functor: `[]( int &v ){ v = 0; }( member )`), fails.
# r3 fix iteration 1 (adversary A1 on 5fc9cb72): a callee is reviewed by NAME AND QUALIFICATION -- `x.arg( v )` is QString::arg, a bare `arg( v )` is
# whatever a local named `arg` is (`auto arg = []( uint64_t &v ){ v = 0; };`). The qualifications the real tree uses: "member" (`.name` / `->name`),
# "scope" (`ns::name`) and "bare" (`name`); a bare name must also not be declared as a local anywhere in MainWindow.cpp (_CALLEE_LOCAL_DECL).
_BARE_OR_SCOPE = frozenset({"bare", "scope"})
PINNED_CAPTURE_BYVALUE_CALLEES: dict[str, frozenset[str]] = {
    **{name: frozenset({"bare"}) for name in ("if", "while", "for", "switch", "return", "sizeof", "static_cast")},
    **{name: frozenset({"member"}) for name in ("arg", "insert", "arm", "setGuiTraceActive")},
    **{name: _BARE_OR_SCOPE for name in (
        "qMax", "qMin", "qAbs", "bool01",
        # the pinned header's helpers (PINNED_CAPTURE_HEADER_STATEMENTS pins their by-value parameters; PINNED_CAPTURE_HEADER_NAME_COUNTS their names)
        "pinnedPresentStopCount", "pinnedWindowObservedFrames", "pinnedUnpacedHoldReached", "pacedMeasuredHoldReached",
        "pacedMeasuredHoldApplies", "measuredPlayLoopShouldStop", "pacedMeasuredHoldLanding",
        # reviewed by-value callees outside the pinned header (survey RUN\scan_real.py, 2026-11-30)
        "playbackAcquiresOldestReadyFirst", "presentedTransitionInfersLoopWrap", "presentationLoopWraps", "fpsExcludingGrabCost",
        "fpsAfterFirstPresent", "contactSheetInPassTargetsAreSourceFrames", "contactSheetInPassTargetSourceFrames", "guardPaceFps",
        "hopPresentInterval", "gpuPresentEventSetContext", "resetSwapTelemetry", "evaluatePlayStop",
        "m_window")},   # m_window: MainWindow.cpp:5705, a member initialiser `m_window( ( window->m_playbackSmokeActive && ... ) ? window : nullptr )`
}
# A braced initialiser reviewed by its type: PlaybackGateCounters (platform/qt/PlaybackGatePolicy.h) is four `int` fields, so
# `PlaybackGateCounters{ framesPresented, ..., framesExpected }` (finishPlaybackSmokeTelemetry) copies. The header is not a scanned source:
# a reference member added there is the open successor APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-2.
PINNED_CAPTURE_BYVALUE_CALLEES["PlaybackGateCounters"] = frozenset({"initialiser"})
_CALLEE_LOCAL_DECL = re.compile(r"\bauto\s*(?:&&?|\*)?\s*(\w+)\b|\b(\w+)\s*=\s*(?:\[|std::function\b)")
_NOT_A_TYPE = frozenset({"return", "case", "else", "do", "throw", "sizeof", "new", "delete", "co_return", "typeid"})
_CALLEE_TEXT = re.compile(r"([A-Za-z_]\w*)\s*(?:<[^;(){}]*>)?\s*$")
# the longest argument list worth walking back through; a use deeper than this in one statement is treated as a plain read (listed non-promise)
_CALLEE_WALK = 600
_CAPTURE_PAREN_POST_INC = re.compile(r"\s*(?:\)\s*)+(?:\+\+|--)")
_CAPTURE_OPEN_PAREN = re.compile(r"\(\s*$")
_CAPTURE_CONTROL_PAREN = re.compile(r"\b(?:if|while|for|switch|catch)\s*\(\s*$")
_CONTROL_WORDS = ("if", "while", "for", "switch", "catch")
_PINNED_CAPTURE_TOKENS: frozenset[str] | None = None


def _pinned_capture_macro_tokens() -> frozenset[str]:
    """Adversary pass A3: EVERY identifier of a pinned statement, header definition, declaration or ledger member. A `#define` over any
    of them (`targetPresentedFrames`, `qMax`, `options`) rewrites the pinned statement while its text still matches."""
    global _PINNED_CAPTURE_TOKENS
    if _PINNED_CAPTURE_TOKENS is None:
        texts = [statement for statements in PINNED_CAPTURE_STATEMENTS.values() for statement in statements]
        texts += list(PINNED_CAPTURE_HEADER_STATEMENTS) + list(PINNED_CAPTURE_DECLARATIONS) + list(PINNED_CAPTURE_MEMBERS)
        _PINNED_CAPTURE_TOKENS = frozenset(token for text in texts for token in re.findall(r"[A-Za-z_]\w*", text))
    return _PINNED_CAPTURE_TOKENS


def _matching_open_paren(code: str, close_paren: int) -> int:
    depth = 0
    for index in range(close_paren, -1, -1):
        if code[index] == ")":
            depth += 1
        elif code[index] == "(":
            depth -= 1
            if depth == 0:
                return index
    return -1


def _brace_is_control(code: str, brace: int, floor: int) -> bool:
    """Is the block opened at ``brace`` the body of an if / else / do / try / while / for / switch / catch?"""
    cursor = brace - 1
    while cursor >= floor and code[cursor].isspace():
        cursor -= 1
    if cursor < floor:
        return False
    if code[cursor] == ")":
        opening = _matching_open_paren(code, cursor)
        if opening < 0:
            return False
        head = code[max(floor, opening - 12):opening].rstrip()
        return any(head.endswith(word) and not (len(head) > len(word) and (head[-len(word) - 1].isalnum() or head[-len(word) - 1] == "_"))
                   for word in _CONTROL_WORDS)
    word = re.search(r"(?<![\w])(else|do|try)$", code[max(floor, cursor - 6):cursor + 1])
    return bool(word)


_HEAD = re.compile(r"\s*(?:(else|do)\b|(if|while|for|switch)\b)")


def _braceless_control_heads(prefix: str) -> tuple[int, str]:
    """(how many braceless `if (..)` / `else` / `while (..)` / `for (..)` / `do` heads precede a statement in ``prefix``, the text left after
    them). r3 (fable B1): the head's parentheses are matched as a unit, so the `;` inside `for( ; false; )` / `if( int dead = 0; false )` is part
    of the head, not a statement boundary. An unterminated head (the use sits inside its condition) counts and leaves no remainder."""
    count, index, size = 0, 0, len(prefix)
    while True:
        match = _HEAD.match(prefix, index)
        if not match:
            return count, prefix[index:].strip()
        count += 1
        index = match.end()
        if match.group(2):
            open_at = prefix.find("(", index)
            if open_at < 0:
                return count, ""
            depth, cursor = 0, open_at
            while cursor < size:
                if prefix[cursor] == "(":
                    depth += 1
                elif prefix[cursor] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                cursor += 1
            if cursor >= size:
                return count, ""
            index = cursor + 1


def _brace_is_plain(code: str, brace: int, floor: int) -> bool:
    """A bare `{ ... }` block (after `;`, `{`, `}` or a label): it governs nothing. Anything else that is not a control body -- a lambda
    (`[&]() {`, `[&] {`), a braced initialiser (`x{`, `= {`), a trailing-return body -- is OPAQUE: its code may never run where it stands."""
    cursor = brace - 1
    while cursor >= floor and code[cursor].isspace():
        cursor -= 1
    return cursor < floor or code[cursor] in ";{}:"


_FLOW_EXIT = re.compile(r"\b(?:return|throw|break|continue|goto)\b")
# r4: the specifiers that may stand between a lambda's parameter list and its body (`mutable`, `constexpr`, `noexcept`, a trailing return)
_LAMBDA_SPECIFIER_TAIL = re.compile(r"(?:\bmutable|\bconstexpr|\bconsteval|\bnoexcept|->\s*[\w:<>*&\s,]+?)\s*$")


def _is_lambda_introducer(code: str, close_bracket: int, floor: int) -> bool:
    """Is the `]` at ``close_bracket`` the end of a lambda introducer `[...]`? Its `[` must stand where an expression starts (after an
    operator, `(`, `,`, `{`, `;`, `return`): `a[2]{ ... }` is an array declarator, `f()[0]` a subscript."""
    depth, index = 0, close_bracket
    while index >= floor:
        if code[index] == "]":
            depth += 1
        elif code[index] == "[":
            depth -= 1
            if depth == 0:
                break
        index -= 1
    if index < floor:
        return False
    before = code[max(floor, index - 12):index].rstrip()
    if re.search(r"(?<![\w])(?:return|co_return|co_yield)$", before):
        return True
    return not before or not (before[-1].isalnum() or before[-1] in "_)]")


def _brace_is_lambda_body(code: str, brace: int, floor: int) -> bool:
    """r4 (hosted CI on the master merge, LOOK-LABEL-PLAYBACK-INFO-1): is the block opened at ``brace`` a lambda's body -- `[..] {`,
    `[..]( .. ) {`, with any of `mutable` / `constexpr` / `noexcept` / `-> T` between? Identified POSITIVELY: a GNU statement expression
    `({`, an initialiser `a[2]{` or a local class body is not one, so an exit inside those keeps counting."""
    cursor = brace - 1
    while True:
        while cursor >= floor and code[cursor].isspace():
            cursor -= 1
        if cursor < floor:
            return False
        window_start = max(floor, cursor - 120)
        tail = code[window_start:cursor + 1]
        stripped = _LAMBDA_SPECIFIER_TAIL.search(tail)
        if stripped and stripped.start() != len(tail):
            cursor = window_start + stripped.start() - 1
            continue
        # r6 fix iteration 1 (adversary A5): `noexcept( expr )` carries a parenthesised operand, so its `)` is not the parameter list's
        opening = _matching_open_paren(code, cursor) if code[cursor] == ")" else -1
        noexcept_word = re.search(r"\bnoexcept\s*$", code[max(floor, opening - 20):opening]) if opening > floor else None
        if noexcept_word:
            cursor = max(floor, opening - 20) + noexcept_word.start() - 1
            continue
        break
    if cursor < floor:
        return False
    if code[cursor] == "]":
        return _is_lambda_introducer(code, cursor, floor)
    if code[cursor] == ")":
        opening = _matching_open_paren(code, cursor)
        if opening <= floor:
            return False
        before = opening - 1
        while before >= floor and code[before].isspace():
            before -= 1
        if before >= floor and code[before] == "]":
            return _is_lambda_introducer(code, before, floor)
    return False


def _exit_binds_to_a_lambda(blank: str, span_start: int, exit_at: int, braces: tuple[int, ...]) -> bool:
    """r4: a `return` / `break` / `continue` / `goto` binds to the innermost function-like scope, so it leaves only the lambda whose body
    holds it; a `throw` propagates out of an invoked lambda and always counts. Control and bare blocks are transparent; the innermost
    OTHER block decides (a statement expression or an initialiser keeps the exit counted -- `({ return 0; })` returns from the function)."""
    if blank.startswith("throw", exit_at):
        return False
    for brace in reversed(braces[1:]):
        if _brace_is_control(blank, brace, span_start) or _brace_is_plain(blank, brace, span_start):
            continue
        return _brace_is_lambda_body(blank, brace, span_start)
    return False


def _walk_contexts(blank: str, span_start: int, offsets) -> dict[int, tuple[tuple[int, ...], int]]:
    """APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1 r3 (fable B1): ONE forward pass from the function's opening brace. For each wanted offset it
    returns (the open braces enclosing it, the function's own first; the start of the statement it sits in). A statement boundary is a `;`
    outside every parenthesis, or a brace edge -- so a head's own `;` (`for( ; false; )`) never hides the head, as the old
    nearest-`;` search let it. A brace opened inside an argument list (a lambda) restores the argument list's statement start on its close."""
    wanted = sorted(set(offsets))
    result: dict[int, tuple[tuple[int, ...], int]] = {}
    if not wanted:
        return result
    braces: list[tuple[int, int, int]] = []   # (index, parentheses outside it, statement start outside it)
    paren, stmt, position = 0, span_start + 1, 0
    for index in range(span_start, wanted[-1] + 1):
        while position < len(wanted) and wanted[position] == index:
            result[index] = (tuple(brace[0] for brace in braces), stmt)
            position += 1
        char = blank[index]
        if char == "(":
            paren += 1
        elif char == ")":
            paren = max(0, paren - 1)
        elif char == "{":
            braces.append((index, paren, stmt))
            paren, stmt = 0, index + 1
        elif char == "}":
            if braces:
                _, paren, saved = braces.pop()
                stmt = index + 1 if paren == 0 else saved
            else:
                stmt = index + 1
        elif char == ";" and paren == 0:
            stmt = index + 1
    return result


def _classify_context(blank: str, span_start: int, offset: int, snapshot: tuple[tuple[int, ...], int]) -> tuple[int, int, str]:
    """(control constructs that govern ``offset``: enclosing control blocks plus braceless heads, opaque enclosing blocks, the text of its
    own statement that precedes it once the heads are taken off -- empty for a statement that begins at a statement boundary)."""
    braces, stmt = snapshot
    control = sum(1 for brace in braces[1:] if _brace_is_control(blank, brace, span_start))
    opaque = sum(1 for brace in braces[1:] if not _brace_is_control(blank, brace, span_start) and not _brace_is_plain(blank, brace, span_start))
    heads, remainder = _braceless_control_heads(re.sub(r"(?:\+\+|--)\s*$", "", blank[stmt:offset]))
    return control + heads, opaque, remainder


def _unconditional_exits(blank: str, span_start: int, offset: int, snapshots: dict) -> list[int]:
    """Offsets of `return` / `throw` / `break` / `continue` / `goto` before ``offset`` that nothing guards: no braceless head of their own, and
    every block that encloses them but not ``offset`` is a bare block. Control then never reaches ``offset`` (a dead guard by flow)."""
    own = set(snapshots[offset][0])
    found: list[int] = []
    for match in _FLOW_EXIT.finditer(blank, span_start, offset):
        braces, stmt = snapshots[match.start()]
        if _braceless_control_heads(re.sub(r"(?:\+\+|--)\s*$", "", blank[stmt:match.start()]))[0]:
            continue
        if any(brace not in own and (_brace_is_control(blank, brace, span_start) or not _brace_is_plain(blank, brace, span_start))
               for brace in braces[1:]):
            continue
        found.append(match.start())
    return found


_TRAILING_RETURN = re.compile(r"->\s*[\w:<>*&\s]+$")


def _enclosing_callee(blank: str, offset: int, floor: int) -> tuple[str, str] | None:
    """(name, qualification) of the callee whose argument list holds ``offset``; None when it is not inside parentheses (or the walk gives up).
    qualification is "member" (`.name`, `->name`), "scope" (`ns::name`) or "bare"; the callee of a lambda, a call result or a functor is
    ("", "functor"), and a use inside a braced initialiser `Type name{ use }` / `= { use }` is ("{", "initialiser")."""
    depth, index, limit = 0, offset - 1, max(floor, offset - _CALLEE_WALK)
    while index >= limit:
        char = blank[index]
        if char == ")":
            depth += 1
        elif char == "(":
            if depth == 0:
                before_paren = blank[max(floor, index - 80):index].rstrip()
                found = _CALLEE_TEXT.search(before_paren)
                if found:
                    qualifier = before_paren[:found.start(1)].rstrip()
                    kind = "member" if qualifier.endswith((".", "->")) else "scope" if qualifier.endswith("::") else "bare"
                    return found.group(1), kind
                if before_paren[-1:] in ("]", "}", ")"):
                    return "", "functor"        # a lambda, a call result, a functor
                index -= 1                      # a grouping parenthesis `( a || b )`: the argument list that holds it is further out
                continue
            depth -= 1
        elif char == "{" and depth == 0:
            before_brace = blank[max(floor, index - 80):index].rstrip()
            # a block (control or bare) and a lambda body (`)`, `]`, `-> T`) hold statements; anything else (`name{`, `= {`, `, {`, `( {`) is an
            # initialiser, whose members are bound by whatever the aggregate declares (`struct A { uint64_t &v; }; A a{ displayFrame };`)
            if (_brace_is_control(blank, index, floor) or _brace_is_plain(blank, index, floor) or before_brace[-1:] in (")", "]")
                    or _TRAILING_RETURN.search(before_brace)):
                return None
            named = re.search(r"([A-Za-z_]\w*)\s*$", before_brace)
            return (named.group(1) if named else "{"), "initialiser"
        elif depth == 0 and char in ";}":
            return None
        index -= 1
    return None


# r3 (fable B1): conditional-compilation directives. `#if 0` around a pinned statement keeps its text while the compiler never sees it, so the
# directives inside a pinned function are counted (the reviewed count by function, default 0) and none may be open where the function starts.
# r8 (adversary A5 on a2e68825): a directive may open with the digraph `%:` or the trigraph `??=`, and the blanks before it may be a form feed or a
# vertical tab -- `%:if 0` hid the target assignment from the compiler while the scanner counted no directive.
_CONDITIONAL_DIRECTIVE = re.compile(r"^[ \t\f\v]*(?:#|%:|\?\?=)[ \t\f\v]*(if|ifdef|ifndef|elif|else|endif)\b", re.M)
PINNED_CAPTURE_DIRECTIVES = {"MainWindow::beginPlaybackSmokeTelemetry": 3}
# r3 fix iteration 1 (adversary A4): the `return` / `throw` / `break` / `continue` / `goto` tokens before the LAST pinned site of each function
# (measured on the real tree, reviewed; a function not listed has none). Filled from the first real-tree scan below.
# r4: only the FUNCTION's own exits count -- a return / break / continue / goto inside a lambda body binds to the lambda (_exit_binds_to_a_lambda);
# re-measured on the lane head and on its merge with master 58a0353f (identical: master's one new exit is a lambda's `return`).
PINNED_CAPTURE_EXITS: dict[str, int] = {
    "MainWindow::drawFrameReady": 1,
    "MainWindow::finishPlaybackSmokeTelemetry": 2,
    "MainWindow::notePlaybackSmokePresentedFrame": 9,
    "MainWindow::playbackHandling": 1,
    "MainWindow::programmaticPlay": 2,
    "MainWindow::runGuiPlaybackSmoke": 23,
}
# a line splice (backslash-newline, or the trigraph ??/) joins lines before the scanner's tokenizer looks, so it can spell a pinned member
# across a break (`m_playbackSmokeTargetPresent\<nl>edFrames = 0;`) or extend a `//` comment over the next line; MainWindow.cpp has none.
_CAPTURE_LINE_SPLICE = re.compile(r"\\[ \t\f\v]*\r?\n|\?\?/")


# r8 (adversary a2e68825 A3 and A5, the class: another SPELLING of a token the scan reads): `bitand` is `&`, `and` is `&&`, `%:` is `#`, `<%` is
# `{`, `<:` is `[`, a trigraph is a punctuator -- each re-spells an escape or a directive in text the grammar above does not match. Like the key-table
# file (KEY_TABLE_SOURCE, hub ruling HUB-TICK 20261118T1142Z) the class is closed with one fail-closed rule instead of a preprocessor: MainWindow.cpp
# and MainWindow.h, with comments and literals blanked, hold none of these spellings (the real files have none).
_ALTERNATIVE_SPELLING = re.compile(r"<%|%>|<:(?!:)|(?<!:):>|%:|\?\?[=/'()!<>-]|\b(?:and|or|not|xor|bitand|bitor|compl|and_eq|or_eq|xor_eq|not_eq)\b")
# r8 (A2): a type that IS a reference -- `using R = uint64_t &;`, `typedef uint64_t &R;`, `decltype( ( m ) )`, `decltype( auto )`,
# `std::reference_wrapper`, `add_lvalue_reference` -- makes `R alias = m;` a reference with no `&` at the declaration. None may be spelled in the
# scanned sources (the real files have none), so no declaration can hide a reference from the declarator grammar.
_REFERENCE_TYPE_SPELLING = re.compile(
    r"\busing\s+\w+\s*=[^;{}]*&[^;{}]*;|\btypedef\b[^;{}]*&|\busing\s+\w+\s*=\s*decltype\b|\btypedef\s+decltype\b|\bdecltype\s*\(\s*(?:auto|\()"
    r"|\b(?:reference_wrapper|add_lvalue_reference\w*|add_rvalue_reference\w*|forward_as_tuple)\b")
# r8 (A4): a by-value callee is reviewed by NAME AND QUALIFICATION, but a declaration of that name in the scanned source (a local struct's
# `void arg( uint64_t &v )`, a `CaptureHelper::qMax`, a typed functor variable `F qMax;`) is a different callee under the same text. The
# declarations of each reviewed callee name are counted per source -- (MainWindow.cpp, MainWindow.h) -- and a new one is reviewed here.
_NO_DECL_TYPE = r"(?!(?:return|case|else|do|throw|sizeof|new|delete|co_return|typeid|goto|emit|co_yield|co_await)\b)"
# measured on the real tree (r8, RUN\scan_real2.py): `bool01` is the anonymous-namespace helper; `arm` is a member of a local wait helper whose
# parameters are pointers (a call of it passes no pinned input); `hopPresentInterval` is a local `gui_hop_wait::IntervalScope` object; `m_window` is
# three scope-guard members in MainWindow.h. A fourth declaration of any reviewed name changes the count and is reviewed here.
PINNED_CAPTURE_CALLEE_DECLARATIONS: dict[str, tuple[int, int]] = {   # name -> (MainWindow.cpp, MainWindow.h)
    "arm": (1, 0), "bool01": (1, 0), "hopPresentInterval": (1, 0), "m_window": (0, 3),
}


_DECL_BEFORE = re.compile(rf"(?<![.>\w]){_NO_DECL_TYPE}[A-Za-z_][\w:<>]*(?:\s*[*&]+\s*|\s+)(?:\w+\s*::\s*)*$")
_DECL_TYPE_KEYWORD_BEFORE = re.compile(r"\b(?:struct|class|union|enum)\s+$")
_DECL_AFTER = re.compile(r"\s*[(;={,)]")
# r8 fix iteration 2 (adversary pass 8 A2): a declarator may be parenthesised (`void (arg)( uint64_t &v )`) or follow a comma in a declaration list
# (`CaptureHelper unused, qMax;`, `F a, *qMax = {};`).
_DECL_BEFORE_PAREN = re.compile(rf"(?<![.>\w]){_NO_DECL_TYPE}[A-Za-z_][\w:<>]*(?:\s*[*&]+\s*|\s+)(?:\w+\s*::\s*)*\(\s*[*&]*\s*$")
_DECL_AFTER_PAREN = re.compile(r"\s*\)\s*[(;={,)]")
_DECL_BEFORE_COMMA = re.compile(r",\s*[*&]*\s*$")
_DECL_AFTER_COMMA = re.compile(r"\s*[;={]")


def _callee_declaration_counts(blank: str) -> dict[str, int]:
    """Per reviewed by-value callee name, the declarations of it in ``blank``: `<type> [Scope::]name` followed by `(` `;` `=` `{` `,` `)`, or
    `struct|class|union|enum name`. Found literal-first (each name's occurrences, then a short window before and after), because a regex that
    starts at every identifier cost 2.5 s over the 2 MB source, in every one of the ~430 scans the regression file runs."""
    counts: dict[str, int] = {}
    for name in PINNED_CAPTURE_BYVALUE_CALLEES:
        if name in ("if", "while", "for", "switch", "return", "sizeof", "static_cast"):
            continue
        found = 0
        for match in _word_matches(blank, name):
            before = blank[max(0, match.start() - 120):match.start()]
            if (_DECL_TYPE_KEYWORD_BEFORE.search(before) or (_DECL_BEFORE.search(before) and _DECL_AFTER.match(blank, match.end()))
                    or (_DECL_BEFORE_PAREN.search(before) and _DECL_AFTER_PAREN.match(blank, match.end()))
                    or (_DECL_BEFORE_COMMA.search(before) and _DECL_AFTER_COMMA.match(blank, match.end()))):
                found += 1
        if found:
            counts[name] = found
    return counts


# r8 (adversary a2e68825 A6, the class: the governing CONDITION of an exit): an exit whose condition is a constant true (`if( true || !m_x ) return;`,
# `if( 1 ) return;`) makes everything after it unreachable while the exit count and every pinned text stay as reviewed. The text that governs an
# exit -- its braceless heads and the heads of the control blocks around it -- may not carry a constant-true operand of `||` or be one.
# r8 fix iteration 2 (adversary pass 8 A1): ANY nonzero numeric literal is a constant true -- `0x1`, `01`, `1U`, `1.0`, `1'0` -- not only `[1-9]\d*`;
# the zero spellings (`0`, `00`, `0x0`, `0.0`, `0u`) are the false constant and stay clean.
_NUMBER = r"(?:0[xXbB][0-9a-fA-F']+|\d[\d']*(?:\.\d*)?(?:[eE][+-]?\d+)?|\.\d+)[uUlLfFzZ]*"
_ZERO_NUMBER = r"(?:0+[xXbB]?0*(?:\.0*)?|\.0+)[uUlLfFzZ]*(?![\w.'])"
_CONST_TRUE = r"(?:true|(?!" + _ZERO_NUMBER + r")" + _NUMBER + r"|!\s*(?:0|false))"
_CONSTANT_GUARD = re.compile(
    r"(?<![\w.<>=!+*/%&|^-])(?<![\w.<>=!+*/%&|^-]\s)" + _CONST_TRUE + r"(?![\w'])\s*(?:\)\s*)*\|\|"
    r"|\|\|\s*(?:\(\s*)*" + _CONST_TRUE + r"(?![\w'])(?!\s*[<>=!+*/%&|^.-])"
    r"|\bif\s*\(\s*(?:\(\s*)*" + _CONST_TRUE + r"\s*(?:\)\s*)*\)")


def _exit_governing_text(blank: str, span_start: int, exit_at: int, snapshot: tuple[tuple[int, ...], int]) -> str:
    braces, stmt = snapshot
    parts = [re.sub(r"\s+", " ", blank[stmt:exit_at])]
    for brace in braces[1:]:
        if _brace_is_control(blank, brace, span_start):
            head_start = max(blank.rfind(";", span_start, brace), blank.rfind("}", span_start, brace), blank.rfind("{", span_start, brace)) + 1
            parts.append(re.sub(r"\s+", " ", blank[max(head_start, brace - 600):brace]))
    return " ".join(parts)


def _scan_capture_spellings(blank: str, label: str) -> list[str]:
    """r8: the whole-file fail-closed rules (alternative spellings, reference-type spellings) over one comment-stripped, literal-blanked source."""
    problems: list[str] = []
    for found in _ALTERNATIVE_SPELLING.finditer(blank):
        problems.append(f"{label}:{_line_of(blank, found.start())}: pinned-capture: the alternative spelling `{found.group(0)}` (a digraph, a trigraph or an "
                        "alternative operator token re-spells `&` / `&&` / `#` / `{` / `[` where the escape and directive scans do not read it)")
    for found in _REFERENCE_TYPE_SPELLING.finditer(blank):
        problems.append(f"{label}:{_line_of(blank, found.start())}: pinned-capture: a reference TYPE spelling `{_normalise(found.group(0))[:60]}` (an alias or "
                        "a wrapper makes `Alias a = pinned;` a reference with no `&` at the declaration)")
    return problems


def _scan_pinned_capture(blank: str, keep: str, header_text: str, window_header_text: str = "", raw: str = "") -> list[str]:
    """APP-PLAY-SCAN-PINNED-CAPTURE-GUARD-1: the pinned capture's inputs (the three layers above)."""
    problems: list[str] = []
    # r8 fix iteration 2 (adversary pass 8 A6): the two headers are read by the same name-based pins, so a splice there (`pinnedWindowObservedFra\<nl>mes`,
    # `m_playbackSmokeTargetPresent\<nl>edFrames = 0;`) spells a pinned name across a break exactly as it does in MainWindow.cpp; the real files have none.
    for label, spliced in (("platform/qt/MainWindow.cpp", raw), (PINNED_CAPTURE_HEADER, header_text), ("platform/qt/MainWindow.h", window_header_text)):
        for splice in _CAPTURE_LINE_SPLICE.finditer(spliced or ""):
            problems.append(f"{label}:{_line_of(spliced, splice.start())}: pinned-capture: a line splice (backslash-newline "
                            "or ??/) joins lines before the scan reads them: it can spell a pinned name across a break or extend a comment")
    if blank:
        problems.extend(_scan_capture_spellings(blank, "platform/qt/MainWindow.cpp"))
        source_declared = _callee_declaration_counts(blank)
        for name in sorted(set(source_declared) | {n for n, (c, _) in PINNED_CAPTURE_CALLEE_DECLARATIONS.items() if c}):
            if source_declared.get(name, 0) != PINNED_CAPTURE_CALLEE_DECLARATIONS.get(name, (0, 0))[0]:
                problems.append(f"platform/qt/MainWindow.cpp: pinned-capture: the reviewed by-value callee `{name}` is declared {source_declared.get(name, 0)}x, "
                                f"pinned {PINNED_CAPTURE_CALLEE_DECLARATIONS.get(name, (0, 0))[0]} (a local type or functor of that name is another callee)")
        spans = function_spans(blank)
        by_name = {name: (start, end) for start, end, name in spans}
        defined: dict[str, int] = {}
        for _, _, name in spans:
            defined[name] = defined.get(name, 0) + 1
        sites: list[tuple[str, str, object, int]] = []   # (function, "statement" | "write", label, offset): checked in ONE walk per function
        for function, statements in PINNED_CAPTURE_STATEMENTS.items():
            span = by_name.get(function)
            if span is None:
                problems.append(f"pinned-capture: function not found: {function}")
                continue
            if defined[function] != 1:
                problems.append(f"pinned-capture: {function} is defined {defined[function]}x (an overload or a second definition "
                                "redirects the pinned statements)")
            body = _normalise(keep[span[0]:span[1]])
            for statement_index, statement in enumerate(statements):
                occurrences = body.count(statement)
                if occurrences != 1:
                    problems.append(f"pinned-capture: {function}: pinned statement occurs {occurrences}x (must be exactly once): "
                                    f"{statement[:110]}...")
                    continue
                # adversary pass A1 / r3 B1: the text of a pinned statement is not enough -- `if (false) <statement>` keeps it. Its CONTROL
                # CONTEXT is pinned too: the heads and blocks that govern it, the text before it in its own statement, an opaque block
                # (lambda, initialiser) around it, an unconditional exit before it. The fragments that begin mid-statement are walked the same.
                located = re.search(r"\s+".join(re.escape(token) for token in statement.split(" ")), keep[span[0]:span[1]])
                if located:
                    sites.append((function, "statement", (statement_index, statement), span[0] + located.start()))
        keep_normalised = None
        for signature in PINNED_CAPTURE_SIGNATURES:
            keep_normalised = keep_normalised if keep_normalised is not None else _normalise(keep)
            if keep_normalised.count(signature) != 1:
                problems.append(f"platform/qt/MainWindow.cpp: pinned-capture: the signature `{signature[:90]}...` occurs "
                                f"{keep_normalised.count(signature)}x (must be exactly once): its parameter types are pinned")
        write_groups: dict[tuple[str, str, str], list[int]] = {}
        for member, (kinds, pins) in PINNED_CAPTURE_MEMBERS.items():
            found: dict[tuple[str, str], int] = {}
            scope = PINNED_CAPTURE_SCOPES.get(member)
            for match in _word_matches(blank, member):
                function = _enclosing(spans, match.start())
                if scope and (function != scope or re.search(r"(?:\.|->)\s*$", blank[max(0, match.start() - 4):match.start()])):
                    continue   # another variable of that name, or another object's field
                line = _line_of(blank, match.start())
                before = blank[max(0, match.start() - 24):match.start()]
                after = _collapsed_after(blank, match.end(), 160)
                before_wide = _collapsed_before(blank, match.start())
                kind = ""
                for name, before_re, after_re in kinds:
                    if (before_re is None or before_re.search(before_wide)) and (after_re is None or after_re.match(after)):
                        kind = name
                        break
                if kind:
                    pass
                elif _CAPTURE_ESCAPE_BEFORE.search(before_wide) or _escapes(blank, match.start()):
                    problems.append(f"platform/qt/MainWindow.cpp:{line}: pinned-capture: {member} escapes by pointer / reference / swap / "
                                    f"increment in {function}")
                    continue
                elif (_CAPTURE_SELF_WRITE.match(after) or _CAPTURE_FIELD_WRITE.match(after) or _CAPTURE_UNREVIEWED_CALL.match(after)
                      or (_CAPTURE_PAREN_POST_INC.match(after) and _CAPTURE_OPEN_PAREN.search(before_wide)
                          and not _CAPTURE_CONTROL_PAREN.search(before_wide))):
                    problems.append(f"platform/qt/MainWindow.cpp:{line}: pinned-capture: {member} written in {function} other than at a "
                                    f"reviewed site: {_normalise(blank[max(0, match.start() - 20):match.start() + 70])}")
                    continue
                else:
                    kind = "read"
                    shadow = re.search(r"([\w>]+)(?:\s+|\s*[*&]+\s*)$", before_wide)
                    if (scope and shadow and shadow.group(1) not in _NOT_A_TYPE and re.match(r"\s*(?:=(?!=)|\{|;)", after)):
                        problems.append(f"platform/qt/MainWindow.cpp:{line}: pinned-capture: {member} is DECLARED again in {function} (a "
                                        f"shadowing local rebinds the pinned operand): {_normalise(blank[max(0, match.start() - 20):match.start() + 70])}")
                        continue
                    callee = _enclosing_callee(blank, match.start(), by_name[function][0] if function in by_name else 0)
                    if callee is not None and callee[1] not in PINNED_CAPTURE_BYVALUE_CALLEES.get(callee[0], frozenset()):
                        problems.append(f"platform/qt/MainWindow.cpp:{line}: pinned-capture: {member} is passed to "
                                        f"{'a callee that is not a plain name (a lambda, a call result or a functor)' if callee[1] == 'functor' else 'a braced initialiser (an aggregate can hold a reference)' if callee[1] == 'initialiser' else '`' + callee[0] + '` (' + callee[1] + ')'} in "
                                        f"{function}, which is not reviewed as taking it by value (a by-reference parameter writes it): "
                                        f"{_normalise(blank[max(0, match.start() - 30):match.start() + 40])}")
                found[(function, kind)] = found.get((function, kind), 0) + 1
                if kind != "read" and function in by_name:
                    write_groups.setdefault((member, function, kind), []).append(match.start())
                    sites.append((function, "write", (member, kind), match.start()))
            for (function, kind), count in sorted(found.items()):
                expected = pins.get(function, {}).get(kind, pins.get("*", {}).get(kind))
                if expected == _ANY:
                    continue
                if expected is None:
                    problems.append(f"pinned-capture: unreviewed {kind} of {member} in {function} x{count} (a new use of a pinned-capture "
                                    "input is reviewed in app_play_scan.py PINNED_CAPTURE_MEMBERS)")
                elif count != expected:
                    problems.append(f"pinned-capture: {member} {kind} in {function} x{count}, pinned x{expected}")
            for function, kind_counts in pins.items():
                for kind, expected in kind_counts.items():
                    if function != "*" and expected != _ANY and (function, kind) not in found:
                        problems.append(f"pinned-capture: {member} {kind} in {function} x0, pinned x{expected} (a reviewed use vanished)")
        # ---- the control context of every pinned statement and write: ONE forward walk per function (r3 B1) ----
        site_functions = sorted({site[0] for site in sites})
        statement_depths: dict[tuple[str, int], int] = {}
        write_depths: dict[tuple[str, str, str], list[int]] = {}
        for function in site_functions:
            span_start, span_end = by_name[function]
            function_sites = [site for site in sites if site[0] == function]
            offsets = [site[3] for site in function_sites]
            exits = [m.start() for m in _FLOW_EXIT.finditer(blank, span_start, max(offsets))]
            snapshots = _walk_contexts(blank, span_start, offsets + exits)
            # r3 fix iteration 1 (adversary A4): `if( true ) return 0;` is guarded by a head, so the unconditional-exit check below lets it
            # through. The exits before the last pinned site are COUNTED instead -- any added one is reviewed here, whatever its condition.
            # r4: an exit that binds to a lambda body (not a throw) cannot leave this function, so it is not one of its exits.
            function_exits = [exit_at for exit_at in exits if not _exit_binds_to_a_lambda(blank, span_start, exit_at, snapshots[exit_at][0])]
            for exit_at in function_exits:
                if _CONSTANT_GUARD.search(_exit_governing_text(blank, span_start, exit_at, snapshots[exit_at])):
                    problems.append(f"pinned-capture: {function}: the exit at line {_line_of(blank, exit_at)} is governed by a constant-true condition "
                                    "(`if( true || x ) return;`): the code after it never runs while every text, count and depth stays as reviewed")
            if len(function_exits) != PINNED_CAPTURE_EXITS.get(function, 0):
                problems.append(f"pinned-capture: {function} holds {len(function_exits)} return/throw/break/continue/goto before its last pinned site "
                                f"(lines {', '.join(str(_line_of(blank, exit_at)) for exit_at in function_exits[-60:])}), "
                                f"pinned {PINNED_CAPTURE_EXITS.get(function, 0)} (an exit with a constant-true condition makes the pinned code "
                                "unreachable while every text, count and depth stays as reviewed)")
            for _, role, label, offset in function_sites:
                depth, opaque, remainder = _classify_context(blank, span_start, offset, snapshots[offset])
                if role == "statement":
                    statement_index, statement = label
                    statement_depths[(function, statement_index)] = depth
                    what = f"pinned statement `{statement[:80]}...`"
                    needs_start = not statement.startswith(_CAPTURE_FRAGMENT_STARTS)
                else:
                    member, kind = label
                    write_depths.setdefault((member, function, kind), []).append(depth)
                    what = f"{member} {kind}"
                    needs_start = kind != "bind"
                if opaque:
                    problems.append(f"pinned-capture: {function}: {what} sits inside {opaque} opaque block(s) (a lambda or an initialiser: "
                                    "its code may never run where it stands)")
                if needs_start and remainder:
                    problems.append(f"pinned-capture: {function}: {what} is preceded in its own statement by `{remainder[:60]}` "
                                    "(a short-circuit, a ternary, a label: the pinned text may never execute)")
                for exit_at in _unconditional_exits(blank, span_start, offset, snapshots):
                    problems.append(f"pinned-capture: {function}: an unconditional `{blank[exit_at:exit_at + 8].split()[0].rstrip(';')}` at "
                                    f"line {_line_of(blank, exit_at)} precedes {what}: control never reaches it")
        for (function, statement_index), depth in sorted(statement_depths.items()):
            expected_depth = PINNED_CAPTURE_STATEMENT_DEPTHS.get((function, statement_index), 0)
            if depth != expected_depth:
                problems.append(f"pinned-capture: {function}: pinned statement #{statement_index} is governed by {depth} control construct(s), "
                                f"pinned {expected_depth} (a dead guard keeps its text)")
        for (member, function, kind), depth_list in sorted(write_depths.items()):
            expected_depths = PINNED_CAPTURE_WRITE_DEPTHS.get((member, function, kind), (0,) * len(depth_list))
            if tuple(sorted(depth_list)) != tuple(sorted(expected_depths)):
                problems.append(f"pinned-capture: {member} {kind} in {function} is governed by control depth(s) {sorted(depth_list)}, "
                                f"pinned {sorted(expected_depths)} (a dead guard over a write keeps its count)")
        for declared in _CALLEE_LOCAL_DECL.finditer(blank):
            declared_name = declared.group(1) or declared.group(2)
            if "bare" in PINNED_CAPTURE_BYVALUE_CALLEES.get(declared_name, frozenset()):
                problems.append(f"platform/qt/MainWindow.cpp:{_line_of(blank, declared.start())}: pinned-capture: `{declared_name}` is declared as a "
                                "local, so a bare call of it is not the reviewed by-value callee (a lambda can take its argument by reference)")
        # ---- conditional compilation and goto inside the pinned functions (r3 B1) ----
        for function in sorted({site[0] for site in sites} | set(PINNED_CAPTURE_STATEMENTS)):
            if function not in by_name:
                continue
            span_start, span_end = by_name[function]
            inside = len(_CONDITIONAL_DIRECTIVE.findall(blank, span_start, span_end))
            if inside != PINNED_CAPTURE_DIRECTIVES.get(function, 0):
                problems.append(f"pinned-capture: {function} holds {inside} conditional-compilation directive(s), pinned "
                                f"{PINNED_CAPTURE_DIRECTIVES.get(function, 0)} (`#if 0` around a pinned statement keeps its text)")
            open_conditionals = 0
            for directive in _CONDITIONAL_DIRECTIVE.finditer(blank, 0, span_start):
                open_conditionals += {"if": 1, "ifdef": 1, "ifndef": 1, "endif": -1}.get(directive.group(1), 0)
            if open_conditionals != 0:
                problems.append(f"pinned-capture: {function} starts inside {open_conditionals} open conditional-compilation block(s)")
            # r4 sibling: a goto inside a lambda body jumps only inside that lambda (a pinned site inside a lambda is refused as opaque above)
            gotos = [m.start() for m in _word_matches(blank, "goto", span_start, span_end)]
            goto_snapshots = _walk_contexts(blank, span_start, gotos) if gotos else {}
            if any(not _exit_binds_to_a_lambda(blank, span_start, at, goto_snapshots[at][0]) for at in gotos):
                problems.append(f"pinned-capture: {function} contains a goto (it can jump over a pinned statement)")
    if header_text:
        _, header_keep = strip_cpp(header_text)
        header_body = _normalise(header_keep)
        for statement in PINNED_CAPTURE_HEADER_STATEMENTS:
            occurrences = header_body.count(statement)
            if occurrences != 1:
                problems.append(f"{PINNED_CAPTURE_HEADER}: pinned-capture: pinned definition occurs {occurrences}x (must be exactly once): "
                                f"{statement[:110]}...")
        # adversary pass A2: an OVERLOAD of a pinned helper (`pinnedWindowObservedFrames( int, ... )`) leaves the pinned definition intact
        # while the call site selects the overload. Every mention of a pinned helper's name is counted: a new one is reviewed here.
        header_blank = strip_cpp(header_text)[0]
        for name, expected in PINNED_CAPTURE_HEADER_NAME_COUNTS.items():
            found_names = len(re.findall(rf"(?<!\w){name}(?!\w)", header_blank))
            if found_names != expected:
                problems.append(f"{PINNED_CAPTURE_HEADER}: pinned-capture: `{name}` is named {found_names}x, pinned {expected} (an overload "
                                "or a hiding function redirects the pinned call)")
    if window_header_text:
        # adversary pass A6: the declaration's TYPE is pinned, not only its initializer (`bool m_playbackSmokeTargetPresentedFrames = 0;`
        # truncates 480 to 1 while every use stays as reviewed).
        window_blank, window_keep = strip_cpp(window_header_text)
        problems.extend(_scan_capture_spellings(window_blank, "platform/qt/MainWindow.h"))
        header_declared = _callee_declaration_counts(window_blank)
        for name in sorted(set(header_declared) | {n for n, (_, h) in PINNED_CAPTURE_CALLEE_DECLARATIONS.items() if h}):
            if header_declared.get(name, 0) != PINNED_CAPTURE_CALLEE_DECLARATIONS.get(name, (0, 0))[1]:
                problems.append(f"platform/qt/MainWindow.h: pinned-capture: the reviewed by-value callee `{name}` is declared {header_declared.get(name, 0)}x, "
                                f"pinned {PINNED_CAPTURE_CALLEE_DECLARATIONS.get(name, (0, 0))[1]} (a local type or functor of that name is another callee)")
        window_body = _normalise(window_keep)
        for declaration in PINNED_CAPTURE_DECLARATIONS:
            pattern = r"(?:^|(?<=[;{}:]))\s*" + r"\s+".join(re.escape(token) for token in declaration.split(" "))
            declared = len(re.findall(pattern, window_body))
            if declared != 1:
                problems.append(f"platform/qt/MainWindow.h: pinned-capture: declaration `{declaration}` occurs {declared}x (must be exactly once)")
    return problems


# ENFORCE-4 (fable/sol r2 blocker, AUTOPLAY-VERDICT-LATCH-FAIL-CLOSED-1): the autoplay verdict LATCH. It may be ARMED
# failing once (the request, in the MainWindow constructor), FAILED once (the refusal), RESOLVED once (the poll, from
# the engine's PlayStopState) and READ (.exitCode() / .pending()); the retired `m_automationVerdictExitCode` int -- which
# started at 0 and was set only by the poll timer, so a close beat it -- may not come back. Anything else (an
# assignment, an escape, a second resolve, a clear) fails the scan.
PINNED_LATCH_CALLS = {"armPending": 1, "fail": 1, "resolve": 1}
_LATCH_USE = re.compile(r"\bm_automationVerdict\b")
_LATCH_READ = re.compile(r"\s*\.\s*(?:exitCode|pending|armed)\s*\(\s*\)")
_LATCH_CALL = re.compile(r"\s*\.\s*(armPending|fail|resolve)\s*\(")


def _scan_verdict_latch(blank: str) -> list[str]:
    problems: list[str] = []
    if not blank:
        return problems
    spans = function_spans(blank)
    for match in re.finditer(r"\bm_automationVerdictExitCode\b", blank):
        problems.append(f"platform/qt/MainWindow.cpp:{_line_of(blank, match.start())}: the retired int verdict "
                        "m_automationVerdictExitCode (set only by a timer) is back; use the fail-closed AutomationVerdictLatch")
    calls: dict[str, int] = {}
    for match in _LATCH_USE.finditer(blank):
        function = _enclosing(spans, match.start())
        line = _line_of(blank, match.start())
        after = _collapsed_after(blank, match.end(), 60)
        if _escapes(blank, match.start()):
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
    # an automation run opens a RUN-SCOPED settings store before anything reads a setting (and fails closed without one)
    "const bool automationRun = hasPlaybackProfileFlag(argc, argv) || hasGuiPlaybackSmokeFlag(argc, argv) "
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
