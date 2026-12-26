// PLAYBACK-PREP-CONFLATED-MOVE-FR1B-AB-1 r2 (adversary A1/A2 on #726): a value from outside the app is written into a key=value log
// line as ONE field (LogLineField.h). envValueForLog used to map only space and tab, so an inherited CR/LF became a separator once
// CrashForensics folded the record and a launcher could forge prep_conflated_move_active=1 or a second worker_threads=. This pins
// (1) the sanitizer and the fold, (2) the committed hostile-environment fixtures against the code that writes them, and (3) the
// wiring: MainWindow, CrashForensics and GpuDisplayViewport use LogLineField.h, and the prep route is reported on its own line.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "log_line_field_fixture.h"

#include <QFile>
#include <QRegularExpression>
#include <QSize>
#include <QString>
#include <QStringList>

namespace
{

QString readRepoText(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    return QString::fromUtf8(file.readAll());
}

QByteArray readRepoBytes(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

} // namespace

TEST(LogLineField, EveryCharacterThatCouldEndAFieldIsMapped)
{
    using log_line_field::fieldValue;
    for (ushort u : { 0x00, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x1b, 0x1f, 0x20, 0x7f, 0x85, 0x9f, 0xa0, 0x1680, 0x2000, 0x2007, 0x200b,
                      0x200e, 0x2028, 0x2029, 0x202f, 0x205f, 0x2066, 0x3000, 0xfeff, 0x25 /* % */ })
    {
        const QString value = QStringLiteral("0") + QChar(u) + QStringLiteral("worker_threads=8");
        ASSERT_TRUE(fieldValue(value) == QStringLiteral("0_worker_threads=8"));
    }
}

// PLAYBACK-FRAME-HANDOFF-LAND-1 r16 (adversary A3 on 51d54655): MLVAPP_FORCE_THREADS=8" went into the start line as it was. The two
// offline playback readers take an unquoted value up to the first space or '"', so no code point may leave one of them in a value.
TEST(LogLineField, NoCodePointLeavesASpaceOrAQuoteInAField)
{
    using log_line_field::fieldValue;
    ASSERT_TRUE(fieldValue(QStringLiteral("8\"")) == QStringLiteral("8_"));
    ASSERT_TRUE(fieldValue(QStringLiteral("\" scale_request=4 x=\"")) == QStringLiteral("__scale_request=4_x=_"));
    ASSERT_TRUE(fieldValue(QStringLiteral("a=b'c")) == QStringLiteral("a=b'c"));
    // what Python's \s takes, which the readers use
    const QString ends = QString::fromUtf8("\t\n\v\f\r\x1c\x1d\x1e\x1f \"\xc2\x85\xc2\xa0\xe1\x9a\x80\xe2\x80\x80\xe2\x80\x81\xe2\x80\x82\xe2\x80\x83\xe2\x80\x84"
                                           "\xe2\x80\x85\xe2\x80\x86\xe2\x80\x87\xe2\x80\x88\xe2\x80\x89\xe2\x80\x8a\xe2\x80\xa8\xe2\x80\xa9\xe2\x80\xaf\xe2\x81\x9f\xe3\x80\x80");
    ASSERT_EQ(30, int(ends.size()));
    int wrong = 0;
    for (char32_t u = 0; u <= 0x10ffff; ++u)
    {
        // by code unit below U+10000: fromUcs4 takes a U+FEFF for a byte order mark and drops it
        const QString one = u < 0x10000 ? QString(QChar(static_cast<ushort>(u))) : QString::fromUcs4(&u, 1);
        const QString value = fieldValue(QStringLiteral("a") + one + QStringLiteral("b"));
        if (value.size() < 3 || !value.startsWith(QLatin1Char('a')) || !value.endsWith(QLatin1Char('b'))) ++wrong;
        for (const QChar c : value)
            if (ends.contains(c)) ++wrong;
    }
    ASSERT_EQ(0, wrong);
}

TEST(LogLineField, ASupplementaryFormatCharacterOrALoneSurrogateIsMapped)
{
    // r3 (sol A3 and fable on #726): U+E0001 is two UTF-16 surrogate halves, and neither half is Other_Format, so a walk by code unit kept it.
    using log_line_field::fieldValue;
    for (char32_t u : { char32_t(0xe0001), char32_t(0xe0020), char32_t(0xe007f), char32_t(0x1bca0), char32_t(0x1d173) })
    {
        const QString value = QStringLiteral("0") + QString::fromUcs4(&u, 1) + QStringLiteral("worker_threads=8");
        ASSERT_TRUE(fieldValue(value) == QStringLiteral("0_worker_threads=8"));
    }
    for (ushort half : { 0xd800, 0xdbff, 0xdc00, 0xdfff })
    {
        const QString value = QStringLiteral("0") + QChar(half) + QStringLiteral("worker_threads=8");
        ASSERT_TRUE(fieldValue(value) == QStringLiteral("0_worker_threads=8"));
    }
    // a low half before a high half is two unpaired surrogates
    ASSERT_TRUE(fieldValue(QStringLiteral("0") + QChar(0xdc01) + QChar(0xdb40) + QStringLiteral("1")) == QStringLiteral("0__1"));
    // a supplementary character that is not a separator is kept whole
    const char32_t emoji = 0x1f600;
    const QString kept = QStringLiteral("a") + QString::fromUcs4(&emoji, 1) + QStringLiteral("b");
    ASSERT_TRUE(fieldValue(kept) == kept);
}

TEST(LogLineField, OrdinaryValuesAreUnchanged)
{
    using log_line_field::fieldValue;
    for (const char *ok : { "12", "0", "auto", "150", "1.5", "C:/x/y.json", "a=b", "-1", "sharp_smooth" })
        ASSERT_TRUE(fieldValue(QString::fromLatin1(ok)) == QString::fromLatin1(ok));
    ASSERT_TRUE(fieldValue(QString::fromUtf8("caf\xc3\xa9")) == QString::fromUtf8("caf\xc3\xa9"));
    ASSERT_TRUE(fieldValue(QString()) == QString());
}

TEST(LogLineField, AnUnsetOrEmptyVariableIsUnset)
{
    qunsetenv("MLVAPP_LOG_LINE_FIELD_TEST");
    ASSERT_TRUE(log_line_field::envFieldValue("MLVAPP_LOG_LINE_FIELD_TEST") == QStringLiteral("unset"));
    log_line_field_fixture::setEnv("MLVAPP_LOG_LINE_FIELD_TEST", QStringLiteral("150\rprep_conflated_move_active=1"));
    ASSERT_TRUE(log_line_field::envFieldValue("MLVAPP_LOG_LINE_FIELD_TEST") == QStringLiteral("150_prep_conflated_move_active=1"));
    qunsetenv("MLVAPP_LOG_LINE_FIELD_TEST");
}

TEST(LogLineField, TheRecordFoldKeepsOneLine)
{
    ASSERT_TRUE(log_line_field::recordMessage(QStringLiteral("a\rb\nc")) == QStringLiteral("a b | c"));
    ASSERT_TRUE(log_line_field::prepRouteLine(3, false) == QStringLiteral("playback_smoke.prep_route session=3 prep_conflated_move_active=0"));
    ASSERT_TRUE(log_line_field::prepRouteLine(7, true) == QStringLiteral("playback_smoke.prep_route session=7 prep_conflated_move_active=1"));
}

// CPU-S1-FS-SPIKE-TEAM-PARTITION-1: the play-start OpenMP team record (integers only).
TEST(LogLineField, TheOmpTeamsRecordNamesEachTeam)
{
    ASSERT_TRUE(log_line_field::ompTeamsLine(4, 0, 16, 0, 16, 2, 20, 20, 2147483647, 2147483647, false, false)
                == QStringLiteral("playback_smoke.omp_teams session=4 partition=off recon_omp=0 recon_cpu_cores=16 prep_omp=0 "
                                  "prep_pointwise=16 prefetch_decoders=2 logical_cpus=20 thread_limit=2147483647 max_active_levels=2147483647 "
                                  "dynamic=0 override=0"));
    ASSERT_TRUE(log_line_field::ompTeamsLine(9, 12, 12, 6, 6, 2, 20, 20, 2147483647, 1, false, false)
                == QStringLiteral("playback_smoke.omp_teams session=9 partition=12+6 recon_omp=12 recon_cpu_cores=12 prep_omp=6 "
                                  "prep_pointwise=6 prefetch_decoders=2 logical_cpus=20 thread_limit=2147483647 max_active_levels=1 dynamic=0 override=0"));
    ASSERT_TRUE(log_line_field::ompTeamsLine(1, 12, 12, 0, 16, 0, 20, 20, 64, 4, true, true)
                == QStringLiteral("playback_smoke.omp_teams session=1 partition=12+0 recon_omp=12 recon_cpu_cores=12 prep_omp=0 "
                                  "prep_pointwise=16 prefetch_decoders=0 logical_cpus=20 thread_limit=64 max_active_levels=4 dynamic=1 override=1"));
}

// Adversary A1 on 84d66a4b: recon_omp / prep_omp are the EFFECTIVE teams. An inherited OMP_THREAD_LIMIT=1 (or a smaller initial team)
// shrinks them below the request, and the record says so instead of repeating 12+6.
TEST(LogLineField, TheOmpTeamsRecordReportsTheEffectiveTeams)
{
    ASSERT_TRUE(log_line_field::ompTeamsLine(3, 12, 12, 6, 6, 2, 20, 20, 1, 1, false, false)
                == QStringLiteral("playback_smoke.omp_teams session=3 partition=12+6 recon_omp=1 recon_cpu_cores=12 prep_omp=1 "
                                  "prep_pointwise=6 prefetch_decoders=2 logical_cpus=20 thread_limit=1 max_active_levels=1 dynamic=0 override=0"));
    ASSERT_TRUE(log_line_field::ompTeamsLine(3, 12, 12, 6, 6, 2, 20, 8, 2147483647, 1, false, false)
                == QStringLiteral("playback_smoke.omp_teams session=3 partition=12+6 recon_omp=8 recon_cpu_cores=12 prep_omp=6 "
                                  "prep_pointwise=6 prefetch_decoders=2 logical_cpus=20 thread_limit=2147483647 max_active_levels=1 dynamic=0 override=0"));
    // Adversary pass 2 A1 on 95d5498e: OMP_MAX_ACTIVE_LEVELS=0 serializes every team to one thread.
    ASSERT_TRUE(log_line_field::ompTeamsLine(3, 12, 12, 6, 6, 2, 20, 20, 2147483647, 0, false, false)
                == QStringLiteral("playback_smoke.omp_teams session=3 partition=12+6 recon_omp=1 recon_cpu_cores=12 prep_omp=1 "
                                  "prep_pointwise=6 prefetch_decoders=2 logical_cpus=20 thread_limit=2147483647 max_active_levels=0 dynamic=0 override=0"));
    ASSERT_EQ(0, log_line_field::ompEffectiveTeam(0, 20, 64, 1));
    ASSERT_EQ(12, log_line_field::ompEffectiveTeam(12, 20, 2147483647, 1));
    ASSERT_EQ(4, log_line_field::ompEffectiveTeam(12, 20, 4, 1));
    ASSERT_EQ(6, log_line_field::ompEffectiveTeam(12, 6, 64, 1));
    ASSERT_EQ(1, log_line_field::ompEffectiveTeam(12, 20, 64, 0));
    ASSERT_EQ(0, log_line_field::ompEffectiveTeam(0, 20, 64, 0));
}

// PLAYBACK-SUMMARY-SELF-DESCRIBING-1: the record that names what one playback session measured.
namespace
{

log_line_field::RunIdentity sampleIdentity()
{
    log_line_field::RunIdentity identity;
    identity.session = 3;
    identity.host = QStringLiteral("bachelor");
    identity.build = QStringLiteral("764a1ff0c53b+dirty");
    identity.backend = log_line_field::runBackend(2, 1, 1, 300, 0, 300, false);
    identity.nativeFps = 24000.0 / 1001.0;
    identity.lookAssistStart = 0;
    identity.lookAssist = 1;
    identity.lookAssistLanded = 1;
    identity.lookAssistDynamic = 0;
    identity.lookAssistFlavor = QStringLiteral("classic");
    identity.renderSizeLast = QSize(1808, 1134);
    identity.sourceSize = QSize(3616, 2268);
    identity.viewSize = QSize(3840, 2160);
    identity.fullscreen = true;
    return identity;
}

// The keys whose values differ between two records of the same shape.
QStringList changedKeys(const QString & a, const QString & b)
{
    const QStringList left = a.split(QLatin1Char(' '));
    const QStringList right = b.split(QLatin1Char(' '));
    ASSERT_TRUE(left.size() == right.size());
    QStringList changed;
    for (int i = 0; i < left.size(); ++i)
    {
        ASSERT_TRUE(left.at(i).section(QLatin1Char('='), 0, 0) == right.at(i).section(QLatin1Char('='), 0, 0));
        if (left.at(i) != right.at(i)) changed << left.at(i).section(QLatin1Char('='), 0, 0);
    }
    return changed;
}

// Whole words `session`, bounded as the dual-venue reader bounds them ($script:DvNameChar, any case).
int sessionWords(const QString & line)
{
    const QRegularExpression word(QStringLiteral("(?<![A-Za-z0-9_])session(?![A-Za-z0-9_])"), QRegularExpression::CaseInsensitiveOption);
    int count = 0;
    for (auto it = word.globalMatch(line); it.hasNext(); it.next()) ++count;
    return count;
}

} // namespace

TEST(LogLineField, TheRunIdentityRecordIsExact)
{
    const QString line = log_line_field::runIdentityLine(sampleIdentity());
    ASSERT_EQ(std::string("playback_smoke.run_identity session=3 host=bachelor build=764a1ff0c53b+dirty backend=cuda backend_source=request backend_frames=600 "
                          "backend_other_frames=3 native_fps=23.976 look_assist_start=0 look_assist=1 look_assist_landed=1 "
                          "look_assist_dynamic=0 look_assist_flavor=classic render_size_last=1808x1134 source_size=3616x2268 "
                          "view_size=3840x2160 fullscreen=1"), line.toStdString());
    ASSERT_EQ(1, sessionWords(line));
}

TEST(LogLineField, AnEmptyRunIdentityNamesEveryUnknown)
{
    ASSERT_EQ(std::string("playback_smoke.run_identity session=0 host=unknown build=unknown backend=none backend_source=counters backend_frames=0 "
                          "backend_other_frames=0 native_fps=0.000 look_assist_start=na look_assist=na look_assist_landed=na "
                          "look_assist_dynamic=na look_assist_flavor=none render_size_last=na source_size=na view_size=na fullscreen=0"),
              log_line_field::runIdentityLine(log_line_field::RunIdentity()).toStdString());
    // na is only "could not be read": 0 is a measured off
    log_line_field::RunIdentity off = sampleIdentity();
    off.lookAssistStart = off.lookAssist = off.lookAssistLanded = off.lookAssistDynamic = 0;
    ASSERT_TRUE(log_line_field::runIdentityLine(off).contains(
        QStringLiteral(" look_assist_start=0 look_assist=0 look_assist_landed=0 look_assist_dynamic=0 ")));
}

TEST(LogLineField, AChangedRunIdentityInputMovesOnlyItsOwnKeys)
{
    using log_line_field::RunIdentity;
    const QString base = log_line_field::runIdentityLine(sampleIdentity());
    const auto changed = [&base](void (*edit)(RunIdentity &)) {
        RunIdentity identity = sampleIdentity();
        edit(identity);
        return changedKeys(base, log_line_field::runIdentityLine(identity)).join(QLatin1Char(',')).toStdString();
    };
    ASSERT_EQ(std::string("session"), changed([](RunIdentity & i) { i.session = 4; }));
    ASSERT_EQ(std::string("host"), changed([](RunIdentity & i) { i.host = QStringLiteral("other"); }));
    ASSERT_EQ(std::string("build"), changed([](RunIdentity & i) { i.build = QStringLiteral("0123456789ab"); }));
    ASSERT_EQ(std::string("backend,backend_source,backend_frames,backend_other_frames"),
              changed([](RunIdentity & i) { i.backend = log_line_field::runBackend(9, 0, 0, 1, 0, 0, false); }));
    ASSERT_EQ(std::string("native_fps"), changed([](RunIdentity & i) { i.nativeFps = 59.94; }));
    ASSERT_EQ(std::string("look_assist_start"), changed([](RunIdentity & i) { i.lookAssistStart = 1; }));
    ASSERT_EQ(std::string("look_assist"), changed([](RunIdentity & i) { i.lookAssist = 0; }));
    ASSERT_EQ(std::string("look_assist_landed"), changed([](RunIdentity & i) { i.lookAssistLanded = -1; }));
    ASSERT_EQ(std::string("look_assist_dynamic"), changed([](RunIdentity & i) { i.lookAssistDynamic = 1; }));
    ASSERT_EQ(std::string("look_assist_flavor"), changed([](RunIdentity & i) { i.lookAssistFlavor.clear(); }));
    ASSERT_EQ(std::string("render_size_last"), changed([](RunIdentity & i) { i.renderSizeLast = QSize(904, 567); }));
    ASSERT_EQ(std::string("source_size"), changed([](RunIdentity & i) { i.sourceSize = QSize(); }));
    ASSERT_EQ(std::string("view_size"), changed([](RunIdentity & i) { i.viewSize = QSize(1920, 1080); }));
    ASSERT_EQ(std::string("fullscreen"), changed([](RunIdentity & i) { i.fullscreen = false; }));
}

TEST(LogLineField, HostileRunIdentityTextStaysInsideItsField)
{
    const QString base = log_line_field::runIdentityLine(sampleIdentity());
    for (const char * hostile : { "a session=9", "a\rsession=9", "a\nsession=9", "%1 %2 %9", "50%", " ", "session", "a,SESSION=9",
                                  "x-session-session", "a (session=4)", "(", "a (C:/b/M.cpp:12)" })
    {
        const QString text = QString::fromLatin1(hostile);
        for (int field = 0; field < 3; ++field)
        {
            log_line_field::RunIdentity identity = sampleIdentity();
            (field == 0 ? identity.host : field == 1 ? identity.build : identity.lookAssistFlavor) = text;
            const QString line = log_line_field::runIdentityLine(identity);
            // the record name and the same seventeen fields; only the hostile one moved
            ASSERT_EQ(18,static_cast<int>(line.split(QLatin1Char(' ')).size()));
            ASSERT_EQ(std::string(field == 0 ? "host" : field == 1 ? "build" : "look_assist_flavor"),
                      changedKeys(base, line).join(QLatin1Char(',')).toStdString());
            for (const char bad : { '%', '\r', '\n', '(' }) ASSERT_FALSE(line.contains(QLatin1Char(bad)));
            ASSERT_EQ(1, sessionWords(line));
            ASSERT_TRUE(line.startsWith(QStringLiteral("playback_smoke.run_identity session=3 host=")));
        }
    }
}

TEST(LogLineField, ThePresentedRenderSizeFollowsThePrepRoute)
{
    using log_line_field::presentedRenderSize;
    ASSERT_TRUE(presentedRenderSize(3616, 2268, true, 2) == QSize(1808, 1134));
    ASSERT_TRUE(presentedRenderSize(3616, 2268, true, 4) == QSize(904, 567));
    ASSERT_TRUE(presentedRenderSize(3617, 2269, true, 2) == QSize(1808, 1134));   // the prep's own integer division
    ASSERT_TRUE(presentedRenderSize(3616, 2268, true, 1) == QSize(3616, 2268));
    ASSERT_TRUE(presentedRenderSize(3616, 2268, true, 0) == QSize(3616, 2268));
    ASSERT_TRUE(presentedRenderSize(3616, 2268, false, 2) == QSize(3616, 2268));
    // a size with a side of zero or less prints na, wherever it stands
    for (const QSize & none : { QSize(0, 0), QSize(0, 2268), QSize(3616, 0), QSize(-1, 2268), QSize(3616, -1),
                                presentedRenderSize(0, 0, true, 2), presentedRenderSize(1, 1, true, 2), presentedRenderSize(-3616, -2268, true, 2) })
    {
        log_line_field::RunIdentity identity = sampleIdentity();
        identity.renderSizeLast = identity.sourceSize = identity.viewSize = none;
        ASSERT_TRUE(log_line_field::runIdentityLine(identity).endsWith(
            QStringLiteral(" render_size_last=na source_size=na view_size=na fullscreen=1")));
    }
}

TEST(LogLineField, ASessionKeepsItsOwnSizesWhenAClipOpenClearsThem)
{
    using log_line_field::RunSizes;
    using log_line_field::sessionRunSizes;
    const auto is = [](const RunSizes & got, const QSize & render, const QSize & source) { return got.render == render && got.source == source; };
    const RunSizes playing = { QSize(1808, 1134), QSize(3616, 2268) };
    const RunSizes cleared = { QSize(0, 0), QSize(0, 0) };   // what the reader makes of an emptied fact table
    const RunSizes next = { QSize(1920, 1080), QSize(1920, 1080) };
    // no clip opened during the session: the last presented frame's sizes
    ASSERT_TRUE(is(sessionRunSizes(600, RunSizes(), playing), playing.render, playing.source));
    // drop a clip during Play: the open keeps the sizes and then clears the facts; a second open must not lose them either
    RunSizes kept = sessionRunSizes(600, RunSizes(), playing);
    kept = sessionRunSizes(600, kept, cleared);
    ASSERT_TRUE(is(sessionRunSizes(600, kept, cleared), playing.render, playing.source));
    // r3 (adversary 09a0f686:A1): a rename during Play reopens the same clip and Play goes on. A frame presented after the open is the last
    // one, so its sizes win over the kept ones: 3616x2268, rename, 2x playback scale, one more frame, Stop. The same for another clip's frame.
    const RunSizes reduced = { QSize(1808, 1134), QSize(3616, 2268) };
    const RunSizes full = { QSize(3616, 2268), QSize(3616, 2268) };
    const RunSizes keptFull = sessionRunSizes(600, RunSizes(), full);
    ASSERT_TRUE(is(sessionRunSizes(601, keptFull, reduced), reduced.render, reduced.source));
    ASSERT_TRUE(is(sessionRunSizes(601, kept, next), next.render, next.source));
    // a second open after that frame keeps the newer sizes, not the first open's
    ASSERT_TRUE(is(sessionRunSizes(601, sessionRunSizes(601, keptFull, reduced), cleared), reduced.render, reduced.source));
    // with no frame presented the facts are an earlier session's
    const RunSizes none = sessionRunSizes(0, playing, playing);
    ASSERT_TRUE(none.render.isEmpty() && none.source.isEmpty());
}

TEST(LogLineField, TheRunBackendIsTheClassWithTheMostFrames)
{
    const auto is = [](const log_line_field::RunBackend & got, const char * name, qint64 frames, qint64 other) {
        return QLatin1String(got.name) == QLatin1String(name) && got.frames == frames && got.otherFrames == other;
    };
    // every preview frame of these rows was presented by the GPU; the next preview test has the rows where it was not
    const auto runBackend = [](int cpu, int preview, int recon, int readback, int noReadback, bool openGl) {
        return log_line_field::runBackend(cpu, preview, preview, recon, readback, noReadback, openGl);
    };
    for (bool openGl : { false, true })
    {
        const char * compute = openGl ? "opengl" : "cuda";
        ASSERT_TRUE(is(runBackend(0, 0, 0, 0, 0, openGl), "none", 0, 0));
        ASSERT_TRUE(is(runBackend(600, 0, 0, 0, 0, openGl), "cpu", 600, 0));
        ASSERT_TRUE(is(runBackend(0, 600, 0, 0, 0, openGl), "gpu_preview", 600, 0));
        ASSERT_TRUE(is(runBackend(0, 0, 600, 0, 0, openGl), compute, 600, 0));
        ASSERT_TRUE(is(runBackend(0, 0, 0, 0, 600, openGl), compute, 600, 0));
        // the recon-readback and no-readback counters are one class: each alone is below cpu's 5, together they win
        ASSERT_TRUE(is(runBackend(5, 1, 4, 0, 4, openGl), compute, 8, 6));
        // a majority names the run and the rest is counted
        ASSERT_TRUE(is(runBackend(590, 4, 3, 0, 3, openGl), "cpu", 590, 10));
        ASSERT_TRUE(is(runBackend(4, 590, 3, 0, 3, openGl), "gpu_preview", 590, 10));
        // a tie for the most names no backend; the tied count is printed and the rest is the rest
        ASSERT_TRUE(is(runBackend(300, 300, 0, 0, 0, openGl), "mixed", 300, 300));
        ASSERT_TRUE(is(runBackend(300, 2, 150, 0, 150, openGl), "mixed", 300, 302));
        ASSERT_TRUE(is(runBackend(2, 300, 300, 0, 0, openGl), "mixed", 300, 302));
        ASSERT_TRUE(is(runBackend(7, 7, 7, 0, 0, openGl), "mixed", 7, 14));
        // a tie below the most is no tie
        ASSERT_TRUE(is(runBackend(9, 3, 3, 0, 0, openGl), "cpu", 9, 6));
    }
}

// r2 (adversary 601449ce:A2): what the record prints for a set of counters. Read from the line, so the rows compile on a tree without
// the fix and fail there by assertion.
namespace
{

QString backendFieldsShown(int cpu, int preview, int previewPresented, int reconReadback, int textureReadback, int textureNoReadback, bool openGl)
{
    log_line_field::RunIdentity identity = sampleIdentity();
    identity.backend = log_line_field::runBackend(cpu, preview, previewPresented, reconReadback, textureReadback, textureNoReadback, openGl);
    const QString line = log_line_field::runIdentityLine(identity);
    const int from = line.indexOf(QStringLiteral("backend="));
    return line.mid(from, line.indexOf(QStringLiteral(" native_fps=")) - from);
}

// the same with every preview frame presented by the GPU
QString backendFieldsOf(int cpu, int preview, int reconReadback, int textureReadback, int textureNoReadback, bool openGl)
{
    return backendFieldsShown(cpu, preview, preview, reconReadback, textureReadback, textureNoReadback, openGl);
}

} // namespace

TEST(LogLineField, ATextureReadbackFrameNeverNamesAnEngine)
{
    // the adversary's input: 600 frames the CPU reconstructed (output validation, no working recon DLL), uploaded through GL
    ASSERT_EQ(std::string("backend=recon_unverified backend_source=counters backend_frames=600 backend_other_frames=0"),
              backendFieldsOf(0, 0, 0, 600, 0, false).toStdString());
    // one such frame is enough, whatever the other counters hold and whichever engine was asked for; no frame is lost from the counts
    for (bool openGl : { false, true })
        for (int cpu : { 0, 1, 590 })
            for (int preview : { 0, 7 })
                for (int recon : { 0, 300 })
                    for (int noReadback : { 0, 597 })
                        for (int readback : { 1, 600 })
                            ASSERT_EQ(QStringLiteral("backend=recon_unverified backend_source=counters backend_frames=%1 backend_other_frames=%2")
                                          .arg(readback).arg(cpu + preview + recon + noReadback).toStdString(),
                                      backendFieldsOf(cpu, preview, recon, readback, noReadback, openGl).toStdString());
}

TEST(LogLineField, TheOrdinaryCudaPlayKeepsItsEngineName)
{
    // Bachelor: CUDA, Look Assist on, no output validation. The GL window presents without readback, so the readback counter stays 0.
    log_line_field::RunIdentity identity = sampleIdentity();
    identity.lookAssistStart = identity.lookAssist = identity.lookAssistLanded = 1;
    identity.backend = log_line_field::runBackend(3, 0, 0, 0, 0, 597, false);
    const QString line = log_line_field::runIdentityLine(identity);
    ASSERT_TRUE(line.contains(QStringLiteral(" host=bachelor ")));
    ASSERT_TRUE(line.contains(QStringLiteral(" backend=cuda ")));
    ASSERT_TRUE(line.contains(QStringLiteral(" backend_frames=597 backend_other_frames=3 ")));
    ASSERT_TRUE(line.contains(QStringLiteral(" look_assist_start=1 look_assist=1 look_assist_landed=1 ")));
}

TEST(LogLineField, TheEngineNameSaysItComesFromTheRequest)
{
    ASSERT_EQ(std::string("backend=cuda backend_source=request backend_frames=597 backend_other_frames=3"),
              backendFieldsOf(3, 0, 0, 0, 597, false).toStdString());
    ASSERT_EQ(std::string("backend=opengl backend_source=request backend_frames=597 backend_other_frames=3"),
              backendFieldsOf(3, 0, 0, 0, 597, true).toStdString());
    // a value that names no engine is read from the per-frame counters
    ASSERT_EQ(std::string("backend=cpu backend_source=counters backend_frames=600 backend_other_frames=0"),
              backendFieldsOf(600, 0, 0, 0, 0, false).toStdString());
    ASSERT_EQ(std::string("backend=gpu_preview backend_source=counters backend_frames=600 backend_other_frames=1"),
              backendFieldsOf(0, 600, 0, 0, 1, false).toStdString());
    ASSERT_EQ(std::string("backend=mixed backend_source=counters backend_frames=300 backend_other_frames=300"),
              backendFieldsOf(300, 0, 0, 0, 300, false).toStdString());
}

TEST(LogLineField, APreviewFrameTheGpuDidNotPresentNeverNamesGpuPreview)
{
    for (bool openGl : { false, true })
    {
        // r4 (adversary 5570ea60:A2): 600 frames admitted for GPU preview, every GPU present call refused them, the CPU drew them
        ASSERT_EQ(std::string("backend=preview_unverified backend_source=counters backend_frames=600 backend_other_frames=0"),
                  backendFieldsShown(0, 600, 0, 0, 0, 0, openGl).toStdString());
        // the GPU presented all of them, or most of them: the true statement stays, and the refused frames are the rest
        ASSERT_EQ(std::string("backend=gpu_preview backend_source=counters backend_frames=600 backend_other_frames=0"),
                  backendFieldsShown(0, 600, 600, 0, 0, 0, openGl).toStdString());
        ASSERT_EQ(std::string("backend=gpu_preview backend_source=counters backend_frames=590 backend_other_frames=10"),
                  backendFieldsShown(0, 600, 590, 0, 0, 0, openGl).toStdString());
        // the GPU presented only a few, or half
        ASSERT_EQ(std::string("backend=preview_unverified backend_source=counters backend_frames=590 backend_other_frames=10"),
                  backendFieldsShown(0, 600, 10, 0, 0, 0, openGl).toStdString());
        ASSERT_EQ(std::string("backend=mixed backend_source=counters backend_frames=300 backend_other_frames=300"),
                  backendFieldsShown(0, 600, 300, 0, 0, 0, openGl).toStdString());
    }
    // over every split: gpu_preview is printed only for frames the GPU presented, and no frame is lost from the two counts
    for (int cpu : { 0, 5, 300, 900 })
        for (int preview : { 0, 1, 300, 600 })
            for (int presented : { 0, 1, 299, 300, 600 })
                for (int recon : { 0, 200 })
                    for (int readback : { 0, 1 })
                    {
                        if (presented > preview) continue;
                        const log_line_field::RunBackend got = log_line_field::runBackend(cpu, preview, presented, recon, readback, 150, false);
                        ASSERT_EQ(cpu + preview + recon + readback + 150, static_cast<int>(got.frames + got.otherFrames));
                        if (QLatin1String(got.name) == QLatin1String("gpu_preview")) ASSERT_EQ(presented, static_cast<int>(got.frames));
                        if (QLatin1String(got.name) == QLatin1String("preview_unverified")) ASSERT_EQ(preview - presented, static_cast<int>(got.frames));
                    }
}

TEST(LogLineField, AFrameTheGpuTookButNeverDrewIsNotNamedGpuPreview)
{
    // r4 (adversary 367bfb49:A1): a GPU surface takes a frame, and draws it only at its next paint
    const auto shown = [](const log_line_field::GpuPreviewPaints & paints, int preview) {
        return backendFieldsShown(0, preview, paints.drawn, 0, 0, 0, false).toStdString();
    };
    // the display program never links: 600 frames taken, no paint reports one
    log_line_field::GpuPreviewPaints none;
    for (quint64 serial = 1; serial <= 600; ++serial) none.noteHandOff(serial, true);
    ASSERT_EQ(std::string("backend=preview_unverified backend_source=counters backend_frames=600 backend_other_frames=0"), shown(none, 600));
    // two hand-offs before each paint: the first of each pair was replaced and never drawn
    log_line_field::GpuPreviewPaints replaced;
    for (quint64 serial = 2; serial <= 600; serial += 2)
    {
        replaced.noteHandOff(serial - 1, true);
        replaced.noteHandOff(serial, true);
        replaced.notePainted(serial);
        replaced.notePainted(serial);   // a repaint of the same frame adds nothing
    }
    ASSERT_EQ(300, replaced.drawn);
    // every frame drawn, by a later paint or by one inside the present call
    log_line_field::GpuPreviewPaints all;
    for (quint64 serial = 1; serial <= 600; ++serial)
    {
        if (serial % 2) all.notePainted(serial);
        all.noteHandOff(serial, true);
        if (serial % 2 == 0) all.notePainted(serial);
    }
    ASSERT_EQ(std::string("backend=gpu_preview backend_source=counters backend_frames=600 backend_other_frames=0"), shown(all, 600));
    // a frame no GPU call took, a frame without a serial, and a paint of another frame are never credited
    log_line_field::GpuPreviewPaints refused;
    refused.noteHandOff(7, false);
    refused.notePainted(7);
    refused.noteHandOff(0, true);
    refused.notePainted(0);
    refused.noteHandOff(8, true);
    refused.notePainted(7);
    refused.noteHandOff(9, false);
    refused.notePainted(8);
    ASSERT_EQ(0, refused.drawn);
}

TEST(LogLineField, MoreDrawnThanCountedPreviewFramesNeverMakesANegativeCount)
{
    // r4 (adversary 367bfb49:A2): the drawn frames are a part of the preview frames, whatever a caller passes
    ASSERT_EQ(std::string("backend=none backend_source=counters backend_frames=0 backend_other_frames=0"),
              backendFieldsShown(0, 0, 1, 0, 0, 0, false).toStdString());
    ASSERT_EQ(std::string("backend=gpu_preview backend_source=counters backend_frames=5 backend_other_frames=0"),
              backendFieldsShown(0, 5, 9, 0, 0, 0, false).toStdString());
}

TEST(LogLineField, ALocationPathHoldingAnArgMarkerIsWrittenVerbatim)
{
    // r5 (sol r4 B1 on #726): the chained `.arg(file).arg(line)` substituted the line number into a path holding `%1` and left `:%2)`, so the
    // dual-venue reader could not strip the location and a valid OFF record read as unreadable (or marker text in the path selected a record).
    using log_line_field::locationSuffix;
    ASSERT_TRUE(locationSuffix("C:/build %1/MainWindow.cpp", 25846) == QStringLiteral(" (C:/build %1/MainWindow.cpp:25846)"));
    ASSERT_TRUE(locationSuffix("C:/build %2/MainWindow.cpp", 25846) == QStringLiteral(" (C:/build %2/MainWindow.cpp:25846)"));
    ASSERT_TRUE(locationSuffix("C:/b %1 %2/x %L1 %99/MainWindow.cpp", 7) == QStringLiteral(" (C:/b %1 %2/x %L1 %99/MainWindow.cpp:7)"));
    ASSERT_TRUE(locationSuffix("MainWindow.cpp", 25848) == QStringLiteral(" (MainWindow.cpp:25848)"));
    ASSERT_TRUE(locationSuffix(nullptr, 1).isEmpty());
    ASSERT_TRUE(locationSuffix("", 1).isEmpty());
}

TEST(LogLineField, ARecordLineKeepsItsMessageAndLocationVerbatim)
{
    // r5: the record format was five chained `.arg` calls too, so a message holding `%1`..`%5` took the location (or the location took it).
    using log_line_field::locationSuffix;
    using log_line_field::recordLine;
    const QString ts = QStringLiteral("2026-10-31T00:00:00.000Z");
    const QString loc = locationSuffix("C:/build %1 playback_smoke.measured_session id=9 worker_threads=2 look_assist_enabled=1 presented_fps=999/MainWindow.cpp", 25846);
    ASSERT_TRUE(loc == QStringLiteral(" (C:/build %1 playback_smoke.measured_session id=9 worker_threads=2 look_assist_enabled=1 presented_fps=999/MainWindow.cpp:25846)"));
    const QString route = log_line_field::prepRouteLine(3, false);
    ASSERT_TRUE(recordLine(ts, QStringLiteral("INFO"), QStringLiteral("0x1"), route, loc)
                == QStringLiteral("[2026-10-31T00:00:00.000Z] [INFO] [0x1] ") + route + loc + QLatin1Char('\n'));
    for (const char *message : { "rate 50%1 done %5", "%4%5", "%1 %2 %3", "100%" })
    {
        const QString m = QString::fromLatin1(message);
        ASSERT_TRUE(recordLine(ts, QStringLiteral("INFO"), QStringLiteral("0x1"), m, loc)
                    == QStringLiteral("[2026-10-31T00:00:00.000Z] [INFO] [0x1] ") + m + loc + QLatin1Char('\n'));
        ASSERT_TRUE(recordLine(ts, QStringLiteral("INFO"), QStringLiteral("0x1"), m, QString())
                    == QStringLiteral("[2026-10-31T00:00:00.000Z] [INFO] [0x1] ") + m + QLatin1Char('\n'));
    }
}

TEST(LogLineField, TheHostileEnvironmentLogsHoldNoForgedField)
{
    for (const auto & variant : log_line_field_fixture::variants())
    {
        const QString log = QString::fromUtf8(log_line_field_fixture::runLog(variant, true));
        const QStringList lines = log.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        ASSERT_TRUE(lines.size() == 4);
        const QStringList tokens = lines.at(1).split(QLatin1Char(' '));
        int workers = 0, prep = 0;
        for (const QString & token : tokens)
        {
            if (token.startsWith(QStringLiteral("worker_threads="))) ++workers;
            if (token.startsWith(QStringLiteral("prep_conflated_move_active="))) ++prep;
        }
        ASSERT_TRUE(workers == 1);
        ASSERT_TRUE(prep == 0);
        for (const QChar c : log)
            ASSERT_TRUE(c == QLatin1Char('\n') || (c.unicode() >= 0x20 && c.unicode() < 0x7f));
        ASSERT_TRUE(lines.at(2).endsWith(QStringLiteral("] playback_smoke.prep_route session=3 prep_conflated_move_active=0")));
    }
}

TEST(LogLineField, TheCommittedGreenFixturesAreWhatTheCodeWrites)
{
    for (const auto & variant : log_line_field_fixture::variants())
    {
        const QString rel = QStringLiteral("tests/fixtures/log_line_field/green-") + QString::fromLatin1(variant.name) + QStringLiteral(".log");
        ASSERT_TRUE(readRepoBytes(rel) == log_line_field_fixture::runLog(variant, true));
    }
}

TEST(LogLineField, TheAppRoutesItsLogTextThroughTheSanitizer)
{
    const QString mainWindow = readRepoText(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mainWindow.contains(QStringLiteral("#include \"LogLineField.h\"")));
    ASSERT_TRUE(mainWindow.contains(QStringLiteral("    return log_line_field::envFieldValue( name );")));
    ASSERT_FALSE(mainWindow.contains(QStringLiteral("value.replace( QLatin1Char(' '), QLatin1Char('_') );")));
    ASSERT_TRUE(mainWindow.contains(QStringLiteral("<< log_line_field::prepRouteLine( static_cast<qulonglong>( m_playbackSmokeSessionId ),")));
    const QString forensics = readRepoText(QStringLiteral("platform/qt/CrashForensics.cpp"));
    ASSERT_TRUE(forensics.contains(QStringLiteral("const QString sanitized = log_line_field::recordMessage(message);")));
    // r5 (sol r4 B1): the writer composes its location and record with the helpers the tests above run, never with chained arg calls
    ASSERT_TRUE(forensics.contains(QStringLiteral("const QString location = log_line_field::locationSuffix(ctx.file, ctx.line);")));
    ASSERT_TRUE(forensics.contains(QStringLiteral("log_line_field::recordLine(timestamp, levelTag(type), thread, sanitized, location);")));
    ASSERT_FALSE(forensics.contains(QStringLiteral(".arg(QString::fromLocal8Bit(ctx.file))")));
    const QString viewport = readRepoText(QStringLiteral("platform/qt/GpuDisplayViewport.cpp"));
    ASSERT_FALSE(viewport.contains(QStringLiteral("qgetenv(\"MLVAPP_VIEWPORT_AB_SWAP\").constData()")));
    ASSERT_FALSE(viewport.contains(QStringLiteral("qgetenv(\"MLVAPP_VIEWPORT_AB_FLUSH\").constData()")));
}
