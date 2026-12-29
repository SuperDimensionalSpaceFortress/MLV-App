// How MainWindow.cpp uses the grade set of a dynamic Look Assist curve (platform/qt/DynamicLookSet.h; its behaviour is tested in
// test_look_assist_dynamic_look_set.cpp). MainWindow.cpp needs a full GUI build, so this reads the source as code: comments removed,
// literals blanked. Each structural rule is a function that must also refuse a mutated copy.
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

// Whether the R at i, followed by a quote, opens a raw string: it stands alone or after an encoding prefix (u8, u, U or L), and that
// prefix is not the end of a longer identifier.
bool opensRawString(const QString & source, int i)
{
    const auto wordAt = [&source](int k) {
        return k >= 0 && (source.at(k).isLetterOrNumber() || source.at(k) == QLatin1Char('_'));
    };
    int start = i;
    if (i >= 2 && source.at(i - 2) == QLatin1Char('u') && source.at(i - 1) == QLatin1Char('8')) start = i - 2;
    else if (i >= 1 && QStringLiteral("uUL").contains(source.at(i - 1))) start = i - 1;
    return !wordAt(start - 1);
}

// C++ source with // and /* */ comments removed (each replaced by one space; newlines kept). String, character and raw string
// literals are copied as they are, so a "//" inside a literal is not taken for a comment; blankLiterals=true then replaces
// every character between a literal's delimiters with a space (same length), so code text quoted in a literal is not code either.
// Both views have the same length and offsets.
QString blankLiteralBody(const QString & literal, int openLen, int closeLen)
{
    QString out = literal;
    for (int k = openLen; k < out.size() - closeLen; ++k) {
        if (out.at(k) != QLatin1Char('\n')) out[k] = QLatin1Char(' ');
    }
    return out;
}

QString stripComments(const QString & source, bool blankLiterals)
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
            // tabs between the backslash and the newline). Each spliced newline is kept, so line numbers stay put.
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
        if (c == QLatin1Char('R') && next == QLatin1Char('"') && opensRawString(source, i)) {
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

QString readSource(const QString & relativePath, bool blankLiterals)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stripComments(stream.readAll(), blankLiterals);
}

QString mainWindowCode()
{
    return readSource(QStringLiteral("platform/qt/MainWindow.cpp"), true);
}

// The body of the one function whose definition starts with signature, up to its closing brace. Empty: not there, or not once.
QString functionCode(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    if (at < 0 || source.indexOf(signature, at + 1) >= 0) return QString();
    const int open = source.indexOf(QLatin1Char('{'), at);
    int depth = 0;
    for (int i = open; open > 0 && i < source.size(); ++i) {
        if (source.at(i) == QLatin1Char('{')) ++depth;
        if (source.at(i) == QLatin1Char('}') && --depth == 0) return source.mid(open, i - open + 1);
    }
    return QString();
}

QString lookupCode(const QString & source)
{
    return functionCode(source, QStringLiteral("MainWindow::dynamicOverrideCacheEntry( const dynamic_look::Tuple &wanted, bool syncBuild )"));
}

// The curve path of a playing lookup returns from the set, whatever it found, before any clone or build.
bool playingPathReturnsBeforeABuild(const QString & lookup)
{
    static const QRegularExpression playing(QStringLiteral(
        "if\\( !syncBuild \\)\\s*\\{\\s*m_dynamicLook\\.keepOnly\\( identity \\);\\s*"
        "if\\( ui->actionPlay->isChecked\\(\\) \\)\\s*\\{\\s*"
        "if\\( !m_dynamicLook\\.hasJob \\) startDynamicLookSet\\( identity \\);\\s*"
        "return m_dynamicLook\\.lookup\\( wanted \\);\\s*\\}"));
    const QRegularExpressionMatch m = playing.match(lookup);
    if (!m.hasMatch()) return false;
    const int clone = lookup.indexOf(QStringLiteral("processingCloneForRenderOverride")); // the bare name: a call may be spaced
    const int build = lookup.indexOf(QStringLiteral("gpuPreviewProcessingBuildConfig"));
    return clone > m.capturedEnd() && build > m.capturedEnd();
}

// The served config is looked up only: no build, no start, no second lookup that could serve another entry.
bool onlyResolves(const QString & resolve)
{
    if (resolve.isEmpty() || !resolve.contains(QStringLiteral("entry.processingClone == look.processingClone"))) return false;
    for (const char * call : {"processingCloneForRenderOverride", "gpuPreviewProcessingBuildConfig", "startDynamicLookSet",
                              "dynamicOverrideCacheEntry", "m_dynamicLook.start", "m_dynamicLook.lookup"}) {
        if (resolve.contains(QLatin1String(call))) return false;
    }
    return true;
}

bool clipFreeWaitsForTheWorker(const QString & freeClip)
{
    const int drop = freeClip.indexOf(QStringLiteral("dropDynamicLooks();"));
    const int wait = freeClip.indexOf(QStringLiteral("m_dynamicLook.builder.cancelAndWaitIdle();"));
    const int gone = freeClip.indexOf(QStringLiteral("freeMlvObject("));
    return drop >= 0 && wait > drop && gone > wait;
}

} // namespace

TEST(LookAssistDynamicSetWiring, StripperReadsCodeOnly)
{
    const QString text = QStringLiteral(
        "a();\n// startDynamicLookSet( identity );\n/* m_dynamicLook.start(\n); */\n"
        "s = \"http://x\"; t = '\"'; u = R\"d(// kept)d\"; q = \"startDynamicLookSet( identity );\"; b();\n");
    const QString code = stripComments(text, true);
    const QString literals = stripComments(text, false);
    ASSERT_FALSE(code.contains(QStringLiteral("startDynamicLookSet(")));
    ASSERT_FALSE(literals.contains(QStringLiteral("m_dynamicLook.start(")));
    ASSERT_TRUE(literals.contains(QStringLiteral("\"http://x\"")));
    ASSERT_TRUE(literals.contains(QStringLiteral("R\"d(// kept)d\"")));
    ASSERT_TRUE(literals.contains(QStringLiteral("startDynamicLookSet(")));
    ASSERT_TRUE(code.contains(QStringLiteral("a();")));
    ASSERT_TRUE(code.contains(QStringLiteral("b();")));
    ASSERT_EQ(5, static_cast<int>(code.count(QLatin1Char('\n'))));
    ASSERT_EQ(literals.indexOf(QStringLiteral("b();")), code.indexOf(QStringLiteral("b();")));
}

TEST(LookAssistDynamicSetWiring, StripperReadsEveryRawStringPrefix)
{
    // A quote and a comment opener inside the raw string: read as an ordinary literal, both would leak and hide the code behind them.
    for (const char * prefix : {"", "u8", "u", "U", "L"}) {
        const QString text = QStringLiteral("x = ") + QLatin1String(prefix) + QStringLiteral("R\"d(one \" // two )\" hidden(); )d\"; seen();\n");
        const QString code = stripComments(text, true);
        ASSERT_FALSE(code.contains(QStringLiteral("hidden();")));
        ASSERT_FALSE(code.contains(QStringLiteral("two")));
        ASSERT_TRUE(code.contains(QStringLiteral("seen();")));
        ASSERT_EQ(text.size(), code.size());
    }
    // An identifier that only ends like a prefix opens no raw string: the ordinary literal ends at its own quote.
    for (const char * word : {"macroR", "au8R", "_LR", "2uR"}) {
        const QString code = stripComments(QLatin1String(word) + QStringLiteral("\"d(\"; seen(); \")d\";\n"), true);
        ASSERT_TRUE(code.contains(QStringLiteral("seen();")));
    }
}

TEST(LookAssistDynamicSetWiring, StripperLineCommentSpliceIsAComment)
{
    // "// disabled \" and a newline right before a call. Line
    // splicing (translation phase 2) joins the next line to the comment, so the call is commented out and must not be code.
    const QString spliced = QStringLiteral(
        "a();\n// disabled \\\nstartDynamicLookSet( identity );\nb();\n");
    const QString code = stripComments(spliced, true);
    ASSERT_FALSE(code.contains(QStringLiteral("startDynamicLookSet(")));
    ASSERT_TRUE(code.contains(QStringLiteral("a();")));
    ASSERT_TRUE(code.contains(QStringLiteral("b();")));
    ASSERT_EQ(4, static_cast<int>(code.count(QLatin1Char('\n'))));
    ASSERT_EQ(code.size(), stripComments(spliced, false).size());

    // GCC also splices when only spaces or tabs follow the backslash; a chain of splices continues the comment; a backslash that
    // is not the last character of its line splices nothing.
    const QString variants = QStringLiteral(
        "// one \\ \t\nc1();\n// two \\\nc2(); \\\nc3();\nk1();\n// path C:\\dir\\x y\nk2();\n// \\\n\nk3();\n");
    const QString v = stripComments(variants, true);
    ASSERT_FALSE(v.contains(QStringLiteral("c1();")));
    ASSERT_FALSE(v.contains(QStringLiteral("c2();")));
    ASSERT_FALSE(v.contains(QStringLiteral("c3();")));
    ASSERT_TRUE(v.contains(QStringLiteral("k1();")));
    ASSERT_TRUE(v.contains(QStringLiteral("k2();")));
    ASSERT_TRUE(v.contains(QStringLiteral("k3();")));
    ASSERT_EQ(static_cast<int>(variants.count(QLatin1Char('\n'))), static_cast<int>(v.count(QLatin1Char('\n'))));
}

TEST(LookAssistDynamicSetWiring, StripperMatchesAConstructedOracleOnGeneratedSources)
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
        const QString code = stripComments(src, true);
        const QString literals = stripComments(src, false);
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

TEST(LookAssistDynamicSetWiring, APlayingCurveLookupReturnsBeforeAnyBuild)
{
    const QString lookup = lookupCode(mainWindowCode());
    ASSERT_FALSE(lookup.isEmpty());
    ASSERT_TRUE(playingPathReturnsBeforeABuild(lookup));

    // Mutated copies: the return only with an entry found, a build before the return, and no return at all.
    const QString ret = QStringLiteral("return m_dynamicLook.lookup( wanted );");
    ASSERT_EQ(1, static_cast<int>(lookup.count(ret)));
    ASSERT_FALSE(playingPathReturnsBeforeABuild(QString(lookup).replace(ret,
        QStringLiteral("if( m_dynamicLook.lookup( wanted ).entry ) ") + ret)));
    ASSERT_FALSE(playingPathReturnsBeforeABuild(QString(lookup).replace(ret,
        QStringLiteral("processingCloneForRenderOverride( m_pProcessingObject ); ") + ret)));
    ASSERT_FALSE(playingPathReturnsBeforeABuild(QString(lookup).replace(ret, QString())));
    ASSERT_FALSE(playingPathReturnsBeforeABuild(
        QStringLiteral("{ gpuPreviewProcessingBuildConfig( m_pProcessingObject, nullptr ); ") + lookup.mid(1)));
}

TEST(LookAssistDynamicSetWiring, TheSetStartsFromAPlayingLookupAndAPausedLandingOnly)
{
    const QString source = mainWindowCode();
    ASSERT_EQ(3, static_cast<int>(source.count(QStringLiteral("startDynamicLookSet")))); // the definition and two calls
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dynamicLook.start"))));
    // The landing: the key is built inside the guard, and what follows (progress cleanup, the paused refresh) is outside it. A frame
    // that Play holds gets one more draw, whose lookup starts the set.
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "redrawHeldFrameForDynamicLook\\(\\);\\s*prepareDynamicLookSet\\(\\);\\s*"
        "logInteractionEvent\\([^{}]*clearLookAssistProgress\\(\\);\\s*requestFrameRefresh\\("))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "void MainWindow::prepareDynamicLookSet\\( void \\)\\s*try\\s*\\{\\s*"
        "if\\( ui->actionPlay->isChecked\\(\\) \\|\\| !m_pProcessingObject \\|\\| !dynamicLookCurveActive\\(\\) \\) return;\\s*"
        "const dynamic_look::Identity identity = dynamicLookIdentity\\(\\);\\s*m_dynamicLook\\.keepOnly\\( identity \\);\\s*"
        "if\\( !m_dynamicLook\\.hasJob \\) startDynamicLookSet\\( identity \\);\\s*\\}\\s*"
        "catch\\( const std::bad_alloc & \\)\\s*\\{\\s*\\}"))));
    ASSERT_EQ(3, static_cast<int>(source.count(QStringLiteral("prepareDynamicLookSet(")))); // the definition and two landings
    // The reopened-CinemaDNG grade is built synchronously; the curve is not.
    const QString frame = functionCode(source, QStringLiteral("MainWindow::dynamicLookOverrideForFrame( int frameIndex )"));
    ASSERT_EQ(1, static_cast<int>(frame.count(QStringLiteral("dynamicOverrideCacheEntry( wanted, false )"))));
    ASSERT_EQ(1, static_cast<int>(frame.count(QStringLiteral("dynamicOverrideCacheEntry( wanted, true )"))));
    ASSERT_TRUE(frame.indexOf(QStringLiteral("getMlvDngFrameGradeEx(")) < frame.indexOf(QStringLiteral("dynamicOverrideCacheEntry( wanted, true )")));
    // Only a lookup that is not playing writes the fixed look, and only on the curve path.
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dynamicLook.applyFixed("))));
    const QString lookup = lookupCode(source);
    ASSERT_TRUE(lookup.contains(QStringLiteral("if( !syncBuild ) m_dynamicLook.applyFixed( baseGen, wanted, entry );")));
    ASSERT_TRUE(lookup.indexOf(QStringLiteral("m_dynamicLook.applyFixed(")) > lookup.indexOf(QStringLiteral("return m_dynamicLook.lookup( wanted );")));
}

TEST(LookAssistDynamicSetWiring, TheConfigOfARequestIsOnlyResolvedNeverBuilt)
{
    const QString source = mainWindowCode();
    const QString resolve = functionCode(source, QStringLiteral(
        "MainWindow::gpuPreviewProcessingConfigForDynamicOverride(\n    const RenderFrameThread::DynamicLookOverride &look, QString *reason )"));
    ASSERT_TRUE(onlyResolves(resolve));
    ASSERT_TRUE(resolve.contains(QStringLiteral("dynamic_look::refreshDualIsoPeaks( config, peaks.main, peaks.gradient,")));
    ASSERT_FALSE(onlyResolves(QString(resolve).replace(QStringLiteral("if( entry )"),
        QStringLiteral("dynamicOverrideCacheEntry( look.served, false ); if( entry )"))));
    ASSERT_FALSE(onlyResolves(QString(resolve).replace(QStringLiteral("if( entry )"),
        QStringLiteral("startDynamicLookSet( dynamicLookIdentity() ); if( entry )"))));
    ASSERT_FALSE(onlyResolves(QString(resolve).replace(QStringLiteral("if( entry )"),
        QStringLiteral("gpuPreviewProcessingBuildConfig (m_pProcessingObject, reason); if( entry )"))));
    // Both requests, the frame itself and its look-ahead, ask with the override their one lookup returned.
    ASSERT_TRUE(source.contains(QStringLiteral("gpuPreviewProcessingConfigForDynamicOverride( dynamicLookOverride, &dynReason );")));
    ASSERT_TRUE(source.contains(QStringLiteral("gpuPreviewProcessingConfigForDynamicOverride( lookaheadDynamic, nullptr );")));
}

TEST(LookAssistDynamicSetWiring, TheBaseDigestCarriesWhatABuildClonesAndTheConfigDoesNotHash)
{
    const QString source = mainWindowCode();
    const QString digest = functionCode(source, QStringLiteral("inline uint64_t computeDynamicBaseConfigDigest("));
    const int enabledPart = digest.indexOf(QStringLiteral("uint64_t h = 14695981039346656037ULL;"));
    ASSERT_TRUE(enabledPart > 0);
    ASSERT_TRUE(digest.indexOf(QStringLiteral("mix64( baseCfg.lutGroupDigests[GpuPreviewLutGroupGamma] );")) > enabledPart);
    ASSERT_TRUE(digest.indexOf(QStringLiteral(
        "mix64( dynamic_look::unhashedInputsKey( baseCfg.applyGradient, gradientMaskRevision, proc->use_cam_matrix ) );")) > enabledPart);
    // The gamma tables sample the transfer function and the gradient's exposure at the base exposure only: an edit from x to
    // split(x,1.5,x,0) leaves them as they are and changes a grade one stop up. So the inputs themselves are in the key.
    ASSERT_TRUE(digest.indexOf(QStringLiteral(
        "for( const char *c = proc->transfer_function_string; c && *c; ++c ) mix64( static_cast<unsigned char>( *c ) );")) > enabledPart);
    ASSERT_TRUE(digest.contains(QRegularExpression(QStringLiteral(
        "if\\( baseCfg\\.applyGradient \\) std::memcpy\\( &gradientStops, &proc->gradient_exposure_stops, sizeof\\( gradientStops \\) \\);\\s*"
        "mix64\\( gradientStops \\);\\s*mix64\\( proc->tonemap_function \\);"))));
    ASSERT_FALSE(digest.contains(QStringLiteral("GpuPreviewLutGroupWbMatrix"))); // every entry replaces the white balance
    // A disabled base is keyed by its settings, not by the config generation: every refresh moves that, Play start's too, and the last
    // paused look would go. The generation only says when to read the settings again.
    ASSERT_TRUE(digest.contains(QRegularExpression(QStringLiteral(
        "if\\( !baseCfg\\.enabled \\)\\s*\\{\\s*return \\( 1ULL << 63 \\) \\| dynamic_look::liveSettingsKey\\( \\*proc, gradientMaskRevision \\);"))));
    ASSERT_FALSE(digest.contains(QStringLiteral("eneration")));
    ASSERT_EQ(3, static_cast<int>(source.count(QStringLiteral("computeDynamicBaseConfigDigest(")))); // the definition and two calls
    ASSERT_TRUE(functionCode(source, QStringLiteral("uint64_t MainWindow::dynamicLookBaseGen( void )")).contains(QRegularExpression(QStringLiteral(
        "if\\( base\\.enabled \\) return computeDynamicBaseConfigDigest\\( base, m_pProcessingObject, m_gradientMaskRevision \\);\\s*"
        "if\\( m_dynamicLookDisabledBaseGeneration != m_gpuPreviewProcessingConfigCacheGeneration \\)\\s*\\{\\s*"
        "m_dynamicLookDisabledBaseKey = computeDynamicBaseConfigDigest\\( base, m_pProcessingObject, m_gradientMaskRevision \\);\\s*"
        "m_dynamicLookDisabledBaseGeneration = m_gpuPreviewProcessingConfigCacheGeneration;\\s*\\}\\s*return m_dynamicLookDisabledBaseKey;"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("processingSetGradientMask("))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "processingSetGradientMask\\( m_pProcessingObject,[^;]*;\\s*\\+\\+m_gradientMaskRevision;"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_gradientMaskRevision;"))));
}

TEST(LookAssistDynamicSetWiring, AClipFreeWaitsForTheWorkerFirst)
{
    const QString source = mainWindowCode();
    const QString freeClip = functionCode(source, QStringLiteral("bool MainWindow::freeActiveMlvObjectAfterLifecycleBarrier( const char *reason )"));
    ASSERT_TRUE(clipFreeWaitsForTheWorker(freeClip));
    const QString wait = QStringLiteral("m_dynamicLook.builder.cancelAndWaitIdle();");
    ASSERT_FALSE(clipFreeWaitsForTheWorker(QString(freeClip).replace(wait, QString())));
    ASSERT_FALSE(clipFreeWaitsForTheWorker(QString(freeClip).replace(wait, QString()) + wait)); // after the free
    // Every other end of the looks: New Session and the receipt reset drop them, and the destructor joins the worker before the clip goes.
    ASSERT_TRUE(functionCode(source, QStringLiteral("void MainWindow::deleteSession()")).contains(QStringLiteral("dropDynamicLooks();")));
    ASSERT_TRUE(functionCode(readSource(QStringLiteral("platform/qt/MainWindow.h"), true),
        QStringLiteral("void resetDynamicLookAssistStateForReceipt(")).contains(QStringLiteral("dropDynamicLooks();")));
    const QString drop = functionCode(source, QStringLiteral("void MainWindow::dropDynamicLooks( void )"));
    ASSERT_TRUE(drop.contains(QStringLiteral("m_dynamicLook.dropSet();")));
    ASSERT_TRUE(drop.contains(QStringLiteral("m_dynamicLook.dropFixed();")));
    ASSERT_TRUE(drop.contains(QStringLiteral("trimDynamicLookPausedCache( 0 );")));
    const QString gone = functionCode(source, QStringLiteral("MainWindow::~MainWindow()"));
    const int join = gone.indexOf(QStringLiteral("m_dynamicLook.builder.stopAndJoin();"));
    ASSERT_TRUE(join > 0 && join < gone.indexOf(QStringLiteral("freeActiveMlvObjectAfterLifecycleBarrier(")));
}

TEST(LookAssistDynamicSetWiring, OnlyThePresentedFrameCountsAShownGradeAndOnlyAStopWritesTheLine)
{
    const QString source = mainWindowCode();
    const QString record = functionCode(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dynamicLookPlayGrades.add("))));
    // The curve's evaluation allocates: without memory the frame is not counted, and its presentation goes on.
    ASSERT_TRUE(record.contains(QRegularExpression(QStringLiteral(
        "if\\( ui->actionPlay->isChecked\\(\\) && dynamicLookCurveActive\\(\\) \\) try\\s*\\{[^{}]*dynamicLookGradeAt\\([^{}]*"
        "m_dynamicLookPlayGrades\\.add\\([^{}]*\\}\\s*catch\\( const std::bad_alloc & \\)\\s*\\{\\s*\\}"))));
    ASSERT_TRUE(record.contains(QStringLiteral("requestContext.dynamicLookOverride")));
    ASSERT_TRUE(record.contains(QStringLiteral("readyFrame.frameNumber")));

    const QString literals = readSource(QStringLiteral("platform/qt/MainWindow.cpp"), false);
    ASSERT_EQ(1, static_cast<int>(literals.count(QStringLiteral("look_assist.dynamic.play_grades"))));
    const QString toggled = functionCode(literals, QStringLiteral("void MainWindow::on_actionPlay_toggled("));
    ASSERT_TRUE(toggled.contains(QRegularExpression(QStringLiteral(
        "if\\( checked \\)\\s*\\{\\s*m_dynamicLookPlayGrades = dynamic_look::PlayGradeCounts\\(\\);\\s*m_dynamicLook\\.beginPlay\\(\\);\\s*\\}\\s*"
        "else if\\( m_dynamicLookPlayGrades\\.shown > 0 \\)\\s*\\{[^{}]*\"look_assist\\.dynamic\\.play_grades\""))));
    ASSERT_TRUE(toggled.contains(QStringLiteral(
        "\"shown=%1 exact=%2 nearest=%3 fixed=%4 base=%5 first_exact_at=%6 last_inexact_at=%7\"")));
    ASSERT_TRUE(toggled.contains(QStringLiteral("\" sets=%8 tuples=%9 built=%10 failed=%11 worker_ms=%12\"")));
}

TEST(LookAssistDynamicSetWiring, NothingOfThePerGradePrewarmIsLeft)
{
    for (const char * file : {"platform/qt/MainWindow.cpp", "platform/qt/MainWindow.h", "platform/qt/RenderFrameThread.h",
                              "platform/qt/CrashForensics.cpp", "platform/qt/CrashForensics.h", "platform/qt/MLVApp.pro"}) {
        const QString path = repo_file_path(QString::fromLatin1(file));
        ASSERT_FALSE(path.isEmpty());
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString text = QString::fromUtf8(f.readAll()); // comments too
        for (const char * word : {"look_assist.dynamic.prewarm", "LogAppendStatus", "dynamic_prewarm", "DynamicGpuConfigPrewarm",
                                  "m_dynamicGpuConfig"}) {
            ASSERT_FALSE(text.contains(QLatin1String(word)));
        }
    }
}

TEST(LookAssistDynamicSetWiring, ACurveThatEndedTakesItsSetWithItAtTheNextDraw)
{
    // The Dynamic switch, the Look Assist switch and every reset clear the curve; the next draw asks for its look here.
    const QString frame = functionCode(mainWindowCode(), QStringLiteral("MainWindow::dynamicLookOverrideForFrame( int frameIndex )"));
    static const QRegularExpression ended(QStringLiteral(
        "apply\\( wanted, dynamicOverrideCacheEntry\\( wanted, false \\) \\);\\s*return ov;\\s*\\}\\s*"
        "catch\\( const std::bad_alloc & \\)\\s*\\{[^}]*\\{\\}, \\{\\} \\);\\s*redrawHeldFrameForDynamicLook\\(\\);\\s*return ov;\\s*\\}\\s*"
        "if\\( m_dynamicLook\\.hasJob \\) dropDynamicLooks\\(\\);"));
    ASSERT_TRUE(ended.match(frame).hasMatch());
}

TEST(LookAssistDynamicSetWiring, AnInstallArmsOneDrawOfAHeldFrameAndMarksNoFrameChanged)
{
    // What the two flags do to a tick: AFrameThatPlayHoldsGetsItsExactGrade.
    const QString install = functionCode(mainWindowCode(), QStringLiteral("void MainWindow::installDynamicLookSet( void )"));
    static const QRegularExpression held(QStringLiteral(
        "if\\( !installed \\) return;[^{}]*redrawHeldFrameForDynamicLook\\(\\);"));
    ASSERT_TRUE(held.match(install).hasMatch());
    ASSERT_FALSE(install.contains(QStringLiteral("m_frameChanged")));
}

TEST(LookAssistDynamicSetWiring, AFrameThatPlayHoldsIsDrawnAgainForANewCurveALostCallAndAMissingJob)
{
    const QString source = mainWindowCode();
    ASSERT_TRUE(functionCode(source, QStringLiteral("void MainWindow::redrawHeldFrameForDynamicLook( void )"))
        .contains(QStringLiteral("if( ui->actionPlay->isChecked() ) m_dynamicLookRedrawPending = true;")));
    // Every place that gives the active curve new keyframes: the landing, a receipt's curve, a manual offset.
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("m_activeDynamicLookCurve = "))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_activeDynamicLookCurve.applyManualOffset("))));
    for (const char * signature : {"void MainWindow::refreshActiveDynamicLookCurveFromReceipt( ReceiptSettings *receipt )",
                                   "void MainWindow::applyDynamicLookAssistManualOffset( int dExp, int dTemp, int dTint )",
                                   "void MainWindow::startDynamicLookAssistSamplingForReceipt("}) {
        const QString code = functionCode(source, QString::fromLatin1(signature));
        ASSERT_TRUE(code.lastIndexOf(QStringLiteral("redrawHeldFrameForDynamicLook();")) > code.lastIndexOf(QStringLiteral("m_activeDynamicLookCurve")) - 200);
        ASSERT_TRUE(code.contains(QStringLiteral("redrawHeldFrameForDynamicLook();")));
    }
    // The playing tick takes a set whose queued call got no memory, and asks for a draw while the curve has no job, before the
    // duplicate suppression reads the flag.
    const QString poll = functionCode(source, QStringLiteral("void MainWindow::pollDynamicLookSet( void )"));
    ASSERT_TRUE(poll.contains(QRegularExpression(QStringLiteral(
        "if\\( m_lookAssistPump\\.sessionOpen\\(\\) \\|\\| !dynamicLookCurveActive\\(\\) \\) return;\\s*installDynamicLookSet\\(\\);\\s*"
        "if\\( !m_dynamicLook\\.jobStands\\(\\) \\) redrawHeldFrameForDynamicLook\\(\\);"))));
    const QString tick = functionCode(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    const int polled = tick.indexOf(QStringLiteral("if( ui->actionPlay->isChecked() ) pollDynamicLookSet();"));
    ASSERT_TRUE(polled > 0 && polled < tick.indexOf(QStringLiteral("suppressDuplicatePlaybackDraw(")));
}

TEST(LookAssistDynamicSetWiring, WhatAPlayingTickAsksOfTheBuilderNeverWaitsForItsMutex)
{
    // Behaviour while the worker holds it: APlayingTickDoesNotWaitWhileTheWorkerHoldsItsMutex. This also covers a tick that does take a set.
    const QString header = readSource(QStringLiteral("platform/qt/DynamicLookSet.h"), true);
    const QString take = functionCode(header, QStringLiteral("Publication take( void )"));
    ASSERT_TRUE(take.contains(QRegularExpression(QStringLiteral(
        "std::unique_lock<std::mutex> lock\\( m_mutex, std::try_to_lock \\);\\s*if\\( !lock \\) return \\{\\};"))));
    ASSERT_EQ(1, static_cast<int>(take.count(QStringLiteral("m_mutex"))));
    for (const char * asked : {"bool ranOut( void ) const", "bool refusedBeforeThisPlay( void ) const", "void beginPlay( void ) { ++m_play; }"}) {
        const QString code = functionCode(header, QString::fromLatin1(asked));
        ASSERT_FALSE(code.isEmpty());
        ASSERT_FALSE(code.contains(QStringLiteral("m_mutex")));
    }
    const QString install = functionCode(header, QStringLiteral("bool install( const PrepareNew &prepareNew )"));
    ASSERT_EQ(1, static_cast<int>(install.count(QStringLiteral("builder."))));
    ASSERT_TRUE(install.contains(QStringLiteral("builder.take();")));
}

TEST(LookAssistDynamicSetWiring, ABuiltGradeNeedsNoMoreMemoryToBeHandedOver)
{
    // Every allocation of a job comes before its first build. Under real allocation failures: the round's own program, oom-r14.cpp.
    const QString header = readSource(QStringLiteral("platform/qt/DynamicLookSet.h"), true);
    const QString job = functionCode(header, QStringLiteral("void runJob( const Job &job, uint64_t serial )"));
    const int builds = job.indexOf(QStringLiteral("for( size_t tried = 0;"));
    ASSERT_TRUE(builds > 0);
    ASSERT_TRUE(job.indexOf(QStringLiteral("set.items.reserve( order.indices.size() );")) < builds);
    ASSERT_TRUE(job.indexOf(QStringLiteral("copy->items.reserve( entries );")) < builds);
    const QString after = job.mid(builds);
    for (const char * allocates : {"make_shared", "std::vector", "reserve(", "std::list", "Set copy", "Set( "}) {
        ASSERT_FALSE(after.contains(QLatin1String(allocates)));
    }
    ASSERT_EQ(1, static_cast<int>(after.count(QStringLiteral("push_back(")))); // into the reserved items
    // The figures of the last build and its set go out under one lock.
    ASSERT_TRUE(after.contains(QRegularExpression(QStringLiteral("m_progress = \\{[^}]*\\};\\s*if\\( due \\) m_outbox\\.swap\\( published \\);"))));
}

TEST(LookAssistDynamicSetWiring, ASetMakesRoomInThePausedCacheAndOwnsItsCloneBeforeItStarts)
{
    const QString source = mainWindowCode();
    const QString start = functionCode(source, QStringLiteral("void MainWindow::startDynamicLookSet( const dynamic_look::Identity &identity )"));
    const int owner = start.indexOf(QStringLiteral("std::make_shared<DynamicLookSnapshot>()"));
    const int clone = start.indexOf(QStringLiteral("processingCloneForRenderOverride("));
    const int job = start.indexOf(QStringLiteral("m_dynamicLook.start("));
    ASSERT_TRUE(owner > 0 && clone > owner && job > clone);
    // The worker may finish a build before start() returns, so the room for a whole set is there before the job is.
    const int trim = start.indexOf(QStringLiteral("trimDynamicLookPausedCache( dynamic_look::kMaxKeptEntries - dynamic_look::kMaxSetEntries );"));
    ASSERT_TRUE(trim > clone && trim < job);
    ASSERT_EQ(1, static_cast<int>(start.count(QStringLiteral("trimDynamicLookPausedCache("))));
    // The worker asks for the free memory before each build; the GUI thread never does.
    // A grade is its clone and the tables of the config that the builder made of the same settings (none when it refuses them).
    ASSERT_TRUE(start.contains(QRegularExpression(QStringLiteral(
        "const uint64_t gradeBytes = dynamic_look::bytesOfAClone\\( \\*clone \\)\\s*"
        "\\+ gpuPreviewProcessingConfigBytes\\( gpuPreviewProcessingConfigForCurrentSettings\\( nullptr \\) \\);\\s*"
        "const auto room = \\[gradeBytes\\]\\(\\) \\{\\s*return dynamic_look::roomForAnotherGrade\\( getFreeCommitBytes\\(\\), gradeBytes, "
        "dynamic_look::kFreeMemoryFloor \\);\\s*\\};\\s*m_dynamicLook\\.start\\( identity, std::move\\( snapshot \\), post, room \\);"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("getFreeCommitBytes("))));
    const QString room = functionCode(source, QStringLiteral("size_t MainWindow::dynamicLookPausedCapacity( void ) const"));
    static const QRegularExpression left(QStringLiteral(
        "if\\( !m_dynamicLook\\.hasJob \\) return dynamic_look::kMaxKeptEntries;\\s*return dynamic_look::kMaxKeptEntries\\s*- \\( m_dynamicLook\\.set \\? "
        "std::min\\( m_dynamicLook\\.set->tupleTotal, dynamic_look::kMaxSetEntries \\) : dynamic_look::kMaxSetEntries \\);"));
    ASSERT_TRUE(left.match(room).hasMatch());
}

TEST(LookAssistDynamicSetWiring, TheSizeOfAConfigCountsEveryTableItHas)
{
    const QString config = functionCode(readSource(QStringLiteral("platform/qt/GpuPreviewProcessing.h"), true), QStringLiteral("struct GpuPreviewProcessingConfig\n"));
    const QString bytes = functionCode(readSource(QStringLiteral("platform/qt/GpuPreviewProcessing.cpp"), true),
        QStringLiteral("uint64_t gpuPreviewProcessingConfigBytes("));
    int tables = 0;
    static const QRegularExpression table(QStringLiteral("QByteArray (\\w+);"));
    for (auto it = table.globalMatch(config); it.hasNext(); ++tables) {
        const QString name = it.next().captured(1);
        ASSERT_EQ(1, static_cast<int>(bytes.count(QRegularExpression(QStringLiteral("&config\\.") + name + QStringLiteral("\\b")))));
    }
    ASSERT_EQ(27, tables);
    ASSERT_EQ(tables, static_cast<int>(bytes.count(QStringLiteral("&config."))));
    ASSERT_EQ(tables, static_cast<int>(config.count(QStringLiteral("QByteArray"))));
}

TEST(LookAssistDynamicSetWiring, ALookupMakesRoomBeforeItClonesAndEveryGradeIsCounted)
{
    // What the order is for: ASlowWorkerNeverLetsMoreGradesLiveThanTheBound.
    const QString lookup = lookupCode(mainWindowCode());
    static const QRegularExpression room(QStringLiteral(
        "if\\( !entry \\)\\s*\\{\\s*trimDynamicLookPausedCache\\( dynamicLookPausedCapacity\\(\\) - 1 \\);\\s*"
        "m_dynamicLook\\.builder\\.makeRoom\\(\\);\\s*processingObject_t \\*rawClone = processingCloneForRenderOverride\\("));
    ASSERT_TRUE(room.match(lookup).hasMatch());
    ASSERT_EQ(1, static_cast<int>(lookup.count(QStringLiteral("dynamicLookPausedCapacity()"))));
    ASSERT_TRUE(functionCode(readSource(QStringLiteral("platform/qt/MainWindow.h"), true), QStringLiteral("struct DynamicLookEntry\n"))
        .contains(QStringLiteral("dynamic_look::LivingGrade living;")));
}

TEST(LookAssistDynamicSetWiring, APublicationThatGetsNoMemoryToBeHeldStaysInTheOutboxAndThrowsNothing)
{
    // Held work runs from a timer after the landing, and another analysis may be open by then: it comes back through the same guard.
    const QString source = mainWindowCode();
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "void MainWindow::deliverDynamicLookSet\\( void \\)\\s*try\\s*\\{\\s*"
        "if\\( m_lookAssistPump\\.sessionOpen\\(\\) \\) m_lookAssistPump\\.hold\\( \\[this\\]\\(\\) \\{ deliverDynamicLookSet\\(\\); \\} \\);\\s*"
        "else installDynamicLookSet\\(\\);\\s*\\}\\s*catch\\( const std::bad_alloc & \\)\\s*\\{\\s*\\}"))));
    ASSERT_TRUE(functionCode(source, QStringLiteral("void MainWindow::startDynamicLookSet( const dynamic_look::Identity &identity )"))
        .contains(QStringLiteral("QMetaObject::invokeMethod( this, [this]() { deliverDynamicLookSet(); }, Qt::QueuedConnection );")));
}

TEST(LookAssistDynamicSetWiring, EveryDynamicLookRedrawOfAHeldFrameGoesThroughTheHoldDecision)
{
    // A census: the resize flag is set by its two users only, the Dynamic Look flag by redrawHeldFrameForDynamicLook() only, and both
    // meet in the one draw decision, after the poll and with the hold read after this tick's advance.
    const QString source = mainWindowCode();
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("m_playbackRedrawAfterResize = true;")))); // the resize and the audio start
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dynamicLookRedrawPending = true;"))));
    ASSERT_EQ(8, static_cast<int>(source.count(QStringLiteral("redrawHeldFrameForDynamicLook(")))); // the definition and seven callers
    const QString tick = functionCode(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    ASSERT_EQ(2, static_cast<int>(tick.count(QStringLiteral("m_dynamicLookRedrawPending = false;")))); // a stopped Play and a draw
    ASSERT_EQ(4, static_cast<int>(source.count(QStringLiteral("m_dynamicLookRedrawPending")))); // set, decision, the two clears
    const int advance = tick.indexOf(QStringLiteral("playbackHandling( timeDiff );"));
    const int poll = tick.indexOf(QStringLiteral("pollDynamicLookSet();"));
    const int decision = tick.indexOf(QRegularExpression(QStringLiteral(
        "redrawsHeldFrame\\( m_playbackRedrawAfterResize, m_dynamicLookRedrawPending,\\s*"
        "measuredPlayHold\\(\\) != playback_frame_range::MeasuredHold::None \\)")));
    ASSERT_TRUE(advance > 0 && poll > advance && decision > poll);
}

TEST(LookAssistDynamicSetWiring, AutomatedPlayWaitsWhileTheGradeSetIsBuilding)
{
    // A user's Play does not wait and shows the coarse grades first. Automated Play and Auto Play Next ask automatedLookState(), and the
    // set of a landed curve is still building when the analysis is done. When the state is asked is the business of its callers; what an
    // unfinished set does to a wait is in TimingSweepAutomatedPlayStartsWithTheWholeSetOrIsRefusedAtTheDeadline.
    const QString source = mainWindowCode();
    ASSERT_TRUE(functionCode(source, QStringLiteral("look_assist_lifecycle::AutomatedLook MainWindow::automatedLookState()")).contains(
        QRegularExpression(QStringLiteral("look\\.busy = m_lookAssistPump\\.sessionOpen\\(\\)[^;]*\\|\\| m_dynamicLook\\.builder\\.building\\(\\);"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dynamicLook.builder.building()"))));
    // The set the wait is for: the landing starts it before it lets Auto Play Next go on, and that asks for the state and keeps its timer.
    const QString landing = functionCode(source, QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    const int starts = landing.indexOf(QStringLiteral("prepareDynamicLookSet();"));
    ASSERT_TRUE(starts > 0 && landing.indexOf(QStringLiteral("maybeResumeAutoPlayNextAfterLookAssist( ACTIVE_RECEIPT );")) > starts);
    ASSERT_TRUE(functionCode(source, QStringLiteral("void MainWindow::scheduleAutoPlayNextSafetyTimeout( const ReceiptSettings *pendingReceipt, quint64 ticket )"))
        .contains(QRegularExpression(QStringLiteral(
            "&& !state\\.failed && !state\\.ready\\(\\);\\s*if\\( lookAssistStillBusy && m_nextClipAdmission\\.remainingMs\\(\\) > 0 \\)\\s*\\{\\s*"
            "scheduleAutoPlayNextSafetyTimeout\\( pendingReceipt, ticket \\);\\s*return;"))));
}

// A curve that comes whole, with no sampler run: the private solve of a manual Dual ISO clip at the export anchor, or a cache hit. Both land
// in applyLookAssistEntry, and the solve's readings count as measured, so automated Play may start right behind it.
static bool aWholeCurveStartsItsSetBeforeAutomatedPlay(const QString & entry)
{
    return entry.contains(QRegularExpression(QStringLiteral(
        "syncLookAssistDerivedUiToReceipt\\( receipt \\);\\s*if\\( !dynamicSamplingStartedAsync \\)\\s*\\{\\s*"
        "if\\( !m_exportInProgress \\)\\s*\\{\\s*invalidateGpuPreviewProcessingConfigCache\\(\\);\\s*prepareDynamicLookSet\\(\\);\\s*\\}\\s*"
        "clearLookAssistProgress\\(\\);\\s*maybeResumeAutoPlayNextAfterLookAssist\\( receipt \\);\\s*\\}")));
}

TEST(LookAssistDynamicSetWiring, ACurveThatLandsWithoutASamplerStartsItsSetBeforeAutomatedPlayGoesOn)
{
    const QString source = mainWindowCode();
    const QString entry = functionCode(source, QStringLiteral("void MainWindow::applyLookAssistEntry( ReceiptSettings *receipt, int analysisFrame,"));
    ASSERT_FALSE(entry.isEmpty());
    ASSERT_TRUE(aWholeCurveStartsItsSetBeforeAutomatedPlay(entry));
    ASSERT_FALSE(aWholeCurveStartsItsSetBeforeAutomatedPlay(QString(entry).replace(QStringLiteral("prepareDynamicLookSet();"), QString())));
    // Both ways in, and nothing else, go through it.
    ASSERT_EQ(3, static_cast<int>(source.count(QStringLiteral("applyLookAssistEntry("))));
    ASSERT_TRUE(functionCode(source, QStringLiteral("bool MainWindow::tryApplyCachedLookAssist( ReceiptSettings *receipt, int analysisFrame )"))
        .contains(QStringLiteral("applyLookAssistEntry( receipt, analysisFrame, cached );")));
}

TEST(LookAssistDynamicSetWiring, OnlyAnIsolatedAutomationRunCanHoldPlayWithoutADraw)
{
    // playbackHandling's two measurement holds need m_automationPacingIsolated (the rows of measuredHoldReached are in
    // test_resize_playback_policy.cpp), and only the three automation entries set that: a user's Play never holds this way.
    const QString source = mainWindowCode();
    const QString playback = functionCode(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)"));
    ASSERT_TRUE(playback.contains(QRegularExpression(QStringLiteral(
        "if\\( measuredHold == playback_frame_range::MeasuredHold::Paced \\)\\s*\\{\\s*notePacedMeasuredHold\\(\\);\\s*return;"))));
    ASSERT_TRUE(playback.contains(QStringLiteral("if( measuredHold == playback_frame_range::MeasuredHold::Unpaced ) return;")));
    ASSERT_TRUE(functionCode(source, QStringLiteral("playback_frame_range::MeasuredHold MainWindow::measuredPlayHold( void ) const"))
        .contains(QStringLiteral("return playback_frame_range::measuredHoldReached( m_automationPacingIsolated,")));
    ASSERT_EQ(1, static_cast<int>(source.count(QRegularExpression(QStringLiteral("m_automationPacingIsolated\\s*=[^=]")))));
    ASSERT_TRUE(functionCode(source, QStringLiteral("void MainWindow::isolateAutomationPacing( const char *site )"))
        .contains(QStringLiteral("m_automationPacingIsolated = true;")));
    const QString literals = readSource(QStringLiteral("platform/qt/MainWindow.cpp"), false);
    ASSERT_EQ(4, static_cast<int>(literals.count(QStringLiteral("isolateAutomationPacing(")))); // the definition and the three below
    ASSERT_TRUE(literals.contains(QRegularExpression(QStringLiteral(
        R"re(const int autoplaySeconds = qEnvironmentVariableIntValue\( "MLVAPP_AUTOPLAY_SECONDS" \);[^{}]*)re"
        R"re(if\( autoplaySeconds > 0 \)\s*\{[^{}]*isolateAutomationPacing\( "autoplay" \);\s*\})re"))));
    ASSERT_TRUE(functionCode(literals, QStringLiteral("int MainWindow::runHeadlessPlaybackProfile("))
        .contains(QStringLiteral("isolateAutomationPacing( \"profile-entry\" );")));
    ASSERT_TRUE(functionCode(literals, QStringLiteral("int MainWindow::runGuiPlaybackSmoke("))
        .contains(QStringLiteral("isolateAutomationPacing( \"gui-smoke-entry\" );")));
}

TEST(LookAssistDynamicSetWiring, TheGradeSetTakesTheDualIsoPeaksTheLastFinishedRenderHandedOver)
{
    // A CPU render writes the two peaks of the live object without a lock. The GUI thread may install a publication or serve a config
    // while it does, so those take the pair the render thread handed over. A census of every mention in MainWindow.cpp: the one
    // direct read left is the base config's own (master has it too), and the one write goes to a clone.
    const QString source = mainWindowCode();
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("highest_green_diso"))));
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("highest_green_gradient_diso"))));
    const QString base = functionCode(source, QStringLiteral(
        "GpuPreviewProcessingConfig MainWindow::gpuPreviewProcessingConfigForCurrentSettings(\n    QString *reason )"));
    ASSERT_EQ(1, static_cast<int>(base.count(QStringLiteral("processing->highest_green_diso"))));
    ASSERT_EQ(1, static_cast<int>(base.count(QStringLiteral("processing->highest_green_gradient_diso"))));
    const QString set = functionCode(source, QStringLiteral("static void setDualIsoPeaks( processingObject_t *clone, RenderFrameThread::DualIsoPeaks peaks )"));
    ASSERT_TRUE(set.contains(QStringLiteral("clone->highest_green_diso = peaks.main;")));
    ASSERT_TRUE(set.contains(QStringLiteral("clone->highest_green_gradient_diso = peaks.gradient;")));
    const QString install = functionCode(source, QStringLiteral("void MainWindow::installDynamicLookSet( void )"));
    ASSERT_TRUE(install.contains(QStringLiteral("peaks = m_pRenderThread->lastDualIsoPeaks();")));
    ASSERT_TRUE(install.contains(QStringLiteral("setDualIsoPeaks( entry.processingClone.get(), peaks );")));
    ASSERT_TRUE(functionCode(source, QStringLiteral("void MainWindow::startDynamicLookSet( const dynamic_look::Identity &identity )"))
        .contains(QStringLiteral("setDualIsoPeaks( clone, m_pRenderThread->lastDualIsoPeaks() );")));

    // One atomic pair, stored by the thread that wrote the fields, after the render's last processed stage. A look's frame leaves its
    // peaks in the clone it rendered through and the live object untouched, so the pair comes from the object the guard chose.
    const QString header = readSource(QStringLiteral("platform/qt/RenderFrameThread.h"), true);
    ASSERT_TRUE(header.contains(QStringLiteral("return m_lastDualIsoPeaks.load( std::memory_order_acquire );")));
    const QString render = readSource(QStringLiteral("platform/qt/RenderFrameThread.cpp"), true);
    ASSERT_TRUE(functionCode(render, QStringLiteral("void RenderFrameThread::handOverDualIsoPeaks( const processingObject_t *rendered )")).contains(QStringLiteral(
        "m_lastDualIsoPeaks.store( { rendered->highest_green_diso, rendered->highest_green_gradient_diso }, std::memory_order_release );")));
    const QString call = QStringLiteral(" handOverDualIsoPeaks( ");
    ASSERT_EQ(2, static_cast<int>(render.count(call)));
    ASSERT_TRUE(functionCode(render, QStringLiteral("void RenderFrameThread::init(mlvObject_t *pMlvObject, int imageWidth, int imageHeight)"))
        .contains(QStringLiteral("handOverDualIsoPeaks( m_pMlvObject ? m_pMlvObject->processing : nullptr );")));
    const QString draw = functionCode(render, QStringLiteral("void RenderFrameThread::drawFrame( int slotIndex,"));
    ASSERT_TRUE(draw.lastIndexOf(QStringLiteral("dynamicOverrideGuard")) > 0);
    ASSERT_TRUE(draw.indexOf(call) > draw.lastIndexOf(QStringLiteral("getMlvProcessedFrame")));
    ASSERT_TRUE(draw.contains(QRegularExpression(QStringLiteral(
        "if\\( renderThreadProcessed8StageRan \\|\\| renderThreadProcessed16StageRan \\)\\s*\\{\\s*"
        "const processingObject_t \\*rendered = dynamicLookProcessing\\( m_activeRenderRequest\\.dynamicLookOverride, m_pMlvObject \\);\\s*"
        "handOverDualIsoPeaks\\( rendered \\|\\| !m_pMlvObject \\? rendered : m_pMlvObject->processing \\);\\s*\\}"))));
    ASSERT_FALSE(draw.contains(QRegularExpression(QStringLiteral("\\n    (    )?return;")))); // no render ends before the handover
}

TEST(LookAssistDynamicSetWiring, NoMemoryLeavesTheFrameItsFixedOrBaseGradeAndNoJob)
{
    // One guard around a set start (the frame keeps what the lookup serves) and one around the whole lookup (the base grade).
    const QString source = mainWindowCode();
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "void MainWindow::startDynamicLookSet\\( const dynamic_look::Identity &identity \\)\\s*try\\s*\\{[^}]*make_shared<DynamicLookSnapshot>"))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "m_dynamicLook\\.start\\( identity, std::move\\( snapshot \\), post, room \\);\\s*\\}\\s*catch\\( const std::bad_alloc & \\)\\s*\\{\\s*\\}"))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "MainWindow::dynamicOverrideCacheEntry\\( const dynamic_look::Tuple &wanted, bool syncBuild \\)\\s*try\\s*\\{"))));
    ASSERT_TRUE(source.contains(QRegularExpression(QStringLiteral(
        "return \\{ dynamic_look::Source::Exact, wanted, entry \\};\\s*\\}\\s*catch\\( const std::bad_alloc & \\)\\s*\\{\\s*redrawHeldFrameForDynamicLook\\(\\);\\s*return \\{\\};\\s*\\}"))));
}

TEST(LookAssistDynamicSetWiring, AFrameServedNoCloneRendersThroughTheLiveObjectNotTheCinemaDngGrade)
{
    // video_mlv.c adds a CinemaDNG frame's own exposure and white balance only while no override is set, so a frame the curve grades
    // must always set one, on both processed paths.
    const QString render = readSource(QStringLiteral("platform/qt/RenderFrameThread.cpp"), true);
    static const QRegularExpression guard(QStringLiteral(
        "const ScopedThreadProcessingOverride dynamicOverrideGuard\\(\\s*"
        "dynamicLookProcessing\\( m_activeRenderRequest\\.dynamicLookOverride, m_pMlvObject \\) \\);"));
    ASSERT_EQ(2, static_cast<int>(render.count(guard)));
    ASSERT_EQ(2, static_cast<int>(render.count(QStringLiteral("dynamicOverrideGuard"))));
    const QString choose = functionCode(render, QStringLiteral("processingObject_t *dynamicLookProcessing("));
    ASSERT_TRUE(choose.contains(QRegularExpression(QStringLiteral(
        "if\\( !look\\.active \\|\\| look\\.source == dynamic_look::Source::None \\) return nullptr;\\s*if\\( look\\.processingClone \\) return look\\.processingClone\\.get\\(\\);\\s*"
        "return clip \\? clip->processing : nullptr;"))));
    const QString mlv = readSource(QStringLiteral("src/mlv/video_mlv.c"), true);
    ASSERT_TRUE(functionCode(mlv, QStringLiteral("mlv_create_dng_frame_processing_override(const mlvObject_t * video,"))
        .contains(QStringLiteral("!isDngFolderLoaded(video) || g_mlv_thread_processing_override ||")));
    // The frame's own metadata grade is the other case: when the GUI thread had no memory for it twice, no override is set and the
    // engine builds it. Only this branch says Source::None; a curve's lookup never does.
    const QString main = mainWindowCode();
    const QString frame = functionCode(main, QStringLiteral("MainWindow::dynamicLookOverrideForFrame( int frameIndex )"));
    ASSERT_TRUE(frame.contains(QRegularExpression(QStringLiteral(
        "for\\( int attempt = 0; attempt < 2 && !ov\\.processingClone; \\+\\+attempt \\) apply\\( wanted, dynamicOverrideCacheEntry\\( wanted, true \\) \\);\\s*"
        "if\\( !ov\\.processingClone \\) ov\\.source = dynamic_look::Source::None;"))));
    ASSERT_EQ(1, static_cast<int>(main.count(QStringLiteral("source = dynamic_look::Source::None"))));
}
