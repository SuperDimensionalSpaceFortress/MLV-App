// PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: the Keyframed Look Assist sampler runs in a child process by default, and the
// playback smoke says which upload call took the time. These are source-text pins on MainWindow.cpp, main.cpp and
// GpuPreviewProcessing.cpp; the behaviour itself is driven in tests/pipeline/test_look_assist_sampler_process.cpp and
// (the split line) in test_playback_blur_upload_split.cpp.

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>

#include <cstdio>

namespace {

// Comments out, so a comment can neither satisfy nor break a pin. String literals are kept.
QString samplerWiringSource(const QString & relative)
{
    QFile file(repo_file_path(relative));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    const QString text = QString::fromUtf8(file.readAll());
    QString out;
    out.reserve(text.size());
    bool inString = false;
    for (int i = 0; i < text.size(); ++i)
    {
        const QChar c = text.at(i);
        const QChar next = i + 1 < text.size() ? text.at(i + 1) : QChar();
        if (inString)
        {
            out += c;
            if (c == QLatin1Char('\\')) { out += next; ++i; }
            else if (c == QLatin1Char('"') || c == QLatin1Char('\n')) inString = false;
            continue;
        }
        if (c == QLatin1Char('"')) { inString = true; out += c; continue; }
        if (c == QLatin1Char('\'') && i + 2 < text.size())   // a character literal such as '"'
        {
            const int close = text.at(i + 1) == QLatin1Char('\\') ? i + 3 : i + 2;
            if (close < text.size() && text.at(close) == QLatin1Char('\''))
            {
                out += text.mid(i, close - i + 1);
                i = close;
                continue;
            }
        }
        if (c == QLatin1Char('/') && next == QLatin1Char('/'))
        {
            while (i < text.size() && text.at(i) != QLatin1Char('\n')) ++i;
            out += QLatin1Char('\n');
            continue;
        }
        if (c == QLatin1Char('/') && next == QLatin1Char('*'))
        {
            const int end = text.indexOf(QStringLiteral("*/"), i + 2);
            i = end < 0 ? text.size() : end + 1;
            out += QLatin1Char(' ');
            continue;
        }
        out += c;
    }
    return out;
}

// The body of the function whose definition starts with \a signature, up to the closing brace in column 0.
QString samplerWiringBody(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}"), at);
    return end < 0 ? QString() : source.mid(at, end - at);
}

QString startSamplingBody()
{
    return samplerWiringBody(samplerWiringSource(QStringLiteral("platform/qt/MainWindow.cpp")),
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
}

} // namespace

// RED on 0fe7143e: start() gets four arguments there, so every curve is sampled inside the player process.
TEST(LookAssistSamplerProcessWiring, StartGetsAChildSamplerWithNoSmokeCondition)
{
    const QString body = startSamplingBody();
    ASSERT_FALSE(body.isEmpty());

    // The child sampler is built from the clip-open stamp, on every Windows run.
    const QRegularExpressionMatch built = QRegularExpression(QStringLiteral(
        "childSampler\\s*=\\s*DynamicLookAssistProcess::childSampler\\(")).match(body);
    ASSERT_TRUE(built.hasMatch());
    const int startAt = body.indexOf(QStringLiteral("m_dynamicLookAssistSampler.start("));
    ASSERT_TRUE(startAt > built.capturedStart());

    // ... and is the last argument of the one start() call.
    ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("m_dynamicLookAssistSampler.start("))));
    ASSERT_TRUE(QRegularExpression(QStringLiteral("\\},\\s*std::move\\( childSampler \\) \\);\\s*$")).match(body.mid(startAt)).hasMatch());

    // Nothing between the declaration and the assignment but the platform guard: no smoke flag, no other condition.
    const int declared = body.indexOf(QStringLiteral("DynamicLookAssistSampler::IsolatedSampler childSampler;"));
    ASSERT_TRUE(declared > 0 && declared < built.capturedStart());
    const QString between = body.mid(declared, built.capturedStart() - declared);
    ASSERT_FALSE(between.contains(QRegularExpression(QStringLiteral("\\bif\\s*\\("))));
    ASSERT_EQ(1, static_cast<int>(between.count(QLatin1Char('#'))));
    ASSERT_TRUE(between.contains(QStringLiteral("#ifdef Q_OS_WIN")));
    ASSERT_FALSE(body.contains(QStringLiteral("smoke"), Qt::CaseInsensitive));
    // Assigned once: nothing takes the child sampler away again before start().
    ASSERT_EQ(1, static_cast<int>(body.count(QRegularExpression(QStringLiteral("childSampler\\s*=")))));
    ASSERT_FALSE(body.contains(QStringLiteral("childSampler.reset")));
}

// LOOK-ASSIST-SAMPLER-YIELDS-TO-PLAY-1: the child gives way to the Play that this window has. One flag, stored at every toggle of
// Play and nowhere else, and read by the child sampler. What the child then does is driven in test_look_assist_sampler_process.cpp.
TEST(LookAssistSamplerProcessWiring, TheChildSamplerReadsTheFlagThatThePlayToggleStores)
{
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString toggled = samplerWiringBody(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(")).simplified();
    ASSERT_TRUE(toggled.contains(QStringLiteral(
        "m_sessionThumbnailLookAssistWorker.setPaused( checked ); m_playingForLookAssistSampler->store( checked );")));
    ASSERT_TRUE(startSamplingBody().simplified().contains(QStringLiteral(
        "childSampler = DynamicLookAssistProcess::childSampler( m_pMlvObject, job.expectedSourceStamp, "
        "&MainWindow::lookAssistSamplerReceiptXml, DynamicLookAssistProcess::yieldingTo( m_playingForLookAssistSampler ) );")));
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("m_playingForLookAssistSampler"))));
    ASSERT_TRUE(samplerWiringSource(QStringLiteral("platform/qt/MainWindow.h")).contains(QStringLiteral(
        "std::shared_ptr<std::atomic<bool>> m_playingForLookAssistSampler = std::make_shared<std::atomic<bool>>( false );")));
}

// The record names the mode of every delivered result, failures included, before any early return of the completion.
TEST(LookAssistSamplerProcessWiring, TheSamplerRecordIsLoggedAtTheTopOfTheCompletion)
{
    const QString body = startSamplingBody();
    ASSERT_FALSE(body.isEmpty());
    const int lambda = body.indexOf(QStringLiteral("( const DynamicLookAssistSampler::Result &result )"));
    const int record = body.indexOf(QStringLiteral("QStringLiteral(\"look_assist.dynamic.sampler\")"));
    const int firstReturn = body.indexOf(QStringLiteral("return;"), lambda);
    const int prewarm = body.indexOf(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve("));
    ASSERT_TRUE(lambda > 0 && record > lambda);
    ASSERT_TRUE(firstReturn > record && prewarm > record);
    ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("look_assist.dynamic.sampler\""))));
    // the sampler's own curve, before the manual trims are added
    const int trims = body.indexOf(QStringLiteral("look_assist_lifecycle::deliveryCurve("));
    ASSERT_TRUE(trims > record);
    ASSERT_TRUE(body.mid(record, firstReturn - record).contains(QStringLiteral("result.recordFields()")));
}

// The upload keeps its GL calls: the laps are clock reads only. Each call is made inside timeCall(), alone, which reads the clock
// on both sides of it (PlaybackBlurUploadSplit.APauseBetweenTwoCallsBelongsToNeither), so no part holds any other time.
TEST(LookAssistSamplerProcessWiring, TheUploadLapsAddNoGlCall)
{
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/GpuPreviewProcessing.cpp"));
    const QString body = samplerWiringBody(source, QStringLiteral("bool uploadShBlurThroughPbo("));
    ASSERT_FALSE(body.isEmpty());
    // The calls of 0fe7143e: GenBuffers, BindBuffer x4, BufferData, MapBufferRange, UnmapBuffer, TexSubImage2D.
    ASSERT_EQ(9, static_cast<int>(body.count(QStringLiteral("gl->gl"))));
    ASSERT_FALSE(body.contains(QStringLiteral("glGetError")));
    ASSERT_FALSE(body.contains(QStringLiteral("glFinish")));
    ASSERT_FALSE(body.contains(QStringLiteral("glFlush")));
    ASSERT_FALSE(body.contains(QStringLiteral("glFenceSync")));
    // Every call in upload order, each the whole body of its own timed().
    struct TimedCall { const char * call; const char * part; };
    const TimedCall calls[] = {
        {"gl->glGenBuffers(1, &pbo);", "gen_ms"},
        {"gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, set.shadowsHighlightsBlurPbos[ringSlot]);", "bind_ms"},
        {"gl->glBufferData(GL_PIXEL_UNPACK_BUFFER, bytes, nullptr, GL_STREAM_DRAW);", "bufferdata_ms"},
        {"gl->glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, bytes, mapFlags);", "map_ms"},
        {"packRgb16Into(static_cast<uint16_t *>(mapped), blurRgb16, pixelCount);", "pack_ms"},
        {"gl->glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER) == GL_TRUE;", "unmap_ms"},
        {"set.shadowsHighlightsBlur->bind();", "bind_ms"},
        {"gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, blurWidth, blurHeight, GL_RGBA, GL_UNSIGNED_SHORT, nullptr);", "texsub_ms"},
        {"set.shadowsHighlightsBlur->release();", "bind_ms"},
    };
    int at = 0;
    for (const TimedCall & timed : calls)
    {
        const QRegularExpression alone(QStringLiteral("timed\\(&GpuShBlurUploadLaps::%1, \\[&\\] \\{ (\\w+ = )?")
            .arg(QLatin1String(timed.part)) + QRegularExpression::escape(QLatin1String(timed.call)) + QStringLiteral(" \\}\\);"));
        const QRegularExpressionMatch found = alone.match(body, at);
        if (!found.hasMatch()) std::fprintf(stderr, "not alone in its timed(): %s\n", timed.call);
        ASSERT_TRUE(found.hasMatch());
        at = found.capturedEnd();
    }
    // The unbinds are binds too: on success after the release, and on both failures before the return.
    ASSERT_EQ(4, static_cast<int>(body.count(QRegularExpression(QStringLiteral(
        "timed\\(&GpuShBlurUploadLaps::bind_ms, \\[&\\] \\{ gl->glBindBuffer\\(")))));
    ASSERT_EQ(3, static_cast<int>(body.count(QStringLiteral(
        "timed(&GpuShBlurUploadLaps::bind_ms, [&] { gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0); });"))));
    ASSERT_TRUE(QRegularExpression(QStringLiteral(
        "playback_blur_split::timeCall\\(laps \\? &\\(laps->\\*part\\) : nullptr, [^;]*steady_clock::now[^;]*, call\\);"))
        .match(body).hasMatch());
    // blur_upload_ms keeps its span and its one steady assignment.
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral(
        "if ( mode != GpuShBlurUploadSkip && setupTiming ) setupTiming->blur_upload_ms += spanMs() - steadyUploadStartMs;"))));
}

// The client-memory upload has a lap and a route of its own, also when it follows a buffer that failed.
TEST(LookAssistSamplerProcessWiring, TheClientUploadIsTimedAndTheRouteNamed)
{
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/GpuPreviewProcessing.cpp"));
    const QString body = samplerWiringBody(source, QStringLiteral("bool gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture("));
    ASSERT_FALSE(body.isEmpty());
    const int from = body.indexOf(QStringLiteral("if ( !allocatedThisCall )"));
    const int upTo = body.indexOf(QStringLiteral("return true;"), from);
    ASSERT_TRUE(from > 0 && upTo > from);
    const QString steady = body.mid(from, upTo - from);
    ASSERT_EQ(1, static_cast<int>(steady.count(QStringLiteral("->setData("))));
    // In client mode the total starts after the packing, which is then no part of it.
    ASSERT_TRUE(QRegularExpression(QStringLiteral(
        "const bool afterPbo = mode == GpuShBlurUploadPbo;\\s*QByteArray packed;\\s*"
        "playback_blur_split::timeCall\\(setupTiming && afterPbo \\? &setupTiming->blur_laps\\.pack_ms : nullptr, "
        "[^;]*steady_clock::now[^;]*,\\s*\\[&\\] \\{ packed = packRgb16Texture\\([^;]*\\); \\}\\);\\s*"
        "if \\( !afterPbo \\) steadyUploadStartMs = spanMs\\(\\);\\s*"
        "playback_blur_split::timeCall\\(setupTiming \\? &setupTiming->blur_laps\\.client_ms : nullptr, "
        "[^;]*steady_clock::now[^;]*,\\s*\\[&\\] \\{\\s*set\\.shadowsHighlightsBlur->setData\\([^;]*\\);\\s*\\}\\);"))
        .match(steady).hasMatch());
    ASSERT_TRUE(QRegularExpression(QStringLiteral(
        "blur_laps\\.route = uploadedThroughPbo \\? \"pbo\"\\s*: mode == GpuShBlurUploadPbo \\? \"pbo_then_client\" : \"client\";"))
        .match(steady).hasMatch());
}

// Each presenter attempt keeps its own upload, with the sampler's activity read right around it. The attempt that a second
// presenter replaces, and one that showed nothing, are noted as the reported one is.
TEST(LookAssistSamplerProcessWiring, EveryPresenterAttemptNotesItsOwnUpload)
{
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = samplerWiringBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame("));
    ASSERT_FALSE(body.isEmpty());
    const QString before = QStringLiteral("samplerActivityBefore = m_dynamicLookAssistSampler.activity();");
    const QString keep = QStringLiteral("m_lastPresentBlurUpload = playback_blur_split::fromTiming(");
    ASSERT_EQ(5, static_cast<int>(body.count(before)));
    ASSERT_EQ(2, static_cast<int>(body.count(keep)));
    ASSERT_EQ(2, static_cast<int>(body.simplified().count(keep + QStringLiteral(
        " texturePresentSetupTiming, playback_blur_split::samplingDuring( samplerActivityBefore, samplerActivityAfter ) );"))));

    // Read as the statement before each presenter that uploads the blur ...
    for (const char * presenter : {
             "presentedAmazeTexture = GpuDisplayWindow::presentAmazePostWbTextureIfActive(",
             "framePresentedByViewport = notePresentHandOff( GpuDisplayWindow::presentGpuPlaybackReconAmazePostWbTextureIfActive(",
             "framePresentedByViewport = notePresentHandOff( GpuDisplayViewport::presentGpuPlaybackReconAmazePostWbTexture(",
             "framePresentedByViewport = notePresentHandOff( GpuDisplayViewport::presentGpuPlaybackReconTexture(",
             "framePresentedByViewport = notePresentHandOff( GpuDisplayViewport::presentRgb16( ui->graphicsView, m_pGraphicsItem, rgb16DisplaySource," })
    {
        const bool adjacent = body.simplified().contains(before + QLatin1Char(' ') + QLatin1String(presenter));
        if (!adjacent) std::fprintf(stderr, "no activity read right before: %s\n", presenter);
        ASSERT_TRUE(adjacent);
    }
    // ... and after its return in notePresentHandOff (TheHandOffIsStampedBeforeTheActivityIsRead), before any use.
    ASSERT_TRUE(body.simplified().contains(QStringLiteral(
        "framePresentedByViewport = notePresentHandOff( presentedAmazeTexture ); if( gpuWindowPresents ) { noteWindowBlurUpload(")));

    const int window = body.indexOf(QStringLiteral("GpuDisplayWindow::presentGpuPlaybackReconAmazePostWbTextureIfActive("));
    const int firstBefore = body.lastIndexOf(before, window);
    const int viewport = body.indexOf(QStringLiteral("GpuDisplayViewport::presentGpuPlaybackReconAmazePostWbTexture("));
    const int firstKeep = body.indexOf(keep);
    const int saved = body.indexOf(QStringLiteral("const playback_blur_split::Sample replacedBlurUpload = m_lastPresentBlurUpload;"));
    const int retry = body.indexOf(QStringLiteral("GpuDisplayViewport::presentGpuPlaybackReconTexture("));
    const int secondBefore = body.lastIndexOf(before, retry);
    const int secondKeep = body.indexOf(keep, firstKeep + 1);
    const int unreported = body.indexOf(QStringLiteral("m_playbackSlipHistogram.noteUnreportedSetupBlock("));
    const int noteReplaced = body.indexOf(QStringLiteral("noteSteadyBlurUpload( replacedBlurUpload,"));
    ASSERT_TRUE(firstBefore > 0 && window > firstBefore && viewport > window && firstKeep > viewport);
    ASSERT_TRUE(saved > firstKeep && secondBefore > firstKeep && retry > secondBefore && retry > saved && secondKeep > retry);
    ASSERT_TRUE(unreported > firstKeep && noteReplaced > unreported);

    const int nothing = body.indexOf(QStringLiteral("m_presentNothingDropCount.fetch_add("));
    const int nothingUnreported = body.indexOf(QStringLiteral("m_playbackSlipHistogram.noteUnreportedSetupBlock("), nothing);
    const int noteNothing = body.indexOf(QStringLiteral("noteSteadyBlurUpload( m_lastPresentBlurUpload,"), nothing);
    ASSERT_TRUE(nothing > 0 && nothingUnreported > nothing && noteNothing > nothingUnreported);

    // The one place that notes asks the histogram about the setup it was just given.
    const QString note = samplerWiringBody(source, QStringLiteral("void MainWindow::noteSteadyBlurUpload("));
    ASSERT_TRUE(note.contains(QStringLiteral("if( !m_playbackSmokeActive || !m_playbackSlipHistogram.lastPresentSetupSteady() ) return;")));
    ASSERT_TRUE(note.contains(QStringLiteral("m_playbackBlurUploadSplit.note(")));
    const QString presented = samplerWiringBody(source, QStringLiteral("void MainWindow::notePlaybackSmokePresentedFrame("));
    const int reported = presented.indexOf(QStringLiteral("m_playbackSlipHistogram.notePresentSetup("));
    ASSERT_TRUE(reported > 0 && presented.indexOf(QStringLiteral("noteSteadyBlurUpload( m_lastPresentBlurUpload,")) > reported);
}

// The audio is placed by the hand-off stamp, so nothing of this card comes between a presenter's return and that stamp. RED on
// 0491d784, where a thread held at the activity read stamped the hand-off that much too late.
TEST(LookAssistSamplerProcessWiring, TheHandOffIsStampedBeforeTheActivityIsRead)
{
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = samplerWiringBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame(")).simplified();
    ASSERT_TRUE(body.contains(QStringLiteral(
        "( bool presented ) { if( presented ) presentHandOffStageTime = mlv_stage_timing_now(); "
        "samplerActivityAfter = m_dynamicLookAssistSampler.activity(); return presented; };")));
    ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("samplerActivityAfter = "))) - 1);   // the declaration is the other
    // The one route whose presenters are not called inside notePresentHandOff.
    const int presenter = body.indexOf(QStringLiteral("presentedAmazeTexture = GpuDisplayWindow::presentAmazePostWbTextureIfActive("));
    const int stamp = body.indexOf(QStringLiteral("notePresentHandOff( presentedAmazeTexture );"), presenter);
    ASSERT_TRUE(presenter > 0 && stamp > presenter);
    const QString between = body.mid(presenter, stamp - presenter);
    ASSERT_FALSE(between.contains(QStringLiteral("activity()")));
    ASSERT_FALSE(between.contains(QStringLiteral("BlurUpload")));
    // Nor does the tail lookup, during which a sampler could start and look like one that worked during the upload.
    ASSERT_FALSE(between.contains(QStringLiteral("lastPresentTailTimingIfActive")));
    ASSERT_TRUE(body.indexOf(QStringLiteral("lastPresentTailTimingIfActive"), stamp)
                < body.indexOf(QStringLiteral("presentHandOffStageTime = playback_av_sync::presentHandOffStageTime("), stamp));
}

// The GPU window has two more routes that upload the blur. slip_summary does not count their setups, so each hands its upload to
// the line itself. Every call of the upload in a presenter has a timing object, and a route starts with an empty one.
TEST(LookAssistSamplerProcessWiring, EveryPresenterRouteTimesItsBlurUpload)
{
    const QString call = QStringLiteral("gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture(");
    const QRegularExpression timed(QStringLiteral(
        "gpuPreviewProcessingUpdateShadowsHighlightsBlurTexture\\(\\s*m_lutSet, [\\w.]+, \\w+, \\w+, "
        "&(setupTiming|m_lastBlurUploadTiming)\\s*\\)"));
    const QString window = samplerWiringSource(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString viewport = samplerWiringSource(QStringLiteral("platform/qt/GpuDisplayViewport.cpp"));
    ASSERT_EQ(3, static_cast<int>(window.count(call)));
    ASSERT_EQ(3, static_cast<int>(window.count(timed)));
    ASSERT_EQ(1, static_cast<int>(viewport.count(call)));
    ASSERT_EQ(1, static_cast<int>(viewport.count(timed)));
    const QString clear = QStringLiteral("m_lastBlurUploadTiming = GpuPresentSetupTiming();");
    for (const char * route : {"bool GpuDisplayWindow::setPresentedAmazePostWbTexture(", "bool GpuDisplayWindow::setPresentedRgb16("})
    {
        const QString body = samplerWiringBody(window, QLatin1String(route));
        const int cleared = body.indexOf(clear);
        const int firstReturn = body.indexOf(QStringLiteral("return false;"));
        ASSERT_TRUE(cleared > 0 && firstReturn > cleared && body.indexOf(call) > cleared);
    }
    // A present that ends the window after its upload leaves the timing for the one read that follows.
    const QString lost = samplerWiringBody(window, QStringLiteral("bool GpuDisplayWindow::presentRgb16IfActive(")).simplified();
    ASSERT_TRUE(lost.contains(QStringLiteral("if ( !ok && win->shouldFailClosedToCpuView() ) { "
        "g_lostWindowBlurUpload = win->m_lastBlurUploadTiming; g_activeWindow.store(nullptr")));
    ASSERT_TRUE(lost.indexOf(QStringLiteral("g_lostWindowBlurUpload = GpuPresentSetupTiming();")) < lost.indexOf(QStringLiteral("return")));
    ASSERT_TRUE(window.contains(QStringLiteral(
        "return win ? win->m_lastBlurUploadTiming : std::exchange(g_lostWindowBlurUpload, GpuPresentSetupTiming());")));
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString present = samplerWiringBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame(")).simplified();
    const QString note = QStringLiteral(
        "noteWindowBlurUpload( playback_blur_split::samplingDuring( samplerActivityBefore, samplerActivityAfter ), "
        "static_cast<int>( display_frame ) );");
    ASSERT_EQ(2, static_cast<int>(present.count(note)));
    // The RGB16 route reaches the window only in a hybrid OpenGL session; in any other the timing is another route's.
    ASSERT_TRUE(present.contains(QStringLiteral("QSize( sceneWidth, sceneHeight ) ) ); if( hybridOpenGlActive ) ") + note));
    const QString body = samplerWiringBody(source, QStringLiteral("void MainWindow::noteWindowBlurUpload(")).simplified();
    ASSERT_TRUE(body.contains(QStringLiteral(
        "if( !m_playbackSmokeActive ) return; playback_blur_split::Sample sample = playback_blur_split::fromTiming( "
        "GpuDisplayWindow::lastBlurUploadTimingIfActive(), sampling ); sample.frame = displayFrame; "
        "m_playbackBlurUploadSplit.noteUncounted( sample, playback_slip::kPresentSetupStartupSamples );")));
}

// The split line is printed once per smoke session, LIGHT runs included, and leaves slip_summary alone.
TEST(LookAssistSamplerProcessWiring, TheSplitLineIsPrintedAtTheEndOfEverySmokeSession)
{
    const QString source = samplerWiringSource(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(source.isEmpty());
    const QString print = QStringLiteral("qInfo().noquote() << m_playbackBlurUploadSplit.line(");
    ASSERT_EQ(1, static_cast<int>(source.count(print)));
    const int printAt = source.indexOf(print);
    const int slipAt = source.indexOf(QStringLiteral("playback_smoke.slip_summary session=%1"));
    ASSERT_TRUE(slipAt > 0 && printAt > slipAt);
    // Same LIGHT block as slip_summary: no frame-log or field-log gate opens between the two.
    const QString between = source.mid(slipAt, printAt - slipAt);
    ASSERT_FALSE(between.contains(QStringLiteral("perfFieldLogEnabled()")));
    ASSERT_FALSE(between.contains(QStringLiteral("m_playbackSmokeFrameLogEnabled")));
    ASSERT_FALSE(between.contains(QStringLiteral("blur_upload_split")));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackBlurUploadSplit.reset();"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackBlurUploadSplit.note("))));
}
