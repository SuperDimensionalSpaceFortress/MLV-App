// CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1: the production playback RGB16 -> RGB8 converter (platform/qt/PlaybackRgb16ToRgb8.h, the
// same code MainWindow.cpp compiles) must write EVERY output sample whatever OpenMP team the runtime actually gives its region.
// The converter asks for mlvappPlaybackPrepWorkerThreadCount() threads; the runtime may give fewer (the region is serialized
// under the 65536-sample threshold, OMP_THREAD_LIMIT caps it, a nested region with max-active-levels 1 runs on one thread).
// The destination is pre-filled with the per-byte complement of the expected output, so an unwritten byte can never match, and
// a guard band on both sides catches an overrun. The actual team is read through the test-only seam (compiled in only here).
//
// OMP_THREAD_LIMIT is read once, when the runtime starts, so the reduced-team cases run in a fresh child of this same executable
// (tests/pipeline/test_prep_pointwise_fast.cpp explains the limit), in the --rgb16to8-child mode of test_main.cpp. That mode returns
// before main() takes the Playback settings snapshot; the child's report line is required.

#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/PlaybackRgb16ToRgb8.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStringList>
#include <omp.h>

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#ifndef MLV_PLAYBACK_RGB16_TO_RGB8_TEAM_SEAM
#error "test_playback_rgb16_to_rgb8.cpp needs the MLV_PLAYBACK_RGB16_TO_RGB8_TEAM_SEAM define from console_tests.pro"
#endif

std::string console_helper_mode(int argc, char ** argv); // test_main.cpp

namespace {

struct EnvScope
{
    EnvScope(const char * name_in, const char * value)
        : name(name_in), had(qEnvironmentVariableIsSet(name_in)), previous(qgetenv(name_in))
    {
        if (value) qputenv(name, QByteArray(value));
        else qunsetenv(name);
    }
    ~EnvScope()
    {
        if (had) qputenv(name, previous);
        else qunsetenv(name);
    }
    const char * name;
    bool had;
    QByteArray previous;
};

// dyn-var and max-active-levels-var can be set through the API, so they are pinned for the scope and restored after.
struct OmpRuntimeScope
{
    OmpRuntimeScope() : dynamic(omp_get_dynamic()), levels(omp_get_max_active_levels())
    {
        omp_set_dynamic(0);
        if (levels < 1) omp_set_max_active_levels(1);
    }
    ~OmpRuntimeScope()
    {
        omp_set_dynamic(dynamic);
        omp_set_max_active_levels(levels);
    }
    int dynamic;
    int levels;
};

bool avx2Supported()
{
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    return __builtin_cpu_supports("avx2");
#else
    return false;
#endif
}

constexpr int kGuard = 64;
constexpr uint8_t kGuardLow = 0x5A;
constexpr uint8_t kGuardHigh = 0xA5;

// Varied high AND low bytes on every channel, plus the edge values 0x0000, 0x00FF, 0xFF00, 0xFFFF.
std::vector<uint16_t> makeSource(int pixels)
{
    std::vector<uint16_t> src(static_cast<size_t>(pixels) * 3);
    uint32_t state = 0x9E3779B9u ^ static_cast<uint32_t>(pixels);
    for (size_t i = 0; i < src.size(); ++i) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        uint16_t v = static_cast<uint16_t>(state >> 7);
        const size_t channel = i % 3;
        v = static_cast<uint16_t>(v + channel * 0x0101u);
        switch (i % 251) {
        case 0: v = 0x0000; break;
        case 1: v = 0x00FF; break;
        case 2: v = 0xFF00; break;
        case 3: v = 0xFFFF; break;
        default: break;
        }
        src[i] = v;
    }
    return src;
}

struct ConvertResult
{
    long long firstMismatch;   // -1 = every output byte equals the oracle
    bool guardsIntact;
    int observedTeam;          // 0 = the vector region did not run
    int request;
};

// One production conversion of `pixels` pixels. Oracle: scalar source >> 8, computed here and independent of the converter.
ConvertResult runConversion(int pixels)
{
    const std::vector<uint16_t> src = makeSource(pixels);
    const size_t samples = src.size();
    std::vector<uint8_t> expected(samples);
    for (size_t i = 0; i < samples; ++i) expected[i] = static_cast<uint8_t>(src[i] >> 8);

    std::vector<uint8_t> buffer(samples + 2 * kGuard);
    for (int g = 0; g < kGuard; ++g) {
        buffer[g] = kGuardLow;
        buffer[kGuard + samples + g] = kGuardHigh;
    }
    for (size_t i = 0; i < samples; ++i) buffer[kGuard + i] = static_cast<uint8_t>(~expected[i]);

    ConvertResult result;
    result.request = std::max(1, mlvappPlaybackPrepWorkerThreadCount());
    mlvPlaybackRgb16ToRgb8ObservedTeam().store(0);
    convert_rgb16_to_rgb8(src.data(), buffer.data() + kGuard, pixels);
    result.observedTeam = mlvPlaybackRgb16ToRgb8ObservedTeam().load();

    result.firstMismatch = -1;
    for (size_t i = 0; i < samples; ++i) {
        if (buffer[kGuard + i] != expected[i]) { result.firstMismatch = static_cast<long long>(i); break; }
    }
    result.guardsIntact = true;
    for (int g = 0; g < kGuard; ++g) {
        if (buffer[g] != kGuardLow || buffer[kGuard + samples + g] != kGuardHigh) result.guardsIntact = false;
    }
    return result;
}

bool vectorRegionRuns(int pixels)
{
    return avx2Supported() && pixels * 3 >= 32;
}

int teamExpectedForSamples(int pixels, int cappedTeam)
{
    return (pixels * 3 >= 65536) ? cappedTeam : 1;
}

int ompTeamCap(int requested)
{
    const int limit = omp_get_thread_limit();
    return (limit > 0 && limit < requested) ? limit : requested;
}

// The request the converter makes: 4 threads, from the production thread-count helper (both forcing variables set for this scope).
struct FourThreadRequest
{
    FourThreadRequest() : single("MLVAPP_FORCE_SINGLETHREAD", nullptr), threads("MLVAPP_FORCE_THREADS", "4") {}
    EnvScope single;
    EnvScope threads;
};

void checkOne(int pixels, int cappedTeam)
{
    const ConvertResult r = runConversion(pixels);
    ASSERT_EQ(4, r.request);
    ASSERT_EQ(-1LL, r.firstMismatch);
    ASSERT_TRUE(r.guardsIntact);
    if (vectorRegionRuns(pixels)) {
        ASSERT_EQ(teamExpectedForSamples(pixels, cappedTeam), r.observedTeam);
    } else {
        ASSERT_EQ(0, r.observedTeam);
    }
}

void requireAvx2(const char * what)
{
    if (!avx2Supported()) {
        SKIP_TEST(what);
    }
}

// Runs this executable again in its child mode (test_main.cpp) and environment; returns false (with a message) unless the child
// finished clean and reports that it never took the Playback settings snapshot.
bool runChild(const char * mode, const char * threadLimit, QString * log)
{
    QProcess child;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("OMP_THREAD_LIMIT"), QString::fromLatin1(threadLimit));
    env.insert(QStringLiteral("OMP_DYNAMIC"), QStringLiteral("FALSE"));
    env.insert(QStringLiteral("OMP_MAX_ACTIVE_LEVELS"), QStringLiteral("1"));
    child.setProcessEnvironment(env);
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(QCoreApplication::applicationFilePath(),
                QStringList() << QStringLiteral("--rgb16to8-child") << QString::fromLatin1(mode));
    if (!child.waitForStarted(30000) || !child.waitForFinished(120000)) {
        *log = QStringLiteral("child did not start or finish: ") + child.errorString();
        return false;
    }
    *log = QString::fromLocal8Bit(child.readAll());
    std::cout << log->toStdString() << "\n";
    return child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0
        && log->contains(QStringLiteral("RGB16TO8_CHILD mode=%1 exit=0 settings_snapshots=0").arg(QString::fromLatin1(mode)));
}

QString readRepoText(const QString & relativePath)
{
    QFile file(repo_file_path(relativePath));
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

// True when main() in this source returns from the child mode, on the argument alone, before its only PlaybackSettingsSnapshot.
bool childModeReturnsBeforeSnapshot(const QString & source)
{
    const QRegularExpression snapshot(QStringLiteral("\\bPlaybackSettingsSnapshot\\s+\\w+\\s*[;({=]"));
    const QRegularExpression route(QStringLiteral("\"--rgb16to8-child\"\\)\\s*\\{[^}]*\\breturn\\b"));
    const auto mainAt = source.indexOf(QStringLiteral("int main("));
    const auto snapshotAt = source.indexOf(snapshot);
    const auto routeAt = source.indexOf(route);
    return mainAt >= 0 && source.count(snapshot) == 1 && mainAt < routeAt && routeAt < snapshotAt;
}

} // namespace

// The snapshot's destructor writes the user's Playback settings back. A child that outlives a stopped parent would undo a save the
// user made in between, so the child must never take one. Source text only: no settings store is opened here.
TEST(PlaybackRgb16ToRgb8, ChildModeReturnsBeforeThePlaybackSettingsSnapshot)
{
    const QString route = QStringLiteral("if (arg == \"--rgb16to8-child\") {\n return child();\n }\n");
    const QString snapshot = QStringLiteral("PlaybackSettingsSnapshot s;\n");
    const QString open = QStringLiteral("int main(int argc, char ** argv) {\n");
    ASSERT_TRUE(childModeReturnsBeforeSnapshot(open + route + snapshot));
    ASSERT_FALSE(childModeReturnsBeforeSnapshot(open + snapshot));
    ASSERT_FALSE(childModeReturnsBeforeSnapshot(open + snapshot + route));
    ASSERT_FALSE(childModeReturnsBeforeSnapshot(snapshot + open + route));
    ASSERT_FALSE(childModeReturnsBeforeSnapshot(open + snapshot + route + snapshot));
    ASSERT_FALSE(childModeReturnsBeforeSnapshot(
        open + QStringLiteral("if (arg == \"--rgb16to8-child\") {\n child();\n }\n") + snapshot));
    ASSERT_FALSE(childModeReturnsBeforeSnapshot(
        open + QStringLiteral("if (arg == \"--rgb16to8-child\" && marked) {\n return child();\n }\n") + snapshot));

    ASSERT_TRUE(childModeReturnsBeforeSnapshot(readRepoText(QStringLiteral("tests/console/test_main.cpp"))));
}

// Adversary r9 A1: a helper mode's name given as the value of a suite option stays that option's value.
TEST(PlaybackRgb16ToRgb8, AHelperModeIsOnlyTheFirstArgument)
{
    const auto modeOf = [](std::vector<std::string> args) {
        args.insert(args.begin(), "console_tests");
        std::vector<char *> argv;
        for (std::string & arg : args) argv.push_back(&arg[0]);
        return console_helper_mode(static_cast<int>(argv.size()), argv.data());
    };
    const char * const helpers[] = { "--rgb16to8-child", "--pipeline-noisy-helper", "--pipeline-match-helper", "--batch-pool-holder",
                                     "--run-receipt-child", "--batch" };
    for (const char * helper : helpers) {
        ASSERT_EQ(std::string(helper), modeOf({ helper, "x" }));
        ASSERT_EQ(std::string("--gtest-filter=A.B"), modeOf({ "--gtest-filter=A.B", "--hash-output", helper }));
        ASSERT_EQ(std::string("--hash-output"), modeOf({ "--hash-output", helper }));
        ASSERT_EQ(std::string("--gtest-filter"), modeOf({ "--gtest-filter", helper }));
    }
    ASSERT_EQ(std::string(), modeOf({}));
}

// Adversary r10 A1: QCoreApplication removes its own options from argv, so a mode read after it can be a later argument moved to the
// front (-qmljsdebugger=port:3768 --rgb16to8-child bad). main() must read the mode and its value first.
TEST(PlaybackRgb16ToRgb8, TheHelperModeIsReadBeforeQtEditsTheArguments)
{
    const auto readBeforeQt = [](const QString & source) {
        const auto mainAt = source.indexOf(QStringLiteral("int main("));
        const auto appAt = source.indexOf(QStringLiteral("QCoreApplication app(argc, argv)"), mainAt);
        const auto modeAt = source.indexOf(QStringLiteral("= console_helper_mode(argc, argv);"), mainAt);
        const auto valueAt = source.indexOf(QStringLiteral("argv[2]"), mainAt);
        return mainAt >= 0 && modeAt > mainAt && modeAt < appAt && valueAt > mainAt && valueAt < appAt
            && source.indexOf(QStringLiteral("argv[2]"), appAt) < 0 && source.count(QStringLiteral("console_helper_mode(argc, argv)")) == 1;
    };
    const QString open = QStringLiteral("int main(int argc, char ** argv) {\n");
    const QString mode = QStringLiteral("helper = console_helper_mode(argc, argv);\n");
    const QString value = QStringLiteral("value = argv[2];\n");
    const QString app = QStringLiteral("QCoreApplication app(argc, argv);\n");
    ASSERT_TRUE(readBeforeQt(open + mode + value + app));
    ASSERT_FALSE(readBeforeQt(open + app + mode + value));
    ASSERT_FALSE(readBeforeQt(open + mode + app + value));
    ASSERT_FALSE(readBeforeQt(open + value + app + mode));
    ASSERT_FALSE(readBeforeQt(open + mode + value + app + mode));
    ASSERT_FALSE(readBeforeQt(open + mode + value + app + value));

    ASSERT_TRUE(readBeforeQt(readRepoText(QStringLiteral("tests/console/test_main.cpp"))));
}

// Class pin: a relaunch with a test selection runs main() past the snapshot unless the selection is refused, so every source of the
// console tests and of tests/common that can make one is named here: it spells an option of the selection, or includes the rows that
// do. minitest.h only reads the options. The relaunches are the rows of WrongTestSelection.EndsTheRunWithItsOwnCode and of
// SelectionWithAnOptionOfQt.IsReadAfterQtTookIt, and RunReceipt.ARefusedSelectionKeepsItsCodeAndItsLine: each of their children is
// refused before the snapshot, which WrongTestSelection.IsRefusedBeforeThePlaybackSettingsSnapshot pins.
TEST(PlaybackRgb16ToRgb8, NoConsoleTestRelaunchesThisExecutableWithATestFilter)
{
    const QString dashes = QStringLiteral("--");
    const QString filter = dashes + QStringLiteral("gtest_filter");
    const QString expect = dashes + QStringLiteral("expect-selected");
    const QString rows = QStringLiteral("selection_rows") + QStringLiteral(".h\"");
    const auto selects = [&](const QString & source) {
        return source.contains(filter) || source.contains(expect) || source.contains(rows);
    };
    ASSERT_TRUE(selects(QStringLiteral("child.start(exe, { \"") + filter + QStringLiteral("=A.B\" });")));
    ASSERT_TRUE(selects(QStringLiteral("child.start(exe, { \"") + expect + QStringLiteral("\", \"9\" });")));
    ASSERT_TRUE(selects(QStringLiteral("#include \"../common/") + rows));
    ASSERT_FALSE(selects(QStringLiteral("child.start(exe, { \"--rgb16to8-child\" });")));

    QStringList users;
    for (const QString & folder : { QStringLiteral("tests/common/"), QStringLiteral("tests/console/") }) {
        const QStringList names = QDir(repo_file_path(folder)).entryList(
            QStringList() << QStringLiteral("*.cpp") << QStringLiteral("*.h"), QDir::Files, QDir::Name);
        ASSERT_FALSE(names.isEmpty());
        for (const QString & name : names) {
            if (selects(readRepoText(folder + name))) users << folder + name;
        }
    }
    ASSERT_EQ(std::string("tests/common/minitest.h,tests/common/selection_rows.h,tests/console/test_run_receipt.cpp,"
                          "tests/console/test_wrong_test_selection.cpp"),
              users.join(QLatin1Char(',')).toStdString());
}

TEST(PlaybackRgb16ToRgb8, RequestIsFourThreadsFromTheProductionHelper)
{
    FourThreadRequest request;
    ASSERT_EQ(4, mlvappPlaybackPrepWorkerThreadCount());
}

TEST(PlaybackRgb16ToRgb8, SubThresholdRegionRunsOneThreadAndStillWritesEverySample)
{
    requireAvx2("AVX2 unsupported on this CPU: the vector converter region is NOT covered by this run");
    FourThreadRequest request;
    OmpRuntimeScope omp;
    ASSERT_TRUE(!omp_in_parallel());
    // 21845 pixels = 65535 samples: one below the 65536 parallel threshold, so the region is serialized (actual team 1, request 4).
    const ConvertResult r = runConversion(21845);
    ASSERT_EQ(4, r.request);
    ASSERT_EQ(1, r.observedTeam);
    ASSERT_EQ(-1LL, r.firstMismatch);
    ASSERT_TRUE(r.guardsIntact);
}

TEST(PlaybackRgb16ToRgb8, AboveThresholdOddCountCoversTheVectorTail)
{
    requireAvx2("AVX2 unsupported on this CPU: the vector converter region is NOT covered by this run");
    FourThreadRequest request;
    OmpRuntimeScope omp;
    ASSERT_TRUE(!omp_in_parallel());
    // 21847 pixels = 65541 samples (not a multiple of 32): the normal-team control, actual team = request capped by the runtime.
    const ConvertResult r = runConversion(21847);
    ASSERT_EQ(4, r.request);
    ASSERT_EQ(ompTeamCap(4), r.observedTeam);
    ASSERT_EQ(-1LL, r.firstMismatch);
    ASSERT_TRUE(r.guardsIntact);
}

TEST(PlaybackRgb16ToRgb8, TinyVectorAndThresholdBoundarySizesWriteEveryByte)
{
    requireAvx2("AVX2 unsupported on this CPU: the vector converter region is NOT covered by this run");
    FourThreadRequest request;
    OmpRuntimeScope omp;
    ASSERT_TRUE(!omp_in_parallel());
    const int cap = ompTeamCap(4);
    const int sizes[] = { 1, 5, 6, 10, 11, 21, 22, 31, 32, 33, 21845, 21846, 21847 };
    for (const int pixels : sizes) {
        checkOne(pixels, cap);
    }
}

TEST(PlaybackRgb16ToRgb8, InvalidArgumentsAreANoOp)
{
    FourThreadRequest request;
    const std::vector<uint16_t> src = makeSource(40);
    std::vector<uint8_t> dst(40 * 3, 0xC3);
    const std::vector<uint8_t> untouched = dst;
    convert_rgb16_to_rgb8(nullptr, dst.data(), 40);
    ASSERT_TRUE(dst == untouched);
    convert_rgb16_to_rgb8(src.data(), nullptr, 40);
    convert_rgb16_to_rgb8(src.data(), dst.data(), 0);
    ASSERT_TRUE(dst == untouched);
    convert_rgb16_to_rgb8(src.data(), dst.data(), -7);
    ASSERT_TRUE(dst == untouched);
}

TEST(PlaybackRgb16ToRgb8, ThreadLimitTwoChildWritesEverySampleWithActualTeamTwo)
{
    requireAvx2("AVX2 unsupported on this CPU: the OMP_THREAD_LIMIT=2 reduced-team case is NOT covered by this run");
    QString log;
    ASSERT_TRUE(runChild("limit2", "2", &log));
}

TEST(PlaybackRgb16ToRgb8, NestedSingleRegionChildWritesEverySampleWithActualTeamOne)
{
    requireAvx2("AVX2 unsupported on this CPU: the nested single-thread reduced-team case is NOT covered by this run");
    QString log;
    ASSERT_TRUE(runChild("nested", "4", &log));
}

// Child bodies: not registered tests, so no filter and no inherited variable can select them. Only the child mode runs them.
static void childThreadLimitTwo()
{
    ASSERT_TRUE(avx2Supported());
    FourThreadRequest request;
    OmpRuntimeScope omp;
    ASSERT_TRUE(!omp_in_parallel());
    ASSERT_EQ(2, omp_get_thread_limit());      // precondition: the runtime really started with OMP_THREAD_LIMIT=2
    ASSERT_EQ(0, omp_get_dynamic());
    ASSERT_TRUE(omp_get_max_active_levels() >= 1);
    ASSERT_EQ(4, mlvappPlaybackPrepWorkerThreadCount());
    const ConvertResult r = runConversion(21847);
    ASSERT_EQ(4, r.request);
    ASSERT_EQ(2, r.observedTeam);              // actual 2 vs request 4
    ASSERT_EQ(-1LL, r.firstMismatch);
    ASSERT_TRUE(r.guardsIntact);
    // Every other size through the same reduced team (tiny and threshold boundaries).
    const int sizes[] = { 1, 5, 6, 10, 11, 21, 22, 31, 32, 33, 21845, 21846, 21847 };
    for (const int pixels : sizes) {
        checkOne(pixels, 2);
    }
    std::cout << "RGB16TO8_CHILD limit2 request=4 observed_team=" << r.observedTeam << " first_mismatch=" << r.firstMismatch << "\n";
}

static void childNestedSingleRegion()
{
    ASSERT_TRUE(avx2Supported());
    FourThreadRequest request;
    OmpRuntimeScope omp;
    ASSERT_TRUE(!omp_in_parallel());
    ASSERT_EQ(4, omp_get_thread_limit());      // precondition: limit 4 equals the request, and also bounds any active nested request; the proof is the observed inner team of 1 (max-active-levels 1 serializes the inner region)
    ASSERT_EQ(0, omp_get_dynamic());
    omp_set_max_active_levels(1);
    ASSERT_EQ(1, omp_get_max_active_levels());
    ASSERT_EQ(4, mlvappPlaybackPrepWorkerThreadCount());

    // The converter is called exactly once, from inside an active outer team of 2 (omp single); no assertion inside the region.
    int outerTeam = 0;
    int outerActive = 0;
    int calls = 0;
    ConvertResult r = { -2, false, 0, 0 };
    #pragma omp parallel num_threads(2)
    {
        #pragma omp single
        {
            outerTeam = omp_get_num_threads();
            outerActive = omp_in_parallel() ? 1 : 0;
            r = runConversion(21847);
            ++calls;
        }
    }
    ASSERT_EQ(2, outerTeam);                   // the outer team really had 2 threads
    ASSERT_EQ(1, outerActive);
    ASSERT_EQ(1, calls);
    ASSERT_EQ(4, r.request);
    ASSERT_EQ(1, r.observedTeam);              // actual inner team 1 vs request 4
    ASSERT_EQ(-1LL, r.firstMismatch);
    ASSERT_TRUE(r.guardsIntact);
    std::cout << "RGB16TO8_CHILD nested request=4 outer_team=" << outerTeam << " observed_team=" << r.observedTeam
              << " first_mismatch=" << r.firstMismatch << "\n";
}

// Called by main() in test_main.cpp for --rgb16to8-child <mode>. 0 = every check passed.
int run_playback_rgb16_to_rgb8_child(const std::string & mode)
{
    void (*body)() = nullptr;
    if (mode == "limit2") body = &childThreadLimitTwo;
    if (mode == "nested") body = &childNestedSingleRegion;
    if (!body) {
        std::cerr << "unknown --rgb16to8-child mode: " << mode << "\n";
        return 2;
    }
    try {
        body();
    } catch (const std::exception & error) {
        std::cerr << "[FAIL] --rgb16to8-child " << mode << " - " << error.what() << "\n";
        return 1;
    }
    return 0;
}
