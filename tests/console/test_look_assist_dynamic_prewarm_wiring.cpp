// CPU-S1-FS-PLAY-FREEZE-940MS-1 wiring: both prewarm call sites go through the ONE time-sliced cursor
// (dynamic_prewarm::Slicer, unit-tested in test_look_assist_dynamic_prewarm_slice.cpp). MainWindow.cpp needs a full GUI build
// (not linked into console_tests), so this reads the source as text (mirrors test_playback_fps_meter_wiring.cpp). The text is
// read with its comments stripped (adversary r2 pass 3, A7), so a commented-out call or clear can never satisfy a check.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>

namespace
{

// C++ source with // and /* */ comments removed (each replaced by one space; newlines kept). String, character and raw string
// literals are copied as they are, so a "//" inside a literal is not taken for a comment.
QString stripPrewarmWiringComments(const QString & source)
{
    QString out;
    out.reserve(source.size());
    const int n = source.size();
    int i = 0;
    while (i < n) {
        const QChar c = source.at(i);
        const QChar next = (i + 1 < n) ? source.at(i + 1) : QChar();
        if (c == QLatin1Char('/') && next == QLatin1Char('/')) {
            while (i < n && source.at(i) != QLatin1Char('\n')) ++i;
            out += QLatin1Char(' ');
            continue;
        }
        if (c == QLatin1Char('/') && next == QLatin1Char('*')) {
            i += 2;
            while (i < n && !(source.at(i) == QLatin1Char('*') && i + 1 < n && source.at(i + 1) == QLatin1Char('/'))) {
                if (source.at(i) == QLatin1Char('\n')) out += QLatin1Char('\n');
                ++i;
            }
            i = qMin(n, i + 2);
            out += QLatin1Char(' ');
            continue;
        }
        if (c == QLatin1Char('R') && next == QLatin1Char('"')
            && (i == 0 || !(source.at(i - 1).isLetterOrNumber() || source.at(i - 1) == QLatin1Char('_')))) {
            const int open = source.indexOf(QLatin1Char('('), i + 2);
            if (open > 0) {
                const QString closer = QLatin1Char(')') + source.mid(i + 2, open - (i + 2)) + QLatin1Char('"');
                const int close = source.indexOf(closer, open + 1);
                const int end = (close < 0) ? n : close + closer.size();
                out += source.mid(i, end - i);
                i = end;
                continue;
            }
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            const QChar quote = c;
            out += c;
            ++i;
            while (i < n && source.at(i) != quote && source.at(i) != QLatin1Char('\n')) {
                if (source.at(i) == QLatin1Char('\\') && i + 1 < n) {
                    out += source.at(i);
                    ++i;
                }
                out += source.at(i);
                ++i;
            }
            if (i < n) {
                out += source.at(i);
                ++i;
            }
            continue;
        }
        out += c;
        ++i;
    }
    return out;
}

QString readPrewarmWiringFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stripPrewarmWiringComments(stream.readAll());
}

QString prewarmWiringBody(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int next = source.indexOf(nextSignature, at + signature.size());
    if (next <= at) return QString();
    return source.mid(at, next - at);
}

// Any clear of the cache, however it is spelled ((m_dynamicGpuConfigCache).clear(), spaces before the dot).
const QRegularExpression & prewarmCacheClearRe()
{
    static const QRegularExpression re(QStringLiteral(
        "\\bm_dynamicGpuConfigCache\\b[\\s)]*\\.\\s*clear\\s*\\(\\s*\\)\\s*;"));
    return re;
}

const QString kPrewarmSignature =
    QStringLiteral("void MainWindow::prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site site, bool mayStartPass )");

} // namespace

TEST(LookAssistDynamic, PrewarmWiringReadsCodeOnly)
{
    // Adversary r2 pass 3, A7, its literal inputs: a commented-out call and a commented-out clear block are not code; a clear
    // spelled (m_dynamicGpuConfigCache).clear(); is still a clear; a "//" inside a string literal is not a comment.
    const QString commented = stripPrewarmWiringComments(QStringLiteral(
        "a();\n// prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site::SampleComplete, true );\n"
        "/* m_dynamicGpuConfigCache.clear();\n++m_dynamicGpuConfigCacheEpoch; */\n(m_dynamicGpuConfigCache).clear();\n"
        "s = \"http://x\"; t = '\"'; u = R\"d(// kept)d\"; b();\n"));
    ASSERT_FALSE(commented.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve(")));
    ASSERT_FALSE(commented.contains(QStringLiteral("++m_dynamicGpuConfigCacheEpoch")));
    ASSERT_EQ(1, static_cast<int>(commented.count(prewarmCacheClearRe())));
    ASSERT_TRUE(commented.contains(QStringLiteral("\"http://x\"")));
    ASSERT_TRUE(commented.contains(QStringLiteral("R\"d(// kept)d\"")));
    ASSERT_TRUE(commented.contains(QStringLiteral("b();")));
    ASSERT_EQ(6, static_cast<int>(commented.count(QLatin1Char('\n'))));
}

TEST(LookAssistDynamic, PrewarmCallSitesUseTheOneTimeSlicedCursor)
{
    const QString source = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp"));

    // The prewarm body: one Slicer step, budget decided by Play, digest recorded only on completion, and no private whole-clip
    // loop left behind.
    const QString prewarm = prewarmWiringBody(source, kPrewarmSignature,
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_FALSE(prewarm.isEmpty());
    ASSERT_TRUE(prewarm.contains(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom(")));
    ASSERT_TRUE(prewarm.contains(QStringLiteral("m_dynamicGpuConfigCacheEpoch,")));
    // Budgeted only while Play is checked (r2 pass 2, A4), and the deadline runs from the clock started at the top of the
    // prewarm: stepFrom gets callStartMs 0.0 on that clock (r2 pass 3, A1: no first-unit exemption after setup).
    ASSERT_TRUE(prewarm.contains(QStringLiteral("const bool playing = ui->actionPlay->isChecked();")));
    ASSERT_FALSE(prewarm.contains(QStringLiteral("playbackPolicyActive()")));
    const int clockStart = prewarm.indexOf(QStringLiteral("prewarmClock.start();"));
    const int firstEarlyReturn = prewarm.indexOf(QStringLiteral("return;"));
    ASSERT_TRUE(clockStart > 0);
    ASSERT_TRUE(firstEarlyReturn > clockStart);
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "stepFrom\\(\\s*0\\.0,\\s*curveAndBaseDigest,\\s*m_dynamicGpuConfigCacheEpoch,\\s*site,\\s*playing,"))));
    ASSERT_TRUE(prewarm.contains(QStringLiteral("dynamic_prewarm::kSliceBudgetMs,")));
    ASSERT_TRUE(prewarm.contains(QStringLiteral("logDynamicGpuConfigPrewarmPasses( step.endedPasses );")));
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "if\\( step\\.passComplete \\)\\s*\\{\\s*m_dynamicGpuConfigCachePrewarmedDigest = "))));
    ASSERT_EQ(1, static_cast<int>(prewarm.count(QStringLiteral("m_dynamicGpuConfigCachePrewarmedDigest = curveAndBaseDigest"))));
    ASSERT_FALSE(prewarm.contains(QStringLiteral("for( int f = 0;")));

    // Site 1: the sampler completion lambda starts the pass (one slice while playing) before logging sample_complete.
    const QString sampling = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("),
        QStringLiteral("void MainWindow::applyDynamicLookAssistManualOffset("));
    ASSERT_FALSE(sampling.isEmpty());
    const int lambdaCall = sampling.indexOf(
        QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site::SampleComplete, true );"));
    const int sampleComplete = sampling.indexOf(QStringLiteral("look_assist.dynamic.sample_complete"));
    ASSERT_TRUE(lambdaCall > 0);
    ASSERT_TRUE(sampleComplete > lambdaCall);

    // Site 2: drawFrame starts or continues the pass one slice per draw while the playback policy is active (the base site).
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( playbackPolicyActive\\(\\) \\)\\s*\\{\\s*"
        "prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw, true \\);\\s*"
        "dynamicPrewarmContinuedThisDraw = true;"))));

    // Site 2b (r2 pass 1, A2; r2 pass 3, A3): a pass in progress resumes on every other draw, but that site only CONTINUES:
    // mayStartPass=false, so it never starts a pass, never drops the cache and never re-keys the cursor.
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( !dynamicPrewarmContinuedThisDraw && m_dynamicGpuConfigPrewarmSlicer\\.active\\(\\) \\)\\s*\\{\\s*"
        "prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw, false \\);"))));

    // Exactly those call sites (and the definition); no caller is left on a whole-pass entry point.
    ASSERT_EQ(4, static_cast<int>(source.count(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve("))));

    // A3: on a continue-only call the identity test (continues(), stale base included) comes before anything that drops the
    // cache, and failing it ends the pass and returns.
    const int continueOnly = prewarm.indexOf(QRegularExpression(QStringLiteral(
        "if\\( !mayStartPass\\s*&&\\s*\\(\\s*staleBase\\s*\\|\\|\\s*!m_dynamicGpuConfigPrewarmSlicer\\.continues\\( "
        "curveAndBaseDigest, m_dynamicGpuConfigCacheEpoch \\) \\) \\)\\s*\\{\\s*abandonDynamicGpuConfigPrewarmPass\\(\\);\\s*"
        "return;")));
    const QRegularExpressionMatch firstClear = prewarmCacheClearRe().match(prewarm);
    ASSERT_TRUE(continueOnly > 0);
    ASSERT_TRUE(firstClear.hasMatch());
    ASSERT_TRUE(firstClear.capturedStart() > continueOnly);

    // Every early return of the prewarm ends a pass in progress with its done=0 record (r2 pass 1, A4), the continue-only exit
    // included.
    ASSERT_EQ(5, static_cast<int>(prewarm.count(QStringLiteral("abandonDynamicGpuConfigPrewarmPass();"))));

    // The telemetry line keeps the card's shape, and it is written OFF the GUI thread (r2 pass 3, A2): the prewarm call only
    // formats the line and hands it to the one-thread log pool, so a slow log share cannot extend the bounded GUI call.
    ASSERT_TRUE(source.contains(QStringLiteral(
        "\"site=%1 playing=%2 tuples=%3 built=%4 slices=%5 total_ms=%6 max_slice_ms=%7 done=%8\"")));
    const QString logBody = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::logDynamicGpuConfigPrewarmPasses("),
        kPrewarmSignature);
    ASSERT_FALSE(logBody.isEmpty());
    const int poolStart = logBody.indexOf(QStringLiteral("m_dynamicGpuConfigPrewarmLogPool.start("));
    const int logCall = logBody.indexOf(QStringLiteral("logInteractionEvent("));
    ASSERT_TRUE(poolStart > 0);
    ASSERT_TRUE(logCall > poolStart);
    ASSERT_EQ(1, static_cast<int>(logBody.count(QStringLiteral("logInteractionEvent("))));
    ASSERT_TRUE(logBody.contains(QStringLiteral("QStringLiteral(\"look_assist.dynamic.prewarm\")")));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("QStringLiteral(\"look_assist.dynamic.prewarm\")"))));
    const QString header = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QThreadPool m_dynamicGpuConfigPrewarmLogPool;")));
}

TEST(LookAssistDynamic, PrewarmEveryDynamicCacheClearBumpsTheEpoch)
{
    // A clear under a sliced pass must restart its cursor: every clear of the cache bumps the epoch the cursor is keyed on.
    const QStringList files = {QStringLiteral("platform/qt/MainWindow.cpp"), QStringLiteral("platform/qt/MainWindow.h")};
    int clears = 0;
    for (const QString & file : files) {
        const QString source = readPrewarmWiringFile(file);
        QRegularExpressionMatchIterator it = prewarmCacheClearRe().globalMatch(source);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            const QString after = source.mid(m.capturedEnd(), 120);
            ASSERT_TRUE(QRegularExpression(QStringLiteral("^\\s*\\+\\+m_dynamicGpuConfigCacheEpoch;")).match(after).hasMatch());
            ++clears;
        }
        // No other way to empty or replace the cache.
        ASSERT_FALSE(source.contains(QRegularExpression(QStringLiteral("\\bm_dynamicGpuConfigCache\\s*=[^=]"))));
        ASSERT_FALSE(source.contains(QRegularExpression(QStringLiteral("\\bm_dynamicGpuConfigCache[\\s)]*\\.\\s*(swap|erase)\\b"))));
    }
    ASSERT_EQ(5, clears);

    // Adversary A4 (r2): the clears that end the cache's life outside a prewarm call (clip free incl. app close, New Session,
    // receipt reset) also end a pass in progress, so its done=0 record is written even when no further draw comes.
    const QRegularExpression clearAndAbandonRe(QStringLiteral(
        "m_dynamicGpuConfigCache\\.clear\\(\\);\\s*\\+\\+m_dynamicGpuConfigCacheEpoch;\\s*abandonDynamicGpuConfigPrewarmPass\\(\\);"));
    int abandoningClears = 0;
    for (const QString & file : files) {
        QRegularExpressionMatchIterator it = clearAndAbandonRe.globalMatch(readPrewarmWiringFile(file));
        while (it.hasNext()) {
            it.next();
            ++abandoningClears;
        }
    }
    ASSERT_EQ(3, abandoningClears);

    // The prewarm drops a stale-base cache before it keys the pass on the epoch, so its first build cannot clear under it; and
    // while playing that drop is a unit of the call: it starts only before the entry-relative deadline (r2 pass 3, A1), else
    // the call returns without keying anything and the next call drops it.
    const QString source = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString prewarm = prewarmWiringBody(source, kPrewarmSignature,
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_FALSE(prewarm.isEmpty());
    ASSERT_TRUE(prewarm.contains(QStringLiteral(
        "const bool staleBase = !m_dynamicGpuConfigCache.empty() && m_dynamicGpuConfigCache.front().baseConfigGen != baseGen;")));
    const QRegularExpressionMatch gatedDrop = QRegularExpression(QStringLiteral(
        "if\\( staleBase \\)\\s*\\{\\s*if\\( playing && prewarmElapsedMs\\(\\) >= dynamic_prewarm::kSliceBudgetMs \\)\\s*\\{\\s*"
        "return;\\s*\\}\\s*m_dynamicGpuConfigCache\\.clear\\(\\);")).match(prewarm);
    ASSERT_TRUE(gatedDrop.hasMatch());
    const int stepCall = prewarm.indexOf(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom("));
    ASSERT_TRUE(stepCall > gatedDrop.capturedEnd());
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "\\[&prewarmElapsedMs\\]\\(\\) \\{ return prewarmElapsedMs\\(\\); \\}"))));
}
