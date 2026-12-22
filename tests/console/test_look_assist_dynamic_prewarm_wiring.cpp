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

#include <cstdint>

namespace
{

// C++ source with // and /* */ comments removed (each replaced by one space; newlines kept). String, character and raw string
// literals are copied as they are, so a "//" inside a literal is not taken for a comment; blankLiterals=true then replaces
// every character between a literal's delimiters with a space (same length), so code text quoted in a literal is not code either
// (adversary r2 pass 4, A7). Both views have the same length and offsets.
QString stripPrewarmWiringComments(const QString & source, bool blankLiterals);

QString blankLiteralBody(const QString & literal, int openLen, int closeLen)
{
    QString out = literal;
    for (int k = openLen; k < out.size() - closeLen; ++k) {
        if (out.at(k) != QLatin1Char('\n')) out[k] = QLatin1Char(' ');
    }
    return out;
}

QString stripPrewarmWiringComments(const QString & source)
{
    return stripPrewarmWiringComments(source, false);
}

QString stripPrewarmWiringComments(const QString & source, bool blankLiterals)
{
    QString out;
    out.reserve(source.size());
    const int n = source.size();
    int i = 0;
    while (i < n) {
        const QChar c = source.at(i);
        const QChar next = (i + 1 < n) ? source.at(i + 1) : QChar();
        if (c == QLatin1Char('/') && next == QLatin1Char('/')) {
            // A backslash that ends a line splices the next line into the comment (translation phase 2; GCC also allows spaces or
            // tabs between the backslash and the newline). Each spliced newline is kept, so line numbers stay put (adversary r3
            // pass on 5c750690, A1).
            const int start = i;
            i += 2;
            while (i < n) {
                if (source.at(i) == QLatin1Char('\n')) {
                    int k = i - 1;
                    while (k > start + 1 && (source.at(k) == QLatin1Char(' ') || source.at(k) == QLatin1Char('\t')
                                             || source.at(k) == QLatin1Char('\r'))) --k;
                    if (k <= start + 1 || source.at(k) != QLatin1Char('\\')) break;
                    out += QLatin1Char('\n');
                }
                ++i;
            }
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
                const QString literal = source.mid(i, end - i);
                const int closeLen = (close < 0) ? 0 : closer.size();
                out += blankLiterals ? blankLiteralBody(literal, open + 1 - i, closeLen) : literal;
                i = end;
                continue;
            }
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            const QChar quote = c;
            const int start = i;
            ++i;
            while (i < n && source.at(i) != quote && source.at(i) != QLatin1Char('\n')) {
                if (source.at(i) == QLatin1Char('\\') && i + 1 < n) ++i;
                ++i;
            }
            const bool closed = i < n && source.at(i) == quote;
            if (closed) ++i;
            const QString literal = source.mid(start, i - start);
            out += blankLiterals ? blankLiteralBody(literal, 1, closed ? 1 : 0) : literal;
            continue;
        }
        out += c;
        ++i;
    }
    return out;
}

QString readPrewarmWiringRaw(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

// Code only: comments stripped, literal bodies blanked. Every structural check (calls, clears, conditions) reads this view.
QString readPrewarmWiringFile(const QString & relativePath)
{
    return stripPrewarmWiringComments(readPrewarmWiringRaw(relativePath), true);
}

// Comments stripped, literals kept: only for checks ON a literal (event names, the telemetry format), at the same offsets.
QString readPrewarmWiringLiterals(const QString & relativePath)
{
    return stripPrewarmWiringComments(readPrewarmWiringRaw(relativePath), false);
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

    // Adversary r2 pass 4, A7, its literal input: a call quoted in a string literal is not a call in the code view; the literal
    // view keeps it, at the same offsets.
    const QString quoted = QStringLiteral(
        "x();\n(void) \"prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site::SampleComplete, true );\";\n"
        "c = '\\''; r = R\"q(m_dynamicGpuConfigCache.clear();)q\"; y();\n");
    const QString code = stripPrewarmWiringComments(quoted, true);
    const QString literals = stripPrewarmWiringComments(quoted, false);
    ASSERT_FALSE(code.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve(")));
    ASSERT_EQ(0, static_cast<int>(code.count(prewarmCacheClearRe())));
    ASSERT_TRUE(code.contains(QStringLiteral("x();")));
    ASSERT_TRUE(code.contains(QStringLiteral("y();")));
    ASSERT_TRUE(literals.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve(")));
    ASSERT_EQ(literals.size(), code.size());
    ASSERT_EQ(literals.indexOf(QStringLiteral("y();")), code.indexOf(QStringLiteral("y();")));
}

TEST(LookAssistDynamic, PrewarmWiringLineCommentSpliceIsAComment)
{
    // Adversary r3 pass on 5c750690, A1, its literal input: "// disabled \" and a newline right before the sampler call. Line
    // splicing (translation phase 2) joins the next line to the comment, so the call is commented out and must not be code.
    const QString spliced = QStringLiteral(
        "a();\n// disabled \\\nprewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site::SampleComplete, true );\nb();\n");
    const QString code = stripPrewarmWiringComments(spliced, true);
    ASSERT_FALSE(code.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve(")));
    ASSERT_TRUE(code.contains(QStringLiteral("a();")));
    ASSERT_TRUE(code.contains(QStringLiteral("b();")));
    ASSERT_EQ(4, static_cast<int>(code.count(QLatin1Char('\n'))));
    ASSERT_EQ(code.size(), stripPrewarmWiringComments(spliced, false).size());

    // GCC also splices when only spaces or tabs follow the backslash; a chain of splices continues the comment; a backslash that
    // is not the last character of its line splices nothing.
    const QString variants = QStringLiteral(
        "// one \\ \t\nc1();\n// two \\\nc2(); \\\nc3();\nk1();\n// path C:\\dir\\x y\nk2();\n// \\\n\nk3();\n");
    const QString v = stripPrewarmWiringComments(variants, true);
    ASSERT_FALSE(v.contains(QStringLiteral("c1();")));
    ASSERT_FALSE(v.contains(QStringLiteral("c2();")));
    ASSERT_FALSE(v.contains(QStringLiteral("c3();")));
    ASSERT_TRUE(v.contains(QStringLiteral("k1();")));
    ASSERT_TRUE(v.contains(QStringLiteral("k2();")));
    ASSERT_TRUE(v.contains(QStringLiteral("k3();")));
    ASSERT_EQ(static_cast<int>(variants.count(QLatin1Char('\n'))), static_cast<int>(v.count(QLatin1Char('\n'))));
}

TEST(LookAssistDynamic, PrewarmWiringStripperMatchesAConstructedOracleOnGeneratedSources)
{
    // Property test (FIX-ROUND-CLASS-SWEEP-1 item 4, a lexer defect): generated sources built from segments whose kind is known
    // by construction. The oracle is the construction: every kN token is code (exactly once in the code view), every cN token is
    // inside a comment (absent from both views), every lN token is inside a string literal (absent from the code view, once in
    // the literal view). Segments cover line comments with 0-3 splices (with and without spaces after the backslash), a
    // mid-line backslash, block comments, string literals holding comment openers and an escaped quote, and a '\\' literal.
    // Both views keep every newline and have the same length.
    uint32_t state = 0x9E3779B9u;
    const auto rnd = [&state]( uint32_t m ) {
        state = state * 1664525u + 1013904223u;
        return ( state >> 8 ) % m;
    };
    int id = 0;
    for (int program = 0; program < 3000; ++program) {
        QString src;
        QStringList codeTokens;
        QStringList commentTokens;
        QStringList literalTokens;
        const auto tok = [&id]( char kind ) {
            return QString(QChar::fromLatin1(kind)) + QString::number(++id) + QStringLiteral("_();");
        };
        const int segments = 1 + static_cast<int>(rnd(10));
        for (int s = 0; s < segments; ++s) {
            switch (rnd(6)) {
            case 0: {
                const QString k = tok('k');
                codeTokens << k;
                src += k + QLatin1Char('\n');
                break;
            }
            case 1: {
                const QString c = tok('c');
                commentTokens << c;
                src += QStringLiteral("// ") + c;
                const int splices = static_cast<int>(rnd(4));
                for (int j = 0; j < splices; ++j) {
                    const QString cj = tok('c');
                    commentTokens << cj;
                    src += QStringLiteral(" \\") + (rnd(2) ? QStringLiteral(" \t") : QString()) + QLatin1Char('\n') + cj;
                }
                src += QLatin1Char('\n');
                break;
            }
            case 2: {
                const QString c = tok('c');
                const QString k = tok('k');
                commentTokens << c;
                codeTokens << k;
                src += QStringLiteral("// ") + c + QStringLiteral(" a\\b\n") + k + QLatin1Char('\n');
                break;
            }
            case 3: {
                const QString c1 = tok('c');
                const QString c2 = tok('c');
                const QString k = tok('k');
                commentTokens << c1 << c2;
                codeTokens << k;
                src += QStringLiteral("/* ") + c1 + QStringLiteral(" \\\n") + c2 + QStringLiteral(" */ ") + k + QLatin1Char('\n');
                break;
            }
            case 4: {
                const QString l = tok('l');
                const QString k = tok('k');
                literalTokens << l;
                codeTokens << k;
                src += QStringLiteral("s = \"// ") + l + QStringLiteral(" /* \\\" \"; ") + k + QLatin1Char('\n');
                break;
            }
            default: {
                const QString k = tok('k');
                codeTokens << k;
                src += QStringLiteral("c = '\\\\'; ") + k + QLatin1Char('\n');
                break;
            }
            }
        }
        const QString code = stripPrewarmWiringComments(src, true);
        const QString literals = stripPrewarmWiringComments(src, false);
        ASSERT_EQ(code.size(), literals.size());
        ASSERT_EQ(static_cast<int>(src.count(QLatin1Char('\n'))), static_cast<int>(code.count(QLatin1Char('\n'))));
        for (const QString & k : codeTokens) ASSERT_EQ(1, static_cast<int>(code.count(k)));
        for (const QString & c : commentTokens) {
            ASSERT_FALSE(code.contains(c));
            ASSERT_FALSE(literals.contains(c));
        }
        for (const QString & l : literalTokens) {
            ASSERT_FALSE(code.contains(l));
            ASSERT_EQ(1, static_cast<int>(literals.count(l)));
        }
    }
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
    // r2 pass 4, A1 and r5 pass on afae30e5, A1: a base config that is not enabled keys the cache on the preview-invalidation
    // generation. A frame-changed draw moves it, internal playback advances do not. No blanket gate: a disabled base walks like
    // an enabled one, and only a cache keyed on an older generation defers the start (dynamic_prewarm::staleBaseAction gets
    // baseCfg.enabled; its behaviour is pinned in test_look_assist_dynamic_prewarm_slice.cpp).
    ASSERT_FALSE(prewarm.contains(QRegularExpression(QStringLiteral("if\\(\\s*!baseCfg\\.enabled\\s*\\)"))));
    ASSERT_FALSE(prewarm.contains(QRegularExpression(QStringLiteral("if\\(\\s*!baseEnabled\\s*\\)"))));
    ASSERT_EQ(1, static_cast<int>(prewarm.count(QStringLiteral("baseCfg.enabled"))));
    // r8 pass on cb6c68b5, A1: gpuPreviewProcessingConfigForCurrentSettings returns the config BY VALUE. Bound to a const
    // reference, that copy lived to the function's end, after the slice's last clock sample, and it can be the last owner of a
    // config a build in the slice replaced (m_gpuPreviewProcessingConfigCache), so its free ran outside the bound. The copy is
    // now a block-scoped value that dies before setupMs is sampled: its free is setup, counted against the budget. No name of it
    // is left after that block, and no reference binds that call's result anywhere in the prewarm.
    ASSERT_FALSE(prewarm.contains(QRegularExpression(QStringLiteral(
        "const\\s+GpuPreviewProcessingConfig\\s*&\\s*\\w+\\s*=\\s*gpuPreviewProcessingConfigForCurrentSettings\\("))));
    const QRegularExpressionMatch baseBlock = QRegularExpression(QStringLiteral(
        "uint64_t baseGen = 0;\\s*bool baseEnabled = false;\\s*\\{\\s*"
        "const GpuPreviewProcessingConfig baseCfg = gpuPreviewProcessingConfigForCurrentSettings\\( nullptr \\);\\s*"
        "baseGen = computeDynamicBaseConfigDigest\\(\\s*baseCfg, m_pProcessingObject, m_gpuPreviewProcessingConfigCacheGeneration,\\s*"
        "m_gradientMaskRevision \\);\\s*"
        "baseEnabled = baseCfg\\.enabled;\\s*\\}")).match(prewarm);
    ASSERT_TRUE(baseBlock.hasMatch());
    ASSERT_EQ(1, static_cast<int>(prewarm.count(QStringLiteral("gpuPreviewProcessingConfigForCurrentSettings("))));
    ASSERT_EQ(-1, prewarm.indexOf(QRegularExpression(QStringLiteral("\\bbaseCfg\\b")), baseBlock.capturedEnd()));
    ASSERT_TRUE(baseBlock.capturedEnd() < prewarm.indexOf(QStringLiteral("const double setupMs = prewarmElapsedMs();")));
    // Its sibling sweep: the three lambdas handed to stepFrom become std::function temporaries that die after the last sample.
    // They capture one pointer or one reference each, the shapes PrewarmStepCallbacksAreStoredInPlace proves are held in place
    // (no heap block to free).
    const int stepCallStart = prewarm.indexOf(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom("));
    const int stepCallEnd = prewarm.indexOf(QStringLiteral("if( step.passComplete )"));
    ASSERT_TRUE(stepCallStart > 0);
    ASSERT_TRUE(stepCallEnd > stepCallStart);
    const QString stepCall = prewarm.mid(stepCallStart, stepCallEnd - stepCallStart);
    QStringList stepCaptures;
    QRegularExpressionMatchIterator captureIt =
        QRegularExpression(QStringLiteral("\\[([^\\]]*)\\]\\s*\\(")).globalMatch(stepCall);
    while (captureIt.hasNext()) stepCaptures << captureIt.next().captured(1).trimmed();
    ASSERT_EQ(3, static_cast<int>(stepCaptures.size()));
    ASSERT_TRUE(stepCaptures.at(0) == QStringLiteral("this"));
    ASSERT_TRUE(stepCaptures.at(1) == QStringLiteral("this"));
    ASSERT_TRUE(stepCaptures.at(2) == QStringLiteral("&prewarmElapsedMs"));
    // r7 pass on 675a9352, A4: the generation held when a start was already deferred for this identity (keysDeferredStart),
    // and staleBaseAction then drops and walks without waiting for a render lookup.
    const QRegularExpressionMatch staleAction = QRegularExpression(QStringLiteral(
        "const double setupMs = prewarmElapsedMs\\(\\);\\s*"
        "const dynamic_prewarm::StaleBaseAction staleAction = dynamic_prewarm::staleBaseAction\\(\\s*"
        "staleBase, baseEnabled, playing, setupMs, dynamic_prewarm::kSliceBudgetMs, keysDeferredStart \\);")).match(prewarm);
    ASSERT_TRUE(staleAction.hasMatch());
    ASSERT_TRUE(staleAction.capturedStart() > prewarm.indexOf(QStringLiteral("const bool staleBase")));
    ASSERT_TRUE(staleAction.capturedStart() > prewarm.indexOf(QStringLiteral("const bool playing = ui->actionPlay->isChecked();")));
    ASSERT_TRUE(staleAction.capturedStart() > prewarm.indexOf(QStringLiteral("const bool keysDeferredStart")));
    // r7 pass on 675a9352, A2: the digest store, then the record's append, after the slice's completion unit.
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r2: the digest is stored there only when no build of the pass is left on the worker;
    // otherwise the pass waits for the installs (InstallWait, settled by installDynamicGpuConfigBuilds).
    // r4 (adversary pass 4 on dc4fae50, A2): that count runs after the slice's last clock sample, so while playing it only tries
    // the queue mutex (tryOutstanding); a busy mutex counts as builds outstanding. Not playing it may wait (outstanding).
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "if\\( step\\.passComplete \\)\\s*\\{\\s*size_t left = 1;\\s*"
        // r11 (adversary pass on 4208d8ba, A2): only the builds above the stamp base of the pass keyed last are the pass's own.
        "const uint64_t passBase = m_dynamicGpuConfigPrewarmStart\\.passBase\\(\\);\\s*"
        "if\\( playing \\)\\s*\\{\\s*if\\( !m_dynamicGpuConfigBuildQueue\\.tryOutstanding\\( baseGen, m_dynamicGpuConfigCacheEpoch, left, passBase \\) \\) left = 1;\\s*\\}\\s*"
        "else\\s*\\{\\s*left = m_dynamicGpuConfigBuildQueue\\.outstanding\\( baseGen, m_dynamicGpuConfigCacheEpoch, passBase \\);\\s*\\}\\s*"
        // r8 (adversary pass on 2e2afb24, A1): nor when a build of the pass was lost (its clone failed).
        "if\\( left == 0 && !m_dynamicGpuConfigInstallWait\\.lost\\( baseGen, m_dynamicGpuConfigCacheEpoch \\) \\)\\s*\\{\\s*"
        "m_dynamicGpuConfigCachePrewarmedDigest = [^;]*;\\s*\\}\\s*"
        "else\\s*\\{\\s*m_dynamicGpuConfigInstallWait\\.begin\\([^;]*\\);\\s*\\}\\s*\\}\\s*"
        "logDynamicGpuConfigPrewarmPasses\\( step\\.endedPasses \\);"))));
    ASSERT_EQ(1, static_cast<int>(prewarm.count(QStringLiteral(".outstanding("))));
    ASSERT_EQ(1, static_cast<int>(prewarm.count(QStringLiteral("m_dynamicGpuConfigCachePrewarmedDigest = curveAndBaseDigest"))));
    ASSERT_FALSE(prewarm.contains(QStringLiteral("for( int f = 0;")));

    // Site 1: the sampler completion lambda starts the pass (one slice while playing) before logging sample_complete.
    const QString sampling = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("),
        QStringLiteral("void MainWindow::applyDynamicLookAssistManualOffset("));
    ASSERT_FALSE(sampling.isEmpty());
    const QString samplingLiterals = prewarmWiringBody(readPrewarmWiringLiterals(QStringLiteral("platform/qt/MainWindow.cpp")),
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("),
        QStringLiteral("void MainWindow::applyDynamicLookAssistManualOffset("));
    ASSERT_EQ(sampling.size(), samplingLiterals.size());
    const int lambdaCall = sampling.indexOf(
        QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve( dynamic_prewarm::Site::SampleComplete, true );"));
    const int sampleComplete = samplingLiterals.indexOf(QStringLiteral("look_assist.dynamic.sample_complete"));
    ASSERT_TRUE(lambdaCall > 0);
    ASSERT_TRUE(sampleComplete > lambdaCall);

    // Site 2: drawFrame starts or continues the pass one slice per draw while the playback policy is active (the base site).
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( playbackPolicyActive\\(\\) \\)\\s*\\{\\s*"
        "prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw, true \\);\\s*"
        "dynamicPrewarmContinuedThisDraw = true;"))));

    // Site 2b (r2 pass 1, A2; r2 pass 3, A3): a pass in progress resumes on every other draw, but that site only CONTINUES:
    // mayStartPass=false, so it never starts a pass of its own. It also carries on a start a start-capable call deferred
    // (r6 pass on ddc974af, A1), keyed only under that same identity.
    // r4 (adversary pass 4 on dc4fae50, A1): not playing, a completed walk waiting for its worker installs, or a pass a
    // not-playing install ended and granted a re-walk, is carried on there too (the Stop redraw re-walks it).
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( !dynamicPrewarmContinuedThisDraw\\s*"
        "&& \\( m_dynamicGpuConfigPrewarmSlicer\\.active\\(\\) \\|\\| m_dynamicGpuConfigPrewarmSlicer\\.deferred\\(\\)\\s*"
        "\\|\\| \\( !ui->actionPlay->isChecked\\(\\)\\s*"
        "&& \\( m_dynamicGpuConfigInstallWait\\.active\\(\\) \\|\\| m_dynamicGpuConfigRewalkDigest != 0 \\) \\) \\) \\)\\s*\\{\\s*"
        "prewarmDynamicGpuConfigCacheForActiveCurve\\( dynamic_prewarm::Site::Draw, false \\);"))));

    // Exactly those call sites (and the definition); no caller is left on a whole-pass entry point.
    ASSERT_EQ(4, static_cast<int>(source.count(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve("))));

    // A3: on a continue-only call the identity test (continues(), stale base included) comes before anything that drops the
    // cache, and failing it ends the pass and returns. The one exception is a start deferred for this exact identity
    // (deferredFor; r6 pass on ddc974af, A1).
    ASSERT_TRUE(prewarm.contains(QStringLiteral(
        "const bool keysDeferredStart = m_dynamicGpuConfigPrewarmSlicer.deferredFor( curveAndBaseDigest );")));
    // r4 (adversary pass 4 on dc4fae50, A1): a pass the not-playing install ended because it handed builds to the worker is
    // re-walked by the next call of its identity, a continue-only Stop redraw included; the grant is used once.
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "const bool rewalkGranted = m_dynamicGpuConfigRewalkDigest != 0\\s*"
        "&& m_dynamicGpuConfigRewalkDigest == \\( curveAndBaseDigest != 0 \\? curveAndBaseDigest : 1ULL \\);"))));
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "\\{\\s*abandonDynamicGpuConfigPrewarmPass\\(\\);\\s*return;\\s*\\}\\s*"
        "m_dynamicGpuConfigRewalkDigest = 0;"))));
    ASSERT_EQ(1, static_cast<int>(prewarm.count(QStringLiteral("m_dynamicGpuConfigRewalkDigest = 0;"))));
    ASSERT_TRUE(prewarm.indexOf(QStringLiteral("const bool rewalkGranted"))
                > prewarm.indexOf(QStringLiteral("installDynamicGpuConfigBuilds( baseGen, prewarmElapsedMs );")));
    const int continueOnly = prewarm.indexOf(QRegularExpression(QStringLiteral(
        "if\\( !mayStartPass && !keysDeferredStart && !rewalkGranted\\s*"
        "&& \\( staleBase \\|\\| !m_dynamicGpuConfigPrewarmSlicer\\.continues\\( "
        "curveAndBaseDigest, m_dynamicGpuConfigCacheEpoch \\) \\) \\)\\s*\\{\\s*abandonDynamicGpuConfigPrewarmPass\\(\\);\\s*"
        "return;")));
    const QRegularExpressionMatch firstClear = prewarmCacheClearRe().match(prewarm);
    ASSERT_TRUE(continueOnly > 0);
    ASSERT_TRUE(firstClear.hasMatch());
    ASSERT_TRUE(firstClear.capturedStart() > continueOnly);

    // Every early return of the prewarm ends a pass in progress with its done=0 record (r2 pass 1, A4), the continue-only exit
    // included. The deferring exit (r5 pass on afae30e5, A2) ends the cursor too, but keeps the walk stamps it reserves for the
    // call that keys the pass, so it does not call abandonDynamicGpuConfigPrewarmPass (which drops them): Slicer::deferStart
    // ends the cursor and records this call as the start of the deferred pass (r6 pass on ddc974af, A2).
    ASSERT_EQ(5, static_cast<int>(prewarm.count(QStringLiteral("abandonDynamicGpuConfigPrewarmPass();"))));
    ASSERT_EQ(6, static_cast<int>(prewarm.count(QStringLiteral("return;"))));
    const QRegularExpressionMatch deferExit = QRegularExpression(QStringLiteral(
        "if\\( staleAction == dynamic_prewarm::StaleBaseAction::Defer \\)\\s*\\{\\s*"
        "logDynamicGpuConfigPrewarmPasses\\( m_dynamicGpuConfigPrewarmSlicer\\.deferStart\\( curveAndBaseDigest, site, playing \\) \\);\\s*"
        "m_dynamicGpuConfigPrewarmStart\\.reserveAhead\\( curveAndBaseDigest, m_dynamicGpuConfigCacheUseCounter, maxPrewarm \\);\\s*"
        // r6 pass on 56c638c9, A3: the call's time is read after everything it does, just before it returns.
        "m_dynamicGpuConfigPrewarmSlicer\\.chargeDeferredCall\\( prewarmElapsedMs\\(\\) \\);\\s*"
        "return;\\s*\\}")).match(prewarm);
    ASSERT_TRUE(deferExit.hasMatch());
    ASSERT_TRUE(readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h")).contains(QRegularExpression(QStringLiteral(
        "void abandonDynamicGpuConfigPrewarmPass\\( void \\)\\s*\\{\\s*"
        "logDynamicGpuConfigPrewarmPasses\\( m_dynamicGpuConfigPrewarmSlicer\\.reset\\(\\) \\);\\s*"
        "m_dynamicGpuConfigPrewarmStart\\.drop\\(\\);\\s*"
        // r4 (pass 4 on dc4fae50, A1): an abandon also clears a re-walk grant.
        "m_dynamicGpuConfigRewalkDigest = 0;\\s*\\}"))));

    // The telemetry line keeps the card's shape. While Play is checked no record is written at all inside the bounded call
    // (r2 pass 3, A2 and pass 4, A2: neither a synchronous append nor a worker holding the sink's mutex may delay the GUI): the
    // records wait in a bounded in-memory list and the first not-playing call, or paused draw, or a lifecycle end of the cache
    // writes them, in order. No worker thread logs them.
    const QString literalSource = readPrewarmWiringLiterals(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(literalSource.contains(QStringLiteral(
        "\"site=%1 playing=%2 tuples=%3 built=%4 slices=%5 total_ms=%6 max_slice_ms=%7 done=%8\"")));
    ASSERT_EQ(1, static_cast<int>(literalSource.count(QStringLiteral("QStringLiteral(\"look_assist.dynamic.prewarm\")"))));
    const QString logBody = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::logDynamicGpuConfigPrewarmPasses("),
        QStringLiteral("dynamic_prewarm::FlushResult MainWindow::flushDynamicGpuConfigPrewarmRecords("));
    ASSERT_FALSE(logBody.isEmpty());
    // r5 pass on 5494a06f, A2: the wait does not depend on who ends the pass. The log entry point has no flag that skips it: it
    // starts with the Play test, and every pass that ends while Play is checked joins the bounded list.
    // r7 pass on fb2ba9ed, A1: it takes the slicer's allocation-free list by reference, so no call builds or frees a vector of
    // records for it after a slice's last clock sample (the reset and deferStart results included).
    ASSERT_TRUE(logBody.contains(QStringLiteral(
        "void MainWindow::logDynamicGpuConfigPrewarmPasses( const dynamic_prewarm::EndedPasses &passes )")));
    ASSERT_FALSE(source.contains(QStringLiteral("std::vector<dynamic_prewarm::PassStats>")));
    ASSERT_FALSE(readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h")).contains(
        QStringLiteral("std::vector<dynamic_prewarm::PassStats>")));
    ASSERT_FALSE(source.contains(QStringLiteral("deferWhilePlaying")));
    const QRegularExpressionMatch deferBranch = QRegularExpression(QStringLiteral(
        "\\{\\s*if\\( ui->actionPlay->isChecked\\(\\) \\)\\s*\\{(.*?)return;\\s*\\}"),
        QRegularExpression::DotMatchesEverythingOption).match(logBody);
    ASSERT_TRUE(deferBranch.hasMatch());
    ASSERT_FALSE(deferBranch.captured(1).contains(QStringLiteral("logInteractionEvent(")));
    ASSERT_FALSE(deferBranch.captured(1).contains(QStringLiteral("flushDynamicGpuConfigPrewarmRecords(")));
    ASSERT_TRUE(deferBranch.captured(1).contains(QStringLiteral("m_dynamicGpuConfigPrewarmDeferred.add( pass );")));
    // r5 pass, A3: nothing past the bound is dropped; the flush writes the folded overflow with its totals.
    ASSERT_FALSE(literalSource.contains(QStringLiteral("prewarm_records_dropped")));
    ASSERT_TRUE(literalSource.contains(QStringLiteral(
        "\"count=%1 done=%2 playing=%3 tuples=%4 built=%5 slices=%6 total_ms=%7 max_slice_ms=%8\"")));
    ASSERT_FALSE(logBody.contains(QStringLiteral("logInteractionEvent(")));
    const QString flushBody = prewarmWiringBody(literalSource,
        QStringLiteral("dynamic_prewarm::FlushResult MainWindow::flushDynamicGpuConfigPrewarmRecords("),
        kPrewarmSignature);
    ASSERT_TRUE(flushBody.contains(QStringLiteral("QStringLiteral(\"look_assist.dynamic.prewarm\")")));
    // r8 pass on d9bc76b5, A1: the flush goes through the writer whose spare list is made once; it makes no list of its own.
    const QString flushCode = prewarmWiringBody(source,
        QStringLiteral("dynamic_prewarm::FlushResult MainWindow::flushDynamicGpuConfigPrewarmRecords("),
        kPrewarmSignature);
    ASSERT_TRUE(flushCode.contains(QStringLiteral(
        "m_dynamicGpuConfigPrewarmWriter.flush( m_dynamicGpuConfigPrewarmDeferred,")));
    ASSERT_FALSE(flushCode.contains(QStringLiteral("dynamic_prewarm::DeferredRecords waiting")));
    ASSERT_FALSE(flushCode.contains(QStringLiteral("std::swap(")));
    ASSERT_TRUE(readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h")).contains(QStringLiteral(
        "dynamic_prewarm::DeferredRecordWriter m_dynamicGpuConfigPrewarmWriter;")));
    ASSERT_FALSE(source.contains(QStringLiteral("m_dynamicGpuConfigPrewarmLogPool")));
    ASSERT_TRUE(logBody.indexOf(QStringLiteral("flushDynamicGpuConfigPrewarmRecords();")) > deferBranch.capturedEnd());
    // The paused draw writes whatever waited (Stop on a route whose draws no longer call the prewarm).
    // (CPU-S1-FS-PLAY-FREEZE-940MS-2 r2, adversary pass on a86c7e0b, A11: or when only a dropped count waits.)
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( !ui->actionPlay->isChecked\\(\\)\\s*&& \\( !m_dynamicGpuConfigPrewarmDeferred\\.empty\\(\\) "
        "\\|\\| m_dynamicGpuConfigPrewarmWriter\\.droppedRecords > 0 \\) \\)\\s*\\{\\s*"
        "flushDynamicGpuConfigPrewarmRecords\\(\\);"))));
    const QString header = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("dynamic_prewarm::DeferredRecords m_dynamicGpuConfigPrewarmDeferred;")));
    ASSERT_FALSE(header.contains(QStringLiteral("m_dynamicGpuConfigPrewarmDroppedRecords")));
    ASSERT_FALSE(header.contains(QStringLiteral("m_dynamicGpuConfigPrewarmLogPool")));

    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r1 (sol r9 A1 on 9401fa92): the flush keeps what the sink failed on. Both writer callbacks
    // (and the dropped-count line) reset the thread's CrashForensics append status, log, and return that the status is not
    // Failed; the flush returns the writer's FlushResult.
    ASSERT_TRUE(flushCode.contains(QStringLiteral(
        "const dynamic_prewarm::FlushResult result = m_dynamicGpuConfigPrewarmWriter.flush( m_dynamicGpuConfigPrewarmDeferred,")));
    ASSERT_EQ(3, static_cast<int>(flushCode.count(QStringLiteral("CrashForensics::resetLastLogAppendStatus();"))));
    // (r2, adversary pass on a86c7e0b, A8: the record callback reads the status into `delivered`, consumes its telemetry only
    // when delivered, and returns it.)
    ASSERT_EQ(3, static_cast<int>(flushCode.count(QStringLiteral(
        "CrashForensics::lastLogAppendStatus() != CrashForensics::LogAppendStatus::Failed;"))));
    ASSERT_EQ(2, static_cast<int>(flushCode.count(QStringLiteral(
        "return CrashForensics::lastLogAppendStatus() != CrashForensics::LogAppendStatus::Failed;"))));
    ASSERT_TRUE(flushCode.contains(QStringLiteral(
        "const bool delivered = CrashForensics::lastLogAppendStatus() != CrashForensics::LogAppendStatus::Failed;")));
    ASSERT_TRUE(flushCode.contains(QStringLiteral("return delivered;")));
    ASSERT_EQ(3, static_cast<int>(flushCode.count(QStringLiteral("logInteractionEvent("))));
    ASSERT_TRUE(flushCode.contains(QStringLiteral("m_dynamicGpuConfigPrewarmWriter.reportDropped( result,")));
    ASSERT_TRUE(flushCode.contains(QStringLiteral("return result;")));
    ASSERT_TRUE(flushBody.contains(QStringLiteral("QStringLiteral(\"look_assist.dynamic.prewarm_dropped\")")));
    // Each status read follows its own reset and log, in that order, inside the same callback.
    {
        int from = 0;
        for (int k = 0; k < 3; ++k) {
            const int reset = flushCode.indexOf(QStringLiteral("CrashForensics::resetLastLogAppendStatus();"), from);
            const int log = flushCode.indexOf(QStringLiteral("logInteractionEvent("), reset);
            const int read = flushCode.indexOf(QStringLiteral("CrashForensics::lastLogAppendStatus()"), log);
            ASSERT_TRUE(reset >= 0 && log > reset && read > log);
            const int nextReset = flushCode.indexOf(QStringLiteral("CrashForensics::resetLastLogAppendStatus();"), reset + 1);
            ASSERT_TRUE(nextReset < 0 || read < nextReset);
            from = read;
        }
    }
    // The sink sets Failed on a failed open and checks the write's byte count and the flush's result.
    const QString forensics = readPrewarmWiringFile(QStringLiteral("platform/qt/CrashForensics.cpp"));
    const QString sinkBody = prewarmWiringBody(forensics,
        QStringLiteral("void writeLogLine(QtMsgType type, const QMessageLogContext & ctx, const QString & message)"),
        QStringLiteral("void messageHandler("));
    ASSERT_FALSE(sinkBody.isEmpty());
    ASSERT_TRUE(sinkBody.contains(QRegularExpression(QStringLiteral(
        "if \\(!file\\.open\\([^;]*\\)\\) \\{\\s*t_lastLogAppendStatus = CrashForensics::LogAppendStatus::Failed;\\s*return;\\s*\\}"))));
    ASSERT_TRUE(sinkBody.contains(QStringLiteral(
        "const bool wroteAll = file.write(bytes) == static_cast<qint64>(bytes.size());")));
    ASSERT_TRUE(sinkBody.contains(QStringLiteral("const bool flushed = file.flush();")));
    ASSERT_TRUE(sinkBody.contains(QRegularExpression(QStringLiteral(
        "t_lastLogAppendStatus = \\(wroteAll && flushed\\) \\? CrashForensics::LogAppendStatus::Written\\s*"
        ": CrashForensics::LogAppendStatus::Failed;"))));
    ASSERT_FALSE(sinkBody.contains(QRegularExpression(QStringLiteral("(^|[^=(]\\s*)file\\.write\\(bytes\\);"))));
    // The destructor writes what still waits once, before the processing objects are freed (fable r9 note).
    const QString dtor = prewarmWiringBody(source, QStringLiteral("MainWindow::~MainWindow()"),
        QStringLiteral("freeProcessingObject( m_pProcessingObject );"));
    ASSERT_FALSE(dtor.isEmpty());
    ASSERT_EQ(1, static_cast<int>(dtor.count(QStringLiteral("flushDynamicGpuConfigPrewarmRecords();"))));
    ASSERT_TRUE(dtor.indexOf(QStringLiteral("flushDynamicGpuConfigPrewarmRecords();"))
                < dtor.indexOf(QStringLiteral("freeActiveMlvObjectAfterLifecycleBarrier("))); // this view blanks the "destructor" literal's body

    // r5 pass on 5494a06f, A1 and on afae30e5, A2: a call that keys a pass takes the walk's LRU stamps before the step (reserved
    // ahead by the first deferring call of the identity, else now), and every walk build goes through the cache with the walk
    // stamp of its tuple; the cache applies the shared stamp and admission rules. No other reservation site.
    const QRegularExpressionMatch reserve = QRegularExpression(QStringLiteral(
        "if\\( !m_dynamicGpuConfigPrewarmSlicer\\.continues\\( curveAndBaseDigest, m_dynamicGpuConfigCacheEpoch \\) \\)\\s*\\{\\s*"
        "m_dynamicGpuConfigPrewarmStart\\.begin\\( curveAndBaseDigest, m_dynamicGpuConfigCacheUseCounter, maxPrewarm \\);\\s*"
        // r8 (adversary pass on 2e2afb24, A1): a newly keyed pass visits every tuple again, so an earlier pass's loss ends here.
        "m_dynamicGpuConfigInstallWait\\.drop\\(\\);\\s*\\}"))
        .match(prewarm);
    ASSERT_TRUE(reserve.hasMatch());
    ASSERT_TRUE(reserve.capturedStart() > deferExit.capturedEnd());
    ASSERT_TRUE(reserve.capturedEnd() < prewarm.indexOf(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom(")));
    ASSERT_FALSE(source.contains(QStringLiteral("m_dynamicGpuConfigPrewarmWalkStamps")));
    ASSERT_FALSE(prewarm.contains(QStringLiteral("dynamic_prewarm::reserveWalkStamps(")));
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "dynamicOverrideCacheEntry\\( t\\.exposure, t\\.temperature, t\\.tint, &built,\\s*"
        "dynamic_prewarm::walkStamp\\( m_dynamicGpuConfigPrewarmStart\\.stamps\\(\\), m_dynamicGpuConfigPrewarmSlicer\\.visitedTuples\\(\\) \\) \\);"))));
    const QString cacheBody = prewarmWiringBody(source,
        QStringLiteral("const MainWindow::DynamicGpuConfigCacheEntry *MainWindow::dynamicOverrideCacheEntry("),
        QStringLiteral("GpuPreviewProcessingConfig MainWindow::gpuPreviewProcessingConfigForDynamicOverride("));
    ASSERT_FALSE(cacheBody.isEmpty());
    ASSERT_TRUE(cacheBody.contains(QStringLiteral(
        "entry.lastUse = dynamic_prewarm::stampOnHit( entry.lastUse, walkStamp, m_dynamicGpuConfigCacheUseCounter );")));
    ASSERT_TRUE(cacheBody.contains(QStringLiteral(
        "newEntry.lastUse = walkStamp != 0 ? walkStamp : ++m_dynamicGpuConfigCacheUseCounter;")));
    const int admit = cacheBody.indexOf(QStringLiteral("dynamic_prewarm::admitsBuild("));
    ASSERT_TRUE(admit > 0);
    ASSERT_TRUE(admit < cacheBody.indexOf(QStringLiteral("processingCloneForRenderOverride(")));
    // The counter has no other writer that could stamp a walk entry from it.
    ASSERT_EQ(2, static_cast<int>(cacheBody.count(QStringLiteral("m_dynamicGpuConfigCacheUseCounter"))));

    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r2: the entry build off the GUI thread while Play is checked.
    // (1) The lookup installs the worker's finished entries before its hit loop, and the build tail (clone, setters, config) is
    // reached only when Play is unchecked: the Play-checked branch submits and returns before the clone.
    // Adversary pass on a86c7e0b, A3: only the first lookup of a frame request installs (dynamicLookOverrideForFrame passes
    // installFinished=true); the request's preview-config lookup and the walk's lookups take the defaults and install nothing.
    const int installAt = cacheBody.indexOf(QStringLiteral("if( installFinished ) installDynamicGpuConfigBuilds( baseGen, nullptr );"));
    const int hitLoop = cacheBody.indexOf(QStringLiteral("for( DynamicGpuConfigCacheEntry &entry : m_dynamicGpuConfigCache )"));
    ASSERT_TRUE(installAt > 0);
    ASSERT_TRUE(hitLoop > installAt);
    ASSERT_EQ(1, static_cast<int>(cacheBody.count(QStringLiteral("installDynamicGpuConfigBuilds("))));
    ASSERT_TRUE(source.contains(QStringLiteral("dynamicOverrideCacheEntry( effExp, effTemp, effTint, nullptr, 0, true, false )")));
    // A4: the reopened-CinemaDNG metadata grade builds synchronously, playing or not.
    ASSERT_TRUE(source.contains(QStringLiteral("dynamicOverrideCacheEntry( targetExp, targetTemp, targetTint, nullptr, 0, true, true )")));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "GpuPreviewProcessingConfig MainWindow::gpuPreviewProcessingConfigForDynamicOverride\\([^{]*\\{\\s*"
        "if\\( const DynamicGpuConfigCacheEntry \\*entry =\\s*dynamicOverrideCacheEntry\\( exposure, temperature, tint \\) \\)"))));
    const QRegularExpressionMatch playingBranch = QRegularExpression(QStringLiteral(
        "if\\( ui->actionPlay->isChecked\\(\\) && !syncBuild \\)\\s*\\{(.*?)\\n    \\}\\n"),
        QRegularExpression::DotMatchesEverythingOption).match(cacheBody);
    ASSERT_TRUE(playingBranch.hasMatch());
    const QString playingCode = playingBranch.captured(1);
    ASSERT_TRUE(playingCode.contains(QStringLiteral("const bool accepted = submitDynamicGpuConfigBuild( job, walkStamp == 0 );")));
    // A12: the walk's built count is the misses the worker took.
    ASSERT_TRUE(playingCode.contains(QStringLiteral("if( builtOut ) *builtOut = accepted;")));
    ASSERT_TRUE(playingCode.contains(QStringLiteral("job.epoch = m_dynamicGpuConfigCacheEpoch;")));
    ASSERT_TRUE(playingCode.contains(QStringLiteral("job.walkStamp = walkStamp;")));
    // A walk miss returns no entry, and the branch always returns: its last statement is an unconditional `return held;`, so a
    // playing miss never falls through to the GUI-thread build below it.
    ASSERT_TRUE(playingCode.contains(QRegularExpression(QStringLiteral(
        "if\\( walkStamp != 0 \\)\\s*\\{\\s*if\\( builtOut \\) \\*builtOut = accepted;\\s*return nullptr;\\s*\\}"))));
    {
        const auto alwaysReturns = [](const QString & branch) {
            return branch.contains(QRegularExpression(QStringLiteral("[;}]\\s*return held;\\s*$")));
        };
        ASSERT_TRUE(alwaysReturns(playingCode));
        // Mutated copies: the return removed, made conditional, and made conditional in a block.
        const int lastReturn = playingCode.lastIndexOf(QStringLiteral("return held;"));
        const QString head = playingCode.left(lastReturn);
        for (const QString & mutated : {QString(), QStringLiteral("if( held ) return held;"), QStringLiteral("if( held ) { return held; }")}) {
            ASSERT_FALSE(alwaysReturns(head + mutated));
        }
    }
    ASSERT_FALSE(playingCode.contains(QStringLiteral("processingCloneForRenderOverride(")));
    ASSERT_FALSE(playingCode.contains(QStringLiteral("gpuPreviewProcessingBuildConfig(")));
    ASSERT_FALSE(playingCode.contains(QStringLiteral("processingSetExposureStops(")));
    const int cloneAt = cacheBody.indexOf(QStringLiteral("processingCloneForRenderOverride("));
    ASSERT_TRUE(playingBranch.capturedEnd() < cloneAt);
    ASSERT_TRUE(admit < playingBranch.capturedStart());
    ASSERT_EQ(1, static_cast<int>(cacheBody.count(QStringLiteral("gpuPreviewProcessingBuildConfig("))));
    // (2) The miss path: a render miss is served the held entry of the same base generation and epoch (never a build), the hold is
    // set by render hits only. r9 (sol r8 on 25abdc4e): the hold owns its entry (HeldEntry), so no cache search decides it, and a
    // stale one is let go before the drain into a local that is freed when the lookup returns.
    ASSERT_TRUE(playingCode.contains(QRegularExpression(QStringLiteral(
        "held = m_dynamicGpuConfigHeld\\.serve\\( baseGen, m_dynamicGpuConfigCacheEpoch \\);\\s*"
        "if\\( held \\) \\+\\+m_dynamicGpuConfigHeldServed;\\s*return held;"))));
    ASSERT_TRUE(cacheBody.contains(QRegularExpression(QStringLiteral(
        "if\\( walkStamp == 0 \\) m_dynamicGpuConfigHeld\\.hold\\( entry, m_dynamicGpuConfigCacheEpoch \\);\\s*return &entry;"))));
    {
        const int letGo = cacheBody.indexOf(QRegularExpression(QStringLiteral(
            "DynamicGpuConfigCacheEntry releasedHeld;\\s*"
            "if\\( m_dynamicGpuConfigHeld\\.stale\\( baseGen, m_dynamicGpuConfigCacheEpoch \\) \\) "
            "releasedHeld = m_dynamicGpuConfigHeld\\.release\\(\\);")));
        ASSERT_TRUE(letGo > 0 && letGo < installAt);
        ASSERT_EQ(2, static_cast<int>(cacheBody.count(QStringLiteral("releasedHeld"))));
    }
    // Every epoch bump outside a lookup releases the hold in the same block (three lifecycle ends, the prewarm's stale drop).
    ASSERT_EQ(5, static_cast<int>(source.count(QStringLiteral("++m_dynamicGpuConfigCacheEpoch;"))
                                  + readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h")).count(QStringLiteral("++m_dynamicGpuConfigCacheEpoch;"))));
    {
        int released = 0;
        for (const QString & file : {QStringLiteral("platform/qt/MainWindow.cpp"), QStringLiteral("platform/qt/MainWindow.h")}) {
            released += static_cast<int>(readPrewarmWiringFile(file).count(QRegularExpression(QStringLiteral(
                "\\+\\+m_dynamicGpuConfigCacheEpoch;[^{}]*\\bm_dynamicGpuConfigHeld\\.release\\(\\);"))));
        }
        ASSERT_EQ(4, released);
    }
    // r9 (sol r8 on 25abdc4e): the served copy of an entry's config takes the live dual-ISO peaks.
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "GpuPreviewProcessingConfig config = entry->config;\\s*"
        "dynamic_prewarm::refreshDualIsoPeaks\\( config, m_pProcessingObject->highest_green_diso,\\s*"
        "m_pProcessingObject->highest_green_gradient_diso, GpuPreviewLutGroupHighestGreenDiso \\);\\s*return config;"))));
    // (3) The worker builds only from the job's snapshot and touches nothing of MainWindow but the queue; the snapshot is
    // re-taken when the base generation or the cache epoch moves.
    const QString submitBody = prewarmWiringBody(source,
        QStringLiteral("bool MainWindow::submitDynamicGpuConfigBuild( const dynamic_prewarm::BuildJob &job, bool front )"),
        QStringLiteral("void MainWindow::installDynamicGpuConfigBuilds( uint64_t baseGen, const std::function<double()> &callElapsedMs )"));
    ASSERT_FALSE(submitBody.isEmpty());
    ASSERT_TRUE(submitBody.contains(QStringLiteral("m_dynamicGpuConfigBuildThread = std::thread( [queue, postInstall]() {")));
    ASSERT_TRUE(submitBody.contains(QStringLiteral("processingObject_t *rawClone = processingCloneForRenderOverride( source.proc );")));
    // Adversary pass on f5075fe1, A2: the snapshot's dual-ISO flag points at the snapshot's own copy; the worker holds the
    // snapshot until the build is done and gives the built clone back the live pointer a synchronous clone carries.
    ASSERT_TRUE(submitBody.contains(QRegularExpression(QStringLiteral(
        "snapshot->dualIso = \\*clone->dual_iso;\\s*clone->dual_iso = &snapshot->dualIso;"))));
    ASSERT_TRUE(submitBody.contains(QStringLiteral("snapshot->liveDualIso = clone->dual_iso;")));
    {
        const int built = submitBody.indexOf(QStringLiteral("payload.config = gpuPreviewProcessingBuildConfig( clone.get(), &payload.reason );"));
        const int restore = submitBody.indexOf(QStringLiteral("clone->dual_iso = source.liveDualIso;"));
        ASSERT_TRUE(built > 0 && restore > built);
        // r9: the loop is AsyncBuildQueue::runWorker. It drops the snapshot after the build, finishes, then asks for the post.
        const QString loop = prewarmWiringBody(readPrewarmWiringFile(QStringLiteral("platform/qt/DynamicGpuConfigPrewarmSlicer.h")),
            QStringLiteral("void runWorker( const Build &build, const PostInstall &postInstall )"),
            QStringLiteral("void armInstallPost( bool on )"));
        ASSERT_TRUE(loop.contains(QRegularExpression(QStringLiteral(
            "while\\( waitTake\\( job, source \\) \\)\\s*\\{[^{}]*Payload payload = build\\( job, \\*source \\);\\s*source\\.reset\\(\\);\\s*"
            "finish\\([^;]*\\);\\s*if\\( claimInstallPost\\(\\) \\) postInstall\\(\\);\\s*\\}"))));
    }
    // r9 (sol r8 on 25abdc4e): the post is one queued call to the existing drain. It does nothing while playing, without a clip or on
    // a stale cache, and requests no redraw; the install arms it before its drain. r11: a Look Assist analysis holds it until it lands.
    ASSERT_TRUE(submitBody.contains(QRegularExpression(QStringLiteral(
        "const auto postInstall = \\[this\\]\\(\\) \\{\\s*"
        "QMetaObject::invokeMethod\\( this, \\[this\\]\\(\\) \\{ m_lookAssistPump\\.runOrHold\\( \\[this\\]\\(\\) \\{ "
        "installPostedDynamicGpuConfigBuilds\\(\\); \\} \\); \\},\\s*Qt::QueuedConnection \\);\\s*\\};"))));
    {
        const QString posted = prewarmWiringBody(source,
            QStringLiteral("void MainWindow::installPostedDynamicGpuConfigBuilds( void )"),
            QStringLiteral("void MainWindow::stopDynamicGpuConfigBuildWorker( void )"));
        ASSERT_TRUE(posted.contains(QRegularExpression(QStringLiteral(
            "\\{\\s*if\\( !m_dynamicGpuConfigBuildQueue\\.takeInstallPost\\(\\) \\|\\| ui->actionPlay->isChecked\\(\\) \\) return;\\s*"
            "if\\( !m_fileLoaded \\|\\| !m_pMlvObject \\|\\| !m_pProcessingObject \\) return;"))));
        ASSERT_TRUE(posted.contains(QStringLiteral(
            "if( !m_dynamicGpuConfigCache.empty() && m_dynamicGpuConfigCache.front().baseConfigGen != baseGen ) return;")));
        ASSERT_EQ(1, static_cast<int>(posted.count(QStringLiteral("installDynamicGpuConfigBuilds( baseGen, nullptr );"))));
        for (const QString & redraw : {QStringLiteral("drawFrame"), QStringLiteral("requestFrameRefresh"), QStringLiteral("m_frameChanged"),
                                       QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve")}) {
            ASSERT_FALSE(posted.contains(redraw));
        }
    }
    // A5: the per-frame reconstruction peaks are part of the snapshot identity.
    ASSERT_TRUE(submitBody.contains(QStringLiteral(
        "m_dynamicGpuConfigBuildSnapshot->proc->highest_green_diso != m_pProcessingObject->highest_green_diso")));
    ASSERT_TRUE(submitBody.contains(QStringLiteral(
        "m_dynamicGpuConfigBuildSnapshot->proc->highest_green_gradient_diso != m_pProcessingObject->highest_green_gradient_diso")));
    // A6: a render lookup's synchronous build records the held tuple too.
    ASSERT_TRUE(cacheBody.contains(QRegularExpression(QStringLiteral(
        "newEntry\\.processingClone = std::move\\( clone \\);\\s*if\\( walkStamp == 0 \\)\\s*\\{\\s*"
        "m_dynamicGpuConfigHeld\\.hold\\( newEntry, m_dynamicGpuConfigCacheEpoch \\);\\s*\\}"))));
    ASSERT_TRUE(submitBody.contains(QStringLiteral("m_dynamicGpuConfigBuildSnapshotGen != job.baseGen")));
    ASSERT_TRUE(submitBody.contains(QStringLiteral("m_dynamicGpuConfigBuildSnapshotEpoch != job.epoch")));
    {
        const int lambdaAt = submitBody.indexOf(QStringLiteral("std::thread( [queue, postInstall]() {"));
        // r4 (adversary pass 5 on 0fe1c0da, A1): the submit (made only while Play is checked) never waits on the worker's mutex.
        const int lambdaEnd = submitBody.indexOf(QRegularExpression(QStringLiteral(
            "return m_dynamicGpuConfigBuildQueue\\.submit\\( job, m_dynamicGpuConfigBuildSnapshot, front,\\s*"
            "DynamicGpuConfigBuildQueue::LockMode::Try \\);")));
        ASSERT_TRUE(lambdaAt > 0 && lambdaEnd > lambdaAt);
        const QString workerCode = submitBody.mid(lambdaAt, lambdaEnd - lambdaAt);
        ASSERT_FALSE(workerCode.contains(QStringLiteral("m_pProcessingObject")));
        ASSERT_FALSE(workerCode.contains(QStringLiteral("this")));
        ASSERT_FALSE(workerCode.contains(QStringLiteral("logInteractionEvent(")));
        ASSERT_TRUE(workerCode.contains(QStringLiteral("queue->runWorker( []( const dynamic_prewarm::BuildJob &work, ")));
        ASSERT_TRUE(workerCode.contains(QRegularExpression(QStringLiteral("return payload;\\s*\\}, postInstall \\);"))));
    }
    // (4) The install goes through the shared install rules and settles the digest wait.
    const QString installBody = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::installDynamicGpuConfigBuilds( uint64_t baseGen, const std::function<double()> &callElapsedMs )"),
        QStringLiteral("void MainWindow::stopDynamicGpuConfigBuildWorker( void )"));
    ASSERT_FALSE(installBody.isEmpty());
    ASSERT_TRUE(installBody.contains(QStringLiteral("dynamic_prewarm::installEntry( m_dynamicGpuConfigCache, kDynamicGpuConfigCacheCapacity,")));
    ASSERT_TRUE(installBody.contains(QStringLiteral("m_dynamicGpuConfigInstallWait.settle(")));
    // A6: not playing, the builds the worker has not started are cancelled (every lookup builds synchronously again), before any
    // settle. r8 (adversary pass on 2e2afb24, A1 and A2): the build in flight stays the worker's, and only a pass that lost a
    // build, cancelled or failed, is ended and granted a re-walk.
    // r9: the post is armed (not playing) or disarmed right there, before either drain.
    ASSERT_TRUE(installBody.contains(QRegularExpression(QStringLiteral(
        "const bool playing = ui->actionPlay->isChecked\\(\\);\\s*m_dynamicGpuConfigBuildQueue\\.armInstallPost\\( !playing \\);"))));
    ASSERT_TRUE(installBody.indexOf(QStringLiteral("armInstallPost(")) < installBody.indexOf(QStringLiteral("m_dynamicGpuConfigBuildQueue.drain(")));
    // r9 (sol r8 on 25abdc4e): an installed clone starts from the live dual-ISO peaks, before the cache (and a render) has it.
    ASSERT_TRUE(installBody.contains(QRegularExpression(QStringLiteral(
        "entry\\.processingClone->highest_green_diso = m_pProcessingObject->highest_green_diso;\\s*"
        "entry\\.processingClone->highest_green_gradient_diso = m_pProcessingObject->highest_green_gradient_diso;\\s*"
        "dynamic_prewarm::installEntry\\("))));
    // r4 (adversary pass 4 on dc4fae50, A1): the identity of the ended pass is read before the abandon resets the cursor and
    // granted a re-walk after it (an abandon clears any grant).
    ASSERT_TRUE(installBody.contains(QRegularExpression(QStringLiteral(
        "if\\( !playing\\s*&& \\( m_dynamicGpuConfigBuildQueue\\.cancelQueued\\( baseGen, epoch, passBase \\) > 0\\s*"
        "\\|\\| m_dynamicGpuConfigInstallWait\\.lost\\( baseGen, epoch \\) \\) \\)\\s*\\{\\s*"
        "const uint64_t cursorPass = m_dynamicGpuConfigPrewarmSlicer\\.active\\(\\) \\? m_dynamicGpuConfigPrewarmSlicer\\.digest\\(\\)\\s*"
        ": m_dynamicGpuConfigPrewarmSlicer\\.deferred\\(\\) \\? m_dynamicGpuConfigPrewarmSlicer\\.deferredDigest\\(\\)\\s*:\\s*0;\\s*"
        "const bool cursorKnown = m_dynamicGpuConfigPrewarmSlicer\\.active\\(\\) \\|\\| m_dynamicGpuConfigPrewarmSlicer\\.deferred\\(\\);\\s*"
        "const uint64_t endedPass = cursorKnown \\? \\( cursorPass != 0 \\? cursorPass : 1ULL \\)\\s*"
        ": m_dynamicGpuConfigInstallWait\\.active\\(\\) \\? m_dynamicGpuConfigInstallWait\\.digest\\(\\)\\s*:\\s*0;\\s*"
        "m_dynamicGpuConfigInstallWait\\.drop\\(\\);\\s*"
        // f5075fe1 A3: a pass that lost builds is ended and its digest cleared; the next start walks synchronously.
        "abandonDynamicGpuConfigPrewarmPass\\(\\);\\s*"
        "m_dynamicGpuConfigCachePrewarmedDigest = 0;\\s*m_dynamicGpuConfigRewalkDigest = endedPass;\\s*return;\\s*\\}"))));
    ASSERT_FALSE(installBody.contains(QStringLiteral("m_dynamicGpuConfigBuildQueue.cancel();")));
    // r8 (A2): a not-playing walk asks whether the worker has the build before it makes its own; a render lookup does not ask (it
    // never waits and needs its exact entry in this call).
    {
        const QRegularExpressionMatch leave = QRegularExpression(QStringLiteral(
            "if\\( walkStamp != 0 \\)\\s*\\{\\s*dynamic_prewarm::BuildJob job;[^{}]*job\\.epoch = m_dynamicGpuConfigCacheEpoch;\\s*"
            "job\\.walkStamp = walkStamp;\\s*if\\( m_dynamicGpuConfigBuildQueue\\.leaveToWorker\\( job \\) \\) return nullptr;\\s*\\}")).match(cacheBody);
        ASSERT_TRUE(leave.hasMatch());
        ASSERT_TRUE(leave.capturedStart() > playingBranch.capturedEnd() - 1);
        ASSERT_TRUE(leave.capturedEnd() < cloneAt);
    }
    {
        const QString header = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h"));
        ASSERT_TRUE(header.contains(QRegularExpression(QStringLiteral(
            "void abandonDynamicGpuConfigPrewarmPass\\( void \\)\\s*\\{[^}]*m_dynamicGpuConfigRewalkDigest = 0;\\s*\\}"))));
        // The one writer of a non-zero grant is the not-playing install.
        ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dynamicGpuConfigRewalkDigest = endedPass;"))));
        ASSERT_EQ(0, static_cast<int>(header.count(QStringLiteral("kDynamicGpuConfigInstallsPerPlayingCall"))));
    }
    // f5075fe1 A3: no digest for a tuple never built. r8 (adversary pass on 2e2afb24, A1): every clone that fails is remembered
    // as a lost build, the worker's, the snapshot's (no job was queued) and a not-playing walk's own.
    ASSERT_TRUE(installBody.contains(QRegularExpression(QStringLiteral(
        // r9 (sol r8 on 25abdc4e), r11 (pass on 4208d8ba, A2): a build only a render or an earlier walk asked for is no loss to the pass.
        "if\\( !payload\\.processingClone \\)\\s*\\{\\s*if\\( job\\.walk > m_dynamicGpuConfigPrewarmStart\\.passBase\\(\\) \\) m_dynamicGpuConfigInstallWait\\.lose\\( job\\.baseGen, job\\.epoch \\);\\s*return;\\s*\\}"))));
    ASSERT_TRUE(submitBody.contains(QRegularExpression(QStringLiteral(
        "if\\( !clone \\)\\s*\\{\\s*if\\( job\\.walkStamp != 0 \\) m_dynamicGpuConfigInstallWait\\.lose\\( job\\.baseGen, job\\.epoch \\);\\s*return false;\\s*\\}"))));
    ASSERT_TRUE(cacheBody.contains(QRegularExpression(QStringLiteral(
        "if\\( !rawClone \\)\\s*\\{\\s*if\\( walkStamp != 0 \\) m_dynamicGpuConfigInstallWait\\.lose\\( baseGen, m_dynamicGpuConfigCacheEpoch \\);\\s*"
        "return nullptr;\\s*\\}"))));
    // r4 (adversary pass 3 on 1eba6bf5, A1; pass 4 on dc4fae50, A2): while playing an install starts only before the caller's
    // entry deadline, asked before each install, and the queue mutex is only tried; there the settle count is only tried too.
    ASSERT_TRUE(installBody.contains(QRegularExpression(QStringLiteral(
        "if\\( playing \\)\\s*\\{\\s*m_dynamicGpuConfigBuildQueue\\.drain\\( baseGen, epoch, install, beforeDeadline,\\s*"
        "DynamicGpuConfigBuildQueue::LockMode::Try \\);\\s*\\}\\s*"
        "else\\s*\\{\\s*m_dynamicGpuConfigBuildQueue\\.drain\\( baseGen, epoch, install \\);\\s*\\}"))));
    ASSERT_TRUE(installBody.contains(QStringLiteral("return elapsedMs < dynamic_prewarm::kSliceBudgetMs;")));
    ASSERT_TRUE(installBody.contains(QRegularExpression(QStringLiteral(
        "size_t left = 0;\\s*bool counted = true;\\s*"
        "if\\( playing \\) counted = m_dynamicGpuConfigBuildQueue\\.tryOutstanding\\( baseGen, epoch, left, passBase \\);\\s*"
        // r9 (sol r8 on 25abdc4e): not playing, no later call may come after the posted one, so its count is not skipped.
        "else left = m_dynamicGpuConfigBuildQueue\\.outstanding\\( baseGen, epoch, passBase \\);\\s*"
        "if\\( counted && m_dynamicGpuConfigInstallWait\\.settle\\( left, baseGen, epoch \\) \\)"))));
    ASSERT_TRUE(installBody.contains(QStringLiteral("const uint64_t passBase = m_dynamicGpuConfigPrewarmStart.passBase();")));
    ASSERT_EQ(2, static_cast<int>(installBody.count(QStringLiteral("m_dynamicGpuConfigBuildQueue.drain("))));
    ASSERT_TRUE(installBody.indexOf(QStringLiteral("m_dynamicGpuConfigBuildQueue.cancelQueued("))
                < installBody.indexOf(QStringLiteral("m_dynamicGpuConfigInstallWait.settle(")));
    // (5) The worker is stopped and joined before the processing objects are freed, and before the record flush and the clip free.
    const QString stopBody = prewarmWiringBody(source,
        QStringLiteral("void MainWindow::stopDynamicGpuConfigBuildWorker( void )"),
        QStringLiteral("void MainWindow::logDynamicGpuConfigPrewarmPasses("));
    ASSERT_TRUE(stopBody.indexOf(QStringLiteral("m_dynamicGpuConfigBuildQueue.stop();"))
                < stopBody.indexOf(QStringLiteral("m_dynamicGpuConfigBuildThread.join();")));
    const QString dtorBody = prewarmWiringBody(source, QStringLiteral("MainWindow::~MainWindow()"),
        QStringLiteral("freeProcessingObject( m_pProcessingObject );"));
    ASSERT_EQ(1, static_cast<int>(dtorBody.count(QStringLiteral("stopDynamicGpuConfigBuildWorker();"))));
    ASSERT_TRUE(dtorBody.indexOf(QStringLiteral("stopDynamicGpuConfigBuildWorker();"))
                < dtorBody.indexOf(QStringLiteral("flushDynamicGpuConfigPrewarmRecords();")));
    ASSERT_TRUE(dtorBody.indexOf(QStringLiteral("stopDynamicGpuConfigBuildWorker();"))
                < dtorBody.indexOf(QStringLiteral("freeActiveMlvObjectAfterLifecycleBarrier(")));
    // (5b) Each lifecycle end of the cache (clip free, New Session, receipt reset: the clears followed by an abandon) cancels the
    // worker's queue right after its epoch bump, so no build outlives the clip, the session or the curve.
    {
        int lifecycleClears = 0;
        for (const QString & file : {QStringLiteral("platform/qt/MainWindow.cpp"), QStringLiteral("platform/qt/MainWindow.h")}) {
            const QString text = readPrewarmWiringFile(file);
            QRegularExpressionMatchIterator it = QRegularExpression(QStringLiteral(
                "\\bm_dynamicGpuConfigCache\\.clear\\(\\);\\s*\\+\\+m_dynamicGpuConfigCacheEpoch;\\s*"
                "(m_dynamicGpuConfigBuildQueue\\.cancel\\(\\);\\s*|m_dynamicGpuConfigBuildQueue\\.cancelAndWaitIdle\\(\\);\\s*"
                "m_dynamicGpuConfigBuildSnapshot\\.reset\\(\\);\\s*)?abandonDynamicGpuConfigPrewarmPass\\(\\);")).globalMatch(text);
            while (it.hasNext()) {
                ASSERT_FALSE(it.next().captured(1).isEmpty());
                ++lifecycleClears;
            }
        }
        ASSERT_EQ(3, lifecycleClears);
        // A1: the clip free (every free of the active clip goes through freeActiveMlvObjectAfterLifecycleBarrier) waits for the
        // build in flight and drops the snapshot before freeMlvObject.
        const QString freeBody = prewarmWiringBody(source,
            QStringLiteral("bool MainWindow::freeActiveMlvObjectAfterLifecycleBarrier( const char *reason )"),
            QStringLiteral("freeMlvObject( m_pMlvObject );"));
        ASSERT_FALSE(freeBody.isEmpty());
        ASSERT_EQ(1, static_cast<int>(freeBody.count(QStringLiteral("m_dynamicGpuConfigBuildQueue.cancelAndWaitIdle();"))));
        ASSERT_EQ(1, static_cast<int>(freeBody.count(QStringLiteral("m_dynamicGpuConfigBuildSnapshot.reset();"))));
        ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("freeMlvObject( m_pMlvObject );")))); // the one free of the active clip
    }
    // (6) The prewarm installs before it decides, waits instead of walking again, and the record gains only trailing fields.
    ASSERT_TRUE(prewarm.contains(QStringLiteral("if( !staleBase ) installDynamicGpuConfigBuilds( baseGen, prewarmElapsedMs );")));
    ASSERT_TRUE(prewarm.contains(QStringLiteral(
        "|| m_dynamicGpuConfigInstallWait.waiting( curveAndBaseDigest != 0 ? curveAndBaseDigest : 1ULL ) )")));
    ASSERT_TRUE(literalSource.contains(QRegularExpression(QStringLiteral(
        "\"site=%1 playing=%2 tuples=%3 built=%4 slices=%5 total_ms=%6 max_slice_ms=%7 done=%8\"\\s*"
        "\" worker=%9 gui_ms=%10 worker_ms=%11 held=%12 excludes=completion_bookkeeping,record_write\"\\s*\" pass_id=%13 gui_built=%14\"\\)"))));
    // r9 (sol r8 on 25abdc4e): every line the retrying writer sends names its pass, or its first one.
    ASSERT_TRUE(flushBody.contains(QStringLiteral("excludes=completion_bookkeeping,record_write first_pass_id=%9 gui_built=%10\"")));
    ASSERT_TRUE(flushBody.contains(QStringLiteral("\"count=%1 first_pass_id=%2\"")));
    // r11 (adversary pass on 4208d8ba): A5, as a token no other process's line has; A4, with the builds the GUI thread made.
    ASSERT_TRUE(flushCode.contains(QRegularExpression(QStringLiteral(
        "\\.arg\\( prewarmPassToken\\( pass\\.passId \\) \\)\\s*\\.arg\\( pass\\.guiBuilt \\) \\);"))));
    ASSERT_TRUE(flushCode.contains(QRegularExpression(QStringLiteral(
        "\\.arg\\( prewarmPassToken\\( folded\\.passId \\) \\)\\s*\\.arg\\( folded\\.guiBuilt \\) \\);"))));
    ASSERT_TRUE(flushCode.contains(QStringLiteral(".arg( prewarmPassToken( m_dynamicGpuConfigPrewarmWriter.droppedPassId ) ) );")));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "static QString prewarmPassToken\\( uint64_t passId \\)\\s*\\{\\s*"
        "static const uint64_t processStamp = static_cast<uint64_t>\\( QDateTime::currentMSecsSinceEpoch\\(\\) \\);\\s*"
        "return QString::fromStdString\\( dynamic_prewarm::passToken\\( static_cast<uint64_t>\\( QCoreApplication::applicationPid\\(\\) \\),\\s*"
        "processStamp, passId \\) \\);\\s*\\}"))));
    // A8: the worker and held figures are read before the append and consumed only when it was delivered. r8 (adversary pass on
    // 2e2afb24, A3): they are captured in the record once, and the line and the consumption both use the record's copy.
    ASSERT_EQ(1, static_cast<int>(flushCode.count(QStringLiteral("peekWorkerMs()"))));
    ASSERT_TRUE(flushCode.contains(QStringLiteral(
        "if( !pass.figuresCaptured ) pass.captureFigures( m_dynamicGpuConfigBuildQueue.peekWorkerMs(), m_dynamicGpuConfigHeldServed );")));
    ASSERT_FALSE(flushCode.contains(QStringLiteral("takeWorkerMs(")));
    ASSERT_TRUE(flushCode.contains(QRegularExpression(QStringLiteral(
        "\\.arg\\( pass\\.workerMs, 0, '.', 3 \\)\\s*\\.arg\\( pass\\.held \\)"))));
    ASSERT_TRUE(flushCode.contains(QRegularExpression(QStringLiteral(
        "if\\( delivered \\)\\s*\\{\\s*m_dynamicGpuConfigBuildQueue\\.consumeWorkerMs\\( pass\\.workerMs \\);\\s*"
        "m_dynamicGpuConfigHeldServed -= pass\\.held;\\s*\\}"))));
    // A11: a paused draw flushes when only a dropped count waits too.
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "if\\( !ui->actionPlay->isChecked\\(\\)\\s*&& \\( !m_dynamicGpuConfigPrewarmDeferred\\.empty\\(\\) "
        "\\|\\| m_dynamicGpuConfigPrewarmWriter\\.droppedRecords > 0 \\) \\)\\s*\\{\\s*flushDynamicGpuConfigPrewarmRecords\\(\\);"))));
    // a86c7e0b A10 / f5075fe1 A9: the log is never cut back (another writer may have appended); after a failed append the next
    // append of this process starts on a fresh line.
    ASSERT_FALSE(sinkBody.contains(QStringLiteral("file.resize(")));
    ASSERT_TRUE(sinkBody.contains(QStringLiteral("if (s_lastAppendFailed) bytes.prepend('\\n');")) ||
                sinkBody.contains(QRegularExpression(QStringLiteral("if \\(s_lastAppendFailed\\) bytes\\.prepend\\('\\s*'\\);"))));
    ASSERT_TRUE(sinkBody.contains(QStringLiteral("s_lastAppendFailed = !(wroteAll && flushed);")));
    ASSERT_TRUE(sinkBody.indexOf(QStringLiteral("bytes.prepend(")) < sinkBody.indexOf(QStringLiteral("const bool wroteAll")));
}

TEST(LookAssistDynamic, PrewarmBaseDigestCarriesWhatABuildClonesAndTheConfigDoesNotHash)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r11 (adversary pass on 4208d8ba, A1). The behaviour is in PrewarmMovedGradientMaskReachesEveryLaterBuild
    // (completion file); this pins that MainWindow feeds it: the one place that writes the mask bumps the revision right after the
    // write, all three digest call sites pass it, and the enabled digest mixes it, the camera matrix choice and the gamma group.
    const QString source = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString digest = prewarmWiringBody(source, QStringLiteral("inline uint64_t computeDynamicBaseConfigDigest("),
        QStringLiteral("void MainWindow::refreshActiveDynamicLookCurveFromReceipt("));
    ASSERT_FALSE(digest.isEmpty());
    const int enabledPart = digest.indexOf(QStringLiteral("uint64_t h = 14695981039346656037ULL;"));
    ASSERT_TRUE(enabledPart > 0);
    ASSERT_TRUE(digest.indexOf(QStringLiteral("mix64( baseCfg.lutGroupDigests[GpuPreviewLutGroupGamma] );")) > enabledPart);
    ASSERT_TRUE(digest.indexOf(QStringLiteral(
        "mix64( dynamic_prewarm::unhashedInputsKey( baseCfg.applyGradient, gradientMaskRevision, proc->use_cam_matrix ) );")) > enabledPart);
    ASSERT_FALSE(digest.contains(QStringLiteral("GpuPreviewLutGroupWbMatrix"))); // every entry replaces the white balance
    ASSERT_EQ(4, static_cast<int>(source.count(QStringLiteral("computeDynamicBaseConfigDigest(")))); // the definition and three calls
    ASSERT_EQ(3, static_cast<int>(source.count(QRegularExpression(QStringLiteral(
        "m_pProcessingObject, m_gpuPreviewProcessingConfigCacheGeneration,\\s*m_gradientMaskRevision \\)")))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("processingSetGradientMask("))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "processingSetGradientMask\\( m_pProcessingObject,[^;]*;\\s*\\+\\+m_gradientMaskRevision;"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("++m_gradientMaskRevision;"))));
}

TEST(LookAssistDynamic, PrewarmDrainOnlySplicesBetweenItsAdmissionAndTheUnlock)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r8 (adversary pass on 08210036, A1): a scan of the accepted builds ran after admit() read the
    // clock, so an install admitted just before the deadline started after it. The fake clocks of the behaviour tests advance in
    // callbacks only and cannot charge the queue's own work, so this reads the code: after each admission the drain only splices
    // the unit out and sets the unit flag.
    const QString header = readPrewarmWiringFile(QStringLiteral("platform/qt/DynamicGpuConfigPrewarmSlicer.h"));
    const QString drain = prewarmWiringBody(header, QStringLiteral("size_t drain( uint64_t baseGen, uint64_t epoch, const Install &install"),
        QStringLiteral("size_t outstanding( uint64_t baseGen, uint64_t epoch, "));
    ASSERT_FALSE(drain.isEmpty());
    const int unlocked = drain.indexOf(QStringLiteral("if( freeUnit ) continue;"));
    ASSERT_TRUE(unlocked > 0);
    const QStringList arms = drain.left(unlocked).split(QStringLiteral("if( !admit() )"));
    ASSERT_EQ(4, static_cast<int>(arms.size())); // the three units: a cancelled result, a dropped snapshot, a finished result
    for (int k = 1; k < arms.size(); ++k) {
        QString arm = arms.at(k);
        arm.remove(QRegularExpression(QStringLiteral("^\\s*(break;|\\{[^{}]*break;\\s*\\})"))); // the refusal
        const int nextArm = arm.indexOf(QStringLiteral("else if("));
        const int lastArm = arm.indexOf(QRegularExpression(QStringLiteral("else\\s*\\{\\s*if\\( m_done\\.empty\\(\\) \\)")));
        if (nextArm >= 0) arm.truncate(nextArm);
        else if (lastArm >= 0) arm.truncate(lastArm);
        arm.remove(QRegularExpression(QStringLiteral("\\w+\\.splice\\( \\w+\\.end\\(\\), \\w+, \\w+\\.begin\\(\\) \\);")));
        arm.remove(QStringLiteral("freeUnit = true;"));
        arm.remove(QStringLiteral("if( !m_droppedStaged.empty() )"));
        arm.remove(QRegularExpression(QStringLiteral("\\belse\\b|[{}\\s]")));
        ASSERT_TRUE(arm.isEmpty());
    }
}

TEST(LookAssistDynamic, PrewarmRecordNamesWhatItsTimesExclude)
{
    // CPU-S1-FS-PLAY-FREEZE-940MS-2 r8 (adversary pass on 2e2afb24, A5): the completing call counts the outstanding builds and
    // stores the digest or begins the wait after the slice's last clock sample. Every line that prints total_ms and max_slice_ms
    // (the record and the overflow aggregate) says that this and the record's own write are not in them.
    const QString flushBody = prewarmWiringBody(readPrewarmWiringLiterals(QStringLiteral("platform/qt/MainWindow.cpp")),
        QStringLiteral("dynamic_prewarm::FlushResult MainWindow::flushDynamicGpuConfigPrewarmRecords("),
        kPrewarmSignature);
    ASSERT_FALSE(flushBody.isEmpty());
    ASSERT_EQ(2, static_cast<int>(flushBody.count(QStringLiteral("total_ms=%"))));
    ASSERT_EQ(2, static_cast<int>(flushBody.count(QStringLiteral(" excludes=completion_bookkeeping,record_write"))));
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
    // receipt reset) also end a pass in progress, so its done=0 record exists even when no further draw comes. While Play is
    // checked it waits like every other record (r5 pass on 5494a06f, A2: New Session > Discard leaves Play checked, and a
    // synchronous write there would hold the GUI thread on the crash-log mutex); otherwise it is written at once.
    ASSERT_FALSE(readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp")).contains(QStringLiteral("abandonDynamicGpuConfigPrewarmPass( false )")));
    ASSERT_FALSE(readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.h")).contains(QStringLiteral("abandonDynamicGpuConfigPrewarmPass( false )")));
    const QRegularExpression clearAndAbandonRe(QStringLiteral(
        "m_dynamicGpuConfigCache\\.clear\\(\\);\\s*\\+\\+m_dynamicGpuConfigCacheEpoch;\\s*"
        "(?:m_dynamicGpuConfigBuildQueue\\.cancel\\(\\);|m_dynamicGpuConfigBuildQueue\\.cancelAndWaitIdle\\(\\);\\s*"
        "m_dynamicGpuConfigBuildSnapshot\\.reset\\(\\);)\\s*abandonDynamicGpuConfigPrewarmPass\\(\\);"));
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
    // the call defers (keys nothing; the next call or the render path's first lookup drops it). A disabled base whose
    // generation moved defers too (r5 pass on afae30e5, A1). The decision is dynamic_prewarm::staleBaseAction.
    const QString source = readPrewarmWiringFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString prewarm = prewarmWiringBody(source, kPrewarmSignature,
        QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_FALSE(prewarm.isEmpty());
    ASSERT_TRUE(prewarm.contains(QStringLiteral(
        "const bool staleBase = !m_dynamicGpuConfigCache.empty() && m_dynamicGpuConfigCache.front().baseConfigGen != baseGen;")));
    const QRegularExpressionMatch gatedDrop = QRegularExpression(QStringLiteral(
        "if\\( staleAction == dynamic_prewarm::StaleBaseAction::Defer \\)\\s*\\{[^{}]*return;\\s*\\}\\s*"
        "if\\( staleAction == dynamic_prewarm::StaleBaseAction::Drop \\)\\s*\\{\\s*m_dynamicGpuConfigCache\\.clear\\(\\);")).match(prewarm);
    ASSERT_TRUE(gatedDrop.hasMatch());
    const int stepCall = prewarm.indexOf(QStringLiteral("m_dynamicGpuConfigPrewarmSlicer.stepFrom("));
    ASSERT_TRUE(stepCall > gatedDrop.capturedEnd());
    ASSERT_TRUE(prewarm.contains(QRegularExpression(QStringLiteral(
        "\\[&prewarmElapsedMs\\]\\(\\) \\{ return prewarmElapsedMs\\(\\); \\}"))));
}
