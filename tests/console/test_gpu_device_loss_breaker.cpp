// GPU-DEVICE-LOSS-SELF-HEAL-1: the pure rules of the device-loss circuit breaker
// (platform/qt/GpuDeviceLossBreakerCore.h). Pins (1) MLVAPP_GPU_FAULT_INJECT parsing; (2) the
// breaker: one loss sets no flag, two on the same profile within 10 minutes do, two further apart or
// on different profiles do not, and at most 8 recent losses are kept; (3) the "utcMs|key" text form;
// (4) the identity-change rule (an unknown identity, current or stored, is never a change); (5) no notice asks
// the user to reboot or restart (owner spec r2); (6) the persisted keys round-trip through the
// app's settings store (automation_settings::isolate); (7) a source-text pin: run_backend checks
// the suppression flag before it takes the backend mutex; (8) the MLVAPP_GPU_SAFE_START=clear match;
// (9) every capturing unlock sets the flag on a device loss before it releases the backend mutex. The
// fault-to-suppression chain through the real llrawproc seam lives in
// tests/pipeline/test_gpu_device_loss_selfheal.cpp.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/AutomationSettings.h"
#include "../../platform/qt/GpuDeviceLossBreakerCore.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace
{
namespace core = GpuDeviceLossBreakerCore;

constexpr long long kT0 = 1760000000000LL; // an arbitrary UTC ms

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    return QString::fromUtf8(file.readAll());
}

struct ReleaseGuard
{
    ~ReleaseGuard() { automation_settings::releaseForTest(); }
};
} // namespace

TEST(GpuDeviceLossBreaker, ParseFaultInject)
{
    const core::FaultInject a = core::parseFaultInject("702@120");
    ASSERT_TRUE(a.armed);
    ASSERT_EQ(702, a.code);
    ASSERT_EQ(120LL, a.n);
    for (const char * ok : {"700@1", "719@5", "999@3", " 702@2 "})
        ASSERT_TRUE(core::parseFaultInject(ok).armed);
    for (const char * bad : {"", "702", "@5", "702@", "702@0", "702@-1", "701@5", "2@5", "702@5x", "x702@5",
                             "702@ 5", "702@5@6", "abc"})
        ASSERT_FALSE(core::parseFaultInject(bad).armed);
    ASSERT_FALSE(core::parseFaultInject(nullptr).armed); // unset
}

// GPU-LOSS-EMIT-BEFORE-UNLOCK-1 (c): MLVAPP_GPU_SAFE_START=clear is matched case-insensitively with surrounding
// whitespace ignored (the parseEnabled convention); no other word, and no near-miss, is a clear.
TEST(GpuDeviceLossBreaker, SafeStartClearAcceptsCaseAndWhitespaceVariantsOnly)
{
    for (const char * ok : {"clear", "CLEAR", " Clear\t", "clear\r\n"})
        ASSERT_TRUE(core::safeStartClearRequested(ok));
    ASSERT_FALSE(core::safeStartClearRequested(nullptr)); // unset
    for (const char * bad : {"", "0", "1", "cleared", "clear!", "c lear", "unclear", "clea", "clear clear"})
        ASSERT_FALSE(core::safeStartClearRequested(bad));
}

TEST(GpuDeviceLossBreaker, CudaNamesForTheDeviceLossCodes)
{
    ASSERT_EQ(std::string("cudaErrorIllegalAddress"), std::string(core::cudaNameForCode(700)));
    ASSERT_EQ(std::string("cudaErrorLaunchTimeout"), std::string(core::cudaNameForCode(702)));
    ASSERT_EQ(std::string("cudaErrorLaunchFailure"), std::string(core::cudaNameForCode(719)));
    ASSERT_EQ(std::string("cudaErrorUnknown"), std::string(core::cudaNameForCode(999)));
}

TEST(GpuDeviceLossBreaker, ProfileKeySanitizesEveryPart)
{
    const std::string key = core::profileKey("NVIDIA GeForce RTX 3060 Laptop GPU/PCIe/SSE2", "610.74", 1920, 804, 14, true);
    ASSERT_EQ(std::string("NVIDIA GeForce RTX 3060 Laptop GPU|PCIe|SSE2;610.74;1920x804x14c"), key);
    ASSERT_EQ(std::string("unknown;unknown;unknown"), core::profileKey("", "", 0, 0, 0, false));
    ASSERT_TRUE(core::profileKey("a\"b\\c", "d", 1, 1, 12, false).find('"') == std::string::npos);
    ASSERT_TRUE(core::profileKey("a\"b\\c", "d", 1, 1, 12, false).find('\\') == std::string::npos);
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r19 (sol r18 B1): the startup-probe key is one no profile key can form, and its row
// keeps the stored form ("utcMs|key", the key whole) an older build parses. Property over generated parts: every byte 0..255 as
// a one-byte renderer and driver, "startup" spellings, slashes, and every clip shape the key takes; the oracle is the rule itself
// (a sanitized part holds no '/', and the startup key holds one).
TEST(GpuDeviceLossBreaker, NoProfileKeyIsTheStartupLossKeyAndItsRowParsesWhole)
{
    const std::string startup = core::kStartupLossKey;
    ASSERT_EQ(std::string("startup/unknown;unknown;unknown"), startup);
    ASSERT_EQ(std::string("unknown;unknown;unknown"), core::blankProfileKey());
    std::vector<std::string> parts = {"", "startup", "startup/unknown", "startup/unknown;unknown;unknown", "/", "\\", "a/b",
                                      "unknown", "unknown;unknown", "NVIDIA GeForce RTX 3060/PCIe/SSE2", "610.74"};
    // r19 (adversary 70a02243:A4): the NUL byte too, and both clip encodings
    for (int b = 0; b < 256; ++b) parts.push_back(std::string(1, static_cast<char>(b)));
    int points = 0;
    for (const std::string & renderer : parts)
    for (const std::string & driver : {std::string(), std::string("610.74"), std::string("startup/"), renderer})
    for (const int w : {0, 1920})
    for (const bool compressed : {false, true})
    {
        const std::string key = core::profileKey(renderer, driver, w, w ? 1080 : 0, 14, compressed);
        ASSERT_TRUE(key.find('/') == std::string::npos);
        ASSERT_TRUE(key != startup);
        const std::string handled = core::handledLossKey(false, renderer, driver, w, w ? 1080 : 0, 14, compressed);
        ASSERT_TRUE(handled != startup);
        ASSERT_EQ(key == core::blankProfileKey() ? std::string() : key, handled);
        ++points;
    }
    ASSERT_TRUE(points > 1000);
    ASSERT_EQ(startup, core::handledLossKey(true, "NVIDIA GeForce RTX 3060", "610.74", 1920, 1080, 14, false));
    core::Loss parsed;
    ASSERT_TRUE(core::parse(core::serialize({1760000000000LL, startup}), &parsed));
    ASSERT_EQ(1760000000000LL, parsed.utcMs);
    ASSERT_EQ(startup, parsed.key);
}

// r19 (sol r18 B1) in the core: a row on the blank profile key is never a repeat, whatever the loss's key; it stays stored. A
// startup-key row is a startup loss's repeat within the window. Differential over generated histories (each of 0..4 rows a blank,
// a startup or a clip row, at 0, 1 ms, kWindowMs and kWindowMs + 1 before the loss) against a naive count oracle that skips blank
// rows and the window's far side.
TEST(GpuDeviceLossBreaker, ABlankKeyRowIsNeverARepeatAcrossGeneratedHistories)
{
    const std::string blank = core::blankProfileKey();
    const std::string startup = core::kStartupLossKey;
    const std::string clip = "NVIDIA GeForce RTX 3060;610.74;1920x1080x14u";
    const std::string keys[] = {blank, startup, clip};
    const long long ages[] = {0, 1, core::kWindowMs, core::kWindowMs + 1};
    int points = 0;
    for (int n = 0; n <= 4; ++n)
    {
        int combos = 1;
        for (int i = 0; i < n; ++i) combos *= 12;
        for (int c = 0; c < combos; ++c)
        for (const std::string & lossKey : keys)
        {
            std::vector<core::Loss> recent;
            int code = c;
            for (int i = 0; i < n; ++i, code /= 12) recent.push_back({kT0 - ages[(code % 12) / 3], keys[code % 3]});
            std::size_t oracle = 1;
            for (const core::Loss & e : recent)
                if (e.key == lossKey && lossKey != blank && kT0 - e.utcMs <= core::kWindowMs) ++oracle;
            const std::size_t storedBlank = std::count_if(recent.begin(), recent.end(), [&](const core::Loss & e) {
                return e.key == blank && kT0 - e.utcMs <= core::kWindowMs;
            });
            const core::RecordResult r = core::recordLoss(recent, {kT0, lossKey}, kT0);
            const std::string tag = "n=" + std::to_string(n) + " c=" + std::to_string(c) + " key=" + lossKey + " ";
            ASSERT_EQ(tag + "count=" + std::to_string(oracle), tag + "count=" + std::to_string(r.sameProfileInWindow));
            ASSERT_EQ(tag + "set=" + std::to_string(oracle >= 2 ? 1 : 0), tag + "set=" + std::to_string(r.setSafeStart ? 1 : 0));
            const std::size_t keptBlank = std::count_if(recent.begin(), recent.end() - 1, [&](const core::Loss & e) { return e.key == blank; });
            ASSERT_EQ(tag + "blank rows kept=" + std::to_string(storedBlank), tag + "blank rows kept=" + std::to_string(keptBlank));
            ++points;
        }
    }
    ASSERT_EQ(3 * (1 + 12 + 144 + 1728 + 20736), points);
    // sol's input in the core: the legacy ordinary row 60 s before a startup loss counts nothing.
    std::vector<core::Loss> legacy = {{kT0 - 60000, blank}};
    const core::RecordResult b1 = core::recordHandledLoss(legacy, {kT0, startup}, kT0);
    ASSERT_EQ(1, b1.sameProfileInWindow);
    ASSERT_FALSE(b1.setSafeStart);
    ASSERT_EQ(2, (int)legacy.size());
    ASSERT_EQ(kT0 - 60000, legacy.front().utcMs);
    ASSERT_EQ(blank, legacy.front().key);
}

TEST(GpuDeviceLossBreaker, OneLossSetsNoFlag)
{
    std::vector<core::Loss> recent;
    const core::RecordResult r = core::recordLoss(recent, {kT0, "k"});
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(1, (int)recent.size());
}

TEST(GpuDeviceLossBreaker, TwoLossesOnTheSameProfileWithinTenMinutesSetTheFlag)
{
    std::vector<core::Loss> recent;
    ASSERT_FALSE(core::recordLoss(recent, {kT0, "k"}).setSafeStart);
    const core::RecordResult r = core::recordLoss(recent, {kT0 + core::kWindowMs, "k"}); // exactly 10 min: inside
    ASSERT_EQ(2, r.sameProfileInWindow);
    ASSERT_TRUE(r.setSafeStart);
}

TEST(GpuDeviceLossBreaker, TwoLossesMoreThanTenMinutesApartSetNoFlag)
{
    std::vector<core::Loss> recent;
    ASSERT_FALSE(core::recordLoss(recent, {kT0, "k"}).setSafeStart);
    const core::RecordResult r = core::recordLoss(recent, {kT0 + core::kWindowMs + 1, "k"});
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(1, (int)recent.size()); // the old one was pruned
}

TEST(GpuDeviceLossBreaker, TwoLossesOnDifferentProfilesSetNoFlag)
{
    std::vector<core::Loss> recent;
    ASSERT_FALSE(core::recordLoss(recent, {kT0, "gpuA;610.74;1920x804x14c"}).setSafeStart);
    const core::RecordResult r = core::recordLoss(recent, {kT0 + 1000, "gpuA;610.74;1920x1080x14c"});
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(2, (int)recent.size());
}

TEST(GpuDeviceLossBreaker, AtMostEightRecentLossesAreKept)
{
    std::vector<core::Loss> recent;
    for (int i = 0; i < 20; ++i) core::recordLoss(recent, {kT0 + i, "p" + std::to_string(i)});
    ASSERT_EQ((int)core::kMaxRecent, (int)recent.size());
    ASSERT_EQ(std::string("p12"), recent.front().key); // the newest eight
    ASSERT_EQ(std::string("p19"), recent.back().key);
}

// PLAYBACK-BACKEND-R5-A1-CARRY-1 (#962 adversary a25d662a:A9 = 115f56f4:A8 = 73f48105:A11): a stored entry stamped later than
// the present (a clock step back, a restored or hand-edited store) has a negative age. It is dropped, never counted, so one
// real loss sets no safe start.
TEST(GpuDeviceLossBreaker, AStoredLossLaterThanTheNewLossDoesNotCount)
{
    std::vector<core::Loss> recent = {{kT0 + 900000, "k"}};
    const core::RecordResult r = core::recordLoss(recent, {kT0, "k"});
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(1, (int)recent.size());
    ASSERT_EQ(kT0, recent[0].utcMs);
}

TEST(GpuDeviceLossBreaker, AFarFutureStoredLossDoesNotCountAndIsDropped)
{
    std::vector<core::Loss> recent = {{32503680000000LL, "k"}}; // the year 3000; parse accepts up to 18 digits
    const core::RecordResult r = core::recordLoss(recent, {kT0, "k"});
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(1, (int)recent.size());
    ASSERT_EQ(kT0, recent[0].utcMs);
}

// The 3-argument form: the present is the later of nowMs and the loss's time. A loss handled after its fault (a startup probe)
// still counts an entry stored in (loss, now]; one later than now is dropped. RED on the base: no such overload (no compile).
TEST(GpuDeviceLossBreaker, AStoredLossBetweenTheLossAndNowCountsAndOneAfterNowIsDropped)
{
    std::vector<core::Loss> recent = {{kT0 + 60000, "k"}};
    const core::RecordResult counted = core::recordLoss(recent, {kT0, "k"}, kT0 + 120000);
    ASSERT_EQ(2, counted.sameProfileInWindow);
    ASSERT_TRUE(counted.setSafeStart);
    ASSERT_EQ(2, (int)recent.size());

    recent = {{kT0 + 60000, "k"}};
    const core::RecordResult dropped = core::recordLoss(recent, {kT0, "k"}, kT0 + 30000);
    ASSERT_EQ(1, dropped.sameProfileInWindow);
    ASSERT_FALSE(dropped.setSafeStart);
    ASSERT_EQ(1, (int)recent.size());
    ASSERT_EQ(kT0, recent[0].utcMs);

    // A nowMs earlier than the loss never moves the present before it: an entry at the loss's own time still counts.
    recent = {{kT0, "k"}};
    ASSERT_TRUE(core::recordLoss(recent, {kT0, "k"}, kT0 - 5000).setSafeStart);
}

// Adversary 37b4ee7a:A5: two counted losses are within kWindowMs of each other on either side. An entry up to the present but
// more than kWindowMs after the loss is not counted; exactly kWindowMs after it still counts. Adversary 4ba63ef8:A2: the
// uncounted entry is a real loss (not later than the present), so it is kept.
TEST(GpuDeviceLossBreaker, AStoredLossMoreThanTheWindowAfterTheLossDoesNotCount)
{
    std::vector<core::Loss> recent = {{kT0 + core::kWindowMs + 1, "k"}};
    const core::RecordResult r = core::recordLoss(recent, {kT0, "k"}, kT0 + core::kWindowMs + 1);
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(2, (int)recent.size());

    recent = {{kT0 + core::kWindowMs, "k"}};
    ASSERT_TRUE(core::recordLoss(recent, {kT0, "k"}, kT0 + core::kWindowMs + 1).setSafeStart);
}

// Adversary 4ba63ef8:A2: a loss handled late on another profile keeps a real loss stored after it, and the next loss on that
// entry's profile within the window still counts it.
TEST(GpuDeviceLossBreaker, ALateLossOnAnotherProfileKeepsARealLossStoredAfterIt)
{
    const std::string nv = "NVIDIA GeForce RTX 3060;610.74;1920x1080x14c";
    std::vector<core::Loss> recent = {{kT0 + 610000, nv}};
    const core::RecordResult late = core::recordLoss(recent, {kT0, "unknown;unknown;unknown"}, kT0 + 611000);
    ASSERT_FALSE(late.setSafeStart);
    ASSERT_EQ(2, (int)recent.size());
    const core::RecordResult next = core::recordLoss(recent, {kT0 + 620000, nv}, kT0 + 620000);
    ASSERT_EQ(2, next.sameProfileInWindow);
    ASSERT_TRUE(next.setSafeStart);
}

// Adversary 4ba63ef8:A3 (and 37b4ee7a:A6): the window compares never overflow, whatever values the caller passes.
TEST(GpuDeviceLossBreaker, TheWindowComparesHoldAtTheExtremesOfTheTimestampRange)
{
    const long long kMax = std::numeric_limits<long long>::max();
    std::vector<core::Loss> recent = {{kMax, "k"}};   // later than the loss by 2^63 ms
    core::RecordResult r = core::recordLoss(recent, {-1, "k"}, kMax);
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);

    recent = {{-1, "k"}};   // earlier than the loss by 2^63 ms: pruned
    r = core::recordLoss(recent, {kMax, "k"}, kMax);
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(1, (int)recent.size());
}

// r2 (adversary 99c885e3:A1, A7): the handler's fault-time check, core::lossTimeFor(fault, clock). A fault within kWindowMs
// before the clock reading keeps its time; one at or after the reading, or more than kWindowMs before it, counts at the reading.
// The compiler evaluates these, and it rejects a signed overflow in a constant expression: `clock - kWindowMs` at the bottom of
// the range (the old check) does not compile here. RED on 99c885e3: no core::lossTimeFor (no compile).
namespace
{
constexpr long long kLlMin = std::numeric_limits<long long>::min();
constexpr long long kLlMax = std::numeric_limits<long long>::max();
static_assert(core::lossTimeFor(kT0, kLlMin) == kLlMin, "a clock at the bottom of the range");
static_assert(core::lossTimeFor(kLlMin, kLlMax) == kLlMax, "2^64 - 1 ms apart");
static_assert(core::lossTimeFor(kLlMax - 1, kLlMax) == kLlMax - 1, "1 ms before the top of the range");
static_assert(core::lossTimeFor(kLlMin, kLlMin + 1) == kLlMin, "1 ms after the bottom of the range");
static_assert(core::lossTimeFor(kLlMax, kLlMin) == kLlMin, "a fault at the top, a clock at the bottom");

__extension__ typedef __int128 Wide;

// The exact oracle: the 128-bit difference never overflows.
long long lossTimeOracle(long long fault, long long clock)
{
    const Wide d = static_cast<Wide>(clock) - static_cast<Wide>(fault);
    return d >= 1 && d <= core::kWindowMs ? fault : clock;
}
} // namespace

TEST(GpuDeviceLossBreaker, TheFaultTimeIsKeptOnlyWithinTheWindowBeforeTheClock)
{
    ASSERT_EQ(kT0, core::lossTimeFor(kT0, kT0 + core::kWindowMs));            // the 99c885e3:A1 reading before the store
    ASSERT_EQ(kT0 + 600001, core::lossTimeFor(kT0, kT0 + 600001));           // one past the window counts at the reading
    ASSERT_EQ(kT0, core::lossTimeFor(kT0, kT0 + 1));
    ASSERT_EQ(kT0, core::lossTimeFor(kT0, kT0));                             // at the reading: the reading (the same time)
    ASSERT_EQ(kT0, core::lossTimeFor(kT0 + 1, kT0));                         // ahead of the reading: not a time yet
    ASSERT_EQ(kT0, core::lossTimeFor(0, kT0));                               // no fault time given
    ASSERT_EQ(kLlMin, core::lossTimeFor(kT0, kLlMin));

    // Property against the exact oracle: the range's edges and the window's edges, crossed with each other and with offsets
    // around them, and pseudo-random 64-bit pairs.
    std::vector<long long> anchors = {kLlMin, kLlMin + 1, -core::kWindowMs - 1, -1, 0, 1, core::kWindowMs, core::kWindowMs + 1,
                                      kT0, kLlMax - core::kWindowMs - 1, kLlMax - 1, kLlMax};
    int checked = 0;
    for (const long long fault : anchors)
    {
        for (const long long clock : anchors)
        {
            ASSERT_EQ(lossTimeOracle(fault, clock), core::lossTimeFor(fault, clock));
            ++checked;
        }
        for (const long long d : {-2LL, -1LL, 0LL, 1LL, 2LL, core::kWindowMs - 1, core::kWindowMs, core::kWindowMs + 1})
        {
            const long long clock = static_cast<long long>(static_cast<unsigned long long>(fault) + static_cast<unsigned long long>(d));
            ASSERT_EQ(lossTimeOracle(fault, clock), core::lossTimeFor(fault, clock));
            ++checked;
        }
    }
    unsigned long long x = 0x9E3779B97F4A7C15ULL;
    const auto next = [&x]() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    for (int i = 0; i < 20000; ++i)
    {
        const long long fault = static_cast<long long>(next());
        const long long clock = (i & 1) ? static_cast<long long>(next())
                                        : static_cast<long long>(static_cast<unsigned long long>(fault)
                                                                 + next() % static_cast<unsigned long long>(2 * core::kWindowMs + 5)
                                                                 - 2);
        ASSERT_EQ(lossTimeOracle(fault, clock), core::lossTimeFor(fault, clock));
        ++checked;
    }
    ASSERT_EQ(12 * 12 + 12 * 8 + 20000, checked);
}

// r2 (adversary d6aac082:A1): the handler's form drops every stored entry later than nowMs whatever the loss's own time. After a
// clock step back the loss (checked against an earlier reading) is later than nowMs; it keeps its time and lifts no bound.
// RED on d6aac082: no core::recordHandledLoss (no compile); the pipeline rows show the handler's behaviour.
TEST(GpuDeviceLossBreaker, TheHandlersFormDropsEveryStoredLossLaterThanItsClock)
{
    std::vector<core::Loss> recent = {{kT0 + 4000, "k"}};
    core::RecordResult r = core::recordHandledLoss(recent, {kT0 + 4500, "k"}, kT0 + 2000);
    ASSERT_EQ(1, r.sameProfileInWindow);
    ASSERT_FALSE(r.setSafeStart);
    ASSERT_EQ(1, (int)recent.size());
    ASSERT_EQ(kT0 + 4500, recent[0].utcMs);

    recent = {{kT0 + 2000, "k"}};   // at the clock: counts
    ASSERT_TRUE(core::recordHandledLoss(recent, {kT0 + 4500, "k"}, kT0 + 2000).setSafeStart);

    // Differential against an exact oracle: up to six stored entries (under the kMaxRecent cap) around a loss and a clock drawn
    // across the window's edges. An entry counts when it is on the loss's profile, not later than the clock, and within
    // kWindowMs of the loss on either side (128-bit differences); the result is the 2-argument count with nothing later kept.
    unsigned long long x = 0xD1B54A32D192ED03ULL;
    const auto next = [&x]() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    const long long offsets[] = {-core::kWindowMs - 1, -core::kWindowMs, -1, 0, 1, core::kWindowMs, core::kWindowMs + 1, -4000,
                                 2500, 300000};
    int checked = 0;
    for (int i = 0; i < 20000; ++i)
    {
        const long long lossMs = kT0 + static_cast<long long>(next() % 5000);
        const long long nowMs = lossMs + offsets[next() % 10];
        std::vector<core::Loss> stored;
        const int n = static_cast<int>(next() % 7);
        for (int j = 0; j < n; ++j)
            stored.push_back({lossMs + offsets[next() % 10] + static_cast<long long>(next() % 3) - 1, (next() & 1) ? "k" : "p"});
        int want = 1;
        for (const core::Loss & e : stored)
        {
            const Wide d = static_cast<Wide>(e.utcMs) - static_cast<Wide>(lossMs);
            if (e.key == "k" && e.utcMs <= nowMs && d >= -core::kWindowMs && d <= core::kWindowMs) ++want;
        }
        std::vector<core::Loss> recent = stored;
        const core::RecordResult got = core::recordHandledLoss(recent, {lossMs, "k"}, nowMs);
        ASSERT_EQ(want, got.sameProfileInWindow);
        ASSERT_EQ(want >= core::kThreshold, got.setSafeStart);
        for (const core::Loss & e : recent) ASSERT_TRUE(e.utcMs <= nowMs || (e.utcMs == lossMs && e.key == "k"));
        ++checked;
    }
    ASSERT_EQ(20000, checked);
}

// r2 (adversary 30ef1b44:A1 = 99c885e3:A3): the count comes before the kMaxRecent cap. The 30ef1b44:A1 input: the loss keeps its
// fault time T (first reading T+599999, after the store T+600001), so the T-1 row stays in its window; with the K repeat stored
// first and six other profiles after, nine entries reach the cap. Counted after the cap, the K repeat was already evicted and the
// loss counted one. RED on 30ef1b44: sameProfileInWindow 1. r3 (adversary 27c55f81:A2): the cap itself is the base's, by stored
// position (the first stored entries go, the new loss is always kept), so what is stored has no delta from the base.
TEST(GpuDeviceLossBreaker, TheCapNeverEvictsARepeatBeforeItIsCountedAndEvictsByStoredPosition)
{
    const std::string k = "NVIDIA GeForce RTX 3060;610.74;1920x1080x14u";
    std::vector<core::Loss> recent = {{kT0 + 100, k}, {kT0 - 1, "unknown;unknown;unknown"}};
    for (int i = 0; i < 6; ++i)
        recent.push_back({kT0 + 200 + 100 * i, "NVIDIA GeForce RTX 3060;610.74;" + std::to_string(1280 + i) + "x720x14u"});
    const core::RecordResult r = core::recordHandledLoss(recent, {kT0, k}, kT0 + 600001);
    ASSERT_EQ(2, r.sameProfileInWindow);
    ASSERT_TRUE(r.setSafeStart);
    ASSERT_EQ((int)core::kMaxRecent, (int)recent.size());
    ASSERT_EQ(kT0 - 1, recent.front().utcMs);     // the first stored entry, the counted K repeat, went (as in the base)
    ASSERT_EQ(std::string("unknown;unknown;unknown"), recent.front().key);
    ASSERT_EQ(kT0, recent.back().utcMs);          // the new loss is always kept
    for (const core::Loss & e : recent) ASSERT_TRUE(e.utcMs != kT0 + 100);

    // An older entry stored after newer ones: still counted (before the cap), and the first stored entry is the one dropped.
    recent.clear();
    for (int i = 0; i < 7; ++i) recent.push_back({kT0 + 500 + 100 * i, "p" + std::to_string(i)});
    recent.push_back({kT0 - 100, "k"});
    const core::RecordResult late = core::recordLoss(recent, {kT0, "k"}, kT0 + 2000);
    ASSERT_EQ(2, late.sameProfileInWindow);
    ASSERT_TRUE(late.setSafeStart);
    ASSERT_EQ((int)core::kMaxRecent, (int)recent.size());
    ASSERT_EQ(std::string("p1"), recent.front().key);
    ASSERT_EQ(kT0 - 100, recent[recent.size() - 2].utcMs);
    ASSERT_EQ(std::string("k"), recent.back().key);
    ASSERT_EQ(kT0, recent.back().utcMs);

    // A loss older than every stored entry is still kept (and counted once).
    recent.clear();
    for (int i = 0; i < 8; ++i) recent.push_back({kT0 + 100 + i, "p" + std::to_string(i)});
    const core::RecordResult oldest = core::recordLoss(recent, {kT0, "k"}, kT0 + 1000);
    ASSERT_EQ(1, oldest.sameProfileInWindow);
    ASSERT_EQ((int)core::kMaxRecent, (int)recent.size());
    ASSERT_EQ(std::string("p1"), recent.front().key);
    ASSERT_EQ(kT0, recent.back().utcMs);
}

// r3 (adversary 27c55f81:A2): the cap evicts by stored position, as the base did. The 27c55f81:A2 input: eight rows in stored
// order (615000/P0, 610000/K, 620000/P1 .. 645000/P6 ms past T), a distinct-profile loss at T (first reading T+599999) handled at
// T+660000, so nine entries reach the cap; then a K loss at T+660010 handled at T+660011. The cap drops P0, the first stored, and
// keeps K, which the next K loss counts. A cap by time dropped K (the oldest) and the next K loss counted one. RED on 27c55f81.
TEST(GpuDeviceLossBreaker, TheCapEvictsByStoredPositionSoALaterRepeatStillCountsAnOlderStoredLoss)
{
    std::vector<core::Loss> recent = {{kT0 + 615000, "P0"}, {kT0 + 610000, "K"}};
    for (int i = 1; i <= 6; ++i) recent.push_back({kT0 + 615000 + 5000 * i, "P" + std::to_string(i)});
    const core::RecordResult first = core::recordHandledLoss(recent, {core::lossTimeFor(kT0, kT0 + 599999), "Q"}, kT0 + 660000);
    ASSERT_EQ(1, first.sameProfileInWindow);
    ASSERT_FALSE(first.setSafeStart);
    ASSERT_EQ((int)core::kMaxRecent, (int)recent.size());
    ASSERT_EQ(std::string("K"), recent.front().key);   // P0, the first stored, went
    ASSERT_EQ(kT0 + 610000, recent.front().utcMs);
    ASSERT_EQ(std::string("Q"), recent.back().key);
    ASSERT_EQ(kT0, recent.back().utcMs);
    const core::RecordResult next =
        core::recordHandledLoss(recent, {core::lossTimeFor(kT0 + 660010, kT0 + 660011), "K"}, kT0 + 660011);
    ASSERT_EQ(2, next.sameProfileInWindow);
    ASSERT_TRUE(next.setSafeStart);
}

// r3 (adversary 27c55f81:A2, 30ef1b44:A1; FIX-ROUND-CLASS-SWEEP-1 item 4): differential against an exact oracle of the ruled
// contract, over generated inputs that reach the cap. Up to twelve stored entries around a loss and a clock drawn across the
// window's edges, through the handler's form and the 3-argument form. The oracle (128-bit differences): the handler's form drops
// every entry later than the clock; both drop entries later than the present (the later of the clock and the loss) or more than
// kWindowMs before the loss; the loss is appended; the count is every entry on the loss's profile within kWindowMs of it on either
// side, taken BEFORE the cap; the cap then erases the first stored entries until kMaxRecent remain (the base's positional cap).
TEST(GpuDeviceLossBreaker, TheCountComesBeforeAPositionalCapAgainstAnExactOracle)
{
    unsigned long long x = 0x2545F4914F6CDD1DULL;
    const auto next = [&x]() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    const long long offsets[] = {-core::kWindowMs - 1, -core::kWindowMs, -1, 0, 1, core::kWindowMs, core::kWindowMs + 1, -4000,
                                 2500, 300000, -300000, 60000};
    int checked = 0, capped = 0;
    for (int i = 0; i < 20000; ++i)
    {
        const bool handler = (i & 1) == 0;
        const long long lossMs = kT0 + static_cast<long long>(next() % 5000);
        const long long nowMs = lossMs + offsets[next() % 12];
        std::vector<core::Loss> stored;
        const int n = static_cast<int>((i % 4 == 3) ? next() % 13 : 8 + next() % 5);   // mostly at or past the cap
        for (int j = 0; j < n; ++j)
            stored.push_back({lossMs + offsets[next() % 12] + static_cast<long long>(next() % 3) - 1,
                              (next() % 3 == 0) ? "k" : "p" + std::to_string(j)});
        const long long present = handler ? nowMs : (nowMs > lossMs ? nowMs : lossMs);
        std::vector<core::Loss> want;
        for (const core::Loss & e : stored)
        {
            const Wide d = static_cast<Wide>(e.utcMs) - static_cast<Wide>(lossMs);
            if (e.utcMs <= present && d >= -core::kWindowMs) want.push_back(e);
        }
        want.push_back({lossMs, "k"});
        int wantCount = 0;
        for (const core::Loss & e : want)
        {
            const Wide d = static_cast<Wide>(e.utcMs) - static_cast<Wide>(lossMs);
            if (e.key == "k" && d >= -core::kWindowMs && d <= core::kWindowMs) ++wantCount;
        }
        if (want.size() > core::kMaxRecent)
        {
            want.erase(want.begin(), want.end() - static_cast<std::ptrdiff_t>(core::kMaxRecent));
            ++capped;
        }
        std::vector<core::Loss> recent = stored;
        const core::RecordResult got = handler ? core::recordHandledLoss(recent, {lossMs, "k"}, nowMs)
                                               : core::recordLoss(recent, {lossMs, "k"}, nowMs);
        ASSERT_EQ(wantCount, got.sameProfileInWindow);
        ASSERT_EQ(wantCount >= core::kThreshold, got.setSafeStart);
        ASSERT_EQ((int)want.size(), (int)recent.size());
        for (std::size_t j = 0; j < want.size(); ++j)
        {
            ASSERT_EQ(want[j].utcMs, recent[j].utcMs);
            ASSERT_EQ(want[j].key, recent[j].key);
        }
        ++checked;
    }
    ASSERT_EQ(20000, checked);
    ASSERT_TRUE(capped > 100);
}

// r4 (sol r3c B1; class sweep): a loss that is a row of the history is recorded exactly as a copy of that row. Every form
// (the handler's, the 3-argument and the 2-argument) over generated histories of up to twelve rows, at and past the cap, with
// the loss taken from each row in turn and a clock drawn across the window's edges: the aliased call and the call with a copy
// give the same count, the same safe-start decision and the same stored list. Before r4 the handler's form pruned first and read
// the moved or erased row (sol's input: recent={{T,K},{T-1,P}}, loss recent[0], clock T-1 stored P,P and set the safe start).
TEST(GpuDeviceLossBreaker, ALossThatIsARowOfTheHistoryIsRecordedAsACopyOfThatRow)
{
    unsigned long long x = 0x9E3779B97F4A7C15ULL;
    const auto next = [&x]() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return x;
    };
    const long long offsets[] = {-core::kWindowMs - 1, -core::kWindowMs, -1, 0, 1, core::kWindowMs, core::kWindowMs + 1, -4000,
                                 2500, 300000, -300000, 60000};
    int checked = 0, pruned = 0;
    for (int i = 0; i < 6000; ++i)
    {
        const int form = i % 3;   // 0 handler, 1 three-argument, 2 two-argument
        const long long base = kT0 + static_cast<long long>(next() % 5000);
        std::vector<core::Loss> stored;
        const int n = 1 + static_cast<int>(next() % 12);
        for (int j = 0; j < n; ++j)
            stored.push_back({base + offsets[next() % 12] + static_cast<long long>(next() % 3) - 1,
                              (next() % 3 == 0) ? "k" : "p" + std::to_string(next() % 3)});
        const long long nowMs = base + offsets[next() % 12];
        for (int j = 0; j < n; ++j)
        {
            std::vector<core::Loss> aliased = stored;
            std::vector<core::Loss> copied = stored;
            const core::Loss copy = stored[j];
            core::RecordResult a, c;
            if (form == 0)
            {
                a = core::recordHandledLoss(aliased, aliased[j], nowMs);
                c = core::recordHandledLoss(copied, copy, nowMs);
            }
            else if (form == 1)
            {
                a = core::recordLoss(aliased, aliased[j], nowMs);
                c = core::recordLoss(copied, copy, nowMs);
            }
            else
            {
                a = core::recordLoss(aliased, aliased[j]);
                c = core::recordLoss(copied, copy);
            }
            ASSERT_EQ(c.sameProfileInWindow, a.sameProfileInWindow);
            ASSERT_EQ(c.setSafeStart, a.setSafeStart);
            ASSERT_EQ((int)copied.size(), (int)aliased.size());
            for (std::size_t m = 0; m < copied.size(); ++m)
            {
                ASSERT_EQ(copied[m].utcMs, aliased[m].utcMs);
                ASSERT_EQ(copied[m].key, aliased[m].key);
            }
            ASSERT_EQ(copy.utcMs, aliased.back().utcMs);   // the supplied loss is the one appended
            ASSERT_EQ(copy.key, aliased.back().key);
            if (form == 0 && copy.utcMs > nowMs) ++pruned;   // the supplied row itself is one the handler's prune drops
            ++checked;
        }
    }
    ASSERT_TRUE(checked > 6000);
    ASSERT_TRUE(pruned > 100);
}

TEST(GpuDeviceLossBreaker, SerializeParseRoundTrip)
{
    const core::Loss in{kT0, "NVIDIA|PCIe;610.74;1920x804x14c"};
    const std::string text = core::serialize(in);
    ASSERT_EQ(std::string("1760000000000|NVIDIA|PCIe;610.74;1920x804x14c"), text);
    core::Loss out;
    ASSERT_TRUE(core::parse(text, &out));
    ASSERT_EQ(in.utcMs, out.utcMs);
    ASSERT_EQ(in.key, out.key);
    for (const char * bad : {"", "|k", "123|", "12a|k", "nokey"})
        ASSERT_FALSE(core::parse(bad, &out));
}

TEST(GpuDeviceLossBreaker, IdentityChangedRule)
{
    ASSERT_FALSE(core::identityChanged("RTX 3060", "610.74", "RTX 3060", "610.74"));
    ASSERT_TRUE(core::identityChanged("RTX 3060", "610.74", "RTX 3060", "611.02")); // driver update
    ASSERT_TRUE(core::identityChanged("RTX 3060", "610.74", "RTX 4090", "610.74")); // another GPU
    // An unknown current identity (GL not initialised yet) is never a change.
    ASSERT_FALSE(core::identityChanged("RTX 3060", "610.74", "", "610.74"));
    ASSERT_FALSE(core::identityChanged("RTX 3060", "610.74", "RTX 4090", ""));
    ASSERT_FALSE(core::identityChanged("RTX 3060", "610.74", "", ""));
    // PLAYBACK-BACKEND-SETTING-UI-1 r5 (key3 B2 on 612be3b6): nor is an unknown stored one, whichever half is blank.
    ASSERT_FALSE(core::identityChanged("", "", "RTX 3060", "610.74"));
    ASSERT_FALSE(core::identityChanged("", "610.74", "RTX 3060", "611.02"));
    ASSERT_FALSE(core::identityChanged("RTX 3060", "", "RTX 4090", "611.02"));
    ASSERT_FALSE(core::identityChanged(" ", "\t", "RTX 3060", "610.74"));
}

// r5: the card's name as GL stores it and as the display adapter reports it are one card.
TEST(GpuDeviceLossBreaker, OneCardHasOneKeyWhicheverSourceNamesIt)
{
    for (const char * name : {"NVIDIA GeForce RTX 3060|PCIe|SSE2", "NVIDIA GeForce RTX 3060/PCIe/SSE2", "NVIDIA GeForce RTX 3060",
                              "GeForce RTX 3060|PCIe|SSE2", "  nvidia  GeForce RTX 3060 "})
        ASSERT_EQ(std::string("geforce rtx 3060"), core::rendererKey(name));
    ASSERT_TRUE(core::rendererKey("NVIDIA GeForce RTX 3060 Ti") != core::rendererKey("NVIDIA GeForce RTX 3060"));
    ASSERT_TRUE(core::rendererKey("NVIDIA GeForce RTX 3060 Laptop GPU") != core::rendererKey("NVIDIA GeForce RTX 3060"));
    for (const char * blank : {"", " ", "\t", "|PCIe|SSE2"}) ASSERT_EQ(std::string(), core::rendererKey(blank));
    // r5 adversary A2 (f07073ab): any run of spaces and control characters is blank, so a record of only those is unknown.
    for (int c = 1; c < 128; ++c)
    {
        const std::string name(2, static_cast<char>(c));
        const bool blank = c <= 0x20 || c == 0x7f || c == '|' || c == '/';
        ASSERT_EQ(blank, core::rendererKey(name).empty());
        // r6 adversary A1: a name is known only with an ASCII letter, so "--" or "!!" is unknown too; r7b (adversary A3 on
        // 5762235b): so is "11", only a number.
        const bool namesACard = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        ASSERT_EQ(namesACard, core::identityChanged(name, "610.74", "RTX 3060", "610.74"));
    }
    ASSERT_FALSE(core::identityChanged("\r\n", "610.74", "NVIDIA GeForce RTX 3060", "610.74"));
}

// r6 adversary A1 (7379e8d6): a stored name of only code points that print nothing is unknown. The settings store returns
// the name as UTF-8, so U+0085 arrives as C2 85, which the r5 byte rule read as a card. The oracle is Qt's own Unicode
// table (QChar::category) over every code point, not the rule's list: Cc, Zs, Zl, Zp and Cf are blank.
TEST(GpuDeviceLossBreaker, ACodePointThatPrintsNothingIsBlankAgainstTheUnicodeTable)
{
    const std::string plain = core::rendererKey("NVIDIA GeForce RTX 3060");
    ASSERT_EQ(std::string("geforce rtx 3060"), plain);
    int blanks = 0;
    for (char32_t cp = 1; cp <= 0x10FFFF; ++cp)
    {
        if (cp >= 0xD800 && cp <= 0xDFFF) continue;
        const QChar::Category cat = QChar::category(cp);
        const bool oracleBlank = cat == QChar::Separator_Space || cat == QChar::Separator_Line || cat == QChar::Separator_Paragraph
            || cat == QChar::Other_Control || cat == QChar::Other_Format;
        const bool asciiAlnum = (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z') || (cp >= U'0' && cp <= U'9');
        if (!oracleBlank && !asciiAlnum && cp > 0x7F && (cp % 97) != 0) continue;   // (a sample of the rest keeps it fast)
        const std::string one = QString::fromUcs4(&cp, 1).toStdString();
        const std::string tag = "U+" + QString::number(static_cast<uint>(cp), 16).toStdString();   // names the code point on a failure
        // A name of one code point twice is a card only when that code point is an ASCII letter (r7b A3: a digit twice is a
        // number, no card).
        const bool asciiLetter = (cp >= U'a' && cp <= U'z') || (cp >= U'A' && cp <= U'Z');
        ASSERT_EQ(tag + (asciiLetter ? " changed" : " kept"),
                  tag + (core::identityChanged(one + one, "610.74", "NVIDIA GeForce RTX 3060", "610.74") ? " changed" : " kept"));
        if (!oracleBlank) continue;
        ++blanks;
        ASSERT_EQ(tag + " key=", tag + " key=" + core::rendererKey(one + one));
        // ...and next to a space or at either end it changes nothing: the same card, so the flag stays.
        ASSERT_EQ(tag + " key=" + plain, tag + " key=" + core::rendererKey(one + "NVIDIA " + one + "GeForce RTX" + one + " 3060" + one));
    }
    ASSERT_TRUE(blanks > 200);
    // The adversary's input and its two named siblings, as QSettings hands them back.
    for (const char32_t cp : {U'\u0085', U'\u009F', U' ', U' ', U'﻿', U'　'})
        ASSERT_FALSE(core::identityChanged(QString::fromUcs4(&cp, 1).toStdString(), "610.74", "NVIDIA GeForce RTX 3060", "610.74"));
    // A byte that is not UTF-8 (a stray continuation, a cut-off lead, an overlong NUL, a surrogate, past U+10FFFF) is blank.
    for (const char * bad : {"\x85", "\xC2", "\xC0\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xE2\x80"})
    {
        ASSERT_EQ(std::string(), core::rendererKey(bad));
        ASSERT_FALSE(core::identityChanged(bad, "610.74", "NVIDIA GeForce RTX 3060", "610.74"));
    }
    // A name with no ASCII letter or digit ("éé") is unknown.
    ASSERT_FALSE(core::identityChanged("\xC3\xA9\xC3\xA9", "610.74", "NVIDIA GeForce RTX 3060", "610.74"));
}

// r5: the driver-version reader against an independent oracle (a regular expression) over generated text.
TEST(GpuDeviceLossBreaker, NvidiaDriverFormAgreesWithAnOracleOverGeneratedText)
{
    const QRegularExpression oracle(QStringLiteral("\\A[0-9]{3,}(\\.[0-9]+)+\\z"));
    const char alphabet[] = {'0', '7', '.', ' ', '-', 'x'};
    const int n = static_cast<int>(sizeof(alphabet));
    int accepted = 0;
    int total = 1;
    for (int length = 0; length <= 7; ++length, total *= n)
    {
        for (int code = 0; code < total; ++code)
        {
            std::string text;
            for (int i = 0, rest = code; i < length; ++i, rest /= n) text.push_back(alphabet[rest % n]);
            const bool expected = oracle.match(QString::fromStdString(text)).hasMatch();
            if (expected != core::isNvidiaDriver(text)) ASSERT_EQ(std::string("agrees"), "differs on [" + text + "]");
            if (expected) ++accepted;
        }
    }
    ASSERT_TRUE(accepted > 100);
    for (const char * other : {"4.6.0 - Build 31.0.101.4502", "1.1.0", "4.5 (Compatibility Profile) Mesa 23.1", "unknown"})
        ASSERT_FALSE(core::isNvidiaDriver(other));
    ASSERT_TRUE(core::isNvidiaDriver("550.54.14"));
}

// r5: Windows' display-driver version to NVIDIA's own, over every version it can spell, against the text rule: the last
// five digits of "<build><revision, four digits>", a dot before the last two.
TEST(GpuDeviceLossBreaker, NvidiaDriverFromWindowsVersionAgreesWithTheTextRule)
{
    for (unsigned int build = 0; build < 40; ++build)
    {
        for (unsigned int revision = 0; revision <= 9999; ++revision)
        {
            const QString digits =
                (QString::number(build) + QString::number(revision).rightJustified(4, QLatin1Char('0'))).right(5);
            const std::string text = (digits.left(3) + QLatin1Char('.') + digits.right(2)).toStdString();
            const std::string expected = digits.at(0) == QLatin1Char('0') ? std::string() : text;
            const std::string actual = core::nvidiaDriverFromWindowsVersion(build, revision);
            if (expected != actual) ASSERT_EQ(expected, actual);
        }
    }
    ASSERT_EQ(std::string("610.74"), core::nvidiaDriverFromWindowsVersion(16, 1074)); // 32.0.16.1074
    ASSERT_EQ(std::string("611.02"), core::nvidiaDriverFromWindowsVersion(16, 1102));
    ASSERT_EQ(std::string(), core::nvidiaDriverFromWindowsVersion(16, 10000));
    ASSERT_EQ(std::string(), core::nvidiaDriverFromWindowsVersion(0, 0));
}

TEST(GpuDeviceLossBreaker, CheckIdentityKeepsRecordsOrClears)
{
    using Id = core::GpuIdentity;
    using V = core::IdentityVerdict;
    const Id stored = {"NVIDIA GeForce RTX 3060|PCIe|SSE2", "610.74"};
    const Id same = {"NVIDIA GeForce RTX 3060", "610.74"};
    const Id updated = {"NVIDIA GeForce RTX 3060", "611.02"};
    const Id swapped = {"NVIDIA GeForce RTX 4090", "610.74"};
    const Id intel = {"Intel(R) UHD Graphics 770", "4.6.0 - Build 31.0.101.4502"};
    const Id software = {"GDI Generic", "1.1.0"};
    const Id blank = {"", ""};

    ASSERT_TRUE(core::checkIdentity(stored, {}, blank).verdict == V::Keep); // nothing could be read
    ASSERT_TRUE(core::checkIdentity(stored, {blank}, blank).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {same}, blank).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {}, same).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {updated}, blank).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(stored, {}, updated).verdict == V::Changed);   // GL shows the stored card's new driver
    ASSERT_TRUE(core::checkIdentity(stored, {swapped}, blank).verdict == V::Changed);   // a card read without the stored card
    ASSERT_TRUE(core::checkIdentity(stored, {swapped}, swapped).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(stored, {swapped, same}, blank).verdict == V::Keep); // a second card was added
    ASSERT_TRUE(core::checkIdentity(stored, {swapped, same}, swapped).verdict == V::Keep);
    // r7 (r6 pass-3 A1): an empty card read with GL on another card says nothing about the stored card.
    ASSERT_TRUE(core::checkIdentity(stored, {}, swapped).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {blank, intel}, swapped).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {}, intel).verdict == V::Keep);        // the GL surface is on another vendor's GPU
    ASSERT_TRUE(core::checkIdentity(stored, {}, software).verdict == V::Keep);     // a remote session: no usable card seen
    ASSERT_TRUE(core::checkIdentity(stored, {same}, intel).verdict == V::Keep);
    // r7b (adversary A2 on 5762235b): the startup card read shows the stored card at its driver and GL, later, at another:
    // the driver changed in between, so the flag clears, whichever source shows the new driver.
    ASSERT_TRUE(core::checkIdentity(stored, {same}, updated).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(stored, {updated}, same).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(stored, {same, updated}, blank).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(stored, {swapped, same}, updated).verdict == V::Changed);

    for (const Id & unknown : {blank, Id{"", "610.74"}, Id{"NVIDIA GeForce RTX 3060", ""}, Id{" ", " "}, intel, software})
    {
        ASSERT_TRUE(core::checkIdentity(unknown, {blank}, intel).verdict == V::Keep); // still unknown: nothing to record
        for (const core::IdentityCheck & check :
             {core::checkIdentity(unknown, {intel, updated}, swapped), core::checkIdentity(unknown, {}, updated)})
        {
            ASSERT_TRUE(check.verdict == V::Record);
            ASSERT_EQ(updated.renderer, check.record.renderer);   // the card read first, then GL
            ASSERT_EQ(updated.driver, check.record.driver);
        }
    }
}

// r7 (r6 pass-3 A1 on f2de3792): the rule over every generated card read (0 to 3 entries from a pool, in every order) and GL
// identity, against stored identities, checked against properties stated without the rule's own code: an empty or unusable
// card read never makes another card's GL identity a change; the stored card at its driver anywhere keeps the flag; the
// stored card at another driver clears it; a working read without the stored card clears it; order never matters.
TEST(GpuDeviceLossBreaker, CheckIdentityPropertiesOverGeneratedReads)
{
    using Id = core::GpuIdentity;
    using V = core::IdentityVerdict;
    const std::vector<Id> pool = {
        {"NVIDIA GeForce RTX 3060", "610.74"},           {"NVIDIA GeForce RTX 3060|PCIe|SSE2", "611.02"},
        {"NVIDIA GeForce RTX 4090|PCIe|SSE2", "610.74"}, {"NVIDIA GeForce RTX 4090", "611.02"},
        {"Intel(R) UHD Graphics 770", "4.6.0 - Build 31.0.101.4502"}, {"", ""}};
    // The usable entries of the pool, by hand: which card (0 = 3060, 1 = 4090, -1 = none) and which driver.
    const int cardOf[] = {0, 0, 1, 1, -1, -1};
    const std::vector<Id> storedPool = {{"NVIDIA GeForce RTX 3060|PCIe|SSE2", "610.74"}, {"NVIDIA GeForce RTX 4090", "611.02"}};
    const int storedCard[] = {0, 1};
    const int n = static_cast<int>(pool.size());
    int cases = 0;
    int glOnlyOtherCard = 0;
    for (std::size_t s = 0; s < storedPool.size(); ++s)
    {
        const Id & stored = storedPool[s];
        for (int length = 0; length <= 3; ++length)
        {
            int total = 1;
            for (int i = 0; i < length; ++i) total *= n;
            for (int code = 0; code < total; ++code)
            {
                std::vector<int> picks;
                for (int i = 0, rest = code; i < length; ++i, rest /= n) picks.push_back(rest % n);
                std::vector<Id> cards;
                for (const int p : picks) cards.push_back(pool[p]);
                for (int g = 0; g < n; ++g)
                {
                    ++cases;
                    const V got = core::checkIdentity(stored, cards, pool[g]).verdict;
                    bool readWorked = false, sameCardSameDriver = false, sameCardOtherDriver = false;
                    for (const int p : picks)
                    {
                        if (cardOf[p] < 0) continue;
                        readWorked = true;
                        if (cardOf[p] == storedCard[s]) (pool[p].driver == stored.driver ? sameCardSameDriver : sameCardOtherDriver) = true;
                    }
                    if (cardOf[g] == storedCard[s]) (pool[g].driver == stored.driver ? sameCardSameDriver : sameCardOtherDriver) = true;
                    const std::string tag = "stored=" + std::to_string(s) + " gl=" + std::to_string(g) + " cards=" + std::to_string(code)
                        + "/" + std::to_string(length);
                    // r7b (adversary A2 on 5762235b): the stored card at another driver in either source outranks a read of
                    // it at the stored driver.
                    V want = V::Keep;
                    if (sameCardOtherDriver) want = V::Changed;
                    else if (sameCardSameDriver) want = V::Keep;
                    else if (readWorked) want = V::Changed;
                    ASSERT_EQ(tag + (want == V::Changed ? " changed" : " kept"), tag + (got == V::Changed ? " changed" : got == V::Keep ? " kept" : " record"));
                    if (!readWorked && cardOf[g] >= 0 && cardOf[g] != storedCard[s])
                    {
                        ++glOnlyOtherCard;
                        ASSERT_TRUE(got == V::Keep);   // the adversary's input and its family
                    }
                    std::vector<Id> reversed(cards.rbegin(), cards.rend());
                    ASSERT_TRUE(core::checkIdentity(stored, reversed, pool[g]).verdict == got);
                }
            }
        }
    }
    ASSERT_TRUE(cases > 3000);
    ASSERT_TRUE(glOnlyOtherCard > 10);
}

// r7b (adversary A3 on 5762235b): a stored name that is only the vendor's (NVIDIA and then U+00A0 and U+200B, NVIDIA,
// NVIDIA/PCIe/SSE2) or only a number (a QVariant 1 reads back as "1") names no card: unknown, so a card read without it is
// no change. Then names generated from tokens joined by one blank gap, against an oracle stated over the tokens, not the
// rule's code: a name names a card exactly when a model token ("RTX") comes before any bus suffix.
TEST(GpuDeviceLossBreaker, AStoredNameOfOnlyTheVendorOrANumberNamesNoCard)
{
    for (const char * name : {"NVIDIA\xC2\xA0\xE2\x80\x8B", "NVIDIA", "NVIDIA/PCIe/SSE2", "NVIDIA|PCIe|SSE2", "1", "3060", "nvidia nvidia"})
        ASSERT_EQ(std::string(name) + " kept",
                  std::string(name) + (core::identityChanged(name, "610.74", "NVIDIA GeForce RTX 3060", "610.74") ? " changed" : " kept"));
    const std::vector<std::string> tokens = {"NVIDIA", "nvidia", "1", "3060", "RTX", "/PCIe/SSE2", "|PCIe|SSE2"};
    const int kModel = 4;
    const int kFirstSuffix = 5;
    const std::vector<std::string> gaps = {" ", "\xC2\xA0", "\xE2\x80\x8B", "\t"};
    const int n = static_cast<int>(tokens.size());
    int cases = 0;
    int cards = 0;
    for (int length = 1, total = n; length <= 4; ++length, total *= n)
    {
        for (int code = 0; code < total; ++code)
        {
            for (std::size_t gap = 0; gap < gaps.size(); ++gap)
            {
                std::string name;
                bool oracle = false;
                bool suffixSeen = false;
                for (int i = 0, rest = code; i < length; ++i, rest /= n)
                {
                    const int t = rest % n;
                    if (i > 0) name += gaps[gap];
                    name += tokens[t];
                    if (t >= kFirstSuffix) suffixSeen = true;
                    if (t == kModel && !suffixSeen) oracle = true;
                }
                ++cases;
                if (oracle) ++cards;
                const std::string tag = "code=" + std::to_string(code) + "/" + std::to_string(length) + " gap=" + std::to_string(gap);
                // The current card's key ("geforce rtx 4090") is never a generated one, so a name that is a card is a change.
                ASSERT_EQ(tag + (oracle ? " changed" : " kept"),
                          tag + (core::identityChanged(name, "610.74", "NVIDIA GeForce RTX 4090", "610.74") ? " changed" : " kept"));
            }
        }
    }
    ASSERT_TRUE(cases > 10000);
    ASSERT_TRUE(cards > 1000);
}

// r8 (adversary A1 on e8b135b5): a stored name made only of the vendor's words and marks ("NVIDIA Corporation", "NVIDIA(R)"),
// only a number as one prints ("1e3", "nan"), or with any code point outside printable ASCII that prints something ("NVIDIA"
// and U+00AE, "NVIDIA" and U+034F) is unknown: the card read is recorded and the flag stays. Real names with a one-letter
// model word ("NVIDIA T4") stay cards. Then names generated from tokens joined by one blank gap, against an oracle stated over
// the tokens: a card exactly when no token is outside printable ASCII and a model token comes before any bus suffix.
TEST(GpuDeviceLossBreaker, AStoredNameOfOnlyVendorWordsANumberOrNonAsciiIsUnknown)
{
    using Id = core::GpuIdentity;
    const Id card = {"NVIDIA GeForce RTX 3060", "610.74"};
    for (const char * name : {"NVIDIA Corporation", "NVIDIA\xC2\xAE", "NVIDIA\xCD\x8F", "1e3", "NVIDIA(R)", "NVIDIA(TM) Corporation",
                              "1E+3", "-2.5e-7", "(1e+3)", "nan", "inf", "NVIDIA Corporation/PCIe/SSE2", "RTX 3060\xC2\xAE"})
    {
        const core::IdentityCheck check = core::checkIdentity(Id{name, "610.74"}, {card}, Id());
        ASSERT_EQ(std::string(name) + " record " + card.renderer,
                  std::string(name) + (check.verdict == core::IdentityVerdict::Record ? " record " : " not-record ") + check.record.renderer);
    }
    for (const char * name : {"NVIDIA A10", "NVIDIA T4", "Quadro P1000", "NVIDIA RTX 2000E Ada Generation", "NVIDIA GeForce RTX 3060 Ti"})
        ASSERT_EQ(std::string(name) + " changed",
                  std::string(name) + (core::identityChanged(name, "610.74", "NVIDIA GeForce RTX 4090", "610.74") ? " changed" : " kept"));
    const std::vector<std::string> tokens = {"NVIDIA", "Corporation", "1e3", "1E+3", "nan", "(R)", "3060",
                                             "NVIDIA\xC2\xAE", "NVIDIA\xCD\x8F", "RTX", "A10", "T4", "/PCIe/SSE2"};
    const int kFirstNonAscii = 7, kLastNonAscii = 8, kFirstModel = 9, kLastModel = 11, kSuffix = 12;
    const std::vector<std::string> gaps = {" ", "\xC2\xA0", "\xE2\x80\x8B", "\t"};
    const int n = static_cast<int>(tokens.size());
    int cases = 0;
    int cards = 0;
    for (int length = 1, total = n; length <= 4; ++length, total *= n)
    {
        for (int code = 0; code < total; ++code)
        {
            for (std::size_t gap = 0; gap < gaps.size(); ++gap)
            {
                std::string name;
                bool model = false, suffixSeen = false, nonAscii = false;
                for (int i = 0, rest = code; i < length; ++i, rest /= n)
                {
                    const int t = rest % n;
                    if (i > 0) name += gaps[gap];
                    name += tokens[t];
                    if (t == kSuffix) suffixSeen = true;
                    if (t >= kFirstNonAscii && t <= kLastNonAscii) nonAscii = true;
                    if (t >= kFirstModel && t <= kLastModel && !suffixSeen) model = true;
                }
                const bool oracle = model && !nonAscii;
                ++cases;
                if (oracle) ++cards;
                const bool got = core::identityChanged(name, "610.74", "NVIDIA GeForce RTX 4090", "610.74");
                if (got != oracle)
                {
                    const std::string tag = "code=" + std::to_string(code) + "/" + std::to_string(length) + " gap=" + std::to_string(gap);
                    ASSERT_EQ(tag + (oracle ? " changed" : " kept"), tag + (got ? " changed" : " kept"));
                }
            }
        }
    }
    ASSERT_TRUE(cases > 100000);
    ASSERT_TRUE(cards > 10000);
}

// PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A4 on 62bcf2f0): the stored renderer "1e3." (a number that ends a
// sentence) kept its point through the edge trim, failed the number rule, and its run "1e3" was taken as a model word, so a
// readable card read as a changed one and cleared safe start. Property test: every number as one prints, wrapped in any mix of
// edge punctuation, names no card (the oracle: it is a number); every model word wrapped the same way still names one.
TEST(GpuDeviceLossBreaker, ANumberWrappedInEdgePunctuationIsNeverACardAndAModelWordStaysOne)
{
    using Id = core::GpuIdentity;
    const Id card = {"NVIDIA GeForce RTX 3060", "610.74"};
    const core::IdentityCheck finding = core::checkIdentity(Id{"1e3.", "610.74"}, {card}, Id());
    ASSERT_TRUE(finding.verdict == core::IdentityVerdict::Record);
    ASSERT_EQ(card.renderer, finding.record.renderer);
    const std::vector<std::string> numbers = {"1", "3060", "-2", "+7", "2.5", "-2.5", "1.", ".5", "1e3", "1e+03", "1E+3", "-2.5e-7",
                                              "2e-1", "6.1074e+02", "inf", "-inf", "nan"};
    const std::vector<std::string> models = {"RTX", "A10", "T4", "3060Ti", "P1000", "2000E", "GeForce"};
    const std::vector<std::string> edges = {"", ".", "..", ",", "(", ")", "'", "\"", ":", ";", "!", "?", "[", "]", ".)", "(."};
    int cases = 0;
    for (const std::string &pre : edges)
    {
        for (const std::string &post : edges)
        {
            for (const std::string &number : numbers)
            {
                const std::string name = pre + number + post;
                ASSERT_EQ(name + " no-card", name + (core::namesACard(core::rendererKey(name)) ? " card" : " no-card"));
                ++cases;
            }
            for (const std::string &model : models)
            {
                const std::string name = "NVIDIA " + pre + model + post;
                ASSERT_EQ(name + " card", name + (core::namesACard(core::rendererKey(name)) ? " card" : " no-card"));
                ++cases;
            }
        }
    }
    ASSERT_EQ(16 * 16 * (17 + 7), cases);
}

// PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary f117acbd:A6): the renderer "1,234.5e-6." split at its comma, and its run "5e" passed
// as a model word; "0x1p+3." gave "0x1p". Either stored renderer cleared safe start against a readable RTX 3060. Differential
// property test: generated doubles printed by snprintf in decimal, exponent, hex-float and digit-grouped forms, alone, wrapped in
// edge punctuation and joined in pairs. The oracle is std::strtod on the text with its group commas dropped: every text it reads
// whole is a number, and no number names a card. A model word beside any of them still names one.
TEST(GpuDeviceLossBreaker, AGeneratedPrintedNumberInAnyFormNeverNamesACardAndAModelWordBesideOneStillDoes)
{
    using Id = core::GpuIdentity;
    const Id card = {"NVIDIA GeForce RTX 3060", "610.74"};
    // r17 (adversary 43ca31af:A3): "Infinity" and "-Infinity" (a .NET or JavaScript double printer) are numbers too
    for (const std::string &finding : {std::string("1,234.5e-6."), std::string("0x1p+3."), std::string("-0x1.8p-2"), std::string("1_000"),
                                       std::string("Infinity"), std::string("-Infinity"), std::string("+INFINITY."), std::string("NaN")})
    {
        ASSERT_EQ(finding + " kept", finding + (core::identityChanged(finding, "610.74", card.renderer, card.driver) ? " changed" : " kept"));
        const core::IdentityCheck check = core::checkIdentity(Id{finding, "610.74"}, {card}, Id());
        ASSERT_TRUE(check.verdict == core::IdentityVerdict::Record);
        ASSERT_EQ(card.renderer, check.record.renderer);
    }
    const auto group = [](const std::string &text) {   // "-1234567.25" -> "-1,234,567.25"
        std::size_t a = (text[0] == '-' || text[0] == '+') ? 1 : 0, b = a;
        while (b < text.size() && text[b] >= '0' && text[b] <= '9') ++b;
        std::string out = text.substr(0, a);
        for (std::size_t k = a; k < b; ++k)
        {
            if (k > a && (b - k) % 3 == 0) out.push_back(',');
            out.push_back(text[k]);
        }
        return out + text.substr(b);
    };
    const auto oracleNumber = [](const std::string &text) {
        std::string bare;
        for (char c : text)
            if (c != ',' && c != '_') bare.push_back(c);
        char *stop = nullptr;
        (void)std::strtod(bare.c_str(), &stop);
        return !bare.empty() && stop == bare.c_str() + bare.size();
    };
    std::uint64_t s = 0x9e3779b97f4a7c15ULL;
    const auto next = [&s]() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; };
    const char *const formats[] = {"%g", "%.17g", "%e", "%.3e", "%a", "%.0f", "%.2f"};
    const std::vector<std::string> edges = {"", ".", "(", ")", ";", ".)", "'"};
    const std::vector<std::string> joins = {";", ":", "; ", " ", ","};
    const std::vector<std::string> models = {"RTX", "A10", "T4", "3060Ti", "2000E", "GeForce"};
    std::vector<std::string> printed;
    int hexForms = 0, groupedForms = 0, notOracle = 0;
    for (int n = 0; n < 600; ++n)
    {
        const double mantissa = static_cast<double>(next() % 1000000007ULL) / 1000.0;
        const int exponent = static_cast<int>(next() % 81) - 40;
        double v = (n % 3 == 0) ? static_cast<double>(next() % 10000000ULL) : std::ldexp(mantissa, exponent);
        if (next() & 1) v = -v;
        for (const char *format : formats)
        {
            char buf[128];
            std::snprintf(buf, sizeof buf, format, v);
            std::string text = buf;
            if (format[1] == '.' && format[3] == 'f') text = group(text), ++groupedForms;
            if (format[1] == 'a') ++hexForms;
            if (!oracleNumber(text))
            {
                ++notOracle;
                continue;
            }
            printed.push_back(text);
        }
    }
    ASSERT_EQ(0, notOracle);
    ASSERT_TRUE(hexForms >= 600);
    ASSERT_TRUE(groupedForms >= 1200);
    int cases = 0;
    for (std::size_t k = 0; k < printed.size(); ++k)
    {
        const std::string &text = printed[k];
        const std::string &other = printed[(k * 7 + 3) % printed.size()];
        for (const std::string &pre : edges)
        {
            for (const std::string &post : edges)
            {
                const std::string name = pre + text + post;
                ASSERT_EQ(name + " no-card", name + (core::namesACard(core::rendererKey(name)) ? " card" : " no-card"));
                ++cases;
            }
        }
        for (const std::string &join : joins)
        {
            const std::string name = text + join + other + ".";
            ASSERT_EQ(name + " no-card", name + (core::namesACard(core::rendererKey(name)) ? " card" : " no-card"));
            const std::string withModel = "NVIDIA " + models[k % models.size()] + join + text + ".";
            ASSERT_EQ(withModel + " card", withModel + (core::namesACard(core::rendererKey(withModel)) ? " card" : " no-card"));
            cases += 2;
        }
    }
    ASSERT_TRUE(cases > 200000);
}

namespace
{
// PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 383db220:A3): what the NaN-with-payload property found (a03_harness.cpp in the r18
// run dir is this function on a plain main(), run against 383db220's header for the RED).
struct NanPayloadSweep
{
    int cases = 0, misses = 0, notOracle = 0, modelCases = 0, modelMisses = 0;
    std::string firstMiss;
};

NanPayloadSweep sweepNanWithPayload()
{
    NanPayloadSweep r;
    const std::string alphabet = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
    const std::vector<std::string> spellings = {"nan", "NaN", "NAN", "nAn"};
    const std::vector<std::string> signs = {"", "-", "+"};
    const std::vector<std::string> edges = {"", ".", "(", ")", ";", ".)", "'", ")."};
    const std::vector<std::string> joins = {";", ":", "; ", " ", ","};
    const std::vector<std::string> models = {"RTX", "A10", "T4", "3060Ti", "2000E", "GeForce"};
    std::uint64_t s = 0x2545f4914f6cdd1dULL;
    const auto next = [&s]() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; };
    const auto check = [&r](const std::string &name, bool card) {
        const bool got = core::namesACard(core::rendererKey(name));
        if (card) ++r.modelCases;
        else ++r.cases;
        if (got != card)
        {
            if (card) ++r.modelMisses;
            else ++r.misses;
            if (r.firstMiss.empty()) r.firstMiss = name + (card ? " (should name a card)" : " (should name no card)");
        }
    };
    for (int n = 0; n < 480; ++n)
    {
        std::string payload;
        const int length = static_cast<int>(next() % 9);   // 0..8, "nan()" included
        for (int k = 0; k < length; ++k) payload.push_back(alphabet[next() % alphabet.size()]);
        const std::string text = signs[n % signs.size()] + spellings[(n / 3) % spellings.size()] + "(" + payload + ")";
        // the oracle: strtod reads the whole text, and it is a NaN
        char *stop = nullptr;
        const double v = std::strtod(text.c_str(), &stop);
        if (stop != text.c_str() + text.size() || !std::isnan(v))
        {
            ++r.notOracle;
            continue;
        }
        for (const std::string &pre : edges)
            for (const std::string &post : edges) check(pre + text + post, false);
        for (const std::string &join : joins)
        {
            check(text + join + "610.74", false);
            check("610.74" + join + text, false);
            check(text + join + text + ".", false);
            check(text + join + models[n % models.size()], true);
            check("NVIDIA " + models[(n + 1) % models.size()] + join + text, true);
            // r18 (adversary a3ad0e1d:A5): edge punctuation on a NaN that is joined to another number (".NaN(payload);5")
            for (const std::string &pre : edges) check(pre + text + join + "5", false);
        }
    }
    return r;
}
} // namespace

// PLAYBACK-BACKEND-SETTING-UI-1 r18 (adversary 383db220:A3, card PLAYBACK-BACKEND-CARD-IDENTITY-HARDENING-1): the stored renderer
// "NaN(payload)" is a number UCRT strtod reads whole, but the rule read "payload" as a model word, so it named a card and
// cleared a stored safe start against a readable RTX 3060. Differential property test: generated NaNs with payloads of 0..8
// letters, digits and underscores, every sign and spelling, alone, in edge punctuation and joined to numbers and to each other;
// the oracle is std::strtod (reads the whole text, and it is a NaN). None names a card; a model word beside one still does.
TEST(GpuDeviceLossBreaker, AGeneratedNanWithAPayloadNeverNamesACardAndAModelWordBesideOneStillDoes)
{
    using Id = core::GpuIdentity;
    const Id card = {"NVIDIA GeForce RTX 3060", "610.74"};
    const std::string finding = "NaN(payload)";
    ASSERT_EQ(finding + " kept", finding + (core::identityChanged(finding, "610.74", card.renderer, card.driver) ? " changed" : " kept"));
    const core::IdentityCheck check = core::checkIdentity(Id{finding, "610.74"}, {card}, Id());
    ASSERT_TRUE(check.verdict == core::IdentityVerdict::Record);
    ASSERT_EQ(card.renderer, check.record.renderer);
    const NanPayloadSweep r = sweepNanWithPayload();
    ASSERT_EQ(std::string(), r.firstMiss);
    ASSERT_EQ(0, r.notOracle);
    ASSERT_EQ(0, r.misses);
    ASSERT_EQ(0, r.modelMisses);
    ASSERT_EQ(480 * (8 * 8 + 5 * 3 + 5 * 8), r.cases);
    ASSERT_EQ(480 * 5 * 2, r.modelCases);
    // r18 (adversary a3ad0e1d:A5 and A6): the findings' inputs. A renderer stored as a QVariant Boolean reads "true" or "false"
    for (const std::string &stored : {std::string(".NaN(payload);5"), std::string("true"), std::string("false"), std::string("True"),
                                      std::string("FALSE"), std::string("true;5"), std::string("(false).")})
    {
        ASSERT_EQ(stored + " no-card", stored + (core::namesACard(core::rendererKey(stored)) ? " card" : " no-card"));
        const core::IdentityCheck held = core::checkIdentity(Id{stored, "610.74"}, {card}, Id());
        ASSERT_TRUE(held.verdict == core::IdentityVerdict::Record);
    }
    ASSERT_TRUE(core::namesACard(core::rendererKey("NVIDIA GeForce RTX 3060 true")));   // a model word beside it still names one
    // r18 (adversary 6a14e44d:A8): the legacy msvcrt printf spellings of NaN and infinity, as the finding printed them with
    // msvcrt.dll's sprintf (%g, %f, %e); the r18 run dir's a8_harness.cpp also runs msvcrt's own sprintf as the oracle
    const std::vector<std::string> specials = {"1.#QNAN", "1.#INF", "-1.#INF", "1.#QNAN0", "1.#QNAN0e+000", "-1.#IND",
                                               "-1.#IND00", "1.#INF00", "1.#INF0e+000", "-1.#IND0e+000", "1.#SNAN", "-1.#QNAN",
                                               "1.#QO", "1.#J", "-1.#IO", "1.#R"};   // the last four: msvcrt's rounded forms
    int specialCases = 0;
    for (const std::string &special : specials)
    {
        for (const std::string &pre : {std::string(""), std::string("."), std::string("("), std::string("'")})
            for (const std::string &post : {std::string(""), std::string("."), std::string(")"), std::string(";5"), std::string(",610.74")})
            {
                const std::string stored = pre + special + post;
                ASSERT_EQ(stored + " no-card", stored + (core::namesACard(core::rendererKey(stored)) ? " card" : " no-card"));
                ++specialCases;
            }
        const core::IdentityCheck held = core::checkIdentity(Id{special, "550.54"}, {Id{"NVIDIA GeForce RTX 4090", "550.54"}}, Id());
        ASSERT_TRUE(held.verdict == core::IdentityVerdict::Record);
        const std::string withModel = "NVIDIA RTX " + special;
        ASSERT_EQ(withModel + " card", withModel + (core::namesACard(core::rendererKey(withModel)) ? " card" : " no-card"));
    }
    ASSERT_EQ(16 * 4 * 5, specialCases);
}

// PLAYBACK-BACKEND-SETTING-UI-1 r19 (adversary 4dd9315f:A3, card PLAYBACK-BACKEND-CARD-IDENTITY-HARDENING-1): the stored renderer
// "1.#QNANe+000" is msvcrt's NaN with its optional exponent, but the reader took "qnane" as one five-letter word, refused it, and
// the fallback read "qnane" as a model word, so a numeric renderer cleared a stored safe start against a readable RTX 3060.
// Differential test: every generated spelling (sign, digits, point, "#", a special word or msvcrt's rounding of one, digits, an
// exponent, malformed exponents too) and three mutations of each are read by msvcrtSpecialEnd and by an independent oracle, the
// grammar as a QRegularExpression; they agree on every text, and none the grammar takes names a card, in edge punctuation too.
TEST(GpuDeviceLossBreaker, AGeneratedMsvcrtSpecialWithAnExponentMatchesTheGrammarOracleAndNeverNamesACard)
{
    using Id = core::GpuIdentity;
    const Id card = {"NVIDIA GeForce RTX 3060", "550.54"};
    const Id finding = {"1.#QNANe+000", "550.54"};
    ASSERT_TRUE(core::checkIdentity(finding, {card}, Id()).verdict == core::IdentityVerdict::Record);
    ASSERT_TRUE(!core::identityChanged(finding.renderer, finding.driver, card.renderer, card.driver));
    const QRegularExpression oracle(QStringLiteral("\\A[+-]?[0-9]+(\\.[0-9]*)?#[a-z]{1,4}[0-9]*(e[+-]?[0-9]+)?\\z"));
    ASSERT_TRUE(oracle.isValid());
    const auto special = [](const std::string &key) { return core::msvcrtSpecialEnd(key, 0, key.size()) == key.size(); };
    const auto upper = [](std::string s) {
        for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    };
    const std::vector<std::string> words = {"q", "qn", "qna", "qnan", "s", "sn", "sna", "snan", "i", "in", "inf", "ind",
                                            "o", "j", "r", "io"};
    const std::string alphabet = "0e#.+-qnx";
    int cases = 0, matches = 0, disagreements = 0, cardMisses = 0, modelMisses = 0;
    std::string firstDisagreement, firstCardMiss;
    unsigned int h = 2166136261u;
    for (const char *sign : {"", "+", "-"})
        for (const char *digits : {"1", "0", "12"})
            for (const char *fraction : {"", ".", ".0"})
                for (const std::string &word : words)
                    for (const char *tail : {"", "0", "00"})
                        for (const char *exponent : {"", "e+000", "e-05", "e000", "e", "e+"})
                        {
                            const std::string body = std::string(sign) + digits + fraction + "#" + word + tail + exponent;
                            h = (h ^ static_cast<unsigned int>(body.size())) * 16777619u;
                            std::string removed = body, inserted = body, replaced = body;
                            removed.erase(h % body.size(), 1);
                            inserted.insert((h >> 8) % (body.size() + 1), 1, alphabet[(h >> 16) % alphabet.size()]);
                            replaced[(h >> 4) % body.size()] = alphabet[(h >> 12) % alphabet.size()];
                            const std::string keys[4] = {body, removed, inserted, replaced};
                            for (int k = 0; k < 4; ++k)
                            {
                                const std::string &key = keys[k];
                                if (k > 0 && key == body) continue;
                                ++cases;
                                const bool want = oracle.match(QString::fromStdString(key)).hasMatch();
                                if (special(key) != want && disagreements++ == 0) firstDisagreement = key;
                                if (!want) continue;
                                ++matches;
                                for (const char *pre : {"", "(", "."})
                                    for (const char *post : {"", ";5", ")", ",550.54"})
                                    {
                                        const std::string stored = pre + upper(key) + post;
                                        if (core::namesACard(core::rendererKey(stored)) && cardMisses++ == 0) firstCardMiss = stored;
                                    }
                                if (!core::namesACard(core::rendererKey("NVIDIA RTX " + upper(key)))) ++modelMisses;
                            }
                        }
    ASSERT_EQ(std::string(), firstDisagreement);
    ASSERT_EQ(std::string(), firstCardMiss);
    ASSERT_EQ(0, disagreements);
    ASSERT_EQ(0, cardMisses);
    ASSERT_EQ(0, modelMisses);
    ASSERT_TRUE(cases > 3 * 7776 && cases <= 4 * 7776);
    ASSERT_TRUE(matches > 7776 / 2 && matches < cases);
}

TEST(GpuDeviceLossBreaker, NoticesNeverAskForARebootOrRestart)
{
    const std::vector<std::string> notices = {
        core::noticeText(core::kNoticeSession, "cudaErrorLaunchTimeout"),
        core::noticeText(core::kNoticeFlagSet, "cudaErrorLaunchTimeout"),
        core::noticeText(core::kNoticeStartup, "cudaErrorLaunchTimeout"),
    };
    for (const std::string & text : notices)
    {
        ASSERT_TRUE(lower(text).find("reboot") == std::string::npos);
        ASSERT_TRUE(lower(text).find("restart") == std::string::npos);
        ASSERT_TRUE(text.find("%1") == std::string::npos);
    }
    ASSERT_EQ(std::string("GPU playback stopped after a graphics driver fault (cudaErrorLaunchTimeout). Playback "
                          "continues on the CPU for this session."),
              notices[0]);
    ASSERT_EQ(std::string("Playback starts on the CPU after repeated graphics driver faults on this GPU and driver. "
                          "Turn on the CUDA playback preset (Performance profiling) to try the GPU again."),
              notices[2]);
}

TEST(GpuDeviceLossBreaker, PersistedKeysRoundTripThroughTheAppSettingsStore)
{
    ReleaseGuard guard;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_EQ(dir.path().toStdString(), automation_settings::isolate(dir.path()).toStdString());

    std::vector<core::Loss> recent;
    core::recordLoss(recent, {kT0, "gpu;610.74;1920x804x14c"});
    core::recordLoss(recent, {kT0 + 5000, "gpu;610.74;1920x804x14c"});
    {
        const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        QStringList stored;
        for (const core::Loss & loss : recent) stored << QString::fromStdString(core::serialize(loss));
        s->setValue(QString::fromLatin1(core::kKeyRecentLosses), stored);
        s->setValue(QString::fromLatin1(core::kKeySafeStartEnabled), true);
        s->setValue(QString::fromLatin1(core::kKeySafeStartGlRenderer), QStringLiteral("NVIDIA GeForce RTX 3060"));
        s->setValue(QString::fromLatin1(core::kKeySafeStartDriver), QStringLiteral("610.74"));
        s->setValue(QString::fromLatin1(core::kKeySafeStartClipProfile), QStringLiteral("1920x804x14c"));
        s->setValue(QString::fromLatin1(core::kKeySafeStartSetUtc), QStringLiteral("2026-10-14T08:00:00.000Z"));
        s->sync();
    }
    ASSERT_TRUE(QFile::exists(automation_settings::storeFile()));
    {
        const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        ASSERT_TRUE(s->value(QString::fromLatin1(core::kKeySafeStartEnabled), false).toBool());
        ASSERT_EQ(std::string("610.74"), s->value(QString::fromLatin1(core::kKeySafeStartDriver)).toString().toStdString());
        const QStringList stored = s->value(QString::fromLatin1(core::kKeyRecentLosses)).toStringList();
        ASSERT_EQ(2, (int)stored.size());
        core::Loss back;
        ASSERT_TRUE(core::parse(stored.at(1).toStdString(), &back));
        ASSERT_EQ(kT0 + 5000, back.utcMs);
        ASSERT_EQ(std::string("gpu;610.74;1920x804x14c"), back.key);
        for (const char * key : core::kSafeStartKeys) s->remove(QString::fromLatin1(key));
        s->sync();
    }
    {
        const std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        for (const char * key : core::kSafeStartKeys) ASSERT_FALSE(s->contains(QString::fromLatin1(key)));
        ASSERT_TRUE(s->contains(QString::fromLatin1(core::kKeyRecentLosses))); // a clear keeps the history
    }
    automation_settings::releaseForTest();
}

namespace
{
// r6 (CoS #437; ruling candidate mlv-gpu-guard-under-serializing-lock-r1, ADOPTED): every acquisition of a
// lock that serializes CUDA work, in `source`, is found by grep (never listed by hand). Each one whose code
// up to the end of its function submits CUDA work (one of `submits`) must read `guard` after the lock and
// before that first submission. Release, destroy, reset and teardown calls are not submissions: they free
// what a loss left behind and are never gated (llrawproc.h). Returns "<tag>:<line>" for each site that does
// not; a new site added without a re-check is reported here.
QStringList lockSitesWithoutAReCheck(const QString & source, const char * tag, const QStringList & locks,
                                     const QStringList & submits, const QString & guard)
{
    QStringList missing;
    for (const QString & lock : locks)
    {
        for (int at = source.indexOf(lock); at >= 0; at = source.indexOf(lock, at + 1))
        {
            const int end = source.indexOf(QStringLiteral("\n}\n"), at);
            const QString region = source.mid(at, (end < 0 ? source.size() : end) - at);
            int firstSubmit = -1;
            for (const QString & call : submits)
            {
                const int c = region.indexOf(call);
                if (c >= 0 && (firstSubmit < 0 || c < firstSubmit)) firstSubmit = c;
            }
            if (firstSubmit < 0) continue; // counters, info, release, teardown: no CUDA work behind this lock
            const int check = region.indexOf(guard);
            if (check < 0 || check > firstSubmit)
                missing << QStringLiteral("%1:%2").arg(QString::fromLatin1(tag)).arg(source.left(at).count(QLatin1Char('\n')) + 1);
        }
    }
    return missing;
}

QStringList llrawprocLockSitesWithoutAReCheck(const QString & source)
{
    return lockSitesWithoutAReCheck(source, "llrawproc.c",
        {QStringLiteral("pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex)"),
         QStringLiteral("pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex)"),
         // PLAYBACK-BACKEND-SETTING-UI-1 r13 (adversary pass 22 A2): the app's acquisition, timed slices that read the wedge
         QStringLiteral("llrawproc_gpu_recon_lock_unless_wedged()")},
        {QStringLiteral("g->run("), QStringLiteral("g->run_preuploaded("), QStringLiteral("g->set_clip("),
         QStringLiteral("g->set_luts("), QStringLiteral("g->set_reduced_iso_notch("), QStringLiteral("g->preupload_frame("),
         QStringLiteral("g->copy_last_device_output_to_gl_texture("), QStringLiteral("g->retain_last_device_output("),
         QStringLiteral("llrawproc_gpu_export_backend_available("),  // creates the backend on first use
         // PLAYBACK-BACKEND-SETTING-UI-1 r4 (adversary advisory A1 on 6ae2d0b7): the guarded check's named create; the
         // unnamed entry above is not a substring of it, so its lock site was skipped as "no CUDA work".
         QStringLiteral("llrawproc_gpu_export_backend_available_named(")},
        QStringLiteral("llrpGpuCudaSuppressed()"));
}

QStringList debayerLockSitesWithoutAReCheck(const QString & source)
{
    return lockSitesWithoutAReCheck(source, "GpuDebayer.cpp",
        {QStringLiteral("QMutexLocker locker(&live.mutex);"), QStringLiteral("QMutexLocker locker(&mutex);"),
         QStringLiteral("live.mutex.tryLock(")},
        // PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary f117acbd:A3): every create now goes through createAmazeUnlessWedged
        {QStringLiteral("runtime.create("), QStringLiteral("createAmazeUnlessWedged("), QStringLiteral("runtime.run("),
         QStringLiteral(".runPostWbGlTexture("),
         QStringLiteral(".runPostWbGlTextureFromR16GlTexture("), QStringLiteral(".runPostWbGlTextureFromDeviceBayer16("),
         QStringLiteral("runPostWbFromDeviceBayer16Locked("), QStringLiteral(".runPostWbToDeviceSlot("),
         QStringLiteral(".copyDeviceSlotToGlTexture("), QStringLiteral(".waitDeviceSlot("),
         QStringLiteral("copyOffloadSlotLocked("), QStringLiteral("waitOffloadSlotLocked("),
         QStringLiteral("setLiveReducedHnyquist("), QStringLiteral("runtime.setReducedHnyquist(")},
        QStringLiteral("llrpGpuCudaSuppressed()"));
}

QString replacedOnce(QString text, const QString & from, const QString & to)
{
    const int at = text.indexOf(from);
    ASSERT_TRUE(at >= 0);
    ASSERT_EQ(-1, text.indexOf(from, at + 1));
    return text.replace(at, from.size(), to);
}
} // namespace

// r6: suppression is read again after every serializing lock that guards CUDA work (the r1-r5 pin,
// RunBackendChecksTheFlagBeforeTheBackendMutex, locked in the check-before-the-lock-only shape). The check
// before each lock stays as the fast path.
TEST(GpuDeviceLossBreaker, EverySerializingLockSiteReChecksSuppressionAfterAcquiring)
{
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QString debayer = readRepoFile(QStringLiteral("platform/qt/GpuDebayer.cpp"));
    ASSERT_EQ(std::string(), llrawprocLockSitesWithoutAReCheck(llrawproc).join(QStringLiteral(", ")).toStdString());
    ASSERT_EQ(std::string(), debayerLockSitesWithoutAReCheck(debayer).join(QStringLiteral(", ")).toStdString());
    // The census sees every site that submits: run_backend, the preupload, the GL copy, the export probe; ensure,
    // and both live AMaZE runs. Each one's re-check removed is reported (the r5 shape).
    // r13 (adversary pass 22 A2): the run's acquisition is the wedge-aware helper now
    const QString runLock = QStringLiteral(
        "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return 0;   /* r13 (pass 22 A2): wedged while it waited */\n");
    const QString runRecheck = runLock + QStringLiteral(
        "    /* r6 (CoS #437, guard under the serializing lock): a caller that passed the\n"
        "     * check above and then waited here through a loss must not reach CUDA. */\n"
        "    if(llrpGpuCudaSuppressed())\n");
    const QString noRunRecheck = replacedOnce(llrawproc, runRecheck, runLock + QStringLiteral("    if(0)\n"));
    ASSERT_EQ(1, (int)llrawprocLockSitesWithoutAReCheck(noRunRecheck).size());
    // PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary 43ca31af:A1): the re-check reads the session wedge too
    const QString noPreuploadRecheck = replacedOnce(llrawproc,
        QStringLiteral("    suppressed = llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged();"), QStringLiteral("    suppressed = 0;"));
    ASSERT_EQ(1, (int)llrawprocLockSitesWithoutAReCheck(noPreuploadRecheck).size());
    // r4 (adversary advisory A1 on 6ae2d0b7): the guarded availability check's re-check removed is reported too.
    const QString noGuardedRecheck = replacedOnce(llrawproc,
        QStringLiteral("    if(!llrpGpuCudaSuppressed())\n    {\n        available = llrawproc_gpu_export_backend_available_named("),
        QStringLiteral("    if(1)\n    {\n        available = llrawproc_gpu_export_backend_available_named("));
    const QStringList guardedMissing = llrawprocLockSitesWithoutAReCheck(noGuardedRecheck);
    ASSERT_EQ(1, (int)guardedMissing.size());
    // (r6 merge: anchored on the definition's opening brace, not the forward declaration: master's
    // llrawproc_gpu_export_amaze_symbol_present now holds a lock between the two.)
    const int guardedLock = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_recon_lock_unless_wedged()"),   // r13 (pass 22 A2)
        llrawproc.indexOf(QStringLiteral("static int llrawproc_gpu_recon_backend_available_guarded(int prefer_playback_dll, const char * backend_name)\n{")));
    ASSERT_TRUE(guardedLock > 0);
    ASSERT_EQ(QStringLiteral("llrawproc.c:%1").arg(llrawproc.left(guardedLock).count(QLatin1Char('\n')) + 1).toStdString(),
              guardedMissing.at(0).toStdString());
    const QString liveRecheck = QStringLiteral(
        "    /* r6: read again under the lock: a caller queued here through a loss must not reach CUDA. */\n"
        "    if ( llrpGpuCudaSuppressed() ) return fail(cudaSuppressedReason());\n");
    ASSERT_EQ(2, (int)debayer.count(liveRecheck));
    QString noLiveRecheck = debayer;
    noLiveRecheck.replace(liveRecheck, QString());
    ASSERT_EQ(2, (int)debayerLockSitesWithoutAReCheck(noLiveRecheck).size());
    const QString noEnsureRecheck = replacedOnce(debayer,
        QStringLiteral("         * under the lock; a suppressed session leaves the runtime unattempted. */\n        if ( llrpGpuCudaSuppressed() )\n"),
        QStringLiteral("         * under the lock; a suppressed session leaves the runtime unattempted. */\n        if ( false )\n"));
    ASSERT_EQ(1, (int)debayerLockSitesWithoutAReCheck(noEnsureRecheck).size());
    // A new site added later without a re-check is reported.
    const QString added = llrawproc + QStringLiteral(
        "\nstatic int a_new_site(void)\n{\n"
        "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
        "    g->run(g->backend, 0, 0, 0, 0, 0);\n"
        "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n");
    const QStringList newSite = llrawprocLockSitesWithoutAReCheck(added);
    ASSERT_EQ(1, (int)newSite.size());
    ASSERT_EQ((QStringLiteral("llrawproc.c:%1").arg(llrawproc.count(QLatin1Char('\n')) + 4)).toStdString(), newSite.at(0).toStdString());
    // The fast path stays: the run, the preupload and the GL copy refuse before their lock, the playback gate first.
    for (const char * entry : {"static int llrawproc_gpu_recon_run_backend(", "int llrpGpuPlaybackReconPreuploadFrame(uint64_t frame_id,\n                                      const uint16_t * raw_input_bayer14,\n                                      size_t raw_image_size)\n{",
                               "int llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture(unsigned int gl_texture_id,\n                                                         int * rc_out)\n{"})
    {
        const int fn = llrawproc.indexOf(QString::fromLatin1(entry));
        ASSERT_TRUE(fn >= 0);
        // PLAYBACK-BACKEND-SETTING-UI-1 r18 (forced companion of 383db220, 43ca31af:A1): the preupload's entry check reads the wedge
        // too, `if(llrpGpuCudaSuppressed() || llrpGpuPlaybackReconWedged())`, so the suppression read is matched without its
        // closing bracket (r18 build-1 at a3ad0e1d: check < lock failed on the preupload entry)
        const int check = llrawproc.indexOf(QStringLiteral("if(llrpGpuCudaSuppressed()"), fn);
        int lock = llrawproc.indexOf(QStringLiteral("_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex)"), fn);
        const int trylock = llrawproc.indexOf(QStringLiteral("_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex)"), fn);
        if (trylock >= 0 && (lock < 0 || trylock < lock)) lock = trylock;
        // r13 (adversary pass 22 A2): or the wedge-aware helper that replaced the blocking lock
        const int helper = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_recon_lock_unless_wedged()"), fn);
        if (helper >= 0 && (lock < 0 || helper < lock)) lock = helper;
        ASSERT_TRUE(check > fn);
        ASSERT_TRUE(check < lock);
    }
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("static int llrawproc_gpu_playback_recon_enabled(void)\n{\n"
                                                  "    if(llrpGpuCudaSuppressed()) return 0;")));
    // Both build variants define the flag.
    ASSERT_EQ(2, (int)llrawproc.count(QStringLiteral("int llrpGpuCudaSuppressed(void)\n{")));
    ASSERT_EQ(2, (int)llrawproc.count(QStringLiteral("void llrpSetGpuCudaSuppressed(int suppressed)\n{")));
}

// PLAYBACK-BACKEND-SETTING-UI-1 r4 (adversary A1 on d68fe402): the startup probe (applyAtStartup) runs before main()
// constructs the application, so a loss it delivers is pending until main() calls deliverPendingSessionLoss, the next
// statement after the application is constructed. The behavior is pinned by the pipeline test
// PlaybackBackendApply.AStartupLossBeforeTheApplicationExistsIsHandledOnceTheApplicationExists.
TEST(GpuDeviceLossBreaker, MainDeliversAPendingStartupLossRightAfterTheApplicationExists)
{
    const QString mainCpp = readRepoFile(QStringLiteral("platform/qt/main.cpp"));
    const int install = mainCpp.indexOf(QStringLiteral("GpuDeviceLossBreaker::install();"));
    const int probe = mainCpp.indexOf(QStringLiteral("playback_backend::applyAtStartup("));
    const QString construct = QStringLiteral("    MyApplication a(argc, argv);\n");
    const int app = mainCpp.indexOf(construct);
    ASSERT_TRUE(install >= 0);
    ASSERT_TRUE(install < probe);
    ASSERT_TRUE(probe < app);
    ASSERT_EQ(-1, mainCpp.indexOf(construct, app + 1));
    const int deliver = mainCpp.indexOf(QStringLiteral("    if (!batch && !trim_mlv) GpuDeviceLossBreaker::deliverPendingSessionLoss();\n"));
    ASSERT_TRUE(deliver > app);
    // Nothing but comment lines between the construction and the delivery.
    for (const QString & line : mainCpp.mid(app + construct.size(), deliver - app - construct.size()).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        ASSERT_TRUE(line.trimmed().startsWith(QStringLiteral("//")));
    ASSERT_EQ(1, (int)mainCpp.count(QStringLiteral("deliverPendingSessionLoss(")));
    // The breaker sets the pending flag before it looks for the application.
    const QString breaker = readRepoFile(QStringLiteral("platform/qt/GpuDeviceLossBreaker.cpp"));
    ASSERT_TRUE(breaker.contains(QStringLiteral("    g_sessionLossUnqueued.store(true);\n    queuePendingSessionLoss();\n}")));
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r17 (adversary f01eafe4:A2): in handleSessionLoss the first clock reading comes
// before any profile key is formatted (PLAYBACK-BACKEND-R5-A1-CARRY-1 r3: after the captured GL identity and clip, before the
// key). f01eafe4 formatted the key for its startup-key check above that reading, so a clock moving during the formatting
// gave a later first reading and pruned a stored repeat. RED on f01eafe4.
TEST(GpuDeviceLossBreaker, TheFirstClockReadingInTheHandlerPrecedesEveryProfileKey)
{
    const QString breaker = readRepoFile(QStringLiteral("platform/qt/GpuDeviceLossBreaker.cpp"));
    const int start = breaker.indexOf(QStringLiteral("\nvoid handleSessionLoss()\n{\n"));
    ASSERT_TRUE(start > 0);
    const int end = breaker.indexOf(QStringLiteral("\n}\n"), start);
    ASSERT_TRUE(end > start);
    const QString body = breaker.mid(start, end - start);
    // r19 (adversary 70a02243:A1): the live statement, so a comment that names currentUtcMs() is not taken for the reading.
    const int clock = body.indexOf(QStringLiteral("const long long beforeStore = currentUtcMs();"));
    // r17 (adversary 07ec20c4:A5): a spaced call (`profileKey (`) is seen too, and so is a key held in a variable formed by one.
    // r19 (sol r18 B1, adversary ea70fe00:A3, 70a02243:A1): any key-forming call, core::profileKey, core::blankProfileKey or
    // core::handledLossKey, by its call (a name and an opening bracket), so renaming a variable to one ending in LossKey forms
    // no key.
    const QRegularExpressionMatch call =
        QRegularExpression(QStringLiteral("\\w*(?:[Pp]rofile[Kk]ey|[Ll]oss[Kk]ey)\\s*\\(")).match(body);
    const int key = call.hasMatch() ? call.capturedStart() : -1;
    ASSERT_TRUE(clock > 0);
    ASSERT_TRUE(key > 0);
    ASSERT_EQ(std::string("first clock reading before the first profile key"),
              std::string(clock < key ? "first clock reading before the first profile key"
                                      : "a profile key before the first clock reading"));
    // The captured identity and clip are read before that clock reading (and are there: a missing spelling is no pass).
    const int gl = body.indexOf(QStringLiteral("g_lossCapture.gl"));
    const int clip = body.indexOf(QStringLiteral("unpackClip(g_lossCapture.clip)"));
    ASSERT_TRUE(gl > 0 && gl < clock);
    ASSERT_TRUE(clip > 0 && clip < clock);
}

namespace
{
// GPU-LOSS-EMIT-BEFORE-UNLOCK-1: each llrawproc section that captures CUDA codes under the backend mutex and
// emits them after releasing it scans the captured codes for a device loss as its last statement before the
// unlock, so the flag is set before any queued caller can take the lock. r2 (CoS I2): the sections are
// DISCOVERED, not listed: every function body (a column-0 "{" line up to the next column-0 "}") that contains
// both the backend unlock and an llrawproc_gpu_stage_telemetry_emit* call. For every emit call in such a body,
// the nearest unlock before it must have the scan as the one statement just ahead of it.
struct CapturingUnlockCensus
{
    QStringList sites;   // every discovered section, in source order
    QStringList missing; // the discovered sections that do not scan before the unlock
};

// The function name on the signature that ends just before `open` (the "\n" ahead of the column-0 "{"); the
// signature may wrap onto indented continuation lines.
QString functionNameBefore(const QString & source, int open)
{
    int lineStart = source.lastIndexOf(QLatin1Char('\n'), open - 1) + 1;
    while (lineStart > 1 && source.at(lineStart).isSpace())
        lineStart = source.lastIndexOf(QLatin1Char('\n'), lineStart - 2) + 1;
    QString name = source.mid(lineStart, open - lineStart).section(QLatin1Char('('), 0, 0).section(QLatin1Char(' '), -1);
    while (name.startsWith(QLatin1Char('*'))) name.remove(0, 1);
    return name;
}

CapturingUnlockCensus capturingUnlockCensus(const QString & source)
{
    CapturingUnlockCensus census;
    const QString suppress = QStringLiteral("llrawproc_gpu_suppress_on_device_loss_locked(");
    const QString unlock = QStringLiteral("pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);");
    const QString emitCall = QStringLiteral("llrawproc_gpu_stage_telemetry_emit");
    for (int open = source.indexOf(QStringLiteral("\n{\n")); open >= 0;
         open = source.indexOf(QStringLiteral("\n{\n"), open + 1))
    {
        const int close = source.indexOf(QStringLiteral("\n}"), open + 2);
        if (close < 0) break;
        const QString body = source.mid(open, close - open);
        if (!body.contains(unlock) || !body.contains(emitCall)) continue;
        const QString name = functionNameBefore(source, open);
        census.sites << name;
        bool ok = true;
        for (int emitAt = body.indexOf(emitCall); emitAt >= 0; emitAt = body.indexOf(emitCall, emitAt + 1))
        {
            const int unlockAt = body.lastIndexOf(unlock, emitAt - 1);
            const int at = unlockAt < 0 ? -1 : body.lastIndexOf(suppress, unlockAt - 1);
            if (at < 0 || body.mid(at, unlockAt - at).count(QStringLiteral(";\n")) != 1) ok = false;
        }
        if (!ok) census.missing << name;
    }
    return census;
}

QStringList capturingUnlocksWithoutSuppression(const QString & source)
{
    return capturingUnlockCensus(source).missing;
}

// r3 (CoS I3): discovery sees only bodies whose "{" is a column-0 line of its own, so a one-line definition
// (`int f(int wait_ms) {`) would hide a section. Two guards close that. (1) No column-0 line ends in ") {".
QStringList columnZeroOneLineDefinitions(const QString & source)
{
    QStringList found;
    const QStringList lines = source.split(QLatin1Char('\n'));
    for (int i = 0; i < lines.size(); ++i)
    {
        const QString & line = lines.at(i);
        if (!line.isEmpty() && !line.at(0).isSpace() && line.trimmed().endsWith(QStringLiteral(") {")))
            found << QStringLiteral("llrawproc.c:%1").arg(i + 1);
    }
    return found;
}

// (2) Every backend unlock lies inside a discovered section or one of these bodies, which hold the unlock but never
// emit (a listed body that gains an emit is discovered, and fails the census line in the test below).
const QStringList & nonEmittingUnlockBodies()
{
    static const QStringList bodies = {
        QStringLiteral("llrpGpuPlaybackReconGetBackendInfo"),
        QStringLiteral("llrpGpuPlaybackReconGetBackendInfoWithin"),
        QStringLiteral("llrpInstallFakeGpuPlaybackReconBackendForTesting"),
        QStringLiteral("llrpFakeGpuBackendFailCreateForTesting"),
        QStringLiteral("llrpHoldGpuReconBackendMutexForTesting"),
        QStringLiteral("llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting"),
        // DUALISO-CONFIGURE-CACHE-1: same shape as the notch-symbol body above: swaps one fake-backend function pointer under the lock, runs no backend call, captures no device loss, emits nothing.
        QStringLiteral("llrpSetFakeGpuBackendIsoPatternSymbolForTesting"),
        // PLAYBACK-BACKEND-SETTING-UI-1 r3: llrawproc_gpu_recon_backend_available_guarded left this list. It now captures a
        // refused check's released notes and emits them after the unlock, so the census below discovers it (scan first).
        // DUALISO-GPU-AMAZE-RECON-CUDA-1 r4: llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture left this list: it
        // now captures and emits, so it is a discovered section in the census line of the test below.
        // DUALISO-GPU-AMAZE-RECON-CUDA-1 r4: same shape as the iso-pattern symbol body above (one fake function pointer
        // swapped under the lock, no backend call, nothing captured or emitted).
        QStringLiteral("llrpSetFakeGpuBackendAmazeFrameSymbolForTesting"),
        // DUALISO-GPU-AMAZE-RECON-CUDA-1 r4: reads whether the loaded backend resolved igpu_recon_set_amaze_frame,
        // under the lock (it may load the DLL, like llrawproc_gpu_recon_backend_available_guarded); no CUDA call is
        // captured and nothing is emitted.
        QStringLiteral("llrawproc_gpu_export_amaze_symbol_present"),
        // PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A2): the wedge-aware lock helper gives back a take it won in a
        // wedged session at once, before any backend call: nothing is captured and nothing is emitted.
        QStringLiteral("llrawproc_gpu_recon_lock_unless_wedged"),
        QStringLiteral("llrpGpuPlaybackReconReleaseRetainedDeviceBayer16"),
        QStringLiteral("llrpGpuPlaybackReconRetainedOutstandingCount"),
        QStringLiteral("llrpGpuPlaybackReconClipDimsChangeRefusals"),
        QStringLiteral("llrpGpuPlaybackReconReducedIsoNotchAvailable")};
    return bodies;
}

// The column-0 body holding each backend unlock, in source order ("" when no column-0 body holds it).
QStringList backendUnlockOwners(const QString & source)
{
    QStringList owners;
    const QString unlock = QStringLiteral("_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex)");
    for (int at = source.indexOf(unlock); at >= 0; at = source.indexOf(unlock, at + 1))
    {
        const int open = source.lastIndexOf(QStringLiteral("\n{\n"), at);
        const int close = open < 0 ? -1 : source.indexOf(QStringLiteral("\n}"), open + 2);
        owners << ((open >= 0 && close > at) ? functionNameBefore(source, open) : QString());
    }
    return owners;
}

QStringList unlocksOutsideKnownBodies(const QString & source)
{
    const QStringList sites = capturingUnlockCensus(source).sites;
    const QStringList owners = backendUnlockOwners(source);
    const QString unlock = QStringLiteral("_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex)");
    QStringList outside;
    int at = -1;
    for (const QString & owner : owners)
    {
        at = source.indexOf(unlock, at + 1);
        if (owner.isEmpty() || (!sites.contains(owner) && !nonEmittingUnlockBodies().contains(owner)))
            outside << QStringLiteral("llrawproc.c:%1 (%2)").arg(source.left(at).count(QLatin1Char('\n')) + 1)
                           .arg(owner.isEmpty() ? QStringLiteral("no column-0 body") : owner);
    }
    return outside;
}

// r5 (CoS I5): the C source with every comment blanked to spaces. Newlines are kept, so line numbers hold; string and
// character literals are copied as they are, so a "//" or "/*" inside one does not start a comment.
QString withoutCComments(const QString & source)
{
    QString out = source;
    enum { Code, LineComment, BlockComment, StringLiteral, CharLiteral } state = Code;
    for (int i = 0; i < out.size(); ++i)
    {
        const ushort c = out.at(i).unicode();
        const ushort next = i + 1 < out.size() ? out.at(i + 1).unicode() : 0;
        switch (state)
        {
        case Code:
            if (c == '/' && next == '/') { state = LineComment; out[i] = QLatin1Char(' '); }
            else if (c == '/' && next == '*') { state = BlockComment; out[i] = out[i + 1] = QLatin1Char(' '); ++i; }
            else if (c == '"') state = StringLiteral;
            else if (c == '\'') state = CharLiteral;
            break;
        case LineComment:
            if (c == '\n') state = Code;
            else out[i] = QLatin1Char(' ');
            break;
        case BlockComment:
            if (c == '*' && next == '/') { out[i] = out[i + 1] = QLatin1Char(' '); ++i; state = Code; }
            else if (c != '\n') out[i] = QLatin1Char(' ');
            break;
        case StringLiteral:
        case CharLiteral:
            if (c == '\\') ++i;
            else if (c == (state == StringLiteral ? '"' : '\'')) state = Code;
            break;
        }
    }
    return out;
}

// r5 (CoS I5): what is wrong with one slot in llrawproc.c, "" when nothing. With comments stripped, the slot name as a
// whole word (\bname\b) must appear exactly 3 times: (1) its declaration line `static PVOID volatile <name> = NULL;`,
// (2) `&<name>` as the first argument of one InterlockedExchangePointer( (the write) and (3) `&<name>` as the first
// argument of one InterlockedCompareExchangePointer( (the read). Every other occurrence is reported with its line: a
// bare name without a leading & that is not the declaration (a plain read, or a plain store with or without spaces),
// or an & outside those two calls. A second declaration, write or read changes the count and is reported too.
QString slotPinViolations(const QString & source, const QString & name)
{
    const QString code = withoutCComments(source);
    const QString declaration = QStringLiteral("static PVOID volatile %1 = NULL;").arg(name);
    const QRegularExpression word(QStringLiteral("\\b%1\\b").arg(QRegularExpression::escape(name)));
    int total = 0;
    int declarations = 0;
    int writes = 0;
    int reads = 0;
    QStringList stray;
    for (QRegularExpressionMatchIterator it = word.globalMatch(code); it.hasNext();)
    {
        const int at = it.next().capturedStart();
        ++total;
        const QString where = QStringLiteral("llrawproc.c:%1").arg(code.left(at).count(QLatin1Char('\n')) + 1);
        // `&name`, not `&&name` (a logical and in front of a bare read).
        const bool addressed = at > 0 && code.at(at - 1) == QLatin1Char('&') && (at < 2 || code.at(at - 2) != QLatin1Char('&'));
        if (!addressed)
        {
            const int lineStart = code.lastIndexOf(QLatin1Char('\n'), at) + 1;
            const int lineEnd = code.indexOf(QLatin1Char('\n'), at);
            if (code.mid(lineStart, (lineEnd < 0 ? code.size() : lineEnd) - lineStart).trimmed() == declaration)
                ++declarations;
            else
                stray << QStringLiteral("bare %1").arg(where);
            continue;
        }
        const QString before = code.left(at - 1).trimmed();
        if (before.endsWith(QStringLiteral("InterlockedCompareExchangePointer(")))
            ++reads;
        else if (before.endsWith(QStringLiteral("InterlockedExchangePointer(")))
            ++writes;
        else
            stray << QStringLiteral("& outside an interlocked call %1").arg(where);
    }
    QStringList problems;
    if (total != 3) problems << QStringLiteral("%1 occurrences, not 3").arg(total);
    if (declarations != 1) problems << QStringLiteral("%1 declarations, not 1").arg(declarations);
    if (writes != 1) problems << QStringLiteral("%1 interlocked writes, not 1").arg(writes);
    if (reads != 1) problems << QStringLiteral("%1 interlocked reads, not 1").arg(reads);
    problems << stray;
    return problems.join(QStringLiteral("; "));
}

// r5 (CoS I5): the r4 slot pin exactly as it stood at f1115c6c, kept so the test shows what it missed. It finds the
// declaration, the write and the read, counts `&<name>` (2) and `<name> = ` (1, the declaration). It does not see a
// plain read (no & and no " = ") or a store written without spaces (`<name>=`): both CoS mutants pass it.
bool r4SlotPinHolds(const QString & source, const QString & name)
{
    return source.contains(QStringLiteral("static PVOID volatile %1 = NULL;\n").arg(name))
        && source.contains(QStringLiteral("InterlockedExchangePointer(&%1, (PVOID)").arg(name))
        && (source.contains(QStringLiteral("InterlockedCompareExchangePointer(\n        &%1, NULL, NULL)").arg(name))
            || source.contains(QStringLiteral("InterlockedCompareExchangePointer(&%1, NULL, NULL)").arg(name)))
        && source.count(QStringLiteral("&%1").arg(name)) == 2
        && source.count(QStringLiteral("%1 = ").arg(name)) == 1;
}
} // namespace

TEST(GpuDeviceLossBreaker, EveryCapturingUnlockSuppressesOnADeviceLossBeforeReleasing)
{
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    // Discovered, not listed (CoS I2). Exactly these six sections capture under the backend mutex and emit after
    // it: a new one that scans first is added to this line on purpose; one that does not also fails the next line.
    // (PLAYBACK-BACKEND-SETTING-UI-1 r3 added the guarded availability check: a failed create's device loss.)
    // DUALISO-GPU-AMAZE-RECON-CUDA-1 (r2 adversary A2 sibling, r4 census): the device-to-GL copy is a CUDA call made
    // under the backend mutex, so it now captures its code, scans for a device loss as the one statement just ahead of
    // its unlock, and emits a failed copy after the unlock. It moved from nonEmittingUnlockBodies to this line.
    // (PLAYBACK-BACKEND-SETTING-UI-1 r6 merge: both moves together make six real sections, in source order.)
    ASSERT_EQ(std::string("llrawproc_gpu_recon_backend_available_guarded, "
                          "llrpGpuPlaybackReconDrainCudaErrorsAtTeardown, llrpGpuPlaybackReconPreuploadFrame, "
                          "llrawproc_gpu_recon_run_backend, llrpGpuPlaybackReconResetGlTextureResources, "
                          "llrpGpuPlaybackReconCopyLastDeviceBayer16ToGlTexture"),
              capturingUnlockCensus(llrawproc).sites.join(QStringLiteral(", ")).toStdString());
    ASSERT_EQ(std::string(), capturingUnlocksWithoutSuppression(llrawproc).join(QStringLiteral(", ")).toStdString());
    // Fifth-site mutants: a copy of the teardown drain under a new name, with its scan moved after the unlock or
    // dropped, is discovered as a fifth section and reported; the four real sections stay clean.
    const QString drainEntry = QStringLiteral("int llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(int wait_ms)\n{");
    const int drainAt = llrawproc.indexOf(drainEntry);
    ASSERT_TRUE(drainAt > 0);
    QString fifthSite = llrawproc.mid(drainAt, llrawproc.indexOf(QStringLiteral("\n}\n"), drainAt) + 3 - drainAt);
    fifthSite.replace(QStringLiteral("llrpGpuPlaybackReconDrainCudaErrorsAtTeardown"), QStringLiteral("llrpFifthCapturingSiteMutant"));
    const QString scanThenUnlock = QStringLiteral("    llrawproc_gpu_suppress_on_device_loss_locked(leftovers, 2);\n"
                                                  "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n");
    for (const QString & fifthShape : {QStringLiteral("    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n"
                                                      "    llrawproc_gpu_suppress_on_device_loss_locked(leftovers, 2);\n"),
                                       QStringLiteral("    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n")})
    {
        const QString withFifth = llrawproc + QStringLiteral("\n") + replacedOnce(fifthSite, scanThenUnlock, fifthShape);
        const CapturingUnlockCensus census = capturingUnlockCensus(withFifth);
        ASSERT_EQ(7, (int)census.sites.size());   // the six real sections + the mutant (r6 merge)
        ASSERT_EQ(std::string("llrpFifthCapturingSiteMutant"), census.missing.join(QStringLiteral(", ")).toStdString());
    }
    // ...and the same copy left in its scanning shape is discovered and passes.
    ASSERT_EQ(7, (int)capturingUnlockCensus(llrawproc + QStringLiteral("\n") + fifthSite).sites.size());   // six real + the copy (r6 merge)
    ASSERT_EQ(0, (int)capturingUnlocksWithoutSuppression(llrawproc + QStringLiteral("\n") + fifthSite).size());
    // r3 (CoS I3): the two guards hold on this tree, and every listed non-emitting body still holds an unlock.
    ASSERT_EQ(std::string(), columnZeroOneLineDefinitions(llrawproc).join(QStringLiteral(", ")).toStdString());
    ASSERT_EQ(std::string(), unlocksOutsideKnownBodies(llrawproc).join(QStringLiteral(", ")).toStdString());
    for (const QString & body : nonEmittingUnlockBodies())
        ASSERT_EQ(body.toStdString() + " holds an unlock",
                  body.toStdString() + (backendUnlockOwners(llrawproc).contains(body) ? " holds an unlock" : " holds no unlock"));
    // RED row (the CoS I3 reproduction): the fifth copy written as a one-line definition with its scan dropped. The
    // census alone still finds the six real sections and nothing missing; both guards report it.
    const QString oneLineFifth = replacedOnce(
        replacedOnce(fifthSite, scanThenUnlock, QStringLiteral("    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n")),
        QStringLiteral("int llrpFifthCapturingSiteMutant(int wait_ms)\n{"), QStringLiteral("int llrpFifthKR(int wait_ms) {"));
    const QString withOneLineFifth = llrawproc + QStringLiteral("\n") + oneLineFifth;
    ASSERT_EQ(6, (int)capturingUnlockCensus(withOneLineFifth).sites.size());   // the six real sections only (r6 merge)
    ASSERT_EQ(0, (int)capturingUnlocksWithoutSuppression(withOneLineFifth).size());
    ASSERT_EQ(QStringLiteral("llrawproc.c:%1").arg(llrawproc.count(QLatin1Char('\n')) + 2).toStdString(),
              columnZeroOneLineDefinitions(withOneLineFifth).join(QStringLiteral(", ")).toStdString());
    const QStringList oneLineOutside = unlocksOutsideKnownBodies(withOneLineFifth);
    ASSERT_EQ(1, (int)oneLineOutside.size());
    ASSERT_EQ(std::string("(no column-0 body)"), oneLineOutside.at(0).mid(oneLineOutside.at(0).indexOf(QLatin1Char('('))).toStdString());
    // ...and a new column-0 body holding the unlock that is neither discovered nor listed is reported by name.
    const QString unlisted = llrawproc + QStringLiteral(
        "\nstatic int a_new_unlocking_body(void)\n{\n"
        "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
        "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n");
    const QStringList unlistedOutside = unlocksOutsideKnownBodies(unlisted);
    ASSERT_EQ(1, (int)unlistedOutside.size());
    ASSERT_EQ(std::string("(a_new_unlocking_body)"), unlistedOutside.at(0).mid(unlistedOutside.at(0).indexOf(QLatin1Char('('))).toStdString());
    // The scan sets the flag and never clears it.
    const QString helper = llrawproc.mid(llrawproc.indexOf(QStringLiteral("static void llrawproc_gpu_suppress_on_device_loss_locked(")));
    ASSERT_TRUE(helper.left(helper.indexOf(QStringLiteral("\n}\n"))).contains(QStringLiteral("llrpSetGpuCudaSuppressed(1);")));
    ASSERT_FALSE(helper.left(helper.indexOf(QStringLiteral("\n}\n"))).contains(QStringLiteral("llrpSetGpuCudaSuppressed(0)")));
    // Mutants: each site's scan removed (the master shape) is reported. PLAYBACK-BACKEND-SETTING-UI-1 r4: each row is the
    // WHOLE line, matched from the newline before it, so a row cannot also match a deeper-indented line that ends with it
    // (the r3 guarded-check row, 4 spaces, sat inside run_backend's 8-space refusal scan and failed replacedOnce on CI).
    for (const char * call : {"    llrawproc_gpu_suppress_on_device_loss_locked(leftovers, 2);\n",
                              "    if(telemetry_entered) llrawproc_gpu_suppress_on_device_loss_locked(&telemetry_event, 1);\n",
                              "    llrawproc_gpu_suppress_on_device_loss_locked(telemetry_events, telemetry_event_count);\n",
                              "    if(telemetry_sink) llrawproc_gpu_suppress_on_device_loss_locked(leftovers, 2);\n",
                              // PLAYBACK-BACKEND-SETTING-UI-1 r3: the guarded availability check's scan.
                              // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r4: 4 events (a probe's older codes, then its own)
                              "    llrawproc_gpu_suppress_on_device_loss_locked(refused, 4);\n",
                              // PLAYBACK-BACKEND-SETTING-UI-1 r3: run_backend's refused-availability scan (8 spaces)
                              "        llrawproc_gpu_suppress_on_device_loss_locked(refused, 2);\n",
                              // DUALISO-GPU-AMAZE-RECON-CUDA-1 r4: the device-to-GL copy's scan.
                              "    if(copy_captured) llrawproc_gpu_suppress_on_device_loss_locked(&copy_event, 1);\n"})
    {
        const QString mutant = replacedOnce(llrawproc, QStringLiteral("\n") + QString::fromLatin1(call), QStringLiteral("\n"));
        ASSERT_EQ(1, (int)capturingUnlocksWithoutSuppression(mutant).size());
    }
    // Every scan call in the source is one of the rows above, each on a line of its own.
    ASSERT_EQ(7, (int)llrawproc.count(QStringLiteral("    llrawproc_gpu_suppress_on_device_loss_locked(")) +
                 (int)llrawproc.count(QStringLiteral(") llrawproc_gpu_suppress_on_device_loss_locked(")));
    // The breaker registers the classifier when it installs its fault listener, and a reset clears it.
    const QString breaker = readRepoFile(QStringLiteral("platform/qt/GpuDeviceLossBreaker.cpp"));
    ASSERT_TRUE(breaker.contains(QStringLiteral("    llrpSetGpuDeviceLossClassifier(&classifyDeviceLossCodeForBackend);\n"
                                                "    GpuFieldTelemetry::setFaultListener(&onFault);\n")));
    ASSERT_TRUE(breaker.contains(QStringLiteral("    llrpSetGpuDeviceLossClassifier(nullptr);\n")));
    // r4 (Iverson 6227232346): each slot is declared PVOID volatile, and the source holds an InterlockedExchangePointer
    // write and an InterlockedCompareExchangePointer read of it. These five r4 lines alone do NOT prove there is no
    // other access (CoS I5, 6228586737): a plain read or a no-space store passes them. The r5 pin below does.
    for (const char * slot : {"g_llrawproc_gpu_device_loss_classifier", "g_llrawproc_gpu_recon_after_unlock_hook"})
    {
        const QString name = QString::fromLatin1(slot);
        ASSERT_TRUE(llrawproc.contains(QStringLiteral("static PVOID volatile %1 = NULL;\n").arg(name)));
        ASSERT_TRUE(llrawproc.contains(QStringLiteral("InterlockedExchangePointer(&%1, (PVOID)").arg(name)));
        ASSERT_TRUE(llrawproc.contains(QStringLiteral("InterlockedCompareExchangePointer(\n        &%1, NULL, NULL)").arg(name))
                    || llrawproc.contains(QStringLiteral("InterlockedCompareExchangePointer(&%1, NULL, NULL)").arg(name)));
        ASSERT_EQ(2, (int)llrawproc.count(QStringLiteral("&%1").arg(name))); // two address-taken uses; a plain read has no & and is not counted
        ASSERT_EQ(1, (int)llrawproc.count(QStringLiteral("%1 = ").arg(name))); // spaced `name = ` only; a no-space store is not counted
        // r5 (CoS I5): with comments stripped, the name appears exactly 3 times - the declaration, one interlocked
        // write and one interlocked read - and no other occurrence is a bare \bname\b without a leading &.
        ASSERT_EQ(std::string(), slotPinViolations(llrawproc, name).toStdString());
        ASSERT_TRUE(r4SlotPinHolds(llrawproc, name));
        // A mention in a comment is not an access: the stripped count is unchanged by one.
        ASSERT_EQ(std::string(), slotPinViolations(llrawproc + QStringLiteral("\n/* %1 = x; */\n// if(!%1) return;\n").arg(name),
                                                   name).toStdString());
    }
    // r5 RED rows (the CoS I5 reproduction, 6228586737). Each mutant passes the r4 pin (r4SlotPinHolds stays true, so
    // f1115c6c could not see it) and the r5 pin reports it by line.
    const QString classifier = QStringLiteral("g_llrawproc_gpu_device_loss_classifier");
    const QString classifierWrite =
        QStringLiteral("    InterlockedExchangePointer(&g_llrawproc_gpu_device_loss_classifier, (PVOID)classifier);\n");
    const QString classifierRead =
        QStringLiteral("InterlockedCompareExchangePointer(&g_llrawproc_gpu_device_loss_classifier, NULL, NULL)");
    const struct { QString from; QString to; QString added; } slotMutants[] = {
        // CoS mutant 1: a plain read of the slot.
        {QStringLiteral("    if(!classifier) return;\n"),
         QStringLiteral("    if(!g_llrawproc_gpu_device_loss_classifier) return;\n"),
         QStringLiteral("if(!g_llrawproc_gpu_device_loss_classifier) return;")},
        // CoS mutant 2: a plain store with no spaces around '=', next to the interlocked write.
        {classifierWrite, classifierWrite + QStringLiteral("    g_llrawproc_gpu_device_loss_classifier=(PVOID)c;\n"),
         QStringLiteral("g_llrawproc_gpu_device_loss_classifier=(PVOID)c;")}};
    for (const auto & m : slotMutants)
    {
        const QString mutant = replacedOnce(llrawproc, m.from, m.to);
        const int line = mutant.left(mutant.indexOf(m.added)).count(QLatin1Char('\n')) + 1;
        ASSERT_TRUE(r4SlotPinHolds(mutant, classifier));
        ASSERT_EQ(QStringLiteral("4 occurrences, not 3; bare llrawproc.c:%1").arg(line).toStdString(),
                  slotPinViolations(mutant, classifier).toStdString());
    }
    // ...and the interlocked read swapped for a plain read keeps the count at 3: the r5 pin still reports it (the r4
    // pin does too, by its & count), so the count alone is not what carries the pin.
    const QString swappedRead = replacedOnce(llrawproc, classifierRead, classifier);
    ASSERT_FALSE(r4SlotPinHolds(swappedRead, classifier));
    ASSERT_EQ(QStringLiteral("0 interlocked reads, not 1; bare llrawproc.c:%1")
                  .arg(swappedRead.left(swappedRead.indexOf(QStringLiteral("(llrpGpuDeviceLossClassifier_t)\n        ") + classifier))
                           .count(QLatin1Char('\n')) + 2).toStdString(),
              slotPinViolations(swappedRead, classifier).toStdString());
}

// r6: every AMaZE run reads the flag again after its telemetry entry, which can deliver an orphan device-loss
// code to the breaker on the calling thread (the behaviour is pinned in tests/pipeline/test_gpu_device_loss_selfheal.cpp).
TEST(GpuDeviceLossBreaker, EveryAmazeRunReChecksSuppressionAfterItsTelemetryEntry)
{
    const QString debayer = readRepoFile(QStringLiteral("platform/qt/GpuDebayer.cpp"));
    ASSERT_TRUE(debayer.contains(QStringLiteral(
        "bool enterAmazeRunUnlessCudaSuppressed(GpuAmazeDebayerRuntime * runtime, bool telemetry)\n{\n"
        "    if ( telemetry ) enterAmazeStageTelemetry(runtime);\n")));
    // PLAYBACK-BACKEND-SETTING-UI-1 r17 (adversary f117acbd:A3): the gate reads the session wedge too, after the entry
    ASSERT_TRUE(debayer.contains(QStringLiteral("    return !llrpGpuCudaSuppressed() && !llrpGpuPlaybackReconWedged();\n}\n")));
    // The entry is made only there.
    ASSERT_EQ(2, (int)debayer.count(QStringLiteral("enterAmazeStageTelemetry(")));
    const QString enter = QStringLiteral("if ( !enterAmazeRunUnlessCudaSuppressed(&");
    ASSERT_EQ(7, (int)debayer.count(enter));
    for (const char * call : {"const int rc = runtime.run(backend,", "const int rc = runtime.runPostWbGlTexture(backend,",
                              "live.runtime.runPostWbGlTextureFromR16GlTexture(", "live.runtime.runPostWbGlTextureFromDeviceBayer16(",
                              "live.runtime.runPostWbToDeviceSlot(", "live.runtime.copyDeviceSlotToGlTexture(",
                              "live.runtime.waitDeviceSlot("})
    {
        const int callAt = debayer.indexOf(QString::fromLatin1(call));
        ASSERT_TRUE(callAt > 0);
        const int enterAt = debayer.lastIndexOf(enter, callAt);
        ASSERT_TRUE(enterAt > 0);
        // nothing between the re-check and the call but its refusal
        const QString between = debayer.mid(enterAt, callAt - enterAt);
        ASSERT_TRUE(between.contains(QStringLiteral("return fail(cudaSuppressedReason());")));
        ASSERT_EQ(1, (int)between.count(QStringLiteral(";\n")) - (int)between.count(QStringLiteral("runtime.destroy(backend);\n")));
    }
}

// Every CUDA AMaZE entry in GpuDebayer.cpp refuses first while suppressed.
TEST(GpuDeviceLossBreaker, EveryCudaAmazeEntryRefusesWhileSuppressed)
{
    const QString debayer = readRepoFile(QStringLiteral("platform/qt/GpuDebayer.cpp"));
    ASSERT_TRUE(debayer.contains(QStringLiteral("CUDA suppressed after a GPU device loss")));
    for (const char * entry : {"bool gpuAmazeDebayerApplyGpuOffscreen(", "bool gpuAmazeDebayerRenderPostWbGlTexture(",
                               "bool gpuAmazeDebayerRenderPostWbGlTextureFromR16GlTexture(",
                               "bool gpuAmazeDebayerRenderPostWbGlTextureFromDeviceBayer16(",
                               "bool gpuAmazeDebayerApplyGpuOffscreenPostWb(",
                               "GpuAmazeDebayerBackendAvailability gpuAmazeDebayerProbeBackend(",
                               "GpuAmazeDebayerBackendAvailability gpuAmazeDebayerProbeR16TextureBackend(",
                               "bool gpuAmazeDebayerReducedHnyquistAvailable("})
    {
        const int at = debayer.indexOf(QString::fromLatin1(entry));
        ASSERT_TRUE(at >= 0);
        const int body = debayer.indexOf(QStringLiteral("\n{\n"), at);
        const int end = debayer.indexOf(QStringLiteral("\n}\n"), body);
        const QString text = debayer.mid(body, end - body);
        const int check = text.indexOf(QStringLiteral("llrpGpuCudaSuppressed()"));
        ASSERT_TRUE(check >= 0);
        // r17 (adversary f117acbd:A3): the create is createAmazeUnlessWedged(runtime) now; both spellings stay behind the check
        for (const char * call : {"loadAmazeDebayerRuntime(", ".ensure(", "runtime.create(", "createAmazeUnlessWedged(",
                                  "liveAmazeTextureRuntime()", "gpuAmazeDebayerApplyGpuOffscreen("})
        {
            const int c = text.indexOf(QString::fromLatin1(call));
            ASSERT_TRUE(c < 0 || check < c);
        }
    }
}

// r3: a suppressed session takes the plain CPU route, not GL preview processing (which presented
// 6.4-10.2 fps on Bachelor against 21.8 fps for the CPU route). Every policy builder in MainWindow.cpp
// reads MLVAPP_EXPERIMENTAL_GPU_PROCESSING through the suppression-aware helper, and the two sites that
// force it on are reachable only through playback_recon_requested_by_environment(), which refuses first.
TEST(GpuDeviceLossBreaker, SuppressedSessionTurnsOffGpuPreviewProcessingAtEveryPolicyBuilder)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString assign = QStringLiteral("gpuPreviewProcessingEnvironmentRequested =");
    const QString gated = QStringLiteral(
        "gpuPreviewProcessingEnvironmentRequested =\n"
        "        mainWindowGpuPreviewProcessingRequestedForSession(\n"
        "            gpuPreviewProcessingRequestedByEnvironment() || openGlComputePlaybackActive(),\n"
        "            llrpGpuCudaSuppressed() != 0 );");
    int builders = 0;
    int forced = 0;
    for (int at = source.indexOf(assign); at >= 0; at = source.indexOf(assign, at + 1))
    {
        if (source.mid(at, assign.size() + 6) == assign + QStringLiteral(" true;"))
        {
            // The forced-true site sits under a condition that requires the (suppression-gated) recon request.
            const int cond = source.lastIndexOf(QStringLiteral("const bool "), at);
            ASSERT_TRUE(cond >= 0);
            ASSERT_TRUE(source.mid(cond, at - cond).contains(QStringLiteral("gpuPlaybackReconEnvironmentRequested\n")));
            ++forced;
            continue;
        }
        ASSERT_TRUE(source.mid(at, gated.size()) == gated);
        ++builders;
    }
    ASSERT_EQ(5, builders);
    ASSERT_EQ(2, forced);
    ASSERT_EQ(0, (int)source.count(QStringLiteral("gpuPreviewProcessingEnvironmentRequested =\n"
                                                  "        gpuPreviewProcessingRequestedByEnvironment();")));
    ASSERT_TRUE(source.contains(QStringLiteral("static bool playback_recon_requested_by_environment()\n{\n"
                                               "    // GPU-DEVICE-LOSS-SELF-HEAL-1: no CUDA recon after a device loss or on a safe start.\n"
                                               "    if( llrpGpuCudaSuppressed() ) return false;")));
    // Both policy-state recon requests come from that function.
    ASSERT_EQ(2, (int)source.count(QStringLiteral("gpuPlaybackReconEnvironmentRequested =\n"
                                                  "        playback_recon_requested_by_environment();")));
}

// r4: the suppressed session's CPU dual-ISO recon refused its reduced plan with "GPU playback recon
// requested" (the CUDA preset's env), so it reconstructed full res: 5.6-10.0 fps against 21.5 for the
// CPU route on Bachelor. The core reads that env in one helper, which refuses first when suppressed.
TEST(GpuDeviceLossBreaker, SuppressedSessionCpuReconIgnoresTheGpuReconEnv)
{
    const QString source = readRepoFile(QStringLiteral("src/mlv/video_mlv.c"));
    const QString read = QStringLiteral("getenv(\"MLVAPP_GPU_PLAYBACK_RECON\")");
    ASSERT_EQ(1, (int)source.count(read));
    const int helper = source.indexOf(QStringLiteral("static int mlv_gpu_playback_recon_requested_via_env(void)\n{\n"));
    ASSERT_TRUE(helper >= 0);
    const int gate = source.indexOf(QStringLiteral("    if (llrpGpuCudaSuppressed()) return 0;\n"), helper);
    const int at = source.indexOf(read, helper);
    ASSERT_TRUE(gate > helper);
    ASSERT_TRUE(at > gate);
    ASSERT_EQ(-1, source.mid(helper, at - helper).indexOf(QStringLiteral("\n}\n")));
}

// r5 (the declared route): the CPU reduced recon (applyLLRawProcObjectWorker_with_dims, the reduced
// plan's only product caller) restamps the thread's CUDA-recon flag before it runs, as the full-res
// worker entry does. Without it every reduced frame after a mid-session loss was refused as a CUDA
// recon (Bachelor 89c82a63 L1: refused_gpu_playback_recon=397, 10.6 fps).
TEST(GpuDeviceLossBreaker, SuppressedSessionCpuReducedReconRestampsTheCudaReconFlag)
{
    const QString source = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QString reset = QStringLiteral("    llrawproc_gpu_playback_reset_last_run_state();\n");
    for (const char * entry : {"int applyLLRawProcObjectWorker_with_dims(mlvObject_t * video,",
                               "void applyLLRawProcObjectWorkerForFrame(mlvObject_t * video,"})
    {
        const int fn = source.indexOf(QString::fromLatin1(entry));
        ASSERT_TRUE(fn >= 0);
        const int end = source.indexOf(QStringLiteral("\n}\n"), fn);
        const int at = source.indexOf(reset, fn);
        ASSERT_TRUE(at > fn);
        ASSERT_TRUE(at < end);
    }
    const int fn = source.indexOf(QStringLiteral("int applyLLRawProcObjectWorker_with_dims(mlvObject_t * video,"));
    ASSERT_TRUE(source.indexOf(reset, fn) < source.indexOf(QStringLiteral("return llrawproc_apply_with_dims_internal("), fn));
}

namespace
{
// HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: the deferred-release lever. A release that finds the backend
// mutex busy is queued, so every acquisition of the backend mutex must run the queue before it does anything else
// (no backend call, no outstanding-list read, no teardown in between), or a queued token could wait behind a holder
// that reads a stale count. Returns "llrawproc.c:<line>" for each acquisition with no drain before its next unlock,
// or with a backend touch ahead of the drain. Run on the comment-stripped source.
QStringList backendAcquisitionsWithoutADrain(const QString & source)
{
    const QString drain = QStringLiteral("llrawproc_gpu_recon_drain_deferred_releases_locked();");
    const QString unlock = QStringLiteral("pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex)");
    QStringList missing;
    // PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A2): the wedge-aware helper itself (its one trylock slice and the
    // give-back of a take won in a wedged session) is the acquisition primitive, not a site: each caller of
    // llrawproc_gpu_recon_lock_unless_wedged() is scanned below as the acquisition it is.
    const int helperFrom = source.indexOf(QStringLiteral("static int llrawproc_gpu_recon_lock_slice(unsigned slice)\n{"));
    const int helperEntry = source.indexOf(QStringLiteral("static int llrawproc_gpu_recon_lock_unless_wedged(void)\n{"));
    const int helperTo = helperEntry < 0 ? -1 : source.indexOf(QStringLiteral("\n}\n"), helperEntry);
    for (const QString & acquire : {QStringLiteral("pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex)"),
                                    QStringLiteral("pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex)"),
                                    // r13 (adversary pass 22 A2): each app call site of the wedge-aware helper
                                    QStringLiteral("llrawproc_gpu_recon_lock_unless_wedged()")})
    {
        for (int at = source.indexOf(acquire); at >= 0; at = source.indexOf(acquire, at + 1))
        {
            if (helperFrom >= 0 && helperTo > helperFrom && at > helperFrom && at < helperTo) continue;   // r16: the helper itself
            const int from = at + acquire.size();
            const int next = source.indexOf(unlock, from);
            const QString region = source.mid(from, (next < 0 ? source.size() : next) - from);
            const int drainAt = region.indexOf(drain);
            const QString ahead = drainAt < 0 ? region : region.left(drainAt);
            if (drainAt < 0 || ahead.contains(QStringLiteral("g->")) || ahead.contains(QStringLiteral("retained_outstanding"))
                || ahead.contains(QStringLiteral("llrawproc_gpu_export_backend_")))
                missing << QStringLiteral("llrawproc.c:%1").arg(source.left(at).count(QLatin1Char('\n')) + 1);
        }
    }
    return missing;
}

QString bodyOf(const QString & source, const QString & entry)
{
    const int fn = source.indexOf(entry);
    if (fn < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), fn);
    return source.mid(fn, (end < 0 ? source.size() : end) - fn);
}
} // namespace

TEST(GpuDeviceLossBreaker, R7EveryBackendMutexAcquisitionRunsTheQueuedReleasesFirst)
{
    const QString llrawproc = withoutCComments(readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c")));
    ASSERT_FALSE(llrawproc.isEmpty());
    ASSERT_EQ(std::string(), backendAcquisitionsWithoutADrain(llrawproc).join(QStringLiteral(", ")).toStdString());
    // Mutants: a site's drain removed, or moved after its first backend touch, is reported.
    const QString clipDims = QStringLiteral("    llrawproc_gpu_recon_drain_deferred_releases_locked();\n"
                                            "    refusals = g_llrawproc_gpu_export_backend.clip_dims_change_refusals;\n");
    ASSERT_EQ(1, (int)backendAcquisitionsWithoutADrain(
                     replacedOnce(llrawproc, clipDims,
                                  QStringLiteral("    refusals = g_llrawproc_gpu_export_backend.clip_dims_change_refusals;\n")))
                     .size());
    const QString install = QStringLiteral("    llrawproc_gpu_recon_drain_deferred_releases_locked();\n"
                                           "    llrawproc_gpu_export_backend_release(g);\n");
    ASSERT_EQ(1, (int)backendAcquisitionsWithoutADrain(
                     replacedOnce(llrawproc, install,
                                  QStringLiteral("    llrawproc_gpu_export_backend_release(g);\n"
                                                 "    llrawproc_gpu_recon_drain_deferred_releases_locked();\n")))
                     .size());
    // ...and a new acquisition site without one is reported.
    const QString added = llrawproc + QStringLiteral(
        "\nstatic int a_new_site(void)\n{\n"
        "    pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex);\n"
        "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n    return 0;\n}\n");
    ASSERT_EQ(1, (int)backendAcquisitionsWithoutADrain(added).size());

    // The recon run drains before it can create the backend, read the outstanding count or retain an output, and
    // once more as it ends, just before the device-loss scan that must stay the last statement before the unlock.
    const QString run = bodyOf(llrawproc, QStringLiteral("static int llrawproc_gpu_recon_run_backend("));
    ASSERT_FALSE(run.isEmpty());
    const int mainDrain = run.indexOf(QStringLiteral("llrawproc_gpu_recon_drain_deferred_releases_locked();"),
                                      run.indexOf(QStringLiteral("split_lock_acquired_s = mlv_stage_timing_now();")));
    ASSERT_TRUE(mainDrain > 0);
    ASSERT_TRUE(mainDrain < run.indexOf(QStringLiteral("if(!llrawproc_gpu_export_backend_available(prefer_playback_dll))")));
    ASSERT_TRUE(mainDrain < run.indexOf(QStringLiteral("g->retained_outstanding_count > 0")));
    ASSERT_TRUE(mainDrain < run.indexOf(QStringLiteral("g->retain_last_device_output(")));
    ASSERT_TRUE(run.contains(QStringLiteral(
        "    llrawproc_gpu_recon_drain_deferred_releases_locked();\n"
        "    llrawproc_gpu_suppress_on_device_loss_locked(telemetry_events, telemetry_event_count);\n"
        "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n")));

    // Lock order: backend mutex, then the ring mutex. The ring helpers take only the ring mutex, and the drain lets
    // it go before it calls the backend.
    for (const char * entry : {"static void llrawproc_gpu_recon_drain_deferred_releases_locked(void)",
                               "static int llrawproc_gpu_recon_queue_release(uint64_t token)",
                               "void llrpGpuPlaybackReconReleaseStats(llrpGpuReconReleaseStats_t * out, int reset_max_depth)\n{"})
    {
        const QString body = bodyOf(llrawproc, QString::fromLatin1(entry));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_TRUE(body.contains(QStringLiteral("pthread_mutex_lock(&g_llrawproc_gpu_release_ring_mutex);")));
        ASSERT_FALSE(body.contains(QStringLiteral("g_llrawproc_gpu_recon_backend_mutex")));
    }
    const QString drainBody = bodyOf(llrawproc, QStringLiteral("static void llrawproc_gpu_recon_drain_deferred_releases_locked(void)"));
    ASSERT_TRUE(drainBody.indexOf(QStringLiteral("pthread_mutex_unlock(&g_llrawproc_gpu_release_ring_mutex);"))
                < drainBody.indexOf(QStringLiteral("llrawproc_gpu_recon_release_token_locked(")));

    // The entry: the lever's trylock path and the blocking path (kill switch 0, or a full queue) run the same body.
    const QString release = bodyOf(llrawproc, QStringLiteral("int llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(uint64_t token)\n{"));
    ASSERT_FALSE(release.isEmpty());
    ASSERT_EQ(2, (int)release.count(QStringLiteral("rc = llrawproc_gpu_recon_release_token_locked(token);")));
    ASSERT_TRUE(release.indexOf(QStringLiteral("if(llrawproc_gpu_release_deferred_enabled())"))
                < release.indexOf(QStringLiteral("pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex)")));
    // PLAYBACK-BACKEND-SETTING-UI-1 r13 (adversary pass 22 A2): the blocking path takes the mutex through the wedge-aware
    // helper, and a waiter wedged while it waits queues the token as the pre-lock wedge guard does
    const QString blockingAcquire = QStringLiteral(
        "    if(!llrawproc_gpu_recon_lock_unless_wedged()) return llrawproc_gpu_recon_queue_release(token);");
    const QString blockingBody = QStringLiteral(
        "    llrawproc_gpu_recon_drain_deferred_releases_locked();\n"
        "    rc = llrawproc_gpu_recon_release_token_locked(token);\n"
        "    pthread_mutex_unlock(&g_llrawproc_gpu_recon_backend_mutex);\n");
    ASSERT_TRUE(release.contains(blockingAcquire));
    ASSERT_TRUE(release.contains(blockingBody));
    ASSERT_TRUE(release.indexOf(blockingAcquire) < release.indexOf(blockingBody));
    ASSERT_FALSE(release.contains(QStringLiteral("pthread_mutex_lock(&g_llrawproc_gpu_recon_backend_mutex)")));
    // The count drains first, so the prewarm line and the session summary see what the blocking release gave.
    ASSERT_TRUE(bodyOf(llrawproc, QStringLiteral("int llrpGpuPlaybackReconRetainedOutstandingCount(void)\n{\n    int count;"))
                    .contains(QStringLiteral("llrawproc_gpu_recon_drain_deferred_releases_locked();\n"
                                             "    count = g_llrawproc_gpu_export_backend.retained_outstanding_count;")));
    // The kill switch is read once (a cache), default on, and both build variants define the stats call.
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("const char * v = getenv(\"MLVAPP_GPU_RECON_RELEASE_DEFERRED\");")));
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("if(g_llrawproc_gpu_release_deferred_env_cache < 0)")));
    ASSERT_EQ(2, (int)llrawproc.count(QStringLiteral("void llrpGpuPlaybackReconReleaseStats(llrpGpuReconReleaseStats_t * out, int reset_max_depth)\n{")));

    // MainWindow emits the engagement once per session, beside the other session summaries.
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(1, (int)mw.count(QStringLiteral("\"playback_smoke.recon_release session=%1 deferred_enabled=%2 deferred=%3 sync=%4 \"")));
    ASSERT_TRUE(mw.contains(QStringLiteral("\"drained=%5 max_depth=%6 outstanding_at_stop=%7\" )")));
    ASSERT_EQ(1, (int)mw.count(QStringLiteral("llrpGpuPlaybackReconReleaseStats( &releaseStats, 1 );")));
}

// PLAYBACK-BACKEND-SETTING-UI-1 r20 (adversary aa73021f:A6): two pre-GL startup losses store no identity. A card read that holds
// two cards cannot say which one CUDA's device 0 was, so it records nothing and the flag stays; recording the first one listed
// let removing that (healthy) card read as a change and lifted suppression on the failing card. Checked over every generated
// read (0 to 3 entries from a pool, every GL identity) against a rule stated by hand: record iff the read's usable cards name
// one card at one driver (then that card), or the read has none and GL names one (then GL).
TEST(GpuDeviceLossBreaker, AnUnknownStoredIdentityIsRecordedOnlyFromOneCard)
{
    using Id = core::GpuIdentity;
    using V = core::IdentityVerdict;
    const Id blank;
    const Id rtx3060 = {"NVIDIA GeForce RTX 3060", "610.74"};
    const Id rtx4090 = {"NVIDIA GeForce RTX 4090", "610.74"};
    // The adversary's input: both cards listed, the 3060 first; then the 3060 removed.
    ASSERT_TRUE(core::checkIdentity(blank, {rtx3060, rtx4090}, blank).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(blank, {rtx3060, rtx4090}, true, blank).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(blank, {rtx4090, rtx3060}, rtx3060).verdict == V::Keep);
    const core::IdentityCheck after = core::checkIdentity(blank, {rtx4090}, true, blank);
    ASSERT_TRUE(after.verdict == V::Record);
    ASSERT_EQ(rtx4090.renderer, after.record.renderer);

    const std::vector<Id> pool = {
        {"NVIDIA GeForce RTX 3060", "610.74"},           {"NVIDIA GeForce RTX 3060|PCIe|SSE2", "610.74"},
        {"NVIDIA GeForce RTX 3060", "611.02"},           {"NVIDIA GeForce RTX 4090|PCIe|SSE2", "610.74"},
        {"Intel(R) UHD Graphics 770", "4.6.0 - Build 31.0.101.4502"}, {"", ""}};
    // By hand: which card and driver each entry is (-1 = not a usable NVIDIA identity). 0 and 1 are one card at one driver.
    const int identityOf[] = {0, 0, 1, 2, -1, -1};
    const int n = static_cast<int>(pool.size());
    int cases = 0, ambiguous = 0, recorded = 0;
    for (const Id & unknown : {blank, Id{"", "610.74"}, Id{"Intel(R) UHD Graphics 770", "1.0"}})
    {
        for (int length = 0; length <= 3; ++length)
        {
            int total = 1;
            for (int i = 0; i < length; ++i) total *= n;
            for (int code = 0; code < total; ++code)
            {
                std::vector<Id> cards;
                std::vector<int> seen;
                for (int i = 0, rest = code; i < length; ++i, rest /= n)
                {
                    cards.push_back(pool[rest % n]);
                    const int id = identityOf[rest % n];
                    if (id >= 0 && std::find(seen.begin(), seen.end(), id) == seen.end()) seen.push_back(id);
                }
                for (int g = 0; g < n; ++g)
                {
                    for (const bool complete : {false, true})
                    {
                        ++cases;
                        const core::IdentityCheck got = core::checkIdentity(unknown, cards, complete, pool[g]);
                        const std::string tag = "cards=" + std::to_string(code) + "/" + std::to_string(length) + " gl="
                            + std::to_string(g) + (complete ? " complete" : "");
                        // the identity recorded; -1 = Keep; -2 = Changed: a complete read with no card and no GL card shows the
                        // card the loss was on (an NVIDIA card, whatever it was) is gone (a3ad0e1d:A7 sibling)
                        int want = -1;
                        if (seen.size() == 1) want = seen.front();
                        else if (seen.empty() && identityOf[g] >= 0) want = identityOf[g];
                        else if (seen.empty() && complete) want = -2;
                        if (seen.size() > 1) ++ambiguous;
                        int gotId = got.verdict == V::Changed ? -2 : -1;
                        if (got.verdict == V::Record)
                        {
                            ++recorded;
                            for (int p = 0; p < n; ++p)
                                if (pool[p].renderer == got.record.renderer && pool[p].driver == got.record.driver) gotId = identityOf[p];
                        }
                        ASSERT_EQ(tag + " want=" + std::to_string(want), tag + " want=" + std::to_string(gotId));
                    }
                }
            }
        }
    }
    ASSERT_TRUE(cases > 5000);
    ASSERT_TRUE(ambiguous > 500);
    ASSERT_TRUE(recorded > 500);
}

// r20 (adversary a3ad0e1d:A7): a card read that reached the end of the adapter list, having read a hardware adapter, holds every
// card the machine has. Without the stored card it proves the card gone, also when it holds no NVIDIA card (the RTX 3060 was
// replaced by an AMD card), which an empty list of an incomplete read never does. Checked over every generated read and GL
// identity: the completed read changes the verdict only where it holds no usable card, and only from Keep to Changed.
TEST(GpuDeviceLossBreaker, ACompleteCardReadWithoutTheStoredCardClearsEvenWithNoNvidiaCard)
{
    using Id = core::GpuIdentity;
    using V = core::IdentityVerdict;
    const Id stored = {"NVIDIA GeForce RTX 3060|PCIe|SSE2", "610.74"};
    const Id blank;
    const Id amd = {"AMD Radeon RX 7800 XT", "31.0.24027.1012"};
    ASSERT_TRUE(core::checkIdentity(stored, {}, true, blank).verdict == V::Changed);    // the adversary's input
    ASSERT_TRUE(core::checkIdentity(stored, {}, true, amd).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(stored, {}, false, blank).verdict == V::Keep);      // a failed read stays unknown
    ASSERT_TRUE(core::checkIdentity(stored, {}, blank).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {Id{"NVIDIA GeForce RTX 3060", "610.74"}}, true, blank).verdict == V::Keep);
    ASSERT_TRUE(core::checkIdentity(stored, {}, true, Id{"NVIDIA GeForce RTX 3060", "610.74"}).verdict == V::Keep);
    // An unknown stored identity: a complete read with no NVIDIA card still shows the loss's card gone; a failed one does not.
    ASSERT_TRUE(core::checkIdentity(blank, {}, true, blank).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(blank, {}, true, amd).verdict == V::Changed);
    ASSERT_TRUE(core::checkIdentity(blank, {}, false, blank).verdict == V::Keep);

    const std::vector<Id> pool = {
        {"NVIDIA GeForce RTX 3060", "610.74"}, {"NVIDIA GeForce RTX 3060", "611.02"}, {"NVIDIA GeForce RTX 4090", "610.74"},
        amd, blank};
    const bool usable[] = {true, true, true, false, false};
    const int n = static_cast<int>(pool.size());
    int cases = 0, flipped = 0;
    for (int length = 0; length <= 3; ++length)
    {
        int total = 1;
        for (int i = 0; i < length; ++i) total *= n;
        for (int code = 0; code < total; ++code)
        {
            std::vector<Id> cards;
            bool anyUsable = false;
            for (int i = 0, rest = code; i < length; ++i, rest /= n)
            {
                cards.push_back(pool[rest % n]);
                anyUsable = anyUsable || usable[rest % n];
            }
            for (int g = 0; g < n; ++g)
            {
                ++cases;
                const V legacy = core::checkIdentity(stored, cards, pool[g]).verdict;
                ASSERT_TRUE(legacy == core::checkIdentity(stored, cards, false, pool[g]).verdict);
                const V full = core::checkIdentity(stored, cards, true, pool[g]).verdict;
                const bool glShowsStoredCard = g == 0 || g == 1;
                if (anyUsable || glShowsStoredCard)
                {
                    ASSERT_TRUE(full == legacy);
                }
                else
                {
                    ASSERT_TRUE(legacy == V::Keep);
                    ASSERT_TRUE(full == V::Changed);
                    ++flipped;
                }
            }
        }
    }
    ASSERT_TRUE(cases > 700);
    ASSERT_TRUE(flipped > 20);
}
