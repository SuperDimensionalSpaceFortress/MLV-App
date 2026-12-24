// PLAYBACK-SUMMARY-SELF-DESCRIBING-1: every playback session prints one playback_smoke.run_identity record at Stop, naming what it
// measured. MainWindow.cpp needs a full GUI build (not linked into console_tests), so its wiring is read as text here; the values the
// record prints are tested by behaviour in test_log_line_field.cpp and test_hub_host_playback_guard.cpp. This file names no new
// function, so it compiles on a tree without the record and fails there by assertion.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    return QString::fromUtf8(file.readAll());
}

QString slice(const QString & source, const QString & from, const QString & to)
{
    const int at = source.indexOf(from);
    if (at < 0) return QString();
    const int next = source.indexOf(to, at);
    return next > at ? source.mid(at, next - at) : QString();
}

QString mainWindowSource() { return readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp")); }

QString finishBody(const QString & source)
{
    return slice(source, QStringLiteral("void MainWindow::finishPlaybackSmokeTelemetry( const char *reason )\n"),
                 QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)\n"));
}

QString beginBody(const QString & source)
{
    return slice(source, QStringLiteral("void MainWindow::beginPlaybackSmokeTelemetry( void )\n"), QStringLiteral("\n}\n"));
}

// The one block that prints the record: from its comment to the overlap comment that follows it.
QString recordBlock(const QString & source)
{
    return slice(finishBody(source), QStringLiteral("    // PLAYBACK-SUMMARY-SELF-DESCRIBING-1:"),
                 QStringLiteral("    // PLAYBACK-DECODE-RENDER-OVERLAP-1:"));
}

} // namespace

TEST(PlaybackRunIdentityWiring, TheRecordIsPrintedOnceAtStopDirectlyAfterGpuSummary)
{
    const QString source = mainWindowSource();
    const QString finish = finishBody(source);
    ASSERT_FALSE(finish.isEmpty());
    const QString call = QStringLiteral("qInfo().noquote() << log_line_field::runIdentityLine( identity );");
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("runIdentityLine("))));
    ASSERT_EQ(1, static_cast<int>(finish.count(call)));
    // directly after the gpu_summary statement: nothing but blank lines between that statement's end and the record's comment
    const QString gpuEnd = QStringLiteral("               .arg( m_playbackSmokeGpuStatusTextureNoReadbackFrames );\n");
    const int gpu = finish.indexOf(QStringLiteral("\"playback_smoke.gpu_summary session=%1 cpu_frames=%2 \""));
    const int gpuEndAt = finish.indexOf(gpuEnd, gpu);
    const int comment = finish.indexOf(QStringLiteral("    // PLAYBACK-SUMMARY-SELF-DESCRIBING-1:"));
    const int overlap = finish.indexOf(QStringLiteral("    // PLAYBACK-DECODE-RENDER-OVERLAP-1:"));
    ASSERT_TRUE(gpu >= 0);
    ASSERT_TRUE(gpuEndAt > gpu);
    ASSERT_TRUE(comment > gpuEndAt);
    ASSERT_TRUE(finish.mid(gpuEndAt + gpuEnd.size(), comment - gpuEndAt - gpuEnd.size()).trimmed().isEmpty());
    ASSERT_TRUE(finish.indexOf(call) > comment);
    ASSERT_TRUE(overlap > finish.indexOf(call));
}

TEST(PlaybackRunIdentityWiring, TheRecordIsUnconditional)
{
    // LIGHT and HEAVY runs and every finish reason: the block tests no telemetry flag and no reason, and the call stands at the
    // block's own level (eight spaces), under no if.
    const auto unconditional = [](const QString & block) {
        // one comment line, then the block's own brace at the function's level: nothing stands between them, so no if (or else) owns it
        const int firstLineEnd = block.indexOf(QLatin1Char('\n'));
        return firstLineEnd > 0
            && block.mid(firstLineEnd).startsWith(QStringLiteral("\n    {\n        log_line_field::RunIdentity identity;\n"))
            && !block.contains(QStringLiteral("FrameTelemetry")) && !block.contains(QStringLiteral("reason"))
            && !block.contains(QStringLiteral("return"))
            && block.contains(QStringLiteral(";\n        qInfo().noquote() << log_line_field::runIdentityLine( identity );\n    }\n"));
    };
    const QString block = recordBlock(mainWindowSource());
    ASSERT_FALSE(block.isEmpty());
    ASSERT_TRUE(unconditional(block));
    // the check can fail: a condition put between the comment and the brace, on its own line or on the brace's, is seen
    for (const char * condition : { "\n    if( false )\n    {\n", "\n    if( false ) {\n" })
    {
        QString gated = block;
        gated.replace(gated.indexOf(QStringLiteral("\n    {\n")), 7, QString::fromLatin1(condition));
        ASSERT_FALSE(unconditional(gated));
    }
}

TEST(PlaybackRunIdentityWiring, TheFrameRateIsThePlayedClips)
{
    // Play a 24 fps clip and drop a 60 fps one: the new clip is loaded before Play stops, so the frame rate is taken when Play starts.
    const QString source = mainWindowSource();
    const QString begin = beginBody(source);
    const QString set = QStringLiteral("    m_playbackSmokeNativeFpsAtBegin = m_pMlvObject ? static_cast<double>( getMlvFramerate( m_pMlvObject ) ) : 0.0;\n");
    ASSERT_EQ(1, static_cast<int>(begin.count(set)));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackSmokeNativeFpsAtBegin = "))));
    ASSERT_TRUE(begin.indexOf(QStringLiteral("finishPlaybackSmokeTelemetry( \"play-restart\" );")) < begin.indexOf(set));
    const QString block = recordBlock(source);
    ASSERT_TRUE(block.contains(QStringLiteral("        identity.nativeFps = m_playbackSmokeNativeFpsAtBegin;")));
    ASSERT_FALSE(block.contains(QStringLiteral("smokeClipFps")));
    ASSERT_FALSE(block.contains(QStringLiteral("m_pMlvObject")));
}

TEST(PlaybackRunIdentityWiring, TheSizesAreKeptWhenAClipOpenClearsThem)
{
    // A clip dropped during Play is opened (Fast Open off) before Play stops, and the open clears the stored facts the sizes come from.
    // log_line_field::sessionRunSizes decides (tested by behaviour); here: every clear in a session keeps the sizes first.
    const QString source = mainWindowSource();
    const QString clear = QStringLiteral("    m_lastPresentedStageTimingTelemetry = QJsonObject();\n");
    const QString keep = QStringLiteral("    if( m_playbackSmokeActive ) m_playbackSmokeSizesKeptAtClipOpen = playbackSmokeRunSizes();\n");
    ASSERT_EQ(1, static_cast<int>(source.count(keep + clear)));
    ASSERT_EQ(1, static_cast<int>(source.count(clear.trimmed())));
    ASSERT_FALSE(source.contains(QStringLiteral("m_lastPresentedStageTimingTelemetry = {}")));
    ASSERT_EQ(1, static_cast<int>(beginBody(source).count(QStringLiteral("    m_playbackSmokeSizesKeptAtClipOpen = log_line_field::RunSizes();\n"))));

    const QString reader = slice(source, QStringLiteral("log_line_field::RunSizes MainWindow::playbackSmokeRunSizes( void ) const\n"), QStringLiteral("\n}\n"));
    ASSERT_FALSE(reader.isEmpty());
    for (const char * fact : { "render_thread_rendered_width", "render_thread_rendered_height", "playback_prep_cpu_route_active",
                               "playback_prep_reduced_factor", "render_thread_source_width", "render_thread_source_height" })
        ASSERT_EQ(1, static_cast<int>(reader.count(QString::fromLatin1(fact))));
    ASSERT_TRUE(reader.contains(QStringLiteral("current.render = log_line_field::presentedRenderSize(")));
    ASSERT_TRUE(reader.contains(QStringLiteral(
        "return log_line_field::sessionRunSizes( m_playbackSmokePresentedFrames, m_playbackSmokeSizesKeptAtClipOpen, current );")));

    const QString block = recordBlock(source);
    ASSERT_TRUE(block.contains(QStringLiteral("        const log_line_field::RunSizes sizes = playbackSmokeRunSizes();\n"
                                              "        identity.renderSizeLast = sizes.render;\n"
                                              "        identity.sourceSize = sizes.source;\n")));
    ASSERT_FALSE(block.contains(QStringLiteral("m_lastPresentedStageTimingTelemetry")));
}

TEST(PlaybackRunIdentityWiring, EachValueComesFromItsOwnSource)
{
    const QString block = recordBlock(mainWindowSource());
    for (const char * statement : {
             "identity.session = static_cast<qulonglong>( m_playbackSmokeSessionId );",
             "identity.build = mlvAppBuildId();",
             "identity.backend = log_line_field::runBackend(\n"
             "            m_playbackSmokeGpuStatusCpuFrames, m_playbackSmokeGpuStatusPreviewFrames, m_playbackSmokeGpuPreviewPaints.drawn,\n"
             "            m_playbackSmokeGpuStatusReconReadbackFrames, m_playbackSmokeGpuStatusTextureReadbackFrames,\n"
             "            m_playbackSmokeGpuStatusTextureNoReadbackFrames, playback_backend::openGlComputeRequested() );",
             "identity.nativeFps = m_playbackSmokeNativeFpsAtBegin;",
             "identity.lookAssistStart = m_playbackSmokeLookAssistAtBegin.on;",
             "identity.viewSize = playbackSmokeViewportSize();",
             "identity.fullscreen = isFullScreen();" })
        ASSERT_TRUE(block.contains(QString::fromLatin1(statement)));
    // the run nonce stays on the summary line, where other pins count its text once
    ASSERT_FALSE(block.contains(QStringLiteral("nonce"), Qt::CaseInsensitive));
}

TEST(PlaybackRunIdentityWiring, APreviewFrameIsCountedAsDrawnOnlyWhenAGpuPresentCallTookItAndItsPaintCame)
{
    // r4 (adversary 5570ea60:A2): the pipeline status comes from the queued policy, so it stays gpu_preview when every GPU present call
    // refused the frame. The present's own result is stored right before the frame is counted, and the count is reset with its peer.
    // 367bfb49:A1: taking a frame only stages it, so the frame waits for its paint's serial (GpuPreviewPaints, tested by behaviour).
    const QString source = mainWindowSource();
    const QString present = slice(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame( const PlaybackPrepResult &result )\n"),
                                  QStringLiteral("\n}\n"));
    ASSERT_EQ(1, static_cast<int>(present.count(QStringLiteral(
        "\n    m_lastFramePresentedByGpu = framePresentedByViewport;\n    finishPresentedFrame( display_frame,"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_lastFramePresentedByGpu = "))));
    // presentImage takes the RGB8 image the CPU graded: its result is another variable and never becomes this one. Every write to this
    // one, compound ones too (367bfb49:A3), is its declaration or the plain result of a hand-off that is not presentImage.
    ASSERT_TRUE(present.contains(QStringLiteral("imagePresentedByViewport = notePresentHandOff( GpuDisplayViewport::presentImage(")));
    const auto onlyGpuResults = [](const QString & body) {
        static const QRegularExpression write(QStringLiteral("(bool |&\\s*)?\\bframePresentedByViewport\\b\\s*([|&^]?=)(?!=)([^;]*);"));
        int results = 0;
        for (auto it = write.globalMatch(body); it.hasNext(); )
        {
            const QRegularExpressionMatch m = it.next();
            if (m.captured(1) == QStringLiteral("bool ") && m.captured(3).trimmed() == QStringLiteral("false")) continue;
            if (m.captured(2) != QStringLiteral("=") || !m.captured(3).trimmed().startsWith(QStringLiteral("notePresentHandOff("))
                || m.captured(3).contains(QStringLiteral("presentImage")) || m.captured(3).contains(QStringLiteral("imagePresentedByViewport")))
                return false;
            ++results;
        }
        return results > 0;
    };
    ASSERT_TRUE(onlyGpuResults(present));
    const QString last = QStringLiteral("    m_lastFramePresentedByGpu = framePresentedByViewport;\n");
    for (const char * bad : { "    framePresentedByViewport |= imagePresentedByViewport;\n", "    framePresentedByViewport = true;\n",
                              "    framePresentedByViewport = notePresentHandOff( GpuDisplayViewport::presentImage( view ) );\n" })
    {
        QString broken = present;
        broken.replace(last, QString::fromLatin1(bad) + last);
        ASSERT_FALSE(onlyGpuResults(broken));
    }

    const QString note = slice(source, QStringLiteral("void MainWindow::notePlaybackSmokePresentedFrame(\n"), QStringLiteral("\n}\n"));
    ASSERT_EQ(1, static_cast<int>(note.count(QStringLiteral(
        "    m_playbackSmokeGpuPreviewPaints.noteHandOff(\n"
        "        readyFrame.requestSerial, m_lastFramePresentedByGpu && gpuPlaybackPipelineStatus == GpuPlaybackPipelineStatus::GpuPreview );\n"
        "    switch( gpuPlaybackPipelineStatus )\n"))));
    const QString painted = slice(source, QStringLiteral("void MainWindow::notePlaybackSmokePainted( uint64_t serial )\n"), QStringLiteral("\n}\n"));
    ASSERT_EQ(1, static_cast<int>(painted.count(QStringLiteral("\n    m_playbackSmokeGpuPreviewPaints.notePainted( serial );"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackSmokeGpuPreviewPaints.noteHandOff("))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackSmokeGpuPreviewPaints.notePainted("))));
    ASSERT_EQ(1, static_cast<int>(beginBody(source).count(QStringLiteral(
        "    m_playbackSmokeGpuStatusPreviewFrames = 0;\n    m_playbackSmokeGpuPreviewPaints = log_line_field::GpuPreviewPaints();\n"))));
}

TEST(PlaybackRunIdentityWiring, TheHostComesFromTheOperatingSystemNotTheEnvironmentAlone)
{
    // r3 (sol key on 75e72feb): both names go to recordHostLabel (tested by behaviour), which prints unknown when they differ. The raw
    // name reaches the record only through that label, and the refusal guard's environment-first name has no caller here.
    const QString call = QStringLiteral("\n        identity.host = hub_host_playback_guard::recordHostLabel( QSysInfo::machineHostName(), qgetenv( \"COMPUTERNAME\" ) );\n");
    const auto fromBothNames = [&call](const QString & block) {
        return block.count(call) == 1 && block.count(QStringLiteral("identity.host")) == 1
            && block.count(QStringLiteral("COMPUTERNAME")) == 1 && !block.contains(QStringLiteral("currentHostName"));
    };
    const QString source = mainWindowSource();
    const QString block = recordBlock(source);
    ASSERT_TRUE(fromBothNames(block));
    ASSERT_FALSE(source.contains(QStringLiteral("currentHostName")));
    // the check can fail: the environment-first forms, alone or as a later second assignment, are seen
    for (const char * environmentFirst : {
             "\n        identity.host = hub_host_playback_guard::hostLabel(\n            hub_host_playback_guard::currentHostName( qgetenv( \"COMPUTERNAME\" ) ) );\n",
             "\n        identity.host = hub_host_playback_guard::hostLabel( QString::fromLocal8Bit( qgetenv( \"COMPUTERNAME\" ) ) );\n" })
    {
        QString reverted = block;
        reverted.replace(call, QString::fromLatin1(environmentFirst));
        ASSERT_FALSE(fromBothNames(reverted));
        QString overwritten = block;
        overwritten.replace(call, call + QString::fromLatin1(environmentFirst).mid(1));
        ASSERT_FALSE(fromBothNames(overwritten));
    }
}

TEST(PlaybackRunIdentityWiring, ALookAssistValueOfAnotherClipIsNeverPrinted)
{
    // Dropping a clip on the window appends it and makes its row active BEFORE Play is stopped (importNewMlv -> addFileToSession, then
    // showFileInEditor), so finish can run with another clip active. The Stop values are taken only when the active clip is the played one.
    const QString source = mainWindowSource();
    const QString block = recordBlock(source);
    const int read = block.indexOf(QStringLiteral("const PlaybackSmokeLookAssistState lookNow = playbackSmokeLookAssistState();"));
    const int gate = block.indexOf(QStringLiteral("        if( lookNow.clip && lookNow.clip == m_playbackSmokeLookAssistAtBegin.clip )\n        {\n"));
    ASSERT_TRUE(read >= 0);
    ASSERT_TRUE(gate > read);
    const QString gated = block.mid(gate, block.indexOf(QStringLiteral("\n        }\n"), gate) - gate);
    for (const char * fact : { "identity.lookAssist = lookNow.on;", "identity.lookAssistLanded = lookNow.landed;",
                               "identity.lookAssistDynamic = lookNow.dynamic;", "identity.lookAssistFlavor =" })
    {
        ASSERT_TRUE(gated.contains(QString::fromLatin1(fact)));
        ASSERT_EQ(1, static_cast<int>(block.count(QString::fromLatin1(fact))));
    }
    // the flavor is the expression gui_smoke.visual_state prints
    const QString flavor = QStringLiteral("m_lastLookAssistDiagnosticsValid && !m_lastLookAssistSafetyFallback\n"
                                          "                  && !m_lookAssistFlavorOutcome.appliedName().isEmpty()\n"
                                          "                  ? m_lookAssistFlavorOutcome.appliedName()\n");
    ASSERT_TRUE(gated.contains(flavor));
    ASSERT_EQ(2, static_cast<int>(source.count(flavor)));
}

TEST(PlaybackRunIdentityWiring, TheLookAssistReaderIsGuarded)
{
    const QString body = slice(mainWindowSource(),
        QStringLiteral("MainWindow::PlaybackSmokeLookAssistState MainWindow::playbackSmokeLookAssistState( void ) const\n"), QStringLiteral("\n}\n"));
    ASSERT_FALSE(body.isEmpty());
    const int refuse = body.indexOf(QStringLiteral("        return state;\n"));
    const int firstRead = body.indexOf(QStringLiteral("ACTIVE_RECEIPT->"));
    ASSERT_TRUE(refuse >= 0);
    ASSERT_TRUE(firstRead > refuse);
    const QString guard = body.left(refuse);
    for (const char * condition : { "!m_fileLoaded", "m_slidersDetachedFromReceipt", "SESSION_CLIP_COUNT <= 0", "SESSION_ACTIVE_CLIP_ROW < 0",
                                    "SESSION_ACTIVE_CLIP_ROW >= SESSION_CLIP_COUNT", "!ACTIVE_RECEIPT",
                                    // an import makes the new row active, pumps events and only then opens it: Space in that pump
                                    // plays the clip still loaded, whose receipt is not the active one
                                    "!loadedClipIsRow( SESSION_ACTIVE_CLIP_ROW )" })
        ASSERT_TRUE(guard.contains(QString::fromLatin1(condition)));
    // the row range is settled before the receipt is read by row
    ASSERT_TRUE(guard.indexOf(QStringLiteral("!ACTIVE_RECEIPT")) > guard.indexOf(QStringLiteral("SESSION_ACTIVE_CLIP_ROW >= SESSION_CLIP_COUNT")));
    ASSERT_TRUE(body.contains(QStringLiteral("ACTIVE_RECEIPT->lookAssistEnabled()\n"
                                             "            && ui->checkBoxLookAssistEnable->isChecked()\n"
                                             "            && !export_receipt::isLookAssistDisabledByEnv() ? 1 : 0;")));
    ASSERT_TRUE(body.contains(QStringLiteral("state.landed = ACTIVE_RECEIPT->lookAssistGradeLanded() ? 1 : 0;")));
    ASSERT_TRUE(body.contains(QStringLiteral("state.dynamic = ACTIVE_RECEIPT->lookAssistDynamic() ? 1 : 0;")));
}

TEST(PlaybackRunIdentityWiring, ThePlayTimeValueIsSetOutsideTheFrameTelemetryCondition)
{
    const QString source = mainWindowSource();
    const QString begin = beginBody(source);
    ASSERT_FALSE(begin.isEmpty());
    // its own statement, right after the timeline flag's one ends: no telemetry flag on it, no if in front of it
    const QString set = QStringLiteral("        && playbackSmokeTimelineTelemetryEnabled();\n"
                                       "    m_playbackSmokeLookAssistAtBegin = playbackSmokeLookAssistState();");
    ASSERT_EQ(1, static_cast<int>(begin.count(set)));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackSmokeLookAssistAtBegin = "))));
    // a restart finishes the earlier session first, so that session still reads its own Play-time value
    ASSERT_TRUE(begin.indexOf(QStringLiteral("finishPlaybackSmokeTelemetry( \"play-restart\" );")) < begin.indexOf(set));
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("    PlaybackSmokeLookAssistState m_playbackSmokeLookAssistAtBegin;")));
}
