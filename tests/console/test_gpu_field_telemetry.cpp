// GPU-FIELD-TELEMETRY-1: the local GPU field log. Pins (1) the per-stage aggregate -- exact count,
// max, over_500ms, errors and sum, and p95 from the launch timer's fixed log-bucket histogram, over
// (input, expected) value tables rather than timing claims; (2) rotation at the cap: .1/.2/.3 shift,
// the oldest dropped, the live file reopened; (3) the line text and its privacy: no path separator,
// no path/user/host field; (4) the env gate (ON unless 0|off|false|no) and the device-loss codes;
// (5) text censuses: every telemetry call in GpuDebayer.cpp / GpuDisplayViewport.cpp /
// GpuDisplayWindow.cpp / MainWindow.cpp
// sits under GpuFieldTelemetry::enabled(), enabled() is a function-local static, no NVML /
// nvidia-smi / machine fingerprint anywhere in telemetry, the CK / CKN / check_cuda failure branches
// note the code inside the failure branch only, and igpu_launch_timing.cuh is byte-identical to the
// base 6be0df82 (CUDA-LT-TIMING-HARDENING-1 owns it). The injected-702 capture through the real
// llrawproc seam, and install() with telemetry OFF, need llrawproc and live in pipeline_tests
// (tests/pipeline/test_gpu_field_telemetry_capture.cpp).
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/GpuFieldTelemetryCore.h"
#include "../../tools/gpu/backend/igpu_cuda_error_slot.h"

#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTextStream>

#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace GpuFieldTelemetryCore
{
// For minitest's failure message.
inline std::ostream & operator<<(std::ostream & os, WriteOutcome outcome)
{
    return os << (outcome == WriteOutcome::Written ? "Written"
                  : outcome == WriteOutcome::DroppedRotationFailed ? "DroppedRotationFailed" : "WriteFailed");
}
} // namespace GpuFieldTelemetryCore

namespace
{
namespace core = GpuFieldTelemetryCore;

// LOADER-GUARD-TOKENS-1 r3 (adversary ca0bf74b:A1): a source file with the line ends GCC reads: CRLF, LF, and a CR on its own.
// QIODevice::Text drops a lone CR, which runs the live line after a `//` comment into the comment.
QString readSourceFile(const QString & path)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    QTextStream stream(&file);
    QString text = stream.readAll();
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    return text;
}

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    return readSourceFile(path);
}

std::string readFile(const std::filesystem::path & path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

QJsonObject parseLine(const std::string & line)
{
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(QByteArray::fromStdString(line), &error);
    ASSERT_EQ(QJsonParseError::NoError, error.error);
    ASSERT_TRUE(doc.isObject());
    return doc.object();
}

// The lines that call into telemetry in `relativePath`, outside the body of `helper` (whose own
// calls are reached only through a guarded call site). Each must carry the enabled() guard.
QStringList unguardedTelemetryCallsIn(const QString & source, const QString & relativePath,
                                      const QString & helper, int * guardedOut)
{
    int helperBegin = -1;
    int helperEnd = -1;
    if (!helper.isEmpty())
    {
        helperBegin = source.indexOf(QStringLiteral("void ") + helper + QStringLiteral("("));
        ASSERT_TRUE(helperBegin >= 0);
        helperEnd = source.indexOf(QStringLiteral("\n}\n"), helperBegin);
        ASSERT_TRUE(helperEnd > helperBegin);
    }
    QStringList bad;
    int guarded = 0;
    int lineStart = 0;
    int lineNo = 0;
    while (lineStart < source.size())
    {
        int lineEnd = source.indexOf(QLatin1Char('\n'), lineStart);
        if (lineEnd < 0) lineEnd = source.size();
        ++lineNo;
        const QString line = source.mid(lineStart, lineEnd - lineStart);
        const bool insideHelper = helperBegin >= 0 && lineStart >= helperBegin && lineStart < helperEnd;
        const bool callsTelemetry = line.contains(QStringLiteral("GpuFieldTelemetry::note"))
            || line.contains(QStringLiteral("GpuFieldTelemetry::flush"))
            || line.contains(QStringLiteral("GpuFieldTelemetry::install"))
            || (!helper.isEmpty() && line.contains(helper + QStringLiteral("("))
                && !line.trimmed().startsWith(QStringLiteral("void ")));
        if (callsTelemetry && !insideHelper)
        {
            if (line.contains(QStringLiteral("if ( GpuFieldTelemetry::enabled() ) "))) ++guarded;
            else bad << QStringLiteral("%1:%2").arg(relativePath).arg(lineNo);
        }
        lineStart = lineEnd + 1;
    }
    if (guardedOut) *guardedOut = guarded;
    return bad;
}

QStringList unguardedTelemetryCalls(const QString & relativePath, const QString & helper, int * guardedOut)
{
    return unguardedTelemetryCallsIn(readRepoFile(relativePath), relativePath, helper, guardedOut);
}

// `source` with comments and string / char literals blanked to spaces (offsets kept), so brace
// matching sees code only.
QString codeOnly(const QString & source)
{
    QString code = source;
    const int n = code.size();
    int i = 0;
    while (i < n)
    {
        const QChar c = code[i];
        const QChar next = i + 1 < n ? code[i + 1] : QChar();
        if (c == QLatin1Char('/') && next == QLatin1Char('/'))
        {
            // a backslash right before the newline carries the comment on to the next line
            for (; i < n && (code[i] != QLatin1Char('\n') || source[i - 1] == QLatin1Char('\\')); ++i)
                if (code[i] != QLatin1Char('\n')) code[i] = QLatin1Char(' ');
        }
        else if (c == QLatin1Char('/') && next == QLatin1Char('*'))
        {
            // LOADER-GUARD-TOKENS-1 r2 (fable r1 B1): the opener's own star never closes it, so the search starts after both
            code[i++] = QLatin1Char(' ');
            code[i++] = QLatin1Char(' ');
            while (i < n && !(code[i] == QLatin1Char('*') && i + 1 < n && code[i + 1] == QLatin1Char('/')))
            {
                if (code[i] != QLatin1Char('\n')) code[i] = QLatin1Char(' ');
                ++i;
            }
            if (i < n) code[i++] = QLatin1Char(' ');
            if (i < n) code[i++] = QLatin1Char(' ');
        }
        else if (c == QLatin1Char('"') || c == QLatin1Char('\''))
        {
            ++i;
            while (i < n && code[i] != c && code[i] != QLatin1Char('\n'))
            {
                if (code[i] == QLatin1Char('\\') && i + 1 < n) code[i++] = QLatin1Char(' ');
                code[i++] = QLatin1Char(' ');
            }
            ++i;
        }
        else
        {
            ++i;
        }
    }
    return code;
}

// The innermost '{' still open at `pos`, or -1.
int enclosingOpen(const QString & code, int pos)
{
    int depth = 0;
    for (int i = pos - 1; i >= 0; --i)
    {
        if (code[i] == QLatin1Char('}')) ++depth;
        else if (code[i] == QLatin1Char('{'))
        {
            if (depth == 0) return i;
            --depth;
        }
    }
    return -1;
}

int matchingOpen(const QString & code, int close)
{
    return enclosingOpen(code, close);
}

// The statement head that opens the block at `open`: the code back to the previous ';', '{' or
// '}' (that position is returned in *stopOut), whitespace and macro line continuations folded.
QString blockHeader(const QString & code, int open, int * stopOut)
{
    int i = open - 1;
    while (i >= 0 && code[i] != QLatin1Char(';') && code[i] != QLatin1Char('{') && code[i] != QLatin1Char('}')) --i;
    if (stopOut) *stopOut = i;
    QString head = code.mid(i + 1, open - i - 1);
    head.replace(QLatin1Char('\\'), QLatin1Char(' '));
    return head.simplified();
}

bool isFailureTest(const QString & head)
{
    return (head.startsWith(QStringLiteral("if")) || head.startsWith(QStringLiteral("else if")))
        && (head.contains(QStringLiteral("!= cudaSuccess")) || head.contains(QStringLiteral("!=cudaSuccess")));
}

// GPU-FIELD-TELEMETRY-1 r3 (CENSUS-BRACE-SCOPE): a note is in a failure branch only when the block
// that holds it is opened by an rc != cudaSuccess test (directly, or through nested if-blocks), or
// is the else arm of an rc == cudaSuccess test, or the note is the body of a braceless
// `if (x != cudaSuccess)` on its own line. A note after an early-return check
// (`if (e != cudaSuccess) return ...; IGPU_CUDA_ERROR_NOTE(...)`) sits in the enclosing success
// path and is reported.
bool noteIsInFailureBranch(const QString & source, const QString & code, int pos)
{
    const int lineStart = source.lastIndexOf(QLatin1Char('\n'), pos) + 1;
    const QString before = code.mid(lineStart, pos - lineStart).trimmed();
    if (QRegularExpression(QStringLiteral("^if\\s*\\(.*!=\\s*cudaSuccess\\s*\\)$")).match(before).hasMatch()) return true;
    if (!before.isEmpty()) return false; // anything else before it on its line is not a branch head
    int open = enclosingOpen(code, pos);
    while (open >= 0)
    {
        int stop = -1;
        const QString head = blockHeader(code, open, &stop);
        if (head == QStringLiteral("else"))
        {
            if (stop < 0 || code[stop] != QLatin1Char('}')) return false;
            int ifStop = -1;
            const QString ifHead = blockHeader(code, matchingOpen(code, stop), &ifStop);
            return ifHead.startsWith(QStringLiteral("if")) && ifHead.contains(QStringLiteral("== cudaSuccess"));
        }
        if (isFailureTest(head)) return true;
        if (!head.startsWith(QStringLiteral("if")) && !head.startsWith(QStringLiteral("else if"))) return false;
        open = enclosingOpen(code, open);
    }
    return false;
}

// Every IGPU_CUDA_ERROR_NOTE( and (r7) IGPU_CUDA_ERROR_NOTE_EVALUATED( in `source` outside a
// failure branch, as label:line.
QStringList notesOutsideFailureBranch(const QString & source, const QString & label)
{
    const QString code = codeOnly(source);
    QStringList bad;
    for (const QString & needle : {QStringLiteral("IGPU_CUDA_ERROR_NOTE("), QStringLiteral("IGPU_CUDA_ERROR_NOTE_EVALUATED(")})
    {
        for (int pos = source.indexOf(needle); pos >= 0; pos = source.indexOf(needle, pos + 1))
        {
            if (!noteIsInFailureBranch(source, code, pos))
                bad << QStringLiteral("%1:%2").arg(label).arg(source.left(pos).count(QLatin1Char('\n')) + 1);
        }
    }
    return bad;
}

// r7: one entry `{(int)code, "site"}` of an igpu_cuda_error_slot::Evaluated array, which a GL copy's
// failure branch hands to IGPU_CUDA_ERROR_NOTE_EVALUATED (each entry is one note site).
const QRegularExpression & evaluatedEntry()
{
    static const QRegularExpression re(QStringLiteral("\\{\\(int\\)\\w+, \"([^\"]+)\"\\},"));
    return re;
}

// Note sites: each IGPU_CUDA_ERROR_NOTE( plus (r7) each evaluated entry.
int noteSites(const QString & source)
{
    int sites = (int)source.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE("));
    for (QRegularExpressionMatchIterator it = evaluatedEntry().globalMatch(source); it.hasNext(); it.next()) ++sites;
    return sites;
}

// The whole failure census over the recon and AMaZE sources: exact note-site counts (17 recon: CK,
// CKN and 15 explicit sites, r4 adding preupload:set_device, r7 create:event_create; 22 AMaZE; r7
// moved the GL copies' copy/unmap/unregister sites into evaluated entries, 2 recon and 12 AMaZE) and
// every note inside a failure branch. r8 (sol r7 blocker + class sweep): recon 27 = 24 macro notes
// (+9: preupload free_host x2, free_device, event_destroy x2, stream_destroy, reclaim_query;
// run:preupload_query, run:preupload_elapsed) + 3 evaluated entries (+ gl_r16:mapped_array); AMaZE
// 38 = 6 macro notes (the four map notes and gl_rgba16:register moved into evaluated entries, +
// gl_rgba16_post_wb:free) + 32 evaluated entries (+20: map-failure unregisters, mapped_array, frees,
// catch-path cleanups).
// PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1: AMaZE 49 = 17 macro notes (+11: the Row 0 probe's host_alloc,
// device_pointer, sm_clock, event_create, elapsed, event_start, event_join; the Row K kick's stream, host_alloc,
// launch, submit) + the same 32 evaluated entries.
// DUALISO-GPU-AMAZE-RECON-CUDA-1 (r2 adversary A3 sibling, r4 census): recon 28 = 25 macro notes (+1: the
// IGPU_LUT_ALLOC macro in igpu_recon_set_luts, which re-derives lut_allocated_bytes after every allocation, a failed
// one included, so it cannot reuse CK and notes the failed allocation's code in its own rc != cudaSuccess block)
// + the same 3 evaluated entries.
// CUDA-DUALISO-1457-60P-FULLRES-GAP-1 (r4 offload split): +7 macro notes (offload:realloc_wait, offload:realloc_copy_wait,
// offload:copy_done_record, offload:copy_done_fallback_sync, offload:slot_wait, offload:error_tile_drain,
// offload:error_slot_drain), each in its rc != cudaSuccess branch -> AMaZE 56 = 24 macro + 32 evaluated.
constexpr int kReconNotes = 28;
constexpr int kAmazeNotes = 59;

QStringList failureCensus(const QString & recon, const QString & amaze)
{
    QStringList problems;
    const int reconNotes = noteSites(recon);
    const int amazeNotes = noteSites(amaze);
    if (reconNotes != kReconNotes) problems << QStringLiteral("recon notes %1 != %2").arg(reconNotes).arg(kReconNotes);
    if (amazeNotes != kAmazeNotes) problems << QStringLiteral("amaze notes %1 != %2").arg(amazeNotes).arg(kAmazeNotes);
    problems << notesOutsideFailureBranch(recon, QStringLiteral("recon"));
    problems << notesOutsideFailureBranch(amaze, QStringLiteral("amaze"));
    return problems;
}

QString replacedOnce(const QString & source, const QString & from, const QString & to)
{
    const int at = source.indexOf(from);
    ASSERT_TRUE(at >= 0);
    ASSERT_EQ(-1, source.indexOf(from, at + 1));
    QString out = source;
    out.replace(at, from.size(), to);
    return out;
}

// r4: the text of the one function whose definition starts with `signature`, to its closing brace.
QString functionText(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    ASSERT_TRUE(at >= 0);
    ASSERT_EQ(-1, source.indexOf(signature, at + 1));
    const QString code = codeOnly(source);
    const int open = code.indexOf(QLatin1Char('{'), at);
    ASSERT_TRUE(open > at);
    int depth = 0;
    for (int i = open; i < code.size(); ++i)
    {
        if (code[i] == QLatin1Char('{')) ++depth;
        else if (code[i] == QLatin1Char('}') && --depth == 0) return source.mid(at, i + 1 - at);
    }
    ASSERT_TRUE(false);
    return QString();
}

// r4 (sol r2 blockers 1 and 2): the preupload-channel census. The slot routes a note by its site,
// "preupload:" to the preupload channel. Every note in the preupload entry and its two helpers must
// name such a site, every such site must sit in one of them (5: malloc_host, malloc_device,
// runtime_create, submit, set_device; r8 class sweep 12: + free_host x2, free_device,
// event_destroy x2, stream_destroy, reclaim_query), and no CUDA failure there may return without a
// note.
constexpr int kPreuploadNotes = 12;

QStringList preuploadChannelCensus(const QString & recon)
{
    QStringList problems;
    const QRegularExpression note(QStringLiteral("IGPU_CUDA_ERROR_NOTE\\(\\s*\\w+\\s*,\\s*\"([^\"]*)\"\\s*\\)"));
    const QRegularExpression bareReturn(QStringLiteral("!=\\s*cudaSuccess\\s*\\)\\s*return\\b"));
    int inPreuploadCode = 0;
    for (const char * signature : {"static int ensure_preupload_slot_storage(", "static int ensure_preupload_runtime(",
                                   "int igpu_recon_preupload_frame("})
    {
        const QString body = functionText(recon, QString::fromLatin1(signature));
        int literal = 0;
        for (QRegularExpressionMatchIterator it = note.globalMatch(body); it.hasNext();)
        {
            const QString site = it.next().captured(1);
            ++literal;
            if (site.startsWith(QStringLiteral("preupload:"))) ++inPreuploadCode;
            else problems << QStringLiteral("render-channel site in preupload code: %1").arg(site);
        }
        if (literal != (int)body.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE(")))
            problems << QStringLiteral("preupload note without a literal site");
        if (bareReturn.match(body).hasMatch())
            problems << QStringLiteral("preupload CUDA failure returns without a note");
    }
    int preuploadSites = 0;
    for (QRegularExpressionMatchIterator it = note.globalMatch(recon); it.hasNext();)
        if (it.next().captured(1).startsWith(QStringLiteral("preupload:"))) ++preuploadSites;
    if (preuploadSites != kPreuploadNotes)
        problems << QStringLiteral("preupload notes %1 != %2").arg(preuploadSites).arg(kPreuploadNotes);
    if (inPreuploadCode != preuploadSites)
        problems << QStringLiteral("preupload sites outside preupload code: %1").arg(preuploadSites - inPreuploadCode);
    return problems;
}

std::uintmax_t bytesUnder(const std::filesystem::path & dir)
{
    std::uintmax_t total = 0;
    std::error_code ec;
    for (const auto & entry : std::filesystem::recursive_directory_iterator(dir, ec))
        if (entry.is_regular_file(ec)) total += entry.file_size(ec);
    return total;
}

core::StageEntry stageFrom(const std::vector<double> & ms, int errorsWithCode702)
{
    core::StageMap map;
    for (double v : ms) map.add("recon", "recon:run", v, 0);
    for (int i = 0; i < errorsWithCode702; ++i) map.add("recon", "recon:run", -1.0, 702);
    ASSERT_EQ(1, (int)map.entries().size());
    return map.entries().begin()->second;
}

} // namespace

TEST(GpuFieldTelemetry, EnvGateIsOnUnlessExplicitlyOff)
{
    struct Case { const char * value; bool on; };
    const Case cases[] = {
        {nullptr, true}, {"", true}, {"1", true}, {"on", true}, {"yes", true}, {"2", true},
        {"0", false}, {"off", false}, {"OFF", false}, {"false", false}, {"False", false},
        {"no", false}, {" 0 ", false}, {"no\n", false},
    };
    for (const Case & c : cases) ASSERT_EQ(c.on, core::parseEnabled(c.value));
    ASSERT_EQ(std::string("MLVAPP_GPU_TELEMETRY"), std::string(core::kEnvEnable));
}

TEST(GpuFieldTelemetry, DeviceLossCodes)
{
    struct Case { int code; bool loss; };
    const Case cases[] = {
        {700, true}, {702, true}, {719, true}, {999, true},
        {0, false}, {1, false}, {2, false}, {3, false}, {701, false}, {715, false},
    };
    for (const Case & c : cases) ASSERT_EQ(c.loss, core::isDeviceLossCode(c.code));
}

TEST(GpuFieldTelemetry, HistogramBucketsAreHalfOpenQuarterOctaves)
{
    // Bucket precision: bucket k >= 1 spans [0.01 * 2^((k-1)/4), 0.01 * 2^(k/4)) ms, a factor of
    // 2^(1/4) ~ 1.19; bucket 0 is everything under 0.01 ms and the last bucket everything from
    // ~119 s up. A value table, not a timing claim.
    struct Case { double ms; int bucket; };
    const Case cases[] = {
        {0.0, 0}, {0.005, 0}, {0.01, 1}, {0.0118, 1}, {0.0119, 2}, {1.0, 27},
        {600.0, 64}, {655.36, 65}, {2100.0, 71}, {200000.0, IGPU_LT_HIST_BUCKETS - 1},
    };
    for (const Case & c : cases) ASSERT_EQ(c.bucket, igpu_lt_hist_bucket(c.ms));
    ASSERT_NEAR(0.01, igpu_lt_hist_upper_ms(0), 1e-12);
    ASSERT_NEAR(655.36, igpu_lt_hist_upper_ms(64), 1e-9);
}

TEST(GpuFieldTelemetry, StageAggregateValueTable)
{
    // (inputs, expected) rows: exact count / max / over_500ms / errors / sum; p95 is the upper edge
    // of the bucket holding the nearest-rank sample, capped at the exact max, so the true p95 <=
    // reported < 1.19x the true p95.
    struct Row
    {
        std::vector<double> ms;
        int errors;
        unsigned long long count;
        double max;
        unsigned long long over500;
        double sum;
        double p95;
    };
    std::vector<double> hundred;
    for (int i = 1; i <= 100; ++i) hundred.push_back(double(i));
    std::vector<double> mostlyFast(18, 1.0);
    mostlyFast.push_back(600.0);
    mostlyFast.push_back(2100.0);
    const Row rows[] = {
        // one sample: p95 is capped to the exact max (its bucket edge is 2204.35)
        {{2100.0}, 0, 1, 2100.0, 1, 2100.0, 2100.0},
        // rank 19 of 20 = 600 ms -> bucket 64's upper edge 655.36
        {mostlyFast, 1, 21, 2100.0, 2, 2718.0, 655.36},
        // rank 95 of 100 = 95 ms -> bucket 53's upper edge 0.01 * 2^13.25
        {hundred, 0, 100, 100.0, 0, 5050.0, 97.41979},
        // 500 ms counts as over (>= the threshold), 499.999 does not
        {{499.999, 500.0}, 0, 2, 500.0, 1, 999.999, 500.0},
    };
    for (const Row & r : rows)
    {
        const core::StageEntry e = stageFrom(r.ms, r.errors);
        ASSERT_EQ(r.count, e.stats.count);
        ASSERT_NEAR(r.max, e.stats.max_ms, 1e-9);
        ASSERT_EQ(r.over500, e.stats.over_min);
        ASSERT_EQ((unsigned long long)r.errors, e.stats.errors);
        ASSERT_NEAR(r.sum, e.stats.sum_ms, 1e-6);
        ASSERT_NEAR(r.p95, core::stageP95(e), 1e-4);
    }
}

TEST(GpuFieldTelemetry, StageThatOnlyFaultedHasZeroTimes)
{
    const core::StageEntry e = stageFrom({}, 2);
    ASSERT_EQ(2ull, e.stats.count);
    ASSERT_EQ(2ull, e.stats.errors);
    ASSERT_EQ(0ull, e.hist.total);
    ASSERT_NEAR(0.0, core::stageP95(e), 1e-12);
    ASSERT_EQ(std::string("{\"schema\":\"gpu-field-telemetry.v1\",\"kind\":\"stage\",\"session_id\":\"s1\","
                          "\"utc\":\"2026-10-12T09:00:00.000Z\",\"dll\":\"recon\",\"stage\":\"recon:run\","
                          "\"count\":2,\"max_ms\":0.000,\"p95_ms\":0.000,\"over_500ms\":0,\"errors\":2,"
                          "\"sum_ms\":0.000}"),
              core::formatStage("s1", "2026-10-12T09:00:00.000Z", e));
}

TEST(GpuFieldTelemetry, RotationShiftsKeepsThreeAndReopensTheLiveFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const std::filesystem::path live =
        std::filesystem::path(dir.path().toStdWString()) / core::kLogFileName;
    const std::uintmax_t cap = 16; // every generation below is 21 bytes
    auto generation = [](int g) { return std::string("generation-") + std::to_string(g) + "-pad"; };

    ASSERT_FALSE(core::rotateIfNeeded(live, cap, 3)); // nothing there yet
    for (int g = 1; g <= 5; ++g)
    {
        if (g > 1) ASSERT_TRUE(core::rotateIfNeeded(live, cap, 3));
        ASSERT_TRUE(core::appendLines(live, {generation(g)}));
    }
    ASSERT_EQ(generation(5) + "\n", readFile(live));
    ASSERT_EQ(generation(4) + "\n", readFile(core::rotatedPath(live, 1)));
    ASSERT_EQ(generation(3) + "\n", readFile(core::rotatedPath(live, 2)));
    ASSERT_EQ(generation(2) + "\n", readFile(core::rotatedPath(live, 3)));
    ASSERT_FALSE(std::filesystem::exists(core::rotatedPath(live, 4))); // generation 1 was dropped

    // Under the cap: no rotation, the live file keeps growing.
    ASSERT_FALSE(core::rotateIfNeeded(live, 1024, 3));
    ASSERT_TRUE(core::appendLines(live, {"more"}));
    ASSERT_EQ(generation(5) + "\nmore\n", readFile(live));
    ASSERT_EQ(std::string("gpu-field-telemetry.jsonl"), std::string(core::kLogFileName));
    ASSERT_EQ(1048576ull, (unsigned long long)core::kRotateBytes);
    ASSERT_EQ(3, core::kRotateKeep);
}

TEST(GpuFieldTelemetry, SanitizeMapsSeparatorsQuotesAndControls)
{
    struct Case { const char * in; const char * out; };
    const Case cases[] = {
        {"NVIDIA GeForce RTX 3060 Laptop GPU/PCIe/SSE2", "NVIDIA GeForce RTX 3060 Laptop GPU|PCIe|SSE2"},
        {"C:\\Users\\someone\\clip.MLV", "C:|Users|someone|clip.MLV"},
        {"say \"hi\"\n\t", "say 'hi'  "},
        {nullptr, ""},
    };
    for (const Case & c : cases) ASSERT_EQ(std::string(c.out), core::sanitize(c.in));
    ASSERT_EQ(std::string("abc"), core::sanitize("abcdef", 3));
}

TEST(GpuFieldTelemetry, IdentityParsers)
{
    ASSERT_EQ(std::string("610.74"), core::driverFromGlVersion("4.6.0 NVIDIA 610.74"));
    ASSERT_EQ(std::string("4.6 - Build 31.0.101.5186"), core::driverFromGlVersion("4.6 - Build 31.0.101.5186"));
    ASSERT_EQ(std::string(""), core::driverFromGlVersion(nullptr));
    ASSERT_EQ(std::string("NVIDIA GeForce RTX 3060 Laptop GPU"),
              core::gpuModelFromCudaDescribe("CUDA / NVIDIA GeForce RTX 3060 Laptop GPU"));
    ASSERT_EQ(std::string("NVIDIA GeForce RTX 4090"), core::gpuModelFromCudaDescribe("CUDA AMaZE / NVIDIA GeForce RTX 4090"));
    ASSERT_EQ(std::string("fake-test-backend (no GPU, C-seam only)"),
              core::gpuModelFromCudaDescribe("fake-test-backend (no GPU, C-seam only)"));
    ASSERT_EQ(std::string("unsupported"), core::glResetStrategyName(false, 0x8252));
    ASSERT_EQ(std::string("lose_context"), core::glResetStrategyName(true, 0x8252));
    ASSERT_EQ(std::string("none"), core::glResetStrategyName(true, 0x8261));
    ASSERT_EQ(std::string("unknown"), core::glResetStrategyName(true, 0));
    ASSERT_EQ(std::string("no_error"), core::glResetStatusName(0));
    ASSERT_EQ(std::string("guilty_context_reset"), core::glResetStatusName(0x8253));
    ASSERT_EQ(std::string("innocent_context_reset"), core::glResetStatusName(0x8254));
    ASSERT_EQ(std::string("unknown_context_reset"), core::glResetStatusName(0x8255));
}

TEST(GpuFieldTelemetry, LinesCarryTheFieldsAndNoPrivateData)
{
    core::SessionInfo s;
    s.sessionId = "0123456789abcdef";
    s.startUtc = "2026-10-12T09:00:00.000Z";
    s.appBuild = "1.15.0.0+6be0df82ae54";
    s.osBuild = "10.0.26100";
    s.gpuModel = "NVIDIA GeForce RTX 3060 Laptop GPU";
    s.gpuDriver = core::driverFromGlVersion("4.6.0 NVIDIA 610.74");
    s.glRenderer = core::sanitize("NVIDIA GeForce RTX 3060 Laptop GPU/PCIe/SSE2");
    s.glVendor = "NVIDIA Corporation";
    s.glVersion = "4.6.0 NVIDIA 610.74";
    s.glResetStrategy = core::glResetStrategyName(false, 0);
    s.glResetStatus = "not_queried";
    s.launchTimingEnv = "enabled=unset min_ms=unset";
    core::ClipInfo clip;
    clip.width = 1920;
    clip.height = 804;
    clip.bitsPerPixel = 14;
    clip.compressed = true;
    clip.dualIsoGpu = true;
    clip.clipHash = "a1b2c3d4e5f6";
    core::Fault f;
    f.dll = "recon";
    f.stage = "recon:run";
    f.rc = -1;
    f.cudaCode = 702;
    f.cudaName = "cudaErrorLaunchTimeout";
    f.site = core::sanitize("IGPU_LT_SYNC_CALL(\"run:ev_after_dl\", cudaEventSynchronize(b->ev_after_dl)) /x\\y", 95);
    f.utcMs = 1791774588083.125;
    f.deliveredUtcMs = 1791774590000.5;
    core::SystemLogResult sys;
    sys.status = "ok";
    sys.nvlddmkm153.count = 1;
    sys.nvlddmkm153.firstUtc = sys.nvlddmkm153.lastUtc = "2026-10-11T07:09:48.1234567Z";
    const std::string utc = "2026-10-12T09:00:01.000Z";

    const std::vector<std::string> lines = {
        core::formatHeader(s, utc),
        core::formatFlush(s.sessionId, utc, "after_fault", 2, 0),
        core::formatClip(s.sessionId, utc, clip),
        core::formatFault(s.sessionId, utc, f),
        core::formatSystemLog(s.sessionId, utc, "after_fault", sys),
        core::formatRecovery(s.sessionId, utc, "cuda_context", "reset_ok"),
    };
    const QRegularExpression privateKey(QStringLiteral("\"[a-z_]*(path|user|host|serial|message)[a-z_]*\":"));
    for (const std::string & line : lines)
    {
        ASSERT_EQ(std::string::npos, line.find('/'));
        ASSERT_EQ(std::string::npos, line.find('\\'));
        ASSERT_FALSE(QString::fromStdString(line).contains(privateKey));
        const QJsonObject o = parseLine(line);
        ASSERT_EQ(std::string("gpu-field-telemetry.v1"), o.value(QStringLiteral("schema")).toString().toStdString());
        ASSERT_EQ(std::string("0123456789abcdef"), o.value(QStringLiteral("session_id")).toString().toStdString());
    }

    const QJsonObject header = parseLine(lines[0]);
    const QStringList headerKeys = {
        "schema", "kind", "session_id", "utc", "start_utc", "app_build", "os_build", "gpu_model",
        "gpu_driver", "gl_renderer", "gl_vendor", "gl_version", "gl_reset_strategy", "gl_reset_status",
        "launch_timing_env", "upload"};
    ASSERT_EQ(headerKeys.size(), header.keys().size());
    for (const QString & k : headerKeys) ASSERT_TRUE(header.contains(k));
    ASSERT_EQ(std::string("none"), header.value(QStringLiteral("upload")).toString().toStdString());
    ASSERT_EQ(std::string("610.74"), header.value(QStringLiteral("gpu_driver")).toString().toStdString());
    ASSERT_EQ(std::string("unsupported"), header.value(QStringLiteral("gl_reset_strategy")).toString().toStdString());

    ASSERT_EQ(std::string("{\"schema\":\"gpu-field-telemetry.v1\",\"kind\":\"clip\",\"session_id\":\"0123456789abcdef\","
                          "\"utc\":\"2026-10-12T09:00:01.000Z\",\"width\":1920,\"height\":804,\"bits_per_pixel\":14,"
                          "\"compressed\":true,\"dual_iso_gpu\":true,\"clip_hash\":\"a1b2c3d4e5f6\"}"),
              lines[2]);
    const QJsonObject fault = parseLine(lines[3]);
    ASSERT_EQ(std::string("recon"), fault.value(QStringLiteral("dll")).toString().toStdString());
    ASSERT_EQ(std::string("recon:run"), fault.value(QStringLiteral("stage")).toString().toStdString());
    ASSERT_EQ(-1, fault.value(QStringLiteral("rc")).toInt());
    ASSERT_EQ(702, fault.value(QStringLiteral("cuda_code")).toInt());
    ASSERT_EQ(std::string("cudaErrorLaunchTimeout"), fault.value(QStringLiteral("cuda_name")).toString().toStdString());
    ASSERT_TRUE(fault.value(QStringLiteral("site")).toString().startsWith(QStringLiteral("IGPU_LT_SYNC_CALL('run:ev_after_dl'")));
    ASSERT_TRUE(fault.value(QStringLiteral("device_loss")).toBool());
    // GPU-FIELD-TELEMETRY-FAULT-UTC-STAMP-1: when noted, and when the app recorded it.
    ASSERT_NEAR(1791774588083.125, fault.value(QStringLiteral("fault_utc_ms")).toDouble(), 1e-3);
    ASSERT_NEAR(1791774590000.5, fault.value(QStringLiteral("fault_delivered_utc_ms")).toDouble(), 1e-3);
    const QJsonObject sysLine = parseLine(lines[4]);
    ASSERT_EQ(std::string("ok"), sysLine.value(QStringLiteral("status")).toString().toStdString());
    ASSERT_EQ(1, sysLine.value(QStringLiteral("nvlddmkm_153")).toObject().value(QStringLiteral("count")).toInt());
    ASSERT_EQ(0, sysLine.value(QStringLiteral("display_4101")).toObject().value(QStringLiteral("count")).toInt());
}

TEST(GpuFieldTelemetry, EveryCallSiteIsGuardedByEnabled)
{
    struct Site { const char * file; const char * helper; int guarded; };
    const Site sites[] = {
        {"platform/qt/GpuDebayer.cpp", "noteAmazeStageTelemetry", 7},
        {"platform/qt/GpuDisplayViewport.cpp", "", 1},
        {"platform/qt/GpuDisplayWindow.cpp", "", 1},
        {"platform/qt/MainWindow.cpp", "", 1},
    };
    for (const Site & site : sites)
    {
        int guarded = 0;
        const QStringList bad = unguardedTelemetryCalls(QString::fromLatin1(site.file), QString::fromLatin1(site.helper), &guarded);
        ASSERT_EQ(std::string(), bad.join(QStringLiteral("; ")).toStdString());
        ASSERT_EQ(site.guarded, guarded);
    }
    // The census sees a mutant: an unguarded call (direct, or of the helper) is reported.
    const QString debayer = readRepoFile(QStringLiteral("platform/qt/GpuDebayer.cpp"));
    const QString label = QStringLiteral("debayer-mutant");
    for (const char * added : {"\nstatic void m() { GpuFieldTelemetry::noteStage(\"amaze\", \"x\", 1.0); }\n",
                               "\nstatic void m() { noteAmazeStageTelemetry(nullptr, nullptr, \"x\", 0); }\n"})
    {
        int guarded = 0;
        const QStringList bad = unguardedTelemetryCallsIn(debayer + QString::fromLatin1(added), label,
                                                          QStringLiteral("noteAmazeStageTelemetry"), &guarded);
        ASSERT_EQ(1, (int)bad.size());
        ASSERT_EQ(7, guarded);
    }
    ASSERT_TRUE(debayer.contains(QStringLiteral("if ( GpuFieldTelemetry::enabled() ) noteAmazeStageTelemetry(&live.runtime, live.backend, \"amaze:r16_gl\", rc);")));
    // The AMaZE error symbol is optional: not in the required-symbol chain.
    ASSERT_FALSE(debayer.contains(QStringLiteral("resolveAmazeDebayerSymbol(&runtime->library,\n                                     \"igpu_amaze_debayer_last_cuda_error\"")));
    ASSERT_TRUE(debayer.contains(QStringLiteral("runtime->library.resolve(\"igpu_amaze_debayer_last_cuda_error\")")));
}

TEST(GpuFieldTelemetry, GateIsAFunctionLocalStaticAndOffReturnsFirst)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "bool enabled()\n{\n    static const bool on = GpuFieldTelemetryCore::parseEnabled(std::getenv(GpuFieldTelemetryCore::kEnvEnable));\n    return on;\n}")));
    for (const char * entry : {"void install()\n{\n    if (!enabled()) return;",
                               "void noteStage(const char * dll, const char * stage, double ms)\n{\n    if (!enabled()) return;",
                               "void noteFault(const CudaFault & fault)\n{\n    if (!enabled()) return;",
                               "void noteRecovery(const char * what, const char * outcome)\n{\n    if (!enabled()) return;",
                               "void flush(const char * reason)\n{\n    if (!enabled()) return;",
                               "void noteGlContext(QOpenGLContext * context)\n{\n    if (!enabled() || !context) return;"})
    {
        ASSERT_TRUE(source.contains(QString::fromLatin1(entry)));
    }
    // The worker pool exists only once a fault or recovery asks for it; wevtapi is loaded at runtime,
    // from System32 only (r3 H2: never the application directory; WevtapiLoadsFromSystem32Only).
    ASSERT_TRUE(source.contains(QStringLiteral("LoadLibraryExW(L\"wevtapi.dll\", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)")));
    ASSERT_FALSE(readRepoFile(QStringLiteral("platform/qt/MLVApp.pro")).contains(QStringLiteral("wevtapi")));
}

TEST(GpuFieldTelemetry, NeverNvmlNorNvidiaSmiNorMachineFingerprint)
{
    for (const char * file : {"platform/qt/GpuFieldTelemetry.h", "platform/qt/GpuFieldTelemetry.cpp",
                              "platform/qt/GpuFieldTelemetryCore.h"})
    {
        const QString source = readRepoFile(QString::fromLatin1(file)).toLower();
        ASSERT_FALSE(source.contains(QStringLiteral("nvidia-smi")));
        ASSERT_FALSE(source.contains(QStringLiteral("nvml")));
        ASSERT_FALSE(source.contains(QStringLiteral("machinefingerprint")));
    }
}

TEST(GpuFieldTelemetry, CudaFailureBranchesNoteTheCodeAndAddNoSync)
{
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    const QString probe = readRepoFile(QStringLiteral("tools/gpu/cuda_amaze_debayer_stage_probe.cu"));
    // CK / CKN note inside the failure branch, before the existing fprintf and return.
    ASSERT_TRUE(recon.contains(QStringLiteral(
        "#define CK(call) do { cudaError_t _e=(call); if(_e!=cudaSuccess){ \\\n    IGPU_CUDA_ERROR_NOTE(_e, #call); \\\n"
        "    fprintf(stderr,\"[igpu_recon_cuda] CUDA error %s @ %s:%d: %s\\n\",#call,__FILE__,__LINE__, \\\n"
        "    cudaGetErrorString(_e)); return -1;} } while(0)")));
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r11 (sol r10 B1): CKN (create() only) notes a named create: site, so llrawproc
    // tells the startup probe's own note from another operation's by its site; every create() note carries one.
    ASSERT_TRUE(recon.contains(QStringLiteral(
        "#define CKN(call, site) do { cudaError_t _e=(call); if(_e!=cudaSuccess){ \\\n    IGPU_CUDA_ERROR_NOTE(_e, site); \\\n")));
    for (const char * createNote : {"CKN(cudaSetDevice(dev), \"create:set_device\");",
                                    "CKN(cudaGetDeviceProperties(&prop, dev), \"create:device_properties\");",
                                    "CKN(stream_rc, \"create:stream_create\");",
                                    "IGPU_CUDA_ERROR_NOTE(e, \"create:device_count\");",
                                    "IGPU_CUDA_ERROR_NOTE(ev, \"create:event_create\");"})
        ASSERT_TRUE(recon.contains(QString::fromLatin1(createNote)));
    ASSERT_EQ(3, (int)recon.count(QStringLiteral("CKN(")) - 1);   // the three create() uses, past the #define
    // check_cuda: success returns first; the note sits on the library throw path only.
    ASSERT_TRUE(probe.contains(QStringLiteral(
        "    if (rc == cudaSuccess) return;\n#ifdef CUDA_AMAZE_DEBAYER_STAGE_PROBE_LIBRARY\n"
        "    IGPU_CUDA_ERROR_NOTE(rc, call);\n    throw CudaStageProbeError(")));
    // The explicit rc branches (map / copy / unmap / register / unregister) note too (r7: a GL copy's
    // copy/unmap/unregister through its evaluated entries).
    for (const char * note : {"IGPU_CUDA_ERROR_NOTE(e, \"gl_r16:map\");",
                              "{(int)array_error, \"gl_r16:mapped_array\"},",
                              "{(int)e, \"gl_r16:copy_to_array\"},",
                              "{(int)unmap_error, \"gl_r16:unmap\"},"})
        ASSERT_TRUE(recon.contains(QString::fromLatin1(note)));
    // r8: the AMaZE map notes are evaluated entries, beside their map-failure unregister's.
    for (const char * note : {"{(int)rc, \"gl_r16_in:map\"},",
                              "{(int)unmapRc, \"gl_rgba16_post_wb:unmap\"},",
                              "{(int)rc, \"gl_rgba16_direct:copy_to_array\"},"})
        ASSERT_TRUE(amaze.contains(QString::fromLatin1(note)));
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1: + 11 macro notes; offload split r4/r6/r8: + 10 macro notes.
    ASSERT_EQ(59, noteSites(amaze)); // exact (r8 offload 59, r6 offload 58, r4 offload 56, first-amaze 49, r8 38, r7 22)
    ASSERT_EQ(28, noteSites(recon)); // exact (DUALISO-GPU-AMAZE-RECON-CUDA-1 +1 IGPU_LUT_ALLOC; r8 27, r7 17)
    // r3: the exact counts and the brace-scope check (FailureCensusIsExactAndBraceScoped).
    ASSERT_EQ(std::string(), failureCensus(recon, amaze).join(QStringLiteral("; ")).toStdString());
    // Every note is in a failure branch: the line before it opens an rc/e != cudaSuccess branch,
    // or is one of the CK/CKN macro heads, or is the sync failure test itself.
    for (const QString * src : {&recon, &amaze})
    {
        const QStringList lines = src->split(QLatin1Char('\n'));
        for (int i = 0; i < lines.size(); ++i)
        {
            if (!lines[i].contains(QStringLiteral("IGPU_CUDA_ERROR_NOTE(")) || lines[i].contains(QStringLiteral("#define"))) continue;
            if (lines[i].contains(QStringLiteral("if (sync != cudaSuccess) IGPU_CUDA_ERROR_NOTE("))) continue;
            QString context;
            for (int back = 1; back <= 4 && i - back >= 0; ++back) context += lines[i - back];
            const bool inFailure = context.contains(QStringLiteral("!= cudaSuccess")) || context.contains(QStringLiteral("!=cudaSuccess"))
                || context.contains(QStringLiteral("} else {"));
            ASSERT_TRUE(inFailure);
        }
    }
    // The slot is host-only: no CUDA runtime call, no synchronisation.
    const QString slot = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_cuda_error_slot.h"));
    ASSERT_FALSE(slot.contains(QRegularExpression(QStringLiteral("\\bcuda\\w*Synchronize\\s*\\("))));
    ASSERT_FALSE(slot.contains(QRegularExpression(QStringLiteral("\\bcuda(Malloc|Memcpy|Event|Stream|Device)\\w*\\s*\\("))));
    // Both DLLs export the optional reader.
    ASSERT_TRUE(readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.def")).contains(QStringLiteral("    igpu_recon_last_cuda_error")));
    ASSERT_TRUE(readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.def")).contains(QStringLiteral("    igpu_amaze_debayer_last_cuda_error")));
}

TEST(GpuFieldTelemetry, LaunchTimingRecorderIsUntouched)
{
    // CUDA-LT-TIMING-HARDENING-1 owned igpu_launch_timing.cuh (base 6be0df82, sha256 b5e89abf...).
    // CUDA-RECON-PRESENT-OVERLAP-TIMELINE-1 (device-clock stamps) changes it; this pin follows that
    // card's head, byte-identical with line endings normalised (a forced companion).
    const QString path = repo_file_path(QStringLiteral("tools/gpu/backend/igpu_launch_timing.cuh"));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    QByteArray bytes = file.readAll();
    bytes.replace("\r", "");
    ASSERT_EQ(std::string("e72176face224ea6f7db6e050d4fd994b9bd5a1406e9767399ca926f6de34c5c"),
              QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().toStdString());
}

// r3 B1 (sol): a failed rotation must not let the live file grow. Every generation slot is a
// non-empty directory, so the remove and every rename fail on any platform; writeBounded then
// appends nothing once the live file is at the cap, and the dropped flushes are reported.
TEST(GpuFieldTelemetry, FailedRotationNeverGrowsTheLiveFilePastTheCap)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const std::filesystem::path root(dir.path().toStdWString());
    const std::filesystem::path live = root / core::kLogFileName;
    const std::uintmax_t cap = 256;
    const int keep = 3;
    for (int g = 1; g <= keep; ++g)
    {
        std::error_code ec;
        std::filesystem::create_directory(core::rotatedPath(live, g), ec);
        ASSERT_FALSE((bool)ec);
        ASSERT_TRUE(core::appendLines(core::rotatedPath(live, g) / "pin", {"x"}));
    }
    const std::vector<std::string> flush(4, std::string(39, 'f')); // 160 bytes per flush
    const std::uintmax_t flushBytes = 160;
    const std::uintmax_t pinned = bytesUnder(root);

    int written = 0;
    int dropped = 0;
    for (int i = 0; i < 200; ++i)
    {
        const core::WriteOutcome outcome = core::writeBounded(live, flush, cap, keep);
        if (outcome == core::WriteOutcome::Written) ++written;
        else if (outcome == core::WriteOutcome::DroppedRotationFailed) ++dropped;
        std::error_code ec;
        ASSERT_TRUE(std::filesystem::file_size(live, ec) < cap + flushBytes);
        ASSERT_TRUE(bytesUnder(root) - pinned < cap + flushBytes);
    }
    ASSERT_EQ(2, written);  // 0 -> 160 -> 320 bytes, then the cap holds
    ASSERT_EQ(198, dropped);
    ASSERT_EQ(320ull, (unsigned long long)std::filesystem::file_size(live));

    // The dropped lines are counted and reported by the next flush line that is written.
    core::Unwritten u;
    core::Taken t;
    core::commit(u, t, core::WriteOutcome::DroppedRotationFailed, 7);
    core::commit(u, t, core::WriteOutcome::DroppedRotationFailed, 5);
    core::commit(u, t, core::WriteOutcome::WriteFailed, 9); // a failed write is not a rotation drop
    ASSERT_EQ(12ull, u.droppedRotationFailed);
    const QJsonObject line = parseLine(core::formatFlush("s1", "2026-10-12T12:00:00.000Z", "after_fault", 3, 0,
                                                         u.droppedRotationFailed));
    ASSERT_EQ(12, line.value(QStringLiteral("dropped_rotation_failed")).toInt());

    // Once a generation can move again, the next flush rotates and writes a fresh live file.
    std::error_code ec;
    std::filesystem::remove_all(core::rotatedPath(live, keep), ec);
    std::filesystem::remove_all(core::rotatedPath(live, keep - 1), ec);
    std::filesystem::remove_all(core::rotatedPath(live, 1), ec);
    ASSERT_EQ(core::WriteOutcome::Written, core::writeBounded(live, flush, cap, keep));
    ASSERT_EQ((unsigned long long)flushBytes, (unsigned long long)std::filesystem::file_size(live));
    ASSERT_EQ(320ull, (unsigned long long)std::filesystem::file_size(core::rotatedPath(live, 1)));
}

#ifdef _WIN32
// r3 B1, sol's own repro: generation .1 held open without FILE_SHARE_DELETE (an antivirus or a
// log viewer). The shift and the live rename fail; the live file still never passes the cap.
TEST(GpuFieldTelemetry, GenerationHeldWithoutShareDeleteKeepsTheLiveFileBounded)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const std::filesystem::path root(dir.path().toStdWString());
    const std::filesystem::path live = root / core::kLogFileName;
    const std::uintmax_t cap = 256;
    ASSERT_TRUE(core::appendLines(core::rotatedPath(live, 1), {"held"}));
    HANDLE held = CreateFileW(core::rotatedPath(live, 1).wstring().c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_TRUE(held != INVALID_HANDLE_VALUE);
    const std::vector<std::string> flush(4, std::string(39, 'f'));
    int dropped = 0;
    for (int i = 0; i < 100; ++i)
    {
        if (core::writeBounded(live, flush, cap, 3) == core::WriteOutcome::DroppedRotationFailed) ++dropped;
        ASSERT_TRUE(std::filesystem::file_size(live) < cap + 160);
    }
    ASSERT_EQ(98, dropped);
    CloseHandle(held);
    ASSERT_EQ(core::WriteOutcome::Written, core::writeBounded(live, flush, cap, 3));
    ASSERT_EQ(160ull, (unsigned long long)std::filesystem::file_size(live));
}
#endif

// r3 H1 (sol PERSISTENCE-FAILURE + B1): a dropped or failed write keeps the faults, the extra lines
// and the clip for the next flush (still capped at 64 each); a successful write removes exactly
// what it took, so a fault noted between take and commit survives.
TEST(GpuFieldTelemetry, FailedWriteKeepsFaultsLinesAndClipForTheNextFlush)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const std::filesystem::path good = std::filesystem::path(dir.path().toStdWString()) / core::kLogFileName;
    const std::filesystem::path unwritable =
        std::filesystem::path(dir.path().toStdWString()) / "missing-dir" / core::kLogFileName;

    core::Unwritten u;
    core::ClipInfo clip;
    clip.width = 1808;
    clip.height = 2268;
    clip.clipHash = "a3d03684e47a";
    u.setClip(clip);
    for (int i = 0; i < 3; ++i)
    {
        core::Fault f;
        f.dll = "recon";
        f.stage = "recon:preupload";
        f.rc = -1;
        f.cudaCode = 2;
        u.addFault(f);
    }
    u.addLine("recovery-1");

    std::vector<std::string> lines;
    core::Taken t = core::takeInto(u, "s1", "utc", lines);
    ASSERT_EQ(5, (int)lines.size()); // clip, 3 faults, 1 recovery line
    ASSERT_EQ(core::WriteOutcome::WriteFailed, core::writeBounded(unwritable, lines, core::kRotateBytes, 3));
    core::commit(u, t, core::WriteOutcome::WriteFailed, lines.size());
    ASSERT_EQ(3, (int)u.faults.size());
    ASSERT_EQ(1, (int)u.lines.size());
    ASSERT_TRUE(u.clipSeq != u.clipWrittenSeq);

    // A rotation drop keeps them too.
    core::commit(u, t, core::WriteOutcome::DroppedRotationFailed, lines.size());
    ASSERT_EQ(3, (int)u.faults.size());
    ASSERT_EQ(5ull, u.droppedRotationFailed);

    // Still bounded while the disk stays bad: 64 kept, the rest counted.
    core::Unwritten capped = u;
    for (int i = 0; i < 70; ++i) capped.addFault(core::Fault());
    for (int i = 0; i < 70; ++i) capped.addLine("recovery-n");
    ASSERT_EQ(64, (int)capped.faults.size());
    ASSERT_EQ(9ull, capped.faultsDropped);
    ASSERT_EQ(64, (int)capped.lines.size());

    // The retry writes them; one fault noted between take and commit stays for the next flush.
    lines.clear();
    t = core::takeInto(u, "s1", "utc", lines);
    ASSERT_EQ(5, (int)lines.size());
    core::Fault late;
    late.stage = "recon:run";
    u.addFault(late);
    ASSERT_EQ(core::WriteOutcome::Written, core::writeBounded(good, lines, core::kRotateBytes, 3));
    core::commit(u, t, core::WriteOutcome::Written, lines.size());
    ASSERT_EQ(1, (int)u.faults.size());
    ASSERT_EQ(std::string("recon:run"), u.faults[0].stage);
    ASSERT_EQ(0, (int)u.lines.size());
    ASSERT_EQ(u.clipSeq, u.clipWrittenSeq);
    lines.clear();
    core::takeInto(u, "s1", "utc", lines);
    ASSERT_EQ(1, (int)lines.size()); // only the late fault: the clip is not written twice
    ASSERT_TRUE(readFile(good).find("\"clip_hash\":\"a3d03684e47a\"") != std::string::npos);
}

// r3 H1, product wiring: flushImpl takes before the write and commits the outcome after it.
TEST(GpuFieldTelemetry, FlushCommitsOnlyWhatTheWriteKept)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    ASSERT_TRUE(source.contains(QStringLiteral("taken = core::takeInto(s.unwritten, id, utc, lines);")));
    ASSERT_TRUE(source.contains(QStringLiteral(
        "const core::WriteOutcome outcome = core::writeBounded(live, lines, core::kRotateBytes, core::kRotateKeep);\n"
        "    QMutexLocker locker(&s.mutex);\n"
        "    core::commit(s.unwritten, taken, outcome, lines.size());")));
    ASSERT_FALSE(source.contains(QStringLiteral("core::rotateIfNeeded(")));
    ASSERT_FALSE(source.contains(QStringLiteral("core::appendLines(")));
    ASSERT_FALSE(source.contains(QStringLiteral(".clear();")));
}

// r3 H2 (fable WEVTAPI-SYSTEM32): wevtapi.dll only from System32, never the default search order.
TEST(GpuFieldTelemetry, WevtapiLoadsFromSystem32Only)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    ASSERT_EQ(1, (int)source.count(QStringLiteral("LoadLibraryExW(L\"wevtapi.dll\", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)")));
    ASSERT_FALSE(source.contains(QStringLiteral("LoadLibraryW(")));
    ASSERT_FALSE(source.contains(QStringLiteral("LoadLibraryA(")));
}

// r3 H3 (sol CENSUS + fable CENSUS-BRACE-SCOPE): the census pins the exact counts and the brace
// scope, and each check turns red on its mutation.
TEST(GpuFieldTelemetry, FailureCensusIsExactAndBraceScoped)
{
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    ASSERT_EQ(kReconNotes, noteSites(recon));
    ASSERT_EQ(kAmazeNotes, noteSites(amaze));
    ASSERT_EQ(25, (int)recon.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE(")));  // + 3 evaluated entries (r8 24; DUALISO-GPU-AMAZE-RECON-CUDA-1 +1)
    // DUALISO-GPU-AMAZE-RECON-CUDA-1 r4: the IGPU_LUT_ALLOC note is on its own line inside its failure block.
    ASSERT_TRUE(recon.contains(QStringLiteral(
        "        if (_le != cudaSuccess) { \\\n            IGPU_CUDA_ERROR_NOTE(_le, #call); \\\n")));
    ASSERT_EQ(27, (int)amaze.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE(")));  // + 32 evaluated entries (r8 6; FIRST-AMAZE-AT-PLAY-1 +11; offload +10)
    ASSERT_EQ(std::string(), failureCensus(recon, amaze).join(QStringLiteral("; ")).toStdString());

    // Mutation 1 (sol's replay): drop the preupload:submit note -> recon count one short.
    const QString noSubmit = replacedOnce(recon, QStringLiteral("        IGPU_CUDA_ERROR_NOTE(e, \"preupload:submit\");\n"), QString());
    ASSERT_EQ(std::string("recon notes 27 != 28"), failureCensus(noSubmit, amaze).join(QStringLiteral("; ")).toStdString());
    // Mutation 1b (DUALISO-GPU-AMAZE-RECON-CUDA-1 r4, the 166f796b shape): the IGPU_LUT_ALLOC note on its if line.
    // Same count, but the brace-scoped census reports it outside a failure branch.
    const QString lutSameLine = replacedOnce(recon,
        QStringLiteral("        if (_le != cudaSuccess) { \\\n            IGPU_CUDA_ERROR_NOTE(_le, #call); \\\n"),
        QStringLiteral("        if (_le != cudaSuccess) { IGPU_CUDA_ERROR_NOTE(_le, #call); \\\n"));
    const QStringList lutProblems = failureCensus(lutSameLine, amaze);
    ASSERT_EQ(1, (int)lutProblems.size());
    ASSERT_TRUE(lutProblems[0].startsWith(QStringLiteral("recon:")));
    // Mutation 2: drop one AMaZE note -> one short (r8: the register note; the map note is an evaluated entry).
    const QString noMap = replacedOnce(amaze, QStringLiteral("            IGPU_CUDA_ERROR_NOTE(rc, \"gl_r16_in:register\");\n"), QString());
    ASSERT_EQ(std::string("amaze notes 58 != 59"), failureCensus(recon, noMap).join(QStringLiteral("; ")).toStdString());
    // Mutation 3 (fable's repro): the note moved after an early-return failure check, into the
    // success path. Same count; the old 4-line context check accepted it.
    const QString earlyReturn = replacedOnce(recon,
        QStringLiteral("    if (e != cudaSuccess) {\n        IGPU_CUDA_ERROR_NOTE(e, \"preupload:malloc_host\");\n        return -1;\n    }\n"),
        QStringLiteral("    if (e != cudaSuccess) return -1;\n    IGPU_CUDA_ERROR_NOTE(e, \"preupload:malloc_host\");\n"));
    const QStringList earlyProblems = failureCensus(earlyReturn, amaze);
    ASSERT_EQ(1, (int)earlyProblems.size());
    ASSERT_TRUE(earlyProblems[0].startsWith(QStringLiteral("recon:")));
    // Mutation 4: the same on one line.
    const QString oneLine = replacedOnce(recon,
        QStringLiteral("    if (e != cudaSuccess) {\n        IGPU_CUDA_ERROR_NOTE(e, \"preupload:malloc_host\");\n        return -1;\n    }\n"),
        QStringLiteral("    if (e != cudaSuccess) return -1; IGPU_CUDA_ERROR_NOTE(e, \"preupload:malloc_host\");\n"));
    ASSERT_EQ(1, (int)failureCensus(oneLine, amaze).size());
    // Mutation 5: an AMaZE note after its block closes (r8: the register note).
    const QString amazeAfter = replacedOnce(amaze,
        QStringLiteral("        if (rc != cudaSuccess)\n        {\n            IGPU_CUDA_ERROR_NOTE(rc, \"gl_r16_in:register\");\n"),
        QStringLiteral("        IGPU_CUDA_ERROR_NOTE(rc, \"gl_r16_in:register\");\n        if (rc != cudaSuccess)\n        {\n"));
    ASSERT_EQ(1, (int)failureCensus(recon, amazeAfter).size());
    // Mutation 6: a success-arm note (the if tests == cudaSuccess, the note is not in its else).
    const QString successArm = replacedOnce(recon,
        QStringLiteral("    if (e == cudaSuccess) {\n        slot->bytes = input_bytes;\n"),
        QStringLiteral("    if (e == cudaSuccess) {\n        IGPU_CUDA_ERROR_NOTE(e, \"preupload:success_arm\");\n        slot->bytes = input_bytes;\n"));
    ASSERT_TRUE(failureCensus(successArm, amaze).join(QStringLiteral("; ")).contains(QStringLiteral("recon notes 29 != 28")));
    ASSERT_EQ(2, (int)failureCensus(successArm, amaze).size());
}

// r7 B2 (sol r6 blocker): the five GL copies evaluate the copy and its cleanup (unmap; unregister when
// uncached) before any return. Each must hand every one of those codes, at its own site, to
// IGPU_CUDA_ERROR_NOTE_EVALUATED inside one failure branch, with no return between the last cleanup
// evaluation and that call, and no other note for those sites. On b7fef9b3 each returned on the
// copy failure before noting the cleanup's code.
struct GlCopyHelper
{
    const char * file;
    const char * signature;
    const char * lastCleanup;
    std::vector<const char *> entries;
    int evaluatedCalls; // r8: exact IGPU_CUDA_ERROR_NOTE_EVALUATED( count in the helper (every branch)
};

// r8: each copy's after-copy entries start with its own mapped-array site (the mapped-array code was
// noted under the copy's site before), and copy_rgb16_to_gl_rgba16_texture's end with its scratch
// free. The other evaluated notes are the map-failure, register-failure and catch-path branches
// (MapFailureNotesTheUnregisterCodeAtItsOwnSite replays the four map-failure ones).
QStringList glCopyCensus(const QString & recon, const QString & amaze)
{
    const std::vector<GlCopyHelper> helpers = {
        {"recon", "static int copy_bayer16_to_gl_r16_texture(", "const cudaError_t unmap_error =",
         {"{(int)array_error, \"gl_r16:mapped_array\"},", "{(int)e, \"gl_r16:copy_to_array\"},",
          "{(int)unmap_error, \"gl_r16:unmap\"},"}, 1},
        {"amaze", "int copy_gl_r16_texture_to_bayer16(", "const cudaError_t unregisterRc =",
         {"{(int)arrayRc, \"gl_r16_in:mapped_array\"},", "{(int)rc, \"gl_r16_in:copy_from_array\"},",
          "{(int)unmapRc, \"gl_r16_in:unmap\"},", "{(int)unregisterRc, \"gl_r16_in:unregister\"},"}, 2},
        {"amaze", "int copy_rgb16_to_gl_rgba16_texture(", "const cudaError_t freeRc =",
         {"{(int)arrayRc, \"gl_rgba16:mapped_array\"},", "{(int)rc, \"gl_rgba16:copy_to_array\"},",
          "{(int)unmapRc, \"gl_rgba16:unmap\"},", "{(int)unregisterRc, \"gl_rgba16:unregister\"},",
          "{(int)freeRc, \"gl_rgba16:free\"},"}, 4},
        {"amaze", "int copy_rgba16_to_gl_rgba16_texture(", "const cudaError_t unregisterRc =",
         {"{(int)arrayRc, \"gl_rgba16_direct:mapped_array\"},", "{(int)rc, \"gl_rgba16_direct:copy_to_array\"},",
          "{(int)unmapRc, \"gl_rgba16_direct:unmap\"},", "{(int)unregisterRc, \"gl_rgba16_direct:unregister\"},"}, 3},
        {"amaze", "int copy_rgb16_to_gl_rgba16_texture_post_wb_undo(", "const cudaError_t unregisterRc =",
         {"{(int)arrayRc, \"gl_rgba16_post_wb:mapped_array\"},", "{(int)rc, \"gl_rgba16_post_wb:copy_to_array\"},",
          "{(int)unmapRc, \"gl_rgba16_post_wb:unmap\"},", "{(int)unregisterRc, \"gl_rgba16_post_wb:unregister\"},"}, 3},
    };
    QStringList problems;
    for (const GlCopyHelper & h : helpers)
    {
        const QString & source = QString::fromLatin1(h.file) == QStringLiteral("recon") ? recon : amaze;
        const QString name = QString::fromLatin1(h.signature).section(QLatin1Char(' '), -1).chopped(1);
        const QString body = functionText(source, QString::fromLatin1(h.signature));
        const int cleanup = body.lastIndexOf(QString::fromLatin1(h.lastCleanup));
        const int call = body.indexOf(QStringLiteral("IGPU_CUDA_ERROR_NOTE_EVALUATED(evaluated);"));
        if (cleanup < 0 || call < 0 || call < cleanup)
        {
            problems << QStringLiteral("%1: no evaluated note after its cleanup").arg(name);
            continue;
        }
        if (body.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE_EVALUATED(evaluated);")) != 1)
            problems << QStringLiteral("%1: not one evaluated note").arg(name);
        if (body.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE_EVALUATED(")) != h.evaluatedCalls)
            problems << QStringLiteral("%1: evaluated notes %2 != %3")
                            .arg(name).arg(body.count(QStringLiteral("IGPU_CUDA_ERROR_NOTE_EVALUATED("))).arg(h.evaluatedCalls);
        if (QRegularExpression(QStringLiteral("\\breturn\\b")).match(codeOnly(body).mid(cleanup, call - cleanup)).hasMatch())
            problems << QStringLiteral("%1: returns before the evaluated note").arg(name);
        int at = cleanup;
        for (const char * entry : h.entries)
        {
            const int next = body.indexOf(QString::fromLatin1(entry), at);
            if (next < 0 || next > call) problems << QStringLiteral("%1: missing %2").arg(name, QString::fromLatin1(entry));
            else at = next;
            const QString site = QString::fromLatin1(entry).section(QLatin1Char('"'), 1, 1);
            if (source.contains(QStringLiteral(", \"%1\");").arg(site)))
                problems << QStringLiteral("%1: %2 also noted alone").arg(name, site);
        }
    }
    return problems;
}

TEST(GpuFieldTelemetry, GlCopiesNoteEveryEvaluatedCodeBeforeAnyReturn)
{
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    ASSERT_EQ(std::string(), glCopyCensus(recon, amaze).join(QStringLiteral("; ")).toStdString());
    // 3 recon + 32 AMaZE evaluated entries (r7: 2 + 12), all inside the five GL copies.
    int entries = 0;
    for (const QString * source : {&recon, &amaze})
        for (QRegularExpressionMatchIterator it = evaluatedEntry().globalMatch(*source); it.hasNext(); it.next()) ++entries;
    ASSERT_EQ(35, entries);
    int inCopies = 0;
    for (const char * signature : {"int copy_gl_r16_texture_to_bayer16(", "int copy_rgb16_to_gl_rgba16_texture(",
                                   "int copy_rgba16_to_gl_rgba16_texture(", "int copy_rgb16_to_gl_rgba16_texture_post_wb_undo("})
        for (QRegularExpressionMatchIterator it = evaluatedEntry().globalMatch(functionText(amaze, QString::fromLatin1(signature)));
             it.hasNext(); it.next()) ++inCopies;
    for (QRegularExpressionMatchIterator it = evaluatedEntry().globalMatch(
             functionText(recon, QStringLiteral("static int copy_bayer16_to_gl_r16_texture("))); it.hasNext(); it.next()) ++inCopies;
    ASSERT_EQ(35, inCopies);
    // The helper the DLLs share: host-only, and it looks a name up for a failing code only.
    const QString slot = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_cuda_error_slot.h"));
    ASSERT_TRUE(slot.contains(QStringLiteral(
        "        if (calls[i].code == 0) continue;\n"
        "        note(calls[i].code, name_of ? name_of(calls[i].code) : nullptr, calls[i].site);\n")));

    // Mutation: the b7fef9b3 shape, a return on the copy failure before the cleanup's note.
    const QString early = replacedOnce(recon,
        QStringLiteral("    if (array_error != cudaSuccess || e != cudaSuccess || unmap_error != cudaSuccess) {\n"),
        QStringLiteral("    if (e != cudaSuccess) return 2;\n"
                       "    if (array_error != cudaSuccess || e != cudaSuccess || unmap_error != cudaSuccess) {\n"));
    ASSERT_EQ(std::string("copy_bayer16_to_gl_r16_texture: returns before the evaluated note"),
              glCopyCensus(early, amaze).join(QStringLiteral("; ")).toStdString());
    // Mutation: the unregister code left out of an AMaZE copy's entries (r8: the after-copy array's).
    const QString noUnregister = replacedOnce(amaze,
        QStringLiteral("                {(int)unmapRc, \"gl_rgba16_direct:unmap\"},\n"
                       "                {(int)unregisterRc, \"gl_rgba16_direct:unregister\"},\n"),
        QStringLiteral("                {(int)unmapRc, \"gl_rgba16_direct:unmap\"},\n"));
    ASSERT_EQ(std::string("copy_rgba16_to_gl_rgba16_texture: missing {(int)unregisterRc, \"gl_rgba16_direct:unregister\"},"),
              glCopyCensus(recon, noUnregister).join(QStringLiteral("; ")).toStdString());
    // r8 mutation: the r7 shape, the mapped-array code written into the copy's code (no own site).
    const QString noArray = replacedOnce(amaze,
        QStringLiteral("                {(int)arrayRc, \"gl_rgba16_post_wb:mapped_array\"},\n"), QString());
    ASSERT_EQ(std::string("copy_rgb16_to_gl_rgba16_texture_post_wb_undo: missing {(int)arrayRc, \"gl_rgba16_post_wb:mapped_array\"},"),
              glCopyCensus(recon, noArray).join(QStringLiteral("; ")).toStdString());
    // r8 mutation: one more evaluated note in a copy than pinned.
    const QString extra = replacedOnce(amaze, QStringLiteral("            IGPU_CUDA_ERROR_NOTE_EVALUATED(catchCleanup);\n        }\n        return -2;\n"),
        QStringLiteral("            IGPU_CUDA_ERROR_NOTE_EVALUATED(catchCleanup);\n            IGPU_CUDA_ERROR_NOTE_EVALUATED(catchCleanup);\n        }\n        return -2;\n"));
    ASSERT_EQ(std::string("copy_rgb16_to_gl_rgba16_texture: evaluated notes 5 != 4"),
              glCopyCensus(recon, extra).join(QStringLiteral("; ")).toStdString());
}

// r8 R8-B1 (sol r7 blocker): when an uncached GL resource fails to map, the helper unregisters it
// before it returns, and the four AMaZE helpers dropped that unregister's code (map 700 noted,
// unregister 400 lost). The post-WB one is the application's uncached post-WB path. Each
// map-failure branch now hands both codes, each at its own site, to the shared
// igpu_cuda_error_slot::note_evaluated before it returns.
//
// The replay below reads each helper's real map-failure branch from the source and runs it
// deterministically, with no CUDA. Every note before the branch's first return (an
// IGPU_CUDA_ERROR_NOTE or an evaluated entry) is fed, in source order, to the real note_evaluated.
// The map's code is 700, the code of an unregister whose result the branch assigns is 400
// (uncached), and any other code is 0. The render channel must then hold exactly the two records.
// On 2a6edd2a each branch noted the map alone and never assigned the unregister's result, so the
// replay finds one record.
const char * replayErrorName(int code)
{
    return code == 700 ? "cudaErrorIllegalAddress" : code == 400 ? "cudaErrorInvalidResourceHandle" : "cudaErrorUnknown";
}

QStringList mapFailureReplay(const QString & amaze, const char * signature, const QString & prefix)
{
    const QString body = functionText(amaze, QString::fromLatin1(signature));
    const QString code = codeOnly(body);
    const int map = body.indexOf(QStringLiteral("\"%1:map\", cudaGraphicsMapResources(").arg(prefix));
    ASSERT_TRUE(map >= 0);
    const int test = code.indexOf(QStringLiteral("if (rc != cudaSuccess)"), map);
    ASSERT_TRUE(test > map);
    const int open = code.indexOf(QLatin1Char('{'), test);
    int close = -1;
    for (int i = open, depth = 0; i >= 0 && i < code.size(); ++i)
    {
        if (code[i] == QLatin1Char('{')) ++depth;
        else if (code[i] == QLatin1Char('}') && --depth == 0) { close = i; break; }
    }
    ASSERT_TRUE(open > test && close > open);
    QString branch = body.mid(open, close + 1 - open);
    const int ret = QRegularExpression(QStringLiteral("\\breturn\\b")).match(codeOnly(branch)).capturedStart();
    ASSERT_TRUE(ret > 0);
    branch = branch.left(ret);

    std::vector<std::pair<QString, int>> codes = {{QStringLiteral("rc"), 700}};
    const QRegularExpression unregister(QStringLiteral(
        "const cudaError_t (\\w+) =\\s*(?:cached \\? cudaSuccess : )?cudaGraphicsUnregisterResource\\("));
    for (QRegularExpressionMatchIterator it = unregister.globalMatch(branch); it.hasNext();)
        codes.emplace_back(it.next().captured(1), 400);
    const auto codeOf = [&codes](const QString & variable) {
        for (const auto & c : codes)
            if (c.first == variable) return c.second;
        return 0;
    };
    // A note counts where it is made: a macro note at its own position, an evaluated array's entries
    // (in array order) at the IGPU_CUDA_ERROR_NOTE_EVALUATED(<array>) call, and only before the return.
    const QRegularExpression note(QStringLiteral(
        "IGPU_CUDA_ERROR_NOTE\\((\\w+), \"([^\"]+)\"\\)|IGPU_CUDA_ERROR_NOTE_EVALUATED\\((\\w+)\\)"));
    const QRegularExpression entry(QStringLiteral("\\{\\(int\\)(\\w+), \"([^\"]+)\"\\},"));
    std::vector<QByteArray> sites;
    sites.reserve(16);
    std::vector<igpu_cuda_error_slot::Evaluated> calls;
    const auto add = [&](const QString & variable, const QString & site) {
        ASSERT_TRUE(sites.size() < 16);
        sites.push_back(site.toLatin1());
        calls.push_back({codeOf(variable), sites.back().constData()});
    };
    for (QRegularExpressionMatchIterator it = note.globalMatch(branch); it.hasNext();)
    {
        const QRegularExpressionMatch m = it.next();
        if (m.capturedStart(1) >= 0)
        {
            add(m.captured(1), m.captured(2));
            continue;
        }
        const int array = branch.indexOf(QStringLiteral("igpu_cuda_error_slot::Evaluated %1[] = {").arg(m.captured(3)));
        ASSERT_TRUE(array >= 0 && array < m.capturedStart(0));
        const int arrayEnd = branch.indexOf(QStringLiteral("};"), array);
        ASSERT_TRUE(arrayEnd > array);
        for (QRegularExpressionMatchIterator e = entry.globalMatch(branch.mid(array, arrayEnd - array)); e.hasNext();)
        {
            const QRegularExpressionMatch em = e.next();
            add(em.captured(1), em.captured(2));
        }
    }

    igpu_cuda_error_t out[IGPU_CUDA_ERROR_PENDING_MAX];
    unsigned long long dropped = 0;
    igpu_cuda_error_slot::drain(IGPU_CUDA_ERROR_CHANNEL_RENDER, out, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    igpu_cuda_error_slot::note_evaluated(calls.data(), (int)calls.size(), &replayErrorName);
    const int n = igpu_cuda_error_slot::drain(IGPU_CUDA_ERROR_CHANNEL_RENDER, out, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    ASSERT_EQ(0ull, dropped);
    QStringList records;
    for (int i = 0; i < n; ++i)
        records << QStringLiteral("%1=%2 %3").arg(QString::fromLatin1(out[i].site)).arg(out[i].code).arg(QString::fromLatin1(out[i].name));
    return records;
}

TEST(GpuFieldTelemetry, MapFailureNotesTheUnregisterCodeAtItsOwnSite)
{
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    // The four helpers are every GL map in the AMaZE DLL.
    ASSERT_EQ(4, (int)codeOnly(amaze).count(QStringLiteral("cudaGraphicsMapResources(")));
    const std::vector<std::pair<const char *, const char *>> helpers = {
        {"int copy_gl_r16_texture_to_bayer16(", "gl_r16_in"},
        {"int copy_rgb16_to_gl_rgba16_texture(", "gl_rgba16"},
        {"int copy_rgba16_to_gl_rgba16_texture(", "gl_rgba16_direct"},
        {"int copy_rgb16_to_gl_rgba16_texture_post_wb_undo(", "gl_rgba16_post_wb"},
    };
    QStringList problems;
    for (const auto & h : helpers)
    {
        const QString prefix = QString::fromLatin1(h.second);
        const QString got = mapFailureReplay(amaze, h.first, prefix).join(QStringLiteral(", "));
        const QString want = QStringLiteral("%1:map=700 cudaErrorIllegalAddress, %1:unregister=400 cudaErrorInvalidResourceHandle").arg(prefix);
        if (got != want) problems << QStringLiteral("%1: [%2]").arg(prefix, got);
    }
    ASSERT_EQ(std::string(), problems.join(QStringLiteral("; ")).toStdString());

    // Mutation: the 2a6edd2a shape in the reachable post-WB helper, the unregister's code not handed over.
    const QString dropped = replacedOnce(amaze,
        QStringLiteral("                {(int)rc, \"gl_rgba16_post_wb:map\"},\n"
                       "                {(int)unregisterRc, \"gl_rgba16_post_wb:unregister\"},\n"),
        QStringLiteral("                {(int)rc, \"gl_rgba16_post_wb:map\"},\n"));
    ASSERT_EQ(std::string("gl_rgba16_post_wb:map=700 cudaErrorIllegalAddress"),
              mapFailureReplay(dropped, "int copy_rgb16_to_gl_rgba16_texture_post_wb_undo(", QStringLiteral("gl_rgba16_post_wb"))
                  .join(QStringLiteral(", ")).toStdString());
    // Mutation: codes handed over only after the branch's return are not retained.
    const QString late = replacedOnce(amaze,
        QStringLiteral("            IGPU_CUDA_ERROR_NOTE_EVALUATED(mapFailure);\n"
                       "            std::fprintf(stderr,\n"
                       "                         \"[igpu_amaze_debayer_cuda] cudaGraphicsMapResources(GL_RGBA16 direct texture) failed: %s\\n\",\n"),
        QStringLiteral("            return 2;\n            IGPU_CUDA_ERROR_NOTE_EVALUATED(mapFailure);\n"
                       "            std::fprintf(stderr,\n"
                       "                         \"[igpu_amaze_debayer_cuda] cudaGraphicsMapResources(GL_RGBA16 direct texture) failed: %s\\n\",\n"));
    ASSERT_EQ(std::string(),
              mapFailureReplay(late, "int copy_rgba16_to_gl_rgba16_texture(", QStringLiteral("gl_rgba16_direct"))
                  .join(QStringLiteral(", ")).toStdString());
}

// r7 class sweep, member 4: igpu_recon_create's timing-event creation evaluated cudaEventCreate and
// returned NULL on a failure without noting it, so a create that failed there left no code for the
// release keep (r6 member 3) to keep. The failing code is now noted (create:event_create) before
// the return; the census counts it (17 recon sites). On b7fef9b3 the four calls were chained in one
// if with a bare return.
TEST(GpuFieldTelemetry, CreateEventFailureIsNotedBeforeItReturns)
{
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    const QString noted = QStringLiteral(
        "    if (ev != cudaSuccess) {\n"
        "        IGPU_CUDA_ERROR_NOTE(ev, \"create:event_create\");\n"
        "        fprintf(stderr, \"[igpu_recon_cuda] cudaEventCreate failed\\n\");\n"
        "        free(b);\n"
        "        return NULL;\n"
        "    }\n");
    const QString create = functionText(recon, QStringLiteral("igpu_recon_backend* igpu_recon_create("));
    ASSERT_TRUE(create.contains(noted));
    ASSERT_EQ(4, (int)create.count(QStringLiteral("cudaEventCreate(&b->ev_")));
    ASSERT_FALSE(create.contains(QRegularExpression(QStringLiteral("cudaEventCreate\\([^)]*\\)\\s*!= cudaSuccess"))));
    ASSERT_EQ(std::string(), failureCensus(recon, amaze).join(QStringLiteral("; ")).toStdString());
    // Mutation: the b7fef9b3 shape, the failure returned with no note.
    const QString bare = replacedOnce(recon, QStringLiteral("        IGPU_CUDA_ERROR_NOTE(ev, \"create:event_create\");\n"), QString());
    ASSERT_EQ(std::string("recon notes 27 != 28"), failureCensus(bare, amaze).join(QStringLiteral("; ")).toStdString());
}

// r4 B1 (sol r2 blocker 1 = fable PREUPLOAD-SETDEVICE-NOTE-1): igpu_recon_preupload_frame's
// cudaSetDevice failure notes its code (site preupload:set_device) before it returns -1, so the
// recon:preupload record carries the real code and site instead of cuda_code 0. The census counts
// it, and the r3 line (a bare return) turns both censuses red.
TEST(GpuFieldTelemetry, PreuploadSetDeviceFailureIsNotedOnThePreuploadChannel)
{
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    const QString noted = QStringLiteral(
        "    const cudaError_t set_device = cudaSetDevice(b->device);\n"
        "    if (set_device != cudaSuccess) {\n"
        "        IGPU_CUDA_ERROR_NOTE(set_device, \"preupload:set_device\");\n"
        "        return -1;\n"
        "    }\n");
    ASSERT_TRUE(functionText(recon, QStringLiteral("int igpu_recon_preupload_frame(")).contains(noted));
    ASSERT_EQ(std::string(), preuploadChannelCensus(recon).join(QStringLiteral("; ")).toStdString());
    ASSERT_EQ(std::string(), failureCensus(recon, amaze).join(QStringLiteral("; ")).toStdString());

    // Mutation: the r3 line, a bare return with no note.
    const QString r3 = replacedOnce(recon, noted, QStringLiteral("    if (cudaSetDevice(b->device) != cudaSuccess) return -1;\n"));
    ASSERT_EQ(std::string("recon notes 27 != 28"), failureCensus(r3, amaze).join(QStringLiteral("; ")).toStdString());
    ASSERT_EQ(std::string("preupload CUDA failure returns without a note; preupload notes 11 != 12"),
              preuploadChannelCensus(r3).join(QStringLiteral("; ")).toStdString());
    // Mutation: a preupload note under a site the slot would route to the render channel.
    const QString misrouted = replacedOnce(recon, QStringLiteral("IGPU_CUDA_ERROR_NOTE(e, \"preupload:submit\");"),
                                           QStringLiteral("IGPU_CUDA_ERROR_NOTE(e, \"submit\");"));
    ASSERT_EQ(std::string("render-channel site in preupload code: submit; preupload notes 11 != 12"),
              preuploadChannelCensus(misrouted).join(QStringLiteral("; ")).toStdString());
    // Mutation: a "preupload:" site outside preupload code (here the render's preupload wait).
    const QString stray = replacedOnce(recon, QStringLiteral("IGPU_CUDA_ERROR_NOTE(sync, \"run:preupload_wait\");"),
                                       QStringLiteral("IGPU_CUDA_ERROR_NOTE(sync, \"preupload:wait\");"));
    ASSERT_EQ(std::string("preupload notes 13 != 12; preupload sites outside preupload code: 1"),
              preuploadChannelCensus(stray).join(QStringLiteral("; ")).toStdString());
}

// r4 B2 (sol r2 blocker 2): preupload and render no longer share one slot and one seen count. The
// slot routes each note by its site prefix onto a channel and take() hands it out once under the
// slot mutex; the recon DLL exports the taker; llrawproc resolves it, the preupload capture takes
// from the preupload channel and the three render captures from the render channel, and the
// shared exchanged count is gone. The runtime proof is pipeline_tests GpuFieldTelemetryCapture.*.
TEST(GpuFieldTelemetry, CapturesTakeFromTheirOwnChannelOnce)
{
    const QString slot = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_cuda_error_slot.h"));
    ASSERT_TRUE(slot.contains(QStringLiteral("return site && std::strncmp(site, \"preupload:\", 10) == 0")));
    ASSERT_TRUE(slot.contains(QStringLiteral("inline int take(int channel, igpu_cuda_error_t * out)")));
    const QString def = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.def"));
    ASSERT_TRUE(def.contains(QStringLiteral("    igpu_recon_take_cuda_error\n")));
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    ASSERT_TRUE(recon.contains(QStringLiteral(
        "int igpu_recon_take_cuda_error(int channel, igpu_cuda_error_t* out)\n{\n"
        "    return igpu_cuda_error_slot::take(channel, out);\n}")));
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r8 (adversary 301908d5:A1): resolved through the loader's deadline-gated lookup
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("LLRAWPROC_GPU_LOOKUP(\"igpu_recon_take_cuda_error\")")));
    ASSERT_FALSE(llrawproc.contains(QStringLiteral("last_cuda_error_seen_count")));
    ASSERT_FALSE(llrawproc.contains(QStringLiteral("InterlockedExchange64(&g->last_cuda_error")));
    const auto matches = [&](const char * pattern) {
        int n = 0;
        for (QRegularExpressionMatchIterator it = QRegularExpression(QString::fromLatin1(pattern)).globalMatch(llrawproc);
             it.hasNext(); it.next())
            ++n;
        return n;
    };
    ASSERT_EQ(1, matches("\"recon:preupload\",\\s*IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD,"));
    ASSERT_EQ(3, matches("\"recon:(set_clip|set_luts|run)\",\\s*IGPU_CUDA_ERROR_CHANNEL_RENDER,"));
    // DUALISO-GPU-AMAZE-RECON-CUDA-1 (r2 adversary A2 and its siblings): every CUDA-touching call made under the
    // backend mutex is captured so a device-loss code reaches the suppression scan before the unlock: the AMaZE
    // frame upload, the device-output retain and the device-to-GL copy, each on the render channel. 4 + 3 = 7.
    ASSERT_EQ(3, matches("\"recon:(set_amaze_frame|retain|copy_to_gl)\",\\s*IGPU_CUDA_ERROR_CHANNEL_RENDER,"));
    ASSERT_EQ(7, (int)llrawproc.count(QStringLiteral("llrawproc_gpu_stage_telemetry_capture(g, ")));
}

// r5 B1/B2/H1 wiring (sol r3 blocker, fable r3 uncaptured sites, both keys' drop visibility): the
// recon DLL exports the drain and the pending word; llrawproc resolves both, each of the 4 captured
// calls is entered (orphans drained) before its backend call, the entry check is one relaxed load
// before any drain, and a capture drains every note rather than taking one. The fault line carries
// role and dropped. Runtime proof: pipeline_tests GpuFieldTelemetryCapture.* (r5 tests).
TEST(GpuFieldTelemetry, CapturesDrainEveryNoteAndOrphansAtEntry)
{
    const QString def = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.def"));
    ASSERT_TRUE(def.contains(QStringLiteral("    igpu_recon_drain_cuda_errors\n")));
    ASSERT_TRUE(def.contains(QStringLiteral("    igpu_recon_cuda_error_pending_word\n")));
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    ASSERT_TRUE(recon.contains(QStringLiteral("    return igpu_cuda_error_slot::drain(channel, out, capacity, dropped);\n}")));
    ASSERT_TRUE(recon.contains(QStringLiteral("    return igpu_cuda_error_slot::pending_word(channel);\n}")));
    const QString slot = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_cuda_error_slot.h"));
    ASSERT_TRUE(slot.contains(QStringLiteral("        ++r.dropped;\n")));
    ASSERT_EQ(3, (int)slot.count(QStringLiteral("s.pending_size[channel].store(")));

    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    // PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r8 (adversary 301908d5:A1): resolved through the loader's deadline-gated lookup
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("LLRAWPROC_GPU_LOOKUP(\"igpu_recon_drain_cuda_errors\")")));
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("LLRAWPROC_GPU_LOOKUP(\"igpu_recon_cuda_error_pending_word\")")));
    // DUALISO-GPU-AMAZE-RECON-CUDA-1: + set_amaze_frame, retain and copy_to_gl (see CapturesTakeFromTheirOwnChannelOnce).
    ASSERT_EQ(7, (int)llrawproc.count(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, ")));
    // The entry: one relaxed load decides; the drain (its lock) only when something is pending.
    ASSERT_TRUE(llrawproc.contains(QStringLiteral(
        "    if(g->cuda_error_pending[channel]\n"
        "     && __atomic_load_n(g->cuda_error_pending[channel], __ATOMIC_RELAXED) != 0)\n"
        "    {\n"
        "        llrawproc_gpu_stage_telemetry_drain(g, channel, &ev->orphans);\n")));
    // The capture drains every note of a failed call (no single take).
    ASSERT_TRUE(llrawproc.contains(QStringLiteral(
        "    if(rc != 0) llrawproc_gpu_stage_telemetry_drain(g, channel, &ev->noted);\n")));
    // Each entry precedes its backend call.
    const int enterClip = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, set_clip_event,"));
    const int enterLuts = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, set_luts_event,"));
    const int enterRun = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, run_event,"));
    const int enterPre = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, &telemetry_event,"));
    ASSERT_TRUE(enterClip > 0 && enterClip < llrawproc.indexOf(QStringLiteral("rc = g->set_clip(g->backend, &clip);")));
    ASSERT_TRUE(enterLuts > 0 && enterLuts < llrawproc.indexOf(QStringLiteral("rc = g->set_luts(g->backend, &luts);")));
    ASSERT_TRUE(enterRun > 0 && enterRun < llrawproc.indexOf(QStringLiteral("rc = g->run_preuploaded(g->backend,")));
    ASSERT_TRUE(enterPre > 0 && enterPre < llrawproc.indexOf(QStringLiteral("rc = g->preupload_frame(g->backend,")));
    // DUALISO-GPU-AMAZE-RECON-CUDA-1: the three new captures enter before their backend calls too.
    const int enterAmaze = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, amaze_event,"));
    const int enterRetain = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, retain_event,"));
    const int enterCopy = llrawproc.indexOf(QStringLiteral("llrawproc_gpu_stage_telemetry_enter(g, &copy_event,"));
    ASSERT_TRUE(enterAmaze > 0 && enterAmaze < llrawproc.indexOf(QStringLiteral("rc = g->set_amaze_frame(g->backend, &amaze_frame);")));
    ASSERT_TRUE(enterRetain > 0 && enterRetain < llrawproc.indexOf(QStringLiteral("g->retain_last_device_output(g->backend,"), enterRetain));
    ASSERT_TRUE(enterCopy > 0 && enterCopy < llrawproc.indexOf(QStringLiteral("rc = g->copy_last_device_output_to_gl_texture(g->backend, gl_texture_id);")));

    core::Fault f;
    f.dll = "recon";
    f.stage = "recon:uncaptured";
    f.cudaCode = 700;
    f.site = "gl_r16:map";
    f.role = "orphan";
    f.dropped = 3;
    const QJsonObject o = parseLine(core::formatFault("s", "utc", f));
    ASSERT_EQ(std::string("orphan"), o.value(QStringLiteral("role")).toString().toStdString());
    ASSERT_EQ(3, o.value(QStringLiteral("dropped")).toInt());
    ASSERT_EQ(std::string("gl_r16:map"), o.value(QStringLiteral("site")).toString().toStdString());
    const QJsonObject d = parseLine(core::formatFault("s", "utc", core::Fault()));
    ASSERT_EQ(std::string("primary"), d.value(QStringLiteral("role")).toString().toStdString());
    ASSERT_EQ(0, d.value(QStringLiteral("dropped")).toInt());
}

// PLAYBACK-BACKEND-STARTUP-LOSS-CLIP-KEY-1 r7 (adversary 4b0306a5:A1): the slot's sequence word is the count of the newest
// note on either channel, read with no lock: after each note it equals that note's own count (what drain hands out) and the
// last-error copy's; a drain, a take and a ring eviction leave it alone. The recon DLL exports its address, and llrawproc
// fetches it with the pending words (gated like them) and reads it at the probe's mark with one atomic load, never through
// igpu_recon_last_cuda_error, which takes the slot's mutex.
TEST(GpuFieldTelemetry, TheSequenceWordIsTheNewestNotesCountWithNoLock)
{
    igpu_cuda_error_t out[IGPU_CUDA_ERROR_PENDING_MAX];
    unsigned long long dropped = 0;
    igpu_cuda_error_slot::drain(IGPU_CUDA_ERROR_CHANNEL_RENDER, out, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    igpu_cuda_error_slot::drain(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD, out, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    const volatile unsigned long long * const word = igpu_cuda_error_slot::sequence_word();
    ASSERT_TRUE(word != nullptr);
    ASSERT_TRUE(word == igpu_cuda_error_slot::sequence_word());   // stable address
    const auto seq = [word]() -> unsigned long long { return *word; };
    igpu_cuda_error_t last;
    for (int i = 0; i < IGPU_CUDA_ERROR_PENDING_MAX + 6; ++i)    // 10 render notes: the render ring evicts two
    {
        const char * site = (i % 3 == 2) ? "preupload:h2d" : "render:run";
        const unsigned long long before = seq();
        igpu_cuda_error_slot::note(700 + i, "cudaErrorTest", site);
        const unsigned long long after = seq();
        ASSERT_EQ(before + 1, after);
        ASSERT_EQ(0, igpu_cuda_error_slot::copy_last(&last));
        ASSERT_EQ(last.count, after);
    }
    const unsigned long long newest = seq();
    const int n = igpu_cuda_error_slot::drain(IGPU_CUDA_ERROR_CHANNEL_RENDER, out, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    ASSERT_EQ(IGPU_CUDA_ERROR_PENDING_MAX, n);
    ASSERT_EQ(2ull, dropped);
    ASSERT_EQ(newest, out[n - 1].count);                          // the newest render note carries the word's value
    ASSERT_EQ(newest, seq());
    ASSERT_EQ(0, igpu_cuda_error_slot::take(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD, &last));
    ASSERT_EQ(newest, seq());
    igpu_cuda_error_slot::drain(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD, out, IGPU_CUDA_ERROR_PENDING_MAX, &dropped);
    ASSERT_EQ(newest, seq());

    const QString header = readRepoFile(QStringLiteral("tools/gpu/igpu_cuda_error.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("const volatile unsigned long long * igpu_recon_cuda_error_sequence_word(void);")));
    const QString def = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.def"));
    ASSERT_TRUE(def.contains(QStringLiteral("    igpu_recon_cuda_error_sequence_word\n")));
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    ASSERT_TRUE(recon.contains(QStringLiteral("    return igpu_cuda_error_slot::sequence_word();\n}")));
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    // r8 (adversary 301908d5:A1): looked up through the loader's deadline-gated lookup, as every export is
    ASSERT_TRUE(llrawproc.contains(QStringLiteral("LLRAWPROC_GPU_LOOKUP(\"igpu_recon_cuda_error_sequence_word\")")));
    ASSERT_FALSE(llrawproc.contains(QStringLiteral("\"igpu_recon_last_cuda_error\"")));
    ASSERT_TRUE(llrawproc.contains(QStringLiteral(
        "            b->seq = __atomic_load_n(g->cuda_error_sequence, __ATOMIC_ACQUIRE);\n")));
}

namespace
{
// The text from `signature` to the end of its function (the first "\n}\n" after it); empty when absent. Unlike functionText
// above (which asserts), a mutant that loses the signature reads as empty here. LOADER-GUARD-TOKENS-1 r3 (adversary
// ca0bf74b:A4): both are looked for in `code`, codeOnly(source), so a brace in a comment does not end the function.
QString functionTextOrEmpty(const QString & source, const QString & code, const QString & signature)
{
    const int at = code.indexOf(signature);
    if (at < 0) return QString();
    const int end = code.indexOf(QStringLiteral("\n}\n"), at);
    return end < 0 ? QString() : source.mid(at, end + 3 - at);
}

QString functionTextOrEmpty(const QString & source, const QString & signature)
{
    return functionTextOrEmpty(source, codeOnly(source), signature);
}

// LOADER-GUARD-TOKENS-1 r3: a whole C identifier as GCC reads it: `$`, UTF-8 letters and \u escapes belong to it (adversary
// ca0bf74b:A3).
const QRegularExpression & cIdentifier()
{
    static const QRegularExpression re(QStringLiteral("(?:[A-Za-z0-9_$]|[^\\x00-\\x7F]|\\\\u[0-9A-Fa-f]{4}|\\\\U[0-9A-Fa-f]{8})+"));
    return re;
}

const QString kRawLookup = QStringLiteral("GetProcAddress");
const QStringList kGatedLookups = {QStringLiteral("LLRAWPROC_GPU_LOOKUP"), QStringLiteral("LLRAWPROC_GPU_RESOLVE_TYPED"),
                                   QStringLiteral("llrawproc_gpu_export_lookup"), QStringLiteral("llrawproc_gpu_export_resolve")};

// r3 (sol r2 H3, adversary ca0bf74b:A2, 2c856d51:A1, A2): whether `name`, a longer identifier that ends in a lookup's name, is
// only data: the file declares it with an arithmetic type (or as a pointer to one, or an array), which C cannot call, and no
// statement that names it also takes a lookup's address. errorFromGetProcAddress is; a function, a macro, a function pointer in
// any form, a name of another type, and a name this file does not declare are not, so every use of them counts.
bool isOnlyData(const QString & fileCode, const QString & name, QStringList seen = {})
{
    seen << name;
    static const QStringList lookups = QStringList(kGatedLookups) << kRawLookup;
    static const QRegularExpression directive(QStringLiteral("^[ \\t]*(?:#|%:)(?:[^\\n]*\\\\\\n)*[^\\n]*"), QRegularExpression::MultilineOption);
    // an arithmetic type (static or const alone is none: the next word is the type), then any earlier declarators, then this
    // one's stars and parentheses
    static const QString qualifier = QStringLiteral("(?:static|extern|register|const|volatile)\\b[\\s*]*");
    static const QString arithmetic = QStringLiteral(
        "(?:signed|unsigned|char|short|int|long|float|double|_Bool|bool|BOOL|BYTE|WORD|DWORD|DWORD64|INT|UINT|LONG|ULONG|LONGLONG"
        "|ULONGLONG|HRESULT|LPCSTR|size_t|u?int(?:8|16|32|64)_t)\\b[\\s*]*");
    static const QRegularExpression declares(QStringLiteral("\\A\\s*(?:for\\s*\\(\\s*)?(?:%1)*%2(?:%1|%2)*(?:([^;]*),)?[\\s*(]*\\z")
                                                 .arg(qualifier, arithmetic));
    static const QRegularExpression functionTail(QStringLiteral("\\A(?:\\s|\\[[^\\]]*\\]|\\))*\\("));
    // any other type: only words and stars before the name, or two words and a parenthesis
    static const QRegularExpression otherType(QStringLiteral(
        "\\A\\s*(?!(?:return|else|do|case|goto|sizeof)\\b)[A-Za-z_$][\\w$]*(?:(?:[\\s*]+[A-Za-z_$][\\w$]*)*[\\s*]*|(?:[\\s*]+[A-Za-z_$][\\w$]*)+[\\s*]*\\([\\s*(]*)\\z"));
    const auto names = [](const QString & text, const QString & wanted) {
        for (QRegularExpressionMatchIterator it = cIdentifier().globalMatch(text); it.hasNext();)
            if (it.next().captured() == wanted) return true;
        return false;
    };
    QString code = fileCode;
    for (QRegularExpressionMatchIterator it = directive.globalMatch(fileCode); it.hasNext();)
    {
        const QRegularExpressionMatch m = it.next();
        if (names(m.captured(), name)) return false;
        code.replace(m.capturedStart(), m.capturedLength(), QString(m.capturedLength(), QLatin1Char(' ')));
    }
    bool declared = false;
    for (QRegularExpressionMatchIterator it = cIdentifier().globalMatch(code); it.hasNext();)
    {
        const QRegularExpressionMatch use = it.next();
        if (use.captured() != name) continue;
        int from = static_cast<int>(use.capturedStart());
        while (from > 0 && !QStringLiteral(";{}").contains(code[from - 1])) --from;
        int to = static_cast<int>(code.indexOf(QLatin1Char(';'), use.capturedEnd()));
        if (to < 0) to = static_cast<int>(code.size());
        const QString head = code.mid(from, use.capturedStart() - from);
        const QString tail = code.mid(use.capturedEnd(), to - use.capturedEnd());
        if (tail.trimmed().startsWith(QLatin1Char('('))) return false;
        const QString statement = code.mid(from, to - from);
        for (QRegularExpressionMatchIterator s = cIdentifier().globalMatch(statement); s.hasNext();)
        {
            const QRegularExpressionMatch m = s.next();
            const QString other = m.captured();
            if (seen.contains(other) || statement.mid(m.capturedEnd()).trimmed().startsWith(QLatin1Char('('))) continue;   // a call's result is no address
            for (const QString & lookup : lookups)
                if (other == lookup || (other.endsWith(lookup) && !isOnlyData(fileCode, other, seen))) return false;
        }
        const QRegularExpressionMatch declaration = declares.match(head);
        const QString earlier = declaration.captured(1);
        if (declaration.hasMatch() && earlier.count(QLatin1Char('(')) == earlier.count(QLatin1Char(')')))
        {
            if (functionTail.match(tail).hasMatch()) return false;   // a function, or a pointer to one, that returns the type
            declared = true;
        }
        else if (otherType.match(head).hasMatch()) return false;
    }
    return declared;
}

// The uses in `code` of the names in `lookups`: each spelled exactly, in any form (call, parenthesized, value), and each longer
// identifier that ends in one, unless the whole file `fileCode` shows it is only data.
struct LookupUse { int at; bool call; QString name; };
QList<LookupUse> lookupUses(const QString & code, const QString & fileCode, const QStringList & lookups)
{
    QList<LookupUse> uses;
    for (QRegularExpressionMatchIterator it = cIdentifier().globalMatch(code); it.hasNext();)
    {
        const QRegularExpressionMatch m = it.next();
        const QString name = m.captured();
        for (const QString & lookup : lookups)
        {
            if (!name.endsWith(lookup)) continue;
            int after = static_cast<int>(m.capturedEnd());
            while (after < code.size() && code[after].isSpace()) ++after;
            const bool call = after < code.size() && code[after] == QLatin1Char('(');
            if (name == lookup || call || !isOnlyData(fileCode, name))
                uses << LookupUse{static_cast<int>(m.capturedStart()), call, name};
            break;
        }
    }
    return uses;
}

// r7 pass 1 (adversary b6832e0f:A1): in the DLL loader, every export lookup (GetProcAddress) comes before the first DLL
// callback (a resolved `.typed(` call), and each callback's `if` reads the probe deadline. Then nothing in the resolve stage
// starts after a callback without a fresh deadline read, and the last callback is the last step before the final gate. Returns
// what is wrong, so the test can check it against a mutant.
QStringList loaderLookupOrderProblems(const QString & llrawproc)
{
    QStringList problems;
    const QString fileCode = codeOnly(llrawproc);
    const QString body = functionTextOrEmpty(llrawproc, fileCode,
        QStringLiteral("static int llrawproc_gpu_export_backend_available_named(int prefer_playback_dll, const char * backend_name_override)"));
    if (body.isEmpty()) return {QStringLiteral("loader body not found")};
    // PLAYBACK-BACKEND-LOADER-GUARD-TOKENS-1 (sol r14 key on #1123): names are matched in code (`code`: comments and
    // strings blanked, offsets kept), so spacing hides none; r2 (fable r1 H3): a longer name that ends in one counts too, r3
    // (sol r2 H3): unless the file shows it is only data (isOnlyData), such as a diagnostic variable. The four lines that define and
    // undefine the two lookup macros are pinned, each exactly once, and blanked. In the rest, a line splice is refused (it can
    // cut any name in two), and so is a lookup name that is not a direct call (a function pointer calls it later under another name).
    // No other preprocessor line may stand in the loader, so no macro defined there hides a lookup or holds the gate.
    // Limits: this reads text, not preprocessed C. A lookup under a name that does not end in a lookup's, or that a macro
    // defined elsewhere builds or renames, or code an #if removes in the resolver, is out of its reach.
    QString text = body;
    QString code = codeOnly(body);
    for (const QString & line : {
             QStringLiteral("#define LLRAWPROC_GPU_LOOKUP(symbol) llrawproc_gpu_export_lookup(g->dll, symbol, &lookup_refused)\n"),
             QStringLiteral("#define LLRAWPROC_GPU_RESOLVE_TYPED(member, type, symbol) \\\n"
                            "    do { \\\n"
                            "        union { FARPROC raw; type typed; } resolved; \\\n"
                            "        resolved.raw = llrawproc_gpu_export_resolve(g->dll, symbol, &lookup_refused); \\\n"
                            "        g->member = resolved.typed; \\\n"
                            "    } while(0)\n"),
             QStringLiteral("#undef LLRAWPROC_GPU_LOOKUP\n"), QStringLiteral("#undef LLRAWPROC_GPU_RESOLVE_TYPED\n")})
    {
        const int at = code.indexOf(line);
        if (at < 0 || code.indexOf(line, at + 1) >= 0)
        {
            problems << QStringLiteral("not the one pinned lookup macro line: %1").arg(line.section(QLatin1Char('\n'), 0, 0));
            continue;
        }
        const QString blank(line.size(), QLatin1Char(' '));
        text.replace(at, line.size(), blank);
        code.replace(at, line.size(), blank);
    }
    // (adversary e96d5151:A1) or any trigraph, live under the -std=c99 llrawproc.c is built with.
    static const QRegularExpression splice(QStringLiteral("\\\\\\s*\\n|[?]{2}"));
    if (splice.match(text).hasMatch()) problems << QStringLiteral("a line splice or trigraph in the loader");
    static const QRegularExpression directive(QStringLiteral("#|%:"));
    if (directive.match(code).hasMatch()) problems << QStringLiteral("a preprocessor line in the loader besides the pinned ones");
    // (adversary 1ef59656:A3) the text ends at the first column-0 brace: unbalanced, that is not the function's own end.
    // r2 (fable r1 H1): the brace digraphs count as the braces they are.
    const auto balanced = [](const QString & c) {
        return c.count(QLatin1Char('{')) + c.count(QStringLiteral("<%")) == c.count(QLatin1Char('}')) + c.count(QStringLiteral("%>"));
    };
    if (!balanced(code)) problems << QStringLiteral("the loader's braces do not balance");
    int lastLookup = -1;
    for (const LookupUse & use : lookupUses(code, fileCode, kGatedLookups))
    {
        lastLookup = use.at;
        if (!use.call)
            problems << QStringLiteral("a lookup name that is not a direct call: %1").arg(use.name);
    }
    // r8 (adversary 301908d5:A1): no lookup in the loader calls GetProcAddress itself (spaced or not): each goes through the
    // gated lookup, whose body reads the deadline first, and the resolver goes through it too. A lookup refused there
    // abandons the module once the lookups end.
    // r8 pass 13 (adversary 8c37fd5a:A5): any use of the name in code (comments and strings blanked, length kept), so a
    // parenthesized (GetProcAddress)(...) or a function-pointer use is a raw lookup too.
    const QList<LookupUse> raw = lookupUses(code, fileCode, {kRawLookup});
    if (!raw.isEmpty())
    {
        const int line = static_cast<int>(body.lastIndexOf(QLatin1Char('\n'), raw.first().at)) + 1;
        problems << QStringLiteral("a lookup with no deadline read of its own: %1")
                        .arg(body.mid(line, body.indexOf(QLatin1Char('\n'), line) - line).trimmed());
    }
    const QString gatedLookup = QStringLiteral(
        "static FARPROC llrawproc_gpu_export_lookup(HMODULE dll, const char * name, int * refused)\n{\n"
        "    if(g_llrawproc_gpu_export_lookup_hook_for_testing) g_llrawproc_gpu_export_lookup_hook_for_testing(name);\n"
        "    if(*refused || llrpGpuPlaybackReconWedged()) { *refused = 1; return NULL; }\n"
        "    InterlockedIncrement(&g_llrawproc_gpu_export_lookups_made);\n"
        "    return GetProcAddress(dll, name);\n}\n");
    if (functionTextOrEmpty(llrawproc, fileCode, QStringLiteral("static FARPROC llrawproc_gpu_export_lookup(")) != gatedLookup)
        problems << QStringLiteral("the lookup does not read the deadline before its GetProcAddress");
    const QString resolver = functionTextOrEmpty(llrawproc, fileCode, QStringLiteral("static FARPROC llrawproc_gpu_export_resolve("));
    const QString resolverCode = codeOnly(resolver);
    if (!resolverCode.contains(QStringLiteral("FARPROC proc = llrawproc_gpu_export_lookup(dll, name, refused);\n"))
        || !lookupUses(resolverCode, fileCode, {kRawLookup}).isEmpty())
        problems << QStringLiteral("the resolver does not go through the gated lookup");
    if (splice.match(resolver).hasMatch()) problems << QStringLiteral("a line splice or trigraph in the resolver");
    if (!balanced(resolverCode)) problems << QStringLiteral("the resolver's braces do not balance");
    // The refused-lookup gate comes after the last lookup of any spelling.
    const QString refusedGate = QStringLiteral("    if(lookup_refused) { llrawproc_gpu_export_backend_abandon(g); return 0; }");
    const int refusedAt = code.indexOf(refusedGate);
    if (refusedAt < 0 || refusedAt < lastLookup
        || refusedAt > code.indexOf(QStringLiteral("llrawproc_gpu_probe_boundary_mark(g); if(llrpGpuPlaybackReconWedged())")))
        problems << QStringLiteral("no abandon after a refused lookup, before the mark");
    const QString callback = QStringLiteral(".typed(");
    static const QRegularExpression anyCallback(QStringLiteral("\\.\\s*typed\\s*\\("));
    if (code.count(anyCallback) != code.count(callback)) problems << QStringLiteral("a callback spelled with spacing");
    const int firstCallback = body.indexOf(callback);
    if (lastLookup < 0) problems << QStringLiteral("no export lookup");
    if (firstCallback < 0) problems << QStringLiteral("no callback");
    if (lastLookup >= 0 && firstCallback >= 0 && lastLookup > firstCallback)
        problems << QStringLiteral("a lookup after the first callback: %1")
                        .arg(body.mid(lastLookup, body.indexOf(QLatin1Char('\n'), lastLookup) - lastLookup).trimmed());
    int previousCallback = -1;
    for (int at = body.indexOf(callback); at >= 0; at = body.indexOf(callback, at + 1))
    {
        const int gate = body.lastIndexOf(QStringLiteral("if("), at);
        // r8 (adversary 301908d5:A4): the deadline read is the condition's last top-level conjunct, so it always runs when
        // the callback can: no top-level ||, and no read hidden in a sub-expression such as (1 || !llrpGpuPlaybackReconWedged()).
        QString condition;
        bool topLevelOr = false;
        if (gate >= 0)
        {
            int depth = 0;
            for (int i = gate + 2; i < body.size(); ++i)
            {
                const QChar c = body.at(i);
                if (c == QLatin1Char('(')) ++depth;
                else if (c == QLatin1Char(')') && --depth == 0) { condition = body.mid(gate + 3, i - gate - 3); break; }
                else if (depth == 1 && c == QLatin1Char('|') && i + 1 < body.size() && body.at(i + 1) == QLatin1Char('|')) topLevelOr = true;
            }
        }
        // r8 (adversary 301908d5:A3): and the if is the callback's own, never one an earlier callback already used.
        if (gate < 0 || gate < previousCallback || topLevelOr || !condition.endsWith(QStringLiteral("&& !llrpGpuPlaybackReconWedged()")))
            problems << QStringLiteral("a callback with no deadline read in its if: %1")
                            .arg(body.mid(at, body.indexOf(QLatin1Char('\n'), at) - at).trimmed());
        previousCallback = at;
    }
    return problems;
}
} // namespace

TEST(GpuFieldTelemetry, EveryLoaderLookupPrecedesTheFirstDllCallback)
{
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QStringList problems = loaderLookupOrderProblems(llrawproc);
    ASSERT_EQ(std::string(), problems.join(QStringLiteral("; ")).toStdString());
    // The mutant: b6832e0f's order, the sequence-word lookup after the pending-word callbacks.
    const QString lookupLine = QStringLiteral("        sequence.raw = LLRAWPROC_GPU_LOOKUP(\"igpu_recon_cuda_error_sequence_word\");\n");
    const QString lastCallback = QStringLiteral("                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);\n");
    ASSERT_EQ(1, (int)llrawproc.count(lookupLine));
    ASSERT_EQ(1, (int)llrawproc.count(lastCallback));
    QString mutant = llrawproc;
    mutant.remove(lookupLine);
    mutant.replace(lastCallback, lastCallback + lookupLine);
    const QStringList caught = loaderLookupOrderProblems(mutant);
    ASSERT_EQ(1, (int)caught.size());
    ASSERT_EQ(std::string("a lookup after the first callback: LLRAWPROC_GPU_LOOKUP(\"igpu_recon_cuda_error_sequence_word\");"),
              caught.first().toStdString());
    // And a callback whose if lost its deadline read.
    QString ungated = llrawproc;
    ungated.replace(QStringLiteral("if(sequence.typed && (g->drain_cuda_errors || g->take_cuda_error) && !llrpGpuPlaybackReconWedged())"),
                    QStringLiteral("if(sequence.typed && (g->drain_cuda_errors || g->take_cuda_error))"));
    ASSERT_TRUE(ungated != llrawproc);
    ASSERT_TRUE(loaderLookupOrderProblems(ungated).join(QStringLiteral("; ")).contains(QStringLiteral("no deadline read")));
    // r7 pass 2 (adversary 5a9584a4:A2): the macro form of a late lookup, the adversary's input, is caught too.
    QString lateMacro = llrawproc;
    lateMacro.replace(lastCallback,
                      lastCallback + QStringLiteral("        LLRAWPROC_GPU_RESOLVE_TYPED(describe, llrawproc_gpu_describe_fn, \"igpu_recon_describe\");\n"));
    ASSERT_TRUE(lateMacro != llrawproc);
    ASSERT_TRUE(loaderLookupOrderProblems(lateMacro).join(QStringLiteral("; ")).contains(QStringLiteral("a lookup after the first callback")));

    // r8 (adversary 301908d5:A1): every lookup reads the deadline itself. The mutants: 301908d5's own form (the sequence
    // lookup a raw GetProcAddress between the pending-word lookup and its callbacks' deadline read), the same spaced, the
    // gated lookup without its deadline read, and the loader without its abandon after a refused lookup.
    const QString gatedSequence = QStringLiteral("LLRAWPROC_GPU_LOOKUP(\"igpu_recon_cuda_error_sequence_word\")");
    QString rawSequence = llrawproc;
    rawSequence.replace(gatedSequence, QStringLiteral("GetProcAddress(g->dll, \"igpu_recon_cuda_error_sequence_word\")"));
    ASSERT_TRUE(rawSequence != llrawproc);
    ASSERT_EQ(std::string("a lookup with no deadline read of its own: sequence.raw = GetProcAddress(g->dll, \"igpu_recon_cuda_error_sequence_word\");"),
              loaderLookupOrderProblems(rawSequence).join(QStringLiteral("; ")).toStdString());
    QString spacedSequence = llrawproc;
    spacedSequence.replace(gatedSequence, QStringLiteral("GetProcAddress (g->dll, \"igpu_recon_cuda_error_sequence_word\")"));
    ASSERT_TRUE(loaderLookupOrderProblems(spacedSequence).join(QStringLiteral("; ")).contains(QStringLiteral("no deadline read of its own")));
    // r8 pass 13 (adversary 8c37fd5a:A5): the adversary's input, a parenthesized lookup after the preupload callback.
    QString parenthesized = llrawproc;
    parenthesized.replace(lastCallback, lastCallback + QStringLiteral("        (void)(GetProcAddress)(g->dll, \"igpu_recon_describe\");\n"));
    ASSERT_TRUE(parenthesized != llrawproc);
    ASSERT_EQ(std::string("a lookup with no deadline read of its own: (void)(GetProcAddress)(g->dll, \"igpu_recon_describe\");"),
              loaderLookupOrderProblems(parenthesized).join(QStringLiteral("; ")).toStdString());
    const QString lookupGate = QStringLiteral("    if(*refused || llrpGpuPlaybackReconWedged()) { *refused = 1; return NULL; }\n");
    ASSERT_EQ(1, (int)llrawproc.count(lookupGate));
    QString ungatedLookup = llrawproc;
    ungatedLookup.remove(lookupGate);
    ASSERT_EQ(std::string("the lookup does not read the deadline before its GetProcAddress"),
              loaderLookupOrderProblems(ungatedLookup).join(QStringLiteral("; ")).toStdString());
    QString rawResolver = llrawproc;
    rawResolver.replace(QStringLiteral("FARPROC proc = llrawproc_gpu_export_lookup(dll, name, refused);\n"),
                        QStringLiteral("FARPROC proc = GetProcAddress(dll, name);\n"));
    ASSERT_TRUE(rawResolver != llrawproc);
    ASSERT_EQ(std::string("the resolver does not go through the gated lookup"),
              loaderLookupOrderProblems(rawResolver).join(QStringLiteral("; ")).toStdString());
    QString noAbandon = llrawproc;
    noAbandon.remove(QStringLiteral("    if(lookup_refused) { llrawproc_gpu_export_backend_abandon(g); return 0; }"));
    ASSERT_TRUE(noAbandon != llrawproc);
    ASSERT_EQ(std::string("no abandon after a refused lookup, before the mark"),
              loaderLookupOrderProblems(noAbandon).join(QStringLiteral("; ")).toStdString());
    // r8 (adversary 301908d5:A3, A4): each pending-word callback has its own if, whose last top-level conjunct is the
    // deadline read. The mutants: the preupload callback back under the render callback's if (r7's shape), the read made
    // dead inside (1 || ...), and a top-level || ahead of it.
    const QString preuploadGate = QStringLiteral(
        "        if(resolved.typed && g->drain_cuda_errors && g->cuda_error_pending[IGPU_CUDA_ERROR_CHANNEL_RENDER] && !llrpGpuPlaybackReconWedged())");
    ASSERT_EQ(1, (int)llrawproc.count(preuploadGate));
    QString sharedGate = llrawproc;
    sharedGate.replace(preuploadGate, QStringLiteral("        /* shared */ do"));
    sharedGate.replace(QStringLiteral("                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);\n"),
                       QStringLiteral("                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD); while(0);\n"));
    ASSERT_TRUE(loaderLookupOrderProblems(sharedGate).join(QStringLiteral("; ")).contains(QStringLiteral("no deadline read in its if: .typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD)")));
    QString deadRead = llrawproc;
    deadRead.replace(preuploadGate, QString(preuploadGate).replace(QStringLiteral("&& !llrpGpuPlaybackReconWedged()"),
                                                                   QStringLiteral("&& (1 || !llrpGpuPlaybackReconWedged())")));
    ASSERT_TRUE(deadRead != llrawproc);
    ASSERT_TRUE(loaderLookupOrderProblems(deadRead).join(QStringLiteral("; ")).contains(QStringLiteral("no deadline read in its if")));
    QString orAhead = llrawproc;
    orAhead.replace(preuploadGate, QString(preuploadGate).replace(QStringLiteral("if(resolved.typed && "),
                                                                  QStringLiteral("if(1 || resolved.typed && ")));
    ASSERT_TRUE(orAhead != llrawproc);
    ASSERT_TRUE(loaderLookupOrderProblems(orAhead).join(QStringLiteral("; ")).contains(QStringLiteral("no deadline read in its if")));
}

// PLAYBACK-BACKEND-LOADER-GUARD-TOKENS-1: the spellings the sol r14 key on #1123 got past the guard above, and their siblings.
// Each row injects one into the real source and names the problem the guard must report; every row that is not refused for that
// reason is listed, with what the guard said instead.
TEST(GpuFieldTelemetry, NoSpellingHidesALoaderLookupFromTheOrderGuard)
{
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    ASSERT_EQ(std::string(), loaderLookupOrderProblems(llrawproc).join(QStringLiteral("; ")).toStdString());   // positive control
    const QString lastCallback = QStringLiteral("                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);\n");
    const QString firstCallbackIf = QStringLiteral("        if(sequence.typed && (g->drain_cuda_errors || g->take_cuda_error) && ");
    const QString gate = QStringLiteral("    if(lookup_refused) { llrawproc_gpu_export_backend_abandon(g); return 0; }");
    const QString lookupUndef = QStringLiteral("#undef LLRAWPROC_GPU_LOOKUP\n");
    const QString typedUndef = QStringLiteral("#undef LLRAWPROC_GPU_RESOLVE_TYPED\n");
    const QString lookupDefine = QStringLiteral("#define LLRAWPROC_GPU_LOOKUP(symbol) llrawproc_gpu_export_lookup(g->dll, symbol, &lookup_refused)\n");
    const QString resolverLookup = QStringLiteral("    FARPROC proc = llrawproc_gpu_export_lookup(dll, name, refused);\n");
    const QString loaderEnd = QStringLiteral("    g->notch_configured = 0;\n\n    return 1;\n}\n");
    for (const QString & anchor : {lastCallback, firstCallbackIf, gate, lookupUndef, typedUndef, lookupDefine, resolverLookup, loaderEnd})
        ASSERT_EQ(1, (int)llrawproc.count(anchor));
    const auto with = [&llrawproc](const QString & anchor, const QString & replacement) {
        QString mutant = llrawproc;
        mutant.replace(anchor, replacement);
        return mutant;
    };
    // the same through a file, for text the reader could change
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto fromFile = [&dir](const QString & text) {
        QFile file(dir.filePath(QStringLiteral("mutant.c")));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(text.toUtf8());
        file.close();
        return readSourceFile(file.fileName());
    };
    // a file-scope wrapper, for the uses of it below
    const QString resolverHead = QStringLiteral("static FARPROC llrawproc_gpu_export_resolve(HMODULE dll, const char * name, int * refused)\n");
    ASSERT_EQ(1, (int)llrawproc.count(resolverHead));
    const QString wrapper = QStringLiteral("static FARPROC auditGetProcAddress(HMODULE dll, const char * name) { return GetProcAddress(dll, name); }\n");
    const QString rawArray = QStringLiteral("static FARPROC (WINAPI *auditGetProcAddress[1])(HMODULE, LPCSTR) = { GetProcAddress };\n");
    const QString rawPointer = QStringLiteral("typedef FARPROC (WINAPI *audit_raw_fn)(HMODULE, LPCSTR);\nstatic audit_raw_fn auditGetProcAddress;\n"
                                              "static void prepare_audit_lookup(void) { (auditGetProcAddress) = GetProcAddress; }\n");
    const QString afterCallback = QStringLiteral("a lookup after the first callback");
    const QString afterGate = QStringLiteral("no abandon after a refused lookup, before the mark");
    const QString spliced = QStringLiteral("a line splice or trigraph in the ");
    const QString notACall = QStringLiteral("a lookup name that is not a direct call");
    const QString notPinned = QStringLiteral("not the one pinned lookup macro line");
    const QString directive = QStringLiteral("a preprocessor line in the loader besides the pinned ones");
    const QString cutShort = QStringLiteral("braces do not balance");
    const QString noDeadline = QStringLiteral("a lookup with no deadline read of its own");
    struct Row { const char * name; QString mutant; QString problem; };
    const std::vector<Row> rows = {
        // shape 1 and its siblings: any spacing between the name and its parenthesis
        {"spaced call", with(lastCallback, lastCallback + QStringLiteral("        (void)LLRAWPROC_GPU_LOOKUP (\"igpu_recon_describe\");\n")), afterCallback},
        {"tab-spaced call", with(lastCallback, lastCallback + QStringLiteral("        (void)LLRAWPROC_GPU_LOOKUP\t(\"igpu_recon_describe\");\n")), afterCallback},
        {"comment-separated call", with(lastCallback, lastCallback + QStringLiteral("        (void)LLRAWPROC_GPU_LOOKUP/* x */(\"igpu_recon_describe\");\n")), afterCallback},
        {"newline-separated call", with(lastCallback, lastCallback + QStringLiteral("        (void)LLRAWPROC_GPU_LOOKUP\n            (\"igpu_recon_describe\");\n")), afterCallback},
        {"spaced helper call", with(lastCallback, lastCallback + QStringLiteral("        (void)llrawproc_gpu_export_lookup (g->dll, \"igpu_recon_describe\", &lookup_refused);\n")), afterCallback},
        // shape 2 and its siblings: a splice anywhere but in the one pinned macro
        {"spliced GetProcAddress", with(lastCallback, lastCallback + QStringLiteral("        (void)GetProc\\\nAddress(g->dll, \"igpu_recon_describe\");\n")), spliced},
        {"spliced macro name", with(lastCallback, lastCallback + QStringLiteral("        (void)LLRAWPROC_GPU_\\\nLOOKUP(\"igpu_recon_describe\");\n")), spliced},
        {"splice with trailing blanks", with(lastCallback, lastCallback + QStringLiteral("        (void)GetProc\\ \t\nAddress(g->dll, \"igpu_recon_describe\");\n")), spliced},
        {"splice in the resolver", with(resolverLookup, resolverLookup + QStringLiteral("    if(!proc) proc = GetProc\\\nAddress(dll, name);\n")), spliced},
        // (adversary e96d5151:A1) the trigraph of a backslash splices too, in a C99 build; "?\?" keeps it out of this file
        {"trigraph-spliced GetProcAddress", with(lastCallback, lastCallback + QStringLiteral("        (void)GetProc?\?/\nAddress(g->dll, \"igpu_recon_describe\");\n")), spliced},
        {"trigraph-spliced macro name", with(lastCallback, lastCallback + QStringLiteral("        (void)LLRAWPROC_GPU_?\?/\nLOOKUP(\"igpu_recon_describe\");\n")), spliced},
        {"trigraph splice in the resolver", with(resolverLookup, resolverLookup + QStringLiteral("    if(!proc) proc = GetProc?\?/\nAddress(dll, name);\n")), spliced},
        // shape 3 and its siblings: after the refused-lookup gate, before the macro's #undef
        {"late lookup", with(typedUndef, QStringLiteral("    LLRAWPROC_GPU_RESOLVE_TYPED(describe, llrawproc_gpu_describe_fn, \"igpu_recon_describe\");\n") + typedUndef), afterGate},
        {"late spaced lookup", with(typedUndef, QStringLiteral("    LLRAWPROC_GPU_RESOLVE_TYPED (describe, llrawproc_gpu_describe_fn, \"igpu_recon_describe\");\n") + typedUndef), afterGate},
        {"late spaced helper call", with(typedUndef, typedUndef + QStringLiteral("    (void)llrawproc_gpu_export_resolve (g->dll, \"igpu_recon_describe\", &lookup_refused);\n")), afterGate},
        {"gate only in a comment", with(gate, QStringLiteral("    /*\n") + gate + QStringLiteral(" */")), afterGate},
        // a use the order rule cannot place: the name as a value (called later under another name) or redefined
        {"function pointer", with(lookupDefine, lookupDefine + QStringLiteral("    FARPROC (* late)(HMODULE, const char *, int *) = llrawproc_gpu_export_lookup;\n")), notACall},
        {"parenthesized name", with(lastCallback, lastCallback + QStringLiteral("        (void)(llrawproc_gpu_export_lookup)(g->dll, \"igpu_recon_describe\", &lookup_refused);\n")), notACall},
        {"changed macro", with(lookupDefine, QStringLiteral("#define LLRAWPROC_GPU_LOOKUP(symbol) other_lookup(g->dll, symbol, &lookup_refused)\n")), notPinned},
        // (adversary 1ef59656:A1, A2) the gate or an #undef that is only another macro's text, and other directives
        {"gate in a macro's text", with(gate, QStringLiteral("#define MLV_UNUSED_REFUSAL /**/") + gate.trimmed()), directive},
        {"lookup #undef in a macro's text", with(lookupUndef, QStringLiteral("#define MLV_KEEP_LOOKUP ") + lookupUndef), directive},
        {"typed #undef in a macro's text", with(typedUndef, QStringLiteral("#define MLV_KEEP_TYPED ") + typedUndef), directive},
        {"second define", with(lookupDefine, lookupDefine + QStringLiteral("#define LLRAWPROC_GPU_LOOKUP(symbol)  llrawproc_gpu_export_lookup(g->dll, symbol, &lookup_refused)\n")), directive},
        {"gate under #if 0", with(gate, QStringLiteral("#if 0\n") + gate).replace(typedUndef, QStringLiteral("#endif\n") + typedUndef), directive},
        {"digraph directive", with(lookupDefine, lookupDefine + QStringLiteral("%:define LATE_LOOKUP LLRAWPROC_GPU_LOOKUP\n")), directive},
        // (adversary 1ef59656:A3) an inner block closed in column 0 ends the text the guard reads, ahead of a late lookup
        {"loader cut short", with(loaderEnd, QStringLiteral("    {\n        (void)0;\n}\n    (void)GetProcAddress(g->dll, \"igpu_recon_describe\");\n") + loaderEnd), QStringLiteral("the loader's ") + cutShort},
        {"resolver cut short", with(resolverLookup, resolverLookup + QStringLiteral("    {\n        (void)0;\n}\n    if(!proc) proc = GetProcAddress(dll, name);\n")), QStringLiteral("the resolver's ") + cutShort},
        // (adversary 1ef59656:A6) the resolver's gated call only in a comment
        {"commented resolver call", with(resolverLookup, QStringLiteral("    /*\n") + resolverLookup + QStringLiteral("    */\n    FARPROC proc = NULL;\n")), QStringLiteral("the resolver does not go through the gated lookup")},
        // r2 (fable r1 B1) a comment that opens with slash, star, slash is still open: what looks like a line comment in it
        // hides nothing, and the call after its real end is live
        {"raw lookup behind /*/", with(lastCallback, lastCallback + QStringLiteral("        /*/ // */ (void)GetProcAddress(g->dll, \"igpu_recon_describe\");\n")), noDeadline},
        {"typed lookup behind /*/", with(lastCallback, lastCallback + QStringLiteral("        /*/ // */ LLRAWPROC_GPU_RESOLVE_TYPED(describe, llrawproc_gpu_describe_fn, \"igpu_recon_describe\");\n")), afterCallback},
        {"late typed lookup behind /*/", with(typedUndef, QStringLiteral("    /*/ // */ LLRAWPROC_GPU_RESOLVE_TYPED(describe, llrawproc_gpu_describe_fn, \"igpu_recon_describe\");\n") + typedUndef), afterGate},
        {"helper call behind /*/", with(lastCallback, lastCallback + QStringLiteral("        /*/ // */ (void)llrawproc_gpu_export_lookup(g->dll, \"igpu_recon_describe\", &lookup_refused);\n")), afterCallback},
        // (fable r1 H2) and what stands inside such a comment is dead: the gate, the resolver's call; an #if 0 after it is live
        {"dead gate in /*/", with(gate, QStringLiteral("/*/") + gate + QStringLiteral(" /**/")), afterGate},
        {"commented resolver call in /*/", with(resolverLookup, QStringLiteral("    /*/ ") + resolverLookup.trimmed() + QStringLiteral("\n    */ FARPROC proc = NULL;\n")), QStringLiteral("the resolver does not go through the gated lookup")},
        {"#if 0 behind /*/", with(gate, QStringLiteral("/*/ // */ #if 0\n") + gate).replace(typedUndef, QStringLiteral("/*/ // */ #endif\n") + typedUndef), directive},
        // (fable r1 H1) an inner block opened with the brace digraph and closed in column 0
        {"loader cut short, digraph", with(loaderEnd, QStringLiteral("    <%\n        (void)0;\n}\n    (void)GetProcAddress(g->dll, \"igpu_recon_describe\");\n") + loaderEnd), QStringLiteral("the loader's ") + cutShort},
        {"resolver cut short, digraph", with(resolverLookup, resolverLookup + QStringLiteral("    <%\n        (void)0;\n}\n    if(!proc) proc = GetProcAddress(dll, name);\n")), QStringLiteral("the resolver's ") + cutShort},
        // (fable r1 H3) a wrapper macro defined outside the loader, whose name ends in a lookup's
        {"prefixed macro", with(lastCallback, lastCallback + QStringLiteral("        (void)MY_LLRAWPROC_GPU_LOOKUP(\"igpu_recon_describe\");\n")), afterCallback},
        {"prefixed raw lookup", with(lastCallback, lastCallback + QStringLiteral("        (void)MyGetProcAddress(g->dll, \"igpu_recon_describe\");\n")), noDeadline},
        // r3 (sol r2 H3): prefixed calls remain refused, including after a harmless diagnostic variable with the same suffix.
        {"prefixed underscored raw lookup", with(lastCallback, lastCallback + QStringLiteral("        (void)prefixed_GetProcAddress(g->dll, \"igpu_recon_describe\");\n")), noDeadline},
        {"prefixed helper call", with(lastCallback, lastCallback + QStringLiteral("        (void)my_llrawproc_gpu_export_lookup(g->dll, \"igpu_recon_describe\", &lookup_refused);\n")), afterCallback},
        {"raw lookup after diagnostic variable", with(lastCallback, lastCallback + QStringLiteral("        DWORD errorFromGetProcAddress = GetLastError(); (void)errorFromGetProcAddress;\n        (void)GetProcAddress(g->dll, \"igpu_recon_describe\");\n")), noDeadline},
        {"resolver raw lookup after diagnostic variable", with(resolverLookup, resolverLookup + QStringLiteral("    DWORD errorFromGetProcAddress = GetLastError(); (void)errorFromGetProcAddress;\n    if(!proc) proc = GetProcAddress(dll, name);\n")), QStringLiteral("the resolver does not go through the gated lookup")},
        // (adversary ca0bf74b:A1) a lone CR ends a line for the compiler: what follows a line comment there is live
        {"raw lookup after a lone CR", fromFile(with(lastCallback, lastCallback + QStringLiteral("        // note\r        (void)GetProcAddress(g->dll, \"igpu_recon_describe\");\n"))), noDeadline},
        {"typed lookup after a lone CR", fromFile(with(lastCallback, lastCallback + QStringLiteral("        // note\r        LLRAWPROC_GPU_RESOLVE_TYPED(describe, llrawproc_gpu_describe_fn, \"igpu_recon_describe\");\n"))), afterCallback},
        {"resolver raw lookup after a lone CR", fromFile(with(resolverLookup, resolverLookup + QStringLiteral("    // note\r    if(!proc) proc = GetProcAddress(dll, name);\n"))), QStringLiteral("the resolver does not go through the gated lookup")},
        {"name spliced over a lone CR", fromFile(with(lastCallback, lastCallback + QStringLiteral("        (void)GetProc\\\rAddress(g->dll, \"igpu_recon_describe\");\n"))), spliced},
        {"#if 0 after a lone CR", fromFile(with(gate, QStringLiteral("// note\r#if 0\n") + gate).replace(typedUndef, QStringLiteral("// note\r#endif\n") + typedUndef)), directive},
        // (adversary ca0bf74b:A2) a wrapper called through parentheses, or its address taken
        {"parenthesized wrapper in the resolver", with(resolverLookup, resolverLookup + QStringLiteral("    if(!proc) proc = (auditGetProcAddress)(dll, name);\n")).replace(resolverHead, wrapper + resolverHead), QStringLiteral("the resolver does not go through the gated lookup")},
        {"parenthesized wrapper", with(lastCallback, lastCallback + QStringLiteral("        (void)(auditGetProcAddress)(g->dll, \"igpu_recon_describe\");\n")).replace(resolverHead, wrapper + resolverHead), noDeadline},
        {"wrapper's address", with(lastCallback, lastCallback + QStringLiteral("        FARPROC (* late)(HMODULE, const char *) = auditGetProcAddress; (void)late(g->dll, \"igpu_recon_describe\");\n")).replace(resolverHead, wrapper + resolverHead), noDeadline},
        {"parenthesized helper wrapper", with(lastCallback, lastCallback + QStringLiteral("        (void)(my_llrawproc_gpu_export_lookup)(g->dll, \"igpu_recon_describe\", &lookup_refused);\n")), notACall},
        // (adversary 2c856d51:A1, A2) an array of lookup pointers, and a pointer set through a parenthesized assignment
        {"array of raw pointers", with(lastCallback, lastCallback + QStringLiteral("        (void)auditGetProcAddress[0](g->dll, \"igpu_recon_describe\");\n")).replace(resolverHead, rawArray + resolverHead), noDeadline},
        {"array of raw pointers in the resolver", with(resolverLookup, resolverLookup + QStringLiteral("    if(!proc) proc = auditGetProcAddress[0](dll, name);\n")).replace(resolverHead, rawArray + resolverHead), QStringLiteral("the resolver does not go through the gated lookup")},
        {"array of helper pointers", with(lastCallback, lastCallback + QStringLiteral("        (void)audit_llrawproc_gpu_export_lookup[0](g->dll, \"igpu_recon_describe\", &lookup_refused);\n"))
             .replace(resolverHead, QStringLiteral("static FARPROC (*audit_llrawproc_gpu_export_lookup[1])(HMODULE, const char *, int *) = { llrawproc_gpu_export_lookup };\n") + resolverHead), notACall},
        {"pointer set in parentheses", with(lastCallback, lastCallback + QStringLiteral("        prepare_audit_lookup();\n        (void)(1 ? auditGetProcAddress : 0)(g->dll, \"igpu_recon_describe\");\n")).replace(resolverHead, rawPointer + resolverHead), noDeadline},
        {"pointer set in parentheses, in the resolver", with(resolverLookup, resolverLookup + QStringLiteral("    prepare_audit_lookup();\n    if(!proc) proc = (1 ? auditGetProcAddress : 0)(dll, name);\n")).replace(resolverHead, rawPointer + resolverHead), QStringLiteral("the resolver does not go through the gated lookup")},
        // (adversary ca0bf74b:A4) a column-0 brace in a comment does not end the function: what follows it is read
        {"raw lookup past a brace in a comment", with(loaderEnd, QStringLiteral("/*\n}\n*/\n    (void)GetProcAddress(g->dll, \"igpu_recon_describe\");\n") + loaderEnd), noDeadline},
        {"resolver raw lookup past a brace in a comment", with(resolverLookup, resolverLookup + QStringLiteral("/*\n}\n*/\n    if(!proc) proc = GetProcAddress(dll, name);\n")), QStringLiteral("the resolver does not go through the gated lookup")},
        // the same spacing on a callback, which moves the first callback the lookups are compared with
        {"spaced callback", with(firstCallbackIf, QStringLiteral("        if(sequence.typed) (void)sequence.typed ();\n") + firstCallbackIf),
         QStringLiteral("a callback spelled with spacing")},
    };
    QStringList missed;
    for (const Row & row : rows)
    {
        ASSERT_TRUE(row.mutant != llrawproc);
        const QString got = loaderLookupOrderProblems(row.mutant).join(QStringLiteral("; "));
        if (!got.contains(row.problem))
            missed << QStringLiteral("\n  %1: %2").arg(QString::fromLatin1(row.name), got.isEmpty() ? QStringLiteral("ACCEPTED") : QStringLiteral("refused only for: ") + got);
    }
    // r3: correct edits the guard must accept. (sol r2 H3) diagnostic variables whose names end in a lookup's; (adversary
    // ca0bf74b:A3) the same with a letter outside ASCII; (ca0bf74b:A4) a column-0 brace in a comment.
    struct GoodRow { const char * name; QString source; };
    const std::vector<GoodRow> goodRows = {
        {"diagnostic variable ending in GetProcAddress",
         with(lastCallback, lastCallback + QStringLiteral("        DWORD errorFromGetProcAddress = GetLastError(); (void)errorFromGetProcAddress;\n"))},
        {"diagnostic variable ending in helper name",
         with(lookupDefine, lookupDefine + QStringLiteral("    int saved_llrawproc_gpu_export_lookup = 0; (void)saved_llrawproc_gpu_export_lookup;\n"))},
        {"resolver diagnostic variable ending in GetProcAddress",
         with(resolverLookup, resolverLookup + QStringLiteral("    DWORD errorFromGetProcAddress = GetLastError(); (void)errorFromGetProcAddress;\n"))},
        {"UTF-8 variable ending in helper name",
         fromFile(with(lastCallback, lastCallback + QStringLiteral("        int caf\u00e9llrawproc_gpu_export_lookup = 0; (void)caf\u00e9llrawproc_gpu_export_lookup;\n")))},
        {"UTF-8 variable ending in GetProcAddress",
         fromFile(with(lastCallback, lastCallback + QStringLiteral("        int caf\u00e9GetProcAddress = 0; (void)caf\u00e9GetProcAddress;\n")))},
        {"parenthesized declarator", with(lastCallback, lastCallback + QStringLiteral("        DWORD (errorFromGetProcAddress) = GetLastError(); (void)errorFromGetProcAddress;\n"))},   // (2c856d51:A4)
        {"brace in a loader comment", with(loaderEnd, QStringLiteral("/*\n}\n*/\n") + loaderEnd)},
        {"brace in a resolver comment", with(resolverLookup, resolverLookup + QStringLiteral("/*\n}\n*/\n"))},
    };
    for (const GoodRow & row : goodRows)
    {
        ASSERT_TRUE(row.source != llrawproc);
        const QString got = loaderLookupOrderProblems(row.source).join(QStringLiteral("; "));
        if (!got.isEmpty())
            missed << QStringLiteral("\n  %1: refused, and must pass: %2").arg(QString::fromLatin1(row.name), got);
    }
    ASSERT_EQ(std::string(), missed.join(QString()).toStdString());
}

// PLAYBACK-BACKEND-LOADER-GUARD-TOKENS-1 r3 (sol r2 H3, adversary ca0bf74b:A2, A3): what a longer name is, over every pairing of
// a prefix, a lookup's name, a declaration and a use. The oracle is the declaration: a name declared as arithmetic data passes in
// every use, and one that can stand for a function (or that the file does not declare) is refused in every use.
TEST(GpuFieldTelemetry, ALongerNameIsALookupUnlessTheFileDeclaresItAsData)
{
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QString lastCallback = QStringLiteral("                resolved.typed(IGPU_CUDA_ERROR_CHANNEL_PREUPLOAD);\n");
    const QString loaderEnd = QStringLiteral("    g->notch_configured = 0;\n\n    return 1;\n}\n");
    const int from = llrawproc.indexOf(QStringLiteral("static FARPROC llrawproc_gpu_export_lookup("));
    const int to = llrawproc.indexOf(loaderEnd);
    ASSERT_TRUE(from >= 0 && to > from);
    const QString part = llrawproc.mid(from, to + loaderEnd.size() - from);   // the lookup, the resolver and the loader
    ASSERT_EQ(1, (int)part.count(lastCallback));
    ASSERT_EQ(std::string(), loaderLookupOrderProblems(part).join(QStringLiteral("; ")).toStdString());

    struct Declaration { QString fileScope; QString local; };
    const std::vector<Declaration> data = {
        {QString(), QStringLiteral("DWORD %1 = GetLastError();")},
        {QString(), QStringLiteral("const char * %1 = NULL;")},
        {QString(), QStringLiteral("int count = 0, %1 = 0;")},
        {QString(), QStringLiteral("DWORD %1[2] = {0, 0};")},
        {QString(), QStringLiteral("DWORD (%1) = GetLastError();")},
        {QString(), QStringLiteral("static const unsigned long long * const %1 = 0;")},
        {QStringLiteral("static volatile LONG %1;\n"), QString()},
        {QStringLiteral("extern int %1;\n"), QString()},
    };
    const QStringList dataUses = {QStringLiteral("(void)%1;"), QStringLiteral("(void)(%1);"), QStringLiteral("if(%1) (void)0;"),
                                  QStringLiteral("if((%1)) (void)0;"), QStringLiteral("if(g && %1) (void)0;"),
                                  QStringLiteral("int copy = (int)%1; (void)copy;")};
    const std::vector<Declaration> callable = {
        {QStringLiteral("static FARPROC %1(HMODULE d, const char * n) { return 0; }\n"), QString()},
        {QStringLiteral("static FARPROC (WINAPI * %1)(HMODULE, LPCSTR);\n"), QString()},
        {QStringLiteral("#define %1 GetProcAddress\n"), QString()},
        {QStringLiteral("static get_proc_fn %1 = GetProcAddress;\n"), QString()},
        {QStringLiteral("static get_proc_fn %1;\nstatic void set_it(void) { %1 = &GetProcAddress; }\n"), QString()},
        {QStringLiteral("extern get_proc_fn %1;\n"), QString()},
        {QString(), QString()},   // declared in a header, if anywhere
        // (adversary 2c856d51:A1, A2) and every other way a name can come to hold a lookup
        {QStringLiteral("static FARPROC (WINAPI * %1[1])(HMODULE, LPCSTR) = { GetProcAddress };\n"), QString()},
        {QStringLiteral("static get_proc_fn %1[1];\n"), QString()},
        {QStringLiteral("static get_proc_fn %1;\nstatic void set_it(void) { (%1) = GetProcAddress; }\n"), QString()},
        {QStringLiteral("static get_proc_fn other, %1;\n"), QString()},
        {QStringLiteral("extern const volatile get_proc_fn * other, * const %1;\n"), QString()},
        {QStringLiteral("static get_proc_fn (%1);\n"), QString()},
        {QStringLiteral("static int (%1)(HMODULE d, LPCSTR n) { return 0; }\n"), QString()},
        {QStringLiteral("static int (* %1[2])(HMODULE, LPCSTR);\n"), QString()},
        {QStringLiteral("static unsigned long long %1;\nstatic void set_it(void) { (%1) = (unsigned long long)GetProcAddress; }\n"), QString()},
        {QString(), QStringLiteral("unsigned long long %1 = (unsigned long long)&(llrawproc_gpu_export_lookup);")},
    };
    const QStringList callableUses = {QStringLiteral("(void)%1(g->dll, \"x\");"), QStringLiteral("(void)(%1)(g->dll, \"x\");"),
                                      QStringLiteral("(void)(*%1) (g->dll, \"x\");"), QStringLiteral("get_proc_fn late = %1; (void)late;"),
                                      QStringLiteral("(void)(1 ? %1 : 0)(g->dll, \"x\");"), QStringLiteral("(void)%1[0](g->dll, \"x\");"),
                                      QStringLiteral("(void)((get_proc_fn)%1)(g->dll, \"x\");")};
    int checked = 0;
    int wrong = 0;
    QStringList shown;
    const auto check = [&](const Declaration & declaration, const QString & use, const QString & name, bool isData) {
        QString source = part;
        source.replace(lastCallback, lastCallback + QStringLiteral("        ") + QString(declaration.local).replace(QStringLiteral("%1"), name)
                                         + QLatin1Char(' ') + QString(use).replace(QStringLiteral("%1"), name) + QLatin1Char('\n'));
        source.prepend(QString(declaration.fileScope).replace(QStringLiteral("%1"), name));
        ++checked;
        const QString got = loaderLookupOrderProblems(source).join(QStringLiteral("; "));
        if (got.isEmpty() == isData) return;
        if (++wrong <= 12)
            shown << QStringLiteral("\n  %1 | %2 | %3: %4").arg(declaration.fileScope.trimmed() + declaration.local, use, name, got.isEmpty() ? QStringLiteral("ACCEPTED") : got);
    };
    for (const QString & prefix : {QStringLiteral("my_"), QStringLiteral("audit"), QStringLiteral("caf\u00e9"), QStringLiteral("x$"), QStringLiteral("\\u00e9")})
    {
        for (const QString & lookup : {QStringLiteral("GetProcAddress"), QStringLiteral("llrawproc_gpu_export_lookup")})
        {
            for (const Declaration & declaration : data)
                for (const QString & use : dataUses) check(declaration, use, prefix + lookup, true);
            for (const Declaration & declaration : callable)
                for (const QString & use : callableUses) check(declaration, use, prefix + lookup, false);
        }
    }
    ASSERT_EQ(5 * 2 * (8 * 6 + 17 * 7), checked);
    ASSERT_EQ(std::string(), shown.join(QString()).toStdString());
    ASSERT_EQ(0, wrong);
}

// PLAYBACK-BACKEND-LOADER-GUARD-TOKENS-1 r3 (adversary ca0bf74b:A1): the reader ends a line where GCC does, at LF, CRLF and a CR on
// its own, on every text of up to 6 characters over CR, LF and two others. The oracle reads one character at a time.
TEST(GpuFieldTelemetry, TheSourceReaderEndsLinesWhereTheCompilerDoes)
{
    const QString alphabet = QStringLiteral("\r\n/a");
    QString all;
    QString want;
    int texts = 0;
    for (int length = 0, count = 1; length <= 6; ++length, count *= alphabet.size())
    {
        for (int k = 0; k < count; ++k)
        {
            QChar previous;
            for (int i = 0, rest = k; i < length; ++i, rest /= alphabet.size())
            {
                const QChar c = alphabet[rest % alphabet.size()];
                all += c;
                if (c == QLatin1Char('\r')) want += QLatin1Char('\n');
                else if (c != QLatin1Char('\n') || previous != QLatin1Char('\r')) want += c;   // the LF of a CRLF ended with its CR
                previous = c;
            }
            all += QLatin1Char('|');
            want += QLatin1Char('|');
            ++texts;
        }
    }
    ASSERT_EQ(5461, texts);   // 4^0 + ... + 4^6
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile file(dir.filePath(QStringLiteral("line-ends.c")));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write(all.toUtf8());
    file.close();
    ASSERT_TRUE(readSourceFile(file.fileName()) == want);
}

// PLAYBACK-BACKEND-LOADER-GUARD-TOKENS-1 r2 (fable r1 B1): codeOnly, which every source-text guard here reads through, blanks
// what C's own comment and literal grammar says is a comment or a literal. The oracle states that grammar as one pattern; the two
// must agree on every text of up to 6 characters over the 7 that open, close, escape or end one.
// Post-splicing limit (ORACLE-C-TRANSLATION-PHASES-1): like codeOnly, this assumes C line splicing ran; loader/resolver refuse splices.
TEST(GpuFieldTelemetry, CodeOnlyMatchesTheCommentGrammarOnEveryShortText)
{
    const QRegularExpression token(
        QStringLiteral("/\\*.*?(?:\\*/|\\z)"                       // a block comment, to the first star-slash after its opener
                       "|//(?:\\\\\\n|[^\\n])*"                    // a line comment, on past a spliced newline
                       "|\"((?:\\\\.|\\\\\\z|[^\"\\\\\\n])*)\"?"   // a string, and a char literal, each with its escapes
                       "|'((?:\\\\.|\\\\\\z|[^'\\\\\\n])*)'?"),
        QRegularExpression::DotMatchesEverythingOption);
    ASSERT_TRUE(token.isValid());
    const auto oracle = [&token](const QString & text) {
        QString code = text;
        for (QRegularExpressionMatchIterator it = token.globalMatch(text); it.hasNext();)
        {
            const QRegularExpressionMatch m = it.next();
            const bool comment = m.captured().startsWith(QLatin1Char('/'));
            const int literal = m.capturedStart(1) >= 0 ? 1 : 2;   // a literal keeps its quotes, a comment its newlines
            const int from = static_cast<int>(comment ? m.capturedStart() : m.capturedStart(literal));
            const int to = static_cast<int>(comment ? m.capturedEnd() : m.capturedEnd(literal));
            for (int i = from; i < to; ++i)
                if (!comment || text[i] != QLatin1Char('\n')) code[i] = QLatin1Char(' ');
        }
        return code;
    };
    const QString alphabet = QStringLiteral("/*\"'\\\na");
    int texts = 0;
    int wrong = 0;
    QStringList shown;
    for (int length = 0, count = 1; length <= 6; ++length, count *= alphabet.size())
    {
        for (int k = 0; k < count; ++k)
        {
            QString text(length, QLatin1Char(' '));
            for (int i = 0, rest = k; i < length; ++i, rest /= alphabet.size()) text[i] = alphabet[rest % alphabet.size()];
            ++texts;
            const QString got = codeOnly(text);
            const QString want = oracle(text);
            if (got == want) continue;
            if (++wrong <= 8)
                shown << QStringLiteral("[%1] read as [%2], not [%3]").arg(text, got, want).replace(QLatin1String("\n"), QLatin1String("\\n"));
        }
    }
    ASSERT_EQ(137257, texts);   // 7^0 + ... + 7^6
    ASSERT_EQ(std::string(), shown.join(QStringLiteral("; ")).toStdString());
    ASSERT_EQ(0, wrong);
}

// r8 (adversary b6832e0f:A3): GpuFieldTelemetry::glIdentity, which GpuDeviceLossBreaker::onFault reads at capture on the
// faulting thread, takes no lock: its whole body is the acquire load of the snapshot noteGlIdentity publishes under the state
// mutex. Runtime proof: pipeline_tests PlaybackBackendApply.TheGlIdentityReadWaitsOnNoTelemetryLock. The mutant is r7's body.
TEST(GpuFieldTelemetry, TheGlIdentityReadTakesNoLock)
{
    const QString telemetry = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    const QString signature = QStringLiteral("GlIdentity glIdentity()");
    const QString lockFree = signature + QStringLiteral("\n{\n"
        "    // r8 (adversary b6832e0f:A3): no lock; empty until noteGlIdentity published it\n"
        "    const GlIdentity * const published = g_glIdentitySnapshot.load(std::memory_order_acquire);\n"
        "    return published ? *published : GlIdentity();\n}\n");
    ASSERT_EQ(lockFree.toStdString(), functionTextOrEmpty(telemetry, signature).toStdString());
    ASSERT_TRUE(functionTextOrEmpty(telemetry, QStringLiteral("void noteGlIdentity("))
                    .contains(QStringLiteral("        g_glIdentitySnapshot.store(new GlIdentity{")));
    QString locked = telemetry;
    locked.replace(lockFree, signature + QStringLiteral("\n{\n    State & s = state();\n    QMutexLocker locker(&s.mutex);\n"
                                                         "    GlIdentity id;\n    return id;\n}\n"));
    ASSERT_TRUE(locked != telemetry);
    ASSERT_TRUE(functionTextOrEmpty(locked, signature) != lockFree);
}

// r7 pass 1 (adversary b6832e0f:A8): the real getter of the sequence word takes no lock. The runtime test above calls it
// serially, so a lock_guard on the slot's mutex inside it would still pass there; this reads its body. The mutant is the
// adversary's: the lock_guard inserted before the return.
TEST(GpuFieldTelemetry, TheSequenceWordGetterTakesNoSlotLock)
{
    const QString slot = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_cuda_error_slot.h"));
    const QString signature = QStringLiteral("inline const volatile unsigned long long * sequence_word()");
    const QString ret = QStringLiteral("    return reinterpret_cast<const volatile unsigned long long *>(&slot().sequence);\n");
    // r7 pass 2 (adversary 5a9584a4:A4): the body is exactly its one return, so no statement (a lock_guard, or a helper that
    // takes the lock indirectly) can be added to it unseen.
    const auto locks = [&signature, &ret](const QString & source) {
        const QString body = functionTextOrEmpty(source, signature);
        return body != signature + QStringLiteral("\n{\n") + ret + QStringLiteral("}\n")
            || body.contains(QStringLiteral("lock")) || body.contains(QStringLiteral("mutex"));
    };
    ASSERT_FALSE(locks(slot));
    ASSERT_EQ(1, (int)slot.count(ret));
    QString mutant = slot;
    mutant.replace(ret, QStringLiteral("    std::lock_guard<std::mutex> lock(slot().mutex);\n") + ret);
    ASSERT_TRUE(locks(mutant));
    QString indirect = slot;   // the adversary's input: the lock taken through a helper
    indirect.replace(signature, QStringLiteral("inline void synchronizeSequence() { std::lock_guard<std::mutex> guard(slot().mutex); }\n") + signature);
    indirect.replace(ret, QStringLiteral("    synchronizeSequence();\n") + ret);
    ASSERT_TRUE(locks(indirect));
    // The DLL export forwards to it and nothing else.
    const QString recon = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_recon_cuda.cu"));
    ASSERT_EQ(std::string("const volatile unsigned long long* igpu_recon_cuda_error_sequence_word(void)\n{\n"
                          "    return igpu_cuda_error_slot::sequence_word();\n}\n"),
              functionTextOrEmpty(recon, QStringLiteral("const volatile unsigned long long* igpu_recon_cuda_error_sequence_word(void)")).toStdString());
}

// r6 B1/B2 wiring (sol r5 blockers): the AMaZE DLL exports the r5 drain and pending word over the
// same slot; GpuDebayer resolves both, enters each of the 4 AMaZE runs (one relaxed load, orphans
// drained) before its backend call and drains every code of a failed call; both GL resets drain
// what is left (the view release), and session end drains both DLLs after the worker join and before
// its final flush. Returns what is missing, so the test can check it against mutants.
// Runtime proof: pipeline_tests GpuFieldTelemetryCapture.* (r6 tests).
QString bodyFrom(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), at);
    return end < 0 ? QString() : source.mid(at, end + 3 - at);
}

QStringList r6WiringCensus(const QString & def, const QString & amaze, const QString & debayer,
                           const QString & llrawproc, const QString & telemetry)
{
    QStringList missing;
    const auto need = [&](bool ok, const char * what) { if (!ok) missing << QString::fromLatin1(what); };
    need(def.contains(QStringLiteral("    igpu_amaze_debayer_drain_cuda_errors\n")), "def drain");
    need(def.contains(QStringLiteral("    igpu_amaze_debayer_cuda_error_pending_word\n")), "def pending word");
    need(amaze.contains(QStringLiteral("    return igpu_cuda_error_slot::drain(channel, out, capacity, dropped);\n}")),
         "amaze drain over the slot");
    need(amaze.contains(QStringLiteral("    return igpu_cuda_error_slot::pending_word(channel);\n}")),
         "amaze pending word over the slot");
    need(debayer.contains(QStringLiteral("runtime->library.resolve(\"igpu_amaze_debayer_drain_cuda_errors\")")),
         "resolve drain");
    need(debayer.contains(QStringLiteral("runtime->library.resolve(\"igpu_amaze_debayer_cuda_error_pending_word\")")),
         "resolve pending word");
    // Each of the 7 runs is entered, under the telemetry gate, before its backend call (GPU-DEVICE-LOSS-SELF-HEAL-1
    // r6: through the one step that also reads the suppression flag again after the entry).
    const QString enter = QStringLiteral("if ( !enterAmazeRunUnlessCudaSuppressed(&");
    need(debayer.count(enter) == 7
             && debayer.count(QStringLiteral(", GpuFieldTelemetry::enabled()) )")) == 7
             && bodyFrom(debayer, QStringLiteral("bool enterAmazeRunUnlessCudaSuppressed("))
                    .contains(QStringLiteral("    if ( telemetry ) enterAmazeStageTelemetry(runtime);\n")),
         "7 AMaZE entries");
    const char * calls[] = {"const int rc = runtime.run(backend,", "const int rc = runtime.runPostWbGlTexture(backend,",
                            "live.runtime.runPostWbGlTextureFromR16GlTexture(",
                            "live.runtime.runPostWbGlTextureFromDeviceBayer16(",
                            "live.runtime.runPostWbToDeviceSlot(",
                            "live.runtime.copyDeviceSlotToGlTexture(",
                            "live.runtime.waitDeviceSlot("};
    for (const char * call : calls)
    {
        const int callAt = debayer.indexOf(QString::fromLatin1(call));
        const int enterAt = debayer.lastIndexOf(enter, callAt);
        need(callAt > 0 && enterAt > 0 && debayer.indexOf(QStringLiteral("const int rc"), enterAt) <= callAt
                 && debayer.indexOf(QStringLiteral("noteAmazeStageTelemetry("), enterAt) > callAt,
             "an entry right before each AMaZE run");
    }
    const QString enterBody = bodyFrom(debayer, QStringLiteral("void enterAmazeStageTelemetry("));
    need(enterBody.contains(QStringLiteral(
             "__atomic_load_n(runtime->cudaErrors.pending[IGPU_CUDA_ERROR_CHANNEL_RENDER], __ATOMIC_RELAXED) == 0 )\n"
             "        return;")), "entry: one relaxed load decides");
    const QString note = bodyFrom(debayer, QStringLiteral("void noteAmazeStageTelemetry("));
    need(note.contains(QStringLiteral("gpuAmazeCudaErrorsEmitFailure(runtime->cudaErrors, stage, rc, sink);")),
         "failure drains every code");
    need(!note.contains(QStringLiteral("seenCudaErrorCount")), "no last-note rule on the r6 path");
    const QString failure = bodyFrom(debayer, QStringLiteral("int gpuAmazeCudaErrorsEmitFailure("));
    need(failure.contains(QStringLiteral("drainAmazeCudaErrors(source, IGPU_CUDA_ERROR_CHANNEL_RENDER, notes, &dropped);")),
         "failure drain");
    need(failure.contains(QStringLiteral("i == 0 ? \"primary\" : \"secondary\"")), "primary then secondary");
    // The view release: both GL resets drain what is left.
    need(bodyFrom(debayer, QStringLiteral("void gpuAmazeDebayerResetR16TextureBackendResources(void)"))
             .contains(QStringLiteral("gpuAmazeCudaErrorsEmitOrphans(forTesting ? *forTesting : live.runtime.cudaErrors, 2, sink);")),
         "AMaZE GL reset drain");
    const QString reset = bodyFrom(llrawproc, QStringLiteral("int llrpGpuPlaybackReconResetGlTextureResources(void)\n{"));
    need(reset.contains(QStringLiteral("if(telemetry_sink) llrawproc_gpu_stage_telemetry_take_leftovers(g, leftovers);"))
             && reset.contains(QStringLiteral("if(telemetry_sink) llrawproc_gpu_stage_telemetry_emit_leftovers(telemetry_sink, leftovers);")),
         "recon GL reset drain");
    const QString leftovers = bodyFrom(llrawproc, QStringLiteral("static void llrawproc_gpu_stage_telemetry_take_leftovers("));
    need(leftovers.contains(QStringLiteral("for(channel = 0; channel < 2; ++channel)"))
             && leftovers.contains(QStringLiteral("llrawproc_gpu_stage_telemetry_drain(g, channel, &ev[channel].orphans);")),
         "leftovers drain both channels");
    // Session end: after the worker join, before the final flush.
    const QString end = bodyFrom(telemetry, QStringLiteral("void sessionEnd()\n{"));
    const int joinAt = end.indexOf(QStringLiteral("workerPool()->waitForDone("));
    const int drainAt = end.indexOf(QStringLiteral("    drainBackendCudaErrors("));
    const int flushAt = end.indexOf(QStringLiteral("flushImpl(\"session_end\""));
    need(joinAt > 0 && drainAt > joinAt && flushAt > drainAt, "session end drains before its final flush");
    const QString drain = bodyFrom(telemetry, QStringLiteral("void drainBackendCudaErrors(int waitMs)"));
    need(drain.contains(QStringLiteral("    llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(waitMs);\n"))
             && drain.contains(QStringLiteral("    gpuAmazeDebayerDrainCudaErrorsAtTeardown(waitMs);\n")),
         "session end drains both DLLs");
    need(telemetry.contains(QStringLiteral("    gpuAmazeDebayerSetStageTelemetrySink(&amazeStageSink);\n")),
         "install installs the AMaZE sink");
    return missing;
}

TEST(GpuFieldTelemetry, AmazeDrainsEveryCodeAndLeftoversAreDrainedAtTeardown)
{
    const QString def = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.def"));
    const QString amaze = readRepoFile(QStringLiteral("tools/gpu/backend/igpu_amaze_debayer_cuda.cu"));
    const QString debayer = readRepoFile(QStringLiteral("platform/qt/GpuDebayer.cpp"));
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QString telemetry = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    ASSERT_EQ(std::string(), r6WiringCensus(def, amaze, debayer, llrawproc, telemetry).join(QStringLiteral("; ")).toStdString());
    // The GPU views release through both resets (the terminal drain's first leg).
    for (const char * view : {"platform/qt/GpuDisplayWindow.cpp", "platform/qt/GpuDisplayViewport.cpp"})
    {
        const QString source = readRepoFile(QString::fromLatin1(view));
        ASSERT_TRUE(source.contains(QStringLiteral(
            "        gpuAmazeDebayerResetR16TextureBackendResources();\n"
            "        llrpGpuPlaybackReconResetGlTextureResources();\n")));
    }
    // Mutants: the 0f199cea shape of each piece is reported.
    const QString noSessionDrain = replacedOnce(telemetry,
        QStringLiteral("    llrpGpuPlaybackReconDrainCudaErrorsAtTeardown(waitMs);\n"), QStringLiteral(""));
    ASSERT_EQ(std::string("session end drains both DLLs"),
              r6WiringCensus(def, amaze, debayer, llrawproc, noSessionDrain).join(QStringLiteral("; ")).toStdString());
    const QString lastOnly = replacedOnce(debayer,
        QStringLiteral("gpuAmazeCudaErrorsEmitFailure(runtime->cudaErrors, stage, rc, sink);"),
        QStringLiteral("seenCudaErrorCount.exchange(0);"));
    ASSERT_EQ(std::string("failure drains every code; no last-note rule on the r6 path"),
              r6WiringCensus(def, amaze, lastOnly, llrawproc, telemetry).join(QStringLiteral("; ")).toStdString());
    const QString noEntry = replacedOnce(debayer,
        QStringLiteral("    if ( !enterAmazeRunUnlessCudaSuppressed(&live.runtime, GpuFieldTelemetry::enabled()) ) return fail(cudaSuppressedReason());\n"
                       "    const int rc =\n        live.runtime.runPostWbGlTextureFromR16GlTexture("),
        QStringLiteral("    const int rc =\n        live.runtime.runPostWbGlTextureFromR16GlTexture("));
    ASSERT_EQ(std::string("7 AMaZE entries; an entry right before each AMaZE run"),
              r6WiringCensus(def, amaze, noEntry, llrawproc, telemetry).join(QStringLiteral("; ")).toStdString());
    const QString noResetDrain = replacedOnce(llrawproc,
        QStringLiteral("    if(telemetry_sink) llrawproc_gpu_stage_telemetry_take_leftovers(g, leftovers);\n"), QStringLiteral(""));
    ASSERT_EQ(std::string("recon GL reset drain"),
              r6WiringCensus(def, amaze, debayer, noResetDrain, telemetry).join(QStringLiteral("; ")).toStdString());
    const QString noDefDrain = replacedOnce(def, QStringLiteral("    igpu_amaze_debayer_drain_cuda_errors\n"), QStringLiteral(""));
    ASSERT_EQ(std::string("def drain"),
              r6WiringCensus(noDefDrain, amaze, debayer, llrawproc, telemetry).join(QStringLiteral("; ")).toStdString());
}

// r3 H4 (both keys, exit join): the System-log read ends inside the session-end wait, quit is held
// for at most ~2 s, the worker stops before each step, and State outlives a worker session end
// gave up on. EvtNext waits are a value table, not a timing claim.
TEST(GpuFieldTelemetry, SystemLogDeadlineEndsInsideTheSessionEndWait)
{
    ASSERT_TRUE(core::kSystemLogDeadlineMs < core::kSessionEndWaitMs);
    ASSERT_TRUE(core::kSessionEndWaitMs <= 2000);
    struct Case { long long remaining; unsigned long wait; };
    const Case cases[] = {{-1, 0}, {0, 0}, {1, 1}, {999, 999}, {1000, 1000}, {1500, 1000}, {60000, 1000}};
    for (const Case & c : cases) ASSERT_EQ(c.wait, core::evtNextWaitMs(c.remaining));
}

QStringList exitJoinCensus(const QString & source)
{
    QStringList missing;
    const char * required[] = {
        // State and the write mutex are never destroyed.
        "State & state()\n{\n    static State * s = new State();\n    return *s;\n}",
        "    static QMutex * m = new QMutex();",
        // Session end sets the stop flag, waits once, and skips the final write if the wait expired.
        "    g_workerStop.store(true);",
        "    if (g_workerPoolCreated.load() && !workerPool()->waitForDone(static_cast<int>(core::kSessionEndWaitMs)))\n        return;",
        // EXIT-DEADLINE-1: the final write runs on the worker, waited for until the budget ends; the
        // model is read with a bounded wait and the flush itself never describes.
        "    runExitWriteWithin([budget]() {\n"
        "        const qint64 describeMs = std::min<qint64>(budget.remainingTime(), core::kTerminalDrainWaitMs);\n"
        "        const std::string cudaModel = reconDescribe(static_cast<int>(describeMs));",
        "        flushImpl(\"session_end\", true, false,\n"
        "                  std::min<qint64>(budget.remainingTime(), core::kSystemLogDeadlineMs), false);\n"
        "    }, budget.remainingTime());",
        "    startedWorkerPool()->start(std::move(write));\n"
        "    workerPool()->waitForDone(static_cast<int>(waitMs > 0 ? waitMs : 0));",
        // POST-SESSION-LATE-FAULT-1 (CoS on #435): on a1ab71cbccaeb1748cfc630461edf1db34c65aec the post
        // routine returned at waitForDone(0) while the session_end write ran, losing a fault noted after
        // its snapshot. The post write is queued behind a running write and re-checks before it writes,
        // and a worker flush reads the backend description with a bounded wait.
        "        flushImpl(\"post_session\", false, false, 0, false);\n    }, core::kSessionEndWaitMs);",
        "            if (state().unwritten.faults.empty()) return; // a write ahead of it took them",
        "describe ? reconDescribe(onWorker ? static_cast<int>(core::kTerminalDrainWaitMs) : -1) : std::string();",
        // The worker checks the flag before each step.
        "        if (!waitUnlessShuttingDown(delayMs)) return; // session_end writes it instead\n        if (workerStopped(true)) return;",
        "        flushImpl(\"after_fault\", true, true);",
        "[]() { flushImpl(\"recovery\", false, true); }",
        // The System-log read is bounded by its deadline and stops at session end.
        "        if (deadline.hasExpired())\n        {\n            r.status = \"timeout\";\n            break;\n        }\n"
        "        const DWORD waitMs = core::evtNextWaitMs(deadline.remainingTime());",
        "        if (workerStopped(onWorker))\n        {\n            r.status = \"interrupted\";",
    };
    for (const char * r : required)
        if (!source.contains(QString::fromLatin1(r))) missing << QString::fromLatin1(r).left(60);
    if (source.count(QStringLiteral("    if (workerStopped(onWorker)) return;")) != 3)
        missing << QStringLiteral("flushImpl stop checks != 3");
    if (source.contains(QStringLiteral("static State s;"))) missing << QStringLiteral("function-static State");
    if (source.contains(QStringLiteral("!workerPool()->waitForDone(0)) return;")))
        missing << QStringLiteral("post routine skips while an exit write runs");
    return missing;
}

TEST(GpuFieldTelemetry, SessionEndJoinsTheWorkerOrSkipsTheFinalWrite)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    ASSERT_EQ(std::string(), exitJoinCensus(source).join(QStringLiteral("; ")).toStdString());
    // Mutations: the r1 shape of each piece is reported.
    const QString ignoredWait = replacedOnce(source,
        QStringLiteral("    if (g_workerPoolCreated.load() && !workerPool()->waitForDone(static_cast<int>(core::kSessionEndWaitMs)))\n        return;"),
        QStringLiteral("    if (g_workerPoolCreated.load()) workerPool()->waitForDone(static_cast<int>(core::kSessionEndWaitMs));"));
    ASSERT_EQ(1, (int)exitJoinCensus(ignoredWait).size());
    const QString staticState = replacedOnce(source,
        QStringLiteral("    static State * s = new State();\n    return *s;"), QStringLiteral("    static State s;\n    return s;"));
    ASSERT_EQ(2, (int)exitJoinCensus(staticState).size());
    const QString noStepCheck = replacedOnce(source,
        QStringLiteral("    const std::string cudaModel =\n"
                       "        describe ? reconDescribe(onWorker ? static_cast<int>(core::kTerminalDrainWaitMs) : -1) : std::string();\n"
                       "    if (workerStopped(onWorker)) return;\n"),
        QStringLiteral("    const std::string cudaModel =\n"
                       "        describe ? reconDescribe(onWorker ? static_cast<int>(core::kTerminalDrainWaitMs) : -1) : std::string();\n"));
    ASSERT_EQ(1, (int)exitJoinCensus(noStepCheck).size());
}

// EXIT-DEADLINE-1 (fable DESCRIBE-CACHED-1, sol EXIT-JOIN-1): on e8b04c7f sessionEnd's flush called
// reconDescribe -> llrpGpuPlaybackReconGetBackendInfo, which locks the backend mutex unconditionally,
// on the GUI thread, after the terminal drain may have timed out on that same mutex: aboutToQuit had no
// bound. The runtime pin is tests/pipeline GpuFieldTelemetryCapture.
// SessionEndReturnsInsideItsBudgetWhileABackendCallHoldsTheLock; this census reports each way back.
TEST(GpuFieldTelemetry, SessionEndNeverWaitsUnboundedOnTheBackendLockOrTheWrite)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/GpuFieldTelemetry.cpp"));
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    ASSERT_EQ(std::string(), exitJoinCensus(source).join(QStringLiteral("; ")).toStdString());
    const QString within = bodyFrom(llrawproc,
        QStringLiteral("int llrpGpuPlaybackReconGetBackendInfoWithin(llrpGpuPlaybackReconBackendInfo_t * info, int wait_ms)\n{"));
    ASSERT_TRUE(within.contains(QStringLiteral("    while(pthread_mutex_trylock(&g_llrawproc_gpu_recon_backend_mutex) != 0)\n")));
    // PLAYBACK-BACKEND-SETTING-UI-1 r16 (adversary pass 28 A6): the deadline, or a latched wedge, ends the wait
    ASSERT_TRUE(within.contains(QStringLiteral("        if(GetTickCount64() >= deadline || llrpGpuPlaybackReconWedged()) return 0;")));
    ASSERT_FALSE(within.contains(QStringLiteral("pthread_mutex_lock(")));
    // Mutations: each e8b04c7f shape is reported.
    const QString unboundedDescribe = replacedOnce(source,
        QStringLiteral("reconDescribe(static_cast<int>(describeMs))"), QStringLiteral("reconDescribe()"));
    ASSERT_EQ(1, (int)exitJoinCensus(unboundedDescribe).size());
    const QString describingFlush = replacedOnce(source,
        QStringLiteral("core::kSystemLogDeadlineMs), false);\n    }, budget.remainingTime());"),
        QStringLiteral("core::kSystemLogDeadlineMs));\n    }, budget.remainingTime());"));
    ASSERT_EQ(1, (int)exitJoinCensus(describingFlush).size());
    const QString unboundedWait = replacedOnce(source,
        QStringLiteral("    workerPool()->waitForDone(static_cast<int>(waitMs > 0 ? waitMs : 0));"),
        QStringLiteral("    workerPool()->waitForDone();"));
    ASSERT_EQ(1, (int)exitJoinCensus(unboundedWait).size());
    const QString guiThreadPostWrite = replacedOnce(source,
        QStringLiteral("    runExitWriteWithin([]() {\n"
                       "        {\n"
                       "            QMutexLocker locker(&state().mutex);\n"
                       "            if (state().unwritten.faults.empty()) return; // a write ahead of it took them\n"
                       "        }\n"
                       "        flushImpl(\"post_session\", false, false, 0, false);\n"
                       "    }, core::kSessionEndWaitMs);"),
        QStringLiteral("    flushImpl(\"post_session\", false, false, 0, false);"));
    // Both post rows go: the queued write on the worker and its re-check.
    ASSERT_EQ(2, (int)exitJoinCensus(guiThreadPostWrite).size());
    // POST-SESSION-LATE-FAULT-1 mutations: the a1ab71cbccaeb1748cfc630461edf1db34c65aec skip, an
    // unbounded worker describe, and a queued post write without its re-check are each reported.
    const QString skipWhileBusy = replacedOnce(source, QStringLiteral("void postSessionFlush()\n{\n"),
        QStringLiteral("void postSessionFlush()\n{\n"
                       "    if (g_workerPoolCreated.load() && !workerPool()->waitForDone(0)) return;\n"));
    ASSERT_EQ(1, (int)exitJoinCensus(skipWhileBusy).size());
    const QString unboundedWorkerDescribe = replacedOnce(source,
        QStringLiteral("reconDescribe(onWorker ? static_cast<int>(core::kTerminalDrainWaitMs) : -1)"),
        QStringLiteral("reconDescribe()"));
    ASSERT_EQ(1, (int)exitJoinCensus(unboundedWorkerDescribe).size());
    const QString noRecheck = replacedOnce(source,
        QStringLiteral("        {\n"
                       "            QMutexLocker locker(&state().mutex);\n"
                       "            if (state().unwritten.faults.empty()) return; // a write ahead of it took them\n"
                       "        }\n"),
        QStringLiteral(""));
    ASSERT_EQ(1, (int)exitJoinCensus(noRecheck).size());
}
