// Wiring/census test: pins that GpuDisplayWindow's swap telemetry (1) is wired to BOTH
// real swap paths -- Qt's own automatic swap (QOpenGLWindow::frameSwapped) and the
// explicit manual swapBuffers() in grabPresentedFramebufferIfActive -- (2) reuses the
// existing MLVAPP_PLAYBACK_SMOKE_TELEMETRY gate rather than a new ad hoc flag, and (3) is
// actually reset/read by MainWindow's playback smoke session. GpuDisplayWindow.cpp itself
// needs a full GL/GUI build (not linked into console_tests), so this test reads the
// sources as text -- the emit sites are pinned by call-site markers, not by exercising a
// live GL window.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QTextStream>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

int countOccurrences(const QString & haystack, const QString & needle)
{
    int count = 0;
    int from = 0;
    while (true) {
        const int at = haystack.indexOf(needle, from);
        if (at < 0) break;
        ++count;
        from = at + needle.length();
    }
    return count;
}

} // namespace

TEST(GpuWindowSwapWiring, HeaderDeclaresTheSwapTelemetryApi)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("static void resetSwapTelemetry(quint64 sessionId)")));
    ASSERT_TRUE(header.contains(QStringLiteral("static GpuWindowSwapTelemetrySnapshot swapTelemetrySnapshot(void)")));
    ASSERT_TRUE(header.contains(QStringLiteral("#include \"GpuWindowSwapTelemetry.h\"")));
}

TEST(GpuWindowSwapWiring, AutomaticSwapPathIsConnectedToTheRecorder)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    // Real swap path 1: Qt's own automatic swap after paintGL(), signaled by frameSwapped().
    ASSERT_TRUE(source.contains(
        QStringLiteral("connect(this, &QOpenGLWindow::frameSwapped, this, &GpuDisplayWindow::noteRealSwap)")));
}

TEST(GpuWindowSwapWiring, ManualCaptureSwapPathAlsoCallsTheRecorder)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    // Real swap path 2: the explicit swapBuffers() in swapOutsidePaintEventAndRecord (the one
    // manual swap site; see ForcedCapturePaintReusesTheOneManualSwapSite below), which runs
    // outside Qt's own paint-event cycle so frameSwapped() never fires for it.
    const int swapBuffersCalls = countOccurrences(source, QStringLiteral("glContext->swapBuffers(win)"));
    const int noteRealSwapCalls = countOccurrences(source, QStringLiteral("win->noteRealSwap()"));
    ASSERT_EQ(1, swapBuffersCalls);
    ASSERT_EQ(1, noteRealSwapCalls);
    // PLAYBACK-FRAME-HANDOFF-LAND-1: the hand-off record has its own call, which marks the reading as the swap's return.
    const QString record = QStringLiteral("win->noteRealSwapAt( mlv_stage_timing_now() )");
    ASSERT_EQ(1, countOccurrences(source, record));

    const int swapBuffersAt = source.indexOf(QStringLiteral("glContext->swapBuffers(win)"));
    const int noteRealSwapAt = source.indexOf(QStringLiteral("win->noteRealSwap()"));
    ASSERT_TRUE(swapBuffersAt >= 0 && noteRealSwapAt > swapBuffersAt);
    ASSERT_TRUE(source.indexOf(record) > swapBuffersAt);
}

TEST(GpuWindowSwapWiring, GatingReusesTheExistingSmokeTelemetryEnvVarNotANewFlag)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "qEnvironmentVariableIsSet( \"MLVAPP_PLAYBACK_SMOKE_TELEMETRY\" )")));
    // The recorder must check the gate before doing any per-swap work.
    ASSERT_TRUE(source.contains(QStringLiteral("if ( !swapTelemetryEnabled() ) return;")));
}

TEST(GpuWindowSwapWiring, PlaybackSmokeSessionResetsAndReadsSwapTelemetry)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(
        QStringLiteral("GpuDisplayWindow::resetSwapTelemetry( m_playbackSmokeSessionId )")));
    ASSERT_TRUE(source.contains(
        QStringLiteral("GpuDisplayWindow::swapTelemetrySnapshot()")));
    ASSERT_TRUE(source.contains(QStringLiteral("playback_smoke.gpu_window_swaps")));
}

// Round 2, fix 1 (sol BLOCKER 2): disabled telemetry must be zero-cost and zero-output --
// no frameSwapped connection, no noteRealSwap work, no summary line.

TEST(GpuWindowSwapWiring, AutomaticSwapConnectionIsGatedOnTelemetryEnabledAtConstruction)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    // The env var is cached and cannot change mid-run (see swapTelemetryEnabled()), so the
    // decision not to connect at all when disabled is made once, in the constructor --
    // not re-checked per swap via an early return in the slot alone.
    ASSERT_TRUE(source.contains(QStringLiteral(
        "if ( swapTelemetryEnabled() )\n"
        "    {\n"
        "        connect(this, &QOpenGLWindow::frameSwapped, this, &GpuDisplayWindow::noteRealSwap);\n"
        "    }")));
}

TEST(GpuWindowSwapWiring, NoteRealSwapStillEarlyReturnsOnTheExistingGate)
{
    // Pinned separately from the construction-time gate above: even if a future change
    // made the connection unconditional again, noteRealSwap() must still refuse to do any
    // per-swap work when telemetry is disabled.
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("if ( !swapTelemetryEnabled() ) return;")));
}

TEST(GpuWindowSwapWiring, GpuWindowSwapSummaryLineIsGatedOnTelemetryEnabled)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int gateAt = source.indexOf(QStringLiteral("if ( swapSnapshot.telemetryEnabled )"));
    const int lineAt = source.indexOf(QStringLiteral("playback_smoke.gpu_window_swaps"));
    ASSERT_TRUE(gateAt >= 0);
    ASSERT_TRUE(lineAt > gateAt);
    // ...and the emission must be the ONLY thing gated -- swapTelemetrySnapshot() (which
    // closes the session) still has to run unconditionally, every time, so a disabled-at-
    // begin/enabled-at-end (or vice versa) run cannot leave the session open forever.
    const int snapshotAt = source.indexOf(QStringLiteral("GpuDisplayWindow::swapTelemetrySnapshot()"));
    ASSERT_TRUE(snapshotAt >= 0 && snapshotAt < gateAt);
}

// Round 2, fix 2 (sol BLOCKER 1): swapTelemetrySnapshot() closes the session so swaps
// after the gate (queued or screenshot-capture swaps included) are not recorded under it.

TEST(GpuWindowSwapWiring, SwapTelemetrySnapshotClosesTheSessionBeforeReturning)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    // Two occurrences expected: the file-scope declaration ("... = false;") and the
    // deactivation inside swapTelemetrySnapshot(); counting occurrences (rather than a
    // plain contains()) so a mutation that deletes the deactivation but leaves the
    // declaration intact still fails this test.
    ASSERT_EQ(2, countOccurrences(source, QStringLiteral("g_swapTelemetrySessionActive = false;")));

    const int functionAt = source.indexOf(QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()"));
    ASSERT_TRUE(functionAt >= 0);
    const int deactivateAt = source.indexOf(QStringLiteral("g_swapTelemetrySessionActive = false;"), functionAt);
    ASSERT_TRUE(deactivateAt > functionAt);
}

TEST(GpuWindowSwapWiring, NoteRealSwapRefusesToRecordOnceTheSessionIsClosed)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int enabledGateAt = source.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return;"));
    const int activeGateAt = source.indexOf(QStringLiteral("if ( !g_swapTelemetrySessionActive ) return;"));
    ASSERT_TRUE(enabledGateAt >= 0);
    ASSERT_TRUE(activeGateAt > enabledGateAt);
}

// Round 2, fix 4 (sol+fable hardening): the session id must be set regardless of whether
// a window is active yet, so it survives the window being inactive at begin or recreated
// mid-session.

TEST(GpuWindowSwapWiring, ResetSwapTelemetrySetsSessionIdBeforeAnyWindowLookup)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int functionAt = source.indexOf(QStringLiteral("void GpuDisplayWindow::resetSwapTelemetry(quint64 sessionId)"));
    ASSERT_TRUE(functionAt >= 0);
    const int nextFunctionAt = source.indexOf(QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()"), functionAt);
    ASSERT_TRUE(nextFunctionAt > functionAt);
    const QString body = source.mid(functionAt, nextFunctionAt - functionAt);

    const int sessionIdAt = body.indexOf(QStringLiteral("g_swapTelemetrySessionId = sessionId;"));
    const int windowLookupAt = body.indexOf(QStringLiteral("g_activeWindow.load(std::memory_order_acquire)"));
    ASSERT_TRUE(sessionIdAt >= 0);
    ASSERT_TRUE(windowLookupAt > sessionIdAt);
}

// CUDA-PERF-DISPLAY-IDENTITY-3 (sol BLOCKER on #161): with telemetry off the instrument does no work at all --
// no clock sample and no state change at session begin/end, and the screenshot-path swap never enters the recorder.

namespace
{
QString functionBody(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    const int next = source.indexOf(nextSignature, at);
    if (at < 0 || next <= at) return QString();
    return source.mid(at, next - at);
}
} // namespace

TEST(GpuWindowSwapWiring, TelemetryOffSessionBeginDoesNoWork)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::resetSwapTelemetry(quint64 sessionId)"),
        QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()"));
    ASSERT_FALSE(body.isEmpty());
    const int gateAt = body.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return;"));
    ASSERT_TRUE(gateAt >= 0);
    ASSERT_TRUE(body.indexOf(QStringLiteral("mlv_stage_timing_now")) > gateAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("g_swapTelemetrySessionActive = true;")) > gateAt);
}

TEST(GpuWindowSwapWiring, TelemetryOffSessionEndDoesNoWork)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()"),
        QStringLiteral("void GpuDisplayWindow::noteRealSwap()"));
    ASSERT_FALSE(body.isEmpty());
    const int gateAt = body.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return GpuWindowSwapTelemetrySnapshot();"));
    ASSERT_TRUE(gateAt >= 0);
    ASSERT_TRUE(body.indexOf(QStringLiteral("mlv_stage_timing_now")) > gateAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("g_swapTelemetrySessionActive = false;")) > gateAt);
}

TEST(GpuWindowSwapWiring, TelemetryOffCaptureSwapNeverEntersTheRecorder)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "    if ( swapTelemetryEnabled() )\n"
        "    {\n"
        "        if ( !playback_frame_handoff::requested() ) win->noteRealSwap();\n"
        "        else if ( g_swapTelemetrySessionActive ) win->noteRealSwapAt( mlv_stage_timing_now() );\n"
        "    }\n")));
}

TEST(GpuWindowSwapWiring, GuiTestsLinkTheOpenMpRuntimeTheSwapClockNeeds)
{
    // mlv_stage_timing_now() falls back to omp_get_wtime(); without libgomp gui_tests failed to link
    // (hosted Windows GUI Pilot, #159 and #161).
    const QString pro = readRepoFile(QStringLiteral("tests/gui/gui_tests.pro"));
    ASSERT_TRUE(pro.contains(QStringLiteral("win32: LIBS += -llibgomp-1")));
}

// PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-2 r2 (Dot 6d0e710f B1): the --visual-capture-dir forced
// paint (paintPendingNowIfActive) and the --screenshot grab both paint outside Qt's paint-event
// cycle. They share ONE manual swap site, so every frame they present is swapped once and the
// swap recorder sees it; a second inline swapBuffers() is what reddened the pin above.

TEST(GpuWindowSwapWiring, ForcedCapturePaintReusesTheOneManualSwapSite)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString call = QStringLiteral("swapOutsidePaintEventAndRecord(win, glContext);");

    const QString helper = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::swapOutsidePaintEventAndRecord(GpuDisplayWindow *win, QOpenGLContext *glContext)"),
        QStringLiteral("bool GpuDisplayWindow::grabPresentedFramebufferIfActive("));
    ASSERT_FALSE(helper.isEmpty());
    const int swapAt = helper.indexOf(QStringLiteral("glContext->swapBuffers(win);"));
    const int noteAt = helper.indexOf(QStringLiteral("if ( !playback_frame_handoff::requested() ) win->noteRealSwap();"));
    ASSERT_TRUE(swapAt >= 0);
    ASSERT_TRUE(noteAt > swapAt);

    // The grab: one paint, one swap through the shared site, and no inline swap.
    const QString grab = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::grabPresentedFramebufferIfActive("),
        QStringLiteral("bool GpuDisplayWindow::presentedSerialIfActive("));
    ASSERT_FALSE(grab.isEmpty());
    ASSERT_EQ(1, countOccurrences(grab, call));
    ASSERT_EQ(0, countOccurrences(grab, QStringLiteral("swapBuffers(")));
    ASSERT_TRUE(grab.indexOf(call) > grab.indexOf(QStringLiteral("win->paintGL();")));

    // The forced capture paint: the same site, once, and only when a submitted frame is still
    // unpainted -- a frame already painted is never painted or swapped a second time.
    const QString forced = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::paintPendingNowIfActive(quint64 *presentedSerial)"),
        QStringLiteral("void GpuDisplayWindow::initializeGL()"));
    ASSERT_FALSE(forced.isEmpty());
    ASSERT_EQ(1, countOccurrences(forced, call));
    ASSERT_EQ(0, countOccurrences(forced, QStringLiteral("swapBuffers(")));
    ASSERT_EQ(1, countOccurrences(forced, QStringLiteral("win->paintGL();")));
    const int guardAt = forced.indexOf(QStringLiteral("if ( pending && glContext"));
    ASSERT_TRUE(guardAt >= 0);
    ASSERT_TRUE(forced.indexOf(QStringLiteral("win->paintGL();")) > guardAt);
    ASSERT_TRUE(forced.indexOf(call) > forced.indexOf(QStringLiteral("win->paintGL();")));
}

// Fate telemetry (CUDA-PLAYBACK-PRESENT-CADENCE-1): superseded-before-paint wiring. See
// docs/cuda-playback-present-cadence.md for why this, not GUI-thread work on a named
// component or swap-chain recreation, accounts for the gap between frames produced and
// frames shown.

TEST(GpuWindowSwapWiring, HeaderDeclaresTheFateTelemetryMethod)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void noteSupersededBeforePaint(quint64 supersedingSerial);")));
}

TEST(GpuWindowSwapWiring, BothPresentRoutesCallTheFateTelemetryBeforeMutatingPendingState)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));

    // QImage route: called at the top of setPresentedImage(), before m_pendingImage etc.
    // are touched.
    const int setImageAt = source.indexOf(QStringLiteral("void GpuDisplayWindow::setPresentedImage("));
    const int setImageNoteAt = source.indexOf(
        QStringLiteral("if ( swapTelemetryEnabled() ) noteSupersededBeforePaint(presentationSerial);"),
        setImageAt);
    const int setImagePendingWriteAt = source.indexOf(
        QStringLiteral("m_pendingImage = "), setImageAt);
    ASSERT_TRUE(setImageAt >= 0);
    ASSERT_TRUE(setImageNoteAt > setImageAt);
    ASSERT_TRUE(setImagePendingWriteAt > setImageNoteAt);

    // GPU-recon-texture route: called right before the post-success pending-state mutation
    // block (every earlier `fail()` return leaves pending state untouched, so this call must
    // sit AFTER those, not at the function's own top).
    const int setTexAt = source.indexOf(
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("));
    const int setTexNoteAt = source.indexOf(
        QStringLiteral("if ( swapTelemetryEnabled() ) noteSupersededBeforePaint(presentationSerial);"),
        setTexAt);
    const int setTexPendingWriteAt = source.indexOf(
        QStringLiteral("m_pendingImage = QImage();"), setTexAt);
    ASSERT_TRUE(setTexAt >= 0);
    ASSERT_TRUE(setTexNoteAt > setTexAt);
    ASSERT_TRUE(setTexPendingWriteAt > setTexNoteAt);
}

namespace
{
// GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: the accept hook's body ends where the next fate hook starts.
QString acceptFateHookBody(const QString & source)
{
    const int at = source.indexOf(
        QStringLiteral("void GpuDisplayWindow::noteSupersededBeforePaint(quint64 supersedingSerial)"));
    const int next = source.indexOf(QStringLiteral("void GpuDisplayWindow::noteRefusedAtSubmit("), at);
    if (at < 0 || next <= at) return QString();
    return source.mid(at, next - at);
}

// Drops // line comments and /* */ block comments OUTSIDE string and character literals, so a
// census counts code, not prose, and a "//" inside a literal (a URL in a log line) can never
// hide the live code after it on the same line (adversary r1 pass 2 A1). A literal keeps its
// quotes and loses its contents (escapes included), so text spelled inside a log string is not
// code either; a newline is kept for every line comment dropped.
QString stripCommentsInFateTest(const QString & source)
{
    QString code;
    code.reserve(source.size());
    enum class State { Code, String, Char, LineComment, BlockComment };
    State state = State::Code;
    const int n = static_cast<int>(source.size());
    for (int i = 0; i < n; ++i) {
        const QChar c = source.at(i);
        const QChar next = i + 1 < n ? source.at(i + 1) : QChar();
        switch (state) {
        case State::Code:
            if (c == QLatin1Char('/') && next == QLatin1Char('/')) { state = State::LineComment; ++i; }
            else if (c == QLatin1Char('/') && next == QLatin1Char('*')) { state = State::BlockComment; ++i; code += QLatin1Char(' '); }
            else {
                if (c == QLatin1Char('"')) state = State::String;
                else if (c == QLatin1Char('\'')) state = State::Char;
                code += c;
            }
            break;
        case State::String:
        case State::Char:
            if (c == QLatin1Char('\\') && i + 1 < n) { ++i; }
            else if ((state == State::String && c == QLatin1Char('"'))
                  || (state == State::Char && c == QLatin1Char('\''))) { code += c; state = State::Code; }
            break;
        case State::LineComment:
            if (c == QLatin1Char('\n')) { code += c; state = State::Code; }
            break;
        case State::BlockComment:
            if (c == QLatin1Char('*') && next == QLatin1Char('/')) { state = State::Code; ++i; }
            break;
        }
    }
    return code;
}

int countMatchesInFateTest(const QString & haystack, const QString & pattern)
{
    QRegularExpressionMatchIterator it = QRegularExpression(pattern).globalMatch(haystack);
    int count = 0;
    while (it.hasNext()) {
        it.next();
        ++count;
    }
    return count;
}

// Every direct write to the fate slot or its fields, in code (comments dropped): plain or
// compound assignment, prefix or postfix increment/decrement.
int fateSlotWriteCount(const QString & source)
{
    const QString code = stripCommentsInFateTest(source);
    return countMatchesInFateTest(code, QStringLiteral(
               "\\bm_presentFateSlot\\b(\\s*\\.\\s*\\w+)?\\s*(=(?!=)|[-+*/%|&^]=|<<=|>>=|\\+\\+|--)"))
         + countMatchesInFateTest(code, QStringLiteral("(\\+\\+|--)\\s*(\\w+\\s*->\\s*)?m_presentFateSlot\\b"));
}
} // namespace

TEST(GpuWindowPresentFateWiring, SlotWriteCensusSeesWritesBehindLiteralsAndCompoundOperators)
{
    // The census must not be blinded: a "//" inside a string literal is not a comment
    // (adversary r1 pass 2 A1), and compound operators are writes (pass 1 A1).
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_EQ(0, fateSlotWriteCount(source));
    const QString anchor = QStringLiteral("m_tailClock.start();");
    ASSERT_EQ(1, countOccurrences(source, anchor));
    const auto injected = [&](const QString & line) {
        QString mutated = source;
        mutated.replace(anchor, anchor + QStringLiteral("\n    ") + line);
        return fateSlotWriteCount(mutated);
    };
    ASSERT_EQ(1, injected(QStringLiteral("qInfo() << \"https://example.invalid\"; m_presentFateSlot.open = true;")));
    ASSERT_EQ(1, injected(QStringLiteral("qInfo() << \"a /* b\"; m_presentFateSlot.serial = 3; // */")));
    ASSERT_EQ(1, injected(QStringLiteral("const char q = '\"'; m_presentFateSlot.open |= true;")));
    ASSERT_EQ(1, injected(QStringLiteral("++m_presentFateSlot.serial;")));
    ASSERT_EQ(1, injected(QStringLiteral("m_presentFateSlot = GpuWindowPresentFateSlot();")));
    // ...while a write that only appears inside a comment or a literal is not one.
    ASSERT_EQ(0, injected(QStringLiteral("// m_presentFateSlot.open = true;")));
    ASSERT_EQ(0, injected(QStringLiteral("/* m_presentFateSlot.open = true; */")));
    ASSERT_EQ(0, injected(QStringLiteral("qInfo() << \"m_presentFateSlot.open = true\";")));
}

// PLAYBACK-FRAME-HANDOFF-LAND-1 r20 (sol on f16607dc): with MLVAPP_PLAYBACK_FRAME_HANDOFFS off the swap telemetry is the one
// of master. Each of the app's own swaps goes through noteRealSwap(), after noteSwapCall() where there is one, and that
// function reads the clock only once the session is known to be open. The saved time of the return is for the record alone.
// The whole code around each call is pinned, so a call that moves, a second one and a clock read of its own all fail.
TEST(GpuWindowSwapWiring, WithoutTheHandOffRecordEverySwapIsSampledWhereMasterSamplesIt)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const auto code = [](const QString & text) { return stripCommentsInFateTest(text).simplified(); };

    const QString texture = QStringLiteral(
        "glContext->swapBuffers(this); m_lastPresentTailTiming.swap_return_stage_time = mlv_stage_timing_now(); "
        "const double swapCallMs = elapsedMs() - swapCallStartMs; const qint64 tailSwapReturnNs = m_tailClock.nsecsElapsed(); "
        "m_tailWindow.open(tailSwapReturnNs, swapCallStartMs - postPaintStartMs, swapCallMs); "
        "m_lastPresentTailTiming.painted = true; m_lastPresentTailTiming.post_paint_ms = m_tailWindow.prevPaintMs; "
        "m_lastPresentTailTiming.post_swap_ms = swapCallMs; "
        "if ( swapTelemetryEnabled() ) { noteSwapCall(swapCallMs); "
        "if ( playback_frame_handoff::requested() ) noteRealSwapAt(m_lastPresentTailTiming.swap_return_stage_time); "
        "else noteRealSwap(); } paintedSynchronously = true; }");
    const QString amaze = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::setPresentedAmazePostWbTexture("),
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("));
    const QString recon = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("),
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16Texture("));
    ASSERT_EQ(1, countOccurrences(code(amaze), texture));
    ASSERT_EQ(1, countOccurrences(code(recon), texture));

    const QString capture = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::swapOutsidePaintEventAndRecord("),
        QStringLiteral("bool GpuDisplayWindow::grabPresentedFramebufferIfActive("));
    ASSERT_EQ(std::string(
                  "void GpuDisplayWindow::swapOutsidePaintEventAndRecord(GpuDisplayWindow *win, QOpenGLContext *glContext) { "
                  "glContext->swapBuffers(win); if ( swapTelemetryEnabled() ) { "
                  "if ( !playback_frame_handoff::requested() ) win->noteRealSwap(); "
                  "else if ( g_swapTelemetrySessionActive ) win->noteRealSwapAt( mlv_stage_timing_now() ); } "
                  "if ( swapTelemetryEnabled() ) win->m_tailWindow.grabSwap(); }"),
              code(capture).toStdString());

    // The recorder: both gates, then the clock. The function that takes a time reads none.
    const QString sampled = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::noteRealSwap()"),
        QStringLiteral("void GpuDisplayWindow::noteRealSwapAt("));
    ASSERT_EQ(std::string(
                  "void GpuDisplayWindow::noteRealSwap() { if ( !swapTelemetryEnabled() ) return; "
                  "if ( !g_swapTelemetrySessionActive ) return; noteRealSwapAt( mlv_stage_timing_now(), false ); }"),
              code(sampled).toStdString());
    const QString recorded = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::noteRealSwapAt("),
        QStringLiteral("void GpuDisplayWindow::noteSwapCall("));
    ASSERT_FALSE(recorded.isEmpty());
    ASSERT_EQ(0, countOccurrences(code(recorded), QStringLiteral("mlv_stage_timing_now")));

    // No other call of either: each has its definition and the three above, and noteRealSwapAt() also the call in noteRealSwap().
    ASSERT_EQ(5, countMatchesInFateTest(code(source), QStringLiteral("\\bnoteRealSwapAt\\s*\\(")));
    ASSERT_EQ(4, countMatchesInFateTest(code(source), QStringLiteral("\\bnoteRealSwap\\s*\\(")));
}

// Rewritten by GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1 (the old shape pinned the defect itself,
// "if ( !m_pendingPresentationSerialValid || m_texturePresentationActive ) return;"). New
// shape: the telemetry-enabled gate is still first, so telemetry off does no work; the
// SESSION gate now selects whether anything is counted (counters or nullptr) instead of
// returning early, so the fate slot moves outside a session too: a frame accepted and painted
// or cleared between sessions is closed and can never be counted as superseded in the next one
// (a frame still open at the next session begin is carried in, and its fate counts there); and
// the decision reads only the fate slot, never m_texturePresentationActive or the pending serial.
TEST(GpuWindowSwapWiring, FateTelemetryGatesOnBothTelemetryEnabledAndSessionActive)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = acceptFateHookBody(source);
    ASSERT_FALSE(body.isEmpty());

    const int enabledGateAt = body.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return;"));
    const int sessionSelectAt = body.indexOf(
        QStringLiteral("g_swapTelemetrySessionActive ? &m_swapTelemetryCounters : nullptr;"));
    const int acceptAt = body.indexOf(QStringLiteral(
        "GpuWindowSwapTelemetryPolicy::noteSubmitAccepted( m_presentFateSlot, counters, supersedingSerial );"));
    ASSERT_TRUE(enabledGateAt >= 0);
    ASSERT_TRUE(sessionSelectAt > enabledGateAt);
    ASSERT_TRUE(acceptAt > sessionSelectAt);
    // Counting only through the session-selected pointer: the counters are named once, in the selector.
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("m_swapTelemetryCounters")));
    // The logged superseded line is session-gated as well as per-event-gated.
    const int logGateAt = body.indexOf(QStringLiteral(
        "if ( counters && closed == GpuWindowPresentFate::SupersededBeforePaint && swapTelemetryPerEventLogEnabled() )"));
    ASSERT_TRUE(logGateAt > acceptAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("fate=superseded_before_paint")) > logGateAt);
}

TEST(GpuWindowPresentFateWiring, AcceptHookNoLongerReadsTheTexturePresentationFlagOrThePendingSerial)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = acceptFateHookBody(source);
    ASSERT_FALSE(body.isEmpty());
    ASSERT_FALSE(body.contains(QStringLiteral("m_texturePresentationActive")));
    ASSERT_FALSE(body.contains(QStringLiteral("m_pendingPresentationSerial")));
}

TEST(GpuWindowPresentFateWiring, EveryFateHookChecksTelemetryEnabledFirstAndCountsOnlyInASession)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString refused = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::noteRefusedAtSubmit(quint64 serial)"),
        QStringLiteral("void GpuDisplayWindow::notePaintFate(bool drew)"));
    const QString paint = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::notePaintFate(bool drew)"),
        QStringLiteral("void GpuDisplayWindow::noteClearFate()"));
    const QString clear = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::noteClearFate()"),
        QStringLiteral("bool GpuDisplayWindow::installInPreview("));
    ASSERT_FALSE(refused.isEmpty());
    ASSERT_FALSE(paint.isEmpty());
    ASSERT_FALSE(clear.isEmpty());

    // The refused submit never touches the slot, so it simply returns outside a session.
    const int refusedEnabledAt = refused.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return;"));
    const int refusedSessionAt = refused.indexOf(QStringLiteral("if ( !g_swapTelemetrySessionActive ) return;"));
    const int refusedCountAt = refused.indexOf(QStringLiteral(
        "GpuWindowSwapTelemetryPolicy::noteSubmitRefused( &m_swapTelemetryCounters, serial );"));
    ASSERT_TRUE(refusedEnabledAt >= 0);
    ASSERT_TRUE(refusedSessionAt > refusedEnabledAt);
    ASSERT_TRUE(refusedCountAt > refusedSessionAt);
    ASSERT_FALSE(refused.contains(QStringLiteral("m_presentFateSlot")));
    ASSERT_TRUE(refused.contains(QStringLiteral(
        "\"gpu_window.present_fate session=%1 fate=refused_at_submit serial=%2\"")));
    ASSERT_TRUE(refused.indexOf(QStringLiteral("if ( swapTelemetryPerEventLogEnabled() )")) > refusedCountAt);

    // Paint and clear move the slot in or out of a session; only the counting is session-gated.
    const QString selector = QStringLiteral("g_swapTelemetrySessionActive ? &m_swapTelemetryCounters : nullptr;");
    const int paintEnabledAt = paint.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return;"));
    ASSERT_TRUE(paintEnabledAt >= 0);
    ASSERT_TRUE(paint.indexOf(selector) > paintEnabledAt);
    ASSERT_TRUE(paint.indexOf(QStringLiteral(
        "GpuWindowSwapTelemetryPolicy::notePaint( m_presentFateSlot, counters, drew );")) > paint.indexOf(selector));
    ASSERT_TRUE(paint.contains(QStringLiteral(
        "if ( counters && closed == GpuWindowPresentFate::RefusedAtPaint && swapTelemetryPerEventLogEnabled() )")));
    ASSERT_TRUE(paint.contains(QStringLiteral(
        "\"gpu_window.present_fate session=%1 fate=refused_at_paint serial=%2\"")));

    const int clearEnabledAt = clear.indexOf(QStringLiteral("if ( !swapTelemetryEnabled() ) return;"));
    ASSERT_TRUE(clearEnabledAt >= 0);
    ASSERT_TRUE(clear.indexOf(selector) > clearEnabledAt);
    ASSERT_TRUE(clear.indexOf(QStringLiteral(
        "GpuWindowSwapTelemetryPolicy::noteClear( m_presentFateSlot, counters );")) > clear.indexOf(selector));
    ASSERT_TRUE(clear.contains(QStringLiteral(
        "if ( counters && closed == GpuWindowPresentFate::ClearedBeforePaint && swapTelemetryPerEventLogEnabled() )")));
    ASSERT_TRUE(clear.contains(QStringLiteral(
        "\"gpu_window.present_fate session=%1 fate=cleared_before_paint serial=%2\"")));

    // The slot is only ever moved by the pure policy: no direct write of any form anywhere
    // (plain or compound assignment, increment or decrement; adversary r1 A1: "|=" slipped past
    // a plain-"=" census).
    const QString code = stripCommentsInFateTest(source);
    ASSERT_EQ(0, fateSlotWriteCount(source));
    // ...and every code mention of the slot is one of these eight, each in its own hook, so an
    // alias (a reference or pointer taken elsewhere) or a new writer cannot appear unpinned.
    struct SlotUse { const char *begin; const char *end; const char *use; };
    const SlotUse uses[] = {
        { "void GpuDisplayWindow::noteSupersededBeforePaint(quint64 supersedingSerial)",
          "void GpuDisplayWindow::noteRefusedAtSubmit(", "const quint64 supersededSerial = m_presentFateSlot.serial;" },
        { "void GpuDisplayWindow::noteSupersededBeforePaint(quint64 supersedingSerial)",
          "void GpuDisplayWindow::noteRefusedAtSubmit(",
          "GpuWindowSwapTelemetryPolicy::noteSubmitAccepted( m_presentFateSlot, counters, supersedingSerial );" },
        { "void GpuDisplayWindow::notePaintFate(bool drew)", "void GpuDisplayWindow::noteClearFate()",
          "const quint64 serial = m_presentFateSlot.serial;" },
        { "void GpuDisplayWindow::notePaintFate(bool drew)", "void GpuDisplayWindow::noteClearFate()",
          "GpuWindowSwapTelemetryPolicy::notePaint( m_presentFateSlot, counters, drew );" },
        { "void GpuDisplayWindow::noteClearFate()", "bool GpuDisplayWindow::installInPreview(",
          "const quint64 serial = m_presentFateSlot.serial;" },
        { "void GpuDisplayWindow::noteClearFate()", "bool GpuDisplayWindow::installInPreview(",
          "GpuWindowSwapTelemetryPolicy::noteClear( m_presentFateSlot, counters );" },
        { "void GpuDisplayWindow::resetSwapTelemetry(quint64 sessionId)",
          "GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()",
          "win->m_swapTelemetryCounters.fateCarriedInOpen = win->m_presentFateSlot.open ? 1 : 0;" },
        { "GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()",
          "void GpuDisplayWindow::noteRealSwap()", "gateQpcMs, &win->m_presentFateSlot );" },
    };
    for (const SlotUse & u : uses) {
        const QString hook = functionBody(code, QString::fromLatin1(u.begin), QString::fromLatin1(u.end));
        ASSERT_FALSE(hook.isEmpty());
        ASSERT_EQ(1, countOccurrences(hook, QString::fromLatin1(u.use)));
    }
    ASSERT_EQ(8, countOccurrences(code, QStringLiteral("m_presentFateSlot")));
}

TEST(GpuWindowPresentFateWiring, ReconSubmitFailLambdaRecordsRefusedAtSubmit)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("),
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16Texture("));
    ASSERT_FALSE(body.isEmpty());
    const int lambdaAt = body.indexOf(QStringLiteral("auto fail = [&](const QString &why) -> bool"));
    ASSERT_TRUE(lambdaAt >= 0);
    const int lambdaEndAt = body.indexOf(QStringLiteral("\n    };"), lambdaAt);
    ASSERT_TRUE(lambdaEndAt > lambdaAt);
    const QString lambda = body.mid(lambdaAt, lambdaEndAt - lambdaAt);
    const int noteAt = lambda.indexOf(
        QStringLiteral("if ( swapTelemetryEnabled() ) noteRefusedAtSubmit(presentationSerial);"));
    ASSERT_TRUE(noteAt >= 0);
    ASSERT_TRUE(lambda.indexOf(QStringLiteral("return false;")) > noteAt);
    // The reason string never reaches the fate hook.
    ASSERT_FALSE(lambda.contains(QStringLiteral("noteRefusedAtSubmit(why")));
    // The one call site in the file.
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("noteRefusedAtSubmit(presentationSerial)")));
}

TEST(GpuWindowPresentFateWiring, PaintGlTypesTheOpenFrameInBothTheDrawnAndTheRefusedBranch)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int paintAt = source.indexOf(QStringLiteral("void GpuDisplayWindow::paintGL()"));
    ASSERT_TRUE(paintAt >= 0);
    const QString body = source.mid(paintAt);

    const QString refusedNote = QStringLiteral("if ( swapTelemetryEnabled() ) notePaintFate(false);");
    const QString drawnNote = QStringLiteral("if ( swapTelemetryEnabled() ) notePaintFate(true);");
    ASSERT_EQ(1, countOccurrences(source, refusedNote));
    ASSERT_EQ(1, countOccurrences(source, drawnNote));

    // Refused branch: after its pinned first statement, before drawControlBar and its return.
    const QString pinnedOpen = QStringLiteral(
        "|| reconRefused )\n    {\n        m_texturePresentationActive = false;\n");
    const int branchAt = body.indexOf(pinnedOpen);
    ASSERT_TRUE(branchAt >= 0);
    const int branchReturnAt = body.indexOf(QStringLiteral("return;"), branchAt);
    const QString branch = body.mid(branchAt, branchReturnAt - branchAt);
    const int refusedNoteAt = branch.indexOf(refusedNote);
    ASSERT_TRUE(refusedNoteAt > pinnedOpen.size());
    ASSERT_TRUE(branch.indexOf(QStringLiteral("drawControlBar(fbw, fbh);")) > refusedNoteAt);

    // Drawn path: after the draw and after the composed-paint note.
    const int drawAt = body.indexOf(QStringLiteral("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);"));
    const int composedAt = body.indexOf(QStringLiteral("m_composedPaint.notePaint( "), drawAt);
    ASSERT_TRUE(drawAt > branchReturnAt);
    ASSERT_TRUE(composedAt > drawAt);
    ASSERT_TRUE(body.indexOf(drawnNote) > composedAt);
}

TEST(GpuWindowPresentFateWiring, ClearPresentedTypesTheOpenFrameBeforeThePendingReset)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::clearPresented()"),
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("));
    ASSERT_FALSE(body.isEmpty());
    const int noteAt = body.indexOf(QStringLiteral("if ( swapTelemetryEnabled() ) noteClearFate();"));
    ASSERT_TRUE(noteAt >= 0);
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pendingImage = QImage();")) > noteAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pendingPresentationSerial = 0;")) > noteAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pendingPresentationSerialValid = false;")) > noteAt);
}

TEST(GpuWindowPresentFateWiring, SessionBeginCarriesAnOpenSlotAndTheSnapshotPassesTheSlot)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString reset = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::resetSwapTelemetry(quint64 sessionId)"),
        QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()"));
    ASSERT_FALSE(reset.isEmpty());
    const int resetAt = reset.indexOf(QStringLiteral("win->m_swapTelemetryCounters = GpuWindowSwapTelemetryCounters();"));
    const int carryAt = reset.indexOf(QStringLiteral(
        "win->m_swapTelemetryCounters.fateCarriedInOpen = win->m_presentFateSlot.open ? 1 : 0;"));
    ASSERT_TRUE(resetAt >= 0);
    ASSERT_TRUE(carryAt > resetAt);

    const QString snapshot = functionBody(source,
        QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()"),
        QStringLiteral("void GpuDisplayWindow::noteRealSwap()"));
    ASSERT_FALSE(snapshot.isEmpty());
    ASSERT_TRUE(snapshot.contains(QStringLiteral(
        "win->m_swapTelemetryCounters, g_swapTelemetrySessionBeginQpcMs, gateQpcMs, &win->m_presentFateSlot );")));
}

TEST(GpuWindowPresentFateWiring, HeaderDeclaresTheFateHooksAndTheSlotMember)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void noteRefusedAtSubmit(quint64 serial);")));
    ASSERT_TRUE(header.contains(QStringLiteral("void notePaintFate(bool drew);")));
    ASSERT_TRUE(header.contains(QStringLiteral("void noteClearFate(void);")));
    ASSERT_TRUE(header.contains(QStringLiteral("GpuWindowPresentFateSlot m_presentFateSlot;")));
}

TEST(GpuWindowPresentFateWiring, PlaybackSmokeCarriesThePresentFatesLineWithEveryField)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int gateAt = source.indexOf(QStringLiteral("if ( swapSnapshot.telemetryEnabled )"));
    const int swapsAt = source.indexOf(QStringLiteral("playback_smoke.gpu_window_swaps"));
    const int lineAt = source.indexOf(QStringLiteral("\"playback_smoke.gpu_window_present_fates session=%1 window_active=%2 \""));
    ASSERT_TRUE(gateAt >= 0);
    ASSERT_TRUE(swapsAt > gateAt);
    ASSERT_TRUE(lineAt > swapsAt);
    // Inside the same telemetry-enabled block: the block's closing brace comes after the line.
    const int blockEndAt = source.indexOf(QStringLiteral("\n    }\n"), gateAt);
    ASSERT_TRUE(blockEndAt > lineAt);
    const QString region = source.mid(lineAt, blockEndAt - lineAt);
    ASSERT_TRUE(region.contains(QStringLiteral(
        "\"accepted=%3 carried_in_open=%4 painted=%5 superseded_before_paint=%6 \"\n"
        "                   \"refused_at_submit=%7 refused_at_paint=%8 cleared_before_paint=%9 \"\n"
        "                   \"pending_at_gate=%10 last_refused_at_submit_serial=%11 \"\n"
        "                   \"last_refused_at_paint_serial=%12 balanced=%13\" )")));
    const char *const args[] = {
        ".arg( static_cast<qulonglong>( swapSnapshot.sessionId ) )",
        ".arg( bool01( swapSnapshot.windowActive ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.fateAcceptedCount ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.fateCarriedInOpen ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.paintedCount ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.supersededCount ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.refusedAtSubmitCount ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.refusedAtPaintCount ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.clearedBeforePaintCount ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.pendingAtGate ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.lastRefusedAtSubmitSerial ) )",
        ".arg( static_cast<qulonglong>( swapSnapshot.summary.lastRefusedAtPaintSerial ) )",
        ".arg( bool01( swapSnapshot.summary.fateBalanced ) );",
    };
    int from = 0;
    for (const char *arg : args) {
        const int at = region.indexOf(QString::fromLatin1(arg), from);
        ASSERT_TRUE(at > from);   // every field, in %n order
        from = at;
    }
}

TEST(GpuWindowPresentFateWiring, GpuWindowSwapsFormatStringIsByteIdentical)
{
    // Tools parse this line: the fate fields went on a line of their own.
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral(
        "                   \"playback_smoke.gpu_window_swaps session=%1 window_active=%2 \"\n"
        "                   \"telemetry_enabled=%3 swaps=%4 swap_fps=%5 max_gap_ms=%6 \"\n"
        "                   \"max_gap_before_serial=%7 max_gap_after_serial=%8 frames_presented=%9 \"\n"
        "                   \"swaps_minus_frames_presented=%10 head_gap_ms=%11 tail_gap_ms=%12 \"\n"
        "                   \"first_swap_utc=%13 last_swap_utc=%14 superseded_before_paint=%15 \"\n"
        "                   \"last_superseded_serial=%16 last_superseded_by_serial=%17 \"\n"
        "                   \"new_frame_swaps=%18 new_frame_swap_fps=%19 new_frame_max_gap_ms=%20 \"\n"
        "                   \"new_frame_p95_gap_ms=%21\" )")));
}

TEST(GpuWindowSwapWiring, FateTelemetryLogLineCarriesBothSerials)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("gpu_window.present_fate session=%1 fate=superseded_before_paint")));
    ASSERT_TRUE(source.contains(QStringLiteral("superseded_serial=%2 superseded_by_serial=%3")));
}

TEST(GpuWindowSwapWiring, SupersededCountsAreResetWithTheRestOfTheCountersAtSessionBegin)
{
    // resetSwapTelemetry() resets the whole GpuWindowSwapTelemetryCounters struct in one
    // assignment, so a new field there is reset for free -- pinned so a future refactor that
    // starts resetting individual fields cannot silently drop this one.
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("win->m_swapTelemetryCounters = GpuWindowSwapTelemetryCounters();")));
}

TEST(GpuWindowSwapWiring, PlaybackSmokeSummaryLineIncludesSupersededCounts)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int lineAt = source.indexOf(QStringLiteral("playback_smoke.gpu_window_swaps"));
    ASSERT_TRUE(lineAt >= 0);
    ASSERT_TRUE(source.contains(QStringLiteral("superseded_before_paint=%15")));
    ASSERT_TRUE(source.contains(
        QStringLiteral(".arg( static_cast<qulonglong>( swapSnapshot.summary.supersededCount ) )")));
    ASSERT_TRUE(source.contains(
        QStringLiteral(".arg( static_cast<qulonglong>( swapSnapshot.summary.lastSupersededSerial ) )")));
    ASSERT_TRUE(source.contains(
        QStringLiteral(".arg( static_cast<qulonglong>( swapSnapshot.summary.lastSupersededBySerial ) )")));
}

// Round 2 (CUDA-PLAYBACK-PRESENT-CADENCE-1): counters-only mode. A new opt-out flag
// suppresses only the per-swap/per-superseded-frame qInfo() lines, never the counting
// that feeds the one-shot session summary above.

TEST(GpuWindowSwapWiring, PerEventLogHelperDefaultsEnabledAndIsAnOptOutFlag)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int functionAt = source.indexOf(QStringLiteral("bool swapTelemetryPerEventLogEnabled()"));
    ASSERT_TRUE(functionAt >= 0);
    const QString body = source.mid(functionAt, 300);
    // Opt-out shape: a "disabled" bool read from the env var, negated on return -- unset
    // (windowEnvFlagEnabled("") is false) means disabled=false means the helper returns
    // true, i.e. legacy fully-verbose behavior by default.
    ASSERT_TRUE(body.contains(QStringLiteral(
        "windowEnvFlagEnabled( qgetenv( \"MLVAPP_PLAYBACK_SMOKE_TELEMETRY_DISABLE_FRAME_LOG\" ) );")));
    ASSERT_TRUE(body.contains(QStringLiteral("return !disabled;")));
}

TEST(GpuWindowSwapWiring, NoteRealSwapCountsBeforeAndOutsideThePerEventLogGate)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int functionAt = source.indexOf(QStringLiteral("void GpuDisplayWindow::noteRealSwap()"));
    ASSERT_TRUE(functionAt >= 0);
    const int nextFunctionAt = source.indexOf(
        QStringLiteral("void GpuDisplayWindow::noteSupersededBeforePaint("), functionAt);
    ASSERT_TRUE(nextFunctionAt > functionAt);
    const QString body = source.mid(functionAt, nextFunctionAt - functionAt);

    const int countAt = body.indexOf(QStringLiteral("++m_swapTelemetryCounters.swapCount"));
    const int gateAt = body.indexOf(QStringLiteral("if ( swapTelemetryPerEventLogEnabled() )"));
    const int logAt = body.indexOf(QStringLiteral("gpu_window.swap session=%1"));
    ASSERT_TRUE(countAt >= 0);
    ASSERT_TRUE(gateAt > countAt);
    ASSERT_TRUE(logAt > gateAt);
}

TEST(GpuWindowSwapWiring, NoteSupersededBeforePaintCountsBeforeAndOutsideThePerEventLogGate)
{
    // GPU-WINDOW-FATE-TELEMETRY-FAIL-PATH-1: the count moved into the pure policy call
    // (GpuWindowSwapTelemetryPolicy::noteSubmitAccepted, unit-tested in
    // test_gpu_window_swap_telemetry.cpp); the order it pins -- count, then the per-event gate,
    // then the line -- is unchanged.
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = acceptFateHookBody(source);
    ASSERT_FALSE(body.isEmpty());

    const int countAt = body.indexOf(QStringLiteral("GpuWindowSwapTelemetryPolicy::noteSubmitAccepted("));
    const int gateAt = body.indexOf(QStringLiteral("&& swapTelemetryPerEventLogEnabled() )"));
    const int logAt = body.indexOf(QStringLiteral("gpu_window.present_fate session=%1"));
    ASSERT_TRUE(countAt >= 0);
    ASSERT_TRUE(gateAt > countAt);
    ASSERT_TRUE(logAt > gateAt);
}

// CUDA-PLAYBACK-PRESENT-CADENCE-2 round 1: paint-per-submit (real swap path 3) and the
// new-frame counter it makes meaningful.

TEST(GpuWindowSwapWiring, PaintPerSubmitOptOutHelperDefaultsEnabled)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int functionAt = source.indexOf(QStringLiteral("bool paintPerSubmitEnabled()"));
    ASSERT_TRUE(functionAt >= 0);
    const QString body = source.mid(functionAt, 400);
    // Opt-out shape (mirrors swapTelemetryEnabled()'s own "!= '0'" pattern): unset, or set
    // to anything but a literal "0", leaves the new path active.
    ASSERT_TRUE(body.contains(QStringLiteral(
        "!qEnvironmentVariableIsSet( \"MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT\" )")));
    ASSERT_TRUE(body.contains(QStringLiteral(
        "qEnvironmentVariable( \"MLVAPP_GPU_WINDOW_PAINT_PER_SUBMIT\" ) != QStringLiteral(\"0\")")));
}

TEST(GpuWindowSwapWiring, ReconAmazeSubmitPaintsSynchronouslyBehindTheExposedValidGuard)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int functionAt = source.indexOf(
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("));
    ASSERT_TRUE(functionAt >= 0);
    const int nextFunctionAt = source.indexOf(
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16Texture("), functionAt);
    ASSERT_TRUE(nextFunctionAt > functionAt);
    const QString body = source.mid(functionAt, nextFunctionAt - functionAt);

    // Same guard as the grab idiom (isExposed()/isValid()), gated additionally on the
    // opt-out, and never during a non-exposed/mid-transition window (#171's own invariant --
    // Qt reports a window as not exposed during a fullscreen enter/exit).
    const int guardAt = body.indexOf(
        QStringLiteral("if ( paintPerSubmitEnabled() && isExposed() && isValid() )"));
    ASSERT_TRUE(guardAt >= 0);
    const int paintAt = body.indexOf(QStringLiteral("paintGL();"), guardAt);
    const int swapAt = body.indexOf(QStringLiteral("glContext->swapBuffers(this);"), guardAt);
    // PLAYBACK-FRAME-HANDOFF-LAND-1 r13 (A6): recorded with the time read when this swap returned
    const int noteAt = body.indexOf(QStringLiteral("noteRealSwapAt(m_lastPresentTailTiming.swap_return_stage_time);"), guardAt);
    ASSERT_TRUE(paintAt > guardAt);
    ASSERT_TRUE(swapAt > paintAt);
    ASSERT_TRUE(noteAt > swapAt);

    // The trailing update() must be conditional on NOT having already painted -- otherwise
    // Qt would paint (and vsync-block-swap) the same already-shown serial a second time.
    const int flagSetAt = body.indexOf(QStringLiteral("paintedSynchronously = true;"), guardAt);
    const int conditionalUpdateAt = body.indexOf(
        QStringLiteral("if ( !paintedSynchronously ) update();"), flagSetAt);
    ASSERT_TRUE(flagSetAt > guardAt);
    ASSERT_TRUE(conditionalUpdateAt > flagSetAt);
    // An unconditional update() call must not remain in this function alongside the
    // conditional one (a leftover would repaint every submit regardless of paintedSynchronously).
    ASSERT_EQ(0, countOccurrences(body.left(conditionalUpdateAt), QStringLiteral("\n    update();\n")));
}

TEST(GpuWindowSwapWiring, NewFrameSwapCountingUsesThisSwapsOwnRecordNotWindowState)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int functionAt = source.indexOf(QStringLiteral("void GpuDisplayWindow::noteRealSwap()"));
    ASSERT_TRUE(functionAt >= 0);
    const int nextFunctionAt = source.indexOf(
        QStringLiteral("void GpuDisplayWindow::noteSupersededBeforePaint("), functionAt);
    ASSERT_TRUE(nextFunctionAt > functionAt);
    const QString body = source.mid(functionAt, nextFunctionAt - functionAt);

    // Reads record.presentedSerialValid/record.presentedSerial (this exact swap's own
    // just-written ring entry), never m_presentedSerial/m_presentedSerialValid directly --
    // see GpuWindowSwapTelemetryPolicy::isNewFrameSwap's own wiring comment.
    const int policyCallAt = body.indexOf(QStringLiteral("GpuWindowSwapTelemetryPolicy::isNewFrameSwap("));
    ASSERT_TRUE(policyCallAt >= 0);
    const QString callRegion = body.mid(policyCallAt, 220);
    ASSERT_TRUE(callRegion.contains(QStringLiteral("record.presentedSerialValid")));
    ASSERT_TRUE(callRegion.contains(QStringLiteral("record.presentedSerial")));
    ASSERT_TRUE(callRegion.contains(
        QStringLiteral("m_swapTelemetryCounters.lastCountedNewFramePresentedSerial")));

    const int recordWriteAt = body.indexOf(
        QStringLiteral("m_swapTelemetryRing[ static_cast<std::size_t>"));
    ASSERT_TRUE(recordWriteAt >= 0 && recordWriteAt < policyCallAt);
}

TEST(GpuWindowSwapWiring, GpuWindowSwapSummaryLineCarriesNewFrameFields)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int lineAt = source.indexOf(QStringLiteral("playback_smoke.gpu_window_swaps"));
    ASSERT_TRUE(lineAt >= 0);
    const QString region = source.mid(lineAt, 2700);
    ASSERT_TRUE(region.contains(QStringLiteral("new_frame_swaps=%18")));
    ASSERT_TRUE(region.contains(QStringLiteral("swapSnapshot.summary.newFrameSwapCount")));
}


// PIN-CUDA-PRESENT-INVARIANTS-1: direct pins for two invariants of the paint-per-submit
// present path (PR #185) that no earlier test asserted -- (1) the presented serial is
// promoted in paintGL() and nowhere else, only after a real draw; (2) the fail-closed LUT
// gates on the GPU-recon (post-WB-undo, linear) texture route. Source-text pins, same
// technique as the tests above (GpuDisplayWindow.cpp is not linked into console_tests).

namespace
{
int countMatches(const QString & haystack, const QString & pattern)
{
    QRegularExpressionMatchIterator it = QRegularExpression(pattern).globalMatch(haystack);
    int count = 0;
    while (it.hasNext()) {
        it.next();
        ++count;
    }
    return count;
}

QString reconSubmitBody(const QString & source)
{
    return functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("),
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16Texture("));
}

// paintGL() is the last function in GpuDisplayWindow.cpp, so its body runs to end of file.
QString paintGlBody(const QString & source)
{
    const int at = source.indexOf(QStringLiteral("void GpuDisplayWindow::paintGL()"));
    return at < 0 ? QString() : source.mid(at);
}
} // namespace

TEST(GpuWindowPresentInvariants, PresentedSerialIsPromotedInPaintGlAndNowhereElse)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));

    // Exactly one promotion of each field, ever. A second one (for example in a submit
    // path) would mark a frame as presented that no paint has drawn.
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("m_presentedSerial = m_pendingPresentationSerial;")));
    ASSERT_EQ(1, countOccurrences(source,
        QStringLiteral("m_presentedSerialValid = m_pendingPresentationSerialValid;")));

    // Every assignment to the presented fields in the file: m_presentedSerial is written
    // by the promotion and by clearPresented()'s reset; m_presentedSerialValid by those
    // two and by paintGL()'s refused-paint branch. Anything more is a new writer.
    ASSERT_EQ(2, countMatches(source, QStringLiteral("\\bm_presentedSerial\\s*=[^=]")));
    ASSERT_EQ(3, countMatches(source, QStringLiteral("\\bm_presentedSerialValid\\s*=[^=]")));

    const QString body = paintGlBody(source);
    ASSERT_FALSE(body.isEmpty());
    ASSERT_EQ(1, countOccurrences(body, QStringLiteral("m_presentedSerial = m_pendingPresentationSerial;")));
    ASSERT_EQ(1, countOccurrences(body,
        QStringLiteral("m_presentedSerialValid = m_pendingPresentationSerialValid;")));
}

TEST(GpuWindowPresentInvariants, PaintGlPromotesOnlyAfterTheDrawAndNeverOnARefusedPaint)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = paintGlBody(source);
    ASSERT_FALSE(body.isEmpty());

    const int refusalGateAt = body.indexOf(QStringLiteral("|| reconRefused )"));
    ASSERT_TRUE(refusalGateAt >= 0);
    const int refusalReturnAt = body.indexOf(QStringLiteral("return;"), refusalGateAt);
    const int drawAt = body.indexOf(QStringLiteral("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);"));
    const int activeAt = body.indexOf(QStringLiteral("m_texturePresentationActive = true;"), drawAt);
    const int promoteAt = body.indexOf(QStringLiteral("m_presentedSerial = m_pendingPresentationSerial;"));
    const int promoteValidAt = body.indexOf(
        QStringLiteral("m_presentedSerialValid = m_pendingPresentationSerialValid;"));
    ASSERT_TRUE(refusalReturnAt > refusalGateAt);
    ASSERT_TRUE(drawAt > refusalReturnAt);
    ASSERT_TRUE(activeAt > drawAt);
    ASSERT_TRUE(promoteAt > activeAt);
    ASSERT_TRUE(promoteValidAt > promoteAt);

    // The refused/empty paint branch presents nothing: it must invalidate the presented
    // serial (the new-frame counter rejects presentedSerialValid=false swaps) and must not
    // promote the pending serial.
    const QString refusedBranch = body.mid(refusalGateAt, refusalReturnAt - refusalGateAt);
    ASSERT_TRUE(refusedBranch.contains(QStringLiteral("m_texturePresentationActive = false;")));
    ASSERT_TRUE(refusedBranch.contains(QStringLiteral("m_presentedSerialValid = false;")));
    ASSERT_FALSE(refusedBranch.contains(QStringLiteral("m_presentedSerial = ")));
}

TEST(GpuWindowPresentInvariants, SubmitRoutesOnlyStagePendingSerialsAndNeverPromoteThem)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    // A write to either presented field (comments may name them; only assignments count).
    const QString presentedWrite = QStringLiteral("\\bm_presentedSerial(Valid)?\\s*=[^=]");

    const QString reconBody = reconSubmitBody(source);
    ASSERT_FALSE(reconBody.isEmpty());
    ASSERT_TRUE(reconBody.contains(QStringLiteral("m_pendingPresentationSerial = presentationSerial;")));
    ASSERT_TRUE(reconBody.contains(
        QStringLiteral("m_pendingPresentationSerialValid = presentationSerial != 0;")));
    ASSERT_EQ(0, countMatches(reconBody, presentedWrite));

    const QString imageBody = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::setPresentedImage("),
        QStringLiteral("void GpuDisplayWindow::clearPresented()"));
    ASSERT_FALSE(imageBody.isEmpty());
    ASSERT_TRUE(imageBody.contains(QStringLiteral("m_pendingPresentationSerial = presentationSerial;")));
    ASSERT_TRUE(imageBody.contains(
        QStringLiteral("m_pendingPresentationSerialValid = presentationSerial != 0;")));
    ASSERT_EQ(0, countMatches(imageBody, presentedWrite));

    const QString uploadBody = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::updateTextureIfNeeded()"),
        QStringLiteral("void GpuDisplayWindow::paintGL()"));
    ASSERT_FALSE(uploadBody.isEmpty());
    ASSERT_EQ(0, countMatches(uploadBody, presentedWrite));
}

// Fail-closed LUT gates (GPU-TEXNR-S1-DARK-GREEN-1): the recon texture is linear post-WB-undo
// camera RGB, so it must never be drawn without the display LUTs. Three refusals guard it;
// the first two run at submit time, the third re-checks at paint time.

TEST(GpuWindowPresentInvariants, LutGate1SubmitRefusesWhenPreviewProcessingOptionsAreNotUsable)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = reconSubmitBody(source);
    ASSERT_FALSE(body.isEmpty());

    const int usableAt = body.indexOf(QStringLiteral("const bool previewProcessingOptionsUsable ="));
    ASSERT_TRUE(usableAt >= 0);
    const QString definition = body.mid(usableAt, 700);
    ASSERT_TRUE(definition.contains(QStringLiteral("previewProcessing.enabled")));
    ASSERT_TRUE(definition.contains(QStringLiteral("previewProcessing.levelsLut.size()")));
    ASSERT_TRUE(definition.contains(QStringLiteral("previewProcessing.matrixLutR.size()")));
    ASSERT_TRUE(definition.contains(QStringLiteral("previewProcessing.matrixLutG.size()")));
    ASSERT_TRUE(definition.contains(QStringLiteral("previewProcessing.matrixLutB.size()")));
    ASSERT_TRUE(definition.contains(QStringLiteral("previewProcessing.gammaLut.size()")));
    // All five LUTs must be held to the full 65536-entry uint16 size.
    ASSERT_EQ(5, countOccurrences(definition,
        QStringLiteral(">= static_cast<int>(65536u * sizeof(uint16_t))")));

    const int gateAt = body.indexOf(QStringLiteral("if ( !previewProcessingOptionsUsable )"));
    ASSERT_TRUE(gateAt > usableAt);
    const QString refusal = body.mid(gateAt, 400);
    ASSERT_TRUE(refusal.contains(QStringLiteral("return fail(")));
    ASSERT_TRUE(refusal.contains(QStringLiteral("trace=gpu_window_recon_missing_processing_options")));

    // "Before any GL work": ahead of context acquisition, the LUT upload and every write to
    // pending state.
    ASSERT_TRUE(body.indexOf(QStringLiteral("QOpenGLContext *glContext = context();")) > gateAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("gpuPreviewProcessingUpdateLutTextureSet(")) > gateAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pendingPresentationSerial = presentationSerial;")) > gateAt);
}

TEST(GpuWindowPresentInvariants, LutGate2SubmitRefusesWhenTheLutTextureUploadIsNotReady)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = reconSubmitBody(source);
    ASSERT_FALSE(body.isEmpty());

    // PLAYBACK-GL-PRESENT-SETUP-STALL-1: the upload now also reports whether the set was rebuilt
    // (and which group moved) into the present's setup split; same call, same order.
    const int uploadAt = body.indexOf(
        QStringLiteral("gpuPreviewProcessingUpdateLutTextureSet(m_lutSet, previewProcessing, &setupTiming);"));
    ASSERT_TRUE(uploadAt >= 0);
    const int gateAt = body.indexOf(
        QStringLiteral("if ( !gpuPreviewProcessingLutTextureSetReady(m_lutSet, previewProcessing) )"), uploadAt);
    ASSERT_TRUE(gateAt > uploadAt);
    const QString refusal = body.mid(gateAt, 400);
    ASSERT_TRUE(refusal.contains(QStringLiteral("return fail(")));
    ASSERT_TRUE(refusal.contains(QStringLiteral("trace=gpu_window_recon_lut_upload_failed")));

    // The refusal must land before the fate call and every pending-state write, so a
    // refused submit leaves the pending slot (and its serial) untouched.
    ASSERT_TRUE(body.indexOf(
        QStringLiteral("if ( swapTelemetryEnabled() ) noteSupersededBeforePaint(presentationSerial);")) > gateAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("m_pendingPresentationSerial = presentationSerial;")) > gateAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("paintGL();")) > gateAt);
}

TEST(GpuWindowPresentInvariants, LutGate3PaintGlRefusesAReconTextureWhoseLutsAreNotReady)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = paintGlBody(source);
    ASSERT_FALSE(body.isEmpty());

    const int readyAt = body.indexOf(QStringLiteral("const bool reconLutsReady = presentingReconTexture"));
    ASSERT_TRUE(readyAt >= 0);
    ASSERT_TRUE(body.mid(readyAt, 250).contains(QStringLiteral(
        "gpuPreviewProcessingLutTextureSetReady(m_lutSet, m_reconPresentationOptions.previewProcessing)")));

    const int refusedAt = body.indexOf(QStringLiteral("const bool reconRefused ="));
    ASSERT_TRUE(refusedAt > readyAt);
    ASSERT_TRUE(body.mid(refusedAt, 250).contains(QStringLiteral(
        "gpuPreviewProcessingReconTexturePresentationRefused(\n"
        "        presentingReconTexture, m_lutSet, m_reconPresentationOptions.previewProcessing)")));

    // The refusal is part of the early-return condition that precedes the draw, and the
    // recon route draws through the preview-processing program, never the passthrough one.
    const int gateAt = body.indexOf(
        QStringLiteral("if ( !m_texture || !activeProgram || width() <= 0 || height() <= 0 || reconRefused )"));
    ASSERT_TRUE(gateAt > refusedAt);
    ASSERT_TRUE(body.indexOf(QStringLiteral("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);")) > gateAt);
    ASSERT_TRUE(body.contains(QStringLiteral(
        "presentingReconTexture ? m_previewProcessingProgram : m_program")));
    ASSERT_TRUE(body.contains(QStringLiteral(
        "displayUniforms, reconLutsReady);")));
}

// PLAYBACK-GL-PRESENT-SETUP-STALL-1 (row R3, T4): the HEAVY pace legs charged every >= 50 ms texture-present
// setup to the glGetError drain in front of the per-frame shadows/highlights blur upload (the GUI thread waits
// there for the driver thread). The steady-state upload -- into a texture an earlier call created at this exact
// size -- must take no glGetError; the (re)allocation upload keeps its drain and its post-upload check.
TEST(GpuPresentSetupStall, SteadyStateBlurUploadTakesNoGlGetErrorButTheAllocationUploadIsDrainedAndChecked)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuPreviewProcessing.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("bool gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture("),
        QStringLiteral("void gpuPreviewProcessingBindDisplayUniformsAndTextures("));
    ASSERT_FALSE(body.isEmpty());
    const QString glGetErrorCall = QStringLiteral("gl->glGetError()");
    const QString upload = QStringLiteral(
        "set.shadowsHighlightsBlur->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt16, packed.constData());");

    // A (re)allocation marks the call; the steady-state branch follows it and returns on its own.
    const int allocatedAt = body.indexOf(QStringLiteral("allocatedThisCall = true;"));
    ASSERT_TRUE(allocatedAt >= 0);
    const int steadyAt = body.indexOf(QStringLiteral("if ( !allocatedThisCall )"));
    ASSERT_TRUE(steadyAt > allocatedAt);
    const int steadyReturnAt = body.indexOf(QStringLiteral("return true;"), steadyAt);
    ASSERT_TRUE(steadyReturnAt > steadyAt);
    const QString steady = body.mid(steadyAt, steadyReturnAt - steadyAt);
    ASSERT_EQ(1, countOccurrences(steady, upload));
    ASSERT_TRUE(steady.contains(QStringLiteral("set.shadowsHighlightsBlurReady = true;")));
    ASSERT_EQ(0, countOccurrences(steady, glGetErrorCall));
    ASSERT_EQ(0, countOccurrences(steady, QStringLiteral("glGetError(")));

    // Nothing before the steady branch syncs either.
    ASSERT_EQ(0, countOccurrences(body.left(steadyAt), glGetErrorCall));

    // The allocation upload: drain, upload, check, in that order.
    const QString allocation = body.mid(steadyReturnAt);
    ASSERT_EQ(2, countOccurrences(allocation, glGetErrorCall));
    const int drainAt = allocation.indexOf(glGetErrorCall);
    const int allocationUploadAt = allocation.indexOf(upload);
    const int checkAt = allocation.indexOf(glGetErrorCall, drainAt + glGetErrorCall.size());
    ASSERT_TRUE(drainAt >= 0);
    ASSERT_TRUE(allocationUploadAt > drainAt);
    ASSERT_TRUE(checkAt > allocationUploadAt);
    ASSERT_TRUE(allocation.mid(checkAt).contains(QStringLiteral("return failClosed();")));
}

// PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-2 r2 (Dot 6d0e710f B2, CoS 6219217683): the --visual-capture-dir forced paint
// (paintPendingNowIfActive above, or the viewport's repaint()) draws the frame the label names even when the
// display's own deferred paint never lands, so a forced capture alone can never show a frozen display. Every forced
// capture kind is therefore paired with an unforced "_unbound" twin, and only the "_unbound" kinds skip the paint.
// 32626bd5 force-painted every play capture with no twin. The stop and paused twins are taken just before their forced
// capture, with no event handled in between; the play twins are ordered by the r3 test below.
TEST(VisualCaptureBinding, EveryForcedStopAndPausedCaptureIsPairedWithAnUnforcedCaptureTakenJustBeforeIt)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int blockAt = source.indexOf(QStringLiteral("if( !options.visualCaptureDir.isEmpty() && ui->actionPlay->isChecked() )"));
    const int blockEnd = source.indexOf(QStringLiteral("// (4) files:"), blockAt);
    ASSERT_TRUE(blockAt >= 0 && blockEnd > blockAt);
    const QString block = source.mid(blockAt, blockEnd - blockAt);

    // Only the "_unbound" kinds skip the forced paint.
    ASSERT_TRUE(block.contains(QStringLiteral("!kind.endsWith( QStringLiteral(\"_unbound\") )")));

    const QString pairs[][2] = {
        { QStringLiteral("grabVisual( QStringLiteral(\"stop_unbound\"), 0, false );"),
          QStringLiteral("grabVisual( QStringLiteral(\"stop\"), 0, false );") },
        { QStringLiteral("grabVisual( QStringLiteral(\"paused_unbound\"), 0, visualSettled );"),
          QStringLiteral("grabVisual( QStringLiteral(\"paused\"), 0, visualSettled );") },
    };
    for (const auto & pair : pairs) {
        ASSERT_EQ(1, countOccurrences(block, pair[0]));
        ASSERT_EQ(1, countOccurrences(block, pair[1]));
        const int unforcedAt = block.indexOf(pair[0]);
        const int forcedAt = block.indexOf(pair[1]);
        ASSERT_TRUE(unforcedAt >= 0 && forcedAt > unforcedAt);
        ASSERT_FALSE(block.mid(unforcedAt, forcedAt - unforcedAt).contains(QStringLiteral("processEvents(")));
    }
    // No forced kind exists without its twin: three forced grabs, three unforced, plus (EVERY-FRAME-TAIL-INFLIGHT-VS-NEVER-PAINTED-R4-RESIDUE-1)
    // the unforced play_first_unbound burst before the first forced paint, which has no forced twin by design (a forced twin would paint
    // before the forced loop and spoil what the in-flight tail credit reads); nothing else.
    ASSERT_EQ(7, countOccurrences(block, QStringLiteral("grabVisual( QStringLiteral(")));
    const QString burst = QStringLiteral("grabVisual( QStringLiteral(\"play_first_unbound\"), visualBurstCount, false, visualFirstForcedMs, visualBurstLongestMs );");
    ASSERT_EQ(1, countOccurrences(block, burst));
    const int burstAt = block.indexOf(burst);
    const int forcedPlayAt = block.indexOf(QStringLiteral("grabVisual( QStringLiteral(\"play\"), k, false );"));
    ASSERT_TRUE(burstAt >= 0 && forcedPlayAt > burstAt);
    ASSERT_EQ(1, countOccurrences(block.mid(0, forcedPlayAt), QStringLiteral("grabVisual( QStringLiteral(")));
}

// PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-2 r3 (Dot 7dc103f1 B2): r2 took unforced play k and then forced play k in each
// slice. A forced paint stays on screen when the display's own deferred paint never lands, so unforced k+1 showed
// forced k (trace initial,F0..F4): six moving pictures over a frozen display. Every forced play capture now comes
// before the first unforced one, no forced capture falls between two unforced play captures or between the last of
// them and stop_unbound, and every capture records how many forced paints preceded it (forced_paints_before) so the
// runner judges only an interval no forced paint entered.
TEST(VisualCaptureBinding, NoForcedPaintFallsInsideTheUnforcedPlayObservationInterval)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int blockAt = source.indexOf(QStringLiteral("if( !options.visualCaptureDir.isEmpty() && ui->actionPlay->isChecked() )"));
    const int blockEnd = source.indexOf(QStringLiteral("// (4) files:"), blockAt);
    ASSERT_TRUE(blockAt >= 0 && blockEnd > blockAt);
    const QString block = source.mid(blockAt, blockEnd - blockAt);

    const QString forcedPlay = QStringLiteral("grabVisual( QStringLiteral(\"play\"), k, false );");
    const QString unforcedPlay = QStringLiteral("grabVisual( QStringLiteral(\"play_unbound\"), k, false );");
    const QString stopUnforced = QStringLiteral("grabVisual( QStringLiteral(\"stop_unbound\"), 0, false );");
    ASSERT_EQ(1, countOccurrences(block, forcedPlay));
    ASSERT_EQ(1, countOccurrences(block, unforcedPlay));
    const int forcedAt = block.indexOf(forcedPlay);
    const int unforcedAt = block.indexOf(unforcedPlay);
    const int stopUnforcedAt = block.indexOf(stopUnforced);
    ASSERT_TRUE(forcedAt >= 0 && unforcedAt > forcedAt && stopUnforcedAt > unforcedAt);
    // The two play captures sit in two separate loops: the forced loop closes before the unforced one opens.
    const QString forcedToUnforced = block.mid(forcedAt, unforcedAt - forcedAt);
    ASSERT_EQ(1, countOccurrences(forcedToUnforced, QStringLiteral("for( int k = 0; k < visualPlayFrames; ++k )")));
    // From the unforced play capture to stop_unbound: no other capture, only the pause.
    const QString interval = block.mid(unforcedAt, stopUnforcedAt - unforcedAt);
    ASSERT_EQ(1, countOccurrences(interval, QStringLiteral("grabVisual(")));
    ASSERT_TRUE(interval.contains(QStringLiteral("ui->actionPlay->setChecked( false );")));

    // The ordinal is read before this capture's own paint and advanced only by a forced capture; visual.json carries it.
    const int lambdaAt = block.indexOf(QStringLiteral("auto grabVisual = [&]"));
    const int lambdaEnd = block.indexOf(QStringLiteral("visualGrabs.append( grab );"), lambdaAt);
    ASSERT_TRUE(lambdaAt >= 0 && lambdaEnd > lambdaAt);
    const QString lambda = block.mid(lambdaAt, lambdaEnd - lambdaAt);
    const int ordinalAt = lambda.indexOf(QStringLiteral("grab.forcedPaintsBefore = visualForcedPaints;"));
    const int paintAt = lambda.indexOf(QStringLiteral("paintPresentedFrameForCapture("));
    const int bumpAt = lambda.indexOf(QStringLiteral("if( forcePaint ) ++visualForcedPaints;"));
    ASSERT_TRUE(ordinalAt >= 0 && paintAt > ordinalAt && bumpAt > paintAt);
    ASSERT_EQ(1, countOccurrences(block, QStringLiteral("++visualForcedPaints")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "frameJson.insert( QStringLiteral(\"forced_paints_before\"), grab.forcedPaintsBefore );")));
}

TEST(VisualCaptureBinding, EveryCaptureNamesWhereItsPaintedSerialCameFrom)
{
    // Dot improvement on 60541263: on the pixmap route painted_serial == serial holds by construction, so the
    // receipt says so (label_bound_basis) instead of passing it off as an independent paint-path record.
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("frameJson.insert( QStringLiteral(\"label_bound_basis\"), grab.labelBoundBasis );")));
    const int helperAt = source.indexOf(QStringLiteral("static bool paintPresentedFrameForCapture("));
    ASSERT_TRUE(helperAt >= 0);
    // R5-RESIDUE-1 (sol r1 B1): the window runs to the helper's own end (its closing `return valid;`), never past it
    const int helperEnd = source.indexOf(QStringLiteral("return valid;"), helperAt);
    ASSERT_TRUE(helperEnd > helperAt);
    const QString helper = source.mid(helperAt, helperEnd - helperAt);
    const int windowAt = helper.indexOf(QStringLiteral("basis = QStringLiteral(\"gl_window_paint\");"));
    const int viewportAt = helper.indexOf(QStringLiteral("basis = QStringLiteral(\"gl_viewport_paint\");"));
    const int pixmapAt = helper.indexOf(QStringLiteral("basis = QStringLiteral(\"pixmap_item_by_construction\");"));
    ASSERT_TRUE(windowAt >= 0 && viewportAt > windowAt && pixmapAt > viewportAt);
    // the pixmap-route basis is set only beside the item's own serial, never for a GL route
    ASSERT_TRUE(helper.lastIndexOf(QStringLiteral("serial = pixmapItemSerial;"), pixmapAt) > viewportAt);
    // R5-RESIDUE-1 (sol r1 B1): an UNFORCED pixmap capture names the view's own record of its last composed paint, in a branch taken only
    // without the forced paint (`!paint`), and that branch never paints
    const int composedAt = helper.indexOf(QStringLiteral("basis = QStringLiteral(\"pixmap_composed_paint\");"));
    ASSERT_TRUE(composedAt > pixmapAt);
    const int branchAt = helper.lastIndexOf(QStringLiteral("else if("), composedAt);
    ASSERT_TRUE(branchAt > pixmapAt);
    const int conditionEnd = helper.indexOf(QLatin1Char('\n'), branchAt);
    ASSERT_TRUE(conditionEnd > branchAt);
    ASSERT_TRUE(helper.mid(branchAt, conditionEnd - branchAt).contains(QStringLiteral("!paint")));
    const QString unforcedBranch = helper.mid(branchAt, composedAt - branchAt);
    ASSERT_EQ(0, countOccurrences(unforcedBranch, QStringLiteral("repaint(")));
    ASSERT_TRUE(unforcedBranch.contains(QStringLiteral("composedPixmapPaintedSerial(")));
}

// R5-RESIDUE-1 (sol r1 B2): the burst pumps events and probes the painted serial, then re-reads the clock: no burst capture starts at or after
// the first forced target, and a later one starts only while the longest burst capture so far would still end before it (a prediction, not a
// bound: adversary A2). The longest capture is measured around the pinned burst grab, after it.
TEST(VisualCaptureBinding, TheBurstNeverStartsACaptureThatCannotEndBeforeTheFirstForcedTarget)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int blockAt = source.indexOf(QStringLiteral("if( !options.visualCaptureDir.isEmpty() && ui->actionPlay->isChecked() )"));
    const int blockEnd = source.indexOf(QStringLiteral("// (4) files:"), blockAt);
    ASSERT_TRUE(blockAt >= 0 && blockEnd > blockAt);
    const QString block = source.mid(blockAt, blockEnd - blockAt);
    const QString probe = QStringLiteral("&visualBurstProbeSerial, nullptr );");
    const QString burst = QStringLiteral("grabVisual( QStringLiteral(\"play_first_unbound\"), visualBurstCount, false, visualFirstForcedMs, visualBurstLongestMs );");
    const QString recheck = QStringLiteral("visualTailClock.elapsed() + visualBurstLongestMs >= visualFirstForcedMs");
    ASSERT_EQ(1, countOccurrences(block, probe));
    ASSERT_EQ(1, countOccurrences(block, burst));
    const int probeAt = block.indexOf(probe);
    const int burstAt = block.indexOf(burst);
    ASSERT_TRUE(probeAt >= 0 && burstAt > probeAt);
    const QString probeToGrab = block.mid(probeAt, burstAt - probeAt);
    const int recheckAt = probeToGrab.indexOf(recheck);
    ASSERT_TRUE(recheckAt > 0);
    ASSERT_TRUE(probeToGrab.indexOf(QStringLiteral("break;"), recheckAt) > recheckAt);
    // visualBurstLongestMs is declared before the loop and updated only after the burst grab
    const QString update = QStringLiteral("visualBurstLongestMs = qMax(");
    ASSERT_EQ(1, countOccurrences(block, update));
    ASSERT_TRUE(block.indexOf(update) > burstAt);
    ASSERT_EQ(1, countOccurrences(block, QStringLiteral("qint64 visualBurstLongestMs = 0;")));
    ASSERT_TRUE(block.indexOf(QStringLiteral("qint64 visualBurstLongestMs = 0;")) < probeAt);
}

// EVERY-FRAME-TAIL-INFLIGHT-VS-NEVER-PAINTED-R6-BURST-CUTOFF-RESIDUE-1 (sol r1 on d0dab270): the admission check above read 124 ms, the next clock read
// 125 ms, and the burst still started a capture at the cutoff (a 150 ms delay inserted after that check passed every wiring test). grabVisual now
// re-reads the tail clock immediately before the capture starts, and the burst passes it the cutoff and its reserve: nothing but the capture
// timer's start sits between that read and the PrintWindow capture, a refused capture is never appended, and the burst stops on a refusal.
TEST(VisualCaptureBinding, TheBurstRereadsTheClockImmediatelyBeforeEachCaptureStarts)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int blockAt = source.indexOf(QStringLiteral("if( !options.visualCaptureDir.isEmpty() && ui->actionPlay->isChecked() )"));
    const int blockEnd = source.indexOf(QStringLiteral("// (4) files:"), blockAt);
    ASSERT_TRUE(blockAt >= 0 && blockEnd > blockAt);
    const QString block = source.mid(blockAt, blockEnd - blockAt);
    const int lambdaAt = block.indexOf(QStringLiteral("auto grabVisual = [&]"));
    const int lambdaEnd = block.indexOf(QStringLiteral("visualGrabs.append( grab );"), lambdaAt);
    ASSERT_TRUE(lambdaAt >= 0 && lambdaEnd > lambdaAt);
    const QString lambda = block.mid(lambdaAt, lambdaEnd - lambdaAt);
    ASSERT_TRUE(lambda.startsWith(QStringLiteral(
        "auto grabVisual = [&]( const QString &kind, int index, bool settled, qint64 startCutoffMs = -1, qint64 startReserveMs = 0 )")));
    // r4 (sol A3 on 560c9642): the deciding read is a predicate the capture function calls AFTER its HWND / DC / DIB setup, immediately before
    // the native PrintWindow call; a refused start appends nothing.
    const QString gate = QStringLiteral(
        "visual_capture_source_difference::captureStartGate( visualTailClock, startReserveMs, startCutoffMs ),");
    ASSERT_EQ(1, countOccurrences(block, gate));
    const int captureAt = lambda.indexOf(QStringLiteral("grab.image = captureTopLevelWindowByPrintWindow( this, visualViewportWidget, &grab.viewport, &grab.reason,"));
    ASSERT_TRUE(captureAt > lambda.indexOf(QStringLiteral("grab.clip = ")));
    const int gateAt = lambda.indexOf(gate);
    ASSERT_TRUE(gateAt > captureAt);
    ASSERT_TRUE(lambda.mid(gateAt + gate.size()).simplified().startsWith(QStringLiteral("&captureStartRefused ); if( !captureStartRefused ) {")));
    ASSERT_TRUE(lambda.left(captureAt).simplified().endsWith(
        QStringLiteral("QElapsedTimer captureClock; captureClock.start(); bool captureStartRefused = false;")));
    ASSERT_EQ(1, countOccurrences(block, QStringLiteral("visualGrabs.append( grab );")));
    // inside the capture function: the predicate is asked after the DIB is selected, and a true answer is followed by the PrintWindow call only
    const int fnAt = source.indexOf(QStringLiteral("static QImage captureTopLevelWindowByPrintWindow("));
    const int fnEnd = source.indexOf(QStringLiteral("SelectObject( memoryDc, previous );"), fnAt);
    ASSERT_TRUE(fnAt >= 0 && fnEnd > fnAt);
    const QString fn = source.mid(fnAt, fnEnd - fnAt);
    const int selectAt = fn.indexOf(QStringLiteral("SelectObject( memoryDc, dib );"));
    const int askAt = fn.indexOf(QStringLiteral("if( mayStartNow && !mayStartNow() )"));
    const int printAt = fn.indexOf(QStringLiteral("PrintWindow( hwnd, memoryDc, PW_RENDERFULLCONTENT )"));
    ASSERT_TRUE(selectAt > 0 && askAt > selectAt && printAt > askAt);
    ASSERT_EQ(1, countOccurrences(fn, QStringLiteral("PrintWindow( hwnd,")));
    const QString askToPrint = fn.mid(askAt, printAt - askAt).simplified();
    ASSERT_EQ(std::string("if( mayStartNow && !mayStartNow() ) { if( startRefusedOut ) *startRefusedOut = true; "
                          "if( reasonOut ) *reasonOut = QStringLiteral( \"start_refused_at_cutoff\" ); } else { const BOOL printed ="),
              askToPrint.toStdString());
    // r4 (sol A1 + A2): the burst ends with ONE burst_end record that is never trace-only (no `, true )` argument)
    const int burstEndAt = block.indexOf(QStringLiteral("QStringLiteral(\"gui_smoke.visual_capture.burst_end\"),"));
    ASSERT_TRUE(burstEndAt > block.indexOf(QStringLiteral("const qint64 visualFirstForcedMs")));
    ASSERT_TRUE(burstEndAt < block.indexOf(QStringLiteral("// (2) K forced, bound play frames")));
    ASSERT_EQ(1, countOccurrences(block, QStringLiteral("gui_smoke.visual_capture.burst_end")));
    const QString burstEndCall = block.mid(burstEndAt, block.indexOf(QStringLiteral("- visualBurstReplacedAfter0 ) ) );"), burstEndAt) - burstEndAt);
    ASSERT_FALSE(burstEndCall.contains(QStringLiteral(", true )")));

    // the burst passes the cutoff and reserve, counts the captures before its call, and stops when the call appended none
    const QString burst = QStringLiteral(
        "grabVisual( QStringLiteral(\"play_first_unbound\"), visualBurstCount, false, visualFirstForcedMs, visualBurstLongestMs );");
    const QString before = QStringLiteral("const int visualBurstGrabsBefore = visualGrabs.size();");
    const QString refused = QStringLiteral("if( visualGrabs.size() == visualBurstGrabsBefore ) break;");
    ASSERT_EQ(1, countOccurrences(block, burst));
    ASSERT_EQ(1, countOccurrences(block, refused));
    const int burstAt = block.indexOf(burst);
    ASSERT_TRUE(block.indexOf(before) >= 0 && block.indexOf(before) < burstAt);
    ASSERT_TRUE(block.indexOf(refused) > burstAt);
    ASSERT_TRUE(block.indexOf(QStringLiteral("visualBurstLongestMs = qMax(")) > block.indexOf(refused));
    // every other capture keeps its three-argument call, so it has no cutoff (-1)
    ASSERT_EQ(6, countOccurrences(block, QStringLiteral("), k, false );")) + countOccurrences(block, QStringLiteral("), 0, false );"))
                     + countOccurrences(block, QStringLiteral("), 0, visualSettled );")));
}

// PLAYBACK-PRESENT-TAIL-TIMING-1 (T9): the tail markers around the path-3 paint/swap and at the next setup start are
// CPU clock reads and POD stores only. A GL call there (an error drain, a finish, a fence) would itself move the stall
// the markers bucket; an allocation would put a per-frame cost on the GUI thread.
namespace
{
QString regionBetween(const QString & source, const QString & from, const QString & to)
{
    const int at = source.indexOf(from);
    const int end = at < 0 ? -1 : source.indexOf(to, at);
    if (at < 0 || end <= at) return QString();
    return source.mid(at, end + to.size() - at);
}

void assertNoGlSyncAndNoAllocation(const QString & region)
{
    ASSERT_FALSE(region.isEmpty());
    for (const char * call : { "glGetError", "glFinish", "glFlush", "glFenceSync", "glClientWaitSync", "glBeginQuery" })
        ASSERT_EQ(0, countOccurrences(region, QString::fromLatin1(call)));
    for (const char * token : { "new ", "QString", "QStringLiteral", "QByteArray", "push_back", "append(", "std::vector" })
        ASSERT_EQ(0, countOccurrences(region, QString::fromLatin1(token)));
}

int glCallCount(const QString & region)
{
    return region.count(QRegularExpression(QStringLiteral("\\bgl[A-Z]\\w*\\s*\\(")));
}
} // namespace

TEST(GpuPresentTailTiming, TailMarkersTakeNoGlCallAndNoAllocation)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("),
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16Texture("));
    ASSERT_FALSE(body.isEmpty());
    const QString setupStamp = QStringLiteral("const qint64 tailSetupStartNs = m_tailClock.nsecsElapsed();");
    const QString paintStamp = QStringLiteral("const double postPaintStartMs = elapsedMs();");
    const QString swapStamp = QStringLiteral("const qint64 tailSwapReturnNs = m_tailClock.nsecsElapsed();");
    const QString swapCall = QStringLiteral("glContext->swapBuffers(this);");
    const QString swapCallMsLine = QStringLiteral("const double swapCallMs = elapsedMs() - swapCallStartMs;");
    ASSERT_EQ(1, countOccurrences(body, setupStamp));
    ASSERT_EQ(1, countOccurrences(body, paintStamp));
    ASSERT_EQ(1, countOccurrences(body, swapStamp));

    // r1: post_paint stamp -> swap-return stamp. Only paintGL() and the path-3 swap are GL-ish.
    const QString r1 = regionBetween(body, paintStamp, swapStamp);
    assertNoGlSyncAndNoAllocation(r1);
    ASSERT_EQ(1, countOccurrences(r1, QStringLiteral("paintGL();")));
    ASSERT_EQ(1, countOccurrences(r1, swapCall));
    QString r1Rest = r1;
    r1Rest.remove(QStringLiteral("paintGL();")).remove(swapCall);
    ASSERT_EQ(0, r1Rest.count(QRegularExpression(QStringLiteral("gl\\w*\\s*\\("),
                                                 QRegularExpression::CaseInsensitiveOption)));
    // The swap-return stamp follows the swap with only the swapCallMs line between (PLAYBACK-AV-SYNC-CONTINUOUS-1 r11, sol pass 26
    // A2: and the A/V hand-off stamp, the swap's very next statement, a stage-clock read with no GL call and no allocation).
    const QString handOffStamp = QStringLiteral(
        "m_lastPresentTailTiming.swap_return_stage_time = mlv_stage_timing_now();   // PLAYBACK-AV-SYNC-CONTINUOUS-1 r11: the A/V hand-off");
    const int swapAt = r1.indexOf(swapCall);
    const int stampAt = r1.indexOf(swapStamp);
    ASSERT_TRUE(swapAt >= 0 && stampAt > swapAt);
    QString between = r1.mid(swapAt + swapCall.size(), stampAt - swapAt - swapCall.size()).trimmed();
    ASSERT_TRUE(between.startsWith(handOffStamp));
    between.remove(0, handOffStamp.size());
    ASSERT_EQ(swapCallMsLine.toStdString(), between.trimmed().toStdString());

    // r2: the setup-start tail block, after setupStartMs and before ensurePreviewProcessingProgram().
    const int setupStartAt = body.indexOf(QStringLiteral("const double setupStartMs = elapsedMs();"));
    const int ensureAt = body.indexOf(QStringLiteral("ensurePreviewProcessingProgram();"), setupStartAt);
    const int setupStampAt = body.indexOf(setupStamp);
    ASSERT_TRUE(setupStartAt >= 0 && setupStampAt > setupStartAt && ensureAt > setupStampAt);
    const QString r2 = body.mid(setupStampAt, ensureAt - setupStampAt);
    // r3: the close lives in GpuPresentTailWindow::close (executed by test_playback_slip_histogram.cpp's lifecycle
    // tests); this site only hands it the setup-start reading.
    ASSERT_TRUE(r2.contains(QStringLiteral(
        "m_tailWindow.close(tailSetupStartNs, m_tailIdleProbe, m_lastPresentTailTiming);")));
    const QString windowHeader = readRepoFile(QStringLiteral("platform/qt/GpuPresentTailWindow.h"));
    // Adversary A2: a block still open at setup start never reported its wake, so its span is not idle.
    ASSERT_TRUE(windowHeader.contains(QStringLiteral("tail.gui_idle_known = idleProbe && blockStartNs < 0;")));
    // The path-3 swap opens the window with the swap-return reading, right after the stamp.
    const QString r1Open = QStringLiteral(
        "m_tailWindow.open(tailSwapReturnNs, swapCallStartMs - postPaintStartMs, swapCallMs);");
    ASSERT_EQ(1, countOccurrences(body, r1Open));
    ASSERT_TRUE(body.indexOf(r1Open) > body.indexOf(swapStamp));

    // Adversary A2 sibling and ADV-A1: only the dispatcher whose awake follows the wait before any dispatch gets a probe;
    // on every other one a wake's events run before the next awake, so the idle stays not known.
    const int dispatcherGateAt = source.indexOf(QStringLiteral("if ( dispatcher && dispatcher->inherits(\"QEventDispatcherWin32\") )"));
    ASSERT_TRUE(dispatcherGateAt >= 0);
    ASSERT_TRUE(source.indexOf(QStringLiteral("&QAbstractEventDispatcher::aboutToBlock")) > dispatcherGateAt);
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("&QAbstractEventDispatcher::aboutToBlock")));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("&QAbstractEventDispatcher::awake")));

    // Adversary A1: frameSwapped slots run in connection order, so the path-1 pair clock is read before the recorder
    // can log; connected after it, a per-swap log line is timed as paint+swap.
    const int pairSlotAt = source.indexOf(QStringLiteral("&GpuDisplayWindow::noteQtPaintSwap);"));
    const int recorderSlotAt = source.indexOf(QStringLiteral("&GpuDisplayWindow::noteRealSwap);"));
    ASSERT_TRUE(pairSlotAt >= 0 && recorderSlotAt > pairSlotAt);

    // r3-r5: the path-1 paint stamp, its frameSwapped slot and the dispatcher idle lambdas.
    const QString r3 = functionBody(source, QStringLiteral("void GpuDisplayWindow::paintUnderGL()"),
                                    QStringLiteral("void GpuDisplayWindow::noteQtPaintSwap()"));
    ASSERT_TRUE(r3.contains(QStringLiteral(
        "if ( swapTelemetryEnabled() ) m_tailWindow.qtPaintStarted(m_tailClock.nsecsElapsed());")));
    const QString r4 = functionBody(source, QStringLiteral("void GpuDisplayWindow::noteQtPaintSwap()"),
                                    QStringLiteral("GpuDisplayWindow::~GpuDisplayWindow()"));
    // r4 (G2): the stamp lives in the window struct (its open() drops it; executed by test_playback_slip_histogram.cpp),
    // never in a GpuDisplayWindow member the path-3 open cannot reach, and the swap-telemetry session start and stop drop it.
    ASSERT_TRUE(r4.contains(QStringLiteral("m_tailWindow.qtPaintSwapped(m_tailClock.nsecsElapsed());")));
    ASSERT_EQ(0, countOccurrences(source, QStringLiteral("m_qtPaintStartNs")));
    ASSERT_EQ(0, countOccurrences(readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.h")),
                                  QStringLiteral("m_qtPaintStartNs")));
    const QString drop = QStringLiteral("win->m_tailWindow.dropQtPaintStamp();");
    const QString sessionStart = QStringLiteral("void GpuDisplayWindow::resetSwapTelemetry(quint64 sessionId)");
    const QString sessionStop = QStringLiteral("GpuWindowSwapTelemetrySnapshot GpuDisplayWindow::swapTelemetrySnapshot()");
    ASSERT_TRUE(functionBody(source, sessionStart, sessionStop).contains(drop));
    ASSERT_TRUE(functionBody(source, sessionStop, QStringLiteral("void GpuDisplayWindow::noteRealSwap()")).contains(drop));
    ASSERT_EQ(2, countOccurrences(source, drop));
    ASSERT_TRUE(windowHeader.contains(QStringLiteral("qint64 qtPaintStartNs = -1;")));
    const QString r5 = regionBetween(source, QStringLiteral("&QAbstractEventDispatcher::aboutToBlock"),
                                     QStringLiteral("m_tailIdleProbe = true;"));
    ASSERT_TRUE(r5.contains(QStringLiteral("&QAbstractEventDispatcher::awake")));
    for (const QString & region : { r2, r3, r4, r5 }) {
        assertNoGlSyncAndNoAllocation(region);
        ASSERT_EQ(0, glCallCount(region));
    }

    ASSERT_TRUE(windowHeader.contains(QStringLiteral(
        "static_assert(std::is_trivially_copyable<GpuPresentTailTiming>::value")));
    ASSERT_TRUE(windowHeader.contains(QStringLiteral(
        "static_assert(std::is_trivially_copyable<GpuPresentTailWindow>::value")));
    const QString windowStruct = regionBetween(windowHeader, QStringLiteral("struct GpuPresentTailWindow"),
                                               QStringLiteral("\n};"));
    assertNoGlSyncAndNoAllocation(windowStruct);
    ASSERT_EQ(0, glCallCount(windowStruct));
}

// PLAYBACK-PRESENT-TAIL-TIMING-1 r3: the two call sites the executed lifecycle tests cannot reach. G1: every refusal
// goes through fail(), which drops an open window before it returns, so a refused call is never inside the next
// window. B1: every smoke-runner sleep reaches the active window's open tail window, timed around the sleep itself.
TEST(GpuPresentTailTiming, RefusalsAbandonTheWindowAndRunnerSleepsReachIt)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString body = functionBody(source,
        QStringLiteral("bool GpuDisplayWindow::setPresentedGpuPlaybackReconAmazePostWbTexture("),
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16Texture("));
    ASSERT_FALSE(body.isEmpty());
    const QString failLambda = regionBetween(body, QStringLiteral("auto fail = [&](const QString &why) -> bool"),
                                             QStringLiteral("return false;"));
    ASSERT_TRUE(failLambda.contains(QStringLiteral("m_tailWindow.abandon();")));
    // Every refusal before the setup start uses fail(): no bare "return false;" between the lambda and the close.
    const int lambdaEnd = body.indexOf(QStringLiteral("};"), body.indexOf(QStringLiteral("auto fail = [&]")));
    const int closeAt = body.indexOf(QStringLiteral("m_tailWindow.close("));
    ASSERT_TRUE(lambdaEnd > 0 && closeAt > lambdaEnd);
    ASSERT_EQ(0, countOccurrences(body.mid(lambdaEnd, closeAt - lambdaEnd), QStringLiteral("return false;")));
    ASSERT_EQ(1, countOccurrences(source, QStringLiteral("m_tailWindow.abandon();")));

    const QString note = functionBody(source,
        QStringLiteral("void GpuDisplayWindow::noteSmokeRunnerSleepIfActive(qint64 sleptNs)"),
        QStringLiteral("bool GpuDisplayWindow::readGpuReconSourceBayer16TextureIfActive("));
    ASSERT_TRUE(note.contains(QStringLiteral("if ( win ) win->m_tailWindow.runnerSlept(sleptNs);")));

    const QString main = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int helperAt = main.indexOf(QStringLiteral("void MainWindow::sleepGuiThreadForSmokeRunner( unsigned long ms )"));
    ASSERT_TRUE(helperAt >= 0);
    const int helperEnd = main.indexOf(QStringLiteral("\n}"), helperAt);
    const QString helper = main.mid(helperAt, helperEnd - helperAt);
    // HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 r4: the sleep is the due wake's sent wait (sleepForSmokeRunner) with
    // the msleep kept as the fallback; since r3 (r2 adversary pass 7 A3) a sent message dispatched inside the sleep is GUI
    // work, never sleep. r17 (r16 adversary A1 on 522f72c6): the sent wait hands each SLEPT segment to the sink before the
    // dispatch that ends it, and the msleep is one segment, so the tail window and the gap each take only the segments that
    // ran while they were open. No account is made after the sleep returns.
    const int sentSleepAt = helper.indexOf(QStringLiteral(
        "m_playbackDueWake->sleepForSmokeRunner( ms, []() { return mlv_stage_timing_now(); }, &MainWindow::chargeSmokeRunnerSleepSegmentSink, this )"));
    const int sleepAt = helper.indexOf(QStringLiteral("QThread::msleep( ms );"));
    const int chargedAt = helper.indexOf(QStringLiteral("chargeSmokeRunnerSleepSegment( sleepStartS, mlv_stage_timing_now() );"));
    ASSERT_TRUE(sentSleepAt >= 0 && sleepAt > sentSleepAt && chargedAt > sleepAt);
    ASSERT_EQ(0, countOccurrences(helper, QStringLiteral("m_guiPresentGapRunnerSleepNs +=")));
    ASSERT_EQ(0, countOccurrences(helper, QStringLiteral("noteSmokeRunnerSleepIfActive(")));
    ASSERT_EQ(0, countOccurrences(helper, QStringLiteral("lastRunnerSleepDispatchNs()")));
    const int segmentAt = main.indexOf(QStringLiteral("void MainWindow::chargeSmokeRunnerSleepSegment( double startS, double endS )"));
    ASSERT_TRUE(segmentAt >= 0);
    const QString segment = main.mid(segmentAt, main.indexOf(QStringLiteral("\n}"), segmentAt) - segmentAt);
    // one gap update and one tail-window note per segment, both the segment's own length
    ASSERT_EQ(1, countOccurrences(segment, QStringLiteral("if( m_guiPresentGapStartNs >= 0 ) m_guiPresentGapRunnerSleepNs += segmentNs;")));
    ASSERT_EQ(1, countOccurrences(segment, QStringLiteral("GpuDisplayWindow::noteSmokeRunnerSleepIfActive( segmentNs );")));
    ASSERT_EQ(1, countOccurrences(main, QStringLiteral("noteSmokeRunnerSleepIfActive(")));
}

// PLAYBACK-PRESENT-TAIL-TIMING-1 (W1): slip_summary appends the max-setup tail keys after present_setup_first_ms (the
// existing keys keep their order), and no tail field rides the per-frame stageTimingTelemetry hash.
TEST(GpuPresentTailTiming, SlipSummaryAppendsTheTailKeysAndNoTailFieldUsesStageTimingTelemetry)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int firstAt = source.indexOf(QStringLiteral("QStringLiteral(\"present_setup_first_ms=%1\")"));
    ASSERT_TRUE(firstAt >= 0);
    int previousAt = firstAt;
    for (const char * key : { "present_setup_max_prev_paint_ms=", "present_setup_max_prev_swap_ms=",
                              "present_setup_max_swap_return_to_setup_ms=", "present_setup_max_gui_busy_ms=",
                              "present_setup_max_qt_paint_swaps=", "present_setup_max_qt_paint_swap_max_ms=",
                              "present_setup_max_grab_swaps=", "present_setup_max_display=",
                              "present_setup_max_bucket=" }) {
        const QString needle = QStringLiteral("QStringLiteral(\"%1").arg(QLatin1String(key));
        ASSERT_EQ(1, countOccurrences(source, needle));
        const int at = source.indexOf(needle);
        ASSERT_TRUE(at > previousAt);
        previousAt = at;
    }
    ASSERT_TRUE(source.indexOf(QStringLiteral("qInfo().noquote() << fields.join( QLatin1Char(' ') );"), firstAt)
                > previousAt);

    const QRegularExpression insertKey(QStringLiteral(
        "stageTimingTelemetry\\.insert\\(\\s*QStringLiteral\\(\"([^\"]*)\""));
    const QRegularExpression tailToken(QStringLiteral(
        "post_paint|post_swap|prev_paint|prev_swap|prev_post|swap_return|qt_paint|grab_swap|gui_idle|gui_busy|"
        "setup_bucket|present_tail|tail_timing"));
    int keys = 0;
    for (auto it = insertKey.globalMatch(source); it.hasNext(); ++keys)
        ASSERT_FALSE(tailToken.match(it.next().captured(1)).hasMatch());
    ASSERT_TRUE(keys > 100);
}
