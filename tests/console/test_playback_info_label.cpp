// LOOK-LABEL-PLAYBACK-INFO-1: the playback-info lines under the fullscreen look label. Owner, 2026-11-06 (PR 459):
// "We need to show other useful info as well. CPU vs GPU. Scale (Full, Half, Quarter)." Owner, 2026-11-16: "show other
// useful info such as fps, resolution, etc". compose() is pure (PlaybackInfoLabelPolicy.h); MainWindow, the surfaces and
// the receipt are not linked into console_tests, so their wiring is pinned as source text.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/PlaybackFpsMeterPolicy.h"
#include "../../platform/qt/PlaybackFrameRange.h"
#include "../../platform/qt/PlaybackInfoLabelPolicy.h"
#include "../../platform/qt/PlaybackNativePaceGuard.h"
#include "../../platform/qt/PlaybackScaleLabel.h"
#include "../../platform/qt/ResizePlaybackPolicy.h"

#include <QChar>
#include <QDir>
#include <QFile>
#include <QList>
#include <QRegularExpression>
#include <QString>
#include <QTextStream>
#include <QUuid>

#include <limits>
#include <string>

#define ASSERT_QSTR_EQ(EXPECTED, ACTUAL) \
    ASSERT_EQ(std::string(QString(EXPECTED).toStdString()), std::string(QString(ACTUAL).toStdString()))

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

QString dot()
{
    return QStringLiteral(" ") + QChar(0x00B7) + QStringLiteral(" ");
}

// The owner-shape facts: CUDA display, GPU Preview, full res, AMaZE on GPU, a 24 fps Dual-ISO clip at 1920x1080.
playback_info_label::Facts ownerFacts()
{
    playback_info_label::Facts f;
    f.gpuDisplay = true;
    f.processingBadge = QStringLiteral("GPU Preview");
    f.requestedScale = 1;
    f.presentedScale = 1;
    f.presentedValid = true;
    f.debayer = QStringLiteral("AMaZE");
    f.debayerOnGpu = true;
    f.playing = false;
    f.achievedFps = 0.0;
    f.clipFps = 24.0;
    f.playbackRate = 24.0;
    f.dropFrame = true;
    f.dualIsoClip = true;
    f.dualIsoOn = true;
    f.width = 1920;
    f.height = 1080;
    return f;
}

playback_info_label::Toggles togglesFromMask(int mask)
{
    playback_info_label::Toggles t;
    t.pipeline = (mask & 1) != 0;
    t.scale = (mask & 2) != 0;
    t.debayer = (mask & 4) != 0;
    t.fps = (mask & 8) != 0;
    t.dualIso = (mask & 16) != 0;
    t.resolution = (mask & 32) != 0;
    return t;
}

QString functionBody(const QString &source, const QString &signature)
{
    const int start = source.indexOf(signature);
    ASSERT_TRUE(start >= 0);
    if ( start < 0 ) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), start);
    return source.mid(start, end > start ? end - start : -1);
}

} // namespace

TEST(PlaybackInfoLabel, StatusMessagesCannotObscureFpsOrOverlapTheQualityLabel)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("installPlaybackStatusStrip( statusBar(), m_pFpsStatus, m_pFrameNumber,")));
    ASSERT_FALSE(source.contains(QStringLiteral("statusBar()->addWidget( m_pPlaybackQualityIndicator )")));
    // Qt appends an index-zero permanent item after all the others if
    // even a hidden normal item precedes it. FPS must stay at the left.
    ASSERT_FALSE(source.contains(QStringLiteral("statusBar()->addWidget( m_pCachingStatus )")));
    const QString strip = readRepoFile(QStringLiteral("platform/qt/PlaybackStatusStrip.h"));
    ASSERT_TRUE(strip.contains(QStringLiteral("bar->insertPermanentWidget( 0, strip, 1 )")));
    ASSERT_TRUE(strip.contains(QStringLiteral("row->addWidget( fps )")));
    ASSERT_TRUE(strip.contains(QStringLiteral("fields->addWidget( quality )")));
    ASSERT_TRUE(strip.contains(QStringLiteral("details->setVisible( text.isEmpty() )")));
    ASSERT_TRUE(strip.contains(QStringLiteral("&QStatusBar::messageChanged")));
    ASSERT_TRUE(source.contains(QStringLiteral("playback_smoke.drop_counter session=")));
}

TEST(PlaybackScaleLabel, FractionWord)
{
    ASSERT_QSTR_EQ(QStringLiteral("Full"), PlaybackScaleLabel::fractionWord(1));
    ASSERT_QSTR_EQ(QStringLiteral("Half"), PlaybackScaleLabel::fractionWord(2));
    ASSERT_QSTR_EQ(QStringLiteral("Quarter"), PlaybackScaleLabel::fractionWord(4));
    ASSERT_QSTR_EQ(QStringLiteral("Eighth"), PlaybackScaleLabel::fractionWord(8));
    ASSERT_QSTR_EQ(QStringLiteral("1/3"), PlaybackScaleLabel::fractionWord(3));
    ASSERT_QSTR_EQ(QStringLiteral("1/16"), PlaybackScaleLabel::fractionWord(16));
}

TEST(PlaybackInfoLabel, OwnerShapeStopped)
{
    const QString text = playback_info_label::compose(ownerFacts(), playback_info_label::Toggles(), true);
    ASSERT_QSTR_EQ(QStringLiteral("GPU Preview processing") + dot() + QStringLiteral("GPU display") + dot() + QStringLiteral("Full") + dot()
                       + QStringLiteral("AMaZE (GPU)") + QStringLiteral("\n")
                       + QStringLiteral("24 fps") + dot() + QStringLiteral("DF on") + dot()
                       + QStringLiteral("Dual-ISO on") + dot() + QStringLiteral("1920x1080"),
                   text);
}

// PLAYBACK-BACKEND-SETTING-UI-1: the pipeline field names the session's playback backend first. An empty backend (no
// decision this session: smoke, profile, batch, or a backend nobody chose) leaves every existing string identical.
TEST(PlaybackInfoLabel, BackendPrefixesThePipelineFieldAndEmptyIsByteIdentical)
{
    playback_info_label::Facts f = ownerFacts();
    const QString before = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    const QString beforeTwin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
    const QString beforeField = playback_info_label::pipelineField(f);
    for (const QString &empty : {QString(), QStringLiteral(""), QStringLiteral("   "), QStringLiteral("\t")})
    {
        f.backend = empty;
        ASSERT_QSTR_EQ(beforeField, playback_info_label::pipelineField(f));
        ASSERT_QSTR_EQ(before, playback_info_label::compose(f, playback_info_label::Toggles(), true));
        ASSERT_QSTR_EQ(beforeTwin, playback_info_label::compose(f, playback_info_label::Toggles(), false));
    }

    f.backend = QStringLiteral("CUDA");
    f.processingBadge = QStringLiteral("GPU Tex NR");
    ASSERT_QSTR_EQ(QStringLiteral("CUDA: GPU Tex NR processing") + dot() + QStringLiteral("GPU display"), playback_info_label::pipelineField(f));
    f.backend = QStringLiteral("CUDA (Auto)");
    ASSERT_QSTR_EQ(QStringLiteral("CUDA (Auto): GPU Tex NR processing") + dot() + QStringLiteral("GPU display"), playback_info_label::pipelineField(f));
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.backend = QStringLiteral("CPU (Auto: no usable CUDA device)");
    ASSERT_QSTR_EQ(QStringLiteral("CPU (Auto: no usable CUDA device): CPU processing") + dot() + QStringLiteral("CPU display"), playback_info_label::pipelineField(f));
    // the twin and the overlay both carry it, first on line A
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), false)
                    .startsWith(QStringLiteral("CPU (Auto: no usable CUDA device): CPU processing") + dot() + QStringLiteral("CPU display") + dot()));
    // the Pipeline toggle hides it with the rest of the field
    playback_info_label::Toggles noPipeline;
    noPipeline.pipeline = false;
    ASSERT_FALSE(playback_info_label::compose(f, noPipeline, true).contains(QStringLiteral("CUDA")));
    // surrounding whitespace is trimmed
    f.backend = QStringLiteral("  CPU  ");
    ASSERT_QSTR_EQ(QStringLiteral("CPU: CPU processing") + dot() + QStringLiteral("CPU display"), playback_info_label::pipelineField(f));
}

TEST(PlaybackInfoLabel, ACrOrLfInsideTheBackendNeverAddsALine)
{
    playback_info_label::Facts f = ownerFacts();
    const int linesBefore = playback_info_label::compose(f, playback_info_label::Toggles(), true).count(QLatin1Char('\n'));
    for (const QString &evil : {QStringLiteral("CUDA\nlost"), QStringLiteral("CUDA\rlost"), QStringLiteral("CUDA\r\nlost"),
                                QStringLiteral("\nCUDA"), QStringLiteral("CUDA\n")})
    {
        f.backend = evil;
        const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
        const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
        ASSERT_EQ(linesBefore, static_cast<int>(overlay.count(QLatin1Char('\n'))));
        ASSERT_FALSE(overlay.contains(QLatin1Char('\r')));
        ASSERT_FALSE(twin.contains(QLatin1Char('\r')));
        ASSERT_EQ(linesBefore, static_cast<int>(twin.count(QLatin1Char('\n'))));
        ASSERT_FALSE(playback_info_label::pipelineField(f).contains(QLatin1Char('\n')));
        ASSERT_FALSE(playback_info_label::pipelineField(f).contains(QLatin1Char('\r')));
    }
}

TEST(PlaybackInfoLabel, PlaybackInfoFactsReadsTheSessionBackendLabel)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int fn = mw.indexOf(QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_TRUE(fn > 0);
    const int next = mw.indexOf(QStringLiteral("\n}\n"), fn);
    ASSERT_TRUE(mw.mid(fn, next - fn).contains(QStringLiteral("facts.backend = playbackBackendSessionLabel();")));
    // pass-2 A2 (10a55068): a loss in THIS session is the breaker's own record, not a launch-time copy
    const int helper = mw.indexOf(QStringLiteral("static QString playbackBackendSessionLabel()"));
    ASSERT_TRUE(helper > 0);
    const QString helperBody = mw.mid(helper, mw.indexOf(QStringLiteral("\n}\n"), helper) - helper);
    ASSERT_TRUE(helperBody.contains(QStringLiteral(
        "playback_backend::sessionLabel( playback_backend::sessionDecision(), llrpGpuCudaSuppressed() != 0, GpuDeviceLossBreaker::sessionLost() )")));
}

// pass-2 A3 (10a55068): the relabel key carries the backend label, so a CUDA suppression that changes nothing else on the
// presented frame (a CPU route already) still relabels both surfaces instead of returning on equal inputs.
TEST(PlaybackInfoLabel, TheRelabelKeyCarriesTheBackendLabel)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    const int structAt = header.indexOf(QStringLiteral("struct PlaybackInfoInputs"));
    ASSERT_TRUE(structAt >= 0);
    const QString key = header.mid(structAt, header.indexOf(QStringLiteral("PlaybackInfoInputs m_playbackInfoInputs;"), structAt) - structAt);
    ASSERT_TRUE(key.contains(QStringLiteral("QString backend;")));
    ASSERT_TRUE(key.contains(QStringLiteral("&& backend == o.backend")));
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int fn = mw.indexOf(QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(fn > 0);
    const QString body = mw.mid(fn, mw.indexOf(QStringLiteral("\n}\n"), fn) - fn);
    const int set = body.indexOf(QStringLiteral("inputs.backend = playbackBackendSessionLabel();"));
    ASSERT_TRUE(set > 0);
    ASSERT_TRUE(set < body.indexOf(QStringLiteral("if( inputs == m_playbackInfoInputs ) return;")));
}

TEST(PlaybackInfoLabel, PlayingShowsAchievedOverClip)
{
    playback_info_label::Facts f = ownerFacts();
    f.playing = true;
    f.achievedFps = 23.96;
    const QString text = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    ASSERT_TRUE(text.contains(QStringLiteral("\n24.0/24 fps") + dot() + QStringLiteral("DF on")));
    // Not yet measured (the first ticks of a play): "--", never "0.0".
    f.achievedFps = 0.0;
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                    .contains(QStringLiteral("--/24 fps")));
    // A fractional clip rate prints as the status bar prints it.
    f.achievedFps = 29.0;
    f.clipFps = 29.97;
    f.playbackRate = 29.97;
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                    .contains(QStringLiteral("29.0/29.97 fps")));
}

TEST(PlaybackInfoLabel, ConformSuffixOnlyBelowClipRate)
{
    playback_info_label::Facts f = ownerFacts();
    f.playing = true;
    f.achievedFps = 24.0;
    f.clipFps = 60.0;
    f.playbackRate = 24.0;
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                    .contains(QStringLiteral("24.0/60 fps (60->24)")));
    // Within 0.005 of the clip rate: no suffix.
    f.playbackRate = 59.996;
    ASSERT_FALSE(playback_info_label::compose(f, playback_info_label::Toggles(), true).contains(QStringLiteral("->")));
    // Stopped: the clip rate only, no suffix.
    f.playing = false;
    f.playbackRate = 24.0;
    const QString stopped = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    ASSERT_TRUE(stopped.contains(QStringLiteral("\n60 fps") + dot()));
    ASSERT_FALSE(stopped.contains(QStringLiteral("(60->24)")));
}

TEST(PlaybackInfoLabel, ScaleWordsAndRequestedToPresented)
{
    playback_info_label::Facts f = ownerFacts();
    const int scales[] = {1, 2, 4, 8, 3};
    const char *words[] = {"Full", "Half", "Quarter", "Eighth", "1/3"};
    for ( int i = 0; i < 5; ++i )
    {
        f.requestedScale = scales[i];
        f.presentedScale = scales[i];
        ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                        .contains(dot() + QString::fromLatin1(words[i]) + dot()));
    }
    f.requestedScale = 1;
    f.presentedScale = 2;
    f.presentedValid = true;
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                    .contains(dot() + QStringLiteral("Full->Half") + dot()));
    // A presented scale of another request is not shown.
    f.presentedValid = false;
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                    .contains(dot() + QStringLiteral("Full") + dot()));
    // Unknown requested scale: the field is omitted.
    f.requestedScale = 0;
    ASSERT_QSTR_EQ(QStringLiteral("GPU Preview processing") + dot() + QStringLiteral("GPU display") + dot() + QStringLiteral("AMaZE (GPU)"),
                   playback_info_label::compose(f, playback_info_label::Toggles(), true).section(QLatin1Char('\n'), 0, 0));
}

TEST(PlaybackInfoLabel, PipelineAndDebayerForms)
{
    playback_info_label::Facts f = ownerFacts();
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.debayer = QStringLiteral("Bilinear");
    f.debayerOnGpu = false;
    const QString lineA = playback_info_label::compose(f, playback_info_label::Toggles(), true).section(QLatin1Char('\n'), 0, 0);
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Full") + dot() + QStringLiteral("Bilinear"), lineA);
    f.processingBadge.clear();
    f.debayer.clear();
    ASSERT_QSTR_EQ(QStringLiteral("CPU display") + dot() + QStringLiteral("Full"),
                   playback_info_label::compose(f, playback_info_label::Toggles(), true).section(QLatin1Char('\n'), 0, 0));
}

// PLAYBACK-INFO-LABEL-CPU-WORDING-1 (owner, 2026-12-07): "CPU display CPU" read as a doubled CPU. The pipeline field names both
// halves, processing first, then display; a badge qualifier stays after the word "processing".
TEST(PlaybackInfoLabel, CpuWordingNamesProcessingAndDisplay)
{
    struct Row { bool gpuDisplay; const char *badge; const char *expected; };
    const Row rows[] = {
        {false, "CPU", "CPU processing|CPU display"},
        {true, "GPU Preview", "GPU Preview processing|GPU display"},
        {true, "GPU Tex NR", "GPU Tex NR processing|GPU display"},
        {true, "GPU Tex RB", "GPU Tex RB processing|GPU display"},
        {true, "GPU RB", "GPU RB processing|GPU display"},
        {false, "CPU - scopes active", "CPU processing - scopes active|CPU display"},
        {false, "GPU Preview", "GPU Preview processing|CPU display"},
    };
    for ( const Row &row : rows )
    {
        playback_info_label::Facts f;
        f.gpuDisplay = row.gpuDisplay;
        f.processingBadge = QString::fromLatin1(row.badge);
        ASSERT_QSTR_EQ(QString::fromLatin1(row.expected).replace(QLatin1Char('|'), dot()), playback_info_label::pipelineField(f));
    }

    playback_info_label::Facts f = ownerFacts();
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.debayer = QStringLiteral("Bilinear");
    f.debayerOnGpu = false;
    const QString expectedLineA = QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot()
                                + QStringLiteral("Full") + dot() + QStringLiteral("Bilinear");
    for ( int includeFps = 0; includeFps < 2; ++includeFps )
    {
        const QString lineA =
            playback_info_label::compose(f, playback_info_label::Toggles(), includeFps != 0).section(QLatin1Char('\n'), 0, 0);
        ASSERT_QSTR_EQ(expectedLineA, lineA);
        ASSERT_FALSE(lineA.contains(QStringLiteral("display CPU")));
        ASSERT_FALSE(lineA.contains(QStringLiteral("display GPU")));
    }
}

// r1b (adversary advisory A2 on 93e5e38c): the qualifier was matched before compose turned field newlines into spaces, so a badge
// "CPU\n-\nscopes active" put the word after the qualifier. pipelineField flattens CR and LF to spaces before it looks.
// (Advisory A3, a qualifier index past 2^31 narrowed to int, is fixed by a qsizetype index; pinned in the source.)
TEST(PlaybackInfoLabel, CpuWordingQualifierMatchedAfterNewlinesFlatten)
{
    playback_info_label::Facts f;
    f.gpuDisplay = false;
    for ( const char *badge : { "CPU\n-\nscopes active", "CPU\r-\rscopes active", "CPU\n- scopes active" } )
    {
        f.processingBadge = QString::fromLatin1(badge);
        const QString field = playback_info_label::pipelineField(f);
        ASSERT_TRUE(field.startsWith(QStringLiteral("CPU processing")));
        ASSERT_TRUE(field.endsWith(dot() + QStringLiteral("CPU display")));
        ASSERT_FALSE(field.contains(QLatin1Char('\n')));
        ASSERT_FALSE(field.contains(QLatin1Char('\r')));
    }
    f.processingBadge = QStringLiteral("CPU\n-\nscopes active");
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing - scopes active") + dot() + QStringLiteral("CPU display"), playback_info_label::pipelineField(f));
    // r2 (adversary advisory A4 on d651eccb and 25898b43): a tab or NBSP around the hyphen still finds the qualifier.
    for ( const char *badge : { "CPU\t-\tscopes active", "CPU\xA0-\xA0scopes active", " CPU \t - \xA0 scopes active " } )
    {
        f.processingBadge = QString::fromLatin1(badge);
        ASSERT_QSTR_EQ(QStringLiteral("CPU processing - scopes active") + dot() + QStringLiteral("CPU display"),
                       playback_info_label::pipelineField(f));
    }
    const QString policy = readRepoFile(QStringLiteral("platform/qt/PlaybackInfoLabelPolicy.h"));
    const QString body = functionBody(policy, QStringLiteral("inline QString pipelineField( const Facts &facts )"));
    ASSERT_TRUE(body.contains(QStringLiteral("QString processing = facts.processingBadge.simplified();")));
    ASSERT_TRUE(body.contains(QStringLiteral("const qsizetype qualifier = processing.indexOf( QStringLiteral( \" - \" ) );")));
    ASSERT_TRUE(body.contains(QStringLiteral("return text;")));
}

TEST(PlaybackInfoLabel, DualIsoOmittedForNonDualIsoClip)
{
    playback_info_label::Facts f = ownerFacts();
    f.dualIsoClip = false;
    f.dualIsoOn = false;
    const QString text = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    ASSERT_FALSE(text.contains(QStringLiteral("Dual-ISO")));
    ASSERT_TRUE(text.endsWith(QStringLiteral("24 fps") + dot() + QStringLiteral("DF on") + dot() + QStringLiteral("1920x1080")));
    f.dualIsoClip = true;
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true).contains(QStringLiteral("Dual-ISO off")));
}

TEST(PlaybackInfoLabel, StatusTwinDropsRateKeepsDropFrame)
{
    playback_info_label::Facts f = ownerFacts();
    f.playing = true;
    f.achievedFps = 23.9;
    f.dropFrame = false;
    const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
    ASSERT_FALSE(twin.contains(QStringLiteral("fps")));
    ASSERT_TRUE(twin.contains(QStringLiteral("\nDF off") + dot() + QStringLiteral("Dual-ISO on")));
}

// Every toggle combination: each enabled known field appears, each disabled one does not, at most two lines,
// no empty line, and every-field-off is the empty string.
TEST(PlaybackInfoLabel, EveryToggleCombination)
{
    playback_info_label::Facts f = ownerFacts();
    for ( int playing = 0; playing < 2; ++playing )
    {
        f.playing = playing != 0;
        f.achievedFps = f.playing ? 23.5 : 0.0;
        for ( int mask = 0; mask < 64; ++mask )
        {
            const playback_info_label::Toggles t = togglesFromMask(mask);
            const QString text = playback_info_label::compose(f, t, true);
            ASSERT_EQ(t.pipeline, text.contains(QStringLiteral("GPU display")));
            ASSERT_EQ(t.scale, text.contains(QStringLiteral("Full")));
            ASSERT_EQ(t.debayer, text.contains(QStringLiteral("AMaZE (GPU)")));
            ASSERT_EQ(t.fps, text.contains(QStringLiteral(" fps")));
            ASSERT_EQ(t.fps, text.contains(QStringLiteral("DF on")));
            ASSERT_EQ(t.dualIso, text.contains(QStringLiteral("Dual-ISO on")));
            ASSERT_EQ(t.resolution, text.contains(QStringLiteral("1920x1080")));
            ASSERT_EQ(f.playing && t.fps, text.contains(QStringLiteral("23.5/24 fps")));
            const QStringList lines = text.split(QLatin1Char('\n'));
            ASSERT_TRUE(lines.size() <= 2);
            const bool anyA = t.pipeline || t.scale || t.debayer;
            const bool anyB = t.fps || t.dualIso || t.resolution;
            ASSERT_EQ((anyA ? 1 : 0) + (anyB ? 1 : 0), text.isEmpty() ? 0 : static_cast<int>(lines.size()));
            for ( const QString &line : lines )
            {
                if ( text.isEmpty() ) break;
                ASSERT_FALSE(line.isEmpty());
                ASSERT_FALSE(line.startsWith(dot()));
                ASSERT_FALSE(line.endsWith(dot()));
            }
            ASSERT_EQ(mask == 0, text.isEmpty());
            const QString twin = playback_info_label::compose(f, t, false);
            ASSERT_FALSE(twin.contains(QStringLiteral(" fps")));
        }
    }
}

TEST(PlaybackInfoLabel, NothingKnownIsEmpty)
{
    const playback_info_label::Facts none;   // no clip: no scale, debayer, rate or size
    playback_info_label::Toggles t;
    t.pipeline = false;
    t.fps = false;
    ASSERT_TRUE(playback_info_label::compose(none, t, true).isEmpty());
}

TEST(PlaybackInfoLabel, LogFormIsOneQuotedSafeLine)
{
    playback_info_label::Facts f = ownerFacts();
    f.debayer = QStringLiteral("He said \"AMaZE\"");
    const QString log = playback_info_label::logForm(playback_info_label::compose(f, playback_info_label::Toggles(), true));
    ASSERT_FALSE(log.contains(QLatin1Char('\n')));
    ASSERT_FALSE(log.contains(QLatin1Char('"')));
    ASSERT_TRUE(log.contains(QStringLiteral(" / 24 fps")));
    ASSERT_TRUE(log.contains(QStringLiteral("'AMaZE'")));
    ASSERT_QSTR_EQ(QString(), playback_info_label::logForm(QString()));
}

TEST(PlaybackInfoLabel, FieldsCsv)
{
    ASSERT_QSTR_EQ(QStringLiteral("pipeline,scale,debayer,fps,dual_iso,resolution"),
                   playback_info_label::fieldsCsv(playback_info_label::Toggles()));
    ASSERT_QSTR_EQ(QStringLiteral("none"), playback_info_label::fieldsCsv(togglesFromMask(0)));
    ASSERT_QSTR_EQ(QStringLiteral("scale,fps"), playback_info_label::fieldsCsv(togglesFromMask(2 | 8)));
}

TEST(PlaybackInfoLabel, SourceStaysAscii)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/PlaybackInfoLabelPolicy.h"));
    for ( const QChar c : header ) ASSERT_TRUE(c.unicode() < 0x80);
}

// The MainWindow wiring (not linked here): the fps hook is gated on the shown overlay and the fps toggle, the overlay
// text appends the info lines under the look line, and the receipt appends its fields after wait_ms=.
TEST(PlaybackInfoLabel, MainWindowWiring)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    ASSERT_TRUE(push.contains(QStringLiteral("m_lookLabelText + QStringLiteral( \"\\n\" ) + m_playbackInfoText")));
    ASSERT_TRUE(push.contains(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, repaintNow )")));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updateLookLabel("));
    ASSERT_TRUE(update.contains(QStringLiteral("pushLookLabelOverlay();")));
    ASSERT_TRUE(source.contains(QStringLiteral("m_lookLabelFullscreenShown && m_playbackInfoToggles.fps")));
    const int waitAt = source.indexOf(QStringLiteral("wait_ms=%5"));
    const int infoAt = source.indexOf(QStringLiteral("info_shown=\\\"%6\\\" info_expected=\\\"%7\\\" info_fields=%8"));
    ASSERT_TRUE(waitAt >= 0);
    ASSERT_TRUE(infoAt > waitAt);
    ASSERT_TRUE(source.contains(QStringLiteral("gui_smoke.look_label_playing shown=")));
    // Never playbackDebayerLabel() (it returns "receipt"): the chosen debayer's menu text.
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    // INFO-2 r1 (pass 21 A1): the facts read it through playbackInfoDebayerName (the relabel key's reader), which falls back to it
    const QString reader = functionBody(source, QStringLiteral("QString MainWindow::playbackInfoDebayerName( void ) const"));
    ASSERT_TRUE(facts.contains(QStringLiteral("playbackInfoDebayerName()")));
    ASSERT_TRUE(reader.contains(QStringLiteral("m_pChosenDebayer->text()")));
    ASSERT_FALSE(facts.contains(QStringLiteral("playbackDebayerLabel(")));
    ASSERT_FALSE(reader.contains(QStringLiteral("playbackDebayerLabel(")));
}

// r1 adversary A1 (06898800): the toolbar indicator runs per frame in Auto mode (its cache holds the per-frame decision stats),
// so a hook there composed the live fps EMA ~25 times a second. The rate shown is a snapshot taken ONLY at the fps meter's
// 250 ms gate (and its reset), so no hook can change the fps text faster than 4 Hz, and the indicator relabels only when an
// info input changed (int compares, before its cache-hit return), never unconditionally.
TEST(PlaybackInfoLabel, R1A1FpsShownOnlyFromTheGateSnapshot)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.achievedFps = m_playbackInfoFpsShown;")));
    ASSERT_FALSE(facts.contains(QStringLiteral("m_playbackFpsEmaFrameMs")));
    // Written at the gate (beside m_pFpsStatus), at the reset, and (r7 pass 11 A1) zeroed by the Play toggle, nowhere else.
    ASSERT_EQ(3, static_cast<int>(source.count(QStringLiteral("m_playbackInfoFpsShown = "))));
    ASSERT_TRUE(source.contains(QStringLiteral("m_playbackInfoFpsShown = smoothedFps;")));
    ASSERT_TRUE(source.contains(QStringLiteral("m_playbackInfoFpsShown = 0.0;")));
    const QString indicator = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackQualityIndicator("));
    const int keyAt = indicator.indexOf(QStringLiteral("refreshPlaybackInfoOnInputChange( gpuPlaybackPipelineStatus, scopePerformanceCaveat );"));
    const int cacheHitAt = indicator.indexOf(QStringLiteral("if( m_playbackQualityIndicatorCacheValid"));
    ASSERT_TRUE(keyAt >= 0);
    ASSERT_TRUE(keyAt < cacheHitAt);
    ASSERT_FALSE(indicator.contains(QStringLiteral("updatePlaybackInfoLabel();")));
}

// r1 adversary A3 (06898800): a CPU AMaZE fallback (CA correction) clears the presented GPU-debayer flag without changing the
// aggregate pipeline status, so the indicator cache hit kept "AMaZE (GPU)". Every presented frame compares the info inputs
// (the debayer flags, the presented scale and its request) and relabels only on a change.
TEST(PlaybackInfoLabel, R1A3PresentedFrameRelabelsOnAnInfoInputChange)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString record = functionBody(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_TRUE(record.contains(QStringLiteral("refreshPlaybackInfoOnInputChange( gpuPlaybackPipelineStatus, m_playbackInfoInputs.scopeCaveat );")));
    const QString key = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(key.contains(QStringLiteral("m_lastPresentedFrameUsedGpuAmazeDebayer")));
    ASSERT_TRUE(key.contains(QStringLiteral("m_lastPresentedFrameUsedGpuBilinearDebayer")));
    // r12 pass-13 A1: the presented scale through the one accessor, which still starts from the render's own report
    ASSERT_TRUE(key.contains(QStringLiteral("inputs.presentedScale = presentedPlaybackScaleShown();")));
    ASSERT_TRUE(functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackScaleShown("))
                    .contains(QStringLiteral("m_lastPresentedPlaybackScaleFactorActive")));
    ASSERT_TRUE(key.contains(QStringLiteral("m_lastPresentedRequestContext.playbackScaleFactor")));
    ASSERT_TRUE(key.contains(QStringLiteral("playbackScaleFactorPolicyDecision()")));
    ASSERT_TRUE(key.contains(QStringLiteral("updatePlaybackInfoLabel();")));
}

// r1 pass-3 A1 (a472a49f): while playing the GPU window only stores a changed label (the next frame paints it), but a
// withdrawal (the label hidden, or the measured rate reset because frames stopped) must repaint at once: no frame may come.
TEST(PlaybackInfoLabel, R1P3A1WithdrawalRepaintsAtOnce)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    // r2 pass-2 A2: the rate withdrawal is the reset's flag (R2P2A2OnlyAWithdrawalRepaintsWhilePlaying). r3 pass-2 A1: and a stall
    // (R3P2A1StalledFramesPaintTheStoredLabel).
    ASSERT_TRUE(push.contains(QStringLiteral(
        "const bool repaintNow = !ui->actionPlay->isChecked() || m_lookLabelOverlayText.isEmpty() || m_playbackInfoRateWithdrawn"
        " || m_playbackFramesStalled;")));
    ASSERT_TRUE(push.contains(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, repaintNow )")));
}

// r1 pass-3 A2 (a472a49f): a presented-frame input that flips every frame (GPU AMaZE on/off) relabelled per frame. While
// playing, an input change only marks the info dirty; the fps meter's 250 ms gate relabels, so changes stay at most 4 Hz.
TEST(PlaybackInfoLabel, R1P3A2PlayingInputChangeWaitsForTheGate)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString key = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    const int dirtyAt = key.indexOf(QStringLiteral("if( ui->actionPlay->isChecked() ) { m_playbackInfoInputsDirty = true; return; }"));
    ASSERT_TRUE(dirtyAt >= 0);
    ASSERT_TRUE(dirtyAt < key.indexOf(QStringLiteral("updatePlaybackInfoLabel();")));
    // r2 A1: the relabel that follows is the monotonic gate's (R2A1DeferredRelabelHasItsOwnMonotonicGate).
    ASSERT_TRUE(source.contains(QStringLiteral("void MainWindow::flushPlaybackInfoIfDue(")));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_TRUE(update.contains(QStringLiteral("m_playbackInfoInputsDirty = false;")));
}

// r2 adversary A1 (deeae9f4): a deferred info change (scale, pipeline, debayer) waited for the fps meter's gate, which reads the
// wall-clock QTime (after 23:59:59.900 it never reads 250 ms later until the clock catches up) and needs a measured rate (a 1 fps
// conform resets the meter first). The deferred relabel has its own MONOTONIC 250 ms gate, checked on every timer tick; the fps
// gate only marks the rate dirty, so every playing relabel still goes through the one <= 4 Hz gate.
TEST(PlaybackInfoLabel, R2A1DeferredRelabelHasItsOwnMonotonicGate)
{
    ASSERT_FALSE(playback_info_label::deferredRelabelDue(false, false, 0));
    ASSERT_FALSE(playback_info_label::deferredRelabelDue(false, true, 86400000));
    ASSERT_TRUE(playback_info_label::deferredRelabelDue(true, false, 0));
    ASSERT_FALSE(playback_info_label::deferredRelabelDue(true, true, 0));
    ASSERT_FALSE(playback_info_label::deferredRelabelDue(true, true, 249));
    ASSERT_TRUE(playback_info_label::deferredRelabelDue(true, true, 250));
    ASSERT_TRUE(playback_info_label::deferredRelabelDue(true, true, 86400000));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString flush = functionBody(source, QStringLiteral("void MainWindow::flushPlaybackInfoIfDue("));
    ASSERT_TRUE(flush.contains(QStringLiteral("playback_info_label::deferredRelabelDue(")));
    // r6: the call's whole bool argument list (dirty, clockValid), so an inverted argument fails here.
    ASSERT_TRUE(flush.contains(QStringLiteral(
        "if( playback_info_label::deferredRelabelDue( m_playbackInfoInputsDirty, clockValid,")));
    ASSERT_TRUE(flush.contains(QStringLiteral("clockValid ? m_playbackInfoRelabelClock.elapsed() : 0 ) )")));
    ASSERT_TRUE(flush.contains(QStringLiteral("m_playbackInfoRelabelClock.elapsed()")));
    ASSERT_FALSE(flush.contains(QStringLiteral("QTime")));
    ASSERT_TRUE(flush.contains(QStringLiteral("updatePlaybackInfoLabel();")));
    // Every tick, right after the Look Assist pump's return and before any other early return of the tick.
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    const int pumpAt = tick.indexOf(QStringLiteral("if( m_lookAssistPump.sessionOpen() ) return;"));
    const int flushAt = tick.indexOf(QStringLiteral("flushPlaybackInfoIfDue();"));
    ASSERT_TRUE(pumpAt >= 0);
    ASSERT_TRUE(flushAt > pumpAt);
    ASSERT_TRUE(flushAt < tick.indexOf(QStringLiteral("if( m_frameStillDrawing )")));
    // The fps gate marks the rate dirty and asks the same gate; it never relabels on the wall clock by itself.
    ASSERT_FALSE(source.contains(QStringLiteral("m_playbackInfoInputsDirty || ( m_lookLabelFullscreenShown")));
    ASSERT_TRUE(tick.contains(QStringLiteral(
        "if( m_lookLabelFullscreenShown && m_playbackInfoToggles.fps ) m_playbackInfoInputsDirty = true;")));
    ASSERT_TRUE(tick.indexOf(QStringLiteral("flushPlaybackInfoIfDue();"), flushAt + 1) > flushAt);
    // A relabel restarts the gate's clock.
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_TRUE(update.contains(QStringLiteral("m_playbackInfoRelabelClock.start();")));
}

// r2 pass-2 A1 (1fbfa178): a direct relabel caller (a menu toggle flipped six times in 250 ms, the fullscreen switch, a clip
// hook) skipped the gate while playing. The gate is now INSIDE updatePlaybackInfoLabel: while playing, a call within 250 ms of
// the last relabel only marks the info dirty (the per-tick flush relabels), so every playing relabel stays at most 4 Hz.
TEST(PlaybackInfoLabel, R2P2A1EveryPlayingRelabelPassesTheOneGate)
{
    ASSERT_FALSE(playback_info_label::playingRelabelDeferred(false, true, 0));
    ASSERT_FALSE(playback_info_label::playingRelabelDeferred(true, false, 0));
    ASSERT_TRUE(playback_info_label::playingRelabelDeferred(true, true, 0));
    ASSERT_TRUE(playback_info_label::playingRelabelDeferred(true, true, 249));
    ASSERT_FALSE(playback_info_label::playingRelabelDeferred(true, true, 250));
    // A due flush is never deferred by the same gate.
    for ( const qint64 ms : {qint64(0), qint64(249), qint64(250), qint64(86400000)} )
        ASSERT_FALSE(playback_info_label::deferredRelabelDue(true, true, ms)
                     && playback_info_label::playingRelabelDeferred(true, true, ms));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    const int gateAt = update.indexOf(QStringLiteral("playback_info_label::playingRelabelDeferred("));
    const int deferAt = update.indexOf(QStringLiteral("m_playbackInfoInputsDirty = true;"));
    const int startAt = update.indexOf(QStringLiteral("m_playbackInfoRelabelClock.start();"));
    ASSERT_TRUE(gateAt >= 0);
    ASSERT_TRUE(deferAt > gateAt);
    ASSERT_TRUE(startAt > deferAt);
    ASSERT_TRUE(update.indexOf(QStringLiteral("ui->actionPlay->isChecked()")) < startAt);
    // r6: the call's whole bool argument list (playing, clockValid), so an inverted argument fails here.
    ASSERT_TRUE(update.contains(QStringLiteral(
        "if( !forceWithdrawal && playback_info_label::playingRelabelDeferred( ui->actionPlay->isChecked(), relabelClockValid,")));
    ASSERT_TRUE(update.contains(QStringLiteral("relabelClockValid ? m_playbackInfoRelabelClock.elapsed() : 0 ) )")));
    // r6: compose's includeFps. The overlay carries the rate (true); the status-bar twin sits beside the fps meter (false).
    ASSERT_TRUE(update.contains(QStringLiteral(
        "? playback_info_label::compose( facts, m_playbackInfoToggles, true ) : QString();")));
    ASSERT_TRUE(update.contains(QStringLiteral(
        "const QString twin = clipLoaded ? playback_info_label::compose( facts, m_playbackInfoToggles, false ) : QString();")));
}

// r2 pass-2 A2 (1fbfa178): starting Play from a paused frame (no rate measured yet) made repaintNow true, so the GPU window
// repainted the retained paused frame: an extra paint and swap. Only a WITHDRAWAL repaints at once while playing: the label
// hidden, or a measured rate reset because frames stopped (the reset sets the flag; the next push consumes it).
TEST(PlaybackInfoLabel, R2P2A2OnlyAWithdrawalRepaintsWhilePlaying)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    ASSERT_FALSE(push.contains(QStringLiteral("m_playbackInfoFpsShown <= 0.0")));
    // r3 pass-2 A1: a stall (no draw for > 500 ms after one) is no Play-from-paused start: the flag needs a draw first.
    ASSERT_TRUE(push.contains(QStringLiteral(
        "const bool repaintNow = !ui->actionPlay->isChecked() || m_lookLabelOverlayText.isEmpty() || m_playbackInfoRateWithdrawn"
        " || m_playbackFramesStalled;")));
    // The push never clears it (a look-line push while the info relabel waits must not eat the withdrawal); the info relabel
    // clears it after its own push, or on each early return past the gate (nothing to withdraw).
    ASSERT_FALSE(push.contains(QStringLiteral("m_playbackInfoRateWithdrawn = false;")));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_EQ(3, static_cast<int>(update.count(QStringLiteral("m_playbackInfoRateWithdrawn = false;"))));
    ASSERT_TRUE(update.lastIndexOf(QStringLiteral("m_playbackInfoRateWithdrawn = false;"))
                > update.indexOf(QStringLiteral("pushLookLabelOverlay();")));
    ASSERT_TRUE(update.indexOf(QStringLiteral("m_playbackInfoRateWithdrawn = false;"))
                > update.indexOf(QStringLiteral("m_playbackInfoInputsDirty = true;")));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    const int setAt = tick.indexOf(QStringLiteral("m_playbackInfoRateWithdrawn = true;"));
    ASSERT_TRUE(setAt >= 0);
    ASSERT_TRUE(tick.indexOf(QStringLiteral("fpsWasMeasured")) < setAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackInfoRateWithdrawn = true;"))));
}

// r2 pass-3 A1 (c65933cb): updateLookLabel composed the info lines itself and pushed them outside the 250 ms relabel gate, so
// a field toggle then the fullscreen label off/on relabelled info 80 ms apart. updateLookLabel never composes info: it pushes the
// look line with the CACHED info (a hide is a withdrawal: the overlay is empty and repaints at once), and on a route change asks
// updatePlaybackInfoLabel, which is gated while playing. The info text changes only inside updatePlaybackInfoLabel.
TEST(PlaybackInfoLabel, R3A1UpdateLookLabelNeverComposesInfo)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updateLookLabel("));
    ASSERT_FALSE(update.isEmpty());
    ASSERT_FALSE(update.contains(QStringLiteral("playback_info_label::compose(")));
    ASSERT_FALSE(update.contains(QStringLiteral("playbackInfoFacts(")));
    ASSERT_FALSE(update.contains(QStringLiteral("m_playbackInfoText =")));
    // The one writer of the info text is the gated relabel.
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackInfoText ="))));
    const QString relabel = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_TRUE(relabel.contains(QStringLiteral("m_playbackInfoText = overlay;")));
    // A route change (the corner label shown or hidden) asks the gated relabel, after the look line's own push.
    const int routeAt = update.indexOf(QStringLiteral("const bool routeChanged = fullscreenShown != m_lookLabelFullscreenShown;"));
    const int pushAt = update.indexOf(QStringLiteral("pushLookLabelOverlay();"));
    const int askAt = update.indexOf(QStringLiteral("if( routeChanged ) updatePlaybackInfoLabel();"));
    ASSERT_TRUE(routeAt >= 0);
    ASSERT_TRUE(pushAt > routeAt);
    ASSERT_TRUE(askAt > pushAt);
    // Never the forced (withdrawal) relabel: that bypass belongs to the fps meter's reset alone (R3A2...).
    ASSERT_FALSE(update.contains(QStringLiteral("updatePlaybackInfoLabel( true )")));
}

// r2 pass-3 A2 (c65933cb): a reset deferred by the playing gate kept m_playbackInfoRateWithdrawn set; a new measured rate did not
// cancel it, so the later push of an ordinary "25.0/25 fps" relabel repainted the retained GPU frame (an extra playing paint), and
// the withdrawal itself waited for the gate while stalled. (a) A measured rate is not a withdrawal: the fps gate clears the flag
// when it takes the new snapshot. (b) The withdrawal relabel is forced past the playing gate (it needs a > 500 ms draw gap first,
// so it runs at most 2 Hz on its own); every other caller stays gated.
TEST(PlaybackInfoLabel, R3A2WithdrawalIsPromptAndAMeasuredRateCancelsIt)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    // (a) right after the gate's snapshot, before the gate's flush.
    const int snapAt = tick.indexOf(QStringLiteral("m_playbackInfoFpsShown = smoothedFps;"));
    const int cancelAt = tick.indexOf(QStringLiteral("m_playbackInfoRateWithdrawn = false;"), snapAt);
    const int gateFlushAt = tick.indexOf(QStringLiteral("flushPlaybackInfoIfDue();"), snapAt);
    ASSERT_TRUE(snapAt >= 0);
    ASSERT_TRUE(cancelAt > snapAt);
    ASSERT_TRUE(gateFlushAt > cancelAt);
    // (b) the reset forces its relabel; it is the only forced caller.
    const int setAt = tick.indexOf(QStringLiteral("m_playbackInfoRateWithdrawn = true;"));
    const int forcedAt = tick.indexOf(QStringLiteral("updatePlaybackInfoLabel( true );"));
    ASSERT_TRUE(setAt >= 0);
    ASSERT_TRUE(forcedAt > setAt);
    ASSERT_TRUE(forcedAt < snapAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("updatePlaybackInfoLabel( true )"))));
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void updatePlaybackInfoLabel( bool forceWithdrawal = false );")));
    const QString relabel = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_TRUE(relabel.contains(QStringLiteral("if( !forceWithdrawal && playback_info_label::playingRelabelDeferred(")));
    // The gated flush never forces.
    const QString flush = functionBody(source, QStringLiteral("void MainWindow::flushPlaybackInfoIfDue("));
    ASSERT_FALSE(flush.contains(QStringLiteral("updatePlaybackInfoLabel( true )")));
}

// r3 pass-1 A1 (9c9941cd): the GPU texture route clamps an x8 request to 1 and presents Full, but the presented request's
// scale (the EFFECTIVE 1) was compared with the requested (policy) 8, so presentedValid was false and both info surfaces and the
// toolbar indicator read "Eighth" instead of "Eighth->Full". The presented request carries its POLICY scale too, and the match
// is on that (playback_info_label::presentedScaleBelongsToRequest), for the label, its relabel key and the toolbar sibling.
TEST(PlaybackInfoLabel, R3P1A1ClampedRequestShowsThePresentedScale)
{
    // The clamp case: asked 8, the presented request was asked 8 too, presented Full.
    ASSERT_TRUE(playback_info_label::presentedScaleBelongsToRequest(true, 8, 8, 1));
    ASSERT_TRUE(playback_info_label::presentedScaleBelongsToRequest(true, 2, 2, 2));
    // Another request's frame, no presented frame, or an unknown active scale: not shown.
    ASSERT_FALSE(playback_info_label::presentedScaleBelongsToRequest(true, 4, 8, 1));
    ASSERT_FALSE(playback_info_label::presentedScaleBelongsToRequest(false, 8, 8, 1));
    ASSERT_FALSE(playback_info_label::presentedScaleBelongsToRequest(true, 8, 8, 3));
    ASSERT_FALSE(playback_info_label::presentedScaleBelongsToRequest(true, 0, 0, 1));
    playback_info_label::Facts f = ownerFacts();
    f.requestedScale = 8;
    f.presentedScale = 1;
    f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, 8, 8, 1);
    ASSERT_TRUE(playback_info_label::compose(f, playback_info_label::Toggles(), true)
                    .contains(dot() + QStringLiteral("Eighth->Full") + dot()));

    const QString thread = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.h"));
    ASSERT_TRUE(thread.contains(QStringLiteral("int playbackScaleFactorPolicy = 0;")));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int effectiveAt = source.indexOf(QStringLiteral("requestContext.playbackScaleFactor = effectivePlaybackScaleFactorForRequest();"));
    const int policyAt = source.indexOf(QStringLiteral("requestContext.playbackScaleFactorPolicy = playbackScaleFactorPolicyDecision();"));
    ASSERT_TRUE(effectiveAt >= 0);
    ASSERT_TRUE(policyAt > effectiveAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("playbackScaleFactorPolicy = "))));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral("playback_info_label::presentedScaleBelongsToRequest(")));
    ASSERT_TRUE(facts.contains(QStringLiteral("m_lastPresentedRequestContext.playbackScaleFactorPolicy")));
    // r6: each call site's whole argument list, anchored on its own statement (the contextValid bool, then the asked scale).
    ASSERT_TRUE(facts.contains(QStringLiteral(
        "facts.presentedValid = playback_info_label::presentedScaleBelongsToRequest(\n"
        "        m_lastPresentedRequestContextValid, m_lastPresentedRequestContext.playbackScaleFactorPolicy,\n"
        "        facts.requestedScale, activeScale );")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "const bool presentedBelongs = playback_info_label::presentedScaleBelongsToRequest(\n"
        "            m_lastPresentedRequestContextValid, m_lastPresentedRequestContext.playbackScaleFactorPolicy,\n"
        "            requestedScale, activeScale );")));
    ASSERT_FALSE(facts.contains(QStringLiteral("m_lastPresentedRequestContext.playbackScaleFactor ==")));
    const QString indicator = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackQualityIndicator("));
    ASSERT_TRUE(indicator.contains(QStringLiteral("playback_info_label::presentedScaleBelongsToRequest(")));
    ASSERT_FALSE(indicator.contains(QStringLiteral("m_lastPresentedRequestContext.playbackScaleFactor == requestedScale")));
    const QString key = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(key.contains(QStringLiteral("inputs.requestContextScale = m_lastPresentedRequestContext.playbackScaleFactorPolicy;")));
}

// r3 pass-2 A1 (a271daee): while playing the GPU window only STORES a changed label for the next frame's paint. Frames stall, FPS
// and DF are toggled off: the gated flush stores the text without the rate (repaintNow false), the reset then skips the withdrawal
// (the fps toggle is off), and the old measured rate stays on screen. Once frames stop (the meter's reset after a draw, while
// playing) every push repaints at once until the next draw, and the stall's entry pushes the stored label once, so a label stored
// for a frame that never comes is painted; the GPU window repaints an equal text that it has not drawn yet.
TEST(PlaybackInfoLabel, R3P2A1StalledFramesPaintTheStoredLabel)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    ASSERT_TRUE(push.contains(QStringLiteral(
        "const bool repaintNow = !ui->actionPlay->isChecked() || m_lookLabelOverlayText.isEmpty() || m_playbackInfoRateWithdrawn"
        " || m_playbackFramesStalled;")));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    // INFO-2 r5 (r5 pass A3): the stall entry reads the label's expected-period rule (InfoTwoR5A3b pins its arguments)
    const int enteredAt = tick.indexOf(QStringLiteral("const bool stallEntered = playback_info_label::labelFramesStallEntered( ui->actionPlay->isChecked(), hasDraw,"));
    const int setAt = tick.indexOf(QStringLiteral("if( stallEntered ) m_playbackFramesStalled = true;"));
    const int pushAt = tick.indexOf(QStringLiteral("if( stallEntered && m_lookLabelFullscreenShown ) pushLookLabelOverlay();"));
    ASSERT_TRUE(enteredAt >= 0);
    ASSERT_TRUE(setAt > enteredAt);
    ASSERT_TRUE(pushAt > setAt);
    // Paused is not a stall (it repaints anyway), and the next draw ends the stall.
    ASSERT_TRUE(tick.contains(QStringLiteral("else if( !ui->actionPlay->isChecked() ) m_playbackFramesStalled = false;")));
    const int drawAt = tick.indexOf(QStringLiteral("lastDrawTime = nowTime;"));
    ASSERT_TRUE(drawAt >= 0);
    ASSERT_TRUE(tick.indexOf(QStringLiteral("m_playbackFramesStalled = false;"), drawAt) > drawAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackFramesStalled = true;"))));
    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString set = functionBody(gpu, QStringLiteral("bool GpuDisplayWindow::setLookLabelIfActive("));
    const int equalAt = set.indexOf(QStringLiteral("if ( win->m_lookLabelText == text )"));
    const int undrawnAt = set.indexOf(QStringLiteral("if ( repaintNow && win->m_lookLabelDrawnText != text ) win->update();"));
    ASSERT_TRUE(equalAt >= 0);
    ASSERT_TRUE(undrawnAt > equalAt);
}

// r3 pass-2 A2 (a271daee): LMMSE selected (use_amaze=4) passes the GPU AMaZE eligibility, GPU AMaZE renders the frame, and the
// label read "LMMSE (GPU)". The GPU debayer flag names what ran: "LMMSE->AMaZE (GPU)" (selected -> ran, the scale field's form).
TEST(PlaybackInfoLabel, R3P2A2GpuDebayerNamesWhatRan)
{
    playback_info_label::Facts f = ownerFacts();
    f.debayer = QStringLiteral("LMMSE");
    f.debayerOnGpu = true;
    f.gpuDebayer = QStringLiteral("AMaZE");
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE->AMaZE (GPU)"), playback_info_label::debayerField(f));
    f.debayer = QStringLiteral("AMaZE");
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE (GPU)"), playback_info_label::debayerField(f));
    f.debayer = QStringLiteral("Bilinear");
    f.gpuDebayer = QStringLiteral("Bilinear");
    ASSERT_QSTR_EQ(QStringLiteral("Bilinear (GPU)"), playback_info_label::debayerField(f));
    f.debayer = QString();
    ASSERT_QSTR_EQ(QStringLiteral("Bilinear (GPU)"), playback_info_label::debayerField(f));
    // On the CPU: the selected name alone.
    f.debayer = QStringLiteral("LMMSE");
    f.debayerOnGpu = false;
    f.gpuDebayer = QString();
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE"), playback_info_label::debayerField(f));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral(
        "facts.gpuDebayer = m_lastPresentedFrameUsedGpuAmazeDebayer ? QStringLiteral( \"AMaZE\" )")));
}

// r2 adversary A2 (deeae9f4, advisory): a carriage return is a line break too: logForm leaves one line, compose adds none.
TEST(PlaybackInfoLabel, R2A2CarriageReturnsNeverBreakALine)
{
    const QString log = playback_info_label::logForm(QStringLiteral("GPU\rCPU\r\nX\nY"));
    ASSERT_FALSE(log.contains(QLatin1Char('\r')));
    ASSERT_FALSE(log.contains(QLatin1Char('\n')));
    ASSERT_QSTR_EQ(QStringLiteral("GPU / CPU / X / Y"), log);
    playback_info_label::Facts f = ownerFacts();
    f.processingBadge = QStringLiteral("A\rB");
    const QString text = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    ASSERT_FALSE(text.contains(QLatin1Char('\r')));
    ASSERT_EQ(2, static_cast<int>(text.split(QLatin1Char('\n')).size()));
}

// r1 adversary A2 (06898800): with RAW corrections off (fix_raw=0) llrawproc never runs, so the selected Dual-ISO mode is not
// applied: "Dual-ISO on" only while both are on, and the RAW corrections switch relabels.
TEST(PlaybackInfoLabel, R1A2DualIsoOnNeedsRawCorrections)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    // INFO-2 r2 (pass 1 A5): the field reads the displayed image's own state (playbackInfoDualIsoOn); the r1 A2 rule moved to the live reader
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.dualIsoOn = playbackInfoDualIsoOn();")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "return m_pMlvObject && llrpGetFixRawMode( m_pMlvObject ) != 0 && llrpGetDualIsoMode( m_pMlvObject ) != 0;")));
    const QString rawFix = functionBody(source, QStringLiteral("void MainWindow::on_checkBoxRawFixEnable_clicked("));
    ASSERT_TRUE(rawFix.contains(QStringLiteral("updatePlaybackInfoLabel();")));
}

// r1 adversary A5 (06898800, advisory): a field holding a newline must not add a line: compose stays at two lines.
TEST(PlaybackInfoLabel, R1A5FieldNewlinesNeverAddLines)
{
    playback_info_label::Facts f = ownerFacts();
    f.processingBadge = QStringLiteral("A\nB\nC");
    f.debayer = QStringLiteral("X\nY");
    const QString text = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    ASSERT_EQ(2, static_cast<int>(text.split(QLatin1Char('\n')).size()));
    ASSERT_TRUE(text.startsWith(QStringLiteral("A B C processing") + dot() + QStringLiteral("GPU display")));
    ASSERT_TRUE(text.contains(QStringLiteral("X Y (GPU)")));
}

// r7 adversary pass 10 A1 (235e3275): non-Dual-ISO clip, CPU playback at scale 2 with AMaZE selected. The scaled CPU route bins
// the Bayer (pl_downsample_bayer_to_rgb_2x, video_mlv.c) and never runs AMaZE, yet both surfaces read "AMaZE". A CPU frame below
// full scale names the scaled route; scales 4 and 8 share it; full scale and the GPU forms are unchanged.
TEST(PlaybackInfoLabel, R7P10A1ScaledCpuFrameNeverNamesTheSelectedDebayerAsRan)
{
    playback_info_label::Facts f = ownerFacts();
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.dualIsoClip = false;
    f.debayer = QStringLiteral("AMaZE");
    f.debayerOnGpu = false;
    f.gpuDebayer = QString();
    for (int scale : {2, 4, 8}) {
        f.requestedScale = scale;
        f.presentedScale = scale;
        f.presentedValid = true;
        ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Scaled"), playback_info_label::debayerField(f));
        const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
        const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
        ASSERT_TRUE(overlay.contains(QStringLiteral("AMaZE->Scaled")));
        ASSERT_TRUE(twin.contains(QStringLiteral("AMaZE->Scaled")));
        ASSERT_FALSE(overlay.section(QLatin1Char('\n'), 0, 0).endsWith(dot() + QStringLiteral("AMaZE")));
    }
    // the scale the scale field shows: a presented Full frame of a Half request ran full scale, so the selected name stands
    f.requestedScale = 2;
    f.presentedScale = 1;
    f.presentedValid = true;
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
    // no presented frame of this request yet: the requested scale is the one shown
    f.presentedValid = false;
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Scaled"), playback_info_label::debayerField(f));
    // full scale on the CPU: the selected debayer ran
    f.requestedScale = 1;
    f.presentedScale = 1;
    f.presentedValid = true;
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
    // scale unknown (0): no claim beyond the selected name
    f.requestedScale = 0;
    f.presentedScale = 0;
    f.presentedValid = false;
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
    // the GPU forms are unchanged at a reduced scale (the GPU names what it ran)
    f.requestedScale = 2;
    f.presentedScale = 2;
    f.presentedValid = true;
    f.debayerOnGpu = true;
    f.gpuDebayer = QStringLiteral("AMaZE");
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE (GPU)"), playback_info_label::debayerField(f));
    f.gpuDebayer = QString();
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE (GPU)"), playback_info_label::debayerField(f));
}

// r12 adversary A1 (ff6a22ab): 1920x1088 24-fps HQ Dual-ISO clip, CPU 8-bit preview, fast playback processing on, Full playback
// scale, Preview Resolution=Half, LMMSE selected. The x1 half/quarter proxy (video_mlv.c mlv_render_scaled_rgb16_x1_half_preview_core)
// debayers bilinear (debayerBasicU16) at reduced dimensions and upscales, while the output scale stays 1, so both surfaces read
// "LMMSE". The presented frame's own route code names what ran: codes 6/7 the half proxy, 9/10 the quarter proxy.
TEST(PlaybackInfoLabel, R12A1ReducedProxyFrameNamesTheProxyDebayerNotTheSelected)
{
    playback_info_label::Facts f = ownerFacts();
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.debayer = QStringLiteral("LMMSE");
    f.debayerOnGpu = false;
    f.gpuDebayer = QString();
    f.requestedScale = 1;
    f.presentedScale = 1;
    f.presentedValid = true;
    f.dualIsoClip = true;
    f.dualIsoOn = true;
    f.width = 1920;
    f.height = 1088;
    struct RouteCase { int route; const char *expected; };
    const RouteCase cases[] = {
        { 6, "LMMSE->Bilinear (Half proxy)" },
        { 7, "LMMSE->Bilinear (Half proxy)" },
        { 9, "LMMSE->Bilinear (Quarter proxy)" },
        { 10, "LMMSE->Bilinear (Quarter proxy)" },
    };
    for (const RouteCase &c : cases) {
        f.presentedRoute = c.route;
        ASSERT_QSTR_EQ(QString::fromLatin1(c.expected), playback_info_label::debayerField(f));
        const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
        const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
        const QString overlayLineA = overlay.section(QLatin1Char('\n'), 0, 0);
        const QString twinLineA = twin.section(QLatin1Char('\n'), 0, 0);
        ASSERT_FALSE(overlayLineA.endsWith(dot() + QStringLiteral("LMMSE")));
        ASSERT_FALSE(twinLineA.endsWith(dot() + QStringLiteral("LMMSE")));
        ASSERT_TRUE(overlayLineA.endsWith(QString::fromLatin1(c.expected)));
        ASSERT_TRUE(twinLineA.endsWith(QString::fromLatin1(c.expected)));
    }
    // the full-recon route (0) and a code that is no x1 proxy leave the selected name standing at full scale
    for (int route : {0, 2, 3, 4, 8, -1, 99}) {
        f.presentedRoute = route;
        ASSERT_QSTR_EQ(QStringLiteral("LMMSE"), playback_info_label::debayerField(f));
    }
    // Bilinear selected: the proxy ran the selected algorithm, at the proxy's resolution
    f.presentedRoute = 6;
    f.debayer = QStringLiteral("Bilinear");
    ASSERT_QSTR_EQ(QStringLiteral("Bilinear (Half proxy)"), playback_info_label::debayerField(f));
    // no selected name known: the proxy still names what ran
    f.debayer = QString();
    f.presentedRoute = 9;
    ASSERT_QSTR_EQ(QStringLiteral("Bilinear (Quarter proxy)"), playback_info_label::debayerField(f));
    // the GPU forms are unchanged (the GPU names what it ran)
    f.debayer = QStringLiteral("LMMSE");
    f.presentedRoute = 6;
    f.debayerOnGpu = true;
    f.gpuDebayer = QStringLiteral("AMaZE");
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE->AMaZE (GPU)"), playback_info_label::debayerField(f));
}

// r12 adversary A1 siblings (MainWindow.cpp playbackInfoFacts, refreshPlaybackInfoOnInputChange): the route is read from the
// presented frame's own telemetry, and only from a frame whose processed stage ran (the tag is thread-local and is not reset by
// the GPU debayered routes); a route change relabels like any other info input.
TEST(PlaybackInfoLabel, R12A1PresentedRouteIsReadFromThePresentedFrame)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.presentedRoute = presentedPlaybackRouteCode();")));
    const QString route = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackRouteCode("));
    ASSERT_TRUE(route.contains(QStringLiteral("m_lastPresentedStageTimingTelemetry")));
    ASSERT_TRUE(route.contains(QStringLiteral("\"processed16_stage_measured\"")));
    ASSERT_TRUE(route.contains(QStringLiteral("\"render_thread_phase4b_path\"")));
    ASSERT_FALSE(route.contains(QStringLiteral("mlv_phase4bv2_last_path_taken")));
    const QString inputs = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(inputs.contains(QStringLiteral("inputs.presentedRoute = presentedPlaybackRouteCode();")));
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("presentedRoute == o.presentedRoute")));
}

// r12 adversary pass 13 A1 (c58f5bd8): ordinary 1920x1088 clip, CPU presentation, receipt AMaZE with Don't Switch Debayer, fast
// playback processing on, MLVAPP_PLAYBACK_SCALE_FACTOR=2, Zoom Fit off. OutputDebayered16 reconstructs full-size AMaZE, the prep
// refuses the reduction (factor 1), and the render thread reports the requested 2: both surfaces read "Half" and
// "AMaZE->Scaled" over a full-resolution AMaZE frame. A CPU prep frame is shown at the render's achieved size times the prep factor.
TEST(PlaybackInfoLabel, R12P13A1CpuPrepFrameNamesTheScaleItWasShownAt)
{
    // the refused prep: full-size render (1920 of 1920), factor 1 -> Full, though the render thread reported 2
    ASSERT_EQ(1, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 1));
    // the prep's own reduction of a full-size render, and of a render that consumed a reduced recon
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 2));
    ASSERT_EQ(4, playback_info_label::presentedScaleOfCpuPrepRoute(4, 1920, 1920, 4));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 960, 1));
    ASSERT_EQ(4, playback_info_label::presentedScaleOfCpuPrepRoute(4, 1920, 960, 2));
    // unreadable or impossible inputs keep the render's own report
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 0, 1920, 1));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 0, 1));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 3840, 1));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 0));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 3));
    ASSERT_EQ(8, playback_info_label::presentedScaleOfCpuPrepRoute(8, 1920, 1920, 16));
    // the finding's label: requested Half, shown Full -> "Half->Full" and the selected AMaZE ran at full size
    playback_info_label::Facts f = ownerFacts();
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.dualIsoClip = false;
    f.debayer = QStringLiteral("AMaZE");
    f.debayerOnGpu = false;
    f.gpuDebayer = QString();
    f.requestedScale = 2;
    f.presentedScale = playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 1);
    f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, 2, f.requestedScale, f.presentedScale);
    ASSERT_QSTR_EQ(QStringLiteral("Half->Full"), playback_info_label::scaleField(f));
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
    // the MainWindow sites read the one accessor (label facts, relabel inputs, toolbar indicator)
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString shown = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackScaleShown("));
    ASSERT_TRUE(shown.contains(QStringLiteral("\"playback_prep_cpu_route_active\"")));
    ASSERT_TRUE(shown.contains(QStringLiteral("\"render_thread_source_width\"")));
    ASSERT_TRUE(shown.contains(QStringLiteral("\"render_thread_rendered_width\"")));
    ASSERT_TRUE(shown.contains(QStringLiteral("\"playback_prep_reduced_factor\"")));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral("const int activeScale = presentedPlaybackScaleShown();")));
    const QString indicator = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackQualityIndicator("));
    ASSERT_TRUE(indicator.contains(QStringLiteral("const int activeScale = presentedPlaybackScaleShown();")));
    ASSERT_FALSE(indicator.contains(QStringLiteral("const int activeScale = m_lastPresentedPlaybackScaleFactorActive;")));
}

// r12 adversary pass 14 A1 (b8b8f430): Quality mode, MLVAPP_PLAYBACK_SCALE_FACTOR=2, CPU prep, Zoom Fit off then on. Both frames
// report active scale 2 and render 1920 wide; the prep factor goes 1 -> 2. The indicator cache compared the raw active scale (2
// both times) and returned before the corrected accessor ran, so the toolbar kept "Half res->Full res" over a Half frame.
// The cache keys on the scale the indicator shows, the same accessor its label reads.
TEST(PlaybackInfoLabel, R12P14A1IndicatorCacheKeysOnTheShownScale)
{
    // the two frames of the finding: same raw report, different shown scale
    ASSERT_EQ(1, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 1));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 2));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString indicator = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackQualityIndicator("));
    const int cacheAt = indicator.indexOf(QStringLiteral("const PlaybackQualityIndicatorCache currentCache"));
    ASSERT_TRUE(cacheAt >= 0);
    const int cacheEnd = indicator.indexOf(QStringLiteral("};"), cacheAt);
    ASSERT_TRUE(cacheEnd > cacheAt);
    const QString cache = indicator.mid(cacheAt, cacheEnd - cacheAt);
    ASSERT_TRUE(cache.contains(QStringLiteral("presentedPlaybackScaleShown(),")));
    ASSERT_FALSE(cache.contains(QStringLiteral("m_lastPresentedPlaybackScaleFactorActive")));
    // the cache compare still reads that field, so a shown-scale change misses the cache and relabels
    ASSERT_TRUE(indicator.contains(QStringLiteral("currentCache.lastPresentedPlaybackScaleFactorActive")));
}

// r12 adversary pass 13 A2 (c58f5bd8): previous Play EMA 40 ms, last draw at .000, Stop at .100, Play at .450, first new draw at
// .458. The first draw smoothed the 458 ms cross-Play gap into the old average (81.8 ms, 12.2 fps), so the relabel near .700
// showed a rate though only one draw belonged to this Play. The first draw of a Play feeds no interval; the next one seeds it.
TEST(PlaybackInfoLabel, R12P13A2NewPlayRateWaitsForAnIntervalInsideThisPlay)
{
    double ema = 40.0;                       // the previous Play's average
    // on_actionPlay_toggled drops the average; the first draw of the new Play feeds nothing
    ema = 0.0;
    int interval = playback_fps_meter::meterIntervalMs(true, true, 458);
    ASSERT_EQ(0, interval);
    ema = playback_fps_meter::smoothedFrameMs(ema, interval);
    ASSERT_TRUE(ema <= 0.0);                 // unmeasured: the corner reads "--"
    // the second draw, 40 ms later inside this Play, seeds the average from its own interval
    interval = playback_fps_meter::meterIntervalMs(false, true, 40);
    ASSERT_EQ(40, interval);
    ema = playback_fps_meter::smoothedFrameMs(ema, interval);
    ASSERT_TRUE(ema > 39.9 && ema < 40.1);
    // no previous draw at all: nothing to measure
    interval = playback_fps_meter::meterIntervalMs(false, false, 123);
    ASSERT_EQ(0, interval);
    // the wiring: the first draw after a toggle consumes the flag, drops the average and feeds meterIntervalMs
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int drawAt = source.indexOf(QStringLiteral("const bool firstDrawOfPlay = m_playbackFpsMeterNewPlay;"));
    ASSERT_TRUE(drawAt >= 0);
    const QString draw = source.mid(drawAt, 600);
    ASSERT_TRUE(draw.contains(QStringLiteral("m_playbackFpsMeterNewPlay = false;")));
    ASSERT_TRUE(draw.contains(QStringLiteral("if( firstDrawOfPlay ) m_playbackFpsEmaFrameMs = 0.0;")));
    ASSERT_TRUE(draw.contains(QStringLiteral("playback_fps_meter::meterIntervalMs(")));
}

// r7 adversary pass 11 A1 (045434fc): Stop at t=100 ms, Play at t=450 ms with no idle tick between: the corner kept the last
// Play's measured 23.8 (only the > 500 ms idle reset zeroed it) and composed "23.8/24 fps" before this Play measured a frame.
// The Play toggle drops the snapshot BEFORE the relabel it triggers, so a new Play reads "--" until its own measurement.
TEST(PlaybackInfoLabel, R7P11A1APlayToggleDropsThePreviousPlaysRate)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString toggled = functionBody(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    ASSERT_FALSE(toggled.isEmpty());
    // r12 (pass 13 A2): the drop still precedes the relabel it triggers; the meter re-arm sits between them
    const int dropAt = toggled.indexOf(QStringLiteral("m_playbackInfoFpsShown = 0.0;"));
    ASSERT_TRUE(dropAt >= 0);
    const int relabelAt = toggled.indexOf(QStringLiteral("updatePlaybackInfoLabel();"), dropAt);
    ASSERT_TRUE(relabelAt > dropAt);
    const QString between = toggled.mid(dropAt, relabelAt - dropAt);
    ASSERT_TRUE(between.contains(QStringLiteral("m_playbackFpsEmaFrameMs = 0.0;")));
    ASSERT_TRUE(between.contains(QStringLiteral("m_playbackFpsMeterNewPlay = true;")));
    // the composed form for a new Play with no snapshot is "--/24 fps"
    playback_info_label::Facts f = ownerFacts();
    f.playing = true;
    f.achievedFps = 0.0;
    ASSERT_QSTR_EQ(QStringLiteral("--/24 fps"), playback_info_label::fpsField(f));
}

namespace
{

// The DEFINITION of a C function (video_mlv.c forward-declares some, and a declaration ends in ';' before any '{').
QString definitionBody(const QString &source, const QString &signature)
{
    int at = source.indexOf(signature);
    while ( at >= 0 ) {
        const int brace = source.indexOf(QLatin1Char('{'), at);
        const int semi = source.indexOf(QLatin1Char(';'), at);
        if ( brace >= 0 && ( semi < 0 || brace < semi ) ) {
            const int end = source.indexOf(QStringLiteral("\n}\n"), at);
            return source.mid(at, end > at ? end - at : -1);
        }
        at = source.indexOf(signature, at + signature.size());
    }
    ASSERT_TRUE(false);
    return QString();
}

// The presented facts of a CPU 8-bit frame at Full scale that passes every route guard.
playback_info_label::PresentedRouteFacts cpuScale1RouteFacts(int routeTag)
{
    playback_info_label::PresentedRouteFacts r;
    r.contextValid = true;
    r.activeScale = 1;
    r.gpuDebayer = false;
    r.processedStageMeasured = true;
    r.direct8 = false;
    r.gpuRecon = false;
    r.routeTag = routeTag;
    return r;
}

playback_info_label::Facts cpuFullScaleFacts(const QString &selected)
{
    playback_info_label::Facts f = ownerFacts();
    f.gpuDisplay = false;
    f.processingBadge = QStringLiteral("CPU");
    f.debayer = selected;
    f.debayerOnGpu = false;
    f.gpuDebayer = QString();
    f.requestedScale = 1;
    f.presentedScale = 1;
    f.presentedValid = true;
    return f;
}

} // namespace

// r13 keys B1 (opus key3, fable, sol on 866b3422), catalogue row L-07 (label-truth): M16 HQ Dual-ISO clip, Full scale, Preview
// Resolution Auto. Play: the x1 proxy writes route 6 on the render thread. Set Preview Resolution Full: the proxy no longer
// engages and direct-8 renders each frame at full resolution with the selected AMaZE, but the scale-1 direct-8 render never
// wrote the thread-local tag, so each frame was stored in the processed-8 cache with the stale 6. Enter fullscreen: the same-frame
// redraw is a cache hit (processed8_direct_path_active=false, processed16_stage_measured=true), the cache replays 6, and both
// surfaces read "AMaZE->Bilinear (Half proxy)" over a full-resolution AMaZE frame. The engine is not linked into console_tests,
// so the engine half is pinned as source text (the reset on each scale-1 8-bit route, before the cache lookup and the render that
// the stores read) and the label half runs on the replayed facts: the cache now replays route 0, and the label names AMaZE.
TEST(PlaybackInfoLabel, R13B1CachedDirect8FrameReplaysRouteZeroNotAnOlderProxy)
{
    const QString engine = readRepoFile(QStringLiteral("src/mlv/video_mlv.c"));
    const QString reset = QStringLiteral("g_mlv_phase4bv2_path_taken = 0;");
    // (1) the playback entry clears the tag at scale 1 before the cache lookup and before the direct-8 render and store
    const QString entry = definitionBody(engine, QStringLiteral("getMlvProcessedFrame8_with_scale("));
    const int guardAt = entry.indexOf(QStringLiteral("if (normalizedScale <= 1)\n    {\n        ") + reset);
    ASSERT_TRUE(guardAt >= 0);
    const int lookupAt = entry.indexOf(QStringLiteral("mlv_processed_frame_8bit_cache_try_copy("));
    const int renderAt = entry.indexOf(QStringLiteral("mlv_render_processed_frame8_direct_with_processing(video,"));
    const int storeAt = entry.indexOf(QStringLiteral("const int stored_phase4b_path = mlv_phase4bv2_last_path_taken();"));
    ASSERT_TRUE(lookupAt > guardAt);
    ASSERT_TRUE(renderAt > guardAt);
    ASSERT_TRUE(storeAt > renderAt);
    // (2) the direct-8 render clears it in its scale-1 branch, before the full-resolution debayer (the prefetch worker stores
    // its own thread's tag after calling it, so the entry reset alone would not cover the worker)
    const QString direct = definitionBody(engine, QStringLiteral("static int mlv_render_processed_frame8_direct_with_processing(mlvObject_t * video,"));
    const int scale1At = direct.indexOf(QStringLiteral("get_mlv_raw_frame_debayered(video,"));
    ASSERT_TRUE(scale1At >= 0);
    const int elseAt = direct.lastIndexOf(QStringLiteral("else\n    {"), scale1At);
    ASSERT_TRUE(elseAt >= 0);
    ASSERT_TRUE(direct.mid(elseAt, scale1At - elseAt).contains(reset));
    // (3) the class sibling: the reconned-raw scale-1 render (its caller stores the tag too) clears it before its debayer
    const QString reconned = definitionBody(engine, QStringLiteral("static int mlv_render_processed_frame8_direct_with_processing_from_reconned_raw("));
    const int eqAt = reconned.indexOf(QStringLiteral("if (eff_scale == 1)"));
    const int basicAt = reconned.indexOf(QStringLiteral("debayerBasicU16RecordingKernelMilliseconds("), eqAt);
    ASSERT_TRUE(eqAt >= 0);
    ASSERT_TRUE(basicAt > eqAt);
    ASSERT_TRUE(reconned.mid(eqAt, basicAt - eqAt).contains(reset));
    // (4) the scale > 1 routes keep their tag (it picks the x4/x8 Cubic resize): the entry reset is guarded by scale
    ASSERT_FALSE(entry.mid(0, guardAt).contains(reset));

    // the replayed facts of the fullscreen redraw: a cache hit at Full scale, direct-8 flag clear, processed stage measured
    playback_info_label::PresentedRouteFacts replay = cpuScale1RouteFacts(0);
    playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
    f.dualIsoClip = true;
    f.dualIsoOn = true;
    f.presentedRoute = playback_info_label::presentedRouteOfFrame(replay);
    ASSERT_EQ(0, f.presentedRoute);
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
    const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
    ASSERT_FALSE(overlay.contains(QStringLiteral("proxy")));
    ASSERT_FALSE(twin.contains(QStringLiteral("proxy")));
    ASSERT_TRUE(overlay.section(QLatin1Char('\n'), 0, 0).endsWith(dot() + QStringLiteral("AMaZE")));
    ASSERT_TRUE(twin.section(QLatin1Char('\n'), 0, 0).endsWith(dot() + QStringLiteral("AMaZE")));
    // the label trusts a replayed tag that passes every guard, which is why the engine must replay 0: the pre-r13 replay of 6
    replay.routeTag = 6;
    f.presentedRoute = playback_info_label::presentedRouteOfFrame(replay);
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Bilinear (Half proxy)"), playback_info_label::debayerField(f));
}

// r13 hardening H-a (key3 H2): R12A1PresentedRouteIsReadFromThePresentedFrame pinned only processed16_stage_measured and the
// tag key; deleting the direct-8, GPU-recon or scale guard kept it green. The guards now live in the pure presentedRouteOfFrame,
// and each one fails a case below when it is deleted; the MainWindow accessor is pinned to feed each guard its own telemetry key.
TEST(PlaybackInfoLabel, R13HaEveryPresentedRouteGuardIsLoadBearing)
{
    // a fresh x1 proxy frame passes every guard and names its route
    ASSERT_EQ(6, playback_info_label::presentedRouteOfFrame(cpuScale1RouteFacts(6)));
    ASSERT_EQ(9, playback_info_label::presentedRouteOfFrame(cpuScale1RouteFacts(9)));
    // each guard alone withdraws the route
    playback_info_label::PresentedRouteFacts r = cpuScale1RouteFacts(6);
    r.direct8 = true;                           // a foreground direct-8 frame: full resolution, the selected debayer
    ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(r));
    r = cpuScale1RouteFacts(6);
    r.gpuRecon = true;                          // the GPU playback recon produced it
    ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(r));
    for (int scale : {0, 2, 4, 8}) {             // the x1 proxy cores run only at scale 1
        r = cpuScale1RouteFacts(6);
        r.activeScale = scale;
        ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(r));
    }
    r = cpuScale1RouteFacts(6);
    r.gpuDebayer = true;                        // GPU AMaZE or GPU bilinear debayered it
    ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(r));
    r = cpuScale1RouteFacts(6);
    r.processedStageMeasured = false;           // the CPU processed stage did not run (OutputDebayered16)
    ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(r));
    r = cpuScale1RouteFacts(6);
    r.contextValid = false;                     // no presented request context
    ASSERT_EQ(0, playback_info_label::presentedRouteOfFrame(r));
    // the label for the direct-8 case names the selected debayer
    r = cpuScale1RouteFacts(6);
    r.direct8 = true;
    playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    f.presentedRoute = playback_info_label::presentedRouteOfFrame(r);
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE"), playback_info_label::debayerField(f));
    // the wiring: each guard reads its own key of the presented frame's telemetry, and the accessor returns the pure decision
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString route = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackRouteCode("));
    ASSERT_TRUE(route.contains(QStringLiteral("route.contextValid = m_lastPresentedRequestContextValid;")));
    ASSERT_TRUE(route.contains(QStringLiteral("route.activeScale = m_lastPresentedPlaybackScaleFactorActive;")));
    ASSERT_TRUE(route.contains(QStringLiteral("route.gpuDebayer = m_lastPresentedFrameUsedGpuAmazeDebayer || m_lastPresentedFrameUsedGpuBilinearDebayer;")));
    ASSERT_TRUE(route.contains(QStringLiteral("route.processedStageMeasured = telemetryBoolValue( telemetry, \"processed16_stage_measured\" );")));
    ASSERT_TRUE(route.contains(QStringLiteral("route.direct8 = telemetryBoolValue( telemetry, \"processed8_direct_path_active\" );")));
    ASSERT_TRUE(route.contains(QStringLiteral("route.gpuRecon = telemetryBoolValue( telemetry, \"gpu_playback_recon_used\" );")));
    ASSERT_TRUE(route.contains(QStringLiteral("route.routeTag = telemetryIntValue( telemetry, \"render_thread_phase4b_path\" );")));
    ASSERT_TRUE(route.contains(QStringLiteral("return playback_info_label::presentedRouteOfFrame( route );")));
}

// r13 adversary pass 15 A1 (189dd4f9): 1920x1088 ordinary clip, receipt AMaZE, Don't Switch Debayer, CPU preview processing,
// fast playback processing on, playback scale 2 (sibling: 4), Zoom Fit on, MLVAPP_DISABLE_DEBAYERED16_RECON_REUSE=1. The reuse
// refusal debayers full-size AMaZE and the prep box-reduces the RGB by 2, so the frame is shown at Half, but AMaZE ran: both
// surfaces read "AMaZE->Scaled". A prep frame's debayer scale is the render's achieved size, never the prep's reduction after it.
TEST(PlaybackInfoLabel, R13P15A1PrepFrameDebayeredFullSizeNamesTheSelectedDebayer)
{
    // the render achieved full size: the debayer ran at 1; a reduced recon (960 of 1920) ran at 2; unreadable inputs are unknown
    ASSERT_EQ(1, playback_info_label::debayerScaleOfCpuPrepRoute(1920, 1920));
    ASSERT_EQ(2, playback_info_label::debayerScaleOfCpuPrepRoute(1920, 960));
    ASSERT_EQ(4, playback_info_label::debayerScaleOfCpuPrepRoute(1920, 480));
    ASSERT_EQ(0, playback_info_label::debayerScaleOfCpuPrepRoute(0, 1920));
    ASSERT_EQ(0, playback_info_label::debayerScaleOfCpuPrepRoute(1920, 0));
    ASSERT_EQ(0, playback_info_label::debayerScaleOfCpuPrepRoute(1920, 3840));
    ASSERT_EQ(0, playback_info_label::debayerScaleOfCpuPrepRoute(1920, 640));
    for (int scale : {2, 4}) {
        playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
        f.dualIsoClip = false;
        f.requestedScale = scale;
        f.presentedScale = playback_info_label::presentedScaleOfCpuPrepRoute(scale, 1920, 1920, scale);
        ASSERT_EQ(scale, f.presentedScale);
        f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, scale, f.requestedScale, f.presentedScale);
        f.debayerScale = playback_info_label::debayerScaleOfCpuPrepRoute(1920, 1920);
        ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
        const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
        const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
        ASSERT_FALSE(overlay.contains(QStringLiteral("->Scaled")));
        ASSERT_FALSE(twin.contains(QStringLiteral("->Scaled")));
        ASSERT_TRUE(overlay.section(QLatin1Char('\n'), 0, 0).endsWith(dot() + QStringLiteral("AMaZE")));
        // a prep frame that consumed a reduced recon still reads "->Scaled", and so does a frame with no debayer scale
        f.debayerScale = playback_info_label::debayerScaleOfCpuPrepRoute(1920, 1920 / scale);
        ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Scaled"), playback_info_label::debayerField(f));
        f.debayerScale = 0;
        ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Scaled"), playback_info_label::debayerField(f));
    }
    // the wiring: the label facts and the relabel inputs read the one accessor, and the accessor reads the prep frame's sizes
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString accessor = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackDebayerScale("));
    ASSERT_TRUE(accessor.contains(QStringLiteral("\"playback_prep_cpu_route_active\"")));
    ASSERT_TRUE(accessor.contains(QStringLiteral("\"render_thread_source_width\"")));
    ASSERT_TRUE(accessor.contains(QStringLiteral("\"render_thread_rendered_width\"")));
    ASSERT_TRUE(accessor.contains(QStringLiteral("playback_info_label::debayerScaleOfCpuPrepRoute(")));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.debayerScale = presentedPlaybackDebayerScale();")));
    const QString inputs = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(inputs.contains(QStringLiteral("inputs.debayerScale = presentedPlaybackDebayerScale();")));
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("debayerScale == o.debayerScale")));
}

// r13 adversary pass 15 A2 (189dd4f9): fullscreen GPU window, fps on, 24-fps clip. The previous Play drew, then stalled > 500 ms
// (m_playbackFramesStalled set, lastDrawTime dropped); Stop at 610 ms, Play at 910 ms with no tick between. Neither toggle cleared
// the stall, so the new Play's "--/24 fps" relabel pushed with repaintNow=true and the GPU window painted the retained frame. The
// Play toggle clears the stall flag BEFORE the relabel it triggers; a stall of the new Play is set again after its own draw.
TEST(PlaybackInfoLabel, R13P15A2APlayToggleClearsThePreviousPlaysStall)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString toggled = functionBody(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    ASSERT_FALSE(toggled.isEmpty());
    const int clearAt = toggled.indexOf(QStringLiteral("m_playbackFramesStalled = false;"));
    ASSERT_TRUE(clearAt >= 0);
    const int relabelAt = toggled.indexOf(QStringLiteral("updatePlaybackInfoLabel();"));
    ASSERT_TRUE(relabelAt > clearAt);
    // the push reads the flag for its repaint decision, and only an in-Play stall after a draw sets it again
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay( void )"));
    ASSERT_TRUE(push.contains(QStringLiteral("m_playbackFramesStalled;")));
    ASSERT_TRUE(source.contains(QStringLiteral("const bool stallEntered = playback_info_label::labelFramesStallEntered( ui->actionPlay->isChecked(), hasDraw,")));
    ASSERT_TRUE(source.contains(QStringLiteral("if( stallEntered ) m_playbackFramesStalled = true;")));
}

// r13 adversary pass 16 A1 (deb5a42b): ordinary 1920x1088 AMaZE receipt, Don't Switch Debayer, MLVAPP_EXPERIMENTAL_GL_VIEWPORT=1,
// GPU preview processing, CPU debayer backends, GPU recon texture route off, MLVAPP_PLAYBACK_SCALE_FACTOR=2,
// MLVAPP_DISABLE_DEBAYERED16_RECON_REUSE=1. OutputDebayered16 debayers full-size CPU AMaZE and the GPU prep presents it at 1920
// wide, but the render thread reports the requested 2 and the frame is not on the CPU prep route: both surfaces read "Half" and
// "AMaZE->Scaled". Such a frame is shown, and was debayered, at the size the render achieved: "Half->Full" and "AMaZE".
TEST(PlaybackInfoLabel, R13P16A1GpuPrepFrameDebayeredFullSizeNamesFullAndTheSelectedDebayer)
{
    // the finding's frame: no CPU processed stage, no GPU recon, no GPU debayer, rendered 1920 of 1920 -> 1
    ASSERT_EQ(1, playback_info_label::unreducedCpuDebayerScale(false, false, 1920, 1920));
    // a reduced recon consumed by the render (960 of 1920) -> 2
    ASSERT_EQ(2, playback_info_label::unreducedCpuDebayerScale(false, false, 1920, 960));
    // any other frame keeps the render's report (0): a CPU processed frame, a Bayer-texture-presented frame (r16: not the GPU
    // recon as such, which a read-back CPU debayer follows, nor a GPU debayer, which debayers the source size), unreadable sizes
    ASSERT_EQ(0, playback_info_label::unreducedCpuDebayerScale(true, false, 1920, 1920));
    ASSERT_EQ(0, playback_info_label::unreducedCpuDebayerScale(false, true, 1920, 1920));
    ASSERT_EQ(0, playback_info_label::unreducedCpuDebayerScale(false, false, 0, 1920));
    ASSERT_EQ(0, playback_info_label::unreducedCpuDebayerScale(false, false, 1920, 0));
    for (int scale : {2, 4}) {
        playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
        f.processingBadge = QStringLiteral("GPU Preview");
        f.gpuDisplay = true;
        f.dualIsoClip = false;
        f.requestedScale = scale;
        const int shown = playback_info_label::unreducedCpuDebayerScale(false, false, 1920, 1920);
        f.presentedScale = shown > 0 ? shown : scale;
        f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, scale, f.requestedScale, f.presentedScale);
        f.debayerScale = shown;
        ASSERT_QSTR_EQ(QString(PlaybackScaleLabel::fractionWord(scale)) + QStringLiteral("->Full"), playback_info_label::scaleField(f));
        ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
        const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
        ASSERT_FALSE(overlay.contains(QStringLiteral("->Scaled")));
    }
    // the wiring: the shown scale and the debayer scale both read the one accessor for a frame off the CPU prep route
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString unreduced = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackUnreducedCpuDebayerScale("));
    ASSERT_TRUE(unreduced.contains(QStringLiteral("playback_info_label::unreducedCpuDebayerScale(")));
    ASSERT_TRUE(unreduced.contains(QStringLiteral("telemetryBoolValue( telemetry, \"processed16_stage_measured\" ),")));
    ASSERT_TRUE(unreduced.contains(QStringLiteral("telemetryBoolValue( telemetry, \"gpu_playback_recon_texture_present_active\" ),")));
    ASSERT_FALSE(unreduced.contains(QStringLiteral("m_lastPresentedFrameUsedGpuAmazeDebayer")));   // r16 pass 18 A1
    ASSERT_TRUE(unreduced.contains(QStringLiteral("telemetryIntValue( telemetry, \"render_thread_source_width\" ),")));
    ASSERT_TRUE(unreduced.contains(QStringLiteral("telemetryIntValue( telemetry, \"render_thread_rendered_width\" ) );")));
    const QString shownBody = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackScaleShown("));
    ASSERT_TRUE(shownBody.contains(QStringLiteral("const int unreduced = presentedPlaybackUnreducedCpuDebayerScale();")));
    ASSERT_TRUE(shownBody.contains(QStringLiteral("return unreduced > 0 ? unreduced : m_lastPresentedPlaybackScaleFactorActive;")));
    const QString debayerBody = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackDebayerScale("));
    ASSERT_TRUE(debayerBody.contains(QStringLiteral("return presentedPlaybackUnreducedCpuDebayerScale();")));
}

// r16 (adversary pass 17 A1 on 06faad35): 1920x1088 HQ Dual-ISO, RAW corrections on, AMaZE, Don't Switch Debayer, GL surface,
// GPU preview processing, CPU debayer backends, MLVAPP_GPU_PLAYBACK_RECON=1, texture presentation OFF, MLVAPP_PLAYBACK_SCALE_FACTOR=2,
// MLVAPP_DISABLE_DEBAYERED16_RECON_REUSE=1; a supported CUDA recon reads back. Tuple: processedStageMeasured=false, gpuRecon=true,
// gpuDebayer=false, 1920 of 1920, active 2. The CUDA recon is read back and the CPU debayers it full-size AMaZE, yet the helper
// refused the frame for gpuRecon alone: both surfaces read "Half" and "AMaZE->Scaled". A GPU recon is not a GPU debayer; only a
// frame the viewport presented as a Bayer texture (gpu_playback_recon_texture_present_active) skipped the CPU debayer.
TEST(PlaybackInfoLabel, R16P17A1ReadbackGpuReconFrameDebayeredFullSizeNamesFullAndTheSelectedDebayer)
{
    // the finding's frame: not texture-presented, no CPU processed stage, no GPU debayer, rendered 1920 of 1920 -> 1
    const int shown = playback_info_label::unreducedCpuDebayerScale(false, false, 1920, 1920);
    ASSERT_EQ(1, shown);
    // a frame the viewport presented as a Bayer texture keeps the render's report
    ASSERT_EQ(0, playback_info_label::unreducedCpuDebayerScale(false, true, 1920, 1920));
    playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
    f.processingBadge = QStringLiteral("GPU Preview");
    f.gpuDisplay = true;
    f.requestedScale = 2;
    f.presentedScale = shown;
    f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, 2, f.requestedScale, f.presentedScale);
    f.debayerScale = shown;
    ASSERT_QSTR_EQ(QStringLiteral("Half->Full"), playback_info_label::scaleField(f));
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
    const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
    const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
    ASSERT_FALSE(overlay.contains(QStringLiteral("->Scaled")));
    ASSERT_FALSE(twin.contains(QStringLiteral("->Scaled")));
    // the wiring: the accessor reads the texture-presentation key, never the GPU recon flag (the finding's tuple has it true)
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString unreduced = functionBody(source, QStringLiteral("int MainWindow::presentedPlaybackUnreducedCpuDebayerScale("));
    ASSERT_TRUE(unreduced.contains(QStringLiteral("telemetryBoolValue( telemetry, \"gpu_playback_recon_texture_present_active\" ),")));
    ASSERT_FALSE(unreduced.contains(QStringLiteral("\"gpu_playback_recon_used\"")));
    const QString header = readRepoFile(QStringLiteral("platform/qt/PlaybackInfoLabelPolicy.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("inline int unreducedCpuDebayerScale( bool processedStageMeasured, bool gpuTexturePresent, int sourceWidth,")));
}

// r16 (adversary pass 18 A1 on 0ec1f394): ordinary 1920x1088 AMaZE receipt, Don't Switch Debayer, GL viewport, GPU processing,
// GPU AMaZE debayer, MLVAPP_PLAYBACK_SCALE_FACTOR=2, recon texture presentation off. GPU AMaZE debayers and presents 1920 wide, but
// the helper refused a GPU-debayered frame and the shown scale fell back to the reported 2: the labels read "Half", not "Half->Full".
// GPU bilinear and requested 4/8 share it. (A2: an overflowing size input keeps the render's report.)
TEST(PlaybackInfoLabel, R16P18A1GpuDebayerFrameNamesTheScaleItWasShownAt)
{
    for (int scale : {2, 4, 8}) {
        const int shown = playback_info_label::unreducedCpuDebayerScale(false, false, 1920, 1920);
        ASSERT_EQ(1, shown);
        for (const QString gpu : {QStringLiteral("AMaZE"), QStringLiteral("Bilinear")}) {
            playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
            f.gpuDisplay = true;
            f.debayerOnGpu = true;
            f.gpuDebayer = gpu;
            f.requestedScale = scale;
            f.presentedScale = shown;
            f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, scale, f.requestedScale, f.presentedScale);
            f.debayerScale = shown;
            ASSERT_QSTR_EQ(QString(PlaybackScaleLabel::fractionWord(scale)) + QStringLiteral("->Full"), playback_info_label::scaleField(f));
            const QString expect = gpu == QStringLiteral("AMaZE") ? QStringLiteral("AMaZE (GPU)") : QStringLiteral("AMaZE->Bilinear (GPU)");
            ASSERT_QSTR_EQ(expect, playback_info_label::debayerField(f));
        }
    }
    // A2: sizes that would overflow the product keep the render's report
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 2147483647, 1, 2));
    ASSERT_EQ(2, playback_info_label::presentedScaleOfCpuPrepRoute(2, 1920, 1920, 2147483647));
}

// r18 (keys B2 on 00c600a9, fable key3 + opus): CUDA texture route, playback scale 2 or 4 honoured, playing, a reduced GPU recon
// slot (1920 wide clip, 960 recon) whose texture no-readback skip is false (the AMaZE texture handoff unavailable, or a warm-up
// frame). The CPU route makes the frame full size and the render reports active 1, but render_thread_rendered_width kept the
// reduced 960 written with the slot, so unreducedCpuDebayerScale(false, false, 1920, 960) = 2: the label, the twin and the
// toolbar read "Half" / "Half res" and "<sel>->Scaled" over a full-size frame. The render thread now rewrites both rendered-size
// keys where it restores the full size (as the consumed-reduced-recon branch does); every reader then reads the frame's sizes.
TEST(PlaybackInfoLabel, R18B2ReducedCudaFrameMadeFullSizeByTheCpuRouteNamesFullAndTheSelectedDebayer)
{
    // the producer: the full-size restore rewrites both keys, after the slot fields and inside the same branch
    const QString render = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const int restoreAt = render.indexOf(QStringLiteral("if( gpuReducedReconSlot && !skipCpuDebayerForGpuTextureNoReadback )"));
    ASSERT_TRUE(restoreAt >= 0);
    const int restoreEnd = render.indexOf(QStringLiteral("\n    }\n"), restoreAt);
    ASSERT_TRUE(restoreEnd > restoreAt);
    const QString restore = render.mid(restoreAt, restoreEnd - restoreAt);
    const int slotAt = restore.indexOf(QStringLiteral("slot.renderedImageWidth = renderedImageWidth;"));
    const int widthKeyAt = restore.indexOf(QStringLiteral("QStringLiteral(\"render_thread_rendered_width\"),\n            renderedImageWidth );"));
    const int heightKeyAt = restore.indexOf(QStringLiteral("QStringLiteral(\"render_thread_rendered_height\"),\n            renderedImageHeight );"));
    ASSERT_TRUE(slotAt >= 0);
    ASSERT_TRUE(widthKeyAt > slotAt);
    ASSERT_TRUE(heightKeyAt > slotAt);
    // the class sweep: every write of the rendered size after the first key insert is followed by its key rewrite
    // (4 sites: initial slot write, CUDA-REDUCED-RECON-FALLBACK-TEX-NR-1 full-res fallback align,
    //  reduced-CUDA-to-CPU-route full-size restore, and debayered16 reduced-recon consume)
    ASSERT_EQ(4, render.count(QStringLiteral("QStringLiteral(\"render_thread_rendered_width\"),")));
    ASSERT_EQ(4, render.count(QStringLiteral("QStringLiteral(\"render_thread_rendered_height\"),")));

    // the frame's telemetry after the fix: no CPU processed stage, not texture-presented, 1920 of 1920, render active 1
    const int source = 1920;
    const int rendered = 1920;
    // the old stale tuple is what the finding read
    ASSERT_EQ(2, playback_info_label::unreducedCpuDebayerScale(false, false, source, 960));
    for (int scale : {2, 4}) {
        // reader 1: presentedPlaybackScaleShown off the CPU prep route (GPU preview prep) and presentedPlaybackDebayerScale /
        // presentedPlaybackUnreducedCpuDebayerScale, which both read unreducedCpuDebayerScale
        const int unreduced = playback_info_label::unreducedCpuDebayerScale(false, false, source, rendered);
        ASSERT_EQ(1, unreduced);
        // reader 2: presentedPlaybackScaleShown on the CPU prep route (the prep refuses: factor 1) and its debayer scale
        ASSERT_EQ(1, playback_info_label::presentedScaleOfCpuPrepRoute(1, source, rendered, 1));
        ASSERT_EQ(1, playback_info_label::debayerScaleOfCpuPrepRoute(source, rendered));
        for (bool gpuPrep : {true, false}) {
            const int shown = gpuPrep ? unreduced : playback_info_label::presentedScaleOfCpuPrepRoute(1, source, rendered, 1);
            const int debayerScale = gpuPrep ? unreduced : playback_info_label::debayerScaleOfCpuPrepRoute(source, rendered);
            // the label facts (MainWindow playbackInfoFacts and the relabel inputs read the same two accessors)
            playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
            f.processingBadge = gpuPrep ? QStringLiteral("GPU Preview") : QStringLiteral("CPU");
            f.gpuDisplay = true;
            f.requestedScale = scale;
            f.presentedScale = shown;
            f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, scale, f.requestedScale, f.presentedScale);
            f.debayerScale = debayerScale;
            ASSERT_QSTR_EQ(QString(PlaybackScaleLabel::fractionWord(scale)) + QStringLiteral("->Full"), playback_info_label::scaleField(f));
            ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(f));
            const QString overlay = playback_info_label::compose(f, playback_info_label::Toggles(), true);
            const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
            ASSERT_FALSE(overlay.contains(QStringLiteral("->Scaled")));
            ASSERT_FALSE(twin.contains(QStringLiteral("->Scaled")));
        }
    }
    // the readers: the toolbar cache key and label, the relabel inputs and the facts all read the two accessors, which read the
    // rewritten keys (so none of them can see the reduced width)
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mw.contains(QStringLiteral("        presentedPlaybackScaleShown(),   // LOOK-LABEL-PLAYBACK-INFO-1 r12 (pass 14 A1)")));
    ASSERT_TRUE(mw.contains(QStringLiteral("const int activeScale = presentedPlaybackScaleShown();   // r12 pass-13 A1: the toolbar sibling")));
    ASSERT_TRUE(mw.contains(QStringLiteral("inputs.presentedScale = presentedPlaybackScaleShown();")));
    ASSERT_TRUE(mw.contains(QStringLiteral("inputs.debayerScale = presentedPlaybackDebayerScale();")));
    ASSERT_TRUE(mw.contains(QStringLiteral("facts.debayerScale = presentedPlaybackDebayerScale();")));
    const QString shownBody = functionBody(mw, QStringLiteral("int MainWindow::presentedPlaybackScaleShown("));
    ASSERT_TRUE(shownBody.contains(QStringLiteral("telemetryIntValue( telemetry, \"render_thread_rendered_width\" ),")));
    const QString unreducedBody = functionBody(mw, QStringLiteral("int MainWindow::presentedPlaybackUnreducedCpuDebayerScale("));
    ASSERT_TRUE(unreducedBody.contains(QStringLiteral("telemetryIntValue( telemetry, \"render_thread_rendered_width\" ) );")));
}

// r16 (adversary pass 17 A2 on 06faad35): HQ Dual-ISO, AMaZE, CPU 8-bit presentation, fast playback processing, scale 1, GPU
// recon on, texture presentation off. A GPU-reconstructed Full frame, then a Half preview frame (route 7) in the same Play: the
// CPU with-dimensions proxy recon kept the thread's "last recon used CUDA" flag, so the route guard refused route 7 and both
// surfaces read "AMaZE". The engine now clears the flag on every with-dimensions entry (pipeline test
// DualIsoPipeline.WithDimsCpuReconClearsTheLastGpuReconUsedFlag); the label then names the proxy for every proxy route.
TEST(PlaybackInfoLabel, R16P17A2ProxyAfterAGpuReconFrameNamesTheProxy)
{
    for (int tag : {6, 7, 9, 10}) {
        playback_info_label::PresentedRouteFacts r = cpuScale1RouteFacts(tag);
        r.gpuRecon = false;   // what the presented proxy frame's telemetry reads once the with-dimensions entry clears it
        playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("AMaZE"));
        f.presentedRoute = playback_info_label::presentedRouteOfFrame(r);
        ASSERT_EQ(tag, f.presentedRoute);
        const QString level = (tag == 9 || tag == 10) ? QStringLiteral(" (Quarter proxy)") : QStringLiteral(" (Half proxy)");
        ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Bilinear") + level, playback_info_label::debayerField(f));
    }
    // the engine side: the non-worker with-dimensions entry (every x1 proxy core and scaled pre-recon route calls it) clears
    // the GPU recon run state before its CPU recon, as the recon worker's entry already did
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QString entry = functionBody(llrawproc, QStringLiteral("int applyLLRawProcObject_with_dims(mlvObject_t * video,"));
    ASSERT_FALSE(entry.isEmpty());
    const int resetAt = entry.indexOf(QStringLiteral("llrawproc_gpu_playback_reset_last_run_state();"));
    ASSERT_TRUE(resetAt >= 0);
    ASSERT_TRUE(entry.indexOf(QStringLiteral("return llrawproc_apply_with_dims_internal(")) > resetAt);
}

// r20 (adversary pass 19 A1 on c6787183, introduced, major): 1920x1088 supported HQ Dual-ISO, AMaZE selected, Don't Switch Debayer,
// CUDA recon + GL, texture present on, MLVAPP_GPU_AMAZE_DEBAYER_DLL pointing at a missing file. The AMaZE R16 texture backend is
// unavailable, so the CPU AMaZE debayer is not skipped and the viewport presents the recon through the R16 bilinear shader
// (gl_r16_bilinear_shader). That branch, and the readback Bayer branch, never recorded the GPU bilinear debayer flag the label
// reads, so both surfaces said "AMaZE" over a frame the GPU debayered bilinear. Class: every presenter branch that hands the viewport
// a Bayer texture (the display shader debayers it) records usedGpuBilinearDebayer and clears the AMaZE flag.
TEST(PlaybackInfoLabel, R20A1BayerTexturePresenterBranchesRecordTheGpuBilinearDebayerTheLabelReads)
{
    // the label: the flags the frame carries decide the text
    playback_info_label::Facts stale = cpuFullScaleFacts(QStringLiteral("AMaZE"));
    stale.gpuDisplay = true;
    stale.debayerOnGpu = false;
    stale.gpuDebayer = QString();
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE"), playback_info_label::debayerField(stale));
    playback_info_label::Facts fixed = stale;
    fixed.debayerOnGpu = true;
    fixed.gpuDebayer = QStringLiteral("Bilinear");
    ASSERT_QSTR_EQ(QStringLiteral("AMaZE->Bilinear (GPU)"), playback_info_label::debayerField(fixed));
    // the producer: the presenter branches in MainWindow::presentPlaybackPreparedFrame
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = functionBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame("));
    ASSERT_FALSE(body.isEmpty());
    const QString setBilinear = QStringLiteral("readyFrame.usedGpuBilinearDebayer = true;");
    const QString clearAmaze = QStringLiteral("readyFrame.usedGpuAmazeDebayer = false;");
    // branch 1: the no-readback R16 bilinear shader presenter
    const int shaderAt = body.indexOf(QStringLiteral("QStringLiteral(\"gl_r16_bilinear_shader\");"));
    ASSERT_TRUE(shaderAt >= 0);
    const int shaderBranchAt = body.lastIndexOf(QStringLiteral("if( framePresentedByViewport )"), shaderAt);
    ASSERT_TRUE(shaderBranchAt >= 0);
    const QString shaderBranch = body.mid(shaderBranchAt, shaderAt - shaderBranchAt);
    ASSERT_TRUE(shaderBranch.contains(setBilinear));
    ASSERT_TRUE(shaderBranch.contains(clearAmaze));
    // branch 2: the readback Bayer presenter
    const int bayerAt = body.indexOf(QStringLiteral("GpuDisplayViewport::presentBayer16("));
    ASSERT_TRUE(bayerAt >= 0);
    const int bayerEnd = body.indexOf(QStringLiteral("if( !gpuPlaybackReconTextureNoReadbackCandidate"), bayerAt);
    ASSERT_TRUE(bayerEnd > bayerAt);
    const QString bayerBranch = body.mid(bayerAt, bayerEnd - bayerAt);
    ASSERT_TRUE(bayerBranch.contains(setBilinear));
    ASSERT_TRUE(bayerBranch.contains(clearAmaze));
    // the class sweep: the Bayer-texture presenters are exactly these two calls, and each records the flag
    ASSERT_EQ(1, body.count(QStringLiteral("GpuDisplayViewport::presentGpuPlaybackReconTexture(")));
    ASSERT_EQ(1, body.count(QStringLiteral("GpuDisplayViewport::presentBayer16(")));
    // r21 (Grok G1 residual): the global count of the flag writes is replaced by the per-branch flag-pair assertion below
    // (R21G1EveryPresenterBranchCarriesExactlyOneOfTheTwoGpuDebayerFlags): readyFrame can arrive carrying the render thread's
    // bilinear flag, so every AMaZE write clears it as every bilinear write clears the AMaZE flag.
    ASSERT_EQ(2, body.count(setBilinear));
}

namespace
{

// r21: the innermost brace block that holds `pos` (the presenter branch a flag write belongs to), braces counted in source order.
QString enclosingBlock(const QString &text, int pos)
{
    int depth = 0;
    int start = 0;
    for ( int i = pos - 1; i >= 0; --i )
    {
        if ( text.at(i) == QLatin1Char('}') ) ++depth;
        else if ( text.at(i) == QLatin1Char('{') )
        {
            if ( depth == 0 ) { start = i; break; }
            --depth;
        }
    }
    depth = 0;
    int end = text.size();
    for ( int i = pos; i < text.size(); ++i )
    {
        if ( text.at(i) == QLatin1Char('{') ) ++depth;
        else if ( text.at(i) == QLatin1Char('}') )
        {
            if ( depth == 0 ) { end = i; break; }
            --depth;
        }
    }
    return text.mid(start, end - start);
}

QList<int> allIndexesOf(const QString &text, const QString &needle)
{
    QList<int> at;
    for ( int i = text.indexOf(needle); i >= 0; i = text.indexOf(needle, i + 1) ) at.append(i);
    return at;
}

} // namespace

// r21 (Grok G1 residual on #834, comment 7061902251): readyFrame is acquired from the render thread (acquireLatestReadyFrame copies
// the slot's flags, RenderFrameThread.cpp:1896-1899) and the slot can carry usedGpuBilinearDebayer=true (RenderFrameThread.cpp:5423).
// An AMaZE presenter that sets usedGpuAmazeDebayer without clearing the bilinear flag presents a frame that carries both, and the
// label's gpuDebayer reads AMaZE first but debayerOnGpu/route read either. The sweep is per branch: the branch that sets one flag true
// sets the other false, and no presented branch carries both true.
TEST(PlaybackInfoLabel, R21G1EveryPresenterBranchCarriesExactlyOneOfTheTwoGpuDebayerFlags)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = functionBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame("));
    ASSERT_FALSE(body.isEmpty());
    const QString amazeTrue = QStringLiteral("readyFrame.usedGpuAmazeDebayer = true;");
    const QString amazePresented = QStringLiteral("readyFrame.usedGpuAmazeDebayer = framePresentedByViewport;");
    const QString bilinearTrue = QStringLiteral("readyFrame.usedGpuBilinearDebayer = true;");
    const QString amazeFalse = QStringLiteral("readyFrame.usedGpuAmazeDebayer = false;");
    const QString bilinearFalse = QStringLiteral("readyFrame.usedGpuBilinearDebayer = false;");
    // the writers: four AMaZE presenters (post-WB texture, the direct CUDA AMaZE post-WB texture handoff (INFO-2 r4, adversary r3
    // pass-1 A10), RGB16 offscreen fallback, CUDA AMaZE readback fallback), two bilinear
    const QList<int> amazeSites = allIndexesOf(body, amazeTrue) + allIndexesOf(body, amazePresented);
    const QList<int> bilinearSites = allIndexesOf(body, bilinearTrue);
    ASSERT_EQ(4, amazeSites.size());
    // A10: the direct CUDA AMaZE texture handoff branch (the one that names cuda_gl_rgba16_amaze_texture) writes the flag pair itself
    const int cudaAmazeAt = body.indexOf(QStringLiteral("QStringLiteral(\"cuda_gl_rgba16_amaze_texture\")"));
    ASSERT_TRUE(cudaAmazeAt >= 0);
    const QString cudaAmazeBranch = enclosingBlock(body, cudaAmazeAt);
    ASSERT_TRUE(cudaAmazeBranch.contains(amazeTrue));
    ASSERT_TRUE(cudaAmazeBranch.contains(bilinearFalse));
    ASSERT_EQ(2, bilinearSites.size());
    for ( int at : amazeSites )
    {
        const QString branch = enclosingBlock(body, at);
        ASSERT_TRUE(branch.contains(bilinearFalse));   // the AMaZE branch clears the bilinear flag
        ASSERT_FALSE(branch.contains(bilinearTrue));   // and no presented branch carries both
    }
    for ( int at : bilinearSites )
    {
        const QString branch = enclosingBlock(body, at);
        ASSERT_TRUE(branch.contains(amazeFalse));      // the bilinear branch clears the AMaZE flag
        ASSERT_FALSE(branch.contains(amazeTrue));
        ASSERT_FALSE(branch.contains(amazePresented));
    }
}

// r21 (Grok G4): the GPU bilinear renderer description is read at recordPresentedFrame (m_lastPresentedGpuBilinearRendererDescription).
// The two presenter branches that set usedGpuBilinearDebayer never set it, so it read empty for a frame the label calls GPU Bilinear.
TEST(PlaybackInfoLabel, R21G4TheBayerPresenterBranchesSetTheGpuBilinearRendererDescription)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = functionBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame("));
    ASSERT_FALSE(body.isEmpty());
    const QString bilinearTrue = QStringLiteral("readyFrame.usedGpuBilinearDebayer = true;");
    const QString description = QStringLiteral("readyFrame.gpuBilinearRendererDescription =");
    const QList<int> sites = allIndexesOf(body, bilinearTrue);
    ASSERT_EQ(2, sites.size());
    for ( int at : sites ) ASSERT_TRUE(enclosingBlock(body, at).contains(description));
    // branch 1 sets its handoff mode (gl_r16_bilinear_shader), then names the presenter's observed GL renderer (INFO-2 r6 A3)
    const int shaderAt = body.indexOf(QStringLiteral("QStringLiteral(\"gl_r16_bilinear_shader\");"));
    ASSERT_TRUE(shaderAt >= 0);
    const int descriptionAt = body.indexOf(QStringLiteral("readyFrame.gpuBilinearRendererDescription = GpuDisplayViewport::rendererDescriptionFor( ui->graphicsView );"), shaderAt);
    ASSERT_TRUE(descriptionAt > shaderAt);
    // the one reader
    const QString recorded = functionBody(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_TRUE(recorded.contains(QStringLiteral("m_lastPresentedGpuBilinearRendererDescription = readyFrame.gpuBilinearRendererDescription;")));
    // the docs line: the flag is not always false; the render-thread GPU bilinear path sets it with a renderer
    const QString docs = readRepoFile(QStringLiteral("docs/13-testing-infrastructure.md"));
    ASSERT_FALSE(docs.contains(QStringLiteral("- `gpu_bilinear_debayer_active` stays `false`.")));
    ASSERT_TRUE(docs.contains(QStringLiteral("`gpu_bilinear_debayer_active` is `false` on a software renderer only because the probe reports unavailable")));
}

// INFO-2 r6 (adversary r5 pass-7 A3, MainWindow.cpp:7238; siblings :6454, :6416): the renderer telemetry the profile exports as
// gpu_bilinear_debayer_renderer / gpu_amaze_debayer_renderer (read at recordPresentedFrame) names the observed GL renderer or compute
// backend. Three presenter branches wrote a handoff-mode id there (gl_bayer16_bilinear_shader, gl_r16_bilinear_shader, the CUDA
// AMaZE handoff mode), so an RTX 4090 frame exported "gl_bayer16_bilinear_shader" as its renderer. The handoff mode stays in
// texturePresentHandoffMode / texturePresentSource only.
TEST(PlaybackInfoLabel, InfoTwoR6A3RendererTelemetryNamesTheObservedRendererNotAHandoffMode)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = functionBody(source, QStringLiteral("void MainWindow::presentPlaybackPreparedFrame("));
    ASSERT_FALSE(body.isEmpty());
    const QString viewportRenderer = QStringLiteral("GpuDisplayViewport::rendererDescriptionFor( ui->graphicsView );");
    // the CUDA AMaZE branch runs only when r16AmazeAvailability.available: its backend description is describeAmazeBackend's
    const QString presenterRenderer = QStringLiteral(
        "!r16AmazeAvailability.rendererDescription.isEmpty() ? r16AmazeAvailability.rendererDescription : "
        "gpuPlaybackReconAmazeTexturePresentedByWindow ? GpuDisplayWindow::rendererDescription() : GpuDisplayViewport::rendererDescriptionFor( ui->graphicsView );");
    // the observed sources: the presenter's out-param (GL_RENDERER or describeAmazeBackend), the probed CUDA AMaZE backend, or the
    // presenting surface's GL_RENDERER
    const QStringList observed = {QStringLiteral("textureRenderer;"), QStringLiteral("fallbackRenderer;"), viewportRenderer, presenterRenderer};
    const QStringList fields = {QStringLiteral("readyFrame.gpuBilinearRendererDescription = "),
                                QStringLiteral("readyFrame.gpuAmazeRendererDescription = ")};
    int writes = 0;
    for ( const QString &field : fields )
    {
        for ( int at : allIndexesOf(body, field) )
        {
            ++writes;
            const int eol = body.indexOf(QLatin1Char('\n'), at);
            const QString rhs = body.mid(at + field.size(), eol - at - field.size()).trimmed();
            ASSERT_FALSE(rhs.startsWith(QStringLiteral("texturePresentHandoffMode")));   // a handoff mode is not a renderer
            ASSERT_FALSE(rhs.startsWith(QStringLiteral("QStringLiteral(")));            // nor is a literal mode id
            bool known = false;
            for ( const QString &o : observed ) known = known || rhs.startsWith(o);
            ASSERT_TRUE(known);
        }
    }
    // post-WB texture, three fallbackRenderer writes, the CUDA AMaZE handoff, the R16 bilinear shader, the readback Bayer presenter
    ASSERT_EQ(7, writes);
    // r7 (opus key3 r6 hardening): a write through a reference or pointer alias escapes the direct-write scan above
    // ("QString &d = readyFrame.gpuBilinearRendererDescription; d = texturePresentHandoffMode;" kept writes == 7)
    const QStringList members = {QStringLiteral("gpuBilinearRendererDescription"), QStringLiteral("gpuAmazeRendererDescription")};
    for ( const QString &member : members )
    {
        ASSERT_FALSE(body.contains(QStringLiteral("&readyFrame.") + member));
        ASSERT_FALSE(body.contains(QStringLiteral("& readyFrame.") + member));
        ASSERT_FALSE(body.contains(QStringLiteral("&( readyFrame.") + member));
        for ( const QString &line : body.split(QLatin1Char('\n')) )
        {
            if ( !line.contains(member) ) continue;
            ASSERT_FALSE(line.contains(QStringLiteral("QString &")) || line.contains(QStringLiteral("QString&"))
                         || line.contains(QStringLiteral("QString *")) || line.contains(QStringLiteral("QString*"))
                         || line.contains(QStringLiteral("auto &")) || line.contains(QStringLiteral("auto&"))
                         || line.contains(QStringLiteral("auto *")) || line.contains(QStringLiteral("auto*")));
        }
    }
    // the three r6 sites, each in the branch that names its handoff mode
    const int readbackAt = body.indexOf(QStringLiteral("QStringLiteral(\"cpu16_readback_reconstructed_bayer\")"));
    ASSERT_TRUE(readbackAt >= 0);
    const int bayerPresentAt = body.lastIndexOf(QStringLiteral("GpuDisplayViewport::presentBayer16("), readbackAt);
    ASSERT_TRUE(bayerPresentAt >= 0);
    ASSERT_TRUE(body.mid(bayerPresentAt, readbackAt - bayerPresentAt).contains(QStringLiteral("readyFrame.gpuBilinearRendererDescription = ") + viewportRenderer));
    const int r16At = body.indexOf(QStringLiteral("QStringLiteral(\"cuda_gl_r16_texture\");"));
    ASSERT_TRUE(r16At >= 0);
    ASSERT_TRUE(enclosingBlock(body, r16At).contains(QStringLiteral("readyFrame.gpuBilinearRendererDescription = ") + viewportRenderer));
    const int cudaAmazeAt = body.indexOf(QStringLiteral("QStringLiteral(\"cuda_gl_rgba16_amaze_texture\")"));
    ASSERT_TRUE(cudaAmazeAt >= 0);
    const QString cudaAmazeBranch = enclosingBlock(body, cudaAmazeAt);
    ASSERT_TRUE(cudaAmazeBranch.contains(QStringLiteral("readyFrame.gpuAmazeRendererDescription = ") + presenterRenderer));
    // the handoff mode is kept where it belongs: texturePresentSource is still derived from it
    ASSERT_TRUE(cudaAmazeBranch.contains(QStringLiteral("texturePresentHandoffMode == QStringLiteral(\"retained_device_bayer16\")")));
    ASSERT_TRUE(body.contains(QStringLiteral("texturePresentHandoffMode =\n                    QStringLiteral(\"gl_r16_bilinear_shader\");")));
    // and the one reader still records the field the profile exports
    const QString recorded = functionBody(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_TRUE(recorded.contains(QStringLiteral("m_lastPresentedGpuAmazeRendererDescription = readyFrame.gpuAmazeRendererDescription;")));
}

// INFO-2 r6 (adversary pass-8 A9, MainWindow.cpp:7238 via GpuDisplayViewport.cpp:1002 / GpuDisplayWindow.cpp:2146): the renderer the
// r6 A3 sites read is cached by initializeGL, which returned before the assignment once its first context was logged. A replacement
// context (NVIDIA destroyed, Intel UHD re-initialized) kept reporting the first GL_RENDERER. Both surfaces now refresh it on every
// (re)initialization, before the once-per-surface log return.
TEST(PlaybackInfoLabel, InfoTwoR6A9TheRendererDescriptionFollowsEveryReinitializedContext)
{
    const QString loggedReturn = QStringLiteral("if ( m_loggedContext ) return;");
    const QString assignment = QStringLiteral("m_rendererDescription = currentRenderer");
    const QStringList files = {QStringLiteral("platform/qt/GpuDisplayViewport.cpp"), QStringLiteral("platform/qt/GpuDisplayWindow.cpp")};
    const QStringList signatures = {QStringLiteral("void GpuDisplayViewport::initializeGL("), QStringLiteral("void GpuDisplayWindow::initializeGL(")};
    // r7 (opus key3 r6 hardening): the refresh's own guard is exactly the context check ("if ( false && context() )" stayed green)
    const QStringList guards = {QStringLiteral("if ( QOpenGLContext *currentContext = context() )\n    {"),
                                QStringLiteral("if ( context() )\n    {")};
    for ( int i = 0; i < files.size(); ++i )
    {
        const QString body = functionBody(readRepoFile(files.at(i)), signatures.at(i));
        ASSERT_FALSE(body.isEmpty());
        const int returnAt = body.indexOf(loggedReturn);
        ASSERT_TRUE(returnAt >= 0);
        const int refreshAt = body.indexOf(assignment);
        ASSERT_TRUE(refreshAt >= 0);
        ASSERT_TRUE(refreshAt < returnAt);   // refreshed on a re-initialized context, not only on the first one
        ASSERT_TRUE(body.mid(0, refreshAt).contains(QStringLiteral("glGetString(GL_RENDERER)")));
        const int guardAt = body.lastIndexOf(QStringLiteral("if ("), refreshAt);
        ASSERT_TRUE(guardAt >= 0);
        ASSERT_TRUE(body.mid(guardAt).startsWith(guards.at(i)));
        ASSERT_EQ(1, static_cast<int>(body.count(assignment)));   // no second, differently guarded copy
    }
    // the two getters the r6 A3 sites call read exactly that member
    ASSERT_TRUE(functionBody(readRepoFile(QStringLiteral("platform/qt/GpuDisplayViewport.cpp")),
                             QStringLiteral("QString GpuDisplayViewport::rendererDescriptionFor("))
                    .contains(QStringLiteral("viewport->m_rendererDescription")));
    ASSERT_TRUE(functionBody(readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp")),
                             QStringLiteral("QString GpuDisplayWindow::rendererDescription("))
                    .contains(QStringLiteral("win->m_rendererDescription")));
}

// r21 (Grok G2): togglesFromSettings reads the six Show* keys, each default true, from the app's settings store; MainWindow's
// settings load and the Edit-settings reload both call it. An isolated INI store (automation_settings) keeps the test off the registry.
TEST(PlaybackInfoLabel, R21G2TogglesFromSettingsReadsTheSixKeysWithDefaultTrueAndTheLoadPathCallsIt)
{
    const QString dir = QDir::tempPath() + QStringLiteral("/mlvapp-r21g2-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    ASSERT_FALSE(automation_settings::isolate(dir).isEmpty());
    // an empty store: every field defaults on
    playback_info_label::Toggles defaults = playback_info_label::togglesFromSettings();
    ASSERT_TRUE(defaults.pipeline && defaults.scale && defaults.debayer && defaults.fps && defaults.dualIso && defaults.resolution);
    ASSERT_TRUE(playback_info_label::Settings::kDefaultShow());
    ASSERT_QSTR_EQ(QStringLiteral("Playback/LookLabelInfo/ShowPipeline"), QString::fromLatin1(playback_info_label::Settings::kKeyShowPipeline()));
    ASSERT_QSTR_EQ(QStringLiteral("Playback/LookLabelInfo/ShowResolution"), QString::fromLatin1(playback_info_label::Settings::kKeyShowResolution()));
    // each key switches only its own field off
    const char *keys[6] = { playback_info_label::Settings::kKeyShowPipeline(), playback_info_label::Settings::kKeyShowScale(),
                            playback_info_label::Settings::kKeyShowDebayer(), playback_info_label::Settings::kKeyShowFps(),
                            playback_info_label::Settings::kKeyShowDualIso(), playback_info_label::Settings::kKeyShowResolution() };
    for ( int k = 0; k < 6; ++k )
    {
        {
            auto store = automation_settings::openAppSettings();
            store->clear();
            store->setValue(QString::fromLatin1(keys[k]), false);
            store->sync();
        }
        const playback_info_label::Toggles t = playback_info_label::togglesFromSettings();
        const bool fields[6] = { t.pipeline, t.scale, t.debayer, t.fps, t.dualIso, t.resolution };
        for ( int f = 0; f < 6; ++f ) ASSERT_EQ(f != k, fields[f]);
    }
    // the write helper round-trips through the same keys (INFO-2 r2 A6: one toggle at a time, each its own key)
    playback_info_label::Toggles written = togglesFromMask(0x2A);   // scale, fps, resolution on
    {
        auto store = automation_settings::openAppSettings();
        store->clear();
        store->sync();
    }
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::pipeline, written.pipeline);
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::scale, written.scale);
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::debayer, written.debayer);
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::fps, written.fps);
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::dualIso, written.dualIso);
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::resolution, written.resolution);
    const playback_info_label::Toggles read = playback_info_label::togglesFromSettings();
    ASSERT_TRUE(!read.pipeline && read.scale && !read.debayer && read.fps && !read.dualIso && read.resolution);
    automation_settings::releaseForTest();
    QDir(dir).removeRecursively();
    // the load path: the two MainWindow settings reads call it
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(2, source.count(QStringLiteral("m_playbackInfoToggles = playback_info_label::togglesFromSettings();")));
}

// r21 (adversary pass 20 A1, introduced, major): MLVAPP_EXPERIMENTAL_GL_VIEWPORT=1, a clip presented by the GPU widget viewport,
// fullscreen look label and Scale enabled. GpuDisplayViewport::eventFilter consumes the Paint event while a frame is pending, so
// QGraphicsView::paintEvent never runs and GraphicsZoomView::drawForeground (the only caller of the label blit) never draws the
// look label or the playback-info lines. The viewport's own paintGL now hands the label to the view's one drawing routine.
TEST(PlaybackInfoLabel, R21A1TheGpuWidgetViewportPaintDrawsTheLookLabelAndThePlaybackInfo)
{
    const QString viewport = readRepoFile(QStringLiteral("platform/qt/GpuDisplayViewport.cpp"));
    const QString paintGl = functionBody(viewport, QStringLiteral("void GpuDisplayViewport::paintGL()"));
    ASSERT_FALSE(paintGl.isEmpty());
    // the consumed Paint event runs paintGL (QOpenGLWidget::event), which draws the frame and then the label over it
    // (called by name: the viewport is kept from knowing the GraphicsZoomView type, pinned below)
    ASSERT_TRUE(paintGl.contains(QStringLiteral("QMetaObject::invokeMethod(m_view, \"paintLookLabel\", Qt::DirectConnection")));
    const int frameDrawAt = paintGl.indexOf(QStringLiteral("glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);"));
    ASSERT_TRUE(frameDrawAt >= 0);
    ASSERT_TRUE(paintGl.indexOf(QStringLiteral("\"paintLookLabel\"")) > frameDrawAt);   // over the frame, never under it
    const QString zoomHeader = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.h"));
    ASSERT_TRUE(zoomHeader.contains(QStringLiteral("Q_INVOKABLE void paintLookLabel(QPainter *painter);")));
    // PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1 r2: gui_tests now links GraphicsZoomView (a behavioural test drives the view's
    // bar lift), so the link no longer refuses a direct call; the viewport is kept from knowing the type instead: it includes no
    // GraphicsZoomView header and names no GraphicsZoomView member, so the by-name call above stays its one route to the view.
    ASSERT_FALSE(viewport.contains(QStringLiteral("#include \"GraphicsZoomView.h\"")));
    ASSERT_FALSE(viewport.contains(QStringLiteral("GraphicsZoomView::paintLookLabel(")));
    ASSERT_FALSE(viewport.contains(QStringLiteral("GraphicsZoomView *")));
    ASSERT_FALSE(viewport.contains(QStringLiteral("GraphicsZoomView>")));
    // the view's CPU paint (drawForeground) and the GPU viewport's paint draw through the same routine, so the receipt's drawn
    // text (lookLabelDrawnText) is whatever either surface last drew
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString foreground = functionBody(zoom, QStringLiteral("void GraphicsZoomView::drawForeground("));
    ASSERT_TRUE(foreground.contains(QStringLiteral("paintLookLabel( painter );")));
    const QString label = functionBody(zoom, QStringLiteral("void GraphicsZoomView::paintLookLabel("));
    ASSERT_TRUE(label.contains(QStringLiteral("m_lookLabelDrawnText = m_lookLabelText;")));
    ASSERT_TRUE(label.contains(QStringLiteral("painter->drawPixmap(")));
}

// r21 (adversary pass 20 A2, introduced, major): a paused full-size CPU frame made with LMMSE, the debayer field on; AMaZE is selected
// (m_pChosenDebayer text changes at once) and the label paints while the asynchronous replacement is pending: it read "AMaZE" over
// the LMMSE frame. The debayer name is recorded on the request context when the frame is requested, and the field reads the
// PRESENTED frame's context.
TEST(PlaybackInfoLabel, R21A2TheDebayerFieldReadsTheDebayerThatProducedThePresentedFrame)
{
    // the label: the field is exactly the facts' name (nothing else substitutes the current selection)
    playback_info_label::Facts presented = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE"), playback_info_label::debayerField(presented));
    const QString header = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QString debayerName;")));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    // written when the frame is requested (drawFrame), read from the presented frame's context (playbackInfoFacts)
    const QString draw = functionBody(source, QStringLiteral("void MainWindow::drawFrame( bool updateTimecodeLabel )"));
    ASSERT_TRUE(draw.contains(QStringLiteral("requestContext.debayerName = m_pChosenDebayer ? m_pChosenDebayer->text() : QString();")));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_FALSE(facts.contains(QStringLiteral("facts.debayer = m_pChosenDebayer ? m_pChosenDebayer->text() : QString();")));
    // INFO-2 r1 (pass 21 A1): the facts read it through playbackInfoDebayerName, which reads the presented frame's context
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.debayer = playbackInfoDebayerName();")));
    const QString reader = functionBody(source, QStringLiteral("QString MainWindow::playbackInfoDebayerName( void ) const"));
    ASSERT_TRUE(reader.contains(QStringLiteral("m_lastPresentedRequestContext.debayerName")));
    // the class: no label reader takes the debayer text from the live selection
    const QString info = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_FALSE(info.contains(QStringLiteral("m_pChosenDebayer")));
}

// r21 (adversary pass 20 A3, introduced, major): 24 fps Play; the first request at t=0 reaches present_nothing (no successful
// presenter, no prepared image); the second at t=300 ms has a nonzero tick interval and supplies the first paint after the relabel
// gate opens. The meter timestamped both requests and published 3.3/24 fps with no interval between presented frames. Only a
// presented frame advances the meter's timestamp (recordPresentedFrame counts them).
TEST(PlaybackInfoLabel, R21A3OnlyAPresentedFrameAdvancesTheFpsMeter)
{
    // the pure step: a request that presented nothing feeds no interval and does not re-arm the draw timestamp
    ASSERT_TRUE(playback_fps_meter::drawFeedsMeter(true));
    ASSERT_FALSE(playback_fps_meter::drawFeedsMeter(false));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString record = functionBody(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_TRUE(record.contains(QStringLiteral("++m_playbackPresentedFrameCount;")));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    const int gateAt = tick.indexOf(QStringLiteral("playback_fps_meter::drawFeedsMeter("));
    ASSERT_TRUE(gateAt >= 0);
    // the Play's first-draw flag, the timestamp, the interval and the smoothing all sit behind the presented-frame check
    ASSERT_TRUE(tick.indexOf(QStringLiteral("const bool firstDrawOfPlay = m_playbackFpsMeterNewPlay;")) > gateAt);
    ASSERT_TRUE(tick.indexOf(QStringLiteral("lastDrawTime = nowTime;")) > gateAt);
    ASSERT_TRUE(tick.indexOf(QStringLiteral("playback_fps_meter::meterIntervalMs(")) > gateAt);
    ASSERT_TRUE(tick.indexOf(QStringLiteral("playback_fps_meter::smoothedFrameMs(")) > gateAt);
    ASSERT_TRUE(tick.contains(QStringLiteral("m_playbackFpsMeterSeenPresentedCount = m_playbackPresentedFrameCount;")));
}

// r21 (adversary pass 20 A4, introduced, major): 24 fps normal Play, EMA 40 ms, last draw and update 23:59:59.980; the first
// post-midnight tick at 00:00:00.022 has whole-frame credit and draws. The draw branch handed -86399958 to the smoothing, which
// PRESERVED 40 ms (a negative age is stalled everywhere else), replaced the timestamp and republished 25.0/24 fps. A negative age
// clears the previous measured rate and the corner reads "--" until an interval inside the new timeline exists.
TEST(PlaybackInfoLabel, R21A4ANegativeDrawAgeClearsThePreviousMeasuredRate)
{
    const int midnightWrapMs = -86399958;   // QTime(23,59,59,980).msecsTo(QTime(0,0,0,22))
    ASSERT_TRUE(playback_fps_meter::fpsMeterStalled(midnightWrapMs));
    ASSERT_TRUE(playback_fps_meter::smoothedFrameMs(40.0, midnightWrapMs) <= 0.0);   // cleared, never the preserved 40 ms
    ASSERT_TRUE(playback_fps_meter::smoothedFrameMs(40.0, -1) <= 0.0);
    // zero (same millisecond) still leaves the average alone, and the next positive interval reseeds from itself
    ASSERT_EQ(40.0, playback_fps_meter::smoothedFrameMs(40.0, 0));
    ASSERT_EQ(41.0, playback_fps_meter::smoothedFrameMs(playback_fps_meter::smoothedFrameMs(40.0, midnightWrapMs), 41));
    // the wiring: a cleared average withdraws the shown rate (the rate is not republished from the preserved average)
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    const int clearAt = tick.indexOf(QStringLiteral("if( measuredFrameMs < 0 )"));
    ASSERT_TRUE(clearAt >= 0);
    // the one reset (it zeroes the status text, the average and the shown rate, and withdraws the corner's rate), reached because
    // fpsMeterShouldReset reads a negative age as stalled (R7A1ANegativeOrWrappedDrawAgeCountsAsStalled)
    // INFO-2 r2 (pass 1 A2): the interval reads presentation stamps, so a wrapped stamp age forces the reset itself (the tick clock's own age
    // can be positive while two stamps straddle the wrap)
    ASSERT_TRUE(tick.mid(clearAt, 300).contains(QStringLiteral("resetFpsMeterIfIdle( nowTime, true );")));
    ASSERT_TRUE(playback_fps_meter::fpsMeterShouldReset(true, true, midnightWrapMs));
}

// INFO-2 r1 (adversary pass 21 A1 on deebf5bb, introduced, major): pause on a full-size CPU LMMSE frame, select AMaZE, and the
// replacement frame arrives on the same pipeline, scale, route and GPU flags. The relabel key (PlaybackInfoInputs) lacked the debayer
// name, so refreshPlaybackInfoOnInputChange compared equal and the label kept "LMMSE". The key carries the shown name, read by the
// one reader the label's facts use.
TEST(PlaybackInfoLabel, InfoTwoR1A1TheRelabelKeyCarriesTheDebayerNameTheLabelShows)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    const int structAt = header.indexOf(QStringLiteral("struct PlaybackInfoInputs"));
    ASSERT_TRUE(structAt >= 0);
    const int structEnd = header.indexOf(QStringLiteral("PlaybackInfoInputs m_playbackInfoInputs;"), structAt);
    ASSERT_TRUE(structEnd > structAt);
    const QString key = header.mid(structAt, structEnd - structAt);
    ASSERT_TRUE(key.contains(QStringLiteral("QString debayer;")));
    ASSERT_TRUE(key.contains(QStringLiteral("debayer == o.debayer")));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString refresh = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_FALSE(refresh.isEmpty());
    ASSERT_TRUE(refresh.contains(QStringLiteral("inputs.debayer = playbackInfoDebayerName();")));
    ASSERT_TRUE(refresh.indexOf(QStringLiteral("inputs.debayer = playbackInfoDebayerName();")) < refresh.indexOf(QStringLiteral("if( inputs == m_playbackInfoInputs ) return;")));
    // the class: the label's facts and the key read the name through the same reader (no second copy of the rule)
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.debayer = playbackInfoDebayerName();")));
    const QString reader = functionBody(source, QStringLiteral("QString MainWindow::playbackInfoDebayerName( void ) const"));
    ASSERT_TRUE(reader.contains(QStringLiteral("m_lastPresentedRequestContext.debayerName")));
    ASSERT_FALSE(facts.contains(QStringLiteral("m_lastPresentedRequestContext.debayerName")));   // R21A2's pin moved into the reader
    // the effect on the text: the two names the key now tells apart compose to different labels
    playback_info_label::Facts before = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    playback_info_label::Facts after = cpuFullScaleFacts(QStringLiteral("AMaZE"));
    ASSERT_TRUE(playback_info_label::compose(before, playback_info_label::Toggles(), true)
                != playback_info_label::compose(after, playback_info_label::Toggles(), true));
}

// INFO-2 r1 (adversary pass 21 A5 on deebf5bb, introduced, major): paused 1920x1080 CPU processed-8 frame, LMMSE, scale 1. Select
// scale 4 and read the label before the replacement frame is presented: the live request (4) no longer matches the frame's request
// context, presentedValid went false, and the debayer field took the LIVE scale ("LMMSE->Scaled") over a frame debayered full size.
// The field reads the presented frame's own scale (presentedFrameScale).
TEST(PlaybackInfoLabel, InfoTwoR1A5TheDebayerAttributionReadsThePresentedFramesScaleNotTheLiveRequest)
{
    ASSERT_EQ(1, playback_info_label::presentedFrameScaleOf(true, 1));
    ASSERT_EQ(8, playback_info_label::presentedFrameScaleOf(true, 8));
    ASSERT_EQ(0, playback_info_label::presentedFrameScaleOf(false, 1));   // no presented request context
    ASSERT_EQ(0, playback_info_label::presentedFrameScaleOf(true, 3));
    ASSERT_EQ(0, playback_info_label::presentedFrameScaleOf(true, 0));
    ASSERT_EQ(0, playback_info_label::presentedFrameScaleOf(true, -1));
    // the paused scale change: the frame on screen is Full, the live request is Quarter
    playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    f.requestedScale = 4;
    f.presentedScale = 1;
    f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(true, 1, f.requestedScale, f.presentedScale);
    ASSERT_FALSE(f.presentedValid);   // the scale field now names the retained frame's own scale (presentedFrameScale) while the change is pending, never the asked one (LOOK-LABEL-SCALE-FIELD-PRESENTED-1 r1, sol r9 INV-3)
    f.presentedFrameScale = playback_info_label::presentedFrameScaleOf(true, f.presentedScale);
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE"), playback_info_label::debayerField(f));   // the retained frame was debayered full size
    // the other direction: the retained frame is Quarter while the live request went back to Full
    playback_info_label::Facts g = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    g.requestedScale = 1;
    g.presentedScale = 4;
    g.presentedValid = false;
    g.presentedFrameScale = playback_info_label::presentedFrameScaleOf(true, 4);
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE->Scaled"), playback_info_label::debayerField(g));
    // a frame that says its own debayer scale (a playback-prep frame) still decides first
    g.debayerScale = 1;
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE"), playback_info_label::debayerField(g));
    // no presented frame: the legacy fallback (the requested scale) is unchanged
    playback_info_label::Facts none = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    none.requestedScale = 4;
    none.presentedValid = false;
    none.presentedScale = 0;
    ASSERT_QSTR_EQ(QStringLiteral("LMMSE->Scaled"), playback_info_label::debayerField(none));
    // the wiring: playbackInfoFacts hands the presented frame's scale to the label
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.presentedFrameScale = playback_info_label::presentedFrameScaleOf( m_lastPresentedRequestContextValid, activeScale );")));
}

namespace
{

// LOOK-LABEL-SCALE-FIELD-PRESENTED-1 r1 (sol r9 INV-3): the facts playbackInfoFacts builds for a (requested, retained, context)
// triple: requested = the live policy scale, retained = presentedPlaybackScaleShown() (activeScale), context = the presented
// request's own policy scale (m_lastPresentedRequestContext.playbackScaleFactorPolicy), with a presented request context.
playback_info_label::Facts pendingScaleFacts(int requested, int retained, int context)
{
    playback_info_label::Facts f = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    const bool contextValid = true;
    f.requestedScale = requested;
    f.presentedScale = retained;
    f.presentedValid = playback_info_label::presentedScaleBelongsToRequest(contextValid, context, f.requestedScale, retained);
    f.presentedFrameScale = playback_info_label::presentedFrameScaleOf(contextValid, retained);
    return f;
}

// Both info surfaces' first line: the fullscreen corner (fps included) and the status-bar twin (no fps).
QString cornerLineA(const playback_info_label::Facts &f)
{
    return playback_info_label::compose(f, playback_info_label::Toggles(), true).section(QLatin1Char('\n'), 0, 0);
}

QString twinLineA(const playback_info_label::Facts &f)
{
    return playback_info_label::compose(f, playback_info_label::Toggles(), false).section(QLatin1Char('\n'), 0, 0);
}

} // namespace

// Sol r9 INV-3 row 1, (requested, retained, context) = (4,1,1): paused on a valid x1 frame, x4 selected, the replacement render
// not presented yet. The Full frame is still on screen; the scale field read the request ("Quarter"). It names the frame: Full.
TEST(PlaybackInfoLabel, ScaleFieldPresentedR1Row1PendingQuarterOverFullFrameReadsFull)
{
    const playback_info_label::Facts f = pendingScaleFacts(4, 1, 1);
    ASSERT_FALSE(f.presentedValid);
    ASSERT_QSTR_EQ(QStringLiteral("Full"), playback_info_label::scaleField(f));
    const QString lineA = QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Full") + dot() + QStringLiteral("LMMSE");
    ASSERT_QSTR_EQ(lineA, cornerLineA(f));
    ASSERT_QSTR_EQ(lineA, twinLineA(f));
}

// Sol r9 INV-3 row 2, (1,4,4): the retained frame is Quarter while the request went back to Full. The field read "Full"; it
// names the Quarter frame, and the debayer field (already the frame's own scale) keeps "LMMSE->Scaled".
TEST(PlaybackInfoLabel, ScaleFieldPresentedR1Row2PendingFullOverQuarterFrameReadsQuarter)
{
    const playback_info_label::Facts f = pendingScaleFacts(1, 4, 4);
    ASSERT_FALSE(f.presentedValid);
    ASSERT_QSTR_EQ(QStringLiteral("Quarter"), playback_info_label::scaleField(f));
    const QString lineA = QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Quarter") + dot() + QStringLiteral("LMMSE->Scaled");
    ASSERT_QSTR_EQ(lineA, cornerLineA(f));
    ASSERT_QSTR_EQ(lineA, twinLineA(f));
}

// Sol r9 INV-3 row 3, (4,1,4), the CONTROL: the frame of the matching request presented Full (asked -> shown), and that arrow
// stays exactly as it was.
TEST(PlaybackInfoLabel, ScaleFieldPresentedR1Row3MatchingRequestKeepsQuarterToFull)
{
    const playback_info_label::Facts f = pendingScaleFacts(4, 1, 4);
    ASSERT_TRUE(f.presentedValid);
    ASSERT_QSTR_EQ(QStringLiteral("Quarter->Full"), playback_info_label::scaleField(f));
    const QString lineA = QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Quarter->Full") + dot() + QStringLiteral("LMMSE");
    ASSERT_QSTR_EQ(lineA, cornerLineA(f));
    ASSERT_QSTR_EQ(lineA, twinLineA(f));
}

// Controls on both sides of the fix (they pass before and after it): the matched frame, the request that left the frame's
// context (the arrow clears and the field names the frame), the texture-route clamp, no presented context at all, and an
// unknown request (the field is omitted).
TEST(PlaybackInfoLabel, ScaleFieldPresentedR1ArrowClearsControls)
{
    const playback_info_label::Facts matched = pendingScaleFacts(4, 4, 4);
    ASSERT_QSTR_EQ(QStringLiteral("Quarter"), playback_info_label::scaleField(matched));
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Quarter") + dot() + QStringLiteral("LMMSE->Scaled"),
                   cornerLineA(matched));
    ASSERT_QSTR_EQ(cornerLineA(matched), twinLineA(matched));

    const playback_info_label::Facts left = pendingScaleFacts(1, 1, 4);
    ASSERT_FALSE(left.presentedValid);
    ASSERT_QSTR_EQ(QStringLiteral("Full"), playback_info_label::scaleField(left));
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Full") + dot() + QStringLiteral("LMMSE"), cornerLineA(left));
    ASSERT_QSTR_EQ(cornerLineA(left), twinLineA(left));

    const playback_info_label::Facts clamp = pendingScaleFacts(8, 1, 8);
    ASSERT_TRUE(clamp.presentedValid);
    ASSERT_QSTR_EQ(QStringLiteral("Eighth->Full"), playback_info_label::scaleField(clamp));
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Eighth->Full") + dot() + QStringLiteral("LMMSE"),
                   cornerLineA(clamp));
    ASSERT_QSTR_EQ(cornerLineA(clamp), twinLineA(clamp));

    // no presented frame: nothing else is on screen, so the field names what will be produced (the request)
    playback_info_label::Facts none = cpuFullScaleFacts(QStringLiteral("LMMSE"));
    none.requestedScale = 4;
    none.presentedValid = false;
    none.presentedFrameScale = 0;
    none.presentedScale = 0;
    ASSERT_QSTR_EQ(QStringLiteral("Quarter"), playback_info_label::scaleField(none));
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("Quarter") + dot() + QStringLiteral("LMMSE->Scaled"),
                   cornerLineA(none));
    ASSERT_QSTR_EQ(cornerLineA(none), twinLineA(none));

    // an unknown request: the scale field is omitted on both surfaces, even with a retained frame
    const playback_info_label::Facts unknown = pendingScaleFacts(0, 1, 4);
    ASSERT_TRUE(playback_info_label::scaleField(unknown).isEmpty());
    ASSERT_QSTR_EQ(QStringLiteral("CPU processing") + dot() + QStringLiteral("CPU display") + dot() + QStringLiteral("LMMSE"), cornerLineA(unknown));
    ASSERT_QSTR_EQ(cornerLineA(unknown), twinLineA(unknown));
}

// The one Facts both surfaces read: playbackInfoFacts fills presentedValid and presentedFrameScale from the presented request
// context, and updatePlaybackInfoLabel composes the corner and the twin from that same facts object.
TEST(PlaybackInfoLabel, ScaleFieldPresentedR1BothSurfacesReadTheOneFacts)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_FALSE(facts.isEmpty());
    ASSERT_TRUE(facts.contains(QStringLiteral(
        "facts.presentedFrameScale = playback_info_label::presentedFrameScaleOf( m_lastPresentedRequestContextValid, activeScale );")));
    ASSERT_TRUE(facts.contains(QStringLiteral(
        "facts.presentedValid = playback_info_label::presentedScaleBelongsToRequest(\n"
        "        m_lastPresentedRequestContextValid, m_lastPresentedRequestContext.playbackScaleFactorPolicy,\n"
        "        facts.requestedScale, activeScale );")));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.presentedScale = activeScale;")));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_FALSE(update.isEmpty());
    ASSERT_TRUE(update.contains(QStringLiteral("playback_info_label::compose( facts, m_playbackInfoToggles, true )")));
    ASSERT_TRUE(update.contains(QStringLiteral("playback_info_label::compose( facts, m_playbackInfoToggles, false )")));
}

// INFO-2 r2 (adversary pass 1 A2 on b056b902, introduced, major): a 24 fps clip, successful handoffs at 8 and 117 ms, observing
// request ticks at 42 and 126 ms. The meter stamped the TICKS, so it read 126 - 42 = 84 ms = 11.9/24 instead of the 109 ms between
// the two presentations = 9.2/24. The interval is measured on the stamps recordPresentedFrame takes at the handoff (r22: on the
// monotonic clock PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1 brought in through the master merge). Frames presented between two steps share the span.
TEST(PlaybackInfoLabel, InfoTwoR2A2TheMeterIntervalIsBetweenPresentationsNotBetweenTheObservingTicks)
{
    const int handoffA = 8, handoffB = 117, tickA = 42, tickB = 126;
    const int between = playback_fps_meter::presentedIntervalMs(handoffB - handoffA, 1);
    ASSERT_EQ(109, between);
    ASSERT_QSTR_EQ(QStringLiteral("9.2"), QString::number(1000.0 / playback_fps_meter::smoothedFrameMs(0.0, between), 'f', 1));
    ASSERT_QSTR_EQ(QStringLiteral("11.9"), QString::number(1000.0 / (tickB - tickA), 'f', 1));   // what the tick stamps said
    // two handoffs inside one observed span are two frames of it, never one long frame; a non-positive span passes through
    ASSERT_EQ(42, playback_fps_meter::presentedIntervalMs(84, 2));
    ASSERT_EQ(33, playback_fps_meter::presentedIntervalMs(100, 3));
    ASSERT_EQ(109, playback_fps_meter::presentedIntervalMs(109, 0));
    ASSERT_EQ(0, playback_fps_meter::presentedIntervalMs(0, 4));
    ASSERT_EQ(-86399958, playback_fps_meter::presentedIntervalMs(-86399958, 2));   // a wrap stays negative: stalled
    // the wiring: the handoff takes the stamp, the meter step reads stamps. r22 (master merge): PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1
    // landed, so the stamps take its clock (mlvappMonotonicNow, QElapsedTimer) and the age between them is its stampAgeMs
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString record = functionBody(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_TRUE(record.contains(QStringLiteral("m_playbackFpsMeterPresentedStamp = mlvappMonotonicNow();")));
    ASSERT_FALSE(record.contains(QStringLiteral("QTime::currentTime()")));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    ASSERT_TRUE(tick.contains(QStringLiteral("const QElapsedTimer presentedStamp = m_playbackFpsMeterPresentedStamp;")));
    ASSERT_TRUE(tick.contains(QStringLiteral("m_playbackFpsMeterPrevPresentedStamp = presentedStamp;")));
    ASSERT_TRUE(tick.contains(QStringLiteral("m_playbackFpsMeterPrevPresentedStamp.invalidate();")));   // a restart forgets it
    ASSERT_TRUE(tick.contains(QStringLiteral(
        "playback_fps_meter::presentedIntervalMs( playback_fps_meter::stampAgeMs( m_playbackFpsMeterPrevPresentedStamp, presentedStamp ),")));
    ASSERT_FALSE(tick.contains(QStringLiteral("QTime ")));
    ASSERT_FALSE(tick.contains(QStringLiteral("QTime(")));
    ASSERT_FALSE(tick.contains(QStringLiteral(".msecsTo(")));
    ASSERT_TRUE(tick.contains(QStringLiteral("static QElapsedTimer lastDrawTime;")));
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QElapsedTimer m_playbackFpsMeterPresentedStamp;")));
    ASSERT_TRUE(header.contains(QStringLiteral("QElapsedTimer m_playbackFpsMeterPrevPresentedStamp;")));
    // the frames since the last step divide the span (the count the r21 gate already keeps)
    ASSERT_TRUE(tick.contains(QStringLiteral(
        "qMin<quint64>( m_playbackPresentedFrameCount - m_playbackFpsMeterSeenPresentedCount, 1000000 ) );")));
}

// INFO-2 r2 (adversary pass 1 A2, POLICY_MUTANT_SURVIVED on b056b902 platform/qt/MainWindow.cpp:3135): the whole presented-since-step
// statement and its gate, so `!presentedSinceMeterStep` (a meter that steps only on a request that presented NOTHING) fails here.
TEST(PlaybackInfoLabel, InfoTwoR2PolicyCallSitePinTheMeterGateKeepsItsFullArgument)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "const bool presentedSinceMeterStep = m_playbackPresentedFrameCount != m_playbackFpsMeterSeenPresentedCount;\n"
        "        if( playback_fps_meter::drawFeedsMeter( presentedSinceMeterStep ) )")));
}

// INFO-2 r2 (POLICY_MUTANT_SURVIVED on b056b902 platform/qt/MainWindow.cpp:34428 and :34429): the two telemetry flags of
// presentedPlaybackUnreducedCpuDebayerScale, pinned with the whole argument list. An inverted flag reads a frame the CPU debayered at
// scale 1 as a GPU-recon frame (and the other way round), so the label names the wrong scale.
TEST(PlaybackInfoLabel, InfoTwoR2PolicyCallSitePinUnreducedCpuDebayerScaleKeepsItsFullArgumentList)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "return playback_info_label::unreducedCpuDebayerScale(\n"
        "        telemetryBoolValue( telemetry, \"processed16_stage_measured\" ),\n"
        "        telemetryBoolValue( telemetry, \"gpu_playback_recon_texture_present_active\" ),")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "        telemetryIntValue( telemetry, \"render_thread_source_width\" ),\n"
        "        telemetryIntValue( telemetry, \"render_thread_rendered_width\" ) );")));
}

// INFO-2 r2 (adversary pass 1 A3 on b056b902, introduced, major): HQ Dual-ISO, GPU recon and texture present enabled, AMaZE selected,
// the AMaZE DLL missing, a successful R16 bilinear present. r20 made the presenter record gpu_bilinear_debayer_active = true (and the
// AMaZE sibling), and the headless sample's worker-telemetry loop then overwrote the key with the worker's own false next to the
// shader description. The loop skips both keys.
TEST(PlaybackInfoLabel, InfoTwoR2A3TheHeadlessSampleKeepsThePresentersGpuDebayerFlags)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int recordedAt = source.indexOf(QStringLiteral("sample.insert( QStringLiteral(\"gpu_bilinear_debayer_active\"),\n"
                                                         "                           m_lastPresentedFrameUsedGpuBilinearDebayer );"));
    ASSERT_TRUE(recordedAt >= 0);
    const int amazeAt = source.indexOf(QStringLiteral("sample.insert( QStringLiteral(\"gpu_amaze_debayer_active\"),\n"
                                                      "                           m_lastPresentedFrameUsedGpuAmazeDebayer );"), recordedAt);
    ASSERT_TRUE(amazeAt > recordedAt);
    const int loopAt = source.indexOf(QStringLiteral("for( auto it = stageTimingTelemetry.constBegin();"), amazeAt);
    ASSERT_TRUE(loopAt > amazeAt);
    const int loopEnd = source.indexOf(QStringLiteral("const QJsonObject frameColorTelemetry"), loopAt);
    ASSERT_TRUE(loopEnd > loopAt);
    const QString loop = source.mid(loopAt, loopEnd - loopAt);
    ASSERT_TRUE(loop.contains(QStringLiteral(
        "if( it.key() == QStringLiteral(\"gpu_bilinear_debayer_active\")\n"
        "                     || it.key() == QStringLiteral(\"gpu_amaze_debayer_active\") ) continue;")));
    ASSERT_TRUE(loop.indexOf(QStringLiteral("continue;")) < loop.indexOf(QStringLiteral("sample.insert( it.key(), it.value() );")));
}

// INFO-2 r2 (adversary pass 1 A5 on b056b902, introduced, major): pause on a valid HQ Dual-ISO frame with Raw Corrections on, then
// uncheck Raw Corrections before its replacement frame lands. The field read the live settings, so the label said "Dual-ISO off" over
// the already reconstructed frame. The field reads the presented frame's own state, recorded when it was requested, and the relabel
// key carries it so the replacement frame relabels.
TEST(PlaybackInfoLabel, InfoTwoR2A5TheDualIsoFieldDescribesTheDisplayedImageNotTheLiveSettings)
{
    // the label: the field is exactly the facts' state
    playback_info_label::Facts shown = ownerFacts();
    shown.dualIsoClip = true;
    shown.dualIsoOn = true;
    ASSERT_QSTR_EQ(QStringLiteral("Dual-ISO on"), playback_info_label::dualIsoField(shown));
    const QString header = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("bool dualIsoOn = false;")));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString draw = functionBody(source, QStringLiteral("void MainWindow::drawFrame( bool updateTimecodeLabel )"));
    ASSERT_TRUE(draw.contains(QStringLiteral("requestContext.dualIsoOn = playbackInfoLiveDualIsoOn();")));
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.dualIsoOn = playbackInfoDualIsoOn();")));
    ASSERT_FALSE(facts.contains(QStringLiteral("llrpGetFixRawMode")));   // no live read in the facts
    const QString reader = functionBody(source, QStringLiteral("bool MainWindow::playbackInfoDualIsoOn( void ) const"));
    ASSERT_TRUE(reader.contains(QStringLiteral(
        "return m_lastPresentedRequestContextValid ? m_lastPresentedRequestContext.dualIsoOn : playbackInfoLiveDualIsoOn();")));
    const QString key = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(key.contains(QStringLiteral("inputs.dualIsoOn = playbackInfoDualIsoOn();")));
    const QString mainHeader = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(mainHeader.contains(QStringLiteral("&& dualIsoOn == o.dualIsoOn")));
    // the class: no other label reader takes the Dual-ISO state from the live settings
    const QString info = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_FALSE(info.contains(QStringLiteral("playbackInfoLiveDualIsoOn")));
}

// INFO-2 r2 (adversary pass 1 A6 on b056b902, introduced, major): two interactive instances load all toggles enabled; A saves FPS off,
// then B saves Dual-ISO off from its existing view. B wrote its whole stale struct, FPS=true included, so the next launch lost A's
// choice. Each toggle persists only its own key.
TEST(PlaybackInfoLabel, InfoTwoR2A6EachToggleWritesOnlyItsOwnSettingsKey)
{
    const QString dir = QDir::tempPath() + QStringLiteral("/mlvapp-info2r2a6-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    ASSERT_FALSE(automation_settings::isolate(dir).isEmpty());
    // instance B loaded all six on (its in-memory copy), then A saved FPS off, then B saves Dual-ISO off
    const playback_info_label::Toggles instanceB = togglesFromMask(0x3F);
    ASSERT_TRUE(instanceB.fps);
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::fps, false);           // instance A
    playback_info_label::toggleWriteToSettings(&playback_info_label::Toggles::dualIso, false);       // instance B
    const playback_info_label::Toggles next = playback_info_label::togglesFromSettings();
    ASSERT_FALSE(next.fps);        // A's choice survives B's save
    ASSERT_FALSE(next.dualIso);
    ASSERT_TRUE(next.pipeline && next.scale && next.debayer && next.resolution);
    // each member maps to its own key, and a non-toggle member to none
    ASSERT_QSTR_EQ(QString::fromLatin1(playback_info_label::Settings::kKeyShowResolution()),
                   QString::fromLatin1(playback_info_label::toggleSettingsKey(&playback_info_label::Toggles::resolution)));
    ASSERT_QSTR_EQ(QString::fromLatin1(playback_info_label::Settings::kKeyShowPipeline()),
                   QString::fromLatin1(playback_info_label::toggleSettingsKey(&playback_info_label::Toggles::pipeline)));
    automation_settings::releaseForTest();
    QDir(dir).removeRecursively();
    // the wiring: the toggle handler writes its own choice, never the whole struct
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString handler = functionBody(source, QStringLiteral("void MainWindow::setPlaybackInfoToggle("));
    ASSERT_TRUE(handler.contains(QStringLiteral("playback_info_label::toggleWriteToSettings( field, on );")));
    ASSERT_FALSE(handler.contains(QStringLiteral("togglesWriteToSettings")));
    const QString policy = readRepoFile(QStringLiteral("platform/qt/PlaybackInfoLabelPolicy.h"));
    ASSERT_FALSE(policy.contains(QStringLiteral("inline void togglesWriteToSettings(")));
}

// INFO-2 r2 (adversary pass 1 A7 on b056b902, introduced, major): fullscreen GPU window, a paused idle tick, the first Play frame
// takes 900 ms, Resolution is disabled at 100 ms. The 250 ms relabel only stored the text for the next paint; the stall rule needs an
// earlier draw, so the old text stayed on screen until the first new paint. The stored text is owed a paint: INFO-2 pass 2 A1 (on
// 9496cb72) showed the first answer (a presentation-age rule) failed when a paused scrub had just presented a frame (30 ms old at
// the flush), so the debt is armed by the store itself and a frame presented SINCE the store is what clears it.
TEST(PlaybackInfoLabel, InfoTwoR2A7ADeferredPlayingRelabelIsVisibleWithinTheGatePlusATickWhenNoFrameArrives)
{
    // the policy: owed, no frame since the store, and the debt old enough (INFO-2 r4 A3: relative to the expected frame period)
    // the first frame of a Play at 24 fps (meter EMA 0): expected 42 ms, deadline max(50, 42 + 21) = 63
    ASSERT_TRUE(playback_info_label::labelPaintOwedDue(true, false, 63, 42));
    ASSERT_FALSE(playback_info_label::labelPaintOwedDue(true, false, 62, 42));   // a steady 24 fps Play's frame comes sooner
    ASSERT_TRUE(playback_info_label::labelPaintOwedDue(true, false, 900, 42));
    ASSERT_FALSE(playback_info_label::labelPaintOwedDue(true, true, 900, 42));    // a frame presented since the store carried the text
    ASSERT_FALSE(playback_info_label::labelPaintOwedDue(false, false, 900, 42));  // nothing stored
    ASSERT_TRUE(playback_info_label::labelPaintOwedDue(true, false, playback_info_label::kLabelPaintOwedMs, 0));   // no expected period known
    ASSERT_TRUE(playback_info_label::kLabelPaintOwedMs > 42);                 // one frame period at 24 fps never pays it
    // pass 2 A1's input: relabel paused at 0, a paused scrub presents at 220 (its age is 30 ms at the flush), Play at 230, flush at
    // 250 stores the text, the first Play frame is due at 1130. The debt is armed at 250 by the store, whatever the last
    // presentation's age was, so it is due by 250 + kLabelPaintOwedMs (a tick later), 800 ms before the frame.
    ASSERT_TRUE(playback_info_label::deferredRelabelDue(true, true, 250));
    const int storeAtMs = 250;
    ASSERT_TRUE(playback_info_label::labelPaintOwedDue(true, false, (storeAtMs + playback_info_label::kLabelPaintOwedMs + 8) - storeAtMs, 0));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    // INFO-2 r8 (sol r7 LABEL-STALL): both surfaces store a declined change, so the debt is armed on the CPU viewport too.
    // INFO-2 r9 (sol r8 A3): the arm sits inside the one store rule (InfoTwoR9A3Push* pins its shape)
    ASSERT_TRUE(push.contains(QStringLiteral(
        "    if( repaintNow ) m_lookLabelPaintOwedClock.invalidate();\n"
        "    else\n"
        "    {\n")));
    ASSERT_TRUE(push.contains(QStringLiteral(
        "        if( store.arm )\n"
        "        {\n"
        "            m_lookLabelPaintOwedClock.start();\n"
        "            m_lookLabelPaintOwedPresentedCount = m_playbackPresentedFrameCount;\n"
        "        }")));
    const QString settle = functionBody(source, QStringLiteral("void MainWindow::settleLookLabelPaintIfOwed( void )"));
    ASSERT_TRUE(settle.contains(QStringLiteral(
        "const bool framePresentedSinceStore = m_playbackPresentedFrameCount != m_lookLabelPaintOwedPresentedCount;")));
    // INFO-2 r9 (sol r8 A4): one step rule (labelPaintOwedStep) reads the Play state, the frame since the store and the deadline
    ASSERT_TRUE(settle.contains(QStringLiteral(
        "playback_info_label::labelPaintOwedStep(\n"
        "        owed, ui->actionPlay->isChecked(), framePresentedSinceStore, m_lookLabelPaintOwedClock.elapsed(),\n"
        "        playback_info_label::labelPaintOwedExpectedMs( m_lookLabelPaintOwedExpectedFloorMs,\n"
        "            playback_info_label::labelPaintExpectedFrameMs( getPlaybackFramerate(), m_playbackFpsEmaFrameMs ) ) );")));
    ASSERT_TRUE(settle.contains(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, true );")));
    // every tick, right after the gated flush
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    const int flushAt = tick.indexOf(QStringLiteral("flushPlaybackInfoIfDue();"));
    ASSERT_TRUE(flushAt >= 0);
    ASSERT_TRUE(tick.indexOf(QStringLiteral("settleLookLabelPaintIfOwed();"), flushAt) > flushAt);
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QElapsedTimer m_lookLabelPaintOwedClock;")));
    ASSERT_FALSE(source.contains(QStringLiteral("m_playbackPresentedClock")));   // the first answer's presentation-age clock is gone
}

// INFO-2 r4 (adversary r3 A3 on ce4a1a34): a native 10 fps clip in steady Play. The text is stored at 210 ms and the next frame is due
// at 310 ms; the fixed 50 ms debt paid an extra label paint at 264 ms on every relabel, so a steady Play under 20 fps added a paint
// of its own. The debt is relative to the expected frame period (the larger of the target period and the measured meter EMA), with
// half a period of margin, and never below kLabelPaintOwedMs.
TEST(PlaybackInfoLabel, InfoTwoR4A3TheLabelPaintDebtIsRelativeToTheExpectedFramePeriod)
{
    // R1a: the adversary's literal, stored at 210, checked at 264 (54 ms), 10 fps expected period 100 ms: no paint owed yet
    ASSERT_FALSE(playback_info_label::labelPaintOwedDue(true, false, 264 - 210, 100));
    // R1b: at 10 fps a real stall still pays, at 100 + 50 = 150 ms
    ASSERT_FALSE(playback_info_label::labelPaintOwedDue(true, false, 149, 100));
    ASSERT_TRUE(playback_info_label::labelPaintOwedDue(true, false, 150, 100));
    // R1c: the expected period is the larger of the target period and the measured EMA
    ASSERT_EQ(100, playback_info_label::labelPaintExpectedFrameMs(24.0, 100.0));   // a 24 fps target that plays at 10 fps
    ASSERT_EQ(42, playback_info_label::labelPaintExpectedFrameMs(24.0, 0.0));
    ASSERT_EQ(100, playback_info_label::labelPaintExpectedFrameMs(10.0, 0.0));
    ASSERT_EQ(0, playback_info_label::labelPaintExpectedFrameMs(0.0, 0.0));
}

// INFO-2 r5 (adversary r4 A3 on 9e5ada96, introduced, major): a 60 fps clip conformed to the accepted target 1 fps, handoffs at 8
// and 1008 ms, EMA 0, a relabel stored at 250 ms and the debt checked at 304 ms. The mapping refused every rate <= 1 fps, so the
// 1 fps period read as unknown, the deadline fell to 50 ms and an extra label paint landed 704 ms before the next paced frame. Every
// finite positive rate maps to its period ceil(1000 / fps); only a non-finite or non-positive rate (or EMA) is the typed unknown 0.
// The period is bounded by kLabelPaintMaxExpectedFrameMs, so no tiny rate overflows the qint64 cast or the 1.5x deadline.
TEST(PlaybackInfoLabel, InfoTwoR5A3EveryFinitePositiveRateMapsToItsPeriod)
{
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedDue;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    // R5a: the adversary's literal: target 1 fps, EMA 0 -> 1000 ms; checked 54 ms after the store: nothing owed
    ASSERT_EQ(1000, labelPaintExpectedFrameMs(1.0, 0.0));
    ASSERT_FALSE(labelPaintOwedDue(true, false, 304 - 250, labelPaintExpectedFrameMs(1.0, 0.0)));
    ASSERT_FALSE(labelPaintOwedDue(true, false, 1499, labelPaintExpectedFrameMs(1.0, 0.0)));
    ASSERT_TRUE(labelPaintOwedDue(true, false, 1500, labelPaintExpectedFrameMs(1.0, 0.0)));   // a real stall still pays
    // R5b: low valid rates map to their own period (ceil)
    ASSERT_EQ(42, labelPaintExpectedFrameMs(23.976, 0.0));
    ASSERT_EQ(667, labelPaintExpectedFrameMs(1.5, 0.0));
    ASSERT_EQ(2000, labelPaintExpectedFrameMs(0.5, 0.0));
    ASSERT_EQ(1, labelPaintExpectedFrameMs(1000.0, 0.0));
    // R5c: the typed unknown is only a non-finite or non-positive rate
    ASSERT_EQ(0, labelPaintExpectedFrameMs(0.0, 0.0));
    ASSERT_EQ(0, labelPaintExpectedFrameMs(-24.0, 0.0));
    ASSERT_EQ(0, labelPaintExpectedFrameMs(nan, 0.0));
    ASSERT_EQ(0, labelPaintExpectedFrameMs(inf, 0.0));
    ASSERT_EQ(0, labelPaintExpectedFrameMs(-inf, 0.0));
    // R5d: the EMA input follows the same rule (NaN / inf / <= 0 is unknown and never wins over a known target)
    ASSERT_EQ(42, labelPaintExpectedFrameMs(24.0, nan));
    ASSERT_EQ(42, labelPaintExpectedFrameMs(24.0, inf));
    ASSERT_EQ(42, labelPaintExpectedFrameMs(24.0, -5.0));
    ASSERT_EQ(1000, labelPaintExpectedFrameMs(nan, 1000.0));   // unknown target, measured 1 fps
    // R5e: a tiny positive rate (or a huge EMA) is bounded, never an overflowed cast; the deadline stays ordered
    const qint64 cap = playback_info_label::kLabelPaintMaxExpectedFrameMs;
    ASSERT_EQ(cap, labelPaintExpectedFrameMs(1e-300, 0.0));
    ASSERT_EQ(cap, labelPaintExpectedFrameMs(std::numeric_limits<double>::denorm_min(), 0.0));
    ASSERT_EQ(cap, labelPaintExpectedFrameMs(24.0, 1e300));
    ASSERT_FALSE(labelPaintOwedDue(true, false, cap, cap));
    ASSERT_TRUE(labelPaintOwedDue(true, false, cap + cap / 2, cap));
    // R5f: an out-of-range expected period handed straight to the debt is clamped too (no signed overflow in period + period/2)
    ASSERT_FALSE(labelPaintOwedDue(true, false, cap + cap / 2 - 1, std::numeric_limits<qint64>::max()));
    ASSERT_TRUE(labelPaintOwedDue(true, false, cap + cap / 2, std::numeric_limits<qint64>::max()));
}

// INFO-2 r5 (adversary r5 pass A3 on 976372d9, introduced, major): the same 1 fps conform target, fullscreen GPU window, a draw at
// 8 ms, the label stored at 250 ms and an idle tick at 512 ms (next handoff at 1008 ms). The 1500 ms debt declined, but the fps
// meter's fixed 500 ms reset entered a label "stall" (m_playbackFramesStalled, and pushLookLabelOverlay with a repaint), an extra
// paint of the retained frame 496 ms before the paced one. The label's stall is relative to the same expected-period deadline as its
// paint debt; the meter's own reset is unchanged. Adversary r5 pass A6 (advisory): labelPaintOwedDue(true, false, 50, INT64_MIN)
// added before it selected the unknown-period floor (signed overflow); labelPaintDeadlineMs selects the floor first.
TEST(PlaybackInfoLabel, InfoTwoR5A3bTheLabelStallIsRelativeToTheExpectedFramePeriod)
{
    using playback_info_label::labelFramesStallEntered;
    using playback_info_label::labelPaintDeadlineMs;
    using playback_info_label::labelPaintExpectedFrameMs;
    const qint64 oneFps = labelPaintExpectedFrameMs(1.0, 0.0);
    // R5g: the adversary's literal: the 512 ms reset tick, 504 ms after the 8 ms draw, is no label stall at 1 fps
    ASSERT_FALSE(labelFramesStallEntered(true, true, false, 512 - 8, oneFps));
    ASSERT_FALSE(labelFramesStallEntered(true, true, false, 1499, oneFps));
    ASSERT_TRUE(labelFramesStallEntered(true, true, false, 1500, oneFps));
    // R5h: ordinary rates keep r3's stall entry at the meter's reset (the deadline is far under 500 ms)
    ASSERT_TRUE(labelFramesStallEntered(true, true, false, 512 - 8, labelPaintExpectedFrameMs(24.0, 0.0)));
    ASSERT_TRUE(labelFramesStallEntered(true, true, false, 512 - 8, labelPaintExpectedFrameMs(10.0, 0.0)));
    ASSERT_TRUE(labelFramesStallEntered(true, true, false, 501, 0));   // unknown period: the 50 ms floor
    // R5i: a wrapped presentation age, or a negative draw age, is a stall as the meter reads it; paused or no draw never is
    ASSERT_TRUE(labelFramesStallEntered(true, true, true, 3, oneFps));
    ASSERT_TRUE(labelFramesStallEntered(true, true, false, -86399000, oneFps));
    ASSERT_FALSE(labelFramesStallEntered(false, true, false, 5000, oneFps));
    ASSERT_FALSE(labelFramesStallEntered(true, false, false, 5000, oneFps));
    // R5j (A6): the deadline selects the floor before any addition, and the debt and the stall share it
    const qint64 cap = playback_info_label::kLabelPaintMaxExpectedFrameMs;
    ASSERT_EQ(playback_info_label::kLabelPaintOwedMs, labelPaintDeadlineMs(std::numeric_limits<qint64>::min()));
    ASSERT_EQ(playback_info_label::kLabelPaintOwedMs, labelPaintDeadlineMs(-1));
    ASSERT_EQ(playback_info_label::kLabelPaintOwedMs, labelPaintDeadlineMs(0));
    ASSERT_EQ(playback_info_label::kLabelPaintOwedMs, labelPaintDeadlineMs(10));
    ASSERT_EQ(63, labelPaintDeadlineMs(42));
    ASSERT_EQ(1500, labelPaintDeadlineMs(1000));
    ASSERT_EQ(cap + cap / 2, labelPaintDeadlineMs(std::numeric_limits<qint64>::max()));
    ASSERT_TRUE(playback_info_label::labelPaintOwedDue(true, false, 50, std::numeric_limits<qint64>::min()));
    ASSERT_FALSE(playback_info_label::labelPaintOwedDue(true, false, 49, std::numeric_limits<qint64>::min()));
    // R5k: the tick's reset reads the label rule with the expected period, before the reset zeroes the EMA
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    // INFO-2 r9 (adversary passes 13 A4 and 14 A3): the same period, and an unpaid debt short of its deadline declines the stall
    const int enteredAt = tick.indexOf(QStringLiteral(
        "const bool stallEntered = playback_info_label::labelFramesStallEntered( ui->actionPlay->isChecked(), hasDraw, presentationAgeWrapped,\n"
        "                hasDraw ? playback_fps_meter::stampAgeMs( lastDrawTime, now ) : 0,\n"
        "                playback_info_label::labelPaintExpectedFrameMs( getPlaybackFramerate(), m_playbackFpsEmaFrameMs ) )\n"
        "                && !labelStallWaitsForOwedPaint;"));
    const int waitsAt = tick.indexOf(QStringLiteral(
        "const bool labelStallWaitsForOwedPaint = playback_info_label::labelStallWaitsForOwedPaint( m_lookLabelPaintOwedClock.isValid(),\n"
        "                m_playbackPresentedFrameCount != m_lookLabelPaintOwedPresentedCount,\n"
        "                m_lookLabelPaintOwedClock.isValid() ? m_lookLabelPaintOwedClock.elapsed() : 0,\n"
        "                playback_info_label::labelPaintOwedExpectedMs( m_lookLabelPaintOwedExpectedFloorMs,\n"
        "                    playback_info_label::labelPaintExpectedFrameMs( getPlaybackFramerate(), m_playbackFpsEmaFrameMs ) ) );"));
    ASSERT_TRUE(waitsAt >= 0);
    ASSERT_TRUE(enteredAt > waitsAt);
    const int emaZeroAt = tick.indexOf(QStringLiteral("m_playbackFpsEmaFrameMs = 0.0;"), enteredAt);
    ASSERT_TRUE(emaZeroAt > enteredAt);
    ASSERT_FALSE(tick.contains(QStringLiteral("const bool stallEntered = ui->actionPlay->isChecked() && hasDraw;")));
}

// INFO-2 r7 (sol r6 LABEL-STALL on db3b7ef5, blocker): fullscreen GPU window, a measured rate (23.9 fps), then a 1 fps conform target
// from settings, and an idle tick at draw age 512 ms. r5's stall helper declined (the label's deadline is 1500 ms), but the fps
// meter's fixed 500 ms reset still withdrew the rate with m_playbackInfoRateWithdrawn, so the push queued a retained-frame paint at
// once (MainWindow.cpp pushLookLabelOverlay repaintNow, GpuDisplayWindow::setLookLabelIfActive update()). The withdrawal repaints at
// once only when stopped or a label stall; otherwise its text is stored for the next frame and the paint debt pays at the deadline.
TEST(PlaybackInfoLabel, InfoTwoR7LabelStallTheMeterResetPaintsNoLabelBeforeTheLabelDeadline)
{
    using playback_info_label::labelFramesStallEntered;
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedDue;
    using playback_info_label::rateWithdrawalRepaintsNow;
    // R7a: sol's literal row. The expected period reads the target (1000 ms) over the measured EMA (1000 / 23.9 = 41.8 ms).
    const qint64 expected = labelPaintExpectedFrameMs(1.0, 1000.0 / 23.9);
    ASSERT_EQ(1000, expected);
    const bool stallAt512 = labelFramesStallEntered(true, true, false, 512, expected);
    ASSERT_FALSE(stallAt512);
    ASSERT_FALSE(rateWithdrawalRepaintsNow(true, stallAt512));
    // R7b: the stored text's debt (armed at the 512 ms reset; the EMA is zeroed by then) pays only at the 1500 ms deadline
    const qint64 expectedAfterReset = labelPaintExpectedFrameMs(1.0, 0.0);
    ASSERT_FALSE(labelPaintOwedDue(true, false, 1499, expectedAfterReset));
    ASSERT_TRUE(labelPaintOwedDue(true, false, 1500, expectedAfterReset));
    // R7c: a real stall, a stop, a wrap and an ordinary 24 fps reset still repaint at once
    ASSERT_TRUE(rateWithdrawalRepaintsNow(true, labelFramesStallEntered(true, true, false, 1500, expected)));
    ASSERT_TRUE(rateWithdrawalRepaintsNow(false, false));
    ASSERT_TRUE(rateWithdrawalRepaintsNow(true, labelFramesStallEntered(true, true, true, 3, expected)));
    ASSERT_TRUE(rateWithdrawalRepaintsNow(true, labelFramesStallEntered(true, true, false, 512, labelPaintExpectedFrameMs(24.0, 0.0))));
    // R7d: the playing reset of a measured rate short of the deadline (and Play before its first draw) adds no paint
    ASSERT_FALSE(rateWithdrawalRepaintsNow(true, labelFramesStallEntered(true, false, false, 0, expected)));
    // R7e: the wiring. The flag that makes pushLookLabelOverlay repaint at once is set only through the rule, with this reset's
    // stall answer, and the forced (store or paint) relabel follows it unconditionally.
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    const int enteredAt = tick.indexOf(QStringLiteral("const bool stallEntered = playback_info_label::labelFramesStallEntered("));
    const int ruleAt = tick.indexOf(QStringLiteral(
        "if( playback_info_label::rateWithdrawalRepaintsNow( ui->actionPlay->isChecked(), stallEntered ) )\n"
        "                    m_playbackInfoRateWithdrawn = true;"));
    const int forcedAt = tick.indexOf(QStringLiteral("updatePlaybackInfoLabel( true );"));
    ASSERT_TRUE(enteredAt >= 0);
    ASSERT_TRUE(ruleAt > enteredAt);
    ASSERT_TRUE(forcedAt > ruleAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_playbackInfoRateWithdrawn = true;"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("playback_info_label::rateWithdrawalRepaintsNow("))));
    // R7f: the push's repaint causes are unchanged, so the flag (now deadline-gated) and the stall are the only playing triggers
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    ASSERT_TRUE(push.contains(QStringLiteral(
        "const bool repaintNow = !ui->actionPlay->isChecked() || m_lookLabelOverlayText.isEmpty() || m_playbackInfoRateWithdrawn"
        " || m_playbackFramesStalled;")));
}

// INFO-2 r7 (adversary pass 10 A3 on 71d28ec9, introduced, major): fullscreen GPU window, a 24 fps target playing at 2.2 fps (EMA
// 450 ms), the meter's reset at draw age 512 ms and no handoff before 600 ms. The reset read a 675 ms deadline and stored the withdrawn
// text, but it had zeroed the EMA first, so the stored label's debt read the 24 fps target alone (63 ms) and painted at draw age 576 ms.
// The reset records the period it read before the zeroing as the debt's floor; settle waits for the larger of floor and current.
TEST(PlaybackInfoLabel, InfoTwoR7A3TheWithdrawalsPaintDebtKeepsThePeriodTheResetRead)
{
    using playback_info_label::labelFramesStallEntered;
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedDue;
    using playback_info_label::labelPaintOwedExpectedMs;
    using playback_info_label::rateWithdrawalRepaintsNow;
    // R7g: the adversary's literal row
    const qint64 beforeReset = labelPaintExpectedFrameMs(24.0, 450.0);
    ASSERT_EQ(450, beforeReset);
    ASSERT_FALSE(rateWithdrawalRepaintsNow(true, labelFramesStallEntered(true, true, false, 512, beforeReset)));
    const qint64 afterReset = labelPaintExpectedFrameMs(24.0, 0.0);
    ASSERT_EQ(42, afterReset);
    ASSERT_TRUE(labelPaintOwedDue(true, false, 576 - 512, afterReset));   // the defect: the zeroed EMA shrank the debt to 63 ms
    ASSERT_EQ(450, labelPaintOwedExpectedMs(beforeReset, afterReset));
    ASSERT_FALSE(labelPaintOwedDue(true, false, 576 - 512, labelPaintOwedExpectedMs(beforeReset, afterReset)));
    ASSERT_FALSE(labelPaintOwedDue(true, false, 674, labelPaintOwedExpectedMs(beforeReset, afterReset)));
    ASSERT_TRUE(labelPaintOwedDue(true, false, 675, labelPaintOwedExpectedMs(beforeReset, afterReset)));
    // R7h: no floor (0) is the current period; a larger current period wins over a floor
    ASSERT_EQ(42, labelPaintOwedExpectedMs(0, 42));
    ASSERT_EQ(1000, labelPaintOwedExpectedMs(450, 1000));
    ASSERT_EQ(7, labelPaintOwedExpectedMs(7, 0));   // a floor over an unknown current period
    // R7i: the wiring. The reset reads the period before it zeroes the EMA, raises the floor only after its forced relabel armed a
    // debt, the push sets the floor (from the one store rule, INFO-2 r9) before it arms, and the settle reads floor and current
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    const int readAt = tick.indexOf(QStringLiteral(
        "const qint64 labelExpectedBeforeResetMs = playback_info_label::labelPaintExpectedFrameMs( getPlaybackFramerate(), m_playbackFpsEmaFrameMs );"));
    const int zeroAt = tick.indexOf(QStringLiteral("m_playbackFpsEmaFrameMs = 0.0;"), readAt);
    const int forcedAt = tick.indexOf(QStringLiteral("updatePlaybackInfoLabel( true );"));
    // INFO-2 r9 (sol r8 A3): the raise never lowers the floor (InfoTwoR9A3Reset* pins the full statement)
    const int floorAt = tick.indexOf(QStringLiteral(
        "if( m_lookLabelPaintOwedClock.isValid() ) m_lookLabelPaintOwedExpectedFloorMs = playback_info_label::labelPaintOwedExpectedMs("));
    ASSERT_TRUE(readAt >= 0);
    ASSERT_TRUE(zeroAt > readAt);
    ASSERT_TRUE(forcedAt > zeroAt);
    ASSERT_TRUE(floorAt > forcedAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_lookLabelPaintOwedExpectedFloorMs, labelExpectedBeforeResetMs );"))));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    const int clearAt = push.indexOf(QStringLiteral("m_lookLabelPaintOwedExpectedFloorMs = store.floorMs;"));
    const int armAt = push.indexOf(QStringLiteral("m_lookLabelPaintOwedClock.start();"));
    ASSERT_TRUE(clearAt >= 0);
    ASSERT_TRUE(armAt > clearAt);
    const QString settle = functionBody(source, QStringLiteral("void MainWindow::settleLookLabelPaintIfOwed( void )"));
    ASSERT_TRUE(settle.contains(QStringLiteral("playback_info_label::labelPaintOwedExpectedMs( m_lookLabelPaintOwedExpectedFloorMs,")));
    ASSERT_TRUE(readRepoFile(QStringLiteral("platform/qt/MainWindow.h"))
                    .contains(QStringLiteral("qint64 m_lookLabelPaintOwedExpectedFloorMs = 0;")));
}

// INFO-2 r8 (sol r7 LABEL-STALL on 37257de5, blocker): the r7 row on the CPU viewport. Fullscreen CPU Play, a 1 fps conform target,
// a previously measured 23.9 fps, the meter's reset at draw age 512 ms, equal pending and painted pixmap serials. r7's rule declined
// the immediate repaint and the GPU window stored the text, but pushLookLabelOverlay never passed that decision to
// GraphicsZoomView::setLookLabel, which queued viewport()->update( dirty ) ~1 s before the 1500 ms deadline. The CPU setter now
// honours the same repaintNow: it stores the change (owed to the next frame's hand-over or to the paint debt, armed on both surfaces).
TEST(PlaybackInfoLabel, InfoTwoR8LabelStallTheCpuViewportHonoursTheSameRepaintDecision)
{
    using playback_info_label::CpuLabelPaint;
    using playback_info_label::cpuLabelPaint;
    using playback_info_label::labelFramesStallEntered;
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedDue;
    using playback_info_label::rateWithdrawalRepaintsNow;
    // R8a: sol's literal INV-1 CPU row through the push's decision (its repaintNow expression, pinned by R7f)
    const bool playing = true;
    const bool overlayEmpty = false;   // the label is shown, only the rate is withdrawn
    const bool stalled = labelFramesStallEntered(playing, true, false, 512, labelPaintExpectedFrameMs(1.0, 1000.0 / 23.9));
    ASSERT_FALSE(stalled);
    const bool withdrawn = rateWithdrawalRepaintsNow(playing, stalled);
    ASSERT_FALSE(withdrawn);
    const bool repaintNow = !playing || overlayEmpty || withdrawn || stalled;
    ASSERT_FALSE(repaintNow);
    const bool equalSerials = false;   // pending == painted: no handed-over frame waits for a paint
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::None), static_cast<int>(cpuLabelPaint(repaintNow, equalSerials, false)));
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::None), static_cast<int>(cpuLabelPaint(repaintNow, equalSerials, true)));
    // the stored text's debt (now armed on the CPU viewport too) pays at the 1500 ms deadline, not before
    ASSERT_FALSE(labelPaintOwedDue(true, false, 1499, labelPaintExpectedFrameMs(1.0, 0.0)));
    ASSERT_TRUE(labelPaintOwedDue(true, false, 1500, labelPaintExpectedFrameMs(1.0, 0.0)));
    // R8b: INV-1 row 3, stopped: the immediate paint stays (the label rects, or the whole viewport when no rect is known)
    const bool stoppedRepaintNow = !false || overlayEmpty || rateWithdrawalRepaintsNow(false, false) || false;
    ASSERT_TRUE(stoppedRepaintNow);
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::LabelRects), static_cast<int>(cpuLabelPaint(stoppedRepaintNow, false, false)));
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::WholeViewport), static_cast<int>(cpuLabelPaint(stoppedRepaintNow, false, true)));
    // R8c: a real label stall repaints at once; a frame already waiting for its paint is widened (r28), adding no paint
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::LabelRects), static_cast<int>(cpuLabelPaint(true, false, false)));
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::WholeViewport), static_cast<int>(cpuLabelPaint(false, true, false)));
    ASSERT_EQ(static_cast<int>(CpuLabelPaint::WholeViewport), static_cast<int>(cpuLabelPaint(true, true, false)));
    // R8d: the wiring. The push hands the CPU setter its one repaintNow and arms the debt whatever the surface.
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    ASSERT_TRUE(push.contains(QStringLiteral(
        "ui->graphicsView->setLookLabel( gpuWindow ? QString() : m_lookLabelOverlayText, repaintNow );")));
    ASSERT_TRUE(push.contains(QStringLiteral("    if( repaintNow ) m_lookLabelPaintOwedClock.invalidate();\n")));
    ASSERT_FALSE(push.contains(QStringLiteral("!gpuWindow ) m_lookLabelPaintOwedClock.invalidate();")));
    // the debt pays the CPU viewport's owed change as well as the GPU window's
    const QString settle = functionBody(source, QStringLiteral("void MainWindow::settleLookLabelPaintIfOwed( void )"));
    const int gpuPayAt = settle.indexOf(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, true );"));
    const int cpuPayAt = settle.indexOf(QStringLiteral(
        "ui->graphicsView->setLookLabel( GpuDisplayWindow::isActive() ? QString() : m_lookLabelOverlayText, true );"));
    ASSERT_TRUE(gpuPayAt >= 0);
    ASSERT_TRUE(cpuPayAt > gpuPayAt);
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("ui->graphicsView->setLookLabel("))));
    // R8e: the CPU setter. No default argument (a caller cannot drop the decision), the one policy call, and no update() but the
    // two the policy selects; a declined change stores the owed rects and returns before them.
    const QString header = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void setLookLabel(const QString &text, bool repaintNow);")));
    ASSERT_TRUE(header.contains(QStringLiteral("void notePixmapPresentSerial(quint64 serial);")));
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString setter = functionBody(zoom, QStringLiteral("void GraphicsZoomView::setLookLabel(const QString &text, bool repaintNow)"));
    const int ruleAt = setter.indexOf(QStringLiteral(
        "switch( playback_info_label::cpuLabelPaint( repaintNow, m_pixmapPendingSerial != m_pixmapPaintedSerial, dirty.isEmpty() ) )"));
    const int noneAt = setter.indexOf(QStringLiteral("case playback_info_label::CpuLabelPaint::None:"));
    const int rectsAt = setter.indexOf(QStringLiteral("case playback_info_label::CpuLabelPaint::LabelRects: viewport()->update( dirty ); break;"));
    const int wholeAt = setter.indexOf(QStringLiteral("case playback_info_label::CpuLabelPaint::WholeViewport: viewport()->update(); break;"));
    ASSERT_TRUE(ruleAt >= 0);
    ASSERT_TRUE(noneAt > ruleAt);
    ASSERT_TRUE(rectsAt > noneAt);
    ASSERT_TRUE(wholeAt > rectsAt);
    ASSERT_EQ(2, static_cast<int>(setter.count(QStringLiteral("update("))));
    const QString declined = setter.mid(noneAt, rectsAt - noneAt);
    ASSERT_TRUE(declined.contains(QStringLiteral("m_lookLabelPaintOwed = true;")));
    ASSERT_TRUE(declined.contains(QStringLiteral("return;")));
    // the owed change rides on the next frame's hand-over (the whole viewport: that paint credits the frame, r28)
    const QString handover = functionBody(zoom, QStringLiteral("void GraphicsZoomView::notePixmapPresentSerial(quint64 serial)"));
    const int owedAt = handover.indexOf(QStringLiteral("if( !m_lookLabelPaintOwed ) return;"));
    ASSERT_TRUE(owedAt >= 0);
    ASSERT_TRUE(handover.indexOf(QStringLiteral("viewport()->update();"), owedAt) > owedAt);
}

// INFO-2 r9 (sol r8 A3 on 2b195b9e, blocker): a second store must not move an unpaid label-paint debt EARLIER. Sol's row: fullscreen
// at a 24 fps target, EMA 450 ms, the meter's withdrawal at draw age 512 ms (its debt's floor 450, deadline 675 ms), an accepted async
// look landing at 520 ms, equal serials, no hand-over by 600 ms. The landing's push (pushLookLabelOverlay) cleared the floor and
// re-armed the clock at 520, so the settle read the zeroed EMA's 42 ms (deadline 63 ms) and paid at 584 ms: a retained-frame paint on
// the GPU window (setLookLabelIfActive -> update()) and a label-rect paint on the CPU viewport (setLookLabel -> viewport()->update),
// both from the same shared debt. The rule lives once in the push: a store that JOINS an unpaid debt (no frame presented since its
// arm) keeps the arm time and never lowers the floor; every arm records the period it reads, so no later EMA zeroing shrinks it.
TEST(PlaybackInfoLabel, InfoTwoR9A3ControlTheArithmeticAndTheDeclinedStoreOnBothSurfaces)
{
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedDue;
    using playback_info_label::labelPaintOwedExpectedMs;
    // R9a (control): sol's literal numbers on the existing policy. Withdrawal at 512 with floor 450: the debt is due at 512 + 675.
    const qint64 floorMs = labelPaintExpectedFrameMs(24.0, 450.0);
    const qint64 afterReset = labelPaintExpectedFrameMs(24.0, 0.0);
    ASSERT_EQ(450, floorMs);
    ASSERT_EQ(42, afterReset);
    ASSERT_FALSE(labelPaintOwedDue(true, false, 584 - 512, labelPaintOwedExpectedMs(floorMs, afterReset)));
    ASSERT_TRUE(labelPaintOwedDue(true, false, 1187 - 512, labelPaintOwedExpectedMs(floorMs, afterReset)));
    // R9a (control): the defect's arithmetic. Re-armed at 520 with the floor cleared, the debt was due at 520 + 63 = 583.
    ASSERT_TRUE(labelPaintOwedDue(true, false, 584 - 520, labelPaintOwedExpectedMs(0, afterReset)));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    // R9d (control, both surfaces): the one push hands the same repaintNow to the GPU window and to the CPU viewport, and the debt
    // rule runs between them on the push's repaintNow alone (no surface condition).
    const int gpuSetAt = push.indexOf(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, repaintNow );"));
    const int invalidateAt = push.indexOf(QStringLiteral("    if( repaintNow ) m_lookLabelPaintOwedClock.invalidate();\n"));
    const int cpuSetAt = push.indexOf(QStringLiteral(
        "ui->graphicsView->setLookLabel( gpuWindow ? QString() : m_lookLabelOverlayText, repaintNow );"));
    ASSERT_TRUE(gpuSetAt >= 0);
    ASSERT_TRUE(invalidateAt > gpuSetAt);
    ASSERT_TRUE(cpuSetAt > invalidateAt);
    // R9e (control, GPU window): a declined store queues no paint (the text waits for the next frame's paint)
    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString gpuSetter = functionBody(gpu, QStringLiteral("bool GpuDisplayWindow::setLookLabelIfActive(const QString &text, bool repaintNow)"));
    ASSERT_TRUE(gpuSetter.contains(QStringLiteral("win->m_lookLabelText = text;\n    if ( repaintNow ) win->update();")));
    // R9e (control, CPU viewport): a declined change stores and queues nothing (cpuLabelPaint None with equal serials)
    ASSERT_EQ(static_cast<int>(playback_info_label::CpuLabelPaint::None),
              static_cast<int>(playback_info_label::cpuLabelPaint(false, false, false)));
}

TEST(PlaybackInfoLabel, InfoTwoR9A3PushAStoreThatJoinsAnUnpaidDebtKeepsItsArmAndFloor)
{
    // R9b (RED on 2b195b9e): the shared push. It never clears the floor outside an arm, it asks the one store rule whether this
    // store joins an unpaid debt (the debt's clock valid, no frame presented since its arm), it takes the floor that rule returns,
    // and only an arm restarts the clock and the presented count.
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString push = functionBody(source, QStringLiteral("void MainWindow::pushLookLabelOverlay("));
    ASSERT_FALSE(push.contains(QStringLiteral("m_lookLabelPaintOwedExpectedFloorMs = 0;")));
    const int ruleAt = push.indexOf(QStringLiteral(
        "const playback_info_label::LabelPaintOwedStore store = playback_info_label::labelPaintOwedStore(\n"
        "            m_lookLabelPaintOwedClock.isValid(), m_playbackPresentedFrameCount != m_lookLabelPaintOwedPresentedCount,\n"
        "            m_lookLabelPaintOwedExpectedFloorMs,\n"
        "            playback_info_label::labelPaintExpectedFrameMs( getPlaybackFramerate(), m_playbackFpsEmaFrameMs ) );"));
    const int takeAt = push.indexOf(QStringLiteral("m_lookLabelPaintOwedExpectedFloorMs = store.floorMs;"));
    const int armIfAt = push.indexOf(QStringLiteral("if( store.arm )"));
    const int startAt = push.indexOf(QStringLiteral("m_lookLabelPaintOwedClock.start();"));
    const int countAt = push.indexOf(QStringLiteral("m_lookLabelPaintOwedPresentedCount = m_playbackPresentedFrameCount;"));
    ASSERT_TRUE(ruleAt >= 0);
    ASSERT_TRUE(takeAt > ruleAt);
    ASSERT_TRUE(armIfAt > takeAt);
    ASSERT_TRUE(startAt > armIfAt);
    ASSERT_TRUE(countAt > startAt);
    ASSERT_EQ(1, static_cast<int>(push.count(QStringLiteral("m_lookLabelPaintOwedClock.start();"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_lookLabelPaintOwedClock.start();"))));
}

TEST(PlaybackInfoLabel, InfoTwoR9A3ResetTheMeterResetOnlyRaisesAnUnpaidDebtsFloor)
{
    // R9c (RED on 2b195b9e): the meter reset raises the debt's floor and never lowers it (a reset joining an unpaid debt whose arm
    // read a larger period keeps it).
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent("));
    ASSERT_TRUE(tick.contains(QStringLiteral(
        "if( m_lookLabelPaintOwedClock.isValid() ) m_lookLabelPaintOwedExpectedFloorMs = playback_info_label::labelPaintOwedExpectedMs(\n"
        "                    m_lookLabelPaintOwedExpectedFloorMs, labelExpectedBeforeResetMs );")));
    ASSERT_FALSE(source.contains(QStringLiteral("m_lookLabelPaintOwedExpectedFloorMs = labelExpectedBeforeResetMs;")));
}

// INFO-2 r9 (sol r8 A4 on 2b195b9e, blocker): a Stop must PAY an unpaid label-paint debt, never drop it. Sol's row: CPU fullscreen,
// ShowFps=false, a Baseline -> Cinematic look change stored while playing (no paint of its own), Stop before the next hand-over, the
// stopped refresh 900 ms later. The Stop's relabel composes the same text (no rate shown), so updatePlaybackInfoLabel returns before
// any push; the next settle saw !isChecked and only invalidated the debt, so neither setter was reached and "Look: Baseline" stayed on
// screen until the stopped frame's refresh. The GPU window's setter shares that settle. The one settle rule: a frame since the store
// carried the text (clear); stopped, or playing past the deadline, pays both surfaces at once; and the Stop itself runs the settle.
TEST(PlaybackInfoLabel, InfoTwoR9A4ControlTheSkippedPushAndBothSurfacesPaymentBranches)
{
    // R9f (control): the Stop's push, when there is one, repaints at once (stopped), so only a skipped push leaves a debt
    const bool stoppedRepaintNow = !false || false || false || false;
    ASSERT_TRUE(stoppedRepaintNow);
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString info = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_TRUE(info.contains(QStringLiteral(
        "if( overlay == m_playbackInfoText && twin == m_playbackInfoStatusText && gpuWindow == m_lookLabelOverlayGpuWindow )")));
    // R9i (control, GPU window): the payment of an equal text repaints only when the drawn text differs
    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString gpuSetter = functionBody(gpu, QStringLiteral("bool GpuDisplayWindow::setLookLabelIfActive(const QString &text, bool repaintNow)"));
    ASSERT_TRUE(gpuSetter.contains(QStringLiteral("if ( repaintNow && win->m_lookLabelDrawnText != text ) win->update();")));
    // R9i (control, CPU viewport): the payment of an unchanged text proceeds only while a change is owed, and repaints its rects
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString cpuSetter = functionBody(zoom, QStringLiteral("void GraphicsZoomView::setLookLabel(const QString &text, bool repaintNow)"));
    ASSERT_TRUE(cpuSetter.contains(QStringLiteral("if( !changed && !( repaintNow && m_lookLabelPaintOwed ) ) return;")));
    ASSERT_EQ(static_cast<int>(playback_info_label::CpuLabelPaint::LabelRects),
              static_cast<int>(playback_info_label::cpuLabelPaint(true, false, false)));
}

TEST(PlaybackInfoLabel, InfoTwoR9A4SettleAStoppedSettlePaysBothSurfacesAndNeverDropsTheDebt)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    // R9g (RED on 2b195b9e): the settle never drops a debt while stopped. One step rule decides Keep / Clear / PayNow from the
    // Play state, a frame since the store and the deadline; Keep returns with the debt intact, Clear returns after invalidating it,
    // and PayNow reaches both surfaces' setters with repaintNow.
    const QString settle = functionBody(source, QStringLiteral("void MainWindow::settleLookLabelPaintIfOwed( void )"));
    ASSERT_FALSE(settle.contains(QStringLiteral("if( !ui->actionPlay->isChecked() || framePresentedSinceStore )")));
    const int stepAt = settle.indexOf(QStringLiteral(
        "const playback_info_label::LabelPaintOwedStep step = playback_info_label::labelPaintOwedStep(\n"
        "        owed, ui->actionPlay->isChecked(), framePresentedSinceStore, m_lookLabelPaintOwedClock.elapsed(),\n"
        "        playback_info_label::labelPaintOwedExpectedMs( m_lookLabelPaintOwedExpectedFloorMs,\n"
        "            playback_info_label::labelPaintExpectedFrameMs( getPlaybackFramerate(), m_playbackFpsEmaFrameMs ) ) );"));
    const int keepAt = settle.indexOf(QStringLiteral("if( step == playback_info_label::LabelPaintOwedStep::Keep ) return;"));
    const int invalidateAt = settle.indexOf(QStringLiteral("m_lookLabelPaintOwedClock.invalidate();"));
    const int clearAt = settle.indexOf(QStringLiteral("if( step == playback_info_label::LabelPaintOwedStep::Clear ) return;"));
    // both surfaces: the GPU window (equal text, drawn text differs: update()) and the CPU viewport (owed: its stored rects)
    const int gpuPayAt = settle.indexOf(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, true );"));
    const int cpuPayAt = settle.indexOf(QStringLiteral(
        "ui->graphicsView->setLookLabel( GpuDisplayWindow::isActive() ? QString() : m_lookLabelOverlayText, true );"));
    ASSERT_TRUE(stepAt >= 0);
    ASSERT_TRUE(keepAt > stepAt);
    ASSERT_TRUE(invalidateAt > keepAt);
    ASSERT_TRUE(clearAt > invalidateAt);
    ASSERT_TRUE(gpuPayAt > clearAt);
    ASSERT_TRUE(cpuPayAt > gpuPayAt);
    ASSERT_EQ(3, static_cast<int>(settle.count(QStringLiteral("return;"))));   // nothing owed, Keep and Clear: the only early exits
}

TEST(PlaybackInfoLabel, InfoTwoR9A4StopTheStopRunsTheSettleRightAfterItsRelabel)
{
    // R9h (RED on 2b195b9e): the Stop runs that settle itself, right after its relabel (whose equal composition may push nothing),
    // so the payment is queued at the Stop and never waits for a tick, a Look Assist session or the stopped frame's render.
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString toggled = functionBody(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    const int relabelAt = toggled.indexOf(QStringLiteral("    m_playbackFramesStalled = false;\n    updatePlaybackInfoLabel();\n"));
    const int stopSettleAt = toggled.indexOf(QStringLiteral("    settleLookLabelPaintIfOwed();"));
    ASSERT_TRUE(relabelAt >= 0);
    ASSERT_TRUE(stopSettleAt > relabelAt);
    ASSERT_TRUE(stopSettleAt < toggled.indexOf(QStringLiteral("cancelPlaybackDueWake();")));
}

namespace
{

// INFO-2 r9: the one paint debt the GPU window and the CPU viewport share (MainWindow's arm clock, presented count and floor), driven
// only through the policy rules, in the order pushLookLabelOverlay (store), the fps meter's reset (raise) and settleLookLabelPaintIfOwed
// (step) apply them. InfoTwoR9A3Push*, InfoTwoR9A3Reset* and InfoTwoR9A4Settle* pin that wiring; a PayNow step reaches both
// surfaces' setters with repaintNow (GPU: equal text, drawn text differs -> update(); CPU: owed -> its stored rects; R9i pins both).
struct SharedLabelDebt
{
    bool armed = false;
    qint64 armedAtMs = 0;
    quint64 armedPresented = 0;
    qint64 floorMs = 0;
    void store(bool repaintNow, qint64 nowMs, quint64 presented, qint64 expectedNowMs)
    {
        if ( repaintNow ) { armed = false; return; }
        const playback_info_label::LabelPaintOwedStore s =
            playback_info_label::labelPaintOwedStore(armed, presented != armedPresented, floorMs, expectedNowMs);
        floorMs = s.floorMs;
        if ( s.arm ) { armed = true; armedAtMs = nowMs; armedPresented = presented; }
    }
    void resetRaises(qint64 beforeResetMs)
    {
        if ( armed ) floorMs = playback_info_label::labelPaintOwedExpectedMs(floorMs, beforeResetMs);
    }
    playback_info_label::LabelPaintOwedStep settle(bool playing, qint64 nowMs, quint64 presented, qint64 expectedNowMs)
    {
        const playback_info_label::LabelPaintOwedStep step = playback_info_label::labelPaintOwedStep(
            armed, playing, presented != armedPresented, nowMs - armedAtMs,
            playback_info_label::labelPaintOwedExpectedMs(floorMs, expectedNowMs));
        if ( step != playback_info_label::LabelPaintOwedStep::Keep ) armed = false;
        return step;
    }
};

int stepOf(playback_info_label::LabelPaintOwedStep s) { return static_cast<int>(s); }

} // namespace

// INFO-2 r9 (sol r8 A3 + A4): the literal timelines on the shared debt. Draw at 0 ms, 24 fps target, EMA 450 ms before the meter's
// reset (labelPaintExpectedFrameMs 450) and the target's 42 ms after it; the presented-frame count is 7 until a frame comes.
TEST(PlaybackInfoLabel, InfoTwoR9A3A4TheSharedDebtTimelines)
{
    using playback_info_label::LabelPaintOwedStep;
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedStore;
    using playback_info_label::labelPaintOwedStep;
    const qint64 beforeReset = labelPaintExpectedFrameMs(24.0, 450.0);
    const qint64 afterReset = labelPaintExpectedFrameMs(24.0, 0.0);
    ASSERT_EQ(450, beforeReset);
    ASSERT_EQ(42, afterReset);
    // T1 (A3, sol's row): withdrawal stored at 512 (the EMA already zeroed), the reset raises the floor to 450, the async look landing
    // at 520 joins the unpaid debt. No paint at 584 (r8's), nor anywhere before 512 + 675 = 1187; paid at 1187.
    {
        SharedLabelDebt debt;
        debt.store(false, 512, 7, afterReset);
        debt.resetRaises(beforeReset);
        debt.store(false, 520, 7, afterReset);
        ASSERT_EQ(450, debt.floorMs);
        ASSERT_EQ(512, debt.armedAtMs);
        for ( qint64 t = 528; t < 1187; t += 8 )
            ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, t, 7, afterReset)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(true, 1187, 7, afterReset)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 1195, 7, afterReset)));   // paid once
    }
    // T2 (A3, the landing BEFORE the reset): the look store at 500 arms under EMA 450 (floor 450), the reset at 512 adds the
    // withdrawal to it. Paid at 500 + 675 = 1175, never on the zeroed EMA's 63 ms.
    {
        SharedLabelDebt debt;
        debt.store(false, 500, 7, beforeReset);
        debt.store(false, 512, 7, afterReset);
        debt.resetRaises(beforeReset);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 563, 7, afterReset)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 1174, 7, afterReset)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(true, 1175, 7, afterReset)));
    }
    // T3 (A3 sibling, ShowFps off: the reset withdraws nothing and raises nothing): a look store at 500 under EMA 450 keeps the floor
    // its arm read, so the EMA zeroing at 512 does not move its 675 ms deadline to 63 ms (r8 paid at 563).
    {
        SharedLabelDebt debt;
        debt.store(false, 500, 7, beforeReset);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 563, 7, afterReset)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(true, 1175, 7, afterReset)));
    }
    // T4 (A3, a run of stores never postpones): a store every 40 ms from 512 on still pays at 1187
    {
        SharedLabelDebt debt;
        debt.store(false, 512, 7, afterReset);
        debt.resetRaises(beforeReset);
        LabelPaintOwedStep last = LabelPaintOwedStep::Keep;
        qint64 paidAt = -1;
        for ( qint64 t = 520; t <= 1300 && paidAt < 0; t += 8 )
        {
            if ( ( t - 520 ) % 40 == 0 ) debt.store(false, t, 7, afterReset);
            last = debt.settle(true, t, 7, afterReset);
            if ( last == LabelPaintOwedStep::PayNow ) paidAt = t;
        }
        ASSERT_EQ(1192, paidAt);   // the first 8 ms tick at or past 1187
    }
    // T5 (control): a frame presented since the arm carried the text (Clear); the next store re-arms with the period read now
    {
        SharedLabelDebt debt;
        debt.store(false, 512, 7, afterReset);
        debt.resetRaises(beforeReset);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Clear), stepOf(debt.settle(true, 700, 8, afterReset)));
        debt.store(false, 710, 8, afterReset);
        ASSERT_EQ(710, debt.armedAtMs);
        ASSERT_EQ(42, debt.floorMs);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 772, 8, afterReset)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(true, 773, 8, afterReset)));
        // a store joining a debt whose frame came but was not settled yet re-arms (that frame could not carry the new text)
        SharedLabelDebt joined;
        joined.store(false, 100, 3, beforeReset);
        joined.store(false, 140, 4, afterReset);
        ASSERT_EQ(140, joined.armedAtMs);
        ASSERT_EQ(42, joined.floorMs);
    }
    // T6 (A4, sol's row): Baseline -> Cinematic stored at 100 while playing (fps off), Stop at 120 before any hand-over. The Stop's
    // equal composition pushes nothing; its settle pays at once (both surfaces), not at the stopped frame's refresh 900 ms later.
    {
        SharedLabelDebt debt;
        debt.store(false, 100, 3, afterReset);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(false, 120, 3, afterReset)));
        ASSERT_FALSE(debt.armed);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(false, 1020, 4, afterReset)));   // nothing left at the refresh
    }
    // T7 (controls): stopped with a frame since the store clears; nothing owed keeps; a repaint-now push pays and disarms
    ASSERT_EQ(stepOf(LabelPaintOwedStep::Clear), stepOf(labelPaintOwedStep(true, false, true, 3, afterReset)));
    ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(labelPaintOwedStep(false, false, false, 900, afterReset)));
    ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(labelPaintOwedStep(false, true, false, 900, afterReset)));
    {
        SharedLabelDebt debt;
        debt.store(false, 100, 3, afterReset);
        debt.store(true, 110, 3, afterReset);
        ASSERT_FALSE(debt.armed);
    }
    // T8 (bounds): an unknown period (0 or negative) arms with no floor; a join keeps a floor over an unknown period
    ASSERT_EQ(0, labelPaintOwedStore(false, false, 450, 0).floorMs);
    ASSERT_EQ(0, labelPaintOwedStore(false, false, 450, -5).floorMs);
    ASSERT_TRUE(labelPaintOwedStore(false, false, 450, 0).arm);
    ASSERT_FALSE(labelPaintOwedStore(true, false, 450, 0).arm);
    ASSERT_EQ(450, labelPaintOwedStore(true, false, 450, -5).floorMs);
    ASSERT_EQ(1000, labelPaintOwedStore(true, false, 450, 1000).floorMs);
}

// INFO-2 r9 (adversary pass 13 A4 on a5b5ed51, introduced, major): a 60 fps clip conformed to a saved 1 fps target, a draw at 0 ms, a
// resolution relabel stored at 450 ms (debt floor 1000, deadline 1500 ms), the 24 fps target from 488 ms, no hand-over before the
// meter's reset at 512 ms. The reset tested the label stall against the new 42 ms period (deadline 63 ms), entered it, and its
// repaint-now push (pushLookLabelOverlay: m_playbackFramesStalled) paid the debt 62 ms after the store on both surfaces. Pass 14 A3 on
// 2adbdc1f: pass 13's answer compared the DRAW age with the debt's period, but the debt's deadline runs from its STORE: a 3 fps
// target, ShowFps off, a relabel stored at 450 ms (floor 334, deadline 450 + 501 = 951 ms) and the reset at draw age 512 >= 501 still
// paid it 439 ms early. The reset now declines the label stall while an unpaid debt is short of its own deadline
// (labelStallWaitsForOwedPaint); the settle pays it there. With nothing owed (or a due or carried debt) the stall test is unchanged.
TEST(PlaybackInfoLabel, InfoTwoR9AdvA4TheResetsStallNeverPaysAnUnpaidDebtBeforeItsDeadline)
{
    using playback_info_label::LabelPaintOwedStep;
    using playback_info_label::labelFramesStallEntered;
    using playback_info_label::labelPaintExpectedFrameMs;
    using playback_info_label::labelPaintOwedExpectedMs;
    using playback_info_label::labelStallWaitsForOwedPaint;
    const qint64 oneFps = labelPaintExpectedFrameMs(1.0, 0.0);
    const qint64 threeFps = labelPaintExpectedFrameMs(3.0, 0.0);
    const qint64 target24 = labelPaintExpectedFrameMs(24.0, 0.0);
    ASSERT_EQ(1000, oneFps);
    ASSERT_EQ(334, threeFps);
    ASSERT_EQ(42, target24);
    // P13 (pass 13 A4): the relabel at 450 arms under 1 fps; the target is 24 fps from 488; the reset at draw age 512
    {
        SharedLabelDebt debt;
        debt.store(false, 450, 7, oneFps);
        ASSERT_EQ(1000, debt.floorMs);
        ASSERT_TRUE(labelFramesStallEntered(true, true, false, 512, target24));   // the stall test alone (the defect's input)
        const bool waits = labelStallWaitsForOwedPaint(debt.armed, false, 512 - 450, labelPaintOwedExpectedMs(debt.floorMs, target24));
        ASSERT_TRUE(waits);
        ASSERT_FALSE(labelFramesStallEntered(true, true, false, 512, target24) && !waits);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 1949, 7, target24)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(true, 1950, 7, target24)));
    }
    // P14 (pass 14 A3): 3 fps target, ShowFps off, the relabel stored at 450 (floor 334, deadline 951), the reset at draw age 512
    {
        SharedLabelDebt debt;
        debt.store(false, 450, 7, threeFps);
        ASSERT_EQ(334, debt.floorMs);
        ASSERT_TRUE(labelFramesStallEntered(true, true, false, 512, threeFps));   // draw age 512 >= the draw-relative 501
        const bool waits = labelStallWaitsForOwedPaint(debt.armed, false, 512 - 450, labelPaintOwedExpectedMs(debt.floorMs, threeFps));
        ASSERT_TRUE(waits);
        ASSERT_FALSE(labelFramesStallEntered(true, true, false, 512, threeFps) && !waits);
        ASSERT_EQ(stepOf(LabelPaintOwedStep::Keep), stepOf(debt.settle(true, 950, 7, threeFps)));
        ASSERT_EQ(stepOf(LabelPaintOwedStep::PayNow), stepOf(debt.settle(true, 951, 7, threeFps)));
    }
    // controls: nothing owed, a debt a frame already carried, and a due debt leave the stall test as it was
    ASSERT_FALSE(labelStallWaitsForOwedPaint(false, false, 0, 1000));
    ASSERT_FALSE(labelStallWaitsForOwedPaint(true, true, 62, 1000));
    ASSERT_FALSE(labelStallWaitsForOwedPaint(true, false, 1500, 1000));
    ASSERT_TRUE(labelStallWaitsForOwedPaint(true, false, 1499, 1000));
    ASSERT_TRUE(labelFramesStallEntered(true, true, false, 512, target24) && !labelStallWaitsForOwedPaint(false, false, 0, target24));
    ASSERT_TRUE(labelFramesStallEntered(true, true, true, 3, target24));   // a wrap with nothing owed is still a stall
    // the wiring: the reset reads the gate with the debt's own clock, presented count and period, and gates the one stall test
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "const bool labelStallWaitsForOwedPaint = playback_info_label::labelStallWaitsForOwedPaint( m_lookLabelPaintOwedClock.isValid(),")));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("playback_info_label::labelFramesStallEntered("))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("&& !labelStallWaitsForOwedPaint;"))));
    ASSERT_FALSE(source.contains(QStringLiteral("labelPaintStallExpectedMs")));
}

// INFO-2 r2 (adversary pass 2 A2 on 9496cb72, introduced, major): 24 fps, start on paused frame 0, Cut Out 3, Loop off. Frames 1 and
// 2 hand off at 8 and 117 ms; the frame-2 request consumes the first stamp, then the next advance stops Play. The Play toggle set the
// meter's seen count to the presentation count at the STOP as well as at the start, dropping the final 109 ms interval. It does so
// at the start only.
TEST(PlaybackInfoLabel, InfoTwoR2A2TheStopOfAPlayKeepsThePresentationsTheMeterHasNotSteppedOn)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString toggled = functionBody(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    ASSERT_FALSE(toggled.isEmpty());
    ASSERT_TRUE(toggled.contains(QStringLiteral(
        "if( checked ) m_playbackFpsMeterSeenPresentedCount = m_playbackPresentedFrameCount;")));
    ASSERT_FALSE(toggled.contains(QStringLiteral("\n    m_playbackFpsMeterSeenPresentedCount = m_playbackPresentedFrameCount;")));
    // the advisory: the span helper's rounding addition does not overflow int
    ASSERT_EQ(1073741824, playback_fps_meter::presentedIntervalMs(2147483647, 2));
}

// INFO-2 r2 (adversary pass 1 A8 on b056b902, introduced, major): a 60 fps clip conformed to 24, stalled at "--/60 fps (60->24)";
// 30 is selected with no conform override and no further presentation. The status meter refreshed but the corner stayed at 60->24
// because the relabel key never saw the conform rate. The rate is in the key and the conform funnel asks for the relabel, whatever
// the measured fps does.
TEST(PlaybackInfoLabel, InfoTwoR2A8TheCornerRelabelsOnAConformRateChangeIndependentlyOfMeasuredFps)
{
    playback_info_label::Facts f = ownerFacts();
    f.clipFps = 60.0;
    f.playing = true;
    f.achievedFps = 0.0;   // stalled: "--"
    f.playbackRate = 24.0;
    ASSERT_QSTR_EQ(QStringLiteral("--/60 fps (60->24)"), playback_info_label::fpsField(f));
    f.playbackRate = 30.0;
    ASSERT_QSTR_EQ(QStringLiteral("--/60 fps (60->30)"), playback_info_label::fpsField(f));
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString key = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_TRUE(key.contains(QStringLiteral("inputs.playbackRate = m_pMlvObject ? getPlaybackFramerate() : 0.0;")));
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("&& playbackRate == o.playbackRate")));
    const QString apply = functionBody(source, QStringLiteral("void MainWindow::applyPlaybackConformSettings( bool persist )"));
    const int statusAt = apply.indexOf(QStringLiteral("refreshPlaybackFpsStatus();"));
    ASSERT_TRUE(statusAt >= 0);
    const int relabelAt = apply.indexOf(QStringLiteral("refreshPlaybackInfoOnInputChange( infoStatus, m_playbackInfoInputs.scopeCaveat );"), statusAt);
    ASSERT_TRUE(relabelAt > statusAt);
    // nothing in the relabel reads a measured rate (the key is the conform rate, not the achieved fps)
    ASSERT_FALSE(key.contains(QStringLiteral("m_playbackInfoFpsShown")));
}

// PLAYBACK-INFO-DF-DROPPED-COUNT-1. Owner, 2026-12-03: "If DF is on, shouldnt we show the number of frames dropped in the
// metadata next to "DF On"?" The overlay's DF field reads "DF on (N dropped)": N = whole timeline frames the drop-frame tick
// jumped past in this run (playback_frame_range::dropFrameTickSkippedFrames), counted only in playbackHandling's Drop Frame branch.
namespace
{

playback_frame_range::DropFrameTickResult dfTick(double correctedStart, double position, int wrapWidth = 0, int wrapLaps = 0)
{
    playback_frame_range::DropFrameTickResult t;
    t.correctedStart = correctedStart;
    t.position = position;
    t.wrapWidth = wrapWidth;
    t.wrapLaps = wrapLaps;
    t.wrapped = wrapLaps > 0;
    return t;
}

QString lineB(const playback_info_label::Facts &f, bool includeFps)
{
    return playback_info_label::compose(f, playback_info_label::Toggles(), includeFps).section(QLatin1Char('\n'), 1, 1);
}

} // namespace

TEST(PlaybackInfoLabel, DfCountZeroAndN)
{
    playback_info_label::Facts f = ownerFacts();
    f.dropCountKnown = true;
    f.droppedFrames = 0;
    ASSERT_TRUE(lineB(f, true).contains(QStringLiteral("DF on (0 dropped)")));
    f.droppedFrames = 42;
    ASSERT_QSTR_EQ(QStringLiteral("24 fps") + dot() + QStringLiteral("DF on (42 dropped)") + dot() + QStringLiteral("Dual-ISO on")
                       + dot() + QStringLiteral("1920x1080"),
                   lineB(f, true));
    f.playing = true;
    f.achievedFps = 23.9;
    ASSERT_TRUE(lineB(f, true).contains(QStringLiteral("23.9/24 fps") + dot() + QStringLiteral("DF on (42 dropped)") + dot()));
    // not known (stopped before any Play, after a seek while stopped, a clip change): exactly "DF on"
    f.dropCountKnown = false;
    ASSERT_TRUE(lineB(f, true).contains(dot() + QStringLiteral("DF on") + dot()));
    ASSERT_FALSE(lineB(f, true).contains(QStringLiteral("dropped")));
    ASSERT_QSTR_EQ(QStringLiteral("DF on"), playback_info_label::dropFrameField(f, true));
    f.dropCountKnown = true;
    ASSERT_QSTR_EQ(QStringLiteral("DF on (42 dropped)"), playback_info_label::dropFrameField(f, true));
    // the fps toggle off hides the whole DF field, count included
    playback_info_label::Toggles t;
    t.fps = false;
    ASSERT_FALSE(playback_info_label::compose(f, t, true).contains(QStringLiteral("DF")));
}

TEST(PlaybackInfoLabel, DfCountReset)
{
    playback_info_label::DropFrameRunCount run;
    ASSERT_FALSE(run.armed);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.add(5);   // disarmed: a no-op
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.restart(true);
    ASSERT_TRUE(run.armed);
    run.add(3);
    run.add(0);    // no-op
    run.add(-7);   // no-op
    run.add(std::numeric_limits<qint64>::min());   // no-op, no overflow
    ASSERT_EQ(static_cast<qint64>(3), run.dropped);
    run.restart(true);   // Play start / a seek while playing / DF toggle while playing
    ASSERT_TRUE(run.armed);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.add(2);
    run.restart(false);   // clip change / a seek or DF toggle while stopped
    ASSERT_FALSE(run.armed);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.add(9);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    playback_info_label::Facts f = ownerFacts();
    f.dropCountKnown = run.armed;
    f.droppedFrames = run.dropped;
    ASSERT_QSTR_EQ(QStringLiteral("DF on"), playback_info_label::dropFrameField(f, true));
}

TEST(PlaybackInfoLabel, DfCountSaturates)
{
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    run.dropped = std::numeric_limits<qint64>::max() - 1;
    run.add(5);
    ASSERT_EQ(std::numeric_limits<qint64>::max(), run.dropped);
    run.add(std::numeric_limits<qint64>::max());
    ASSERT_EQ(std::numeric_limits<qint64>::max(), run.dropped);
    ASSERT_QSTR_EQ(QStringLiteral("999999+"), playback_info_label::droppedCountText(1000000));
    ASSERT_QSTR_EQ(QStringLiteral("999999"), playback_info_label::droppedCountText(999999));
    ASSERT_QSTR_EQ(QStringLiteral("999999+"), playback_info_label::droppedCountText(std::numeric_limits<qint64>::max()));
    ASSERT_QSTR_EQ(QStringLiteral("0"), playback_info_label::droppedCountText(0));
    ASSERT_QSTR_EQ(QStringLiteral("0"), playback_info_label::droppedCountText(-1));
    ASSERT_QSTR_EQ(QStringLiteral("0"), playback_info_label::droppedCountText(std::numeric_limits<qint64>::min()));
    playback_info_label::Facts f = ownerFacts();
    f.dropCountKnown = true;
    f.droppedFrames = run.dropped;
    ASSERT_QSTR_EQ(QStringLiteral("DF on (999999+ dropped)"), playback_info_label::dropFrameField(f, true));
}

TEST(PlaybackInfoLabel, DfOffUnchanged)
{
    playback_info_label::Facts f = ownerFacts();
    f.dropFrame = false;
    f.dropCountKnown = true;
    f.droppedFrames = 7;
    ASSERT_TRUE(lineB(f, true).contains(dot() + QStringLiteral("DF off") + dot()));
    ASSERT_TRUE(lineB(f, false).startsWith(QStringLiteral("DF off") + dot()));
    ASSERT_FALSE(playback_info_label::compose(f, playback_info_label::Toggles(), true).contains(QStringLiteral("dropped")));
    ASSERT_FALSE(playback_info_label::compose(f, playback_info_label::Toggles(), false).contains(QStringLiteral("dropped")));
    ASSERT_QSTR_EQ(QStringLiteral("DF off"), playback_info_label::dropFrameField(f, true));
    ASSERT_QSTR_EQ(QStringLiteral("DF off"), playback_info_label::dropFrameField(f, false));
}

// PLAYBACK-INFO-DF-DROPPED-COUNT-WINDOWED-1: the status-bar twin carries "DF on (N dropped)" too, while the 4th-arg
// log-diff key (includeDroppedCount=false) omits the count so updatePlaybackInfoLabel never spams playback_info_label.update.
TEST(PlaybackInfoLabel, TwinShowsDroppedCountAndLogKeyOmitsIt)
{
    playback_info_label::Facts f = ownerFacts();
    f.dropCountKnown = true;
    f.droppedFrames = 9;
    for ( int playing = 0; playing < 2; ++playing )
    {
        f.playing = playing != 0;
        const QString twin = playback_info_label::compose(f, playback_info_label::Toggles(), false);
        const QString logKey = playback_info_label::compose(f, playback_info_label::Toggles(), false, false);
        ASSERT_TRUE(twin.contains(QStringLiteral("\nDF on (9 dropped)") + dot()));
        ASSERT_FALSE(twin.contains(QStringLiteral(" fps")));
        ASSERT_TRUE(logKey.contains(QStringLiteral("\nDF on") + dot()));
        ASSERT_FALSE(logKey.contains(QStringLiteral("dropped")));
        f.droppedFrames = 10;
        const QString twinNext = playback_info_label::compose(f, playback_info_label::Toggles(), false);
        ASSERT_TRUE(twinNext.contains(QStringLiteral("\nDF on (10 dropped)") + dot()));
        ASSERT_QSTR_EQ(logKey, playback_info_label::compose(f, playback_info_label::Toggles(), false, false));
        f.droppedFrames = 9;
    }
    ASSERT_QSTR_EQ(QStringLiteral("DF on"), playback_info_label::dropFrameField(f, false));
    ASSERT_QSTR_EQ(QStringLiteral("DF on (9 dropped)"), playback_info_label::dropFrameField(f, true));
}

TEST(PlaybackInfoLabel, DfCountTickSkipped)
{
    using playback_frame_range::dropFrameTickSkippedFrames;
    // not lapped: equals playback_native_pace::skippedFrames(correctedStart, position) on every row
    struct Row { double from; double to; int64_t expected; };
    const Row rows[] = {
        { 5.0, 6.0, 0 },          // one-frame step
        { 10.2, 13.7, 2 },        // 11 and 12 jumped past
        { 7.3, 7.3, 0 },          // hold
        { 7.3, 7.9, 0 },          // sub-frame
        { 10.0, 5.0, 0 },         // backward
        { 0.0, 24.0, 23 },        // a stall's catch-up
        { 6.9999999999, 9.0, 1 }, // the 1e-9 band reads 7 -> 9, as skippedFrames
    };
    for ( const Row &r : rows )
    {
        const playback_frame_range::DropFrameTickResult t = dfTick(r.from, r.to);
        ASSERT_EQ(r.expected, dropFrameTickSkippedFrames(t));
        ASSERT_EQ(static_cast<int64_t>(playback_native_pace::skippedFrames(r.from, r.to)), dropFrameTickSkippedFrames(t));
    }
    // the real engine, not lapped, at random-ish positions: equal to skippedFrames from correctedStart
    for ( int i = 0; i < 200; ++i )
    {
        const double start = 1.0 + ( i * 7 % 40 ) + ( i % 10 ) * 0.1;
        const double delta = ( i % 13 ) * 0.37;
        const playback_frame_range::DropFrameTickResult t =
            playback_frame_range::advanceDropFrameTick(start, delta, 1, 1000, false, false);
        ASSERT_FALSE(playback_frame_range::dropFrameTickLapped(t));
        ASSERT_EQ(static_cast<int64_t>(playback_native_pace::skippedFrames(t.correctedStart, t.position)),
                  dropFrameTickSkippedFrames(t));
    }
    // lapped, non-conform, cut 1..50 (wrapWidth 49): the cut's last frame 49 is never shown, so 48.5 -> 0.5 skips nothing
    {
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(48.5, 1.0, 1, 50, true, false);
        ASSERT_EQ(49, t.wrapWidth);
        ASSERT_EQ(1, t.wrapLaps);
        ASSERT_TRUE(t.position == 0.5);
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(t));
    }
    // 40 -> 5 over one lap: 41..48 and 0..4 jumped past (13); counting the travel once, never the lap twice
    ASSERT_EQ(static_cast<int64_t>(13), dropFrameTickSkippedFrames(dfTick(40.0, 5.0, 49, 1)));
    {
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(40.0, 14.0, 1, 50, true, false);
        ASSERT_EQ(1, t.wrapLaps);
        ASSERT_TRUE(t.position == 5.0);
        ASSERT_EQ(static_cast<int64_t>(13), dropFrameTickSkippedFrames(t));
    }
    // conform, cut 1..50 (wrapWidth 50): the last frame 49 IS shown, 49 -> 0 is a one-frame step
    {
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(49.0, 1.0, 1, 50, true, true);
        ASSERT_EQ(50, t.wrapWidth);
        ASSERT_EQ(1, t.wrapLaps);
        ASSERT_TRUE(t.position == 0.0);
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(t));
    }
    // multi-lap: wrapWidth 2, three laps, 0 -> 1 travelled 7 frames, 6 jumped past
    ASSERT_EQ(static_cast<int64_t>(6), dropFrameTickSkippedFrames(dfTick(0.0, 1.0, 2, 3)));
    // a correction (fold or clamp) is a rebase: only the delta's step from correctedStart counts
    {
        // Loop cut 41..50 under a stale playhead at 10: folded onto 40, then 1.5 frames -> 41.5 (from 10 it would read 30)
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(10.0, 1.5, 41, 50, true, false);
        ASSERT_TRUE(t.corrected);
        ASSERT_TRUE(t.correctedStart == 40.0);
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(t));
    }
    {
        // Loop cut 1..50, stale 120 + 1.2: folded onto 22 (wrapped, zero laps), 22 -> 23.2
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(120.0, 1.2, 1, 50, true, false);
        ASSERT_TRUE(t.corrected);
        ASSERT_TRUE(t.wrapped);
        ASSERT_EQ(0, t.wrapLaps);
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(t));
        // and a stale fold whose delta then skips: 22 -> 25.2 jumps 23 and 24
        const playback_frame_range::DropFrameTickResult s = playback_frame_range::advanceDropFrameTick(120.0, 3.2, 1, 50, true, false);
        ASSERT_EQ(static_cast<int64_t>(2), dropFrameTickSkippedFrames(s));
    }
    {
        // non-Loop clamp of a stale 100 onto the last frame 49: nothing travelled
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(100.0, 1.0, 1, 50, false, false);
        ASSERT_TRUE(t.corrected);
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(t));
    }
    // a "wrapped" flag with no lap (the fold) or a non-positive width / lap count adds no lap term
    {
        playback_frame_range::DropFrameTickResult t = dfTick(22.0, 25.2, 49, 0);
        t.wrapped = true;
        ASSERT_EQ(static_cast<int64_t>(2), dropFrameTickSkippedFrames(t));
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(40.0, 5.0, 0, 1)));
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(40.0, 5.0, -49, 1)));
        ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(40.0, 5.0, 49, -1)));
    }
    // non-finite or absurd positions count nothing
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(1.0, nan)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(nan, 10.0)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(1.0, inf)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(-inf, 10.0)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(1.0, 2e15)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(-2e15, 10.0)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(dfTick(1.0, nan, 49, 1)));
    ASSERT_EQ(static_cast<int64_t>(0), dropFrameTickSkippedFrames(
        playback_frame_range::advanceDropFrameTick(nan, 1.0, 1, 50, true, false)));
    // wrapWidth * wrapLaps beyond INT_MAX is formed in int64 (an int product overflows)
    ASSERT_EQ(static_cast<int64_t>(99999900000LL),
              dropFrameTickSkippedFrames(dfTick(99999.5, 0.5, 100000, 1000000)));
    ASSERT_EQ(static_cast<int64_t>(std::numeric_limits<int>::max()) * std::numeric_limits<int>::max() - 1,
              dropFrameTickSkippedFrames(dfTick(0.0, 0.0, std::numeric_limits<int>::max(), std::numeric_limits<int>::max())));
}

// The MainWindow wiring of the count (MainWindow is not linked into console_tests, so it is pinned as source text).
TEST(PlaybackInfoLabel, DfCountMainWindowWiring)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString addLine = QStringLiteral("m_dropFrameRun.add( playback_frame_range::dropFrameTickSkippedFrames( dropFrameTick ) );");
    // exactly once in the source, inside playbackHandling's Drop Frame branch
    ASSERT_EQ(1, static_cast<int>(source.count(addLine)));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dropFrameRun.add("))));
    const QString handling = functionBody(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)"));
    const int addAt = handling.indexOf(addLine);
    ASSERT_TRUE(addAt >= 0);
    // after the paced-hold landing clamp and after the source counter's tick
    const int clampAt = handling.indexOf(QStringLiteral("playback_frame_range::pacedMeasuredHoldLandTick( dropFrameTick, pacedLanding );"));
    const int counterAt = handling.indexOf(QStringLiteral(
        "m_sourceAdvance.noteEngineTick( dropFrameTick.correctedStart, dropFrameTick.position, dropFrameLapped );"));
    ASSERT_TRUE(clampAt >= 0);
    ASSERT_TRUE(counterAt > clampAt);
    ASSERT_TRUE(addAt > counterAt);
    // not inside the smoke-only block that follows (never gated on m_playbackSmokeActive)
    const QString betweenCounterAndAdd = handling.mid(counterAt, addAt - counterAt);
    ASSERT_FALSE(betweenCounterAndAdd.contains(QStringLiteral("m_playbackSmokeActive")));
    ASSERT_FALSE(betweenCounterAndAdd.contains(QLatin1Char('{')));
    const int smokeAt = handling.indexOf(QStringLiteral("if( m_playbackSmokeActive )"), counterAt);
    ASSERT_TRUE(smokeAt > addAt);
    // nothing else of the count in playbackHandling: no relabel, no dirty flag, no per-frame string
    ASSERT_FALSE(handling.contains(QStringLiteral("updatePlaybackInfoLabel")));
    ASSERT_FALSE(handling.contains(QStringLiteral("m_playbackInfoInputsDirty")));
    ASSERT_FALSE(handling.contains(QStringLiteral("droppedCountText")));
    ASSERT_FALSE(handling.contains(QStringLiteral("restartDropFrameRunCount")));
    ASSERT_EQ(1, static_cast<int>(handling.count(QStringLiteral("m_dropFrameRun"))));

    // the restart helper: one relabel (through the playing gate) only when the overlay's DF text changes and the caller does
    // not relabel itself (r1 iteration 2, adversary pass 2 A1 on c5a17f60)
    const QString restart = functionBody(source, QStringLiteral("void MainWindow::restartDropFrameRunCount( bool armed, bool callerRelabels )"));
    ASSERT_TRUE(restart.contains(QStringLiteral("const bool hadShown = m_dropFrameRun.armed;")));
    ASSERT_TRUE(restart.contains(QStringLiteral("const qint64 hadDropped = m_dropFrameRun.dropped;")));
    ASSERT_TRUE(restart.contains(QStringLiteral("m_dropFrameRun.restart( armed );")));
    ASSERT_TRUE(restart.contains(QStringLiteral(
        "if( !callerRelabels && m_fileLoaded && playback_info_label::dropRunRestartChangesShownText( hadShown, hadDropped, armed ) )")));
    ASSERT_EQ(1, static_cast<int>(restart.count(QStringLiteral("updatePlaybackInfoLabel();"))));

    // Play start arms it BEFORE the toggle's relabel (which it leaves to the toggle); Stop does not reset it
    const QString play = functionBody(source, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    const int playRestartAt = play.indexOf(QStringLiteral("if( checked ) restartDropFrameRunCount( true, true );"));
    ASSERT_TRUE(playRestartAt >= 0);
    ASSERT_TRUE(play.indexOf(QStringLiteral("updatePlaybackInfoLabel();")) > playRestartAt);
    ASSERT_EQ(1, static_cast<int>(play.count(QStringLiteral("restartDropFrameRunCount"))));

    // a user/programmatic seek (not an engine move) restarts it, armed only while playing
    const QString slider = functionBody(source, QStringLiteral("void MainWindow::on_horizontalSliderPosition_valueChanged(int position)"));
    const int userBlockAt = slider.indexOf(QStringLiteral("if( !m_playbackInternalSliderAdvance )\n    {"));
    ASSERT_TRUE(userBlockAt >= 0);
    const int userBlockEnd = slider.indexOf(QStringLiteral("\n    }"), userBlockAt);
    const int sliderRestartAt = slider.indexOf(QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );"));
    ASSERT_TRUE(sliderRestartAt > userBlockAt);
    ASSERT_TRUE(sliderRestartAt < userBlockEnd);
    ASSERT_EQ(1, static_cast<int>(slider.count(QStringLiteral("restartDropFrameRunCount"))));

    // a clip load (both open paths) restarts it, armed only while Play stays on (r5 hub ruling, adversary b99b193b A1);
    // the session's clear disarms it
    const QString playingRestart = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");
    const QString open = functionBody(source, QStringLiteral("int MainWindow::openMlv( QString fileName )"));
    ASSERT_EQ(1, static_cast<int>(open.count(playingRestart)));
    ASSERT_FALSE(open.contains(QStringLiteral("restartDropFrameRunCount( false );")));
    ASSERT_TRUE(open.indexOf(playingRestart) > open.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue( 0 );")));
    const QString preview = functionBody(source, QStringLiteral("int MainWindow::openMlvForPreview(QString fileName)"));
    ASSERT_EQ(1, static_cast<int>(preview.count(playingRestart)));
    ASSERT_FALSE(preview.contains(QStringLiteral("restartDropFrameRunCount( false );")));
    ASSERT_TRUE(preview.indexOf(playingRestart) > preview.indexOf(QStringLiteral("m_fileLoaded = true;")));
    const QString del = functionBody(source, QStringLiteral("void MainWindow::deleteSession()"));
    ASSERT_TRUE(del.contains(QStringLiteral("restartDropFrameRunCount( false );")));

    // the DF toggle restarts it BEFORE its relabel
    const int dfConnectAt = source.indexOf(QStringLiteral("connect( ui->actionDropFrameMode,"));
    ASSERT_TRUE(dfConnectAt >= 0);
    const int dfLambdaEnd = source.indexOf(QStringLiteral("} );"), dfConnectAt);
    const QString dfLambda = source.mid(dfConnectAt, dfLambdaEnd - dfConnectAt);
    const int dfRestartAt = dfLambda.indexOf(QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked(), true );"));
    ASSERT_TRUE(dfRestartAt >= 0);
    ASSERT_TRUE(dfLambda.indexOf(QStringLiteral("updatePlaybackInfoLabel();")) > dfRestartAt);

    // the facts read the run
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts("));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.dropCountKnown = m_dropFrameRun.armed;")));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.droppedFrames = m_dropFrameRun.dropped;")));

    // the overlay picks the count up through the existing dirty flag and 250 ms gate (the fps gate, and since r2 the relabel key:
    // DfCountR2A1APresentedFrameWhoseCountGrewRelabelsThroughTheGate); no new relabel source while playing
    ASSERT_TRUE(source.contains(QStringLiteral("if( m_lookLabelFullscreenShown && m_playbackInfoToggles.fps ) m_playbackInfoInputsDirty = true;")));

    // the policy: compose takes includeDroppedCount (default true, so overlay and twin both show count; logKey passes false)
    const QString policy = readRepoFile(QStringLiteral("platform/qt/PlaybackInfoLabelPolicy.h"));
    ASSERT_TRUE(policy.contains(QStringLiteral("if( toggles.fps ) lineB << dropFrameField( facts, includeDroppedCount );")));

    // the header declares the member and the helper
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("playback_info_label::DropFrameRunCount m_dropFrameRun;")));
    ASSERT_TRUE(header.contains(QStringLiteral("void restartDropFrameRunCount( bool armed, bool callerRelabels = false );")));
}

// r1 iteration 2 (adversary pass 2 A1 on c5a17f60, introduced major): 24 fps fullscreen, DF on, 8 dropped shown, frames presented
// 800 ms apart (the fps meter resets every 500 ms, so its gate never marks the label dirty), then Home while playing: the run
// restarted to 0 but nothing relabelled, so the overlay kept the previous run's "8 dropped" indefinitely. A restart whose overlay
// text changes relabels once through the playing gate (a user event, never per frame); one that leaves the text alone adds nothing.
TEST(PlaybackInfoLabel, DfCountR1I2ARestartThatChangesTheTextRelabels)
{
    using playback_info_label::dropRunRestartChangesShownText;
    ASSERT_TRUE(dropRunRestartChangesShownText(true, 8, true));     // the adversary's row: Home while playing, "(8)" -> "(0)"
    ASSERT_FALSE(dropRunRestartChangesShownText(true, 0, true));    // "(0)" -> "(0)": scrubbing a clean run adds no relabel
    ASSERT_TRUE(dropRunRestartChangesShownText(true, 0, false));    // "(0)" -> "DF on": a seek while stopped, a clip change
    ASSERT_TRUE(dropRunRestartChangesShownText(true, 8, false));
    ASSERT_TRUE(dropRunRestartChangesShownText(false, 0, true));    // "DF on" -> "(0)": a seek while playing after a disarm
    ASSERT_FALSE(dropRunRestartChangesShownText(false, 0, false));  // "DF on" -> "DF on"
    ASSERT_TRUE(dropRunRestartChangesShownText(true, std::numeric_limits<qint64>::max(), true));
    // the text it decides on is the overlay's own
    playback_info_label::Facts before = ownerFacts();
    before.dropCountKnown = true;
    before.droppedFrames = 8;
    playback_info_label::Facts after = before;
    after.droppedFrames = 0;
    ASSERT_FALSE(playback_info_label::dropFrameField(before, true) == playback_info_label::dropFrameField(after, true));
    // the playing relabel goes through the one gate (deferred within 250 ms, flushed by the timer tick), never around it
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString restart = functionBody(source, QStringLiteral("void MainWindow::restartDropFrameRunCount( bool armed, bool callerRelabels )"));
    ASSERT_FALSE(restart.contains(QStringLiteral("updatePlaybackInfoLabel( true )")));
    ASSERT_FALSE(restart.contains(QStringLiteral("m_playbackInfoInputsDirty")));
    ASSERT_FALSE(restart.contains(QStringLiteral("isChecked()")));   // no longer stopped-only
    // the seeks reach it with the default (they do not relabel themselves)
    ASSERT_TRUE(functionBody(source, QStringLiteral("void MainWindow::on_horizontalSliderPosition_valueChanged(int position)"))
                    .contains(QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );")));
}

// r1 iteration 1 (adversary pass 1 A1 on daa62fee, introduced major): a seek that lands on the slider's CURRENT value emits no
// valueChanged, yet the handler still moves m_newPosDropMode (Home with the slider on 0 after a lapped tick left 0.5 with 8
// drops counted). Every handler that seeks by setValue followed by a direct m_newPosDropMode write restarts the run itself.
TEST(PlaybackInfoLabel, DfCountR1A1EverySameValueSeekRestartsTheRun)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString first = functionBody(source, QStringLiteral("void MainWindow::on_actionGoto_First_Frame_triggered()"));
    const QString last = functionBody(source, QStringLiteral("void MainWindow::on_actionGoto_Last_Frame_triggered()"));
    for ( const QString &body : { first, last } )
    {
        const int restartAt = body.indexOf(QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );"));
        ASSERT_TRUE(restartAt >= 0);
        // after both branches' position writes, so it runs whichever branch moved the playhead
        ASSERT_TRUE(restartAt > body.lastIndexOf(QStringLiteral("m_newPosDropMode = ")));
    }
    // the class: every "setValue( x ); m_newPosDropMode = x" seek outside the engine restarts the run in its own body
    const QRegularExpression seek(QStringLiteral("ui->horizontalSliderPosition->setValue\\([^\\n]*\\);\\n\\s*m_newPosDropMode = "));
    QRegularExpressionMatchIterator it = seek.globalMatch(source);
    int sites = 0;
    while ( it.hasNext() )
    {
        const QRegularExpressionMatch m = it.next();
        const int fnAt = source.lastIndexOf(QRegularExpression(QStringLiteral("\\n[A-Za-z][^\\n]*MainWindow::[A-Za-z_]+\\(")), m.capturedStart());
        ASSERT_TRUE(fnAt >= 0);
        const QString body = functionBody(source, source.mid(fnAt + 1, source.indexOf(QLatin1Char('('), fnAt) - fnAt));
        ASSERT_FALSE(body.contains(QStringLiteral("void MainWindow::playbackHandling(")));
        ASSERT_TRUE(body.contains(QStringLiteral("restartDropFrameRunCount(")) || body.contains(QStringLiteral("m_dropFrameRun")));
        ++sites;
    }
    ASSERT_TRUE(sites >= 5);   // Home (2 branches), End (2 branches), Stop
}

// r1 iteration 1 (adversary pass 1 A1 notes: Stop's return-to-cut-in seek vs the Stop retention rule): the transport Stop is a seek
// to cut-in then a pause. A playing run keeps its count across that seek (Stop never resets: the last run stays shown); a Stop
// pressed while already stopped is a plain seek, so the stopped label loses its count.
TEST(PlaybackInfoLabel, DfCountR1A1TransportStopKeepsThePlayingRunsCount)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString stop = functionBody(source, QStringLiteral("void MainWindow::on_actionStop_triggered()"));
    const int savedAt = stop.indexOf(QStringLiteral("const playback_info_label::DropFrameRunCount runBeforeStopSeek = m_dropFrameRun;"));
    const int seekAt = stop.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue( cutInFrame );"));
    const int restoredAt = stop.indexOf(QStringLiteral("if( stopWasPlaying ) m_dropFrameRun = runBeforeStopSeek;"));
    const int stoppedAt = stop.indexOf(QStringLiteral("else restartDropFrameRunCount( false );"));
    const int pauseAt = stop.indexOf(QStringLiteral("ui->actionPlay->setChecked( false );"));
    ASSERT_TRUE(savedAt >= 0);
    ASSERT_TRUE(seekAt > savedAt);
    ASSERT_TRUE(restoredAt > seekAt);
    ASSERT_TRUE(stoppedAt > restoredAt);
    ASSERT_TRUE(pauseAt > stoppedAt);
    ASSERT_TRUE(stop.contains(QStringLiteral("const bool stopWasPlaying = ui->actionPlay->isChecked();")));
    // the run struct is plain data, so the restore is exact
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    run.add(8);
    const playback_info_label::DropFrameRunCount saved = run;
    run.restart(true);   // the seek's valueChanged while playing
    run = saved;
    ASSERT_TRUE(run.armed);
    ASSERT_EQ(static_cast<qint64>(8), run.dropped);
}

// r2 (adversary pass 3 A1 on ca3839a6, introduced major): 24 fps clip, DF on, playing fullscreen with FPS/DF shown and stable
// presentation inputs, frames presented 800 ms apart. The fps meter resets after every > 500 ms gap, so its 250 ms gate never marks
// the label dirty; the drop-frame tick lands on 127 from 125.992 and adds one drop, yet refreshPlaybackInfoOnInputChange (run by
// every presented frame) compared equal because the count was not in its key, and the overlay kept "DF on (0 dropped)". The key
// carries the run (armed, dropped): a presented frame whose count changed marks the info dirty, and the one 250 ms gate relabels.
// Presentation-driven only: playbackHandling gains nothing, and a stall (no presented frame) adds no paint.
TEST(PlaybackInfoLabel, DfCountR2A1APresentedFrameWhoseCountGrewRelabelsThroughTheGate)
{
    // the adversary's row on the policy: the count grows 0 -> 1 in an armed run; the overlay text changes, the twin does not
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    playback_info_label::Facts before = ownerFacts();
    before.dropFrame = true;
    before.dropCountKnown = run.armed;
    before.droppedFrames = run.dropped;
    run.add(playback_frame_range::dropFrameTickSkippedFrames(
        playback_frame_range::advanceDropFrameTick(125.992, 1.008, 1, 10000, true, false)));
    ASSERT_EQ(static_cast<qint64>(1), run.dropped);
    playback_info_label::Facts after = before;
    after.dropCountKnown = run.armed;
    after.droppedFrames = run.dropped;
    const playback_info_label::Toggles toggles;
    ASSERT_TRUE(toggles.fps);
    ASSERT_TRUE(playback_info_label::compose(before, toggles, true).contains(QStringLiteral("DF on (0 dropped)")));
    ASSERT_TRUE(playback_info_label::compose(after, toggles, true).contains(QStringLiteral("DF on (1 dropped)")));
    // the twin grows (0 dropped) -> (1 dropped) too, while the log-diff key omits dropped so counter growth never spams logs
    ASSERT_TRUE(playback_info_label::compose(before, toggles, false).contains(QStringLiteral("DF on (0 dropped)")));
    ASSERT_TRUE(playback_info_label::compose(after, toggles, false).contains(QStringLiteral("DF on (1 dropped)")));
    ASSERT_QSTR_EQ(playback_info_label::compose(before, toggles, false, false),
                   playback_info_label::compose(after, toggles, false, false));
    ASSERT_FALSE(playback_info_label::compose(after, toggles, false, false).contains(QStringLiteral("dropped")));

    // the relabel key (MainWindow.h) carries the run and compares it
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    const int structAt = header.indexOf(QStringLiteral("struct PlaybackInfoInputs"));
    ASSERT_TRUE(structAt >= 0);
    const int structEnd = header.indexOf(QStringLiteral("PlaybackInfoInputs m_playbackInfoInputs;"), structAt);
    ASSERT_TRUE(structEnd > structAt);
    const QString key = header.mid(structAt, structEnd - structAt);
    ASSERT_TRUE(key.contains(QStringLiteral("bool dropCountArmed = false;")));
    ASSERT_TRUE(key.contains(QStringLiteral("qint64 droppedFrames = 0;")));
    ASSERT_TRUE(key.contains(QStringLiteral("dropCountArmed == o.dropCountArmed")));
    ASSERT_TRUE(key.contains(QStringLiteral("droppedFrames == o.droppedFrames")));

    // the refresh sets them from the same run the facts read, before its equality return
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString refresh = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    ASSERT_FALSE(refresh.isEmpty());
    const int equalAt = refresh.indexOf(QStringLiteral("if( inputs == m_playbackInfoInputs ) return;"));
    ASSERT_TRUE(equalAt >= 0);
    const int armedAt = refresh.indexOf(QStringLiteral("inputs.dropCountArmed = m_dropFrameRun.armed;"));
    const int droppedAt = refresh.indexOf(QStringLiteral("inputs.droppedFrames = m_dropFrameRun.dropped;"));
    ASSERT_TRUE(armedAt >= 0);
    ASSERT_TRUE(droppedAt >= 0);
    ASSERT_TRUE(armedAt < equalAt);
    ASSERT_TRUE(droppedAt < equalAt);
    const QString facts = functionBody(source, QStringLiteral("playback_info_label::Facts MainWindow::playbackInfoFacts( void )"));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.dropCountKnown = m_dropFrameRun.armed;")));
    ASSERT_TRUE(facts.contains(QStringLiteral("facts.droppedFrames = m_dropFrameRun.dropped;")));
    // while playing a changed key only marks the info dirty (the one 250 ms gate relabels, <= 4 Hz); never a direct relabel
    const int playingAt = refresh.indexOf(QStringLiteral("if( ui->actionPlay->isChecked() ) { m_playbackInfoInputsDirty = true; return; }"));
    ASSERT_TRUE(playingAt > equalAt);
    ASSERT_FALSE(refresh.contains(QStringLiteral("updatePlaybackInfoLabel( true )")));
    // every presented frame runs the refresh (presentation-driven), and the timer tick flushes the dirty info when due
    const QString presented = functionBody(source, QStringLiteral("void MainWindow::recordPresentedFrame("));
    ASSERT_TRUE(presented.contains(QStringLiteral("refreshPlaybackInfoOnInputChange( gpuPlaybackPipelineStatus, m_playbackInfoInputs.scopeCaveat );")));
    const QString tick = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    ASSERT_TRUE(tick.contains(QStringLiteral("flushPlaybackInfoIfDue();")));
    ASSERT_TRUE(playback_info_label::deferredRelabelDue(true, true, 250));
    ASSERT_FALSE(playback_info_label::deferredRelabelDue(true, true, 249));
    ASSERT_TRUE(playback_info_label::deferredRelabelDue(true, false, 0));
    // nothing added to playbackHandling: it only adds to the run (no relabel, no dirty flag, no key write)
    const QString handling = functionBody(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)"));
    ASSERT_FALSE(handling.contains(QStringLiteral("refreshPlaybackInfoOnInputChange")));
    ASSERT_FALSE(handling.contains(QStringLiteral("m_playbackInfoInputs")));
    ASSERT_EQ(1, static_cast<int>(handling.count(QStringLiteral("m_dropFrameRun"))));
}

// r2 iteration 1 (adversary pass 4 A1 on bdd2c06a, introduced major): the key held (armed, 18) from the last presented frame; Home
// restarts the run and relabels "DF on (0 dropped)", but the cached key keeps (armed, 18). One 800 ms tick then advances 0 -> 19.2
// and adds 18 drops, the frame is presented, and the key rebuilds (armed, 18): equal, so nothing marks the info dirty and the
// overlay keeps "(0 dropped)" over a run of 18. The key carries a run generation, bumped by every restart (a MainWindow member,
// never part of the run struct, so the transport Stop's restore of the playing run cannot roll it back and repeat an older value).
TEST(PlaybackInfoLabel, DfCountR2I1ARestartedRunThatRegrowsToTheCachedCountStillRelabels)
{
    // the adversary's row on the value: (armed, dropped) alone repeats across the restart
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    run.add(18);
    const playback_info_label::DropFrameRunCount cached = run;   // what the key last saw
    run.restart(true);                                           // Home while playing
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.add(playback_frame_range::dropFrameTickSkippedFrames(
        playback_frame_range::advanceDropFrameTick(0.0, 19.2, 1, 10000, true, false)));
    ASSERT_EQ(static_cast<qint64>(18), run.dropped);
    ASSERT_TRUE(run.armed == cached.armed && run.dropped == cached.dropped);   // why the count alone cannot key the run

    // the key carries the generation and compares it
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    const int structAt = header.indexOf(QStringLiteral("struct PlaybackInfoInputs"));
    ASSERT_TRUE(structAt >= 0);
    const int structEnd = header.indexOf(QStringLiteral("PlaybackInfoInputs m_playbackInfoInputs;"), structAt);
    ASSERT_TRUE(structEnd > structAt);
    const QString key = header.mid(structAt, structEnd - structAt);
    ASSERT_TRUE(key.contains(QStringLiteral("quint64 dropRunGeneration = 0;")));
    ASSERT_TRUE(key.contains(QStringLiteral("dropRunGeneration == o.dropRunGeneration")));
    // the generation is a MainWindow member beside the run, not a field of the run struct (the Stop restore copies the struct)
    ASSERT_TRUE(header.contains(QStringLiteral("quint64 m_dropFrameRunGeneration = 0;")));
    const QString policy = readRepoFile(QStringLiteral("platform/qt/PlaybackInfoLabelPolicy.h"));
    const int runAt = policy.indexOf(QStringLiteral("struct DropFrameRunCount"));
    ASSERT_TRUE(runAt >= 0);
    ASSERT_FALSE(policy.mid(runAt, policy.indexOf(QStringLiteral("};"), runAt) - runAt).contains(QStringLiteral("eneration")));

    // every restart goes through the one helper, which bumps the generation after the restart
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("m_dropFrameRun.restart("))));
    const QString restart = functionBody(source, QStringLiteral("void MainWindow::restartDropFrameRunCount( bool armed, bool callerRelabels )"));
    const int restartAt = restart.indexOf(QStringLiteral("m_dropFrameRun.restart( armed );"));
    const int bumpAt = restart.indexOf(QStringLiteral("++m_dropFrameRunGeneration;"));
    ASSERT_TRUE(restartAt >= 0);
    ASSERT_TRUE(bumpAt > restartAt);
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("++m_dropFrameRunGeneration;"))));
    ASSERT_FALSE(source.contains(QStringLiteral("m_dropFrameRunGeneration =")));   // never assigned back (only the header's initialiser)
    // the refresh keys it before its equality return
    const QString refresh = functionBody(source, QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange("));
    const int genAt = refresh.indexOf(QStringLiteral("inputs.dropRunGeneration = m_dropFrameRunGeneration;"));
    ASSERT_TRUE(genAt >= 0);
    ASSERT_TRUE(genAt < refresh.indexOf(QStringLiteral("if( inputs == m_playbackInfoInputs ) return;")));
    // the Stop restore copies the run struct only, so the generation the seek's restart bumped stays bumped
    const QString stop = functionBody(source, QStringLiteral("void MainWindow::on_actionStop_triggered()"));
    ASSERT_FALSE(stop.contains(QStringLiteral("m_dropFrameRunGeneration")));
    ASSERT_FALSE(functionBody(source, QStringLiteral("void MainWindow::playbackHandling(int timeDiff)")).contains(QStringLiteral("m_dropFrameRunGeneration")));
}

// r2 iteration 2 (adversary pass 5 A1 on 89b317d6, introduced major): 50-frame 24 fps clip, DF on, 8 dropped, Stop with Cut In 1
// (slider 0, the run kept), then Back 1 Second: the target clamps to 0, setValue emits no valueChanged, and the stopped overlay kept
// "DF on (8 dropped)" instead of "DF on". The same holds for Next/Previous Frame and Forward 1 Second at the clip's ends. Every
// user seek handler that moves the slider restarts the run in its own body, after its setValue (as Home, End and Stop do).
TEST(PlaybackInfoLabel, DfCountR2I2AEverySeekHandlerRestartsTheRunItself)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    for ( const char *slot : { "void MainWindow::on_actionNextFrame_triggered()",
                               "void MainWindow::on_actionPreviousFrame_triggered()",
                               "void MainWindow::on_actionSeekBackwardOneSecond_triggered()",
                               "void MainWindow::on_actionSeekForwardOneSecond_triggered()" } )
    {
        const QString body = functionBody(source, QString::fromLatin1(slot));
        ASSERT_FALSE(body.isEmpty());
        const int seekAt = body.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue("));
        const int restartAt = body.indexOf(QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );"));
        ASSERT_TRUE(seekAt >= 0);
        ASSERT_TRUE(restartAt > seekAt);
    }
    // the class: every user action slot (on_*) that moves the position slider restarts or restores the run in its own body
    const QRegularExpression slotDecl(QStringLiteral("\\nvoid MainWindow::(on_[A-Za-z0-9_]+)\\(([^)\\n]*)\\)\\n\\{"));
    QRegularExpressionMatchIterator it = slotDecl.globalMatch(source);
    int seekSlots = 0;
    while ( it.hasNext() )
    {
        const QRegularExpressionMatch m = it.next();
        const QString body = functionBody(source, m.captured(0).mid(1, m.captured(0).indexOf(QLatin1Char('(')) ));
        if ( !body.contains(QStringLiteral("ui->horizontalSliderPosition->setValue(")) ) continue;
        if ( m.captured(1) == QStringLiteral("on_horizontalSliderPosition_valueChanged") ) continue;
        ASSERT_TRUE(body.contains(QStringLiteral("restartDropFrameRunCount(")) || body.contains(QStringLiteral("m_dropFrameRun")));
        ++seekSlots;
    }
    ASSERT_TRUE(seekSlots >= 7);   // Home, End, Stop, Next, Previous, Back 1 s, Forward 1 s
    // the adversary's row: Back 1 s at slider 0 targets 0 (no valueChanged), so only the handler's own restart disarms the run
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    run.add(8);
    run.restart(false);   // the handler's restart while stopped
    playback_info_label::Facts f = ownerFacts();
    f.dropFrame = true;
    f.dropCountKnown = run.armed;
    f.droppedFrames = run.dropped;
    ASSERT_TRUE(playback_info_label::dropFrameField(f, true) == QStringLiteral("DF on"));
}

// r3 (adversary pass 6 A1 on 1fc35084, introduced major): DF on, 8 dropped, Stop at Cut In 1 (slider 0), then a press at the left end of
// the fullscreen bar: the seek sets the slider's current value 0, no valueChanged, and the stopped overlay kept "DF on (8 dropped)". The
// same holds for a wheel step or groove click at the slider's end, a receipt's saved position and the smoke runner's seek. Every seek
// outside the on_* slots restarts the run itself, after its setValue.
TEST(PlaybackInfoLabel, DfCountR3I1ASameValueSeekOutsideTheActionSlotsRestartsTheRun)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString restartCall = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");

    // the adversary's row: the fullscreen bar's Seek, before its break
    const QString bar = functionBody(source, QStringLiteral("bool MainWindow::fullscreenBarInput("));
    const int barSeekAt = bar.indexOf(QStringLiteral("slider->setValue( slider->minimum() + fullscreen_bar::seekFrameAt("));
    ASSERT_TRUE(barSeekAt >= 0);
    const int barBreakAt = bar.indexOf(QStringLiteral("break;"), barSeekAt);
    const int barRestartAt = bar.indexOf(restartCall, barSeekAt);
    ASSERT_TRUE(barRestartAt > barSeekAt);
    ASSERT_TRUE(barRestartAt < barBreakAt);

    // the native slider: QAbstractSlider emits actionTriggered for a wheel, key, groove or drag step even when the value stays
    const int actionAt = source.indexOf(QStringLiteral("connect( ui->horizontalSliderPosition, &QAbstractSlider::actionTriggered,"));
    ASSERT_TRUE(actionAt >= 0);
    ASSERT_TRUE(source.mid(actionAt, source.indexOf(QStringLiteral("} );"), actionAt) - actionAt).contains(restartCall));

    // the receipt's saved position
    const int receiptAt = source.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue( receipt->lastPlaybackPosition() );"));
    ASSERT_TRUE(receiptAt >= 0);
    const int receiptRestartAt = source.indexOf(restartCall, receiptAt);
    ASSERT_TRUE(receiptRestartAt > receiptAt);
    ASSERT_TRUE(receiptRestartAt < source.indexOf(QStringLiteral("ui->comboBoxDebayer->setCurrentIndex( receipt->debayer() );"), receiptAt));

    // the smoke runner's seek, before its event pump
    const int smokeAt = source.indexOf(QStringLiteral("auto seekAndSettleLoadedClip = [&]("));
    ASSERT_TRUE(smokeAt >= 0);
    const int smokeSeekAt = source.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue( frameIndex );"), smokeAt);
    const int smokeRestartAt = source.indexOf(restartCall, smokeAt);
    ASSERT_TRUE(smokeSeekAt > smokeAt);
    ASSERT_TRUE(smokeRestartAt > smokeSeekAt);
    ASSERT_TRUE(smokeRestartAt < source.indexOf(QStringLiteral("qApp->processEvents"), smokeSeekAt));

    // the class: every function that moves the slider restarts (or, for Stop, restores) the run. Exempt: the engine's own moves (the
    // pinned stop and the normalizer are engine corrections) and the headless profiler, which never plays with a label on screen.
    const QStringList exempt = { QStringLiteral("playbackHandling"), QStringLiteral("notePlaybackSmokePresentedFrame"),
                                 QStringLiteral("normalizePlaybackRequestedFrame"), QStringLiteral("runHeadlessPlaybackProfile") };
    const QRegularExpression declaration(QStringLiteral("\\n[A-Za-z][^\\n]*MainWindow::([A-Za-z_0-9]+)\\("));
    const QRegularExpression seek(QStringLiteral("ui->horizontalSliderPosition->setValue\\("));
    QRegularExpressionMatchIterator it = seek.globalMatch(source);
    int sites = 0;
    while ( it.hasNext() )
    {
        const int at = static_cast<int>(it.next().capturedStart());
        QRegularExpressionMatch fn;
        const int fnAt = static_cast<int>(source.lastIndexOf(declaration, at, &fn));
        ASSERT_TRUE(fnAt >= 0);
        ++sites;
        if ( exempt.contains(fn.captured(1)) ) continue;
        const int fnEnd = source.indexOf(QStringLiteral("\n}\n"), at);
        ASSERT_TRUE(source.mid(at, fnEnd - at).contains(QStringLiteral("restartDropFrameRunCount("))
                    || source.mid(at, fnEnd - at).contains(QStringLiteral("m_dropFrameRun = runBeforeStopSeek;"))
                    || fn.captured(1) == QStringLiteral("openMlv"));   // openMlv restarts between its two seeks, so its Cut In seek is disarmed
    }
    ASSERT_EQ(22, sites);   // a new seek site must be reviewed here
    // one local alias moves the slider (the bar above); a second one must be reviewed here too
    ASSERT_EQ(2, static_cast<int>(source.count(QStringLiteral("= ui->horizontalSliderPosition;"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QStringLiteral("const QSlider *slider = ui->horizontalSliderPosition;"))));
    ASSERT_EQ(1, static_cast<int>(source.count(QRegularExpression(QStringLiteral("\\bslider->setValue\\(")))));
}

// r3 iteration 2 (adversary pass 7 A1 on 0e9b8a6c, introduced major): 8 dropped, Stop (slider 0), then the handle is dragged 1000 px left
// and released. Qt clamps the position to 0 and returns early: no actionTriggered, no valueChanged, and the overlay kept "DF on (8
// dropped)". JumpSlider announces every held drag that leaves the position alone, and every click jump (one onto the current value may
// send nothing either), through the signal the run restart listens to. A plain press on the handle is not a seek and announces nothing.
TEST(PlaybackInfoLabel, DfCountR3I2AHeldDragThatLeavesThePositionAloneIsAnnounced)
{
    const QString header = readRepoFile(QStringLiteral("platform/qt/JumpSlider.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void mouseMoveEvent( QMouseEvent * event );")));
    const QString slider = readRepoFile(QStringLiteral("platform/qt/JumpSlider.cpp"));
    const QString announce = QStringLiteral("emit actionTriggered( QAbstractSlider::SliderMove );");
    ASSERT_EQ(2, static_cast<int>(slider.count(announce)));

    // the drag: only while the handle is held, and only when QSlider left the position alone (a moved one announces itself)
    const int moveAt = slider.indexOf(QStringLiteral("void JumpSlider::mouseMoveEvent(QMouseEvent *event)"));
    ASSERT_TRUE(moveAt >= 0);
    const int beforeAt = slider.indexOf(QStringLiteral("const int positionBefore = sliderPosition();"), moveAt);
    const int baseAt = slider.indexOf(QStringLiteral("QSlider::mouseMoveEvent(event);"), moveAt);
    const int guardAt = slider.indexOf(QStringLiteral("if( isSliderDown() && sliderPosition() == positionBefore )"), moveAt);
    ASSERT_TRUE(beforeAt > moveAt);
    ASSERT_TRUE(baseAt > beforeAt);
    ASSERT_TRUE(guardAt > baseAt);
    ASSERT_TRUE(slider.indexOf(announce, guardAt) > guardAt);

    // the click jump: after both setValue branches, inside the jump block (before event->accept)
    const int jumpAt = slider.indexOf(QStringLiteral("setValue( newVal );"));
    ASSERT_TRUE(jumpAt >= 0);
    const int jumpAnnounceAt = slider.indexOf(announce, jumpAt);
    ASSERT_TRUE(jumpAnnounceAt > jumpAt);
    ASSERT_TRUE(jumpAnnounceAt < slider.indexOf(QStringLiteral("event->accept();"), jumpAt));

    // the one listener: JumpSlider is the position slider's class and nothing else uses it
    const QString form = readRepoFile(QStringLiteral("platform/qt/MainWindow.ui"));
    ASSERT_EQ(1, static_cast<int>(form.count(QStringLiteral("<widget class=\"JumpSlider\""))));
    ASSERT_TRUE(form.contains(QStringLiteral("<widget class=\"JumpSlider\" name=\"horizontalSliderPosition\">")));
    ASSERT_TRUE(readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"))
                    .contains(QStringLiteral("connect( ui->horizontalSliderPosition, &QAbstractSlider::actionTriggered,")));
}

// r4 (hub ruling 2026-12-03, what counts as a seek): an input that changes the position, a Stop/Play/Cut/Go-to action, or a press or
// drag of the slider handle. A plain press on the handle sends no actionTriggered and no valueChanged, only sliderPressed. A wheel
// movement smaller than one step is not a seek, so the slider has no wheel handler.
TEST(PlaybackInfoLabel, DfCountR4APressOfTheSliderHandleRestartsTheRunAndASubStepWheelHasNoHook)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString restartCall = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");
    const int pressAt = source.indexOf(QStringLiteral("connect( ui->horizontalSliderPosition, &QAbstractSlider::sliderPressed,"));
    ASSERT_TRUE(pressAt >= 0);
    ASSERT_TRUE(source.mid(pressAt, source.indexOf(QStringLiteral("} );"), pressAt) - pressAt).contains(restartCall));

    // JumpSlider hands every press to QSlider, which sends sliderPressed when the handle is under the cursor
    const QString press = functionBody(readRepoFile(QStringLiteral("platform/qt/JumpSlider.cpp")),
                                       QStringLiteral("void JumpSlider::mousePressEvent(QMouseEvent *event)"));
    ASSERT_EQ(1, static_cast<int>(press.count(QStringLiteral("QSlider::mousePressEvent(event);"))));
    ASSERT_FALSE(press.contains(QStringLiteral("return")));

    ASSERT_FALSE(readRepoFile(QStringLiteral("platform/qt/JumpSlider.h")).contains(QStringLiteral("wheelEvent")));
}

// r4 (adversary a015eea3 A2): a Cut action is a seek under the hub ruling even when the position stays. The four Cut buttons restart
// the run when they change or delete a cut. The two spin boxes restart it only for the user's own edit (the box has focus), because a
// clip load sets them too.
TEST(PlaybackInfoLabel, DfCountR4A2ACutActionRestartsTheRun)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString restartCall = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");
    const QStringList buttons = { QStringLiteral("void MainWindow::on_toolButtonCutIn_clicked(void)"),
                                  QStringLiteral("void MainWindow::on_toolButtonCutOut_clicked(void)"),
                                  QStringLiteral("void MainWindow::on_toolButtonCutInDelete_clicked(void)"),
                                  QStringLiteral("void MainWindow::on_toolButtonCutOutDelete_clicked()") };
    for ( const QString &button : buttons )
    {
        const QString body = functionBody(source, button);
        ASSERT_EQ(1, static_cast<int>(body.count(restartCall)));
        ASSERT_TRUE(body.indexOf(restartCall) > body.indexOf(QStringLiteral("->setValue( ")));
    }
    // r9 (sol DC-07): the user's own edit is focus AND a moved value; focus alone is not (DfCountR9DC07* below)
    ASSERT_TRUE(functionBody(source, QStringLiteral("void MainWindow::on_spinBoxCutIn_valueChanged(int arg1)"))
                    .contains(QStringLiteral("if( playback_info_label::cutBoxChangeRestartsDropRun( m_fileLoaded, ui->spinBoxCutIn->hasFocus(), cutInMoved ) ) ") + restartCall));
    ASSERT_TRUE(functionBody(source, QStringLiteral("void MainWindow::on_spinBoxCutOut_valueChanged(int arg1)"))
                    .contains(QStringLiteral("if( playback_info_label::cutBoxChangeRestartsDropRun( m_fileLoaded, ui->spinBoxCutOut->hasFocus(), cutOutMoved ) ) ") + restartCall));
}

// r4 (adversary 4ecca9af A1): text the user types or pastes over a Cut box with the same number ("01" over 1) sends no valueChanged.
// The box's own line edit sends textEdited for every user edit, and never for a programmatic set.
TEST(PlaybackInfoLabel, DfCountR4P10A1ATypedCutWithTheSameNumberRestartsTheRun)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int loopAt = source.indexOf(QStringLiteral("for( QSpinBox *cutBox : { ui->spinBoxCutIn, ui->spinBoxCutOut } )"));
    ASSERT_TRUE(loopAt >= 0);
    const QString loop = source.mid(loopAt, source.indexOf(QStringLiteral("} );"), loopAt) - loopAt);
    ASSERT_TRUE(loop.contains(QStringLiteral("cutBox->findChild<QLineEdit *>()")));
    ASSERT_TRUE(loop.contains(QStringLiteral("&QLineEdit::textEdited,")));
    ASSERT_TRUE(loop.contains(QStringLiteral("if( m_fileLoaded ) restartDropFrameRunCount( ui->actionPlay->isChecked() );")));
}

// r6 (adversary b99b193b A1, r5 hub ruling): a clip opened while Play stays on (a session-list pick, a drop, a Fast Open load) is a
// new run that keeps counting. Both open paths restart the run armed only while Play is on; r4 disarmed it unconditionally, so the
// overlay of a clip that kept playing read "DF on" with no count until the next Play toggle or seek.
TEST(PlaybackInfoLabel, DfCountR6A1AClipOpenedWhilePlayingKeepsCounting)
{
    // behaviour: a playing run with drops, then a clip open while Play stays on
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    run.add(4);
    const bool playOn = true;
    const bool hadShown = run.armed;
    const qint64 hadDropped = run.dropped;
    run.restart(playOn);   // the open path's restart, armed by the Play action
    ASSERT_TRUE(run.armed);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    ASSERT_TRUE(playback_info_label::dropRunRestartChangesShownText(hadShown, hadDropped, playOn));   // "4 dropped" -> "0 dropped"
    run.add(2);   // drops of the new clip count
    ASSERT_EQ(static_cast<qint64>(2), run.dropped);
    playback_info_label::Facts f = ownerFacts();
    f.dropCountKnown = run.armed;
    f.droppedFrames = run.dropped;
    ASSERT_QSTR_EQ(QStringLiteral("DF on (2 dropped)"), playback_info_label::dropFrameField(f, true));
    // control: the same open with Play off leaves no count (a stopped clip has no run)
    run.restart(false);
    run.add(3);
    ASSERT_FALSE(run.armed);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);

    // wiring: each open path restarts the run once, armed by the Play action, never disarmed outright
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString playingRestart = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");
    for ( const QString &signature : { QStringLiteral("int MainWindow::openMlv( QString fileName )"),
                                       QStringLiteral("int MainWindow::openMlvForPreview(QString fileName)") } )
    {
        const QString body = functionBody(source, signature);
        ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("restartDropFrameRunCount("))));
        ASSERT_EQ(1, static_cast<int>(body.count(playingRestart)));
    }
    // the session's clear has no clip and keeps the disarming restart
    ASSERT_TRUE(functionBody(source, QStringLiteral("void MainWindow::deleteSession()"))
                    .contains(QStringLiteral("restartDropFrameRunCount( false );")));
}

// r9 (sol DC-07): the behaviour. One handler run = the box's (clamped) value observed on EVERY run, signal or direct, then the gate.
namespace {
void cutHandlerRun(playback_info_label::DropFrameRunCount &run, playback_info_label::CutValueSeen &seen, int boxValue, bool focused,
                   bool playOn)
{
    const bool moved = seen.moved(boxValue);
    if ( playback_info_label::cutBoxChangeRestartsDropRun(true, focused, moved) ) run.restart(playOn);
}
}

TEST(PlaybackInfoLabel, DfCountR9DC07ResetReceiptWithUnchangedCutsKeepsTheCount)
{
    // cuts 1..3000, Play and DF on, 8 dropped; the seen values are the boxes' (start-up sync or the last handler run)
    playback_info_label::CutValueSeen cutIn;
    playback_info_label::CutValueSeen cutOut;
    cutIn.value = 1;
    cutOut.value = 3000;
    playback_info_label::DropFrameRunCount run;
    run.restart(true);
    run.add(8);

    // Reset Receipt, Cut In focused, no edit: setValue(1)/setValue(3000) send no signal; setSliders calls each handler directly,
    // twice (the default receipt has Look Assist on, so setSliders runs again). The count stays 8.
    for ( int pass = 0; pass < 2; ++pass )
    {
        cutHandlerRun(run, cutIn, 1, true, true);
        cutHandlerRun(run, cutOut, 3000, false, true);
    }
    ASSERT_TRUE(run.armed);
    ASSERT_EQ(static_cast<qint64>(8), run.dropped);
    // the same with Cut Out focused
    for ( int pass = 0; pass < 2; ++pass )
    {
        cutHandlerRun(run, cutIn, 1, false, true);
        cutHandlerRun(run, cutOut, 3000, true, true);
    }
    ASSERT_EQ(static_cast<qint64>(8), run.dropped);
    playback_info_label::Facts f = ownerFacts();
    f.dropCountKnown = run.armed;
    f.droppedFrames = run.dropped;
    ASSERT_QSTR_EQ(QStringLiteral("DF on (8 dropped)"), playback_info_label::dropFrameField(f, true));

    // twin: the cut really changes (Cut In focused, arrow up 1 -> 2: the signal runs the handler) -> the run restarts
    cutHandlerRun(run, cutIn, 2, true, true);
    ASSERT_TRUE(run.armed);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.add(3);
    // a reapply of that same cut afterwards (direct call, value 2 again) keeps the new run's count
    cutHandlerRun(run, cutIn, 2, true, true);
    ASSERT_EQ(static_cast<qint64>(3), run.dropped);
    // twin through a receipt reapply that really moves Cut Out (3000 -> 2999, focused): the setValue signal restarts once,
    // and setSliders' direct call with the same value right after does not restart again
    run.add(5);
    cutHandlerRun(run, cutOut, 2999, true, true);
    ASSERT_EQ(static_cast<qint64>(0), run.dropped);
    run.add(1);
    cutHandlerRun(run, cutOut, 2999, true, true);
    ASSERT_EQ(static_cast<qint64>(1), run.dropped);
    // a moved cut without focus (a clip load, an engine repair with focus elsewhere) is not the user's Cut edit
    cutHandlerRun(run, cutIn, 7, false, true);
    ASSERT_EQ(static_cast<qint64>(1), run.dropped);
    // and the seen value followed it, so a later focused direct reapply of 7 is not a move either
    cutHandlerRun(run, cutIn, 7, true, true);
    ASSERT_EQ(static_cast<qint64>(1), run.dropped);

    // the gate itself: every input combination
    for ( int bits = 0; bits < 8; ++bits )
    {
        const bool loaded = bits & 1, focused = bits & 2, moved = bits & 4;
        ASSERT_EQ(loaded && focused && moved, playback_info_label::cutBoxChangeRestartsDropRun(loaded, focused, moved));
    }
}

// r9 (sol CHANGES_REQUESTED on ad200690, DC-07): Reset Receipt reapplies the cuts through setSliders, which calls both Cut handlers
// directly even when the boxes keep the same values. Cuts 1..3000, Play and DF on, 8 dropped, Remember Playback Position off, Use
// Default Receipt off, Cut In focused with no edit, Ctrl+Alt+R: the focus-only check restarted the run and the 8 were lost. Each
// handler now restarts only when its box's value moved since the last value it saw, so focus alone is not a Cut edit.
TEST(PlaybackInfoLabel, DfCountR9DC07ResetReceiptWithUnchangedCutsKeepsTheCountWiring)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString restartCall = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");
    struct Box { const char *signature; const char *seen; const char *box; const char *moved; };
    const Box boxes[] = {
        { "void MainWindow::on_spinBoxCutIn_valueChanged(int arg1)", "m_cutInSeen", "ui->spinBoxCutIn", "cutInMoved" },
        { "void MainWindow::on_spinBoxCutOut_valueChanged(int arg1)", "m_cutOutSeen", "ui->spinBoxCutOut", "cutOutMoved" },
    };
    for ( const Box &b : boxes )
    {
        const QString body = functionBody(source, QString::fromLatin1(b.signature));
        const QString box = QString::fromLatin1(b.box);
        const QString moved = QString::fromLatin1(b.moved);
        // the seen value is updated on every call (signal or direct), from the box itself (post-clamp), before the gate reads it
        const QString observe = QStringLiteral("const bool %1 = %2.moved( %3->value() );").arg(moved, QString::fromLatin1(b.seen), box);
        ASSERT_EQ(1, static_cast<int>(body.count(observe)));
        const QString gate = QStringLiteral("if( playback_info_label::cutBoxChangeRestartsDropRun( m_fileLoaded, %1->hasFocus(), %2 ) ) ")
                                 .arg(box, moved) + restartCall;
        ASSERT_EQ(1, static_cast<int>(body.count(gate)));
        ASSERT_TRUE(body.indexOf(observe) < body.indexOf(gate));
        // the focus-only restart is gone
        ASSERT_FALSE(body.contains(QStringLiteral("if( m_fileLoaded && %1->hasFocus() ) ").arg(box) + restartCall));
        ASSERT_EQ(1, static_cast<int>(body.count(QStringLiteral("restartDropFrameRunCount("))));
    }
    // the seen values start from the boxes, so the first direct reapply after start-up is not a move
    const int loopAt = source.indexOf(QStringLiteral("for( QSpinBox *cutBox : { ui->spinBoxCutIn, ui->spinBoxCutOut } )"));
    ASSERT_TRUE(loopAt >= 0);
    const QString before = source.mid(loopAt - 400, 400);
    ASSERT_TRUE(before.contains(QStringLiteral("m_cutInSeen.value = ui->spinBoxCutIn->value();")));
    ASSERT_TRUE(before.contains(QStringLiteral("m_cutOutSeen.value = ui->spinBoxCutOut->value();")));
    // setSliders still reapplies the cuts through both handlers (the timecode label refresh); the gate above makes that harmless
    const int reapplyAt = source.indexOf(QStringLiteral("ui->spinBoxCutIn->setValue( receipt->cutIn() );"));
    ASSERT_TRUE(reapplyAt >= 0);
    ASSERT_TRUE(source.mid(reapplyAt, 300).contains(QStringLiteral("on_spinBoxCutIn_valueChanged( receipt->cutIn() );")));
}

// r9 (adversary 320bc93e A1, introduced major, the DC-07 class): cuts 1..3000, DF on, 8 dropped, Remember Playback Position ON,
// Stop at slider 0, Ctrl+Alt+R: the receipt asks for frame 0, setValue does not move the slider, and setSliders restarted the run
// anyway (r3), so the count was lost. Only a moved position restarts there now (a move also restarts through valueChanged).
TEST(PlaybackInfoLabel, DfCountR9A1ReceiptPositionThatStaysKeepsTheCount)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString restartCall = QStringLiteral("restartDropFrameRunCount( ui->actionPlay->isChecked() );");
    const int beforeAt = source.indexOf(QStringLiteral("const int receiptPositionBefore = ui->horizontalSliderPosition->value();"));
    const int setAt = source.indexOf(QStringLiteral("ui->horizontalSliderPosition->setValue( receipt->lastPlaybackPosition() );"));
    const int endAt = source.indexOf(QStringLiteral("ui->comboBoxDebayer->setCurrentIndex( receipt->debayer() );"), setAt);
    ASSERT_TRUE(beforeAt >= 0);
    ASSERT_TRUE(beforeAt < setAt);
    const QString after = source.mid(setAt, endAt - setAt);
    ASSERT_EQ(1, static_cast<int>(after.count(QStringLiteral("restartDropFrameRunCount("))));
    ASSERT_TRUE(after.contains(QStringLiteral("if( ui->horizontalSliderPosition->value() != receiptPositionBefore ) ") + restartCall));
    // a moved position reaches the slider's valueChanged, which restarts the run for every non-engine move
    ASSERT_TRUE(functionBody(source, QStringLiteral("void MainWindow::on_horizontalSliderPosition_valueChanged(int position)"))
                    .contains(restartCall));
}

// r10 (adversary 1841f201 A1, introduced major): the model of timerFrameEvent's tail for one playing Drop Frame tick. The engine
// tick (advanceDropFrameTick) adds its skipped frames to the run; a tick that lands on the last drawn frame is suppressed as a
// duplicate draw (suppressDuplicatePlaybackDraw), otherwise the frame is drawn and its presentation keys the run (drawFrameReady's
// refreshPlaybackInfoOnInputChange). `republishOnSuppressed` is the r10 branch; false is the pre-r10 code.
namespace {
struct DfTailModel
{
    playback_info_label::DropFrameRunCount run;
    quint64 generation = 1;
    bool keyArmed = false;          // m_playbackInfoInputs.dropCountArmed
    qint64 keyDropped = 0;          // m_playbackInfoInputs.droppedFrames
    quint64 keyGeneration = 0;      // m_playbackInfoInputs.dropRunGeneration
    int relabelKeyChanges = 0;      // each one marks the playing label dirty (the one 250 ms gate relabels)
    double position = 0.0;          // m_newPosDropMode
    int lastDrawn = -1;
    bool republishOnSuppressed = true;
    void keyRun()
    {
        if ( keyArmed == run.armed && keyDropped == run.dropped && keyGeneration == generation ) return;   // refresh's equality return
        keyArmed = run.armed;
        keyDropped = run.dropped;
        keyGeneration = generation;
        ++relabelKeyChanges;
    }
    void tick(double frameDelta, int cutIn, int cutOut)
    {
        const playback_frame_range::DropFrameTickResult t =
            playback_frame_range::advanceDropFrameTick(position, frameDelta, cutIn, cutOut, true, false);
        position = t.position;
        run.add(playback_frame_range::dropFrameTickSkippedFrames(t));
        const int frame = playback_frame_range::dropFrameCorrectionFrame(position);
        if ( resize_playback_policy::suppressDuplicatePlaybackDraw(true, frame, lastDrawn, false) )
        {
            if ( republishOnSuppressed
              && playback_info_label::suppressedDrawRepublishesDropCount(run.armed, run.dropped, generation,
                                                                         keyArmed, keyDropped, keyGeneration) )
                keyRun();
            return;
        }
        lastDrawn = frame;
        keyRun();   // the presented frame keys the run
    }
};
}

TEST(PlaybackInfoLabel, DfCountR10A1SuppressedDuplicateDrawRepublishesTheCount)
{
    // the adversary's input: 24 fps, Cut In 1, Cut Out 2, Loop and DF on, conform off, MLVAPP_PLAYBACK_TIMER_POLL_MS=125, due-wake
    // off, frame 0 already presented, then credited 125 ms ticks (24 * 125 / 1000 = 3 frames each)
    const double delta = playback_fps_meter::dropFrameRequestFrames(24.0, 125);
    ASSERT_TRUE(delta == 3.0);
    // the engine fact the finding rests on: from frame 0 each tick laps back onto frame 0 and skips two
    {
        const playback_frame_range::DropFrameTickResult t = playback_frame_range::advanceDropFrameTick(0.0, delta, 1, 2, true, false);
        ASSERT_EQ(0, playback_frame_range::dropFrameCorrectionFrame(t.position));
        ASSERT_EQ(static_cast<int64_t>(2), playback_frame_range::dropFrameTickSkippedFrames(t));
    }
    for ( int fixed = 0; fixed < 2; ++fixed )
    {
        DfTailModel m;
        m.republishOnSuppressed = fixed != 0;
        m.run.restart(true);
        m.tick(0.0, 1, 2);   // frame 0 presented: the run keyed at 0
        ASSERT_EQ(0, m.lastDrawn);
        ASSERT_EQ(static_cast<qint64>(0), m.keyDropped);
        for ( int i = 0; i < 4; ++i ) m.tick(delta, 1, 2);
        ASSERT_EQ(static_cast<qint64>(8), m.run.dropped);   // the run grew
        playback_info_label::Facts f = ownerFacts();
        f.dropCountKnown = m.keyArmed;
        f.droppedFrames = m.keyDropped;
        if ( fixed )
        {
            // GREEN: the published key follows the run, one key change per tick that added drops (dirty; the gate relabels <= 4 Hz)
            ASSERT_EQ(static_cast<qint64>(8), m.keyDropped);
            ASSERT_EQ(5, m.relabelKeyChanges);
            ASSERT_QSTR_EQ(QStringLiteral("DF on (8 dropped)"), playback_info_label::dropFrameField(f, true));
        }
        else
        {
            // the pre-r10 code: every tick was suppressed, so the shown count froze at 0 while the run reached 8
            ASSERT_EQ(static_cast<qint64>(0), m.keyDropped);
            ASSERT_EQ(1, m.relabelKeyChanges);
            ASSERT_QSTR_EQ(QStringLiteral("DF on (0 dropped)"), playback_info_label::dropFrameField(f, true));
        }
    }
}

TEST(PlaybackInfoLabel, DfCountR10A1SuppressedDuplicateWithNoSkipKeepsTheCount)
{
    // twin: a suppressed duplicate that skipped nothing (polls owing less than a frame: cut 1..3000, 0.2 -> 0.25 -> 0.3 -> 0.35, all
    // on the frame 0 already drawn) never moves the key and adds no relabel
    DfTailModel m;
    m.run.restart(true);
    m.run.add(8);   // a count already published
    m.position = 0.2;
    m.tick(0.0, 1, 3000);
    ASSERT_EQ(static_cast<qint64>(8), m.keyDropped);
    const int changesAfterPresent = m.relabelKeyChanges;
    for ( int i = 0; i < 3; ++i ) m.tick(0.05, 1, 3000);   // 0.2 -> 0.35, all frame 0, suppressed, no skip
    ASSERT_EQ(0, m.lastDrawn);
    ASSERT_EQ(static_cast<qint64>(8), m.run.dropped);
    ASSERT_EQ(static_cast<qint64>(8), m.keyDropped);
    ASSERT_EQ(changesAfterPresent, m.relabelKeyChanges);
    // the helper itself: equal keys never republish; any one field that differs does
    using playback_info_label::suppressedDrawRepublishesDropCount;
    ASSERT_FALSE(suppressedDrawRepublishesDropCount(true, 8, 3, true, 8, 3));
    ASSERT_FALSE(suppressedDrawRepublishesDropCount(false, 0, 0, false, 0, 0));
    ASSERT_TRUE(suppressedDrawRepublishesDropCount(true, 10, 3, true, 8, 3));   // the run grew (the finding)
    ASSERT_TRUE(suppressedDrawRepublishesDropCount(true, 8, 4, true, 8, 3));    // a restarted run regrew to the keyed count
    ASSERT_TRUE(suppressedDrawRepublishesDropCount(false, 8, 3, true, 8, 3));   // disarmed
    ASSERT_TRUE(suppressedDrawRepublishesDropCount(true, std::numeric_limits<qint64>::max(), 3, true, 8, 3));
}

// r10 wiring: timerFrameEvent's duplicate-draw suppression branch republishes the run's key through refreshPlaybackInfoOnInputChange,
// which while playing only marks the label dirty (the one 250 ms gate, flushed at the top of every tick, relabels).
TEST(PlaybackInfoLabel, DfCountR10A1SuppressedDuplicateDrawRepublishesTheCountWiring)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = functionBody(source, QStringLiteral("void MainWindow::timerFrameEvent( bool predictivePlaybackAdvance )"));
    const int suppressAt = body.indexOf(QStringLiteral("else if( resize_playback_policy::suppressDuplicatePlaybackDraw( m_frameChanged, "));
    const int drawAt = body.indexOf(QStringLiteral("if( m_frameChanged && !m_dontDraw && !m_inOpeningProcess )"), suppressAt);
    ASSERT_TRUE(suppressAt >= 0);
    ASSERT_TRUE(drawAt > suppressAt);
    const QString branch = body.mid(suppressAt, drawAt - suppressAt);
    const int clearAt = branch.indexOf(QStringLiteral("m_frameChanged = false;"));
    const int gateAt = branch.indexOf(QStringLiteral(
        "if( playback_info_label::suppressedDrawRepublishesDropCount( m_dropFrameRun.armed, m_dropFrameRun.dropped, m_dropFrameRunGeneration,"));
    const int keyAt = branch.indexOf(QStringLiteral(
        "m_playbackInfoInputs.dropCountArmed, m_playbackInfoInputs.droppedFrames, m_playbackInfoInputs.dropRunGeneration ) )"));
    const int refreshAt = branch.indexOf(QStringLiteral("refreshPlaybackInfoOnInputChange( infoStatus, m_playbackInfoInputs.scopeCaveat );"));
    ASSERT_TRUE(clearAt >= 0);
    ASSERT_TRUE(gateAt > clearAt);
    ASSERT_TRUE(keyAt > gateAt);
    ASSERT_TRUE(refreshAt > keyAt);
    ASSERT_TRUE(branch.contains(QStringLiteral("presentedGpuPlaybackPipelineStatus( infoStatus, infoScopeCaveat );")));
    // the gate the republish relies on: flushed every tick before the draw decision, and a playing refresh only marks dirty
    const int flushAt = body.indexOf(QStringLiteral("flushPlaybackInfoIfDue();"));
    ASSERT_TRUE(flushAt >= 0);
    ASSERT_TRUE(flushAt < suppressAt);
    const QString refresh = functionBody(source,
        QStringLiteral("void MainWindow::refreshPlaybackInfoOnInputChange( GpuPlaybackPipelineStatus status, bool scopePerformanceCaveat )"));
    ASSERT_TRUE(refresh.contains(QStringLiteral("if( ui->actionPlay->isChecked() ) { m_playbackInfoInputsDirty = true; return; }")));
    ASSERT_TRUE(refresh.contains(QStringLiteral("inputs.droppedFrames = m_dropFrameRun.dropped;")));
}

// PLAYBACK-INFO-DF-DROPPED-COUNT-WINDOWED-1: windowed status-bar twin updates DF on (N dropped) at <=4 Hz via
// flushPlaybackInfoIfDue while updatePlaybackInfoLabel keys playback_info_label.update on includeDroppedCount=false.
TEST(PlaybackInfoLabel, DfCountWindowedTwinUpdatesWithZeroLogSpam)
{
    const playback_info_label::Toggles toggles;
    playback_info_label::Facts base = ownerFacts();
    base.playing = true;
    base.dropFrame = true;
    base.dropCountKnown = true;
    base.droppedFrames = 0;

    const QString twinZero = playback_info_label::compose(base, toggles, false);
    const QString logKeyZero = playback_info_label::compose(base, toggles, false, false);
    ASSERT_TRUE(twinZero.contains(QStringLiteral("DF on (0 dropped)")));
    ASSERT_FALSE(twinZero.contains(QStringLiteral("fps")));
    ASSERT_FALSE(logKeyZero.contains(QStringLiteral("dropped")));

    playback_info_label::Facts movedCount = base;
    movedCount.droppedFrames = 42;
    const QString twinMoved = playback_info_label::compose(movedCount, toggles, false);
    const QString logKeyMoved = playback_info_label::compose(movedCount, toggles, false, false);
    ASSERT_TRUE(twinMoved.contains(QStringLiteral("DF on (42 dropped)")));
    ASSERT_TRUE(twinZero != twinMoved);
    ASSERT_QSTR_EQ(logKeyZero, logKeyMoved);

    // Structural non-fps changes must still change logKey so playback_info_label.update keeps logging.
    {
        playback_info_label::Facts changed = movedCount;
        changed.debayer = QStringLiteral("LMMSE");
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }
    {
        playback_info_label::Facts changed = movedCount;
        changed.requestedScale = 2;
        changed.presentedScale = 2;
        changed.presentedFrameScale = 2;
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }
    {
        playback_info_label::Facts changed = movedCount;
        changed.dualIsoOn = false;
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }
    {
        playback_info_label::Facts changed = movedCount;
        changed.dropFrame = false;
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }
    {
        playback_info_label::Facts changed = movedCount;
        changed.gpuDisplay = !movedCount.gpuDisplay;
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }
    {
        playback_info_label::Facts changed = movedCount;
        changed.processingBadge = QStringLiteral("CPU");
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }
    {
        playback_info_label::Facts changed = movedCount;
        changed.width = 1280;
        ASSERT_TRUE(playback_info_label::compose(changed, toggles, false, false) != logKeyMoved);
    }

    // Source wiring checks for MainWindow.h and MainWindow.cpp.
    const QString header = readRepoFile(QStringLiteral("platform/qt/MainWindow.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("QString m_playbackInfoLogKey;")));

    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(source, QStringLiteral("void MainWindow::updatePlaybackInfoLabel("));
    ASSERT_FALSE(update.isEmpty());
    // Codex K6 #1: hidden-twin early return must keep clearing m_playbackInfoStatusText & m_playbackInfoLogKey on clip close.
    ASSERT_TRUE(update.contains(QStringLiteral(
        "if( !m_lookLabelFullscreenShown && !twinVisible\n"
        "     && m_playbackInfoText.isEmpty() && m_lookLabelOverlayText.isEmpty()\n"
        "     && m_playbackInfoStatusText.isEmpty() && m_playbackInfoLogKey.isEmpty() ) { m_playbackInfoRateWithdrawn = false; return; }")));
    ASSERT_TRUE(update.contains(QStringLiteral("const QString twin = clipLoaded ? playback_info_label::compose( facts, m_playbackInfoToggles, false ) : QString();")));
    ASSERT_TRUE(update.contains(QStringLiteral("constexpr bool twinLogIncludeFps = false;")));
    ASSERT_TRUE(update.contains(QStringLiteral("constexpr bool twinLogIncludeDroppedCount = false;")));
    ASSERT_TRUE(update.contains(QStringLiteral("playback_info_label::compose( facts, m_playbackInfoToggles, twinLogIncludeFps, twinLogIncludeDroppedCount )")));
    ASSERT_TRUE(update.contains(QStringLiteral(
        "if( overlay == m_playbackInfoText && twin == m_playbackInfoStatusText && gpuWindow == m_lookLabelOverlayGpuWindow )")));
    ASSERT_TRUE(update.contains(QStringLiteral("const bool nonFpsChange = twinLogKey != m_playbackInfoLogKey || gpuWindow != m_lookLabelOverlayGpuWindow;")));
    ASSERT_TRUE(update.contains(QStringLiteral("m_playbackInfoLogKey = twinLogKey;")));
    ASSERT_TRUE(update.contains(QStringLiteral("if( m_pPlaybackInfoStatus && m_pPlaybackInfoStatus->text() != twin ) m_pPlaybackInfoStatus->setText( twin );")));
    const int logGuardAt = update.indexOf(QStringLiteral("if( nonFpsChange )"));
    ASSERT_TRUE(logGuardAt >= 0);
    const int blockOpenAt = update.indexOf(QLatin1Char('{'), logGuardAt);
    ASSERT_TRUE(blockOpenAt > logGuardAt);
    int braceDepth = 0;
    int blockCloseAt = -1;
    for (int i = blockOpenAt; i < update.size(); ++i)
    {
        if (update.at(i) == QLatin1Char('{')) ++braceDepth;
        else if (update.at(i) == QLatin1Char('}') && --braceDepth == 0) { blockCloseAt = i; break; }
    }
    ASSERT_TRUE(blockCloseAt > blockOpenAt);
    const QString logGuardBlock = update.mid(blockOpenAt, blockCloseAt - blockOpenAt + 1);
    ASSERT_TRUE(logGuardBlock.contains(QStringLiteral("logInteractionEvent(")));
    ASSERT_TRUE(logGuardBlock.contains(QStringLiteral("QStringLiteral(\"playback_info_label.update\")")));
    ASSERT_FALSE(update.mid(0, logGuardAt).contains(QStringLiteral("QStringLiteral(\"playback_info_label.update\")")));
    ASSERT_FALSE(update.mid(blockCloseAt + 1).contains(QStringLiteral("QStringLiteral(\"playback_info_label.update\")")));
    ASSERT_FALSE(update.mid(0, logGuardAt).contains(QStringLiteral("logInteractionEvent(")));
    ASSERT_FALSE(update.mid(blockCloseAt + 1).contains(QStringLiteral("logInteractionEvent(")));

    // Windowed status-bar label must not cap width with setMaximumWidth.
    const int statusInitAt = source.indexOf(QStringLiteral("m_pPlaybackInfoStatus = new QLabel( statusBar() );"));
    ASSERT_TRUE(statusInitAt >= 0);
    const QString statusInit = source.mid(statusInitAt, 450);
    ASSERT_TRUE(statusInit.contains(QStringLiteral("statusBar()->addPermanentWidget( m_pPlaybackInfoStatus );")));
    ASSERT_FALSE(statusInit.contains(QStringLiteral("setMaximumWidth")));
}
