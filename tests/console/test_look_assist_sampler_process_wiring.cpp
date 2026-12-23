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
    const int trims = body.indexOf(QStringLiteral("landedCurve.applyManualOffset("));
    ASSERT_TRUE(trims > record);
    ASSERT_TRUE(body.mid(record, firstReturn - record).contains(QStringLiteral("result.recordFields()")));
}

// The upload keeps its GL calls: the laps are clock reads only. Each lap follows its own call at once, and what came before
// that call is taken by another lap or by lap(nullptr), so no named part holds another call's time.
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
    // Every timed call in upload order: "call, then its lap" and nothing between.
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
    };
    int at = 0;
    for (const TimedCall & timed : calls)
    {
        const QRegularExpression pair(QRegularExpression::escape(QLatin1String(timed.call))
            + QStringLiteral("\\s*lap\\(&GpuShBlurUploadLaps::%1\\);").arg(QLatin1String(timed.part)));
        const QRegularExpressionMatch found = pair.match(body, at);
        if (!found.hasMatch()) std::fprintf(stderr, "no lap right after: %s\n", timed.call);
        ASSERT_TRUE(found.hasMatch());
        at = found.capturedEnd();
    }
    // The unbinds are binds too: on success after the release, and on both failures before the return.
    ASSERT_EQ(3, static_cast<int>(body.count(QRegularExpression(QStringLiteral(
        "gl->glBindBuffer\\(GL_PIXEL_UNPACK_BUFFER, 0\\);\\s*lap\\(&GpuShBlurUploadLaps::bind_ms\\);")))));
    // The lookups before the first call, and a slot that already has its buffer, are charged to no part.
    ASSERT_EQ(2, static_cast<int>(body.count(QStringLiteral("lap(nullptr);"))));
    ASSERT_TRUE(QRegularExpression(QStringLiteral("lap\\(nullptr\\);\\s*gl->glGenBuffers")).match(body).hasMatch());
    ASSERT_TRUE(QRegularExpression(QStringLiteral(
        "lap\\(nullptr\\);\\s*gl->glBindBuffer\\(GL_PIXEL_UNPACK_BUFFER, set\\.")).match(body).hasMatch());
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
    ASSERT_TRUE(QRegularExpression(QStringLiteral(
        "const double clientStartMs = spanMs\\(\\);[^;]*steadyUploadStartMs = clientStartMs;\\s*"
        "else if \\( setupTiming \\) setupTiming->blur_laps\\.pack_ms \\+= clientStartMs - packStartMs;\\s*"
        "set\\.shadowsHighlightsBlur->setData\\([^;]*\\);\\s*"
        "if \\( setupTiming \\) setupTiming->blur_laps\\.client_ms \\+= spanMs\\(\\) - clientStartMs;")).match(steady).hasMatch());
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
    ASSERT_EQ(2, static_cast<int>(body.count(before)));
    ASSERT_EQ(2, static_cast<int>(body.count(keep)));
    ASSERT_EQ(2, static_cast<int>(body.count(QStringLiteral(
        "playback_blur_split::samplingDuring( samplerActivityBefore, m_dynamicLookAssistSampler.activity() )"))));

    const int firstBefore = body.indexOf(before);
    const int window = body.indexOf(QStringLiteral("GpuDisplayWindow::presentGpuPlaybackReconAmazePostWbTextureIfActive("));
    const int viewport = body.indexOf(QStringLiteral("GpuDisplayViewport::presentGpuPlaybackReconAmazePostWbTexture("));
    const int firstKeep = body.indexOf(keep);
    const int saved = body.indexOf(QStringLiteral("const playback_blur_split::Sample replacedBlurUpload = m_lastPresentBlurUpload;"));
    const int secondBefore = body.indexOf(before, firstBefore + 1);
    const int retry = body.indexOf(QStringLiteral("GpuDisplayViewport::presentGpuPlaybackReconTexture("));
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
