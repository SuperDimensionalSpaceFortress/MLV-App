// PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: the Keyframed Look Assist sampler in a child process. The child here is this test
// executable (never MLVApp): main() hands every start with DynamicLookAssistProcess::option() to lookAssistSamplerTestChild().

#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "curve_engine_faults.h"
#include "look_assist_sampler_test_child.h"

#include "../../platform/qt/DynamicLookAssistDelivery.h"
#include "../../platform/qt/DynamicLookAssistProcess.h"
#include "../../platform/qt/DynamicLookAssistRequest.h"
#include "../../platform/qt/DynamicLookAssistSampler.h"
#include "../../platform/qt/DynamicLookAssistSource.h"
#include "../../src/batch/RawLevelsValidator.h"
#include "../../src/batch/ReceiptLoader.h"
#include "../../src/dng/dng.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <QtCore/private/qabstractfileengine_p.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

using namespace lookassist;

namespace {

using Request = DynamicLookAssistRequest;
using Delivery = DynamicLookAssistDelivery;
using Frames = DynamicLookAssistFrames;
using Sampler = DynamicLookAssistSampler;

// The receipt fields these tests set, in place of MainWindow's full writer.
QByteArray sampleXml(ReceiptSettings receipt)
{
    return QByteArray("<receipt version=\"4\"><temperature>") + QByteArray::number(receipt.temperature())
        + "</temperature><tint>" + QByteArray::number(receipt.tint())
        + "</tint><chromaSmooth>" + QByteArray::number(receipt.chromaSmooth()) + "</chromaSmooth><dualIso>"
        + QByteArray::number(receipt.dualIso()) + "</dualIso><gradationCurve>" + receipt.gradationCurve().toLatin1()
        + "</gradationCurve><rawFixesEnabled>" + QByteArray::number(int(receipt.rawFixesEnabled()))
        + "</rawFixesEnabled><focusPixels>" + QByteArray::number(receipt.focusPixels())
        + "</focusPixels><badPixels>" + QByteArray::number(receipt.badPixels()) + "</badPixels><rawBlack>"
        + QByteArray::number(receipt.rawBlack()) + "</rawBlack><rawWhite>" + QByteArray::number(receipt.rawWhite())
        + "</rawWhite><rawLevelsSource>" + QByteArray::number(receipt.rawLevelsSource()) + "</rawLevelsSource></receipt>";
}

QString tinyClip() { return QDir::cleanPath(repo_file_path(QStringLiteral("tests/fixtures/clips/tiny_dual_iso.mlv"))); }
QString largeClip() { return QDir::cleanPath(repo_file_path(QStringLiteral("tests/fixtures/clips/large_dual_iso.mlv"))); }
// A clip name of ours, with the fixtures' extension.
QString clipName(const QString &base) { return base + QLatin1Char('.') + QFileInfo(tinyClip()).suffix(); }

Request sampleRequest()
{
    Request request;
    request.nonce = QByteArray(32, 'a');
    request.generation = 882;
    auto &job = request.job;
    job.clipPath = clipName(QStringLiteral("local"));
    job.receipt.setTemperature(6330);
    job.receipt.setTint(-12);
    job.receipt.setChromaSmooth(1);
    job.cutIn0 = 11;
    job.cutOut0 = 141;
    job.workerCount = 3;
    job.downscaleFactor = 10;
    job.anchorKeyframe = {99, 380, 7200, 10};
    job.wbBounds = {4800, 9900, -35, 10};
    job.config = {0.75, 31, 9, 7.25, 3, 0.22, 190, 110.25, 21};
    return request;
}

LookAssistKeyframeCurve sampleCurve()
{
    LookAssistKeyframeCurve curve;
    curve.keyframes = {{11, 320, 6140, -10}, {99, 380, 7200, 10}, {141, 355, 6920, 6}};
    return curve;
}

} // namespace

// ---- The request

TEST(LookAssistSamplerProcess, RequestCarriesTheWholeJobAndNoPlayerState)
{
    auto request = sampleRequest();
    const QByteArray parts(64, 'b');
    request.job.receiptIdentity = &request;
    request.job.generation = 17;
    const auto bytes = request.encode(parts, sampleXml);
    ASSERT_FALSE(bytes.isEmpty());
    Request result;
    ASSERT_TRUE(Request::decode(bytes, request.job.clipPath, parts, sampleXml, result));
    ASSERT_TRUE(result.job.receiptIdentity == nullptr && result.job.generation == 0);
    ASSERT_TRUE(result.job.anchorKeyframe == request.job.anchorKeyframe);
    ASSERT_TRUE(result.job.config.emaAlpha == 0.22 && result.job.wbBounds.minTint == -35);
    ASSERT_EQ(3, result.job.workerCount);
    ASSERT_EQ(10, result.job.downscaleFactor);
    ASSERT_EQ(6330, result.job.receipt.temperature());
    ASSERT_EQ(-12, result.job.receipt.tint());
    ASSERT_EQ(1, result.job.receipt.chromaSmooth());
    ASSERT_TRUE(result.encode(parts, sampleXml) == bytes);
}

// LOOK-ASSIST-APPLY-79S-ON-MASTER-1 R3. The export's solver takes 3 or 4 for a picture whose RAW thumbnail is a flat floor.
// A refused job is sampled inside the player, where it takes the decoder's time from the picture on screen.
TEST(LookAssistSamplerProcess, RequestTakesEveryDownscaleOfTheSolverAndNoOther)
{
    const QByteArray parts(64, 'b');
    auto packet = [&](int downscale) {
        auto request = sampleRequest();
        request.job.downscaleFactor = downscale;
        return request.encode(parts, sampleXml);
    };
    for (int downscale : {3, 4, 6, 8, 10, 12})
    {
        const auto bytes = packet(downscale);
        ASSERT_FALSE(bytes.isEmpty());
        Request result;
        ASSERT_TRUE(Request::decode(bytes, sampleRequest().job.clipPath, parts, sampleXml, result));
        ASSERT_EQ(downscale, result.job.downscaleFactor);
    }
    for (int downscale : {-3, 0, 1, 2, 5, 7, 9, 11, 13, 24}) ASSERT_TRUE(packet(downscale).isEmpty());
}

// R2: whether a private clip starts as the solver's does is part of the job, so a child gets it too.
TEST(LookAssistSamplerProcess, RequestCarriesTheStartOfTheSolver)
{
    const QByteArray parts(64, 'b');
    for (bool solverStart : {false, true})
    {
        auto request = sampleRequest();
        request.job.solverStart = solverStart;
        if (solverStart)
        {
            request.job.solverRaw = {3, 2047, 16500, 2048, 16501, 16502, 2047.5f, {2, {{20, 20}, {5795, 3869}, {3, 7}}}, {}};
            // Tens of thousands of focus pixels, on a grid as the decoder makes it.
            auto &focus = request.job.solverRaw.focusPixels;
            focus.status = 2;
            for (int y = 0; y < 1200; y += 6)
                for (int x = y % 12; x < 1808; x += 8) focus.pixels.push_back({x, y});
        }
        const auto bytes = request.encode(parts, sampleXml);
        Request result;
        ASSERT_TRUE(Request::decode(bytes, request.job.clipPath, parts, sampleXml, result));
        ASSERT_EQ(solverStart, result.job.solverStart);
        ASSERT_TRUE(result.job.solverRaw == request.job.solverRaw);
    }
    auto stray = sampleRequest();
    stray.job.solverRaw.white = 1;   // of a solver's clip, in a job that starts as the player's
    ASSERT_TRUE(stray.encode(parts, sampleXml).isEmpty());
    // A map without any order does not fit. The job is then sampled in the player, with that same map.
    auto large = sampleRequest();
    large.job.solverStart = true;
    large.job.solverRaw.badPixels.status = 2;
    quint32 next = 1;
    for (int i = 0; i < 60000; ++i)
    {
        next = next * 1664525u + 1013904223u;
        large.job.solverRaw.badPixels.pixels.push_back({int(next >> 20), int((next >> 8) & 4095)});
    }
    ASSERT_TRUE(large.encode(parts, sampleXml).isEmpty());
    large.job.solverRaw.badPixels.pixels.resize(100);
    ASSERT_FALSE(large.encode(parts, sampleXml).isEmpty());
    // The digest of the sampling inputs tells two such states apart.
    ReceiptApplier::RawState one = large.job.solverRaw, two = one;
    ASSERT_TRUE(Sampler::rawStateId(one) == Sampler::rawStateId(two));
    two.white = 16383;
    ASSERT_FALSE(Sampler::rawStateId(one) == Sampler::rawStateId(two));
    two = one;
    ++two.badPixels.pixels.back().first;
    ASSERT_FALSE(Sampler::rawStateId(one) == Sampler::rawStateId(two));
    // That solver matches the exposures by itself: a job with the match on screen as well is a mistake.
    auto both = sampleRequest();
    both.job.calibration = {-1, -1, -3.0, 7, 0, 0, 0};
    ASSERT_FALSE(both.encode(parts, sampleXml).isEmpty());
    both.job.solverStart = true;
    ASSERT_TRUE(both.encode(parts, sampleXml).isEmpty());
}

// Blocker 4 of the review of 93be90c7: one row for each refusal that the start of the solver brought. The player makes no such job, and
// a child takes no such packet, also when its checksum is right.
TEST(LookAssistSamplerProcess, RequestRefusesEveryBadStartOfTheSolver)
{
    const QByteArray parts(64, 'b');
    auto good = sampleRequest();
    good.job.solverStart = true;
    const QByteArray packet = good.encode(parts, sampleXml);
    ASSERT_FALSE(packet.isEmpty());

    // The start is the one byte in which this job and an ordinary one differ. What follows it: six numbers, the black level of the
    // processing, and the status and the length of each map.
    const QByteArray ordinary = sampleRequest().encode(parts, sampleXml);
    ASSERT_EQ(ordinary.size(), packet.size());
    constexpr int digest = 32;
    int start = digest;
    while (start < packet.size() && packet.at(start) == ordinary.at(start)) ++start;
    ASSERT_TRUE(start < packet.size() && packet.mid(start + 1) == ordinary.mid(start + 1));
    const int chroma = start + 1, black = start + 25, badStatus = start + 33, badBytes = start + 37, focusStatus = start + 41,
              focusBytes = start + 45, maps = start + 49;
    const auto number = [](auto value) {
        QByteArray bytes;
        QDataStream stream(&bytes, QIODevice::WriteOnly);
        stream.setVersion(QDataStream::Qt_5_12);
        stream << value;
        return bytes;
    };
    const auto taken = [&](std::initializer_list<std::pair<int, QByteArray>> changes, const QByteArray &map, Request &result) {
        QByteArray body = packet.mid(digest);
        for (const auto &change : changes) body.replace(change.first - digest, change.second.size(), change.second);
        body.insert(maps - digest, map);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(QCryptographicHash::hash(good.job.clipPath.toUtf8(), QCryptographicHash::Sha256));
        hash.addData(parts);
        hash.addData(body);
        return Request::decode(hash.result() + body, good.job.clipPath, parts, sampleXml, result);
    };
    const auto refused = [&](std::initializer_list<std::pair<int, QByteArray>> changes, const QByteArray &map = QByteArray()) {
        Request result;
        return !taken(changes, map, result);
    };

    // The places are right: a good value at each of them is taken and read back.
    Request read;
    const QByteArray map = qCompress(QByteArray("\3\0\0\0\7\0\0\0", 8));
    ASSERT_TRUE(taken({{chroma, number(qint32(3))}, {black, number(5.5)}, {badStatus, number(qint32(3))}, {focusStatus, number(qint32(2))},
                       {focusBytes, number(quint32(map.size()))}}, map, read));
    ASSERT_TRUE(read.job.solverStart);
    ASSERT_TRUE(read.job.solverRaw == (ReceiptApplier::RawState{3, 0, 0, 0, 0, 0, 5.5f, {3, {}}, {2, {{3, 7}}}}));

    ASSERT_TRUE(refused({{start, QByteArray(1, 2)}}));                                                  // solverStart=2
    ASSERT_TRUE(refused({{chroma, number(qint32(4))}}));                                                // chromaSmooth=4
    ASSERT_TRUE(refused({{chroma, number(qint32(-1))}}));
    ASSERT_TRUE(refused({{badStatus, number(qint32(-1))}}));                                            // badPixels.status=-1
    ASSERT_TRUE(refused({{badStatus, number(qint32(4))}}));
    ASSERT_TRUE(refused({{focusStatus, number(qint32(4))}}));                                           // focusPixels.status=4
    ASSERT_TRUE(refused({{focusStatus, number(qint32(-1))}}));
    ASSERT_TRUE(refused({{black, number(double(std::numeric_limits<float>::quiet_NaN()))}}));           // processingBlack=NaN
    ASSERT_TRUE(refused({{black, number(double(std::numeric_limits<float>::infinity()))}}));
    ASSERT_TRUE(refused({{start, QByteArray(1, 0)}, {chroma, number(qint32(1))}}));                     // a state in an ordinary job
    // Lengths of the maps that do not fit the packet.
    for (const quint32 length : {1u, 40u, 0x7fffffffu, 0xffffffffu})
        for (const int at : {badBytes, focusBytes}) ASSERT_TRUE(refused({{at, number(length)}}));

    const std::vector<std::function<void(ReceiptApplier::RawState &)>> breaks = {
        [](ReceiptApplier::RawState &raw) { raw.chromaSmooth = 4; },
        [](ReceiptApplier::RawState &raw) { raw.chromaSmooth = -1; },
        [](ReceiptApplier::RawState &raw) { raw.badPixels.status = -1; },
        [](ReceiptApplier::RawState &raw) { raw.badPixels.status = 4; },
        [](ReceiptApplier::RawState &raw) { raw.focusPixels.status = -1; },
        [](ReceiptApplier::RawState &raw) { raw.focusPixels.status = 4; },
        [](ReceiptApplier::RawState &raw) { raw.processingBlack = std::numeric_limits<float>::quiet_NaN(); },
        // One pixel over the limit. All at one place, so that the packet would be small enough.
        [](ReceiptApplier::RawState &raw) { raw.badPixels.pixels.resize(size_t(Request::maxMapPixels) + 1); },
        [](ReceiptApplier::RawState &raw) { raw.focusPixels.pixels.resize(size_t(Request::maxMapPixels) + 1); },
    };
    for (const auto &damage : breaks)
    {
        auto bad = good;
        damage(bad.job.solverRaw);
        ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
    }
}

// The same for the pixels of a map, which come compressed with their length in front.
TEST(LookAssistSamplerProcess, RequestRefusesEveryBadPixelMap)
{
    const auto taken = [](const QByteArray &bytes) {
        ReceiptApplier::PixelMap map;
        return Request::unpack(bytes, map);
    };
    const QByteArray one(Request::pixelBytes, 1);
    ASSERT_TRUE(taken(QByteArray()));   // no pixels
    ASSERT_TRUE(taken(qCompress(one)));
    ASSERT_TRUE(taken(qCompress(QByteArray(Request::maxMapPixels * Request::pixelBytes, 0))));
    ASSERT_FALSE(taken(QByteArray(3, 0)));                                                               // no whole length
    ASSERT_FALSE(taken(QByteArray(4, 0) + qCompress(one).mid(4)));                                       // a length of nothing
    ASSERT_FALSE(taken(qCompress(QByteArray(Request::pixelBytes + 4, 1))));                              // half a pixel
    ASSERT_FALSE(taken(qCompress(QByteArray((Request::maxMapPixels + 1) * Request::pixelBytes, 0))));    // one too many
    ASSERT_FALSE(taken(QByteArray("\0\0\0\20", 4) + qCompress(one).mid(4)));                             // fewer than it says
    ASSERT_FALSE(taken(qCompress(one).chopped(6)));                                                      // cut off
}

TEST(LookAssistSamplerProcess, RequestRejectsStaleOrCorruptData)
{
    auto request = sampleRequest();
    const QByteArray parts(64, 'b');
    const auto bytes = request.encode(parts, sampleXml);
    ASSERT_FALSE(bytes.isEmpty());
    Request result;
    result.generation = 123;
    result.job.receipt.setTemperature(7110);
    const QString path = request.job.clipPath;
    ASSERT_FALSE(Request::decode(bytes, path + QLatin1Char('2'), parts, sampleXml, result));
    ASSERT_FALSE(Request::decode(bytes, path, QByteArray(64, 'c'), sampleXml, result));
    ASSERT_FALSE(Request::decode(bytes + "x", path, parts, sampleXml, result));
    ASSERT_FALSE(Request::decode(bytes.chopped(1), path, parts, sampleXml, result));
    for (int i = 0; i < bytes.size(); ++i)
    {
        QByteArray damaged = bytes;
        damaged[i] = char(damaged.at(i) ^ 1);
        ASSERT_FALSE(Request::decode(damaged, path, parts, sampleXml, result));
    }
    ASSERT_TRUE(result.generation == 123);
    ASSERT_EQ(7110, result.job.receipt.temperature());
    request.generation++;
    ASSERT_FALSE(request.encode(parts, sampleXml) == bytes);
}

TEST(LookAssistSamplerProcess, RequestBoundsAndReceiptRoundTrip)
{
    const auto request = sampleRequest();
    const QByteArray parts(64, 'b');
    const auto bytes = request.encode(parts, sampleXml);
    ASSERT_FALSE(bytes.isEmpty());
    const auto oversized = [](ReceiptSettings) { return QByteArray(Request::maxBytes, 'x'); };
    ASSERT_TRUE(request.encode(parts, oversized).isEmpty());
    ASSERT_TRUE(request.encode(parts, nullptr).isEmpty());
    ASSERT_TRUE(request.encode(parts.chopped(1), sampleXml).isEmpty());

    // A reader that loses a grade field refuses the job instead of sampling another grade.
    const auto withoutTint = [](ReceiptSettings r) { r.setTint(0); return sampleXml(r); };
    Request output;
    output.job.receipt.setTint(8);
    ASSERT_FALSE(Request::decode(bytes, request.job.clipPath, parts, withoutTint, output));
    ASSERT_FALSE(Request::decode(QByteArray(Request::maxBytes + 1, 'x'), request.job.clipPath, parts, sampleXml, output));
    ASSERT_EQ(8, output.job.receipt.tint());

    const std::vector<std::function<void(Request &)>> breaks = {
        [](Request &r) { r.nonce[0] = 'z'; },
        [](Request &r) { r.generation = 0; },
        [](Request &r) { r.job.workerCount = 5; },
        [](Request &r) { r.job.anchorKeyframe.frameIndex = r.job.cutOut0 + 1; },
        [](Request &r) { r.job.wbBounds.minTint = r.job.wbBounds.maxTint + 1; },
        [](Request &r) { r.job.config.emaAlpha = std::numeric_limits<double>::quiet_NaN(); },
    };
    for (const auto &damage : breaks)
    {
        auto bad = request;
        damage(bad);
        ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
    }
}

TEST(LookAssistSamplerProcess, ReceiptFromBytesMatchesTheSavedFileAndRefusesBrokenXml)
{
    const QByteArray xml(
        "<receipt version=\"4\">\r\n"
        "<temperature>6330</temperature><tint>-12</tint><exposure>380</exposure>"
        "<rawBlack>20470</rawBlack><rawWhite>5530</rawWhite><rawLevelsSource>1</rawLevelsSource>"
        "<lookAssistEnabled>1</lookAssistEnabled><lookAssistDynamic>1</lookAssistDynamic>"
        "<lookAssistFlavor>cinematic</lookAssistFlavor>"
        "<lookAssistKeyframes>0:380:7200:10;30:370:6900:8</lookAssistKeyframes>"
        "</receipt>");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile file(dir.filePath(QStringLiteral("grade.marxml")));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(xml.size(), file.write(xml));
    file.close();
    ReceiptSettings saved, snapshot;
    QString error;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(file.fileName(), &saved, &error));
    ASSERT_TRUE(ReceiptLoader::loadFromBytes(xml, &snapshot, &error));
    for (auto *receipt : {&saved, &snapshot})
    {
        ASSERT_EQ(6330, receipt->temperature());
        ASSERT_EQ(-12, receipt->tint());
        ASSERT_EQ(380, receipt->exposure());
        ASSERT_EQ(20470, receipt->rawBlack());
        ASSERT_EQ(5530, receipt->rawWhite());
        ASSERT_EQ(1, receipt->rawLevelsSource());
        ASSERT_TRUE(receipt->lookAssistEnabled() && receipt->lookAssistDynamic());
        ASSERT_TRUE(receipt->lookAssistFlavor() == QStringLiteral("cinematic"));
        ASSERT_TRUE(receipt->lookAssistKeyframes() == QStringLiteral("0:380:7200:10;30:370:6900:8"));
    }
    for (const QByteArray &bad : {QByteArray(), QByteArray("<empty/>"),
                                  QByteArray("<receipt><temperature>7800</temperature>"),
                                  QByteArray("<receipt><tint>22</tint></receipt><broken")})
    {
        ASSERT_FALSE(ReceiptLoader::loadFromBytes(bad, &snapshot, &error));
        ASSERT_FALSE(error.isEmpty());
        ASSERT_EQ(6330, snapshot.temperature());
        ASSERT_EQ(-12, snapshot.tint());
    }
    // No receipt to fill is a failed load, for both entry points.
    error.clear();
    ASSERT_FALSE(ReceiptLoader::loadFromBytes(xml, nullptr, &error));
    ASSERT_FALSE(error.isEmpty());
    ASSERT_FALSE(ReceiptLoader::loadFromFile(file.fileName(), nullptr, nullptr));
}

// ---- The reply

TEST(LookAssistSamplerProcess, ReplyIsBoundToTheRequestAndUsedOnce)
{
    auto request = sampleRequest();
    const QByteArray parts(64, 'b');
    const auto packet = request.encode(parts, sampleXml);
    const auto curve = sampleCurve();
    const QByteArray index(64, 'c');
    const auto reply = Delivery::reply(packet, 47, 3, 2, 2, true, index, curve);
    ASSERT_FALSE(reply.isEmpty());
    ASSERT_TRUE(Delivery::clipIndexOf(reply) == index && Delivery::clipIndexOf("abc").isEmpty());
    LookAssistKeyframeCurve output;
    Delivery::Measurement measurement;
    Delivery delivery(packet, 47, index);
    ASSERT_TRUE(delivery.take(reply, request, parts, sampleXml, output, measurement));
    ASSERT_TRUE(output.keyframes == curve.keyframes);
    ASSERT_EQ(2, measurement.workersStarted);
    ASSERT_EQ(2, measurement.workersSampled);
    ASSERT_TRUE(measurement.allSamplesMeasured);
    ASSERT_FALSE(delivery.take(reply, request, parts, sampleXml, output, measurement));
    ASSERT_EQ(0, measurement.workersStarted);
    ASSERT_EQ(0, measurement.workersSampled);
    ASSERT_FALSE(measurement.allSamplesMeasured);

    output.keyframes.clear();
    const auto rejects = [&](const QByteArray &bytes) {
        Delivery fresh(packet, 47, index);
        Delivery::Measurement m;
        return !fresh.take(bytes, request, parts, sampleXml, output, m)
            && output.isEmpty()
            && m.workersStarted == 0
            && m.workersSampled == 0
            && !m.allSamplesMeasured;
    };
    ASSERT_TRUE(rejects(Delivery::reply(packet, 48, 3, 2, 2, true, index, curve)));   // another process
    ASSERT_TRUE(rejects(Delivery::reply(packet, 47, 2, 2, 2, true, index, curve)));   // fewer private clips than asked
    ASSERT_TRUE(rejects(Delivery::reply(packet, 47, 3, 2, 2, true, QByteArray(64, 'd'), curve)));   // sampled by another index
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 2, 2, true, QByteArray(), curve).isEmpty());         // its private clips differed
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 0, 0, true, index, curve).isEmpty());                // zero workers started
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 4, 2, true, index, curve).isEmpty());                // more started than clips
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 2, 0, true, index, curve).isEmpty());                // zero workers sampled
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 2, 3, true, index, curve).isEmpty());                // more sampled than started
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 2, 2, false, index, curve).isEmpty());               // incomplete measurement
    // A3 of the review of dcf2bd72: in a complete run of this cut every worker that started metered a frame. No more, no fewer.
    for (int started = 1; started <= 3; ++started)
        for (int sampled = 1; sampled <= started; ++sampled)
        {
            const auto counted = Delivery::reply(packet, 47, 3, started, sampled, true, index, curve);
            ASSERT_FALSE(counted.isEmpty());
            if (sampled < started)
            {
                ASSERT_TRUE(rejects(counted));
                continue;
            }
            Delivery whole(packet, 47, index);
            ASSERT_TRUE(whole.take(counted, request, parts, sampleXml, output, measurement));
            ASSERT_EQ(started, measurement.workersSampled);
            output.keyframes.clear();
        }
    // Legacy curve1| format must fail closed under curve2|.
    ASSERT_TRUE(rejects(QByteArray(64, '0') + "|curve1|47|3|" + index + '|' + QByteArray(64, '1') + '|' + curve.serialize().toLatin1()));
    Delivery noOpenIndex(packet, 47, QByteArray());
    ASSERT_FALSE(noOpenIndex.take(reply, request, parts, sampleXml, output, measurement));
    ASSERT_TRUE(rejects(reply + reply));
    ASSERT_TRUE(rejects(reply.chopped(1)));
    for (int i = 0; i < reply.size(); ++i)
    {
        auto bad = reply;
        bad[i] = char(bad.at(i) ^ 1);
        ASSERT_TRUE(rejects(bad));
    }
    auto changed = curve;
    changed.keyframes.back().frameIndex++;                          // outside the cut
    ASSERT_TRUE(rejects(Delivery::reply(packet, 47, 3, 2, 2, true, index, changed)));
    changed = curve;
    changed.keyframes.front().tint = 101;                           // would not survive serialize()
    ASSERT_TRUE(Delivery::reply(packet, 47, 3, 2, 2, true, index, changed).isEmpty());

    // A 3-frame cut runs serially (sampleFrames.size() < 4), so Delivery::take must reject 2/2.
    Request shortCut = sampleRequest();
    shortCut.job.cutIn0 = 0;
    shortCut.job.cutOut0 = 2;
    shortCut.job.anchorKeyframe = {0, 0, 6000, 0};
    shortCut.job.workerCount = 2;
    const auto shortPacket = shortCut.encode(parts, sampleXml);
    ASSERT_FALSE(shortPacket.isEmpty());
    LookAssistKeyframeCurve shortCurve;
    shortCurve.keyframes = {{0, 0, 6000, 0}, {2, 20, 6000, 0}};
    const auto shortBad = Delivery::reply(shortPacket, 47, 2, 2, 2, true, index, shortCurve);
    ASSERT_FALSE(shortBad.isEmpty());
    LookAssistKeyframeCurve shortOutput;
    Delivery shortCheckBad(shortPacket, 47, index);
    ASSERT_FALSE(shortCheckBad.take(shortBad, shortCut, parts, sampleXml, shortOutput, measurement));
    ASSERT_TRUE(shortOutput.isEmpty());
    const auto shortGood = Delivery::reply(shortPacket, 47, 2, 1, 1, true, index, shortCurve);
    ASSERT_FALSE(shortGood.isEmpty());
    Delivery shortCheckGood(shortPacket, 47, index);
    ASSERT_TRUE(shortCheckGood.take(shortGood, shortCut, parts, sampleXml, shortOutput, measurement));
    ASSERT_EQ(1, measurement.workersStarted);
    ASSERT_EQ(1, measurement.workersSampled);
    ASSERT_TRUE(measurement.allSamplesMeasured);

    request.job.receipt.setTint(2);                                 // the grade moved on
    ASSERT_TRUE(rejects(reply));
}

// B2 (sol + opus + fable r26 LR-01) on the one reply format of PR 1089: "curve2" names the format, and the measured fact is its
// own field. PR 1168 had used the same tag for "measured" in a shorter reply. Every changed reply here gets a correct outer
// digest again, so each is refused for what it says and not only for a broken digest.
TEST(LookAssistSamplerProcess, MeasuredFlagRoundTripsAndTamperedTagIsRefused)
{
    auto request = sampleRequest();
    const QByteArray parts(64, 'b');
    const auto packet = request.encode(parts, sampleXml);
    const auto curve = sampleCurve();
    const QByteArray index(64, 'c');
    const auto digest = [](const QByteArray &data) {
        return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    };
    const auto sealed = [&](const QByteArray &data) { return digest(data) + '|' + data; };
    const auto taken = [&](const QByteArray &reply) {
        Delivery delivery(packet, 47, index);
        LookAssistKeyframeCurve output;
        Delivery::Measurement measurement{1, 1, true};
        const bool ok = delivery.take(reply, request, parts, sampleXml, output, measurement);
        ASSERT_EQ(ok, measurement.allSamplesMeasured);   // a refusal never leaves a measured fact behind
        ASSERT_EQ(ok ? 2 : 0, measurement.workersStarted);
        ASSERT_EQ(ok ? 2 : 0, measurement.workersSampled);
        ASSERT_EQ(ok, output.keyframes == curve.keyframes);
        ASSERT_TRUE(ok || output.isEmpty());
        return ok;
    };

    const auto good = Delivery::reply(packet, 47, 3, 2, 2, true, index, curve);
    const auto fields = good.split('|');
    ASSERT_EQ(10, static_cast<int>(fields.size()));
    ASSERT_TRUE(fields.at(1) == "curve2" && fields.at(6) == "1");
    ASSERT_TRUE(sealed(good.mid(65)) == good);           // so the seal below is the real one
    ASSERT_TRUE(taken(good));

    const auto with = [&](int at, const QByteArray &value) {
        auto changed = fields;
        changed[at] = value;
        return sealed(changed.mid(1).join('|'));
    };
    ASSERT_TRUE(taken(with(6, "1")));
    for (const char *flag : {"0", "", "2", "01", "true", " 1"}) ASSERT_FALSE(taken(with(6, flag)));
    for (const char *tag : {"curve1", "curve3", "curve", ""}) ASSERT_FALSE(taken(with(1, tag)));

    // The replies of PR 1168, exactly as it wrote them: unmeasured ("curve1") and measured ("curve2"), without counts.
    const QByteArray tail = "|47|3|" + index + '|' + digest(packet) + '|' + curve.serialize().toLatin1();
    for (const char *tag : {"curve1", "curve2"})
    {
        const auto old = sealed(tag + tail);
        ASSERT_FALSE(taken(old));
        ASSERT_TRUE(Delivery::clipIndexOf(old).isEmpty());
    }
}

// Constant lighting: the curve is the anchor as the builder bounds it, which need not be the anchor of the job.
TEST(LookAssistSamplerProcess, ReplyAcceptsAConstantCurveOnlyAtTheBuiltAnchor)
{
    auto request = sampleRequest();
    request.job.anchorKeyframe = {99, 380, 7203, 14};               // tint above wbBounds.maxTint
    const QByteArray parts(64, 'b');
    const auto packet = request.encode(parts, sampleXml);
    ASSERT_FALSE(packet.isEmpty());
    const auto built = buildLookAssistKeyframeCurve({}, request.job.anchorKeyframe, request.job.wbBounds, request.job.config);
    ASSERT_EQ(size_t(1), built.keyframes.size());
    ASSERT_FALSE(built.keyframes.front() == request.job.anchorKeyframe);
    LookAssistKeyframeCurve output;
    Delivery::Measurement measurement;
    const QByteArray index(64, 'c');
    Delivery good(packet, 47, index);
    ASSERT_TRUE(good.take(Delivery::reply(packet, 47, 3, 1, 1, true, index, built), request, parts, sampleXml, output, measurement));
    ASSERT_TRUE(output.keyframes == built.keyframes);
    ASSERT_EQ(1, measurement.workersStarted);
    ASSERT_EQ(1, measurement.workersSampled);
    ASSERT_TRUE(measurement.allSamplesMeasured);

    output.keyframes.clear();
    LookAssistKeyframeCurve other;
    other.keyframes = {sampleCurve().keyframes.front()};
    Delivery bad(packet, 47, index);
    ASSERT_FALSE(bad.take(Delivery::reply(packet, 47, 3, 1, 1, true, index, other), request, parts, sampleXml, output, measurement));
    ASSERT_TRUE(output.isEmpty());
}

TEST(LookAssistSamplerProcess, RequestCarriesCalibrationAndLinearisation)
{
    const QByteArray parts(64, 'b');
    for (const QByteArray &lin : {QByteArray(), QByteArrayLiteral("none"), QByteArray(64, 'e')})
    {
        auto req = sampleRequest();
        req.job.liveLinearisation = lin;
        req.job.calibration = {-1, -1, -2.5, 12, 0, 0, 0};
        const auto packet = req.encode(parts, sampleXml);
        ASSERT_FALSE(packet.isEmpty());
        Request decoded;
        ASSERT_TRUE(Request::decode(packet, req.job.clipPath, parts, sampleXml, decoded));
        ASSERT_TRUE(decoded.job.liveLinearisation == lin);
        ASSERT_EQ(-1, decoded.job.calibration.diso_pattern);
        ASSERT_EQ(-1, decoded.job.calibration.diso_auto_correction);
        ASSERT_TRUE(decoded.job.calibration.diso_ev_correction == -2.5);
        ASSERT_EQ(12, decoded.job.calibration.diso_black_delta);
        ASSERT_TRUE(decoded.encode(parts, sampleXml) == packet);
    }

    // Invalid linearisation or calibration fails closed.
    auto bad = sampleRequest();
    bad.job.liveLinearisation = QByteArrayLiteral("invalid");
    ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
    bad = sampleRequest();
    bad.job.liveLinearisation = QByteArray(64, 'E'); // uppercase hex rejected
    ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
    bad = sampleRequest();
    bad.job.calibration = {0, 1, 1.0, 10, 0, 0, 0}; // positive method with sentinel EV
    ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
    bad = sampleRequest();
    bad.job.calibration = {0, 0, -2.0, 0, 0, 0, 0}; // non-zero EV when auto_correction == 0
    ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
    bad = sampleRequest();
    bad.job.calibration = {-1, -1, -2.0, 10, 14, 0, 0}; // mutable DNG field rejected
    ASSERT_TRUE(bad.encode(parts, sampleXml).isEmpty());
}

/* The child reads the packet some time after the player wrote it. The deadline in it is the player's own, so that time counts:
 * whatever the time left and the hand-off were, the child's deadline is the same instant, also when it is over by then. */
TEST(LookAssistSamplerProcess, RequestCarriesTheDeadlineOfTheJobWhateverTheHandOffTakes)
{
    using Clock = std::chrono::steady_clock;
    using Ms = std::chrono::milliseconds;
    ASSERT_EQ(qint64(Request::noDeadline), Request::deadlineNs(Clock::time_point::max()));
    ASSERT_TRUE(Request::deadlineAt(Request::noDeadline) == Clock::time_point::max());
    ASSERT_EQ(qint64(1), Request::deadlineNs(Clock::time_point()));   // never taken for "none"

    const QByteArray parts(64, 'b');
    std::vector<QByteArray> packets;
    for (int left : {-5000, 0, 1, 50, 1000, 180000})
        for (int handOff : {0, 1, 80})
        {
            auto request = sampleRequest();
            const auto deadline = Clock::now() + Ms(left);
            request.job.deadline = deadline;
            const auto packet = request.encode(parts, sampleXml);
            ASSERT_FALSE(packet.isEmpty());
            QThread::msleep(static_cast<unsigned long>(handOff));
            Request decoded;
            ASSERT_TRUE(Request::decode(packet, request.job.clipPath, parts, sampleXml, decoded));
            ASSERT_TRUE(decoded.job.deadline == deadline);
            ASSERT_TRUE(decoded.encode(parts, sampleXml) == packet);
            for (const QByteArray &other : packets) ASSERT_FALSE(other == packet);
            packets.push_back(packet);
        }
    const auto unlimited = sampleRequest();
    Request decoded;
    ASSERT_TRUE(Request::decode(unlimited.encode(parts, sampleXml), unlimited.job.clipPath, parts, sampleXml, decoded));
    ASSERT_TRUE(decoded.job.deadline == Clock::time_point::max());
}

/* Every sample of the cut was measured, and the first and the last frame are always among them. So keys that stop short of
 * either end, or a constant look away from the anchor, are not what that measurement gives. */
TEST(LookAssistSamplerProcess, AReplyThatDoesNotReachBothEndsOfTheCutIsRefused)
{
    const auto request = sampleRequest();   // cut 11..141
    const QByteArray parts(64, 'b'), index(64, 'c');
    const auto packet = request.encode(parts, sampleXml);
    const auto taken = [&](const LookAssistKeyframeCurve &curve) {
        const auto reply = Delivery::reply(packet, 47, 3, 2, 2, true, index, curve);
        ASSERT_FALSE(reply.isEmpty());
        Delivery delivery(packet, 47, index);
        LookAssistKeyframeCurve output;
        Delivery::Measurement measurement;
        return delivery.take(reply, request, parts, sampleXml, output, measurement);
    };
    ASSERT_TRUE(taken(sampleCurve()));
    for (int first : {11, 12, 60})
        for (int last : {141, 140, 100})
        {
            auto curve = sampleCurve();
            curve.keyframes.front().frameIndex = first;
            curve.keyframes.back().frameIndex = last;
            ASSERT_EQ(first == 11 && last == 141, taken(curve));
        }
    // A2 of the same review: nor is a key further from the exposure at launch than the builder lets one go (190 here, from 380).
    for (int key : {0, 2})
        for (int exposure : {-400, 0, 189, 190, 191, 380, 400})
        {
            auto curve = sampleCurve();
            curve.keyframes[size_t(key)].exposure = exposure;
            ASSERT_EQ(exposure >= 190, taken(curve));
        }
}

TEST(LookAssistSamplerProcess, FramesReadProgressThenOneReply)
{
    const QByteArray stream = Frames::progress(1, 3) + Frames::progress(3, 3) + Frames::progress(2, 3) + Frames::reply("abc");
    for (int step : {1, 4, int(stream.size())})
    {
        Frames frames;
        std::vector<std::pair<int, int>> seen;
        for (int at = 0; at < stream.size(); at += step)
            ASSERT_TRUE(frames.feed(stream.mid(at, step), [&](int c, int t) { seen.push_back({c, t}); }));
        ASSERT_TRUE(frames.complete());
        ASSERT_TRUE(frames.replyBytes() == "abc");
        ASSERT_TRUE(seen == (std::vector<std::pair<int, int>>{{1, 3}, {3, 3}, {2, 3}}));
    }
    // A reply alone is complete: a job with nothing to meter sends no progress. Half a reply is not.
    Frames alone;
    ASSERT_TRUE(alone.feed(Frames::reply("abc"), {}) && alone.complete());
    Frames half;
    ASSERT_TRUE(half.feed(Frames::reply("abc").chopped(1), {}));
    ASSERT_FALSE(half.complete());
    for (const QByteArray &bad : {QByteArray("warning"), Frames::reply("abc") + "x", Frames::reply(QByteArray()),
                                  Frames::reply(QByteArray(Delivery::maxBytes + 1, 'x')).left(5),
                                  Frames::progress(0, 3), Frames::progress(4, 3), Frames::progress(1, 0),
                                  Frames::progress(1, 3) + Frames::progress(1, 4),
                                  Frames::progress(1, 3) + Frames::progress(1, 3),   // one sample counted twice
                                  Frames::progress(3, 3) + Frames::progress(1, 3) + Frames::progress(3, 3),
                                  Frames::progress(1, 2) + Frames::reply("abc"),     // a sample of the two is missing
                                  Frames::progress(3, 3) + Frames::progress(1, 3) + Frames::reply("abc"),
                                  Frames::progress(1, 1) + Frames::progress(1, 1)})
    {
        Frames frames;
        ASSERT_FALSE(frames.feed(bad, {}));
        ASSERT_FALSE(frames.feed(Frames::reply("abc"), {}));        // it stays refused
        ASSERT_FALSE(frames.complete());
    }
}

#ifdef Q_OS_WIN

// ---- The clip

namespace {

using Source = DynamicLookAssistSource;
using Process = DynamicLookAssistProcess;

bool writeFile(const QString &name, const QByteArray &bytes, QIODevice::OpenMode mode = QIODevice::NewOnly)
{
    QFile file(name);
    return file.open(QIODevice::WriteOnly | mode) && file.write(bytes) == bytes.size();
}

QByteArray openStampOf(const QStringList &names)
{
    std::vector<FILE *> files;
    for (const QString &name : names) files.push_back(std::fopen(name.toLatin1().constData(), "rb"));
    const QByteArray stamp = Source::Guard::openStamp(files.data(), int(files.size()));
    for (FILE *file : files)
        if (file) std::fclose(file);
    return stamp;
}

} // namespace

TEST(LookAssistSamplerProcess, OnlyAsciiPathsOnALocalDriveAreSupported)
{
    const QString local = QDir::cleanPath(QDir::tempPath()) + QLatin1Char('/');
    ASSERT_TRUE(Source::supportedPath(clipName(local + QStringLiteral("shot one"))));
    ASSERT_TRUE(Source::supportedPath(QDir::toNativeSeparators(clipName(local + QStringLiteral("shot one")))));
    ASSERT_FALSE(Source::supportedPath(clipName(local + QStringLiteral("sh") + QChar(0x00F6) + QStringLiteral("t"))));
    ASSERT_FALSE(Source::supportedPath(clipName(local + QStringLiteral("sh") + QChar(0x4E00) + QStringLiteral("t"))));
    ASSERT_FALSE(Source::supportedPath(clipName(local + QStringLiteral("a/../shot"))));
    ASSERT_FALSE(Source::supportedPath(clipName(QStringLiteral("//server/share/shot"))));
    ASSERT_FALSE(Source::supportedPath(clipName(QStringLiteral("shot"))));
    ASSERT_FALSE(Source::supportedPath(local + QStringLiteral("shot_folder")));
    ASSERT_FALSE(Source::supportedPath(QString()));
}

TEST(LookAssistSamplerProcess, StampEqualsTheClipOpenStampUntilTheClipChanges)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString base = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("shot one"))));
    const QString next = base.chopped(2) + QStringLiteral("00");
    const QString added = base.chopped(2) + QStringLiteral("01");
    ASSERT_TRUE(writeFile(base, "frame") && writeFile(next, "frame"));
    const QByteArray open = openStampOf({base, next});
    ASSERT_FALSE(open.isEmpty());
    ASSERT_TRUE(Source::stamp(base) == open);
    ASSERT_FALSE(openStampOf({base}) == open);
    ASSERT_FALSE(openStampOf({next, base}) == open);
    ASSERT_EQ(64, static_cast<int>(Source::fingerprint(base).size()));
    ASSERT_TRUE(Source::fingerprint(base) == Source::identity(open));
    ASSERT_TRUE(Source::identity(QByteArray()).isEmpty());

    // The index file is not part of the identity, and nothing is held: the clip can be written, and that shows.
    ASSERT_TRUE(writeFile(base.chopped(4) + QStringLiteral(".MAPP"), "index"));
    ASSERT_TRUE(Source::stamp(base) == open);
    ASSERT_TRUE(writeFile(next, "x", QIODevice::Append));
    const QByteArray written = Source::stamp(base);
    ASSERT_FALSE(written.isEmpty() || written == open);
    ASSERT_TRUE(writeFile(added, "frame"));
    ASSERT_FALSE(Source::stamp(base) == written);
    ASSERT_TRUE(QFile::remove(base));
    ASSERT_TRUE(Source::stamp(base).isEmpty());
}

// ---- The child process

namespace {

const char *const childModeName = "MLV_TEST_LOOK_ASSIST_CHILD_MODE";
const char *const childLogName = "MLV_TEST_LOOK_ASSIST_CHILD_LOG";

struct ScopedEnv
{
    const char *name;
    QByteArray before;
    bool had;
    ScopedEnv(const char *n, const QByteArray &value) : name(n), before(qgetenv(n)), had(qEnvironmentVariableIsSet(n))
    {
        qputenv(name, value);
    }
    ~ScopedEnv() { if (had) qputenv(name, before); else qunsetenv(name); }
};

// Tells every name that this process looks up through Qt, on whatever thread, and changes nothing.
struct LookupWatch : QAbstractFileEngineHandler
{
    const std::function<void(const QString &)> seen;
    explicit LookupWatch(std::function<void(const QString &)> tell) : seen(std::move(tell)) {}
    std::unique_ptr<QAbstractFileEngine> create(const QString &name) const override
    {
        seen(name);
        return nullptr;
    }
};

// The child's side of each failure the player must survive. This one tries to write the clip before and after sampling it.
QByteArray writtenDuringSampling(const QString &path)
{
    writeFile(path, "x", QIODevice::Append);
    static QByteArray first;
    return first.isEmpty() ? first = Source::fingerprint(path) : first;
}

// A next segment that is there only between the child's two looks at the clip, which is when the child opens it.
QByteArray segmentDuringSampling(const QString &path)
{
    static bool there = false;
    const QString next = path.chopped(2) + QStringLiteral("00");
    if (there) QFile::remove(next);
    const QByteArray seen = Source::fingerprint(path);
    if (!there) there = QFile::copy(path, next);
    return seen;
}

// Fails when the decoder would find a pixel map file, which it looks for in the current folder.
QByteArray fingerprintWithNoMapInReach(const QString &path)
{
    if (!QDir::current().entryList({QStringLiteral("*.fpm"), QStringLiteral("*.bpm")}).isEmpty()) std::_Exit(16);
    return Source::fingerprint(path);
}

QByteArray noisyFingerprint(const QString &path)
{
    std::fprintf(stderr, "decoder warning\n");
    std::fflush(stderr);
    return Source::fingerprint(path);
}

// A second between the last sample and the reply.
QByteArray slowToReply(const QString &path)
{
    static bool sampled = false;
    if (sampled) Sleep(1000);
    sampled = true;
    return Source::fingerprint(path);
}

quint64 startTimeOf(HANDLE process)
{
    FILETIME start, end, kernel, user;
    return GetProcessTimes(process, &start, &end, &kernel, &user)
        ? (quint64(start.dwHighDateTime) << 32) | start.dwLowDateTime : 0;
}

// A child as it logged itself: Windows can give its pid to another process once it has ended.
struct ChildId
{
    qint64 pid = 0;
    quint64 start = 0;

    static QByteArray ownLine()
    {
        return QByteArray::number(qint64(GetCurrentProcessId())) + ' '
            + QByteArray::number(startTimeOf(GetCurrentProcess())) + '\n';
    }
    static ChildId fromLine(const QByteArray &line)
    {
        const auto fields = line.trimmed().split(' ');
        return {fields.value(0).toLongLong(), fields.value(1).toULongLong()};
    }

    // That very process, or null; then gone says whether it is known to have ended.
    HANDLE open(DWORD access, bool *gone) const
    {
        const HANDLE process = OpenProcess(access | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
        if (!process)
        {
            *gone = GetLastError() == ERROR_INVALID_PARAMETER;   // no such pid; any other error proves nothing
            return nullptr;
        }
        const quint64 found = startTimeOf(process);
        *gone = found && start && found != start;
        if (found && found == start) return process;
        CloseHandle(process);
        return nullptr;
    }
};

// One arm: the sampler with or without a child, on a receiver whose events are pumped here, as in the player.
struct Arm
{
    int deliveries = 0;
    Sampler::Result result;
    std::vector<std::pair<int, int>> progress;
    std::vector<ChildId> childPids;

    bool childrenGone() const
    {
        for (const ChildId &child : childPids)
        {
            bool gone = false;
            if (const HANDLE process = child.open(SYNCHRONIZE, &gone))
            {
                gone = WaitForSingleObject(process, 5000) == WAIT_OBJECT_0;
                CloseHandle(process);
            }
            if (!gone) return false;
        }
        return true;
    }
};

using OnProgress = std::function<void(Sampler &)>;

Arm runArm(const Sampler::Job &job, Sampler::IsolatedSampler isolated, const QByteArray &childMode = QByteArray(),
           const OnProgress &onProgress = OnProgress())
{
    Arm arm;
    QTemporaryDir dir;
    const QString log = dir.filePath(QStringLiteral("children.txt"));
    const ScopedEnv mode(childModeName, childMode);
    const ScopedEnv logName(childLogName, log.toLocal8Bit());
    {
        QObject receiver;
        Sampler sampler;
        bool ended = false;
        sampler.start(job, &receiver,
                      [&](const Sampler::Result &result) { ++arm.deliveries; arm.result = result; ended = true; },
                      [&](int completed, int total) {
                          arm.progress.push_back({completed, total});
                          if (onProgress) { onProgress(sampler); ended = true; }
                      },
                      std::move(isolated));
        QElapsedTimer clock;
        clock.start();
        while (!ended && clock.elapsed() < 120000)
        {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(1);
        }
        ASSERT_TRUE(ended);
        // Whatever the worker still does ends promptly, and a second delivery would show here.
        ASSERT_TRUE(sampler.waitForIdle(20000));
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(&receiver, QEvent::MetaCall);
    }
    QFile file(log);
    if (file.open(QIODevice::ReadOnly))
        for (const QByteArray &line : file.readAll().split('\n'))
            if (!line.isEmpty()) arm.childPids.push_back(ChildId::fromLine(line));
    return arm;
}

// The clips are Dual ISO ones, which no receipt can switch off (receiptSanitizeClipLocalDualIsoState). The full blend is most of
// a test's time, so only the exact-curve test has it; the others take the fast one.
Sampler::Job clipJob(const QString &path, int lastFrame, int workers)
{
    Sampler::Job job;
    job.clipPath = path;
    job.receipt.setTemperature(5600);
    job.receipt.setChromaSmooth(1);
    job.receipt.setDualIso(DISO_FAST);
    job.receiptIdentity = &job;
    job.cutIn0 = 0;
    job.cutOut0 = lastFrame;
    job.anchorKeyframe = {0, 0, 5600, 0};
    job.wbBounds = {2000, 10000, -100, 100};
    job.config.sampleIntervalSeconds = 0.06;
    job.downscaleFactor = 8;
    job.workerCount = workers;
    return job;
}

int lastFrameOf(const QString &path)
{
    mlvObject_t *clip = Sampler::openPrivateClipForSampling(path);
    if (!clip) return -1;
    const int frames = int(getMlvFrames(clip));
    freeMlvObject(clip);
    return frames - 1;
}

// A clip opened as the player opens its own: with a processing object from the start.
struct PlayerClip
{
    processingObject_t *proc = initProcessingObject();
    mlvObject_t *clip;
    explicit PlayerClip(const QString &path) : clip(Sampler::openPrivateClipForSampling(path))
    {
        if (clip) setMlvProcessing(clip, proc);
    }
    PlayerClip(const PlayerClip &) = delete;
    PlayerClip &operator=(const PlayerClip &) = delete;
    ~PlayerClip()
    {
        if (clip) freeMlvObject(clip);
        processingFreeClone(proc);
    }
};

Sampler::IsolatedSampler childWithStamp(const QString &path, const QByteArray &stamp,
                                        const Process::Options &options = Process::Options())
{
    const PlayerClip open(path);
    ASSERT_TRUE(open.clip != nullptr);
    return Process::childSampler(open.clip, stamp, sampleXml, options);
}

Sampler::IsolatedSampler childFor(const QString &path, const Process::Options &options = Process::Options())
{
    return childWithStamp(path, Source::stamp(path), options);
}

// A thread like the sampler's, which stops when body returns. An assertion in body would end this process.
void onASamplerThread(const std::function<void()> &body)
{
    std::unique_ptr<QThread> worker(QThread::create(body));
    worker->start();
    ASSERT_TRUE(worker->wait(120000));
}

// The child alone, on a thread of its own: nothing samples in this process.
Sampler::IsolatedOutcome outcomeOf(const Sampler::IsolatedSampler &child, Sampler::Job job,
                                   const std::function<bool()> &cancelled = [] { return false; },
                                   const Sampler::ProgressCallback &progress = [](int, int) {})
{
    job.generation = 1;
    Sampler::IsolatedOutcome outcome;
    onASamplerThread([&] { outcome = child(job, cancelled, progress); });
    return outcome;
}

// A failed child: the in-process sampler ran once, gave the in-process curve, and says why it had to.
void assertFellBackOnce(const Arm &arm, const Arm &reference, const char *reason, int launches, int childProgress = 0)
{
    ASSERT_EQ(1, arm.deliveries);
    ASSERT_TRUE(arm.result.success);
    ASSERT_FALSE(arm.result.sampledInChild);
    ASSERT_EQ(std::string(reason), arm.result.fallback.toStdString());
    ASSERT_EQ(1, arm.result.openedSamplerClips);
    ASSERT_TRUE(arm.result.curve.keyframes == reference.result.curve.keyframes);
    ASSERT_EQ(reference.progress.size() + size_t(childProgress), arm.progress.size());
    ASSERT_EQ(size_t(launches), arm.childPids.size());
    ASSERT_TRUE(arm.childrenGone());
    ASSERT_TRUE(arm.result.recordFields().startsWith(
        QStringLiteral("mode=inprocess fallback=%1 elapsed_ms=").arg(QLatin1String(reason))));
}

} // namespace

/* The receipt changes the raw frame here (chroma smoothing), so a private clip opened without it meters another picture, and
 * the curve would depend on which worker took which frame. */
TEST(LookAssistSamplerProcess, EveryWorkerCountGivesTheSameCurve)
{
    const QString path = largeClip();
    if (!QFile::exists(path)) SKIP_TEST("the large clip fixture is not available");
    Sampler::Job job = clipJob(path, 6, 1);
    job.receipt.setDualIso(DISO_20BIT);   // DISO_FAST collapses to the anchor under #1089's neutral-pair lock
    const Arm one = runArm(job, {});
    ASSERT_TRUE(one.result.success && one.result.curve.isDynamic());
    ASSERT_TRUE(one.progress.size() >= 4);            // enough samples for the sampler to use its extra clips
    const std::string expected = one.result.curve.serialize().toStdString();
    Sampler::Job other = job;
    other.receipt.setChromaSmooth(0);
    ASSERT_TRUE(expected != runArm(other, {}).result.curve.serialize().toStdString());   // so a clip without it would show
    for (int run = 0; run < 4; ++run)
    {
        Sampler::Job fourJob = job;
        fourJob.workerCount = 4;
        const Arm four = runArm(fourJob, {});
        ASSERT_EQ(4, four.result.openedSamplerClips);
        ASSERT_EQ(expected, four.result.curve.serialize().toStdString());
    }
    Sampler::Job childJob = job;
    childJob.workerCount = 4;
    const Arm child = runArm(childJob, childFor(path));
    ASSERT_TRUE(child.result.sampledInChild);
    ASSERT_EQ(expected, child.result.curve.serialize().toStdString());
}

/* LOOK-ASSIST-APPLY-79S-ON-MASTER-1: on the manual Dual ISO route the player puts the grade of the export's solver on screen
 * and leaves the curve to the background sampler. These tests run both on one clip, as the player does. */
namespace {

// The last frame of the cut on the large clip. Its five frames are enough samples for several workers.
constexpr int duskLast = 4;

// How much light a pixel of a frame keeps.
using Light = std::function<double(int frame, int column)>;

// The fixture's own frames are all lit alike, and their curve is one key whatever it is sampled with. Here nine of each twelve
// columns get darker from frame to frame, and the other three keep their light: at the solver's scale of 3 the median is that of the
// darker columns, at the player's 8 it is that of a mix.
double dusk(int frame, int column) { return frame <= duskLast && column % 12 < 9 ? std::pow(0.7, frame) : 1.0; }

// The blocks of a clip fixture (LJ92, 14 bits) with each frame lit by light.
QByteArray relit(const QString &fixture, const QByteArray &bytes, const Light &light)
{
    const PlayerClip open(fixture);
    if (!open.clip) return QByteArray();
    const int width = open.clip->RAWI.xRes, height = open.clip->RAWI.yRes;
    const int black = open.clip->RAWI.raw_info.black_level;
    size_t capacity = 0;
    if (!dng_lj92_output_capacity(width, height, &capacity)) return QByteArray();
    std::vector<uint16_t> raw(size_t(width) * size_t(height)), packed(capacity / 2 + 1);
    std::vector<double> keep(static_cast<size_t>(width));
    QByteArray out;
    int frame = 0;
    for (qsizetype at = 0; at + 32 <= bytes.size();)
    {
        quint32 size = 0;
        std::memcpy(&size, bytes.constData() + at + 4, 4);
        if (size < 16) break;
        QByteArray block = bytes.mid(at, size);
        at += size;
        if (block.startsWith("VIDF"))
        {
            for (int x = 0; x < width; ++x) keep[size_t(x)] = light(frame, x);
            if (std::any_of(keep.begin(), keep.end(), [](double part) { return part != 1.0; }))
            {
                if (getMlvRawFrameUint16Uncached(open.clip, uint64_t(frame), raw.data()) != 0) return QByteArray();
                for (size_t i = 0; i < raw.size(); ++i)
                    raw[i] = uint16_t(qBound(0L, std::lround(black + (raw[i] - black) * keep[i % size_t(width)]), 16383L));
                size_t length = 0;
                if (dng_compress_image(packed.data(), packed.size() * 2, raw.data(), &length, width, height, 14) != 0)
                    return QByteArray();
                quint32 space = 0;
                std::memcpy(&space, block.constData() + 28, 4);   // mlv_vidf_hdr_t::frameSpace
                block.truncate(32 + qsizetype(space));
                block.append(reinterpret_cast<const char *>(packed.data()), qsizetype(length));
                const quint32 whole = quint32(block.size());
                std::memcpy(block.data() + 4, &whole, 4);
            }
            ++frame;
        }
        out += block;
    }
    return out;
}

// A copy of a tracked clip as a manual lens records it, without an aperture, which is what sends it down that route. At 0.8
// frames a second the solver's own schedule (a sample every 1.25 s) takes every frame, so a few frames give enough samples
// for several workers.
// headerWhite: another white level for the header, or 0.
QString manualLensClip(const QTemporaryDir &dir, const QString &fixture, const Light &light = Light(), int headerWhite = 0)
{
    QFile source(fixture);
    if (!source.open(QIODevice::ReadOnly)) return QString();
    QByteArray bytes = source.readAll();
    if (light) bytes = relit(fixture, bytes, light);
    const auto put32 = [&](qsizetype at, quint32 value) { std::memcpy(bytes.data() + at, &value, 4); };
    put32(44, 1000);   // mlv_file_hdr_t::sourceFpsNom, sourceFpsDenom
    put32(48, 1250);
    int lenses = 0;
    for (qsizetype at = 0; at + 24 <= bytes.size();)
    {
        quint32 size = 0;
        std::memcpy(&size, bytes.constData() + at + 4, 4);
        if (size < 16) break;
        if (bytes.mid(at, 4) == "LENS")
        {
            bytes[at + 20] = bytes[at + 21] = 0;   // mlv_lens_hdr_t::aperture
            ++lenses;
        }
        if (headerWhite && bytes.mid(at, 4) == "RAWI") put32(at + 52, quint32(headerWhite));   // raw_info.white_level
        at += size;
    }
    if (!lenses) return QString();
    QFile copy(dir.filePath(clipName(QStringLiteral("manual"))));
    return copy.open(QIODevice::WriteOnly) && copy.write(bytes) == bytes.size() ? QDir::cleanPath(copy.fileName()) : QString();
}

ReceiptSettings ungraded(int lastFrame)
{
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled(true);
    receipt.setLookAssistDynamic(true);
    receipt.setDualIso(DISO_20BIT);
    receipt.setCutIn(1);
    receipt.setCutOut(uint32_t(lastFrame + 1));
    return receipt;
}

// A receipt whose baseline holds another chroma smoothing than itself: the solver samples with 3, and its grade lands with 1.
ReceiptSettings restoredBaseline(int lastFrame)
{
    ReceiptSettings receipt = ungraded(lastFrame);
    receipt.setChromaSmooth(3);
    receipt.setLookAssistBaselineValid(true);
    receipt.setLookAssistBaselineTemperature(-1);
    receipt.setLookAssistBaselineRawBlack(-1);
    receipt.setLookAssistBaselineRawWhite(-1);
    receipt.setLookAssistBaselineChromaSmooth(1);
    return receipt;
}

using CurveSampling = ReceiptApplier::CurveSampling;

// The private solve of MainWindow::applyLookAssistToReceipt() and of a batch export.
struct Solve
{
    PlayerClip open;
    ReceiptSettings grade;
    ReceiptApplier::AnalysisResult decision;
    bool ok = false;
    int samplingRuns = 0;

    Solve(const QString &path, const ReceiptSettings &receipt, CurveSampling sampling, bool validateLevels = true)
        : open(path), grade(receipt)
    {
        ASSERT_TRUE(open.clip != nullptr);
        const rawlevels::Policy policy = rawlevels::importPolicy(validateLevels);
        ReceiptApplier::applyToMlv(&grade, open.clip, open.proc, &policy, ReceiptApplier::DualIsoSelection::ImportedReceipt);
        ASSERT_TRUE(ReceiptApplier::useManualDualIsoAnchor(open.clip));
        const int before = ReceiptApplier::dynamicCurveSamplingRuns();
        ok = ReceiptApplier::applyHeadlessLookAssist(&grade, open.clip, open.proc, 0, false, &decision, QString(), {}, sampling);
        samplingRuns = ReceiptApplier::dynamicCurveSamplingRuns() - before;
    }

    LookAssistCurveInputs inputs() const
    {
        return {grade, decision.curveDownscale, decision.curveAnchor, decision.bounds, *open.clip->llrawproc, decision.curveRaw,
                Sampler::sourceId(open.clip)};
    }

    // The job that the player hands to its sampler for this grade.
    Sampler::Job job(const QString &path, int lastFrame, int workers) const
    {
        Sampler::Job next = clipJob(path, lastFrame, workers);
        next.config = LookAssistDynamicConfig();
        Sampler::useCurveInputs(next, inputs());
        return next;
    }

    // The curve of this solver's own clip in the state it is in now.
    std::string curveOfThisClip(int lastFrame)
    {
        LookAssistKeyframeCurve curve;
        ASSERT_TRUE(ReceiptApplier::sampleDynamicLookAssistCurve(
            open.clip, open.proc, 0, lastFrame, decision.curveAnchor, decision.bounds, decision.curveDownscale, 1,
            LookAssistDynamicConfig(), &curve, nullptr, nullptr, {}, nullptr, nullptr, nullptr, &grade));
        return curve.serialize().toStdString();
    }
};

// Everything the solver writes into a receipt but the sampled curve.
std::string gradeFields(ReceiptSettings r)
{
    QStringList fields;
    for (int value : {r.exposure(), r.contrast(), r.pivot(), r.temperature(), r.tint(), r.vibrance(), r.shadows(), r.highlights(),
                      r.chromaSmooth(), r.rawBlack(), r.rawWhite(), int(r.rawLevelsSource()), r.dualIso(), r.dualIsoForced(),
                      int(r.lookAssistBaselineValid()), r.lookAssistBaselineTemperature(), r.lookAssistBaselineTint()})
        fields << QString::number(value);
    fields << r.gradationCurve() << r.lookAssistBaselineGradationCurve();
    return fields.join(QLatin1Char('|')).toStdString();
}

int guiDownscale(const mlvObject_t *clip)
{
    const int w = clip->RAWI.xRes, h = clip->RAWI.yRes;
    return w > 4000 || h > 2500 ? 12 : w > 2800 || h > 1900 ? 10 : w > 1800 || h > 1200 ? 8 : 6;
}

// The luma line only, about x to the power 0.6. The solver's safety check meters the anchor with this curve on it, and it refuses a
// grade whose picture has too few neutral pixels, which is what a line of its own for red, green or blue would give.
const char bentCurve[] = "1e-5;1e-5;0.05;0.166;0.1;0.251;0.25;0.435;0.5;0.66;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;";

// The curve of the background job against the one that the export's solver samples inline, byte for byte: with one private
// clip, with several, and in the child process.
void backgroundCurveIsTheInlineCurve(const ReceiptSettings &receipt)
{
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, largeClip(), dusk);
    ASSERT_FALSE(path.isEmpty());
    constexpr int last = duskLast;
    Solve whole(path, receipt, CurveSampling::Inline);
    ASSERT_TRUE(whole.ok && !whole.decision.fallback);
    const std::string expected = whole.grade.lookAssistKeyframes().toStdString();
    std::printf("inline curve   : %s\n", expected.c_str());
    LookAssistKeyframeCurve curve;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(whole.grade.lookAssistKeyframes(), &curve) && curve.isDynamic());

    Solve deferred(path, receipt, CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok);
    ASSERT_EQ(3, deferred.decision.curveDownscale);
    const Arm one = runArm(deferred.job(path, last, 1), {});
    std::printf("background, 1  : %s\n", one.result.curve.serialize().toStdString().c_str());
    ASSERT_EQ(expected, one.result.curve.serialize().toStdString());
    ASSERT_TRUE(one.result.allSamplesMeasured);
    const Arm four = runArm(deferred.job(path, last, 4), {});
    ASSERT_EQ(4, four.result.openedSamplerClips);
    ASSERT_EQ(expected, four.result.curve.serialize().toStdString());
    const Arm child = runArm(deferred.job(path, last, 4), childFor(path));
    ASSERT_EQ(std::string("none"), child.result.fallback.toStdString());
    ASSERT_TRUE(child.result.sampledInChild);
    ASSERT_EQ(expected, child.result.curve.serialize().toStdString());
}

// The job with the state that a fresh clip gets from the receipt alone.
Sampler::Job fromTheReceipt(const QString &path, const Solve &solve)
{
    Sampler::Job job = solve.job(path, duskLast, 4);
    const PlayerClip fresh(path);
    ASSERT_TRUE(fresh.clip != nullptr);
    ReceiptSettings grade = solve.grade;
    ReceiptApplier::applyToMlv(&grade, fresh.clip, fresh.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    job.solverRaw = ReceiptApplier::rawState(fresh.clip, fresh.proc);
    return job;
}

} // namespace

// R1: the same grade, no curve, nothing sampled, and everything that the background job needs.
TEST(LookAssistSamplerProcess, ADeferredSolveGivesTheSameGradeWithoutSamplingACurve)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip());
    ASSERT_FALSE(path.isEmpty());
    const int last = lastFrameOf(path);
    ASSERT_TRUE(last >= 1);
    Solve whole(path, ungraded(last), CurveSampling::Inline);
    ASSERT_TRUE(whole.ok && !whole.decision.fallback);
    ASSERT_EQ(1, whole.samplingRuns);
    ASSERT_FALSE(whole.grade.lookAssistKeyframes().isEmpty());
    ASSERT_FALSE(whole.decision.curveDeferred);

    Solve deferred(path, ungraded(last), CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok && !deferred.decision.fallback);
    ASSERT_EQ(0, deferred.samplingRuns);
    ASSERT_TRUE(deferred.grade.lookAssistKeyframes().isEmpty());
    ASSERT_TRUE(deferred.grade.lookAssistDynamic());   // the switch itself stays on
    ASSERT_TRUE(deferred.decision.curveDeferred);
    ASSERT_EQ(-1, deferred.decision.measuredAnchor);   // no curve, so nothing was measured for Play
    ASSERT_EQ(gradeFields(whole.grade), gradeFields(deferred.grade));
    ASSERT_EQ(whole.decision.scene.toStdString(), deferred.decision.scene.toStdString());
    const LookAssistKeyframe anchor{0, deferred.grade.exposure(), deferred.grade.temperature(), deferred.grade.tint()};
    for (const Solve *solve : {&whole, &deferred})
    {
        ASSERT_TRUE(solve->decision.curveAnchor == anchor);
        const int downscale = std::max(3, guiDownscale(solve->open.clip) / 3);   // ASSERT_EQ keeps references to its operands
        ASSERT_EQ(downscale, solve->decision.curveDownscale);
        ASSERT_TRUE(solve->decision.bounds.minTemperature == whole.decision.bounds.minTemperature
                    && solve->decision.bounds.maxTemperature == whole.decision.bounds.maxTemperature
                    && solve->decision.bounds.minTint == whole.decision.bounds.minTint
                    && solve->decision.bounds.maxTint == whole.decision.bounds.maxTint);
    }

    // A saved curve is kept as it is, and no other is on its way.
    ReceiptSettings saved = ungraded(last);
    saved.setLookAssistKeyframes(QStringLiteral("0:40:5200:3;1:60:5400:4"));
    Solve kept(path, saved, CurveSampling::Deferred);
    ASSERT_TRUE(kept.ok && !kept.decision.curveDeferred);
    ASSERT_EQ(0, kept.samplingRuns);
    ASSERT_EQ(saved.lookAssistKeyframes().toStdString(), kept.grade.lookAssistKeyframes().toStdString());

    // With Dynamic off there is no curve to defer.
    ReceiptSettings still = ungraded(last);
    still.setLookAssistDynamic(false);
    Solve single(path, still, CurveSampling::Deferred);
    ASSERT_TRUE(single.ok && !single.decision.curveDeferred);
    ASSERT_EQ(0, single.decision.curveDownscale);
}

// R2: the background job gives the export's curve.
TEST(LookAssistSamplerProcess, TheBackgroundCurveIsTheSolversInlineCurve)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    backgroundCurveIsTheInlineCurve(ungraded(duskLast));
}

TEST(LookAssistSamplerProcess, TheBackgroundCurveOfABentGradeIsTheSolversInlineCurve)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    ReceiptSettings bent = ungraded(duskLast);
    bent.setGradationCurve(QString::fromLatin1(bentCurve));
    bent.setBadPixels(1);   // one map for the clip, made from the solver's first frame
    backgroundCurveIsTheInlineCurve(bent);
}

// Adversary A1 and A2 on b553d1856. The solver can leave its clip in a RAW state that its receipt does not give on a fresh clip:
// a white over the range of the bit depth, which an explicit receipt level is cut to, and the chroma smoothing of a receipt
// whose baseline holds another one. The background clips decode with the solver's.
TEST(LookAssistSamplerProcess, AWhiteOverTheRangeGivesNoCurveInTheExportOrTheBackground)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    constexpr int last = duskLast;
    // The full Dual ISO blend refuses such a white, so the export has no curve for this clip, and the player shows none either.
    // Lit so that its RAW picture stays below the flat floor of the safety check, and its display picture can be metered.
    const QTemporaryDir high;
    const QString overRange = manualLensClip(high, largeClip(), [](int frame, int) { return frame <= duskLast ? 1.8 : 1.0; }, 16500);
    ASSERT_FALSE(overRange.isEmpty());
    Solve whole(overRange, ungraded(last), CurveSampling::Inline, false);
    Solve deferred(overRange, ungraded(last), CurveSampling::Deferred, false);
    ASSERT_TRUE(whole.ok && !whole.decision.fallback && deferred.ok && deferred.decision.curveDeferred);
    ASSERT_EQ(16500, deferred.decision.curveRaw.white);
    ASSERT_EQ(16500, deferred.grade.rawWhite());
    ASSERT_EQ(std::string(), whole.grade.lookAssistKeyframes().toStdString());
    ASSERT_FALSE(runArm(deferred.job(overRange, last, 4), {}).result.success);
    ASSERT_FALSE(runArm(deferred.job(overRange, last, 4), childFor(overRange)).result.success);
    const Sampler::Job cut = fromTheReceipt(overRange, deferred);
    ASSERT_EQ(16383, cut.solverRaw.white);
    const Arm made = runArm(cut, {});
    std::printf("white cut to the range: %s\n", made.result.curve.serialize().toStdString().c_str());
    ASSERT_TRUE(made.result.success);   // so a background clip that took its white from the receipt would show

    // The rest of the next test, whose arms with that chroma smoothing are too long for one hosted shard: the child gives the curve
    // that is compared with the export's there, and the receipt's own chroma smoothing would give another.
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, largeClip(), dusk);
    ASSERT_FALSE(path.isEmpty());
    Solve restored(path, restoredBaseline(last), CurveSampling::Deferred);
    ASSERT_TRUE(restored.ok);
    const std::string expected = runArm(restored.job(path, last, 4), {}).result.curve.serialize().toStdString();
    ASSERT_FALSE(expected.empty());
    const Arm child = runArm(restored.job(path, last, 4), childFor(path));
    ASSERT_TRUE(child.result.sampledInChild);
    ASSERT_EQ(expected, child.result.curve.serialize().toStdString());
    const Sampler::Job own = fromTheReceipt(path, restored);
    ASSERT_EQ(1, own.solverRaw.chromaSmooth);
    const std::string ownCurve = runArm(own, {}).result.curve.serialize().toStdString();
    std::printf("the solver's blur      : %s\nthe receipt's own blur : %s\n", expected.c_str(), ownCurve.c_str());
    ASSERT_TRUE(!ownCurve.empty() && ownCurve != expected);
}

TEST(LookAssistSamplerProcess, TheBackgroundCurveStartsFromTheSolversRawState)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    constexpr int last = duskLast;
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, largeClip(), dusk);
    ASSERT_FALSE(path.isEmpty());
    Solve whole(path, restoredBaseline(last), CurveSampling::Inline);
    Solve deferred(path, restoredBaseline(last), CurveSampling::Deferred);
    ASSERT_TRUE(whole.ok && !whole.decision.fallback && deferred.ok);
    ASSERT_EQ(3, deferred.decision.curveRaw.chromaSmooth);
    ASSERT_EQ(1, deferred.grade.chromaSmooth());
    const std::string expected = whole.grade.lookAssistKeyframes().toStdString();
    const Arm four = runArm(deferred.job(path, last, 4), {});
    std::printf("inline    : %s\nbackground: %s\n", expected.c_str(), four.result.curve.serialize().toStdString().c_str());
    ASSERT_FALSE(expected.empty());
    ASSERT_EQ(expected, four.result.curve.serialize().toStdString());
}

// Adversary A2 on 5426ff99: the pixel maps are part of the solver's state, in every mode of the bad pixels. Force keeps "none found"
// from a clean anchor, so no later frame is searched. Map keeps the file as it was read for the solve. A map that the solver has not
// made yet is not made here either: each frame makes its own, as in the export.
TEST(LookAssistSamplerProcess, TheBackgroundClipsTakeTheSolversPixelMaps)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const auto open = [](PlayerClip &clip, const Sampler::Job &job) {
        ASSERT_TRUE(clip.clip != nullptr);
        ReceiptSettings grade = job.receipt;
        ReceiptApplier::applyToMlv(&grade, clip.clip, clip.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    };
    const auto picture = [](mlvObject_t *clip) {
        std::vector<uint16_t> pixels(size_t(getMlvWidth(clip)) * size_t(getMlvHeight(clip)));
        ASSERT_EQ(0, getMlvRawFrameProcessedUint16Direct(clip, 1, pixels.data(), nullptr));
        return pixels;
    };
    std::vector<std::pair<int, int>> block;
    for (int y = 600; y < 660; ++y)
        for (int x = 600; x < 660; ++x) block.push_back({x, y});
    struct Case { int mode; ReceiptApplier::PixelMap bad; };
    for (const Case &one : {Case{2, {3, {}}}, Case{3, {2, block}}, Case{1, {2, {{20, 20}}}}, Case{1, {0, {}}}})
    {
        Sampler::Job job = clipJob(tinyClip(), 1, 1);
        job.solverStart = true;
        job.receipt.setRawFixesEnabled(true);
        job.receipt.setBadPixels(one.mode);
        PlayerClip solver(tinyClip()), background(tinyClip()), fresh(tinyClip());
        for (PlayerClip *clip : {&solver, &background, &fresh}) open(*clip, job);
        ReceiptApplier::RawState state = ReceiptApplier::rawState(solver.clip, solver.proc);
        ASSERT_EQ(0, state.badPixels.status);
        state.badPixels = one.bad;
        state.focusPixels = {2, {{24, 24}, {32, 24}}};
        ASSERT_TRUE(ReceiptApplier::applyRawState(state, solver.clip, solver.proc));
        job.solverRaw = ReceiptApplier::rawState(solver.clip, solver.proc);
        ASSERT_TRUE(job.solverRaw == state);

        const uint32_t version = background.clip->llrawproc->bad_pixel_map_version;
        bool graded = false;
        ASSERT_TRUE(Sampler::startAsSolver(job, background.clip, -1, 0, &graded) == background.clip);
        ASSERT_TRUE(graded);
        ASSERT_TRUE(ReceiptApplier::rawState(background.clip, background.proc) == state);
        ASSERT_TRUE(background.clip->llrawproc->bad_pixel_map_version != version);
        if (one.mode != 3) continue;
        const std::vector<uint16_t> expected = picture(solver.clip);
        ASSERT_TRUE(picture(background.clip) == expected);
        ASSERT_FALSE(picture(fresh.clip) == expected);   // no such file for a clip that looks for it now
    }
}

// Adversary A1 on 5426ff99: a restored baseline is sampled with the chroma smoothing that the solver tried (3), and the grade on
// screen has its own (1). Such a curve is kept, but it is no measurement of the picture on screen. The levels likewise.
TEST(LookAssistSamplerProcess, TheSolversCurveIsCreditedOnlyToItsRawStateOnScreen)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const PlayerClip screen(tinyClip());
    ASSERT_TRUE(screen.clip != nullptr);
    ReceiptSettings grade = clipJob(tinyClip(), 1, 1).receipt;
    ReceiptApplier::applyToMlv(&grade, screen.clip, screen.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    llrawprocObject_t *raw = screen.clip->llrawproc;
    raw->fix_raw = 1;
    raw->dual_iso = DISO_20BIT;
    raw->diso_pattern = raw->diso_auto_correction = -1;
    raw->diso1 = 100;   // the match by ISO of these two is four stops, and 15 for the black
    raw->diso2 = 1600;
    raw->diso_ev_correction = -4.0;
    raw->diso_black_delta = 15;
    raw->chroma_smooth = 1;
    LookAssistCurveInputs landed;
    landed.raw = *raw;
    landed.rawState = ReceiptApplier::rawState(screen.clip, screen.proc);
    ASSERT_TRUE(Sampler::curveInputsAreOnScreen(landed, *screen.clip));
    LookAssistCurveInputs restored = landed;
    restored.raw.chroma_smooth = restored.rawState.chromaSmooth = 3;
    ASSERT_FALSE(Sampler::curveInputsAreOnScreen(restored, *screen.clip));
    LookAssistCurveInputs black = landed, white = landed;
    ++black.rawState.black;
    white.rawState.white += 117;
    ASSERT_FALSE(Sampler::curveInputsAreOnScreen(black, *screen.clip));
    ASSERT_FALSE(Sampler::curveInputsAreOnScreen(white, *screen.clip));
    raw->fix_raw = restored.raw.fix_raw = 0;   // then neither picture is smoothed
    ASSERT_TRUE(Sampler::curveInputsAreOnScreen(restored, *screen.clip));
}

// Adversary A1 on 787421b3: the solver matches HQ Dual ISO by the two ISO values. The decoder itself says here what that match is, so
// the rule of the credit cannot drift from it. Any other match on screen is another picture: edited, by histogram, or still to come.
TEST(LookAssistSamplerProcess, TheSolversCurveIsCreditedOnlyToTheMatchByIsoOnScreen)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const PlayerClip screen(tinyClip());
    ASSERT_TRUE(screen.clip != nullptr);
    ReceiptSettings grade = clipJob(tinyClip(), 1, 1).receipt;
    grade.setRawFixesEnabled(true);
    grade.setDualIso(DISO_20BIT);
    grade.setDualIsoInterpolation(1);
    ReceiptApplier::applyToMlv(&grade, screen.clip, screen.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    llrawprocObject_t *raw = screen.clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    ASSERT_EQ(1, raw->fix_raw);
    ASSERT_EQ(1, raw->dual_iso);
    std::vector<uint16_t> picture(size_t(getMlvWidth(screen.clip)) * size_t(getMlvHeight(screen.clip)) * 3);
    for (const auto &iso : std::vector<std::pair<int, int>>{{100, 1600}, {800, 100}, {200, 6400}, {100, 250}})
    {
        raw->diso1 = iso.first;
        raw->diso2 = iso.second;
        raw->diso_pattern = 0;
        raw->diso_auto_correction = -1;
        raw->diso_ev_correction = 1.0;
        raw->diso_black_delta = -1;
        LookAssistCurveInputs landed;
        landed.raw = *raw;   // the solver's clip never publishes its match, so its settings still ask for it
        landed.rawState = ReceiptApplier::rawState(screen.clip, screen.proc);
        ASSERT_FALSE(Sampler::curveInputsAreOnScreen(landed, *screen.clip));   // still to come
        resetMlvCachedFrame(screen.clip);
        getMlvProcessedFrame16(screen.clip, 0, picture.data(), 1);   // the player's render; an analysis read publishes no match
        std::printf("ISO %d/%d: %.3f EV, black %d\n", iso.first, iso.second, raw->diso_ev_correction, raw->diso_black_delta);
        ASSERT_TRUE(raw->diso_ev_correction < 0.0 && raw->diso_black_delta >= 0);   // the decoder has published it
        ASSERT_TRUE(Sampler::curveInputsAreOnScreen(landed, *screen.clip));
        const double ev = raw->diso_ev_correction;
        raw->diso_ev_correction = ev - 0.25;
        ASSERT_FALSE(Sampler::curveInputsAreOnScreen(landed, *screen.clip));
        raw->diso_ev_correction = ev;
        raw->diso_black_delta += 1;
        ASSERT_FALSE(Sampler::curveInputsAreOnScreen(landed, *screen.clip));
        raw->diso_black_delta -= 1;
        raw->diso_auto_correction = landed.raw.diso_auto_correction = -2;
        ASSERT_FALSE(Sampler::curveInputsAreOnScreen(landed, *screen.clip));
    }
}

// Adversary A1 on 787421b3: another pixel map on screen than the solver's, for a mode that is on.
TEST(LookAssistSamplerProcess, TheSolversCurveIsCreditedOnlyToItsPixelMapsOnScreen)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const PlayerClip screen(tinyClip());
    ASSERT_TRUE(screen.clip != nullptr);
    ReceiptSettings grade = clipJob(tinyClip(), 1, 1).receipt;
    ReceiptApplier::applyToMlv(&grade, screen.clip, screen.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    llrawprocObject_t *raw = screen.clip->llrawproc;
    raw->fix_raw = 1;
    raw->bad_pixels = 3;
    raw->focus_pixels = 0;
    LookAssistCurveInputs landed;
    landed.raw = *raw;
    landed.rawState = ReceiptApplier::rawState(screen.clip, screen.proc);
    const auto same = [&] { return Sampler::pixelMapsAreOnScreen(landed, screen.clip, screen.proc); };
    ASSERT_TRUE(same());
    for (int y = 600; y < 660; ++y)
        for (int x = 600; x < 660; ++x) landed.rawState.badPixels.pixels.push_back({x, y});
    landed.rawState.badPixels.status = 2;
    ASSERT_FALSE(same());   // the input of the finding: no map on screen, a map of one block in the solve
    ASSERT_TRUE(ReceiptApplier::applyRawState(landed.rawState, screen.clip, screen.proc));
    ASSERT_TRUE(same());
    ++raw->bad_pixel_map.pixels[0].x;
    ASSERT_FALSE(same());
    raw->bad_pixels = 0;   // a map that is not used does not count
    ASSERT_TRUE(same());
    landed.rawState.focusPixels = {2, {{24, 24}}};
    ASSERT_TRUE(same());
    raw->focus_pixels = 1;
    ASSERT_FALSE(same());
    raw->fix_raw = 0;
    ASSERT_TRUE(same());
}

// Blocker 3 of the review of 93be90c7. The window asks this while a render can hold the lock of the RAW state for a long time. It does
// not wait: the maps are not known then, so there is no credit.
TEST(LookAssistSamplerProcess, TheMapsOnScreenAreNotKnownWhileARenderHoldsTheRawState)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const PlayerClip screen(tinyClip());
    ASSERT_TRUE(screen.clip != nullptr);
    ReceiptSettings grade = clipJob(tinyClip(), 1, 1).receipt;
    ReceiptApplier::applyToMlv(&grade, screen.clip, screen.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    LookAssistCurveInputs landed;
    landed.raw = *screen.clip->llrawproc;
    landed.rawState = ReceiptApplier::rawState(screen.clip, screen.proc);
    const auto same = [&] { return Sampler::pixelMapsAreOnScreen(landed, screen.clip, screen.proc); };
    ASSERT_TRUE(same());

    std::mutex mutex;
    std::condition_variable changed;
    bool held = false, answered = false, waitedFor = false;
    std::thread render([&] {
        pthread_mutex_lock(&screen.clip->llrawproc_mutex);
        std::unique_lock<std::mutex> lock(mutex);
        held = true;
        changed.notify_all();
        // Only a question that waits for this lock is still open after five seconds.
        waitedFor = !changed.wait_for(lock, std::chrono::seconds(5), [&] { return answered; });
        pthread_mutex_unlock(&screen.clip->llrawproc_mutex);
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return held; });
    }
    const bool known = same();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        answered = true;
    }
    changed.notify_all();
    render.join();
    ASSERT_FALSE(waitedFor);
    ASSERT_FALSE(known);
    ASSERT_TRUE(same());
}

// The same blocker: the levels of the DNG are written under that lock, so they are read under it, and it is free again after a copy of a
// map that failed for want of memory. Here the map says that it has more pixels than any memory holds.
TEST(LookAssistSamplerProcess, TheRawStateIsReadUnderItsLockWhichAFailedCopyFrees)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const PlayerClip screen(tinyClip());
    ASSERT_TRUE(screen.clip != nullptr);
    llrawprocObject_t *raw = screen.clip->llrawproc;
    const auto freed = [&] {
        const bool free = pthread_mutex_trylock(&screen.clip->llrawproc_mutex) == 0;
        pthread_mutex_unlock(&screen.clip->llrawproc_mutex);   // of this thread in either case
        return free;
    };
    const auto throws = [](const std::function<void()> &read) {
        try { read(); }
        catch (const std::exception &) { return true; }
        return false;
    };
    const pixel_map kept = raw->bad_pixel_map;
    pixel_xy one{};
    raw->bad_pixel_map.pixels = &one;
    raw->bad_pixel_map.count = std::numeric_limits<size_t>::max();
    const bool copyThrew = throws([&] { ReceiptApplier::rawState(screen.clip, screen.proc); });
    raw->bad_pixel_map = kept;
    const bool afterCopy = freed();
    const bool readThrew = throws([&] {
        Sampler::RawRead::whileStill(screen.clip, [](const llrawproc_runtime_state_t &) { throw std::runtime_error("read"); });
    });
    const bool afterRead = freed();
    ASSERT_TRUE(copyThrew && readThrew);
    ASSERT_TRUE(afterCopy);
    ASSERT_TRUE(afterRead);

    // A writer that has the lock and is not done yet. The reader is given time to get to it; however late it comes, it finds what the
    // writer left.
    std::atomic<bool> held{false};
    std::thread writer([&] {
        pthread_mutex_lock(&screen.clip->llrawproc_mutex);
        raw->dng_black_level = 111;
        raw->dng_white_level = 1111;
        held = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        raw->dng_black_level = 222;
        raw->dng_white_level = 2222;
        pthread_mutex_unlock(&screen.clip->llrawproc_mutex);
    });
    while (!held) std::this_thread::yield();
    const ReceiptApplier::RawState state = ReceiptApplier::rawState(screen.clip, screen.proc);
    writer.join();
    ASSERT_EQ(222, state.dngBlack);
    ASSERT_EQ(2222, state.dngWhite);
}

// Blockers 1 and 2 of the review of 93be90c7. An export that was queued while the curve is pending samples the solver's curve and puts
// the edits of the user on it, one after the other, as the window does on master. The rest of the grade stays the user's.
TEST(LookAssistSamplerProcess, AnExportFinishesThePendingCurveUnderTheGradeOfTheUser)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, largeClip(), dusk);
    ASSERT_FALSE(path.isEmpty());
    Solve whole(path, ungraded(duskLast), CurveSampling::Inline);
    Solve deferred(path, ungraded(duskLast), CurveSampling::Deferred);
    ASSERT_TRUE(whole.ok && !whole.decision.fallback && deferred.ok && deferred.decision.curveDeferred);
    LookAssistKeyframeCurve there;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(whole.grade.lookAssistKeyframes(), &there) && there.isDynamic());

    ReceiptSettings job = deferred.grade;
    job.setContrast(100);
    job.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(deferred.inputs()), {}});
    const int toTheEnd = kLookAssistExposureMax - job.exposure();   // the slider goes to its end and back
    for (const int step : {toTheEnd, -toTheEnd})
    {
        there.applyManualOffset(step, 0, 0);
        job.stepPendingLookCurve(step, 0, 0);
    }
    ReceiptSettings lost = job, alone = job;
    const PlayerClip opened(path);   // by the export
    ASSERT_TRUE(Sampler::finishPendingCurve(job, opened.clip, path));
    std::printf("sampled: %s\nedited : %s\n", whole.grade.lookAssistKeyframes().toStdString().c_str(),
                job.lookAssistKeyframes().toStdString().c_str());
    ASSERT_EQ(there.serialize().toStdString(), job.lookAssistKeyframes().toStdString());
    ASSERT_FALSE(job.lookAssistKeyframes() == whole.grade.lookAssistKeyframes());   // a sum of the two steps would not show
    ASSERT_EQ(100, job.contrast());
    ASSERT_EQ(deferred.grade.exposure(), job.exposure());
    ASSERT_TRUE(job.pendingLookCurve().inputs == nullptr);

    // Blocker 1 of the review of 8d2f749a: the system gives no thread for the sampler. The exposure went from 125 to 400 and back, and the
    // curve still is that of the solver's grade with these two steps on it. One around the sliders of now would have no stop in it.
    {
        Sampler without([](QThread &) {});
        ASSERT_TRUE(without.finishPendingCurve(alone, opened.clip, path, Sampler::openStamp(opened.clip)));
        ASSERT_EQ(job.lookAssistKeyframes().toStdString(), alone.lookAssistKeyframes().toStdString());
        LookAssistKeyframeCurve keys;
        ASSERT_TRUE(LookAssistKeyframeCurve::parse(alone.lookAssistKeyframes(), &keys));
        const auto third = std::find_if(keys.keyframes.begin(), keys.keyframes.end(), [](const LookAssistKeyframe &key) { return key.frameIndex == 3; });
        ASSERT_TRUE(third != keys.keyframes.end());
        ASSERT_EQ(125, third->exposure);
        ASSERT_EQ(125, alone.exposure());
        ASSERT_EQ(100, alone.contrast());
    }

    // Without the clip there is no curve, and the grade stays as it is.
    ASSERT_FALSE(Sampler::finishPendingCurve(lost, opened.clip, path + QStringLiteral(".gone")));
    ASSERT_TRUE(lost.lookAssistKeyframes().isEmpty());
    ASSERT_EQ(100, lost.contrast());
    // Adversary A4 on 649990b4: the clip was replaced while the job waited. A readable clip of the same size, with another light.
    const QTemporaryDir replacedDir;
    const QString replaced = manualLensClip(replacedDir, largeClip(), [](int frame, int) { return frame <= duskLast ? 0.5 + 0.1 * frame : 1.0; });
    ASSERT_FALSE(replaced.isEmpty());
    const PlayerClip other(replaced);
    ASSERT_TRUE(other.clip != nullptr);
    ASSERT_EQ(getMlvFrames(opened.clip), getMlvFrames(other.clip));
    ASSERT_TRUE(Sampler::sourceId(opened.clip) == deferred.inputs().source && !(Sampler::sourceId(other.clip) == deferred.inputs().source));
    ASSERT_FALSE(Sampler::finishPendingCurve(lost, other.clip, replaced));
    ASSERT_TRUE(lost.lookAssistKeyframes().isEmpty());
    ReceiptSettings settled = deferred.grade;   // nothing owed
    ASSERT_FALSE(Sampler::finishPendingCurve(settled, opened.clip, path));
}

namespace {

// A write into the picture of a frame. Neither the headers nor the index nor a length changes. The byte is the one that was there, so
// that the clip can still be sampled: only its files say that it is another one.
void writeIntoFrame(const QString &path, const mlvObject_t *open, int frameIndex)
{
    QFile writer(path);
    ASSERT_TRUE(writer.open(QIODevice::ReadWrite));
    const frame_index_t &frame = open->video_index[frameIndex];
    const qint64 middle = qint64(frame.frame_offset) + frame.frame_size / 2;
    ASSERT_TRUE(writer.seek(middle));
    const QByteArray pixel = writer.read(1);
    ASSERT_EQ(1, int(pixel.size()));
    ASSERT_TRUE(writer.seek(middle) && writer.write(pixel) == 1 && writer.flush());
    ASSERT_TRUE(writer.setFileTime(QFileInfo(path).lastModified().addSecs(60), QFileDevice::FileModificationTime));
}

} // namespace

// Adversary A2 on 4c5c87b9: another program writes into the clip after the export has asked which file it is, and before it samples. The
// expected files are those of that one question, so the changed clip gives no curve.
TEST(LookAssistSamplerProcess, AnExportTakesAWriteAfterTheIdentityCheckAsAnotherFile)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip());
    ASSERT_FALSE(path.isEmpty());
    const int last = lastFrameOf(path);
    ASSERT_TRUE(last >= 1);
    const Solve deferred(path, ungraded(last), CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok && deferred.decision.curveDeferred);
    ReceiptSettings job = deferred.grade;
    job.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(deferred.inputs()), {}});
    ReceiptSettings unchanged = job;

    const PlayerClip opened(path);   // by the export
    ASSERT_TRUE(opened.clip != nullptr);
    const auto stampNow = [&] { return visual_capture_source_difference::SourceWriteGuard::openStamp(opened.clip->file, opened.clip->filenum); };
    const QByteArray asked = stampNow();
    ASSERT_TRUE(Sampler::sourceId(opened.clip, asked) == deferred.inputs().source);
    {
        Sampler sampler;
        ASSERT_TRUE(sampler.finishPendingCurve(unchanged, opened.clip, path, asked));
        ASSERT_FALSE(unchanged.lookAssistKeyframes().isEmpty());
    }
    // The same sample, kept apart from its landing. While nobody has written, it lands.
    Sampler::Result sampled;
    {
        Sampler sampler;
        Sampler::Job again = deferred.job(path, last, 1);
        again.requireSourceIdentity = true;
        again.expectedSourceStamp = asked;
        sampler.start(again, nullptr, [&sampled](const Sampler::Result &result) { sampled = result; });
        ASSERT_TRUE(sampler.waitForIdle(120000));
        ASSERT_TRUE(sampled.success && sampled.sourceIdentityMatched);
        ReceiptSettings inTime = job;
        ASSERT_TRUE(Sampler::landPendingCurve(inTime, opened.clip, asked, sampled));
        ASSERT_EQ(unchanged.lookAssistKeyframes().toStdString(), inTime.lookAssistKeyframes().toStdString());
    }
    ReceiptSettings late = job;

    writeIntoFrame(path, opened.clip, last);
    ASSERT_FALSE(stampNow() == asked);
    ASSERT_TRUE(Sampler::clipIndex(opened.clip) == Sampler::clipIndex(deferred.open.clip));

    Sampler sampler;
    ASSERT_FALSE(sampler.finishPendingCurve(job, opened.clip, path, asked));
    ASSERT_TRUE(job.lookAssistKeyframes().isEmpty());
    ASSERT_TRUE(job.pendingLookCurve().inputs != nullptr);
    // Asked after the write, the clip is not the one of the solver any more.
    ASSERT_FALSE(Sampler::finishPendingCurve(job, opened.clip, path));

    // Adversary A3 on b718561c: the write comes after the sampler's own last question, and the curve is already there. It is refused when it
    // would go into the receipt.
    ASSERT_FALSE(Sampler::landPendingCurve(late, opened.clip, asked, sampled));
    // Blocker 2 of the sol key on 774e3929: nor does the stamp of the files as they are now make it a sample of them. The sample says
    // which files it was taken of, and one that does not say it is of none.
    ASSERT_FALSE(Sampler::landPendingCurve(late, opened.clip, stampNow(), sampled));
    Sampler::Result unnamed;
    unnamed.success = true;
    unnamed.curve = sampled.curve;
    for (const QByteArray &stamp : {stampNow(), QByteArray()}) ASSERT_FALSE(Sampler::landPendingCurve(late, opened.clip, stamp, unnamed));
    ASSERT_TRUE(late.lookAssistKeyframes().isEmpty() && late.pendingLookCurve().inputs != nullptr);
}

// Blocker 3 of the review of 8d2f749a: another program writes into the clip when the worker has asked its last question, and the answer
// still waits in the event queue of the window. The files are asked again when it lands, and the receipt gets no key from it.
TEST(LookAssistSamplerProcess, AWriteBeforeTheLandingOfACurveRefusesIt)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip());
    ASSERT_FALSE(path.isEmpty());
    const int last = lastFrameOf(path);
    ASSERT_TRUE(last >= 1);
    const Solve deferred(path, ungraded(last), CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok && deferred.decision.curveDeferred);
    const PlayerClip opened(path);   // by the window
    ASSERT_TRUE(opened.clip != nullptr);

    for (const bool written : {false, true})
    {
        ReceiptSettings row = deferred.grade;
        row.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(deferred.inputs()), {}});
        Sampler::Job job = deferred.job(path, last, 1);
        job.requireSourceIdentity = true;
        job.expectedSourceStamp = Sampler::openStamp(opened.clip);
        job.stampAtDelivery = [&opened] { return Sampler::openStamp(opened.clip); };
        QObject window;
        Sampler sampler;
        int deliveries = 0;
        Sampler::Result answer;
        sampler.start(job, &window, [&](const Sampler::Result &result) {
            ++deliveries;
            answer = result;
            if (result.success && result.sourceIdentityMatched)
                row.setLookAssistKeyframes(row.pendingLookCurve().edits.applied(result.curve).serialize());
        });
        ASSERT_TRUE(sampler.waitForIdle(120000));
        ASSERT_EQ(0, deliveries);
        if (written) writeIntoFrame(path, opened.clip, last);
        QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
        ASSERT_EQ(1, deliveries);
        ASSERT_FALSE(answer.cancelled || answer.curve.isEmpty());   // the worker had sampled it
        ASSERT_EQ(written, row.lookAssistKeyframes().isEmpty());
        ASSERT_EQ(written, row.pendingLookCurve().inputs != nullptr);
        ASSERT_EQ(!written, answer.success);
        ASSERT_EQ(!written, answer.sourceIdentityMatched);
        ASSERT_EQ(!written, answer.allSamplesMeasured);
    }
}

// Blocker 2 of the review of 8d2f749a: the grade has landed, and the window starts the sampler for the curve that is owed while a render
// has the lock of the RAW state. The start does not wait for it. What is on screen is not known then, so the curve earns no credit, but it
// is sampled all the same, from the inputs of the solver.
TEST(LookAssistSamplerProcess, AnOwedCurveStartsWithoutAWaitForARenderAndWithoutCredit)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip());
    ASSERT_FALSE(path.isEmpty());
    const int last = lastFrameOf(path);
    ASSERT_TRUE(last >= 1);
    const Solve deferred(path, ungraded(last), CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok && deferred.decision.curveDeferred);

    // The clip on screen: HQ Dual ISO with a match, and an external dark frame.
    const PlayerClip screen(path);
    ASSERT_TRUE(screen.clip != nullptr);
    mlvObject_t *clip = screen.clip;
    auto *raw = clip->llrawproc;
    raw->diso_validity = DISO_VALID;
    llrpSetFixRawMode(clip, 1);
    llrpSetDualIsoMode(clip, 1);
    raw->diso_pattern = -2;
    raw->diso_auto_correction = -1;
    raw->diso_ev_correction = -2.0;
    raw->diso_black_delta = 64;
    raw->dark_frame_size = 64;
    raw->dark_frame_data = static_cast<uint16_t *>(calloc(raw->dark_frame_size + 4, 1));
    ASSERT_TRUE(raw->dark_frame_data != nullptr);
    raw->dark_frame_loaded_mode = 1;
    ReceiptSettings controls;
    controls.setRawFixesEnabled(true);
    controls.setDualIso(1);

    for (const bool rendering : {true, false})
    {
        // The render keeps the lock until the start has returned. Only a start that waits for it is still open after this long.
        std::mutex mutex;
        std::condition_variable changed;
        bool held = false, returned = false, waitedFor = false;
        std::thread render([&] {
            if (rendering) pthread_mutex_lock(&clip->llrawproc_mutex);
            std::unique_lock<std::mutex> lock(mutex);
            held = true;
            changed.notify_all();
            if (!rendering) return;
            waitedFor = !changed.wait_for(lock, std::chrono::seconds(30), [&] { return returned; });
            pthread_mutex_unlock(&clip->llrawproc_mutex);
        });
        {
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait(lock, [&] { return held; });
        }

        // The steps of the window.
        Sampler::Job job = deferred.job(path, last, 1);
        QByteArray darkFrame;
        bool known = false;
        {
            const Sampler::TryRead launchRead(clip, true);
            known = Sampler::captureCalibration(clip, controls, job.calibration);
            darkFrame = Sampler::darkFrameId(clip);
        }
        Sampler::useCurveInputs(job, deferred.inputs());
        job.rawStateMatches = known;
        Sampler::fillDarkFrame(job, clip, QString(), true);
        QObject window;
        Sampler sampler;
        int deliveries = 0;
        Sampler::Result answer;
        sampler.start(job, &window, [&](const Sampler::Result &result) { ++deliveries; answer = result; });
        {
            const std::lock_guard<std::mutex> lock(mutex);
            returned = true;
        }
        changed.notify_all();
        render.join();
        const bool idle = sampler.waitForIdle(120000);
        QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);

        ASSERT_FALSE(waitedFor);
        ASSERT_EQ(!rendering, known);
        ASSERT_EQ(rendering, darkFrame == Sampler::RawRead::unknownDarkFrame());
        ASSERT_FALSE(darkFrame.isEmpty());
        ASSERT_TRUE(idle && deliveries == 1);
        ASSERT_TRUE(answer.success && !answer.curve.isEmpty());
        ASSERT_EQ(!rendering, answer.allSamplesMeasured);
        ASSERT_TRUE(Sampler::RawRead::inUse(clip) == nullptr);
    }
}

// Adversary A1 on b718561c: the user saves the session, exports the receipt or queues a batch job while the curve is pending. A file holds
// keys only, so the copy that is written gets them first, with the edits made since. The receipt of the clip keeps its pending curve for
// the sampler that is at work on it.
TEST(LookAssistSamplerProcess, AFileOfAReceiptHoldsTheKeysOfItsPendingCurve)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip());
    ASSERT_FALSE(path.isEmpty());
    const int last = lastFrameOf(path);
    ASSERT_TRUE(last >= 1);
    const Solve whole(path, ungraded(last), CurveSampling::Inline);
    const Solve deferred(path, ungraded(last), CurveSampling::Deferred);
    ASSERT_TRUE(whole.ok && deferred.ok && deferred.decision.curveDeferred);
    LookAssistKeyframeCurve there;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(whole.grade.lookAssistKeyframes(), &there) && !there.isEmpty());

    ReceiptSettings row = deferred.grade;
    row.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(deferred.inputs()), {}});
    LookAssistManualEdits edits;
    const int toTheEnd = kLookAssistExposureMax - row.exposure();   // the slider goes to its end and back
    for (const int step : {toTheEnd, -toTheEnd})
    {
        row.stepPendingLookCurve(step, 0, 0);
        edits.step(step, 0, 0);
    }
    const auto noLimit = [] { return false; };
    ReceiptSettings file = row;
    ASSERT_TRUE(Sampler::finishForFile(file, path, noLimit));
    ASSERT_FALSE(file.lookAssistKeyframes().isEmpty());
    ASSERT_EQ(edits.applied(there).serialize().toStdString(), file.lookAssistKeyframes().toStdString());
    ASSERT_TRUE(row.lookAssistKeyframes().isEmpty() && row.pendingLookCurve().inputs != nullptr);

    // Nothing is owed, or the look is off: the copy is complete as it is, and no clip is opened for it.
    const QString gone = path + QStringLiteral(".gone");
    ReceiptSettings settled = file;
    ASSERT_TRUE(Sampler::finishForFile(settled, gone, noLimit));
    ASSERT_EQ(file.lookAssistKeyframes().toStdString(), settled.lookAssistKeyframes().toStdString());
    for (const bool look : {false, true})
    {
        ReceiptSettings off = row;
        off.setLookAssistEnabled(look);
        off.setLookAssistDynamic(!look);
        ASSERT_TRUE(Sampler::finishForFile(off, gone, noLimit));
        ASSERT_TRUE(off.lookAssistKeyframes().isEmpty());
    }

    // A curve that cannot be measured any more is reported, also when another clip took the name.
    const QTemporaryDir otherDir;
    const QString other = manualLensClip(otherDir, tinyClip(), [](int, int) { return 0.7; });
    ASSERT_FALSE(other.isEmpty());
    for (const QString &clip : {gone, other})
    {
        ReceiptSettings lost = row;
        ASSERT_FALSE(Sampler::finishForFile(lost, clip, noLimit));
        ASSERT_TRUE(lost.lookAssistKeyframes().isEmpty());
        ASSERT_EQ(row.exposure(), lost.exposure());
    }
}

// The window waits while the curve of a file is measured, so the measurement ends at a limit. The clock here is the count of the questions
// for the time, which come before each read and each frame: no result depends on how fast the machine is. The open on this thread and the
// sampler on its own threads ask apart, so each has its own clock, and the limit goes over all of each, from the first question to past the
// last one. With one clock for both, a sampler that never asks would stop that clock, and the open would seem to keep every limit.
TEST(LookAssistSamplerProcess, AFileWaitsForItsCurveNoLongerThanTheLimit)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip());
    ASSERT_FALSE(path.isEmpty());
    const int last = lastFrameOf(path);
    ASSERT_TRUE(last >= 1);
    const Solve deferred(path, ungraded(last), CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok && deferred.decision.curveDeferred);
    ReceiptSettings row = deferred.grade;
    row.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(deferred.inputs()), {}});

    const std::thread::id here = std::this_thread::get_id();
    for (const bool ofSampler : {true, false})
    {
        std::atomic<qint64> asked{0};
        const auto finish = [&](ReceiptSettings &file, qint64 limit) {
            asked = 0;
            return Sampler::finishForFile(file, path, [&asked, limit, here, ofSampler] {
                return ofSampler == (std::this_thread::get_id() != here) && ++asked > limit;
            });
        };
        ReceiptSettings whole = row;
        ASSERT_TRUE(finish(whole, std::numeric_limits<qint64>::max()));
        ASSERT_FALSE(whole.lookAssistKeyframes().isEmpty());
        const qint64 all = asked;
        const int steps = 8;
        qint64 most = 0;
        for (int i = 0; i < steps; ++i)
        {
            const qint64 limit = all * i / steps;
            ReceiptSettings late = row;
            ASSERT_FALSE(finish(late, limit));
            // Nothing of a curve goes into the file, and the rest of the receipt stays.
            ASSERT_TRUE(late.lookAssistKeyframes().isEmpty() && late.pendingLookCurve().inputs != nullptr);
            ASSERT_EQ(row.exposure(), late.exposure());
            most = std::max(most, asked - limit);
        }
        std::printf("sampler=%d asked=%lld after the limit at most=%lld\n", int(ofSampler), static_cast<long long>(all),
                    static_cast<long long>(most));
        // Each of them stops soon after the limit, however much work was left: at the first steps that is nearly all of it.
        ASSERT_TRUE(all >= 2 * steps && most * 2 < all);
        ReceiptSettings inTime = row;
        ASSERT_TRUE(finish(inTime, 2 * all));
        ASSERT_EQ(whole.lookAssistKeyframes().toStdString(), inTime.lookAssistKeyframes().toStdString());
    }
}

// Adversary A3 on 4c5c87b9: the system gives no thread for the worker. The request is then answered as any other sample that failed, and
// nobody waits for it. The export waits in steps of a second for as long as the worker is at it, so the limits here go past that second.
TEST(LookAssistSamplerProcess, AWorkerThatDoesNotStartLeavesNothingToWaitFor)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    bool given = false;
    const Sampler::ThreadStart start = [&](QThread &thread) { if (given) thread.start(); };
    QObject window;
    for (QObject *receiver : {static_cast<QObject *>(nullptr), &window})
    {
        given = false;
        int deliveries = 0;
        Sampler::Result answer;
        std::mutex mutex;
        std::condition_variable changed;
        bool working = false, released = false;
        Sampler sampler(start);   // joins its worker before what that worker uses goes away
        const auto keep = [&](const Sampler::Result &result) { ++deliveries; answer = result; };
        const uint64_t refused = sampler.start(clipJob(tinyClip(), 1, 1), receiver, keep);
        for (int limit = 0; limit <= 1200; limit += 25) ASSERT_TRUE(sampler.waitForIdle(limit));
        if (receiver)
        {
            ASSERT_EQ(0, deliveries);   // through the event queue, as every answer to the window
            ASSERT_TRUE(sampler.isSamplingInFlight());
            QCoreApplication::sendPostedEvents(receiver, QEvent::MetaCall);
        }
        ASSERT_EQ(1, deliveries);
        ASSERT_TRUE(answer.generation == refused && !answer.success && !answer.cancelled && answer.curve.isEmpty());
        ASSERT_EQ(std::string("no_thread"), answer.fallback.toStdString());
        ASSERT_FALSE(sampler.isSamplingInFlight());

        // The next request asks for a thread again. While that worker is at it, no limit makes it idle.
        given = true;
        sampler.start(clipJob(tinyClip() + QStringLiteral(".gone"), 1, 1), receiver, keep, nullptr,
                      [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
                          std::unique_lock<std::mutex> lock(mutex);
                          working = true;
                          changed.notify_all();
                          changed.wait(lock, [&] { return released; });
                          return Sampler::IsolatedOutcome{LookAssistKeyframeCurve{}, QStringLiteral("test")};
                      });
        // The system can refuse this thread too, for real. Then nobody ever works on the request, so the wait for it has an end
        // (blocker 4 of the sol key on 774e3929).
        bool began = false, idle = false;
        {
            std::unique_lock<std::mutex> lock(mutex);
            began = changed.wait_for(lock, std::chrono::seconds(60), [&] { return working; });
        }
        for (int limit = 0; began && limit <= 50; limit += 5) idle = idle || sampler.waitForIdle(limit);
        {
            const std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        changed.notify_all();
        if (!began) std::printf("the second worker did not begin within 60 s: the system gave it no thread, or no time\n");
        ASSERT_TRUE(began);
        ASSERT_FALSE(idle);
        ASSERT_TRUE(sampler.waitForIdle(60000));
        if (receiver) QCoreApplication::sendPostedEvents(receiver, QEvent::MetaCall);
        ASSERT_EQ(2, deliveries);
        ASSERT_EQ(std::string("test"), answer.fallback.toStdString());
    }

    // The same in the export, which needs the curve and waits for it anyway: it samples it on its own thread (blocker 1 of the review of
    // 8d2f749a). The keys are those of the worker.
    const PlayerClip opened(tinyClip());
    ASSERT_TRUE(opened.clip != nullptr);
    LookAssistCurveInputs inputs;
    inputs.receipt = clipJob(tinyClip(), 1, 1).receipt;
    ReceiptSettings grade = inputs.receipt;
    ReceiptApplier::applyToMlv(&grade, opened.clip, opened.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    inputs.downscaleFactor = 8;
    inputs.anchor = {0, 0, 5600, 0};
    inputs.wbBounds = {2000, 10000, -100, 100};
    inputs.rawState = ReceiptApplier::rawState(opened.clip, opened.proc);
    inputs.source = Sampler::sourceId(opened.clip);
    const std::pair<int, int> cut = Sampler::solverCut(inputs, int(getMlvFrames(opened.clip)));
    ASSERT_TRUE(cut.first < cut.second);
    ReceiptSettings job = inputs.receipt;
    job.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(inputs), {}});
    std::string keys[2];
    for (const bool thread : {true, false})
    {
        given = thread;
        Sampler sampler(start);
        ReceiptSettings finished = job;
        ASSERT_TRUE(sampler.finishPendingCurve(finished, opened.clip, tinyClip(), Sampler::openStamp(opened.clip)));
        keys[thread] = finished.lookAssistKeyframes().toStdString();
        ASSERT_TRUE(finished.pendingLookCurve().inputs == nullptr);
    }
    ASSERT_FALSE(keys[true].empty());
    ASSERT_EQ(keys[true], keys[false]);
}

namespace {

// A receipt that is owed the curve of a clip, without the time that a solve takes.
ReceiptSettings owedOn(const QString &path)
{
    const PlayerClip opened(path);
    ASSERT_TRUE(opened.clip != nullptr);
    LookAssistCurveInputs inputs;
    inputs.receipt = clipJob(path, 1, 1).receipt;
    inputs.receipt.setLookAssistEnabled(true);
    inputs.receipt.setLookAssistDynamic(true);
    ReceiptSettings grade = inputs.receipt;
    ReceiptApplier::applyToMlv(&grade, opened.clip, opened.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    inputs.downscaleFactor = 8;
    inputs.anchor = {0, 0, 5600, 0};
    inputs.wbBounds = {2000, 10000, -100, 100};
    inputs.rawState = ReceiptApplier::rawState(opened.clip, opened.proc);
    inputs.source = Sampler::sourceId(opened.clip);
    ReceiptSettings row = inputs.receipt;
    row.setPendingLookCurve({std::make_shared<const LookAssistCurveInputs>(inputs), {}});
    return row;
}

} // namespace

// Blocker 4 of the review of 8d2f749a: the limit of a file passes while its clip is opened, or while the files are asked which ones they
// are. Nothing new is begun then. The clock belongs to the step itself, so no result depends on the speed of the machine.
TEST(LookAssistSamplerProcess, AFileStartsNoWorkOnceItsLimitHasPassed)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const ReceiptSettings row = owedOn(tinyClip());

    enum Step { InTheOpen, InTheStamp, Never };
    for (const Step step : {InTheOpen, InTheStamp, Never})
    {
        bool late = false;
        int opens = 0, stamps = 0, starts = 0;
        Sampler::FileSteps steps;
        steps.open = [&](const QString &path) {
            ++opens;
            mlvObject_t *clip = Sampler::openPrivateClipForSampling(path);
            late = step == InTheOpen;
            return clip;
        };
        steps.stamp = [&](const mlvObject_t *clip) {
            ++stamps;
            const QByteArray stamp = Sampler::openStamp(clip);
            late = late || step == InTheStamp;
            return stamp;
        };
        steps.startThread = [&](QThread &) { ++starts; };   // the worker does not run, so all is on this thread
        ReceiptSettings file = row;
        const bool finished = Sampler::finishForFile(file, tinyClip(), [&late] { return late; }, steps);
        std::printf("step %d: opens=%d stamps=%d starts=%d finished=%d\n", int(step), opens, stamps, starts, int(finished));
        ASSERT_EQ(1, opens);
        ASSERT_TRUE(step == Never ? stamps >= 1 : stamps == (step == InTheStamp ? 1 : 0));
        ASSERT_EQ(step == Never ? 1 : 0, starts);
        ASSERT_EQ(step == Never, finished);
        ASSERT_EQ(step == Never, !file.lookAssistKeyframes().isEmpty());
    }
}

// Blocker 1 of the sol key on 774e3929: no question to the files begins once the limit has passed, whoever asks it. The limit passes here
// after the last question for the time of the worker, and then in each question to the files, from the first to the one of the landing.
// One that runs by then may end, so the landing that it belongs to counts. The clock is the steps themselves.
TEST(LookAssistSamplerProcess, AFileAsksForItsSourceOnlyWhileThereIsTimeLeft)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const ReceiptSettings row = owedOn(tinyClip());
    const std::thread::id here = std::this_thread::get_id();
    constexpr int never = 0, afterTheWorker = -1;
    struct Run { bool finished, keys; int asked, late; };
    const auto run = [&](bool thread, int passes) {
        std::atomic<bool> over{false}, workerAsked{false};
        std::atomic<int> asked{0}, late{0};
        Sampler::FileSteps steps;
        if (!thread) steps.startThread = [](QThread &) {};   // then all is on this thread
        steps.stamp = [&](const mlvObject_t *clip) {
            if (over) ++late;
            const QByteArray stamp = Sampler::openStamp(clip);
            if (++asked == passes) over = true;
            return stamp;
        };
        ReceiptSettings file = row;
        const bool finished = Sampler::finishForFile(file, tinyClip(), [&] {
            if (std::this_thread::get_id() != here) workerAsked = true;
            else if (passes == afterTheWorker && workerAsked) over = true;   // the worker asks no more once this thread does again
            return over.load();
        }, steps);
        return Run{finished, !file.lookAssistKeyframes().isEmpty(), asked, late};
    };

    const Run tooLate = run(true, afterTheWorker);
    std::printf("after the worker: finished=%d keys=%d asked=%d late=%d\n", tooLate.finished, tooLate.keys, tooLate.asked, tooLate.late);
    ASSERT_FALSE(tooLate.finished || tooLate.keys || tooLate.late);
    for (const bool thread : {true, false})
    {
        const Run whole = run(thread, never);
        std::printf("thread=%d: %d questions to the files\n", int(thread), whole.asked);
        ASSERT_TRUE(whole.finished && whole.keys);
        ASSERT_TRUE(whole.asked >= 5);   // the open, twice before the first frame, once after the last one, and the landing
        // With a worker only its last question: the others are asked at the same places, and each one costs the opens of all clips.
        for (int passes = thread ? whole.asked - 1 : 1; passes <= (thread ? whole.asked - 1 : whole.asked); ++passes)
        {
            const Run one = run(thread, passes);
            ASSERT_EQ(0, one.late);
            ASSERT_EQ(passes, one.asked);
            ASSERT_EQ(passes == whole.asked, one.finished);
            ASSERT_EQ(passes == whole.asked, one.keys);
        }
    }
}

#ifdef Q_OS_WIN   // curve_engine_faults.h refuses memory there only, and a file that is open cannot be renamed there
// Blocker 3 of the sol key on 774e3929: without a thread the sampler works on the thread of the window, and there an allocation that fails
// ends its work with an exception. Each of the first twelve allocations of a file is refused once, and then each third one, because each
// run opens up to five clips. The file is then written without keys. No private clip stays open, and the thread does not stay in the state
// in which the decoder may not write what clips share.
TEST(LookAssistSamplerProcess, ARefusedAllocationOfAFileGivesEverythingBack)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = dir.filePath(clipName(QStringLiteral("own"))), aside = path + QStringLiteral(".aside");
    ASSERT_TRUE(QFile::copy(tinyClip(), path));
    const auto isFree = [&] { return QFile::rename(path, aside) && QFile::rename(aside, path); };
    ASSERT_TRUE(isFree());
    {
        const PlayerClip open(path);
        ASSERT_FALSE(isFree());
    }
    const ReceiptSettings row = owedOn(path);
    const std::function<bool()> noLimit = [] { return false; };
    Sampler::FileSteps steps;
    steps.startThread = [](QThread &) {};
    int refusals = 0, unfinished = 0;
    bool refused = true;
    for (int nth = 1; refused; nth += nth < 12 ? 1 : 3)
    {
        ReceiptSettings file = row;
        bool finished = false, escaped = false;
        {
            const curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::OperatorNew, nth);
            try { finished = Sampler::finishForFile(file, path, noLimit, steps); }
            catch (const std::exception &) { escaped = true; }
            refused = refusal.refused();
        }
        const int readOnly = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(0);
        const bool closed = isFree();
        if (escaped || readOnly || !closed)
            std::printf("allocation %d: escaped=%d readOnly=%d closed=%d\n", nth, int(escaped), readOnly, int(closed));
        ASSERT_FALSE(escaped);
        ASSERT_EQ(0, readOnly);
        ASSERT_TRUE(closed);
        ASSERT_EQ(finished, !file.lookAssistKeyframes().isEmpty());
        if (!refused) ASSERT_TRUE(finished);
        refusals += refused;
        unfinished += !finished;
    }
    std::printf("%d refused allocations, %d of them end the work\n", refusals, unfinished);
    ASSERT_TRUE(unfinished > 10);
}

// The same, with every allocation, for the share of a worker that the calling thread does because the system has no thread for it.
TEST(LookAssistSamplerProcess, ARefusedAllocationOfAWorkersShareGivesTheFlagBack)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    const Sampler::Job job = clipJob(largeClip(), 4, 1);
    ReceiptSettings grade = job.receipt;
    const PlayerClip first(largeClip()), second(largeClip());
    for (const PlayerClip *open : {&first, &second})
    {
        ASSERT_TRUE(open->clip != nullptr);
        ReceiptApplier::applyToMlv(&grade, open->clip, open->proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    }
    struct Undo { ~Undo() { ReceiptApplier::setWorkerThreadMakerForTests(nullptr); } } undo;
    ReceiptApplier::setWorkerThreadMakerForTests([](std::function<void()>) -> std::thread {
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    });
    int nth = 1, ended = 0;
    for (bool refused = true; refused; ++nth)
    {
        LookAssistKeyframeCurve curve;
        bool sampled = false, threw = false;
        int workers = 0;
        {
            const std::vector<mlvObject_t *> others{second.clip};
            const curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::OperatorNew, nth);
            try
            {
                sampled = ReceiptApplier::sampleDynamicLookAssistCurve(
                    first.clip, first.proc, 0, 4, job.anchorKeyframe, job.wbBounds, job.downscaleFactor, 1, job.config, &curve, nullptr,
                    nullptr, others, &workers, nullptr, nullptr, &grade);
            }
            catch (const std::exception &) { threw = true; }
            refused = refusal.refused();
        }
        const int readOnly = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(0);
        if (readOnly) std::printf("allocation %d leaves the flag\n", nth);
        ASSERT_EQ(0, readOnly);
        if (!refused) ASSERT_TRUE(sampled && workers == 2);
        if (threw) ++ended;
    }
    std::printf("%d allocations, %d of them end the sampling\n", nth - 2, ended);
    ASSERT_TRUE(ended > 10);
}

// Adversary A3 on 78b7499e: with a worker, which is the usual case, the same failure left the worker's thread and ended the process. The
// refusal is made on that thread, by its first question for the time, which comes before its work. Each of the first six allocations is
// refused once, and then each fifth one. The last run is refused nothing, and it gives the curve.
TEST(LookAssistSamplerProcess, ARefusedAllocationOfTheWorkerLeavesAFileWithoutKeys)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = dir.filePath(clipName(QStringLiteral("own"))), aside = path + QStringLiteral(".aside");
    ASSERT_TRUE(QFile::copy(tinyClip(), path));
    const ReceiptSettings row = owedOn(path);
    const std::thread::id here = std::this_thread::get_id();
    int refusals = 0, unfinished = 0;
    bool refused = true;
    for (int nth = 1; refused; nth += nth < 6 ? 1 : 5)
    {
        std::optional<curve_engine_faults::MemoryRefusal> refusal;
        const std::function<bool()> noLimit = [&] {
            if (!refusal && std::this_thread::get_id() != here) refusal.emplace(curve_engine_faults::MemoryRefusal::OperatorNew, nth);
            return false;
        };
        ReceiptSettings file = row;
        bool finished = false, escaped = false;
        try { finished = Sampler::finishForFile(file, path, noLimit); }   // it has joined the worker when it returns
        catch (const std::exception &) { escaped = true; }
        ASSERT_TRUE(refusal.has_value());
        refused = refusal->refused();
        refusal.reset();
        const bool closed = QFile::rename(path, aside) && QFile::rename(aside, path);
        if (escaped || !closed) std::printf("allocation %d: escaped=%d closed=%d\n", nth, int(escaped), int(closed));
        ASSERT_FALSE(escaped);
        ASSERT_TRUE(closed);
        ASSERT_EQ(finished, !file.lookAssistKeyframes().isEmpty());
        if (!refused) ASSERT_TRUE(finished);
        refusals += refused;
        unfinished += !finished;
    }
    std::printf("%d refused allocations, %d of them end the work\n", refusals, unfinished);
    ASSERT_TRUE(unfinished > 6);
}

// The same for the threads that sample beside each other. Each allocation of the first of two is refused once. Today that is one, its
// buffer for a picture. The other one stops too, and there is no curve.
TEST(LookAssistSamplerProcess, ARefusedAllocationOfASamplingThreadGivesNoCurve)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    const Sampler::Job job = clipJob(largeClip(), 4, 1);
    ReceiptSettings grade = job.receipt;
    const PlayerClip first(largeClip()), second(largeClip());
    for (const PlayerClip *open : {&first, &second})
    {
        ASSERT_TRUE(open->clip != nullptr);
        ReceiptApplier::applyToMlv(&grade, open->clip, open->proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    }
    struct Undo { ~Undo() { ReceiptApplier::setWorkerThreadMakerForTests(nullptr); } } undo;
    int nth = 1, made = 0;
    bool refused = true;
    ReceiptApplier::setWorkerThreadMakerForTests([&](std::function<void()> work) {
        return std::thread([&refused, nth, refuses = made++ == 0, work = std::move(work)] {
            if (!refuses) return work();
            const curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::OperatorNew, nth);
            work();
            refused = refusal.refused();
        });
    });
    for (; refused; ++nth)
    {
        LookAssistKeyframeCurve curve;
        bool sampled = false, threw = false;
        int workers = 0;
        const std::vector<mlvObject_t *> others{second.clip};
        made = 0;
        try
        {
            sampled = ReceiptApplier::sampleDynamicLookAssistCurve(
                first.clip, first.proc, 0, 4, job.anchorKeyframe, job.wbBounds, job.downscaleFactor, 1, job.config, &curve, nullptr,
                nullptr, others, &workers, nullptr, nullptr, &grade);
        }
        catch (const std::exception &) { threw = true; }
        if (threw || sampled == refused) std::printf("allocation %d: threw=%d sampled=%d\n", nth, int(threw), int(sampled));
        ASSERT_FALSE(threw);
        ASSERT_EQ(0, llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(0));
        ASSERT_TRUE(made == 2 && workers == 2);
        ASSERT_EQ(!refused, sampled);
        ASSERT_EQ(!refused, !curve.isEmpty());
    }
    std::printf("%d refused allocations\n", nth - 2);
    ASSERT_TRUE(nth - 2 >= 1);
}

// Adversary A3 on d4976d62: an export that finishes the curve of its grade starts the same work on the thread of the window. An allocation
// refused there left the handler of the export. Now there is no curve, and the export goes on with the grade of the sliders.
TEST(LookAssistSamplerProcess, ARefusedAllocationOfAnExportLeavesTheGradeOfItsSliders)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const ReceiptSettings row = owedOn(tinyClip());
    const PlayerClip opened(tinyClip());
    ASSERT_TRUE(opened.clip != nullptr);
    int refusals = 0;
    for (const int nth : {1, 2, 3, 5, 8, 13})
    {
        ReceiptSettings job = row;
        bool finished = false, escaped = false, refused = false;
        {
            const curve_engine_faults::MemoryRefusal refusal(curve_engine_faults::MemoryRefusal::OperatorNew, nth);
            try { finished = Sampler::finishPendingCurve(job, opened.clip, tinyClip()); }
            catch (const std::exception &) { escaped = true; }
            refused = refusal.refused();
        }
        if (escaped) std::printf("allocation %d escaped\n", nth);
        ASSERT_FALSE(escaped);
        ASSERT_EQ(finished, !job.lookAssistKeyframes().isEmpty());
        ASSERT_TRUE(finished || job.pendingLookCurve().inputs);   // the curve is still owed
        refusals += refused && !finished;
    }
    ASSERT_TRUE(refusals >= 3);
}
#endif

// Adversary A1 and A4 on d4976d62: one of two sampling threads fails. The other one begins no read after that, wherever it is, and the
// sampler names the reason. Each thread is known by its number; the first one fails in its first question for the time.
TEST(LookAssistSamplerProcess, AFailedSamplingThreadStopsTheOtherAndNamesItsReason)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    static thread_local int number = -1;
    std::atomic<int> made{0};
    std::atomic<bool> failed{false};
    struct Undo { ~Undo() { ReceiptApplier::setWorkerThreadMakerForTests(nullptr); } } undo;
    ReceiptApplier::setWorkerThreadMakerForTests([&](std::function<void()> work) {
        return std::thread([&failed, mine = made++, work = std::move(work)] {
            number = mine;
            work();
            if (mine == 0) failed = true;
        });
    });

    Sampler::Job job = clipJob(largeClip(), 4, 1);
    ReceiptSettings grade = job.receipt;
    {
        const PlayerClip first(largeClip()), second(largeClip());
        for (const PlayerClip *open : {&first, &second})
        {
            ASSERT_TRUE(open->clip != nullptr);
            ReceiptApplier::applyToMlv(&grade, open->clip, open->proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
        }
        // The other thread has asked before its frame, before the render of it, or in the first read when the failure comes.
        for (const int moment : {1, 2, 3})
        {
            std::atomic<int> asked{0}, after{0};
            const auto wait = [](const auto &reached) {
                for (int ms = 0; !reached() && ms < 60000; ++ms) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            };
            const std::function<bool()> question = [&] {
                if (number == 0)
                {
                    wait([&] { return asked >= moment; });
                    throw std::bad_alloc();
                }
                if (number != 1) return false;
                const int now = ++asked;
                if (now > moment) ++after;
                if (now == moment) wait([&] { return failed.load(); });
                return false;
            };
            made = 0;
            failed = false;
            LookAssistKeyframeCurve curve;
            const std::vector<mlvObject_t *> others{second.clip};
            bool threw = false;
            const bool sampled = ReceiptApplier::sampleDynamicLookAssistCurve(
                first.clip, first.proc, 0, 4, job.anchorKeyframe, job.wbBounds, job.downscaleFactor, 1, job.config, &curve, question,
                nullptr, others, nullptr, nullptr, nullptr, &grade, &threw);
            if (after) std::printf("moment %d: %d questions after the failure\n", moment, int(after));
            ASSERT_TRUE(failed && asked >= moment);
            ASSERT_TRUE(!sampled && curve.isEmpty());
            ASSERT_EQ(0, int(after));
            ASSERT_TRUE(threw);
            // Adversary A3 on feb440d1: a later call that has no thread does not repeat that.
            ReceiptApplier::sampleDynamicLookAssistCurve(nullptr, nullptr, 0, 4, job.anchorKeyframe, job.wbBounds, job.downscaleFactor, 1,
                                                         job.config, &curve, nullptr, nullptr, {}, nullptr, nullptr, nullptr, nullptr, &threw);
            ASSERT_FALSE(threw);
        }
    }

    made = 0;
    job.workerCount = 2;
    job.expired = [] {
        if (number == 0) throw std::bad_alloc();
        return false;
    };
    Sampler::Result answer;
    Sampler sampler;
    sampler.start(job, nullptr, [&answer](const Sampler::Result &result) { answer = result; });
    ASSERT_TRUE(sampler.waitForIdle(120000));
    ASSERT_EQ(2, int(made));
    ASSERT_TRUE(!answer.success && !answer.cancelled && answer.curve.isEmpty());
    ASSERT_EQ(std::string("no_memory"), answer.fallback.toStdString());
}

// What the window gets then: a failed sample through its event queue, as any other. The answer needs memory too. It is tried again, and
// without memory for two seconds there is none and the request is no longer in flight. The worker takes the next request either way.
TEST(LookAssistSamplerProcess, AnExceptionInTheWorkerIsAnsweredAsAFailedSample)
{
    // Adversary A1 on feb440d1: the tries were counted and not timed, so a slow refusal let them go on for longer. Here on a clock that
    // only the tries and the waits move: the time that a refused try takes, the time from which there is memory again, and the wait that
    // another task ends. Each answer that a try before the two seconds can give is given, and no try begins after them.
    using std::chrono::milliseconds;
    int cases = 0;
    for (const int takes : {6, 0, 1, 50, 99, 100, 101, 150, 700, 1899, 1900, 1901, 1999, 2000, 2001, 5000})
    {
        for (int back = 0; back <= 2200; back += 25)
        {
            for (const int ends : {0, 1, 7, 1000000})   // the number of the wait that is ended early
            {
                std::chrono::steady_clock::time_point clock{};
                const auto passed = [&clock] { return int(std::chrono::duration_cast<milliseconds>(clock.time_since_epoch()).count()); };
                int last = -1, waits = 0;
                const bool answered = Sampler::triedForTwoSeconds(
                    [&] {
                        last = passed();
                        if (last >= back) return;
                        clock += milliseconds(takes);
                        throw std::bad_alloc();
                    },
                    [&clock] { return clock; },
                    [&](milliseconds time) {
                        if (waits++ == ends) return true;
                        clock += time;
                        return false;
                    });
                const int step = takes + 100, needed = (back + step - 1) / step;   // the refused tries before the first one with memory
                const bool expected = needed * step < 2000 && needed <= ends;
                if (last >= 2000 || answered != expected)
                    std::printf("takes %d, back %d, ends %d: answered=%d, last try at %d ms\n", takes, back, ends, int(answered), last);
                ASSERT_TRUE(last < 2000);
                ASSERT_EQ(expected, answered);
                ++cases;
            }
        }
    }
    std::printf("%d cases on a clock of their own\n", cases);

    // A delivery copies the callback on the thread of the worker. There is no memory for the next refusals of them.
    struct Keep
    {
        const std::thread::id here = std::this_thread::get_id();
        std::atomic<int> &refusals;
        int &deliveries;
        Sampler::Result &answer;
        Keep(std::atomic<int> &refusals, int &deliveries, Sampler::Result &answer)
            : refusals(refusals), deliveries(deliveries), answer(answer) {}
        Keep(const Keep &other) : here(other.here), refusals(other.refusals), deliveries(other.deliveries), answer(other.answer)
        {
            if (std::this_thread::get_id() != here && refusals > 0 && refusals-- > 0) throw std::bad_alloc();
        }
        void operator()(const Sampler::Result &result) const { ++deliveries; answer = result; }
    };
    const QString gone = tinyClip() + QStringLiteral(".gone");
    QObject window;
    for (QObject *receiver : {static_cast<QObject *>(nullptr), &window})
    {
        for (const int times : {0, 1, 4, 1000000})   // the last one: for as long as it is tried
        {
            const bool answered = times < 1000000;
            std::atomic<int> refusals{times};
            int deliveries = 0;
            Sampler::Result answer;
            const Keep keep(refusals, deliveries, answer);
            Sampler sampler;   // joins its worker before what that worker uses goes away
            const uint64_t failed = sampler.start(
                clipJob(gone, 1, 1), receiver, keep, nullptr,
                [](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) -> Sampler::IsolatedOutcome {
                    throw std::bad_alloc();
                });
            ASSERT_TRUE(sampler.waitForIdle(60000));
            ASSERT_EQ(uint64_t(2), sampler.activity());   // one task began, and it ended
            if (receiver)
            {
                ASSERT_EQ(0, deliveries);
                ASSERT_EQ(answered, sampler.isSamplingInFlight());
                QCoreApplication::sendPostedEvents(receiver, QEvent::MetaCall);
            }
            ASSERT_EQ(int(answered), deliveries);
            ASSERT_FALSE(sampler.isSamplingInFlight());
            if (answered)
            {
                ASSERT_TRUE(answer.generation == failed && !answer.success && !answer.cancelled && answer.curve.isEmpty());
                ASSERT_EQ(std::string("no_memory"), answer.fallback.toStdString());
            }

            refusals = 0;
            deliveries = 0;
            sampler.start(clipJob(gone, 1, 1), receiver, keep, nullptr,
                          [](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
                              return Sampler::IsolatedOutcome{LookAssistKeyframeCurve{}, QStringLiteral("test")};
                          });
            ASSERT_TRUE(sampler.waitForIdle(60000));
            if (receiver) QCoreApplication::sendPostedEvents(receiver, QEvent::MetaCall);
            ASSERT_EQ(1, deliveries);
            ASSERT_EQ(std::string("test"), answer.fallback.toStdString());
        }
    }
}

// Adversary A3 on 5426ff99: a frame too dark to meter leaves the export with a curve of one key. The background keeps that key too,
// and still calls it unmeasured. A child gives no such curve, so the player samples it.
TEST(LookAssistSamplerProcess, AnUnmeasuredOneKeyCurveIsKeptAsInTheExport)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, tinyClip(), [](int frame, int) { return frame ? 0.02 : 1.0; });
    ASSERT_FALSE(path.isEmpty());
    ASSERT_EQ(1, lastFrameOf(path));
    Sampler::Job job = clipJob(path, 1, 1);
    job.solverStart = true;
    job.receipt.setRawFixesEnabled(false);
    job.config.maxExposureExcursion = 0;   // so every curve of this job is the anchor
    job.config.maxMiredExcursion = 0;
    job.config.maxTintExcursion = 0;
    const PlayerClip solver(path);
    ASSERT_TRUE(solver.clip != nullptr);
    ReceiptSettings grade = job.receipt;
    ReceiptApplier::applyToMlv(&grade, solver.clip, solver.proc, nullptr, ReceiptApplier::DualIsoSelection::ImportedReceipt);
    processingSetWhiteBalance(solver.proc, job.anchorKeyframe.temperature, 0.0);
    job.solverRaw = ReceiptApplier::rawState(solver.clip, solver.proc);

    // The exposure at which the dark frame reads 1 of 255 or less, but not nothing.
    LookAssistKeyframeCurve exported;
    bool measured = true, found = false;
    for (int exposure = kLookAssistExposureMin; exposure <= kLookAssistExposureMax && !found; exposure += 20)
    {
        job.anchorKeyframe.exposure = exposure;
        found = ReceiptApplier::sampleDynamicLookAssistCurve(
                    solver.clip, solver.proc, 0, 1, job.anchorKeyframe, job.wbBounds, job.downscaleFactor, 1, job.config, &exported,
                    nullptr, nullptr, {}, nullptr, nullptr, &measured, &grade)
            && !measured;
    }
    std::printf("exposure %d, the export's curve: %s\n", job.anchorKeyframe.exposure, exported.serialize().toStdString().c_str());
    ASSERT_TRUE(found);
    ASSERT_EQ(size_t(1), exported.keyframes.size());
    for (const Arm &arm : {runArm(job, {}), runArm(job, childFor(path))})
    {
        ASSERT_TRUE(arm.result.success);
        ASSERT_EQ(exported.serialize().toStdString(), arm.result.curve.serialize().toStdString());
        ASSERT_FALSE(arm.result.allSamplesMeasured || arm.result.sampledInChild);
    }
}

// The controls of R2: on this clip, cut and receipt each of the two differences does give another curve, so the equality above
// would show it.
TEST(LookAssistSamplerProcess, AnotherDownscaleOrAnEarlyGradationCurveGivesAnotherCurve)
{
    if (!QFile::exists(largeClip())) SKIP_TEST("the large clip fixture is not available");
    const QTemporaryDir dir;
    const QString path = manualLensClip(dir, largeClip(), dusk);
    ASSERT_FALSE(path.isEmpty());
    constexpr int last = duskLast;
    ReceiptSettings bent = ungraded(last);
    bent.setGradationCurve(QString::fromLatin1(bentCurve));
    Solve deferred(path, bent, CurveSampling::Deferred);
    ASSERT_TRUE(deferred.ok && deferred.decision.curveDeferred);
    const std::string expected = deferred.curveOfThisClip(last);
    std::printf("solver's state      : %s\n", expected.c_str());
    Sampler::Job job = deferred.job(path, last, 4);
    ASSERT_EQ(expected, runArm(job, {}).result.curve.serialize().toStdString());

    Sampler::Job coarse = job;
    coarse.downscaleFactor = guiDownscale(deferred.open.clip);
    ASSERT_TRUE(coarse.downscaleFactor != job.downscaleFactor);
    const std::string coarseCurve = runArm(coarse, {}).result.curve.serialize().toStdString();
    std::printf("the player's scale  : %s\n", coarseCurve.c_str());
    ASSERT_TRUE(!coarseCurve.empty() && coarseCurve != expected);

    Sampler::Job graded = job;
    graded.solverStart = false;   // pushes the sliders and the gradation curve first, as for a grade on screen
    const std::string gradedCurve = runArm(graded, {}).result.curve.serialize().toStdString();
    std::printf("the grade pushed    : %s\n", gradedCurve.c_str());
    ASSERT_TRUE(!gradedCurve.empty() && gradedCurve != expected);

    // The gradation curve alone, on the solver's own clip.
    ReceiptSettings curveOnly;
    curveOnly.setGradationCurve(deferred.grade.gradationCurve());
    ASSERT_TRUE(ReceiptApplier::applyLookAssistGradeToProcessing(&curveOnly, deferred.open.proc));
    const std::string bentOnly = deferred.curveOfThisClip(last);
    std::printf("gradation curve only: %s\n", bentOnly.c_str());
    ASSERT_TRUE(bentOnly != expected);
}

// A finished sampler whose result still waits in the event queue is in flight for the player, but it no longer runs.
TEST(LookAssistSamplerProcess, ActivityIsTheWorkerRunningNotTheResultWaiting)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    QObject receiver;
    Sampler sampler;
    int deliveries = 0;
    ASSERT_EQ(uint64_t(0), sampler.activity());
    uint64_t during = 0;
    sampler.start(clipJob(path, 2, 1), &receiver, [&](const Sampler::Result &) { ++deliveries; }, nullptr,
                  [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
                      during = sampler.activity();
                      return Sampler::IsolatedOutcome{LookAssistKeyframeCurve{}, QStringLiteral("test")};
                  });
    ASSERT_TRUE(sampler.waitForIdle(60000));
    ASSERT_EQ(uint64_t(1), during % 2);
    ASSERT_EQ(0, deliveries);
    ASSERT_TRUE(sampler.isSamplingInFlight());
    ASSERT_EQ(uint64_t(0), sampler.activity() % 2);
    ASSERT_TRUE(sampler.activity() > during);
    QCoreApplication::sendPostedEvents(&receiver, QEvent::MetaCall);
    ASSERT_EQ(1, deliveries);
}

// Exact equality, with the progress and the record too.
TEST(LookAssistSamplerProcess, ChildCurveEqualsTheInProcessCurve)
{
    const QString path = largeClip();
    if (!QFile::exists(path)) SKIP_TEST("the large clip fixture is not available");
    ASSERT_TRUE(lastFrameOf(path) >= 6);
    Sampler::Job job = clipJob(path, 6, 1);
    job.receipt.setDualIso(DISO_20BIT);   // the full blend, as the player plays it
    const Arm here = runArm(job, {});
    const Arm child = runArm(job, childFor(path));
    ASSERT_TRUE(here.result.success && child.result.success);
    ASSERT_TRUE(here.result.allSamplesMeasured && child.result.allSamplesMeasured);
    ASSERT_TRUE(here.result.workersStarted > 0 && child.result.workersStarted == here.result.workersStarted);
    ASSERT_TRUE(here.result.workersSampled > 0 && child.result.workersSampled == here.result.workersSampled);
    ASSERT_EQ(1, here.deliveries);
    ASSERT_EQ(1, child.deliveries);
    ASSERT_EQ(size_t(0), here.childPids.size());
    ASSERT_EQ(size_t(1), child.childPids.size());
    ASSERT_TRUE(child.childrenGone());
    ASSERT_TRUE(child.result.sampledInChild && !here.result.sampledInChild);
    ASSERT_TRUE(here.result.curve.isDynamic());   // a moving curve, not two copies of the anchor
    ASSERT_EQ(here.result.curve.serialize().toStdString(), child.result.curve.serialize().toStdString());
    ASSERT_TRUE(here.result.curve.keyframes == child.result.curve.keyframes);
    ASSERT_EQ(here.result.allSamplesMeasured, child.result.allSamplesMeasured);
    ASSERT_TRUE(here.progress == child.progress);  // "Keyframing Look (n/m)" counts the same
    ASSERT_TRUE(child.progress.size() > 1);
    // The records differ in mode and time only.
    const auto digest = [](const Arm &arm) { return arm.result.recordFields().section(QStringLiteral("curve_sha256="), 1); };
    ASSERT_EQ(64, static_cast<int>(digest(child).size()));
    ASSERT_EQ(digest(here).toStdString(), digest(child).toStdString());
    ASSERT_TRUE(child.result.recordFields().startsWith(QStringLiteral("mode=child fallback=none elapsed_ms=")));
}

// The player's usual count. The child's reply is refused unless it opened all four private clips.
TEST(LookAssistSamplerProcess, AChildWithFourWorkerClipsIsAccepted)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Arm child = runArm(clipJob(path, 2, 4), childFor(path));
    ASSERT_EQ(std::string("none"), child.result.fallback.toStdString());
    ASSERT_TRUE(child.result.success && child.result.sampledInChild);
    ASSERT_EQ(size_t(1), child.childPids.size());
}

// PR 1168 + PR 1089: the one measured fact. The gate and the log both read it from the delivered result, so a RAW state that did
// not match the screen at launch takes it away in both arms, while the curve stays usable for manual editing.
TEST(LookAssistSamplerProcess, MeasuredFactNeedsTheRawStateOfTheScreenInBothArms)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    for (const bool matches : {true, false})
    {
        Sampler::Job job = clipJob(path, 2, 1);
        job.rawStateMatches = matches;
        const Arm here = runArm(job, {});
        const Arm child = runArm(job, childFor(path));
        ASSERT_TRUE(child.result.sampledInChild && !here.result.sampledInChild);
        for (const Arm *arm : {&here, &child})
        {
            ASSERT_TRUE(arm->result.success && !arm->result.curve.isEmpty());
            ASSERT_TRUE(arm->result.workersSampled > 0);
            ASSERT_EQ(matches, arm->result.allSamplesMeasured);
        }
    }
    // A sample that failed is never measured, whatever its parts said.
    Sampler::Job missing = clipJob(path + QStringLiteral(".missing"), 2, 1);
    const Arm failed = runArm(missing, {});
    ASSERT_FALSE(failed.result.success || failed.result.allSamplesMeasured);
}

TEST(LookAssistSamplerProcess, ChildOutcomeRequiresVerifiedMeasurementCounts)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    ASSERT_TRUE(reference.result.success && reference.result.allSamplesMeasured && reference.result.workersSampled > 0);

    // Incomplete or impossible child outcome must fall back instead of publishing sampledInChild=true.
    const auto runChild = [&](const Sampler::Job &targetJob, int started, int sampled, bool measured) {
        return runArm(targetJob, [=](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
            return Sampler::IsolatedOutcome{reference.result.curve, QString(), started, sampled, measured};
        });
    };
    for (const auto &bad : {
             runChild(job, 0, 0, false),
             runChild(job, 1, 0, true),
             runChild(job, 1, 1, false),
             runChild(job, 0, 1, true),
             runChild(job, 2, 2, true),
             runChild(job, 2, 1, true),
             runChild(job, 1, 2, true)})
    {
        ASSERT_FALSE(bad.result.sampledInChild);
        ASSERT_EQ(std::string("incomplete_child_measurement"), bad.result.fallback.toStdString());
        ASSERT_TRUE(bad.result.success && bad.result.allSamplesMeasured && bad.result.workersSampled > 0);
    }

    // A2 of the review of dcf2bd72: the sampler checks the exposure bound of a child's curve too (200 from the anchor's 0).
    for (int exposure : {-201, -200, 200, 201})
    {
        auto curve = reference.result.curve;
        curve.keyframes.back().exposure = exposure;
        const Arm arm = runArm(job, [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
            return Sampler::IsolatedOutcome{curve, QString(), 1, 1, true};
        });
        ASSERT_EQ(qAbs(exposure) == 200, arm.result.sampledInChild);
    }

    // Valid child outcome within workerCount=1 preserves measurement counts and explicit sourceIdentityMatched.
    const Arm verified1 = runChild(job, 1, 1, true);
    ASSERT_TRUE(verified1.result.success && verified1.result.sampledInChild);
    ASSERT_EQ(1, verified1.result.workersStarted);
    ASSERT_EQ(1, verified1.result.workersSampled);
    ASSERT_TRUE(verified1.result.allSamplesMeasured);
    ASSERT_FALSE(verified1.result.sourceIdentityMatched);

    Sampler::Job stampedJob = job;
    stampedJob.expectedSourceStamp = QByteArrayLiteral("dummy-stamp");
    const Arm unverifiedSource = runArm(stampedJob, [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
        return Sampler::IsolatedOutcome{reference.result.curve, QString(), 1, 1, true, false};
    });
    ASSERT_TRUE(unverifiedSource.result.sampledInChild);
    ASSERT_FALSE(unverifiedSource.result.sourceIdentityMatched);
    const Arm verifiedSource = runArm(stampedJob, [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
        return Sampler::IsolatedOutcome{reference.result.curve, QString(), 1, 1, true, true};
    });
    ASSERT_TRUE(verifiedSource.result.sampledInChild);
    ASSERT_TRUE(verifiedSource.result.sourceIdentityMatched);

    // A 3-frame cut runs serially (sampleFrames.size() < 4), so 2/2 must be rejected even with workerCount=2.
    const Sampler::Job shortTwoWorkerJob = clipJob(path, 2, 2);
    const Arm badShortTwo = runChild(shortTwoWorkerJob, 2, 2, true);
    ASSERT_FALSE(badShortTwo.result.sampledInChild);
    ASSERT_EQ(std::string("incomplete_child_measurement"), badShortTwo.result.fallback.toStdString());
    const Arm validShortTwo = runChild(shortTwoWorkerJob, 1, 1, true);
    ASSERT_TRUE(validShortTwo.result.success && validShortTwo.result.sampledInChild);
    ASSERT_EQ(1, validShortTwo.result.workersStarted);
    ASSERT_EQ(1, validShortTwo.result.workersSampled);
    ASSERT_TRUE(validShortTwo.result.allSamplesMeasured);

    // Valid multi-worker outcome on a cut with >= 4 samples succeeds; exceeding bounds or dark-frame cap fails closed.
    const QString longPath = largeClip();
    if (!QFile::exists(longPath)) SKIP_TEST("the large clip fixture is not available");
    Sampler::Job twoWorkerJob = clipJob(longPath, 6, 2);
    twoWorkerJob.receipt.setDualIso(DISO_20BIT);
    const Arm longRef = runArm(twoWorkerJob, {});
    ASSERT_TRUE(longRef.result.success && longRef.progress.size() >= 4);
    const auto runLongChild = [&](const Sampler::Job &targetJob, int started, int sampled, bool measured) {
        return runArm(targetJob, [=](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
            return Sampler::IsolatedOutcome{longRef.result.curve, QString(), started, sampled, measured};
        });
    };
    const Arm verified2 = runLongChild(twoWorkerJob, 2, 2, true);
    ASSERT_TRUE(verified2.result.success && verified2.result.sampledInChild);
    ASSERT_EQ(2, verified2.result.workersStarted);
    ASSERT_EQ(2, verified2.result.workersSampled);
    ASSERT_TRUE(verified2.result.allSamplesMeasured);
    for (const auto &bad : {runLongChild(twoWorkerJob, 3, 2, true), runLongChild(twoWorkerJob, 2, 3, true)})
    {
        ASSERT_FALSE(bad.result.sampledInChild);
        ASSERT_EQ(std::string("incomplete_child_measurement"), bad.result.fallback.toStdString());
    }
    Sampler::Job darkJob = twoWorkerJob;
    darkJob.receipt.setDarkFrameEnabled(1);
    const Arm badDarkCount = runLongChild(darkJob, 2, 2, true);
    ASSERT_FALSE(badDarkCount.result.sampledInChild);
    ASSERT_EQ(std::string("incomplete_child_measurement"), badDarkCount.result.fallback.toStdString());
}

TEST(LookAssistSamplerProcess, DecoderOutputDoesNotReachTheReply)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Arm arm = runArm(clipJob(path, 2, 1), childFor(path), "noisy");
    ASSERT_EQ(std::string("none"), arm.result.fallback.toStdString());
    ASSERT_TRUE(arm.result.success && arm.result.sampledInChild);
}

TEST(LookAssistSamplerProcess, EachFailedChildFallsBackExactlyOnce)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    ASSERT_TRUE(reference.result.success);

    Process::Options missing;
    missing.program = QDir::tempPath() + QStringLiteral("/no such sampler.exe");
    assertFellBackOnce(runArm(job, childFor(path, missing)), reference, "launch_failed", 0);
    assertFellBackOnce(runArm(job, childFor(path), "garbage"), reference, "bad_reply", 1);
    assertFellBackOnce(runArm(job, childFor(path), "nothing"), reference, "bad_reply", 1);
    assertFellBackOnce(runArm(job, childFor(path), "exit"), reference, "child_exit_3", 1);
    assertFellBackOnce(runArm(job, childFor(path), "crash"), reference, "child_crashed", 1);
    // Clips the child does not take start none.
    assertFellBackOnce(runArm(job, childWithStamp(path, QByteArray())), reference, "no_open_stamp", 0);
    Sampler::Job unclean = job;
    unclean.clipPath = QFileInfo(path).path() + QStringLiteral("/./") + QFileInfo(path).fileName();
    assertFellBackOnce(runArm(unclean, childFor(path)), reference, "unsupported_clip", 0);
    Sampler::Job refused = job;
    refused.config.sampleIntervalSeconds = 0.05;   // below what the request carries; it samples the same two frames
    assertFellBackOnce(runArm(refused, childFor(path)), reference, "request_rejected", 0);
}

// A stream that is complete in itself, with a valid and fully measured reply, and a total that is not the one of the schedule: one
// sample, where the player asked for the cut 0 to 2. The same child with its own records is taken, so nothing but the total is wrong.
TEST(LookAssistSamplerProcess, AReplyWithAnotherTotalThanTheScheduleIsRefused)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    ASSERT_TRUE(reference.result.success);
    ASSERT_TRUE(!reference.progress.empty() && reference.progress.back().second > 1);

    const Arm honest = runArm(job, childFor(path), "own total");
    ASSERT_EQ(std::string("none"), honest.result.fallback.toStdString());
    ASSERT_TRUE(honest.result.success && honest.result.sampledInChild);
    ASSERT_TRUE(honest.progress == reference.progress);
    ASSERT_TRUE(honest.result.curve.keyframes == reference.result.curve.keyframes);

    const Arm lying = runArm(job, childFor(path), "one of one");
    assertFellBackOnce(lying, reference, "bad_reply", 1, 1);
    ASSERT_TRUE(lying.progress.front() == std::make_pair(1, 1));
}

TEST(LookAssistSamplerProcess, AChangedClipFallsBackExactlyOnce)
{
    const QString fixture = tinyClip();
    if (!QFile::exists(fixture)) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("shot"))));
    ASSERT_TRUE(QFile::copy(fixture, path));
    ASSERT_TRUE(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner));
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});

    // Nothing can write it while the child samples it.
    const QByteArray before = Source::stamp(path);
    const Arm held = runArm(job, childFor(path), "written");
    ASSERT_EQ(std::string("none"), held.result.fallback.toStdString());
    ASSERT_TRUE(held.result.success && held.result.sampledInChild);
    ASSERT_TRUE(Source::stamp(path) == before);
    // Not the clip the player opened: no child.
    const auto stale = childFor(path);
    ASSERT_TRUE(writeFile(path, "x", QIODevice::Append));
    assertFellBackOnce(runArm(job, stale), reference, "clip_changed", 0);
}

/* A writer that mapped the clip before can store into it with no trace in the size or the write time (measured in
 * VisualCaptureSourceGuard.h). Here the frame rate is doubled that way after the player opened the clip. */
TEST(LookAssistSamplerProcess, AClipThatAnotherProgramCanWriteStartsNoChild)
{
    const QString fixture = tinyClip();
    if (!QFile::exists(fixture)) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("shot"))));
    ASSERT_TRUE(QFile::copy(fixture, path));
    ASSERT_TRUE(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner));
    const Sampler::Job job = clipJob(path, 2, 1);

    struct Writer
    {
        uchar *view = nullptr;
        explicit Writer(const QString &name)
        {
            const HANDLE file = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ | GENERIC_WRITE,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            const HANDLE section = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 0, nullptr);
            if (section) view = static_cast<uchar *>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
            if (section) CloseHandle(section);
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        }
        ~Writer() { if (view) UnmapViewOfFile(view); }
    } writer(path);
    ASSERT_TRUE(writer.view != nullptr);
    const auto open = childFor(path);                 // the player opens the clip ...
    const QByteArray stamp = Source::stamp(path);
    constexpr int fpsAt = 44;                         // MLVI.sourceFpsNom
    quint32 fps = qFromLittleEndian<quint32>(writer.view + fpsAt);
    ASSERT_TRUE(fps > 0);
    qToLittleEndian<quint32>(fps * 2, writer.view + fpsAt);   // ... and then it changes
    ASSERT_TRUE(Source::stamp(path) == stamp);

    const Arm reference = runArm(job, {});
    assertFellBackOnce(runArm(job, open), reference, "clip_in_use", 0);
}

namespace {

struct Junction
{
    const QString name;
    Junction(const QString &link, const QString &folder) : name(QDir::toNativeSeparators(link))
    {
        QProcess mklink;
        mklink.setProgram(QStringLiteral("cmd.exe"));
        mklink.setNativeArguments(QStringLiteral("/c mklink /J \"%1\" \"%2\"").arg(name, QDir::toNativeSeparators(folder)));
        mklink.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
        mklink.start();
        mklink.waitForFinished(20000);
    }
    ~Junction() { RemoveDirectoryW(reinterpret_cast<LPCWSTR>(name.utf16())); }   // the link only, not what it leads to
};

} // namespace

/* The child opens the clip by name. Where a folder on the way is a junction, that name can lead to another clip for a moment
 * and back again, and no check by handle or by stamp sees it. Such a clip is sampled in the player. */
TEST(LookAssistSamplerProcess, AClipReachedThroughAJunctionStartsNoChild)
{
    const QString fixture = tinyClip();
    if (!QFile::exists(fixture)) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid() && QDir(dir.path()).mkdir(QStringLiteral("real")));
    const QString target = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("real/shot"))));
    ASSERT_TRUE(QFile::copy(fixture, target));
    const Junction junction(dir.filePath(QStringLiteral("link")), dir.filePath(QStringLiteral("real")));
    const QString path = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("link/shot"))));
    ASSERT_TRUE(QFile::exists(path));

    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    // The clip-open stamp is the file's own, whichever name it was opened by.
    assertFellBackOnce(runArm(job, childWithStamp(path, Source::stamp(target))), reference, "unsupported_clip", 0);
    ASSERT_TRUE(Source::stamp(path).isEmpty());   // the child refuses the name too
}

// For any other name, the held clip keeps it: no folder above it can be renamed until the child is gone.
TEST(LookAssistSamplerProcess, AHeldClipKeepsItsName)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid() && QDir(dir.path()).mkpath(QStringLiteral("a/b")));
    const QString path = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("a/b/shot"))));
    ASSERT_TRUE(writeFile(path, "clip", QIODevice::WriteOnly));
    const auto renamed = [&dir](const QString &from, const QString &to) {
        return MoveFileExW(reinterpret_cast<LPCWSTR>(dir.filePath(from).utf16()),
                           reinterpret_cast<LPCWSTR>(dir.filePath(to).utf16()), 0) != 0;
    };
    {
        const Source::Hold hold(path, Source::stamp(path));
        ASSERT_TRUE(hold.direct() && hold.isTheOpenClip() && hold.held());
        ASSERT_FALSE(renamed(clipName(QStringLiteral("a/b/shot")), clipName(QStringLiteral("a/b/other"))));
        ASSERT_FALSE(renamed(QStringLiteral("a/b"), QStringLiteral("a/c")));
        ASSERT_FALSE(renamed(QStringLiteral("a"), QStringLiteral("z")));
        ASSERT_TRUE(hold.unchanged());
    }
    ASSERT_TRUE(renamed(QStringLiteral("a/b"), QStringLiteral("a/c")));
    ASSERT_TRUE(renamed(QStringLiteral("a"), QStringLiteral("z")));
}

/* A folder on the way to the clip can lead to a network share although the drive is a local one. The clip-open stamp names
 * the volume the clip was opened on, so such a clip is refused before its name is looked up, which could block for long. */
TEST(LookAssistSamplerProcess, AClipOnAnotherVolumeThanItsDriveIsRefusedByItsStamp)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const QByteArray stamp = Source::stamp(path);
    const int colon = stamp.indexOf(':');
    ASSERT_TRUE(colon > 0);
    const QByteArray elsewhere = QByteArray::number(stamp.left(colon).toULongLong() ^ 1) + stamp.mid(colon);
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    assertFellBackOnce(runArm(job, childWithStamp(path, elsewhere)), reference, "unsupported_clip", 0);
}

// ---- The other files that the child's decoder opens by name

namespace {

// A clip of this test's own in dir, with write access.
QString copiedClip(const QTemporaryDir &dir)
{
    const QString path = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("shot"))));
    ASSERT_TRUE(QFile::copy(tinyClip(), path));
    ASSERT_TRUE(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner));
    return path;
}

struct ScopedCurrentDir
{
    const QString before = QDir::currentPath();
    explicit ScopedCurrentDir(const QString &dir) { QDir::setCurrent(dir); }
    ~ScopedCurrentDir() { QDir::setCurrent(before); }
};

} // namespace

/* The .MAPP next to a clip says where its frames are. Here it is replaced after the player opened the clip, so that every
 * frame leads to the picture of frame 0. Until then a child is accepted with the .MAPP and without it. */
TEST(LookAssistSamplerProcess, AnIndexFileReplacedAfterTheOpenIsRefused)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = copiedClip(dir);
    const Sampler::Job job = clipJob(path, 2, 1);
    const QByteArray walked = [&] { const PlayerClip open(path); return Sampler::clipIndex(open.clip); }();
    {
        int error = 0;
        char message[256] = {0};
        mlvObject_t *writes = initMlvObjectWithClip(path.toLatin1().data(), MLV_OPEN_MAPP, &error, message);
        ASSERT_TRUE(writes && !error);
        freeMlvObject(writes);
    }
    QFile index(path.chopped(4) + QStringLiteral(".MAPP"));
    ASSERT_TRUE(index.open(QIODevice::ReadWrite));
    const PlayerClip open(path);
    ASSERT_TRUE(Sampler::clipIndex(open.clip) == walked);   // the same clip, wherever its index came from
    const auto child = Process::childSampler(open.clip, Source::stamp(path), sampleXml);
    const Arm same = runArm(job, child);
    ASSERT_EQ(std::string("none"), same.result.fallback.toStdString());
    ASSERT_TRUE(same.result.sampledInChild);

    const auto entry = [&](uint32_t f) {
        return QByteArray(reinterpret_cast<const char *>(open.clip->video_index + f), int(sizeof(frame_index_t)));
    };
    QByteArray bytes = index.readAll();
    for (uint32_t f = 1; f < open.clip->frames; ++f)
    {
        const int at = int(bytes.indexOf(entry(f)));
        ASSERT_TRUE(at > 0);
        frame_index_t frame = open.clip->video_index[f];
        const frame_index_t &first = open.clip->video_index[0];
        frame.chunk_num = first.chunk_num;
        frame.frame_size = first.frame_size;
        frame.frame_offset = first.frame_offset;
        frame.block_offset = first.block_offset;
        bytes.replace(at, int(sizeof(frame)), reinterpret_cast<const char *>(&frame), int(sizeof(frame)));
    }
    ASSERT_TRUE(index.seek(0) && index.write(bytes) == bytes.size());
    index.close();
    // The child is refused, and the player's own sampler reads the same replaced index: it gives no curve either.
    Sampler::Job bound = job;
    bound.openClip = std::make_shared<const Sampler::ClipCopy>(*open.clip);
    const Arm refused = runArm(bound, child);
    ASSERT_EQ(1, refused.deliveries);
    ASSERT_EQ(std::string("clip_changed"), refused.result.fallback.toStdString());
    ASSERT_EQ(size_t(1), refused.childPids.size());
    ASSERT_TRUE(refused.childrenGone());
    for (const Arm &arm : {refused, runArm(bound, {})})
    {
        ASSERT_EQ(1, arm.deliveries);
        ASSERT_FALSE(arm.result.success || arm.result.cancelled || arm.result.allSamplesMeasured);
        ASSERT_TRUE(arm.result.curve.isEmpty());
        ASSERT_EQ(0, arm.result.workersSampled);   // refused before a frame was sampled
        ASSERT_FALSE(arm.result.sampledInChild || arm.result.sourceIdentityMatched);
        ASSERT_TRUE(arm.result.recordFields().startsWith(QStringLiteral("mode=inprocess fallback=clip_changed elapsed_ms=")));
    }
    // A sampler made for another open of the clip, or for another file, starts no child for this job.
    {
        const PlayerClip later(path);
        ASSERT_FALSE(Sampler::clipIndex(later.clip) == walked);
        Sampler::Job stamped = job;
        stamped.expectedSourceStamp = QByteArrayLiteral("another file");
        for (const Arm &arm : {runArm(bound, Process::childSampler(later.clip, Source::stamp(path), sampleXml)),
                               runArm(stamped, child)})
        {
            ASSERT_EQ(1, arm.deliveries);
            ASSERT_EQ(std::string("clip_changed"), arm.result.fallback.toStdString());
            ASSERT_EQ(size_t(0), arm.childPids.size());
            ASSERT_FALSE(arm.result.success || arm.result.allSamplesMeasured || arm.result.sourceIdentityMatched);
            ASSERT_TRUE(arm.result.curve.isEmpty());
        }
    }
    // Without the replacement the same job is sampled here and is measured.
    ASSERT_TRUE(index.remove());
    const Arm restored = runArm(bound, {});
    ASSERT_TRUE(restored.result.success && restored.result.allSamplesMeasured);
    ASSERT_TRUE(restored.result.curve.keyframes == same.result.curve.keyframes);
}

// A segment that another program puts there while the child opens the clip, gone again before the child's last look at it.
TEST(LookAssistSamplerProcess, ASegmentThatIsThereOnlyWhileTheChildOpensTheClipIsRefused)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString path = copiedClip(dir);
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    const Arm arm = runArm(job, childFor(path), "segment");
    ASSERT_FALSE(QFile::exists(path.chopped(2) + QStringLiteral("00")));   // the child did get to its last look
    assertFellBackOnce(arm, reference, "clip_changed", 1, int(arm.progress.size() - reference.progress.size()));
}

// The digest of an open clip tells every change of what the decoder reads from it, and only those.
TEST(LookAssistSamplerProcess, TheClipIndexCoversWhatAFrameIsReadBy)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    const PlayerClip open(tinyClip());
    ASSERT_TRUE(open.clip && open.clip->frames > 1);
    const QByteArray index = Sampler::clipIndex(open.clip);
    ASSERT_EQ(64, int(index.size()));
    std::vector<uint16_t> table(MLV_LINEARISE_LUT_ENTRIES);   // the table of a CURV block, as the decoder allocates it
    const std::vector<std::function<void(mlvObject_t &, frame_index_t &)>> changes = {
        [](mlvObject_t &, frame_index_t &f) { ++f.chunk_num; },
        [](mlvObject_t &, frame_index_t &f) { ++f.frame_number; },
        [](mlvObject_t &, frame_index_t &f) { ++f.frame_size; },
        [](mlvObject_t &, frame_index_t &f) { ++f.frame_offset; },
        [](mlvObject_t &, frame_index_t &f) { ++f.frame_time; },
        [](mlvObject_t &, frame_index_t &f) { ++f.block_offset; },
        [](mlvObject_t &c, frame_index_t &) { ++c.filenum; },
        [](mlvObject_t &c, frame_index_t &) { --c.frames; },
        [](mlvObject_t &c, frame_index_t &) { ++c.dark_frame_offset; },
        [](mlvObject_t &c, frame_index_t &) { ++c.original_black_level; },
        [](mlvObject_t &c, frame_index_t &) { ++c.original_white_level; },
        [&table](mlvObject_t &c, frame_index_t &) { c.linearise_lut = table.data(); },
        [](mlvObject_t &c, frame_index_t &) { ++c.RAWI.raw_info.bits_per_pixel; },
        [](mlvObject_t &c, frame_index_t &) { ++c.MLVI.sourceFpsNom; },
        [](mlvObject_t &c, frame_index_t &) { ++c.IDNT.cameraModel; },
        [](mlvObject_t &c, frame_index_t &) { ++c.EXPO.isoValue; },
        [](mlvObject_t &c, frame_index_t &) { ++c.DISO.isoValue; },
    };
    for (const auto &change : changes)
    {
        const auto copy = std::make_unique<mlvObject_t>(*open.clip);
        std::vector<frame_index_t> frames(open.clip->video_index, open.clip->video_index + open.clip->frames);
        copy->video_index = frames.data();
        ASSERT_TRUE(Sampler::clipIndex(copy.get()) == index);
        change(*copy, frames.back());
        ASSERT_FALSE(Sampler::clipIndex(copy.get()) == index);
    }
    // Every sample is looked up in the table, so one other entry in it is another picture.
    const auto linearised = std::make_unique<mlvObject_t>(*open.clip);
    linearised->linearise_lut = table.data();
    const QByteArray withTable = Sampler::clipIndex(linearised.get());
    for (size_t entry : {size_t(0), size_t(4096), table.size() - 1})
    {
        ++table[entry];
        ASSERT_FALSE(Sampler::clipIndex(linearised.get()) == withTable);
        --table[entry];
        ASSERT_TRUE(Sampler::clipIndex(linearised.get()) == withTable);
    }
    // A receipt moves the levels of an open clip. It is still the same clip.
    setMlvBlackLevel(open.clip, 7);
    setMlvWhiteLevel(open.clip, 8000);
    ASSERT_TRUE(Sampler::clipIndex(open.clip) == index);
}

/* The child replies only for the whole grade of the receipt. Its own clips can lack a part: a curve that does not parse is laid on
 * none of them. The player then samples as it always did. */
TEST(LookAssistSamplerProcess, AGradeThatIsNotLaidOnWholeGivesNoReply)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    Sampler::Job job = clipJob(path, 2, 1);
    job.receipt.setGradationCurve(QStringLiteral(
        "1e-5;1e-5;0.5;0.62;1;1;?1e-5;1e-5;0.5;0.40;1;1;?1e-5;1e-5;0.5;0.55;1;1;?1e-5;1e-5;0.5;0.47;1;1;"));
    const Arm whole = runArm(job, childFor(path));
    ASSERT_EQ(std::string("none"), whole.result.fallback.toStdString());
    ASSERT_TRUE(whole.result.sampledInChild);
    job.receipt.setGradationCurve(QStringLiteral("1e-5;1e-5;0.5;0.62;1;1;"));   // one line of the four
    // #1089 refuses to meter a partial grade in either process (openConfiguredClip returns nullptr).
    const Arm reference = runArm(job, {});
    ASSERT_FALSE(reference.result.success);
    ASSERT_TRUE(reference.result.curve.isEmpty());
    const Arm partial = runArm(job, childFor(path));
    ASSERT_EQ(1, partial.deliveries);
    ASSERT_FALSE(partial.result.success);
    ASSERT_FALSE(partial.result.sampledInChild);
    ASSERT_EQ(std::string("child_exit_15"), partial.result.fallback.toStdString());
    ASSERT_TRUE(partial.result.curve.isEmpty());
    ASSERT_EQ(size_t(1), partial.childPids.size());
    ASSERT_TRUE(partial.childrenGone());
}

namespace {

QByteArray contentOf(const QString &name)
{
    QFile file(name);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(cannot be read)");
}

// What this process writes to stderr while body runs: the C stream, as the player uses it.
QByteArray stderrOf(const std::function<void()> &body)
{
    QTemporaryDir dir;
    const QString name = dir.filePath(QStringLiteral("stderr.txt"));
    struct Restore   // also when an assertion in body throws
    {
        int own;
        ~Restore()
        {
            std::fflush(stderr);
            _dup2(own, _fileno(stderr));
            _close(own);
        }
    };
    {
        std::fflush(stderr);
        const Restore restore{_dup(_fileno(stderr))};
        const int file = _wopen(reinterpret_cast<const wchar_t *>(name.utf16()), _O_CREAT | _O_WRONLY | _O_TEXT, _S_IREAD | _S_IWRITE);
        _dup2(file, _fileno(stderr));
        _close(file);
        body();
    }
    QFile text(name);
    return text.open(QIODevice::ReadOnly | QIODevice::Text) ? text.readAll() : QByteArray("(cannot be read)");
}

// The lines of one launch without their mark. A line that lacks the mark, or has another launch's, is named as such.
std::string markedLines(const QByteArray &text)
{
    const QRegularExpression marked(QStringLiteral("^\\[look-assist-sampler-timing\\] launch=(sampler_%1_[0-9a-f]{32}) (.*)$")
        .arg(QCoreApplication::applicationPid()));
    QStringList lines = QString::fromLocal8Bit(text).split(QLatin1Char('\n'));
    if (lines.last().isEmpty()) lines.removeLast();
    else lines.last() += QStringLiteral(" (no end of line)");
    QString launch;
    for (QString &line : lines)
    {
        const auto match = marked.match(line);
        if (launch.isEmpty()) launch = match.captured(1);
        line = match.hasMatch() && match.captured(1) == launch ? match.captured(2) : QStringLiteral("(not marked) ") + line;
    }
    return lines.join(QLatin1Char('\n')).toStdString();
}

} // namespace

// Optional stage-timing and debug-capture relay are tracked separately under LOOK-ASSIST-CHILD-MEASUREMENT-RELAY-1.
// The child must never touch player capture/plane/timing outputs or emit timing lines to stderr.
TEST(LookAssistSamplerProcess, ChildNeverWritesPlayerCaptureOrTimingOutputs)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid() && QDir(dir.path()).mkdir(QStringLiteral("shots")));
    const QString shot = dir.filePath(QStringLiteral("shots/run_S0_raw_uint16_f0.bin"));
    const QString plane = dir.filePath(QStringLiteral("shots/stage_bright_source_smooth.u32"));
    const QString times = dir.filePath(QStringLiteral("times.log"));
    for (const QString &name : {shot, plane, times}) ASSERT_TRUE(writeFile(name, "the player's"));
    const ScopedEnv shots("MLVAPP_PIPELINE_CAPTURE_DIR", dir.filePath(QStringLiteral("shots")).toLocal8Bit());
    const ScopedEnv planes("DUALISO_DEBUG_SOURCE_SMOOTH_DIR", dir.filePath(QStringLiteral("shots")).toLocal8Bit());
    const ScopedEnv label("MLVAPP_PIPELINE_CAPTURE_LABEL", "run");
    const ScopedEnv frames("MLVAPP_PIPELINE_CAPTURE_FRAMES", "0");
    const ScopedEnv timing("MLVAPP_STAGE_TIMING", "1");
    const ScopedEnv file("MLVAPP_STAGE_TIMING_FILE", times.toLocal8Bit());
    Sampler::Job job = clipJob(path, 2, 1);
    job.receipt.setDualIso(DISO_20BIT);
    Sampler::IsolatedOutcome outcome;
    const QByteArray text = stderrOf([&] { outcome = outcomeOf(child, job); });
    ASSERT_EQ(std::string(), outcome.fallback.toStdString());
    ASSERT_FALSE(outcome.curve.isEmpty());
    for (const QString &name : {shot, plane, times})
        ASSERT_EQ(std::string("the player's"), contentOf(name).toStdString());
    ASSERT_TRUE(QDir(dir.filePath(QStringLiteral("shots"))).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    ASSERT_EQ(1, int(QDir(dir.path()).entryList({QStringLiteral("times.log*")}, QDir::Files).size()));
    ASSERT_EQ(std::string(), text.toStdString());
}

// The check that the tests below rely on.
TEST(LookAssistSamplerProcess, ALineWithoutTheMarkOfTheLaunchIsSeen)
{
    const QByteArray reason("not_collected reason=file_missing"), pid = QByteArray::number(QCoreApplication::applicationPid());
    const auto mark = [&](char digit) { return "[look-assist-sampler-timing] launch=sampler_" + pid + '_' + QByteArray(32, digit) + ' '; };
    ASSERT_EQ(reason.toStdString(), markedLines(mark('a') + reason + '\n'));
    for (const QByteArray &bad : {reason + '\n', mark('a') + reason, "x" + mark('a') + reason + '\n', mark('g') + reason + '\n'})
        ASSERT_FALSE(markedLines(bad) == reason.toStdString());
    ASSERT_FALSE(markedLines(mark('a') + reason + '\n' + mark('b') + reason + '\n') == (reason + '\n' + reason).toStdString());
}

/* Another program holds a file in a child's folder until just before launch number `until` (none: past the last one). The folder is
 * tried again at the next three launches and when the sampler stops. So for every such moment it is gone at the first of those, and
 * a folder that is held even then is named once. Nothing else in the temporary folder is touched. No child is needed for this. */
TEST(LookAssistSamplerProcess, AFolderThatCouldNotBeRemovedIsTriedAgain)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    Sampler::Job job = clipJob(path, 2, 1);
    job.generation = 1;
    constexpr int launches = 6, retries = 3, atStop = launches + 1, never = launches + 2;
    for (int until = 1; until <= never; ++until)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const ScopedEnv temp("TEMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const ScopedEnv tmp("TMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const ScopedEnv timing("MLVAPP_STAGE_TIMING", "0");
        QString folder;
        HANDLE held = INVALID_HANDLE_VALUE;
        std::vector<bool> there;       // after each launch
        const auto release = [&] {
            CloseHandle(held);
            held = INVALID_HANDLE_VALUE;
        };
        const QByteArray text = stderrOf([&] {
            onASamplerThread([&] {
                for (int launch = 0; launch <= launches; ++launch)
                {
                    if (launch == until) release();
                    QStringList before;
                    // The first questions come before the folder is made, the next one after that and before the child starts.
                    child(job, [&] {
                        QStringList now = QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
                        if (before.isEmpty())   // the one of stderrOf() is there
                        {
                            before = now;
                            return false;
                        }
                        for (const QString &old : before) now.removeAll(old);
                        if (now.isEmpty()) return false;
                        if (launch > 0) return true;
                        folder = dir.filePath(now.value(0));
                        QDir().mkdir(folder + QStringLiteral("x"));   // another program's, with a name like it
                        held = CreateFileW(reinterpret_cast<LPCWSTR>((folder + QStringLiteral("/held")).utf16()), GENERIC_WRITE, 0,
                                           nullptr, CREATE_NEW, 0, nullptr);
                        return true;
                    }, [](int, int) {});
                    there.push_back(QFileInfo::exists(folder));
                }
                if (until == atStop) release();
            });
        });
        const bool left = QFileInfo::exists(folder);
        if (until == never) release();
        ASSERT_EQ(size_t(launches + 1), there.size());
        for (int launch = 0; launch <= launches; ++launch) ASSERT_EQ(launch < until || until > retries, bool(there[size_t(launch)]));
        ASSERT_EQ(until == never, left);
        ASSERT_EQ(until == never ? "folder_not_removed path=" + QDir::toNativeSeparators(folder).toStdString() : std::string(),
                  markedLines(text));
        QStringList expected{QFileInfo(folder).fileName() + QStringLiteral("x")};
        if (left) expected.prepend(QFileInfo(folder).fileName());
        ASSERT_TRUE(QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name) == expected);
    }
}

/* Another program renames a child's folder and makes one of its own with that name: before the first removal, before the next launch
 * tries again, or before the sampler stops. Its folder is left alone, with what is in it, and the name is told once. */
TEST(LookAssistSamplerProcess, AnotherFolderWithTheNameOfAChildsIsKept)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    Sampler::Job job = clipJob(path, 2, 1);
    job.generation = 1;
    enum { FirstRemoval, NextLaunch, Stop };
    std::string outcomes;   // of all three, before any is judged
    for (const int before : {FirstRemoval, NextLaunch, Stop})
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const ScopedEnv temp("TEMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const ScopedEnv tmp("TMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const ScopedEnv timing("MLVAPP_STAGE_TIMING", "0");
        QString folder;
        bool replaced = false;
        const auto replace = [&] {
            QFile kept(folder + QStringLiteral("/keep.txt"));
            replaced = QDir().rename(folder, folder + QStringLiteral("x")) && QDir().mkdir(folder)
                && kept.open(QIODevice::WriteOnly) && kept.write("kept") == 4;
        };
        const QByteArray text = stderrOf([&] {
            onASamplerThread([&] {
                HANDLE held = INVALID_HANDLE_VALUE;
                QStringList old;
                // Asked as in the test above: before the folder is made, then after that and before the child starts.
                child(job, [&] {
                    QStringList now = QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
                    if (old.isEmpty())
                    {
                        old = now;
                        return false;
                    }
                    for (const QString &name : old) now.removeAll(name);
                    if (now.isEmpty()) return false;
                    folder = dir.filePath(now.value(0));
                    if (before == FirstRemoval) replace();
                    else held = CreateFileW(reinterpret_cast<LPCWSTR>((folder + QStringLiteral("/held")).utf16()), GENERIC_WRITE, 0,
                                            nullptr, CREATE_NEW, 0, nullptr);
                    return true;
                }, [](int, int) {});
                if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
                if (before != FirstRemoval) replace();
                int asked = 0;
                if (before == NextLaunch) child(job, [&] { return asked++ > 1; }, [](int, int) {});   // past the next try
            });
        });
        if (before == FirstRemoval)
        {
            // Pinned without FILE_SHARE_DELETE from creation through removal (r13 A1): rename is blocked.
            ASSERT_FALSE(replaced);
            ASSERT_FALSE(QFileInfo::exists(folder + QStringLiteral("x")));
            ASSERT_FALSE(QFileInfo::exists(folder));
            outcomes += markedLines(text).empty() ? "blocked " : "told ";
        }
        else
        {
            ASSERT_TRUE(replaced);
            ASSERT_TRUE(QFileInfo::exists(folder + QStringLiteral("x")));
            QFile check(folder + QStringLiteral("/keep.txt"));
            const bool intact = check.open(QIODevice::ReadOnly) && check.readAll() == "kept";
            outcomes += intact ? "kept" : "removed";
            outcomes += markedLines(text) == "folder_not_removed path=" + QDir::toNativeSeparators(folder).toStdString() ? "+told " : " ";
        }
    }
    ASSERT_EQ(std::string("blocked kept+told kept+told "), outcomes);
}

/* The child's folder is made in the temporary one. On a share that could take long, and neither closing the player nor the limits
 * on silence would end it, so such a player samples by itself. */
TEST(LookAssistSamplerProcess, ATemporaryFolderOnAShareStartsNoChild)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid() && QDir(dir.path()).mkpath(QStringLiteral("real/temp")));
    const Junction junction(dir.filePath(QStringLiteral("link")), dir.filePath(QStringLiteral("real")));
    ASSERT_TRUE(QDir(dir.filePath(QStringLiteral("link/temp"))).exists());
    const auto outcomeWithTemp = [&](const QByteArray &folder) {
        const ScopedEnv temp("TEMP", folder);
        const ScopedEnv tmp("TMP", folder);
        return outcomeOf(child, clipJob(path, 2, 1));
    };
    // The share itself, and a local name that leads through a link: that one could lead to a share too.
    for (const QByteArray &folder : {QByteArray("\\\\localhost\\no such share\\temp"),
                                     QDir::toNativeSeparators(dir.filePath(QStringLiteral("link/temp"))).toLocal8Bit()})
    {
        const auto outcome = outcomeWithTemp(folder);
        ASSERT_TRUE(outcome.curve.isEmpty());
        ASSERT_EQ(std::string("temp_not_local"), outcome.fallback.toStdString());   // no_settings_dir: it did look there
    }
    // The same folder by its own name is a temporary folder like any other.
    const auto local = outcomeWithTemp(QDir::toNativeSeparators(dir.filePath(QStringLiteral("real/temp"))).toLocal8Bit());
    ASSERT_EQ(std::string(), local.fallback.toStdString());
    ASSERT_FALSE(local.curve.isEmpty());
}

TEST(LookAssistSamplerProcess, AReceiptWithAnExternalDarkFrameStartsNoChild)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    Sampler::Job job = clipJob(tinyClip(), 2, 1);
    // What a receipt holds when none was chosen. (The other tests' children are accepted with it.)
    ASSERT_EQ(std::string("No file selected"), job.receipt.darkFrameFileName().toStdString());
    job.receipt.setDarkFrameFileName(copiedClip(dir));
    job.receipt.setDarkFrameEnabled(1);
    // copiedClip() is lossless MLV, so llrawproc rejects it as a dark frame; #1089 refuses to sample without it.
    const Arm reference = runArm(job, {});
    ASSERT_FALSE(reference.result.success);
    ASSERT_TRUE(reference.result.curve.isEmpty());
    const Arm arm = runArm(job, childFor(tinyClip()));
    ASSERT_EQ(1, arm.deliveries);
    ASSERT_FALSE(arm.result.success);
    ASSERT_FALSE(arm.result.sampledInChild);
    ASSERT_EQ(std::string("external_dark_frame"), arm.result.fallback.toStdString());
    ASSERT_TRUE(arm.result.curve.isEmpty());
    ASSERT_EQ(size_t(0), arm.childPids.size());
    ASSERT_TRUE(arm.childrenGone());

    // Mode gate alone: filename does NOT end with "mlv", yet darkFrameEnabled() == 1 still blocks child spawn.
    Sampler::Job modeOnly = clipJob(tinyClip(), 2, 1);
    ASSERT_FALSE(modeOnly.receipt.darkFrameFileName().endsWith(QStringLiteral("mlv"), Qt::CaseInsensitive));
    modeOnly.receipt.setDarkFrameEnabled(1);
    const Arm modeOnlyArm = runArm(modeOnly, childFor(tinyClip()));
    ASSERT_EQ(1, modeOnlyArm.deliveries);
    ASSERT_FALSE(modeOnlyArm.result.success);
    ASSERT_FALSE(modeOnlyArm.result.sampledInChild);
    ASSERT_EQ(std::string("external_dark_frame"), modeOnlyArm.result.fallback.toStdString());
    ASSERT_TRUE(modeOnlyArm.result.curve.isEmpty());
    ASSERT_EQ(size_t(0), modeOnlyArm.childPids.size());
    ASSERT_TRUE(modeOnlyArm.childrenGone());
}

namespace {

// An uncompressed one-frame clip of the open clip's size: what the decoder takes as an external dark frame. Flat, this much
// above the black level, so that with 0 the subtraction changes no pixel.
bool writeDarkFrame(const QString &path, const mlvObject_t *open, int above)
{
    mlv_file_hdr_t file = open->MLVI;
    file.blockSize = sizeof(file);
    file.fileNum = 0;
    file.fileCount = 1;
    file.videoClass = 1;   // RAW, with no compression flag
    file.videoFrameCount = 1;
    file.audioClass = 0;
    file.audioFrameCount = 0;
    mlv_rawi_hdr_t rawi = open->RAWI;
    rawi.blockSize = sizeof(rawi);
    rawi.timestamp = 1;
    rawi.raw_info.bits_per_pixel = 16;
    rawi.raw_info.black_level = open->original_black_level;
    const std::vector<uint16_t> values(size_t(rawi.xRes) * rawi.yRes, uint16_t(open->original_black_level + above));
    const QByteArray pixels(reinterpret_cast<const char *>(values.data()), int(values.size() * sizeof(uint16_t)));
    mlv_vidf_hdr_t frame = {};
    std::memcpy(&frame.blockType, "VIDF", 4);
    frame.blockSize = uint32_t(sizeof(frame)) + uint32_t(pixels.size());
    frame.timestamp = 2;
    QByteArray bytes(reinterpret_cast<const char *>(&file), int(sizeof(file)));
    bytes += QByteArray(reinterpret_cast<const char *>(&rawi), int(sizeof(rawi)));
    bytes += QByteArray(reinterpret_cast<const char *>(&frame), int(sizeof(frame)));
    return writeFile(path, bytes + pixels, QIODevice::Truncate);
}

} // namespace

/* The external dark frame is opened by its name, once by the clip on screen and again by the sampler's private clip. Another
 * file under that name gives the samples another picture than the one on screen: there is no curve then, for editing neither. */
TEST(LookAssistSamplerProcess, ADarkFrameReplacedAtTheSamePathIsRefused)
{
    if (!QFile::exists(tinyClip())) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString dark = QDir::cleanPath(dir.filePath(clipName(QStringLiteral("dark"))));
    const PlayerClip open(tinyClip());
    ASSERT_TRUE(open.clip != nullptr);
    ASSERT_TRUE(Sampler::darkFrameId(nullptr).isEmpty() && Sampler::darkFrameId(open.clip).isEmpty());
    ASSERT_TRUE(writeDarkFrame(dark, open.clip, 0));

    // The clip on screen loads it, as its first rendered frame does.
    QByteArray name = dark.toLatin1();
    llrpInitDarkFrameExtFileName(open.clip, name.data());
    llrpSetDarkFrameMode(open.clip, 1);
    ASSERT_EQ(0, df_init(open.clip));
    const QByteArray shown = Sampler::darkFrameId(open.clip);
    ASSERT_FALSE(shown.isEmpty());

    Sampler::Job job = clipJob(tinyClip(), 2, 1);
    job.receipt.setDarkFrameFileName(dark);
    job.receipt.setDarkFrameEnabled(1);
    job.checkDarkFrame = true;
    job.liveDarkFrame = shown;
    const Arm same = runArm(job, {});
    ASSERT_TRUE(same.result.success && same.result.allSamplesMeasured);

    const auto refused = [&]() {
        const Arm arm = runArm(job, {});
        ASSERT_EQ(1, arm.deliveries);
        ASSERT_FALSE(arm.result.cancelled || arm.result.allSamplesMeasured);
        return !arm.result.success && arm.result.curve.isEmpty();
    };
    job.liveDarkFrame.clear();                               // the clip on screen could not load it
    ASSERT_TRUE(refused());
    job.liveDarkFrame = shown;
    ASSERT_TRUE(writeDarkFrame(dark, open.clip, 1));         // another picture under the name
    ASSERT_TRUE(refused());
    ASSERT_TRUE(QFile::remove(dark));                        // none under the name any more
    ASSERT_TRUE(refused());
    ASSERT_TRUE(Sampler::darkFrameId(open.clip) == shown);   // the one on screen is still the first
}

/* The child gets the time that the job has left, so it ends by itself too. Here nobody else ends it. */
TEST(LookAssistSamplerProcess, TheChildStopsAtTheDeadlineOfTheJob)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    Sampler::Job job = clipJob(path, 2, 1);
    ASSERT_FALSE(outcomeOf(child, job).curve.isEmpty());
    job.deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    ASSERT_FALSE(outcomeOf(child, job).curve.isEmpty());
    job.deadline = std::chrono::steady_clock::now();
    const auto expired = outcomeOf(child, job);
    ASSERT_TRUE(expired.curve.isEmpty());
    ASSERT_TRUE(expired.fallback.startsWith(QStringLiteral("child_exit_")));
}

/* The decoder takes a pixel map for the clip's camera and size from the current folder. Such a clip is sampled in the player.
 * One that comes later does not reach the child, which has a folder of its own as the current one. */
TEST(LookAssistSamplerProcess, APixelMapFileForTheClipStartsNoChildAndReachesNone)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const ScopedCurrentDir here(dir.path());
    Sampler::Job job = clipJob(path, 2, 1);
    job.receipt.setFocusPixels(FP_ON);
    job.receipt.setBadPixels(3);   // from a map
    QString map;
    {
        const PlayerClip open(path);
        map = QString::asprintf("%x_%ix%i", open.clip->IDNT.cameraModel, open.clip->RAWI.raw_info.width,
                                open.clip->RAWI.raw_info.height);
    }
    ASSERT_TRUE(writeFile(QStringLiteral("other camera.fpm"), "1 1\n"));
    const Arm child = runArm(job, childFor(path), "nomap");
    ASSERT_EQ(std::string("none"), child.result.fallback.toStdString());
    ASSERT_TRUE(child.result.sampledInChild);
    for (const char *suffix : {".fpm", ".bpm"})
    {
        const QString name = map + QLatin1String(suffix);
        ASSERT_TRUE(writeFile(name, "8 8\n"));
        const Arm reference = runArm(job, {});
        assertFellBackOnce(runArm(job, childFor(path)), reference, "pixel_map_file", 0);
        ASSERT_TRUE(QFile::remove(name));
    }
}

/* The current folder can be on a share that hangs, and closing the player waits for the sampler. So a map is looked for only where
 * the player's own decoder would open it: not with the raw fixes off, nor for a kind of map that the receipt does not use. */
TEST(LookAssistSamplerProcess, APixelMapThatTheReceiptCannotUseIsNotLookedFor)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    int detected = 0;
    QString map;
    {
        const PlayerClip open(path);
        detected = llrpDetectFocusDotFixMode(open.clip);
        map = QString::asprintf("%x_%ix%i", open.clip->IDNT.cameraModel, open.clip->RAWI.raw_info.width,
                                open.clip->RAWI.raw_info.height);
    }
    Process::Options missing;   // the lookup comes before the launch, so none is needed
    missing.program = QDir::tempPath() + QStringLiteral("/no such sampler.exe");
    const auto child = childFor(path, missing);
    for (const bool checkFocus : {true, false})
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const ScopedCurrentDir here(dir.path());
        const QString mapFile = map + (checkFocus ? QStringLiteral(".fpm") : QStringLiteral(".bpm"));
        ASSERT_TRUE(writeFile(mapFile, "8 8\n"));
        for (const bool rawFixes : {false, true})
            for (const int focus : {-1, 0, 1, 2})
                for (const int bad : {0, 1, 2, 3})
                {
                    Sampler::Job job = clipJob(path, 2, 1);
                    job.receipt.setRawFixesEnabled(rawFixes);
                    job.receipt.setFocusPixels(focus);
                    job.receipt.setBadPixels(bad);
                    const bool used = rawFixes && (checkFocus ? (focus == -1 ? detected : focus) != 0 : bad == 3);
                    ASSERT_EQ(std::string(used ? "pixel_map_file" : "launch_failed"),
                              outcomeOf(child, job).fallback.toStdString());
                }
    }
}

/* Every time input of the wait, on a fake clock: the first sample and the exit come from 300 ms before to 300 ms after their
 * limits, waits are of several lengths, and the player is late by up to 40 ms after each one. No wait runs past the limit, and
 * a child is accepted exactly when the sample and the exit were each SEEN within their limit. */
TEST(LookAssistSamplerProcess, NoWaitRunsPastTheSilenceLimitAndWhatIsSeenAfterItIsLate)
{
    constexpr int firstMs = 1200, nextMs = 600;
    int points = 0, accepted = 0;
    for (int most : {1, 7, 20, 250, 700})
        for (int held : {0, 3, 40})
            for (int first = firstMs - 300; first <= firstMs + 300; first += 20)
                for (int gap = nextMs - 300; gap <= nextMs + 300; gap += 20)
                {
                    DynamicLookAssistSilence silence(firstMs, nextMs);
                    qint64 now = 0, since = 0;
                    bool sampled = false;
                    const char *expected = "";
                    for (;;)
                    {
                        const qint64 limitAt = since + (sampled ? nextMs : firstMs);
                        const int wait = silence.waitMs(now, most);
                        ASSERT_TRUE(wait > 0 && wait <= most && now + wait <= limitAt);
                        now += wait + held;
                        const QString late = silence.late(now);
                        if (now >= limitAt) expected = sampled ? "no_progress_timeout" : "first_sample_timeout";
                        ASSERT_EQ(std::string(expected), late.toStdString());
                        if (!late.isEmpty()) break;
                        const bool ended = now >= first + gap;
                        if (now >= first && !sampled) { sampled = true; since = now; }
                        silence.seen(now, sampled ? 1 : 0);
                        if (ended) { ++accepted; break; }
                    }
                    ++points;
                }
    ASSERT_EQ(5 * 3 * 31 * 31, points);
    ASSERT_TRUE(accepted > points / 10 && accepted < points / 2);
    // Any number of samples may follow, each with the whole limit again; the default limits behave alike.
    DynamicLookAssistSilence longJob(Process::Options().firstSampleMs, Process::Options().noProgressMs);
    qint64 now = 119999;
    for (quint32 records = 1; records <= 100; ++records, now += 59999)
    {
        ASSERT_EQ(1, longJob.waitMs(now, 20));
        ASSERT_TRUE(longJob.late(now).isEmpty());
        longJob.seen(now, records);
    }
    ASSERT_EQ(0, longJob.waitMs(now + 1, 20));   // the player was held past the limit before it could wait
    ASSERT_EQ(std::string("no_progress_timeout"), longJob.late(now + 1).toStdString());
}

// The same through a real child: the player looks again only after the limit, when the sample, or the whole reply, is there.
TEST(LookAssistSamplerProcess, ALateSampleAndALateReplyAreNotAccepted)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    Process::Options options;
    options.firstSampleMs = 1000;
    options.noProgressMs = 300;
    for (const char *mode : {"stall", ""})
    {
        const ScopedEnv child(childModeName, mode);
        int looks = 0, counted = 0;
        // The sixth query is the first one of the wait: the five before it precede the launch.
        const auto outcome = outcomeOf(childFor(path, options), clipJob(path, 2, 1),
                                       [&] { if (++looks == 6) QThread::msleep(5000); return false; },
                                       [&](int, int) { ++counted; });
        ASSERT_EQ(0, counted);   // nor does a late sample move the "Keyframing Look (n/m)" counter
        ASSERT_TRUE(outcome.curve.isEmpty());
        ASSERT_EQ(std::string("first_sample_timeout"), outcome.fallback.toStdString());
    }

    // A sample in time. By the player's next look the child has replied and ended, but that look is after the next limit.
    options.firstSampleMs = 60000;
    options.noProgressMs = 1500;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("children.txt"));
    const ScopedEnv child(childModeName, "slow reply");
    const ScopedEnv logName(childLogName, log.toLocal8Bit());
    int counted = 0, inTime = 0;
    bool ended = false;
    const auto outcome = outcomeOf(childFor(path, options), clipJob(path, 2, 1),
                                   [&] {
                                       if (!counted || inTime) return false;
                                       inTime = counted;
                                       QFile file(log);
                                       bool gone = false;
                                       const HANDLE process = file.open(QIODevice::ReadOnly)
                                           ? ChildId::fromLine(file.readAll()).open(SYNCHRONIZE, &gone) : nullptr;
                                       if (!process) return false;
                                       ended = WaitForSingleObject(process, 30000) == WAIT_OBJECT_0;
                                       CloseHandle(process);
                                       QThread::msleep(options.noProgressMs);
                                       return false;
                                   },
                                   [&](int, int) { ++counted; });
    ASSERT_TRUE(ended);
    ASSERT_TRUE(inTime > 0);
    ASSERT_EQ(inTime, counted);
    ASSERT_TRUE(outcome.curve.isEmpty());
    ASSERT_EQ(std::string("no_progress_timeout"), outcome.fallback.toStdString());
}

TEST(LookAssistSamplerProcess, ASilentChildEndsAtTheProgressLimits)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});

    Process::Options first;
    first.firstSampleMs = 3000;
    assertFellBackOnce(runArm(job, childFor(path, first), "silent"), reference, "first_sample_timeout", 1);
    // One sample arrives (and is forwarded), then nothing.
    Process::Options stalled;
    stalled.noProgressMs = 500;
    const Arm arm = runArm(job, childFor(path, stalled), "stall");
    assertFellBackOnce(arm, reference, "no_progress_timeout", 1, 1);
    ASSERT_TRUE(arm.progress.front() == std::make_pair(1, 5));
    // The defaults are the owner card's limits.
    ASSERT_EQ(120000, Process::Options().firstSampleMs);
    ASSERT_EQ(60000, Process::Options().noProgressMs);
}

TEST(LookAssistSamplerProcess, CancellingStopsTheChildAndDoesNotFallBack)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Sampler::Job job = clipJob(path, 2, 1);
    const std::vector<OnProgress> ways = {
        [](Sampler &sampler) { sampler.cancel(); },          // clip change, Look Assist off
        [](Sampler &sampler) { sampler.stopAndJoin(); },     // app close
    };
    for (const OnProgress &cancel : ways)
    {
        QElapsedTimer clock;
        qint64 cancelledAt = 0;
        clock.start();
        const Arm arm = runArm(job, childFor(path), "stall", [&](Sampler &sampler) {
            cancelledAt = clock.elapsed();
            cancel(sampler);
        });
        ASSERT_EQ(0, arm.deliveries);
        ASSERT_EQ(size_t(1), arm.progress.size());           // the child's one sample; an in-process run would add its own
        ASSERT_EQ(size_t(1), arm.childPids.size());
        ASSERT_TRUE(arm.childrenGone());
        ASSERT_TRUE(clock.elapsed() - cancelledAt < 20000);  // the stalled child would have slept for a minute
    }

    /* A4 of the review of dcf2bd72: the deadline can pass while the request is made ready. A run that is over at one of its first
     * three questions has made no folder for the child, then or later. The fifth comes when all is ready, and directly before the
     * launch: over there, no child was started either. A child writes its line soon, so that question gives it time to. The sixth
     * comes directly after the launch, which can take time: over there, that child is ended. */
    const auto child = childFor(path);
    QTemporaryDir logDir;
    ASSERT_TRUE(logDir.isValid());
    const QString log = logDir.filePath(QStringLiteral("children.txt"));
    const ScopedEnv logName(childLogName, log.toLocal8Bit());
    for (int last = 1; last <= 6; ++last)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const ScopedEnv temp("TEMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const ScopedEnv tmp("TMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const auto empty = [&dir] { return QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty(); };
        std::vector<bool> made;   // at each question
        const auto outcome = outcomeOf(child, job, [&] {
            made.push_back(!empty());
            for (int i = 0; made.size() == size_t(last) && last >= 5 && i < (last == 5 ? 100 : 1500) && !QFile::exists(log); ++i)
                QThread::msleep(20);
            return int(made.size()) >= last;
        });
        ASSERT_TRUE(outcome.curve.isEmpty() && outcome.fallback.isEmpty());
        ASSERT_EQ(size_t(last), made.size());
        for (int question = 1; question <= last; ++question) ASSERT_EQ(question >= 4, bool(made[size_t(question - 1)]));
        ASSERT_TRUE(empty());
        ASSERT_EQ(last == 6, QFile::exists(log));
    }
    Arm late;
    QFile file(log);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    late.childPids.push_back(ChildId::fromLine(file.readAll()));
    ASSERT_TRUE(late.childrenGone());

    // A launch that fails after the end is no failed launch: the run was over, and nothing samples in its place.
    Process::Options missing;
    missing.program = logDir.filePath(QStringLiteral("none.exe"));
    int asked = 0;
    const auto over = outcomeOf(childFor(path, missing), job, [&] { return ++asked >= 6; });
    ASSERT_EQ(6, asked);
    ASSERT_TRUE(over.curve.isEmpty() && over.fallback.isEmpty());
}

TEST(LookAssistSamplerProcess, TheSwitchKeepsSamplingInProcess)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    for (const char *other : {"", "child", "InProcess", "inprocess ", "0"})
    {
        const ScopedEnv env(Process::modeSwitchName(), other);
        ASSERT_TRUE(bool(childFor(path)));
    }
    const ScopedEnv env("MLVAPP_LOOK_ASSIST_SAMPLER", "inprocess");
    ASSERT_FALSE(bool(childFor(path)));
    const Arm arm = runArm(clipJob(path, 2, 1), childFor(path));
    ASSERT_EQ(size_t(0), arm.childPids.size());
    ASSERT_TRUE(arm.result.success && !arm.result.sampledInChild);
    ASSERT_TRUE(arm.result.recordFields().startsWith(QStringLiteral("mode=inprocess fallback=none elapsed_ms=")));
}

TEST(LookAssistSamplerProcess, TheChildIsNeverRunFromTheGuiThread)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    Sampler::Job job = clipJob(path, 2, 1);
    job.generation = 1;
    const auto outcome = childFor(path)(job, [] { return false; }, [](int, int) {});
    ASSERT_TRUE(outcome.curve.isEmpty());
    ASSERT_EQ(std::string("wrong_thread"), outcome.fallback.toStdString());
}

// ---- A child that crashes, and a player that does

namespace {

/* This process starts its children with no error mode, as a player started from the desktop does. A test run started by the
 * fleet's launcher has the dialogs off already, and a child inherits that. */
struct ScopedErrorDialogs
{
    UINT before = SetErrorMode(0);
    ~ScopedErrorDialogs() { SetErrorMode(before); }
};

// A child held by a dialog reaches this limit, and the reason is then first_sample_timeout.
Process::Options crashOptions()
{
    Process::Options options;
    options.firstSampleMs = 20000;
    return options;
}

QByteArray abortsWhileSampling(const QString &) { std::abort(); }

QByteArray faultsWhileSampling(const QString &)
{
    volatile int *volatile nowhere = nullptr;   // both, or the compiler may drop the write
    *nowhere = 1;
    return {};
}

// Fails when a crash from here on could be held by a dialog.
QByteArray fingerprintWithNoDialogs(const QString &path)
{
    const UINT off = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX;
    if ((GetErrorMode() & off) != off) std::_Exit(17);
    return Source::fingerprint(path);
}

const char *const testPlayerOption = "--look-assist-sampler-test-player";

// A player in the middle of sampling: it runs until it is killed.
int samplerTestPlayer(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QString path = app.arguments().value(2);
    const Sampler::Job job = clipJob(path, 2, 1);
    QObject receiver;
    Sampler sampler;
    sampler.start(job, &receiver, [&app](const Sampler::Result &) { app.exit(20); }, [](int, int) {}, childFor(path));
    return app.exec();
}

} // namespace

// A real access violation, and the abort() that an uncaught C++ exception ends in, both with error dialogs allowed.
TEST(LookAssistSamplerProcess, ACrashedChildIsNotHeldByADialogAndFallsBackOnce)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedErrorDialogs dialogs;
    const Sampler::Job job = clipJob(path, 2, 1);
    const Arm reference = runArm(job, {});
    // Whether a crash shows a dialog is also a setting of the machine, so the child's own switch is checked by itself.
    ASSERT_EQ(std::string("none"), runArm(job, childFor(path), "no dialogs").result.fallback.toStdString());
    assertFellBackOnce(runArm(job, childFor(path, crashOptions()), "fault"), reference, "child_crashed", 1);
    assertFellBackOnce(runArm(job, childFor(path, crashOptions()), "abort"), reference, "child_exit_3", 1);
}

// The player is ended from outside, so none of its destructors run: only its job can take the child along.
TEST(LookAssistSamplerProcess, AKilledPlayerLeavesNoChild)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("children.txt"));
    auto env = QProcessEnvironment::systemEnvironment();
    env.remove(QString::fromLatin1(Process::modeSwitchName()));
    env.insert(QString::fromLatin1(childModeName), QStringLiteral("silent"));
    env.insert(QString::fromLatin1(childLogName), log);
    env.insert(QStringLiteral("TEMP"), dir.path());   // the killed player leaves the child's settings folder behind
    env.insert(QStringLiteral("TMP"), dir.path());
    QProcess player;
    player.setProcessEnvironment(env);
    player.setStandardOutputFile(QProcess::nullDevice());
    player.setStandardErrorFile(QProcess::nullDevice());
    player.start(QCoreApplication::applicationFilePath(), {QString::fromLatin1(testPlayerOption), path});
    ASSERT_TRUE(player.waitForStarted(30000));

    QByteArray line;
    QElapsedTimer clock;
    clock.start();
    while (!line.endsWith('\n') && clock.elapsed() < 60000 && !player.waitForFinished(20))
    {
        QFile file(log);
        if (file.open(QIODevice::ReadOnly)) line = file.readAll();
    }
    ASSERT_TRUE(line.endsWith('\n'));
    struct Child
    {
        HANDLE handle;
        ~Child()
        {
            if (!handle) return;
            TerminateProcess(handle, 1);   // a failed test leaves none behind either
            CloseHandle(handle);
        }
    } child{};
    bool gone = false;
    child.handle = ChildId::fromLine(line).open(SYNCHRONIZE | PROCESS_TERMINATE, &gone);
    ASSERT_TRUE(child.handle != nullptr);
    ASSERT_TRUE(WaitForSingleObject(child.handle, 500) == WAIT_TIMEOUT);   // alive, and it stays so by itself
    ASSERT_TRUE(player.state() == QProcess::Running);

    player.kill();
    ASSERT_TRUE(player.waitForFinished(10000));
    ASSERT_TRUE(WaitForSingleObject(child.handle, 10000) == WAIT_OBJECT_0);
}

TEST(LookAssistSamplerProcess, TheChildSettingsStoreIsOnlyTheEmptyFolderItWasGiven)
{
    const char *const name = "MLVAPP_AUTOMATION_SETTINGS_DIR";
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString used = dir.filePath(QStringLiteral("used"));
    const QString fresh = dir.filePath(QStringLiteral("fresh"));
    ASSERT_TRUE(QDir().mkpath(used) && QDir().mkpath(fresh));
    ASSERT_TRUE(writeFile(used + QStringLiteral("/MLVApp.ini"), "x"));
    const QString hidden = dir.filePath(QStringLiteral("hidden"));
    ASSERT_TRUE(QDir().mkpath(hidden) && writeFile(hidden + QStringLiteral("/MLVApp.ini"), "x"));
    ASSERT_TRUE(SetFileAttributesW(reinterpret_cast<LPCWSTR>((hidden + QStringLiteral("/MLVApp.ini")).utf16()),
                                   FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM));
    for (const QString &bad : {QString(), QStringLiteral("."), dir.filePath(QStringLiteral("missing")), used, hidden})
    {
        const ScopedEnv env(name, bad.toLocal8Bit());
        ASSERT_FALSE(Process::useChildSettings());
        ASSERT_FALSE(automation_settings::isolated());
    }
    const ScopedEnv env(name, fresh.toLocal8Bit());
    const bool taken = Process::useChildSettings();
    const QString store = automation_settings::storeFile();
    automation_settings::releaseForTest();
    ASSERT_TRUE(taken);
    ASSERT_EQ((fresh + QStringLiteral("/MLVApp.ini")).toStdString(), store.toStdString());
}

struct LookAssistTempFolderTestAccess
{
    using TempFolder = DynamicLookAssistProcess::TempFolder;
    using ClipCopy = DynamicLookAssistProcess::ClipCopy;
    using JobObject = DynamicLookAssistProcess::JobObject;
};

TEST(LookAssistSamplerProcess, TempFolderRejectsInvalidIdsAndHandlesPathsPastMaxPath)
{
    using TempFolder = LookAssistTempFolderTestAccess::TempFolder;
    const TempFolder::DirId invalid;
    ASSERT_FALSE(invalid.ok);
    ASSERT_FALSE(invalid.matches(TempFolder::DirId{}));

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString keepDir = dir.filePath(QStringLiteral("keep"));
    ASSERT_TRUE(QDir().mkpath(keepDir));
    ASSERT_TRUE(writeFile(keepDir + QStringLiteral("/keep.txt"), "kept"));
    ASSERT_FALSE(TempFolder::removeIfMatches(keepDir, invalid));
    QFile checkKeep(keepDir + QStringLiteral("/keep.txt"));
    ASSERT_TRUE(checkKeep.open(QIODevice::ReadOnly) && checkKeep.readAll() == "kept");
    checkKeep.close();

    // Build a deep parent directory so the generated MLVApp-<hex> folder exceeds MAX_PATH (260).
    QString deepParent = dir.path();
    while (deepParent.size() < 248)
    {
        const int need = 248 - int(deepParent.size()) - 1;
        const int chunk = qMin(need, 40);
        if (chunk <= 0) break;
        deepParent += QLatin1Char('/') + QString(chunk, QLatin1Char('d'));
    }
    const auto extPath = [](const QString &p) { return TempFolder::extendedNativePath(p); };
    // Create each ancestor via extended Win32 path and remove them bottom-up on exit.
    std::vector<QString> createdAncestors;
    QString walk = dir.path();
    for (const QString &part : deepParent.mid(dir.path().size()).split(QLatin1Char('/'), Qt::SkipEmptyParts))
    {
        walk += QLatin1Char('/') + part;
        ASSERT_TRUE(CreateDirectoryW(extPath(walk).c_str(), nullptr) != FALSE || GetLastError() == ERROR_ALREADY_EXISTS);
        createdAncestors.push_back(walk);
    }
    const auto cleanupDeep = [&] {
        for (auto it = createdAncestors.rbegin(); it != createdAncestors.rend(); ++it)
            RemoveDirectoryW(extPath(*it).c_str());
    };
    struct Guard { std::function<void()> fn; ~Guard() { fn(); } } guard{cleanupDeep};

    QString created;
    TempFolder::DirId id;
    ASSERT_TRUE(TempFolder::createUnique(deepParent, created, id));
    ASSERT_TRUE(id.ok);
    ASSERT_TRUE(created.size() > 260);

    // Mismatched metadata flags must fail closed.
    TempFolder::DirId toggledWide = id;
    toggledWide.hasWideId = !toggledWide.hasWideId;
    ASSERT_FALSE(id.matches(toggledWide));
    TempFolder::DirId otherGuid = id;
    otherGuid.volumeGuid += QStringLiteral("x");
    ASSERT_FALSE(id.matches(otherGuid));

    // A3: swap past MAX_PATH; replacement must survive even though unprefixed CreateFileW would fail.
    const QString moved = created + QStringLiteral("x");
    const QString repFile = created + QStringLiteral("/keep.txt");
    ASSERT_TRUE(MoveFileW(extPath(created).c_str(), extPath(moved).c_str()) != FALSE);
    ASSERT_TRUE(CreateDirectoryW(extPath(created).c_str(), nullptr) != FALSE);
    const HANDLE hRep = CreateFileW(extPath(repFile).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    ASSERT_TRUE(hRep != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    ASSERT_TRUE(WriteFile(hRep, "kept", 4, &written, nullptr) != FALSE && written == 4);
    CloseHandle(hRep);

    ASSERT_FALSE(TempFolder::removeIfMatches(created, id));
    const HANDLE hRead = CreateFileW(extPath(repFile).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_TRUE(hRead != INVALID_HANDLE_VALUE);
    char buf[8] = {};
    DWORD read = 0;
    ASSERT_TRUE(ReadFile(hRead, buf, sizeof(buf), &read, nullptr) != FALSE && read == 4 && memcmp(buf, "kept", 4) == 0);
    CloseHandle(hRead);

    // Clean up replacement, restore original, and prove extended-path removal succeeds on the original.
    ASSERT_TRUE(DeleteFileW(extPath(repFile).c_str()) != FALSE);
    ASSERT_TRUE(RemoveDirectoryW(extPath(created).c_str()) != FALSE);
    ASSERT_TRUE(MoveFileW(extPath(moved).c_str(), extPath(created).c_str()) != FALSE);
    ASSERT_TRUE(TempFolder::removeIfMatches(created, id));
    ASSERT_TRUE(GetFileAttributesW(extPath(created).c_str()) == INVALID_FILE_ATTRIBUTES);
}

TEST(LookAssistSamplerProcess, TempFolderPinsAndDeletesByHandleWithoutFollowingLinks)
{
    using TempFolder = LookAssistTempFolderTestAccess::TempFolder;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // 1. Original containing nested dir, read-only file, and a junction to a target folder.
    const QString target = dir.filePath(QStringLiteral("target"));
    ASSERT_TRUE(QDir().mkpath(target));
    ASSERT_TRUE(writeFile(target + QStringLiteral("/keep.txt"), "kept"));
    QString created;
    TempFolder::DirId id;
    ASSERT_TRUE(TempFolder::createUnique(dir.path(), created, id));
    ASSERT_TRUE(QDir().mkpath(created + QStringLiteral("/sub")));
    ASSERT_TRUE(writeFile(created + QStringLiteral("/sub/nested.txt"), "bye"));
    const QString roFile = created + QStringLiteral("/ro.txt");
    ASSERT_TRUE(writeFile(roFile, "ro"));
    ASSERT_TRUE(SetFileAttributesW(TempFolder::extendedNativePath(roFile).c_str(), FILE_ATTRIBUTE_READONLY) != FALSE);
    {
        const Junction link(created + QStringLiteral("/link"), target);
        ASSERT_TRUE(TempFolder::removeIfMatches(created, id));
        ASSERT_FALSE(QFileInfo::exists(created));
        QFile targetCheck(target + QStringLiteral("/keep.txt"));
        ASSERT_TRUE(targetCheck.open(QIODevice::ReadOnly) && targetCheck.readAll() == "kept");
    }

    // 2. A2/A4: swap right after createUnique; id matches moved original, never replacement.
    QString orig;
    TempFolder::DirId origId;
    ASSERT_TRUE(TempFolder::createUnique(dir.path(), orig, origId));
    const QString moved = orig + QStringLiteral("x");
    ASSERT_TRUE(QDir().rename(orig, moved));
    ASSERT_TRUE(QDir().mkdir(orig) && writeFile(orig + QStringLiteral("/keep.txt"), "kept"));
    ASSERT_FALSE(TempFolder::removeIfMatches(orig, origId));
    QFile repCheck(orig + QStringLiteral("/keep.txt"));
    ASSERT_TRUE(repCheck.open(QIODevice::ReadOnly) && repCheck.readAll() == "kept");
    repCheck.close();
    ASSERT_TRUE(QFile::remove(orig + QStringLiteral("/keep.txt")) && QDir().rmdir(orig));
    ASSERT_TRUE(QDir().rename(moved, orig));
    ASSERT_TRUE(TempFolder::removeIfMatches(orig, origId));
    ASSERT_FALSE(QFileInfo::exists(orig));

    // 3. Replacement with a junction or regular file at the old name is refused untouched.
    QString orig2;
    TempFolder::DirId origId2;
    ASSERT_TRUE(TempFolder::createUnique(dir.path(), orig2, origId2));
    ASSERT_TRUE(QDir().rename(orig2, orig2 + QStringLiteral("x")));
    {
        const Junction repLink(orig2, target);
        ASSERT_FALSE(TempFolder::removeIfMatches(orig2, origId2));
        QFile targetCheck(target + QStringLiteral("/keep.txt"));
        ASSERT_TRUE(targetCheck.open(QIODevice::ReadOnly) && targetCheck.readAll() == "kept");
    }
    ASSERT_TRUE(writeFile(orig2, "kept"));
    ASSERT_FALSE(TempFolder::removeIfMatches(orig2, origId2));
    QFile fileCheck(orig2);
    ASSERT_TRUE(fileCheck.open(QIODevice::ReadOnly) && fileCheck.readAll() == "kept");
    fileCheck.close();
    ASSERT_TRUE(QFile::remove(orig2));
    ASSERT_TRUE(QDir().rename(orig2 + QStringLiteral("x"), orig2));
    ASSERT_TRUE(TempFolder::removeIfMatches(orig2, origId2));

    // 4. A1: createUnique returns a handle pinned without FILE_SHARE_DELETE, blocking rename from creation.
    QString pinned;
    TempFolder::DirId pinnedId;
    HANDLE hPinned = INVALID_HANDLE_VALUE;
    ASSERT_TRUE(TempFolder::createUnique(dir.path(), pinned, pinnedId, &hPinned));
    ASSERT_TRUE(hPinned != INVALID_HANDLE_VALUE);
    ASSERT_FALSE(MoveFileW(TempFolder::extendedNativePath(pinned).c_str(),
                           TempFolder::extendedNativePath(pinned + QStringLiteral("x")).c_str()));
    ASSERT_EQ(DWORD(ERROR_SHARING_VIOLATION), GetLastError());
    ASSERT_TRUE(TempFolder::removeByHandle(hPinned));
    CloseHandle(hPinned);
    ASSERT_FALSE(QFileInfo::exists(pinned));

    QString renamed;
    TempFolder::DirId renamedId;
    ASSERT_TRUE(TempFolder::createUnique(dir.path(), renamed, renamedId));
    ASSERT_TRUE(writeFile(renamed + QStringLiteral("/data.txt"), "old"));
    const HANDLE hOld = CreateFileW(TempFolder::extendedNativePath(renamed).c_str(),
                                    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    ASSERT_TRUE(hOld != INVALID_HANDLE_VALUE);
    ASSERT_TRUE(MoveFileW(TempFolder::extendedNativePath(renamed).c_str(),
                          TempFolder::extendedNativePath(renamed + QStringLiteral("x")).c_str()) != FALSE);
    ASSERT_TRUE(QDir().mkdir(renamed) && writeFile(renamed + QStringLiteral("/keep.txt"), "kept"));
    ASSERT_TRUE(TempFolder::readDirId(hOld).matches(renamedId));
    ASSERT_TRUE(TempFolder::removeByHandle(hOld));
    CloseHandle(hOld);
    ASSERT_FALSE(QFileInfo::exists(renamed + QStringLiteral("x")));
    QFile repCheck2(renamed + QStringLiteral("/keep.txt"));
    ASSERT_TRUE(repCheck2.open(QIODevice::ReadOnly) && repCheck2.readAll() == "kept");
}

TEST(LookAssistSamplerProcess, ClipCopyCopiesOnlyIndexedFieldsAndIgnoresLiveWorkerState)
{
    using ClipCopy = LookAssistTempFolderTestAccess::ClipCopy;
    std::vector<frame_index_t> index(2);
    index[0].chunk_num = 1;
    index[0].frame_number = 0;
    index[0].frame_size = 100;
    index[0].frame_offset = 200;
    index[0].frame_time = 1000;
    index[0].block_offset = 50;
    index[1].chunk_num = 2;
    index[1].frame_number = 1;
    index[1].frame_size = 120;
    index[1].frame_offset = 400;
    index[1].frame_time = 2000;
    index[1].block_offset = 80;
    std::vector<uint16_t> lut(MLV_LINEARISE_LUT_ENTRIES, 7);
    lut[MLV_LINEARISE_LUT_ENTRIES - 1] = 42;

    mlvObject_t open = {};
    open.RAWI.raw_info.width = 1920;
    open.RAWI.raw_info.height = 1080;
    open.original_black_level = 2048;
    open.original_white_level = 15000;
    open.IDNT.cameraModel = 0x1234;
    open.filenum = 2;
    open.frames = 2;
    open.dark_frame_offset = 12;
    open.video_index = index.data();
    open.linearise_lut = lut.data();
    // Live worker state that concurrent prefetch threads mutate without synchronization.
    open.raw_uint16_prefetch_worker_busy = 3;
    open.raw_uint16_prefetch_generation = 99;
    open.processed8_prefetch_request_scale = 4;

    const QByteArray expectedDigest = Sampler::clipIndex(&open);
    const ClipCopy copy(open);
    ASSERT_EQ(expectedDigest.toStdString(), Sampler::clipIndex(&copy.clip).toStdString());
    ASSERT_EQ(0, copy.clip.raw_uint16_prefetch_worker_busy);
    ASSERT_EQ(uint32_t(0), copy.clip.raw_uint16_prefetch_generation);
    ASSERT_EQ(0, copy.clip.processed8_prefetch_request_scale);

    // Mutate source arrays after snapshot: ClipCopy's digest remains unchanged.
    index[0].frame_size = 999;
    lut[0] = 555;
    ASSERT_EQ(expectedDigest.toStdString(), Sampler::clipIndex(&copy.clip).toStdString());
}

TEST(LookAssistSamplerProcess, TempFolderPreservesReadOnlyAttributeOnHardLinkedFiles)
{
    using TempFolder = LookAssistTempFolderTestAccess::TempFolder;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString outside = dir.filePath(QStringLiteral("keep.txt"));
    ASSERT_TRUE(writeFile(outside, "keep"));
    ASSERT_TRUE(SetFileAttributesW(TempFolder::extendedNativePath(outside).c_str(), FILE_ATTRIBUTE_READONLY) != FALSE);

    QString created;
    TempFolder::DirId id;
    ASSERT_TRUE(TempFolder::createUnique(dir.path(), created, id));
    const QString linkPath = created + QStringLiteral("/ro.txt");
    ASSERT_TRUE(CreateHardLinkW(TempFolder::extendedNativePath(linkPath).c_str(),
                                TempFolder::extendedNativePath(outside).c_str(), nullptr) != FALSE);

    ASSERT_FALSE(TempFolder::removeIfMatches(created, id));
    const DWORD attrs = GetFileAttributesW(TempFolder::extendedNativePath(outside).c_str());
    ASSERT_TRUE(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0);
    ASSERT_EQ(std::string("keep"), contentOf(outside).toStdString());

    // Clean up read-only attributes so QTemporaryDir removes everything.
    SetFileAttributesW(TempFolder::extendedNativePath(outside).c_str(), FILE_ATTRIBUTE_NORMAL);
    ASSERT_TRUE(TempFolder::removeIfMatches(created, id));
}

TEST(LookAssistSamplerProcess, JobObjectFailsClosedWhenHandleListAttributeUpdateFails)
{
    using JobObject = LookAssistTempFolderTestAccess::JobObject;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    ASSERT_TRUE(size > 0);
    std::vector<char> storage(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    ASSERT_TRUE(InitializeProcThreadAttributeList(list, 2, 0, &size) != FALSE);
    constexpr DWORD_PTR handleListAttribute = 0x00020002;

    // Failure path: modifier clears inheritHandles and lpAttributeList, and CreateProcessW refuses to spawn.
    QProcess failing;
    failing.setProgram(QStringLiteral("cmd.exe"));
    failing.setArguments({QStringLiteral("/c"), QStringLiteral("exit 0")});
    STARTUPINFOEXW startup = {};
    HANDLE inherited[3] = {};
    bool called = false, configured = true;
    failing.setCreateProcessArgumentsModifier([&](QProcess::CreateProcessArguments *a) {
        called = true;
        configured = JobObject::configureChildAttributes(
            list, handleListAttribute, inherited,
            [](LPPROC_THREAD_ATTRIBUTE_LIST, DWORD, DWORD_PTR, PVOID, SIZE_T, PVOID, PSIZE_T) -> BOOL { return FALSE; },
            startup, a);
        ASSERT_FALSE(a->inheritHandles);
        ASSERT_TRUE(a->applicationName == nullptr);
        ASSERT_TRUE(a->arguments == nullptr);
        ASSERT_TRUE(startup.lpAttributeList == nullptr);
        ASSERT_TRUE((a->flags & EXTENDED_STARTUPINFO_PRESENT) != 0);
    });
    failing.start();
    failing.setCreateProcessArgumentsModifier({});
    ASSERT_TRUE(called);
    ASSERT_FALSE(configured);
    ASSERT_TRUE(failing.state() == QProcess::NotRunning);
    ASSERT_EQ(qint64(0), failing.processId());

    // Success path: attribute list is attached and all three standard handles are captured.
    STARTUPINFOEXW okStartup = {};
    STARTUPINFOW base = {};
    base.hStdInput = reinterpret_cast<HANDLE>(uintptr_t(1));
    base.hStdOutput = reinterpret_cast<HANDLE>(uintptr_t(2));
    base.hStdError = reinterpret_cast<HANDLE>(uintptr_t(3));
    QProcess::CreateProcessArguments args = {};
    args.startupInfo = &base;
    args.inheritHandles = true;
    HANDLE okInherited[3] = {};
    DWORD_PTR seenAttr = 0;
    SIZE_T seenBytes = 0;
    const bool ok = JobObject::configureChildAttributes(
        list, handleListAttribute, okInherited,
        [&](LPPROC_THREAD_ATTRIBUTE_LIST, DWORD, DWORD_PTR attr, PVOID, SIZE_T bytes, PVOID, PSIZE_T) -> BOOL {
            seenAttr = attr;
            seenBytes = bytes;
            return TRUE;
        },
        okStartup, &args);
    ASSERT_TRUE(ok);
    ASSERT_EQ(handleListAttribute, seenAttr);
    ASSERT_EQ(sizeof(okInherited), seenBytes);
    ASSERT_TRUE(okStartup.lpAttributeList == list);
    ASSERT_TRUE(args.inheritHandles);
    ASSERT_TRUE(okInherited[0] == base.hStdInput && okInherited[1] == base.hStdOutput && okInherited[2] == base.hStdError);
    DeleteProcThreadAttributeList(list);
}

// The end passes inside the launch itself. QProcess tells that it is starting before it hands the arguments to the modifier and Windows
// makes the child, so the last question before the launch was answered in time and the child is there. It is not taken, and it is ended.
TEST(LookAssistSamplerProcess, AChildThatStartsTooLateIsNotTaken)
{
    for (const bool late : {false, true})
    {
        LookAssistTempFolderTestAccess::JobObject job;
        QProcess child;
        child.setProgram(QStringLiteral("cmd.exe"));
        child.setArguments({QStringLiteral("/c"), QStringLiteral("pause")});   // until its input is closed or it is ended
        bool over = false, stopped = false;
        int asked = 0;
        QObject::connect(&child, &QProcess::stateChanged,
                         [&](QProcess::ProcessState state) { if (state == QProcess::Starting) over = late; });
        const bool taken = job.start(child, [&] { ++asked; return over; }, stopped);
        ASSERT_TRUE(child.processId() > 0);
        const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, DWORD(child.processId()));
        ASSERT_TRUE(process != nullptr);
        job.close();
        ASSERT_EQ(DWORD(WAIT_OBJECT_0), WaitForSingleObject(process, 30000));
        CloseHandle(process);
        child.waitForFinished(30000);
        ASSERT_EQ(2, asked);
        ASSERT_EQ(late, stopped);
        ASSERT_EQ(!late, taken);
    }
}

TEST(LookAssistSamplerProcess, APixelMapJunctionOrReparseCwdFailsClosedWithoutTraversing)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    QString map;
    {
        const PlayerClip open(path);
        map = QString::asprintf("%x_%ix%i", open.clip->IDNT.cameraModel, open.clip->RAWI.raw_info.width,
                                open.clip->RAWI.raw_info.height);
    }
    Process::Options missing;   // if preflight fails to stop, launch returns launch_failed without spawning
    missing.program = QDir::tempPath() + QStringLiteral("/no such sampler.exe");
    const auto child = childFor(path, missing);

    // 1. Dangling .fpm and .bpm junctions: QFileInfo::exists follows the junction and returns false (launch_failed),
    //    whereas GetFileAttributesW sees FILE_ATTRIBUTE_REPARSE_POINT without traversing and fails closed (pixel_map_file).
    for (const bool checkFocus : {true, false})
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString target = dir.filePath(QStringLiteral("gone"));
        ASSERT_TRUE(QDir().mkdir(target));
        const QString linkPath = dir.filePath(map + (checkFocus ? QStringLiteral(".fpm") : QStringLiteral(".bpm")));
        const Junction junction(linkPath, target);
        ASSERT_TRUE(QDir().rmdir(target));

        const ScopedCurrentDir here(dir.path());
        Sampler::Job job = clipJob(path, 2, 1);
        job.receipt.setRawFixesEnabled(true);
        job.receipt.setFocusPixels(checkFocus ? FP_ON : 0);
        job.receipt.setBadPixels(checkFocus ? 0 : 3);
        ASSERT_EQ(std::string("pixel_map_file"), outcomeOf(child, job).fallback.toStdString());
    }

    // 2. Reparse-point current directory: Source::localFolder rejects the junction ancestor before probing the map.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid() && QDir(dir.path()).mkpath(QStringLiteral("real/work")));
    const Junction cwdLink(dir.filePath(QStringLiteral("link")), dir.filePath(QStringLiteral("real")));
    const ScopedCurrentDir here(dir.filePath(QStringLiteral("link/work")));
    Sampler::Job job = clipJob(path, 2, 1);
    job.receipt.setRawFixesEnabled(true);
    job.receipt.setFocusPixels(FP_ON);
    job.receipt.setBadPixels(0);
    ASSERT_EQ(std::string("pixel_map_file"), outcomeOf(child, job).fallback.toStdString());
}

// sol r40 #4: keep a multi-key manual fallback estimate (allSamplesMeasured=false) editable
// without certifying Play; singleton unmeasured fallbacks and failed/empty runs stay dropped.
TEST(LookAssistSamplerProcess, ManualFallbackEstimatePublishesWithoutCertifying)
{
    LookAssistKeyframeCurve emptyCurve;
    ASSERT_FALSE(Sampler::shouldPublishSampledCurve(true, true, emptyCurve));
    ASSERT_FALSE(Sampler::shouldPublishSampledCurve(false, true, sampleCurve()));

    LookAssistKeyframeCurve singleton;
    singleton.keyframes.push_back({0, 10, 6000, 0});
    ASSERT_TRUE(Sampler::shouldPublishSampledCurve(true, true, singleton));
    ASSERT_FALSE(Sampler::shouldPublishSampledCurve(true, false, singleton));

    const LookAssistKeyframeCurve varying = sampleCurve();
    ASSERT_TRUE(varying.isDynamic());
    ASSERT_TRUE(Sampler::shouldPublishSampledCurve(true, true, varying));
    ASSERT_TRUE(Sampler::shouldPublishSampledCurve(true, false, varying));
    ASSERT_FALSE(Sampler::shouldPublishSampledCurve(false, false, varying));
}

// The child's side by hand: the real sampler and its real reply. oneOfOne: in place of its records, one that says it is all of them.
int replyByHand(QCoreApplication &app, bool oneOfOne)
{
    const int pipe = _dup(_fileno(stderr));   // the decoder writes to stderr too
    if (pipe < 0 || !std::freopen("NUL", "w", stderr)) return 16;
    _setmode(pipe, _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
    QFile input;
    if (!input.open(stdin, QIODevice::ReadOnly)) return 17;
    const QByteArray packet = input.readAll();
    QByteArray records;
    const QByteArray response = DynamicLookAssistWorker::sample(
        app, packet, app.arguments().at(2), Source::fingerprint, sampleXml,
        [&records](int completed, int total) { records += Frames::progress(completed, total); });
    if (response.isEmpty()) return 18;
    const QByteArray stream = (oneOfOne ? Frames::progress(1, 1) : records) + Frames::reply(response);
    return _write(pipe, stream.constData(), unsigned(stream.size())) == stream.size() ? 0 : 19;
}

int lookAssistSamplerTestChild(int argc, char **argv)
{
    if (argc == 3 && qstrcmp(argv[1], testPlayerOption) == 0) return samplerTestPlayer(argc, argv);
    if (argc < 2 || QString::fromLocal8Bit(argv[1]) != Process::option()) return -1;
    writeFile(QString::fromLocal8Bit(qgetenv(childLogName)), ChildId::ownLine(), QIODevice::Append);
    const QByteArray mode = qgetenv(childModeName);
    const auto send = [](const QByteArray &bytes) {
        _setmode(_fileno(stderr), _O_BINARY);
        std::fwrite(bytes.constData(), 1, size_t(bytes.size()), stderr);
        std::fflush(stderr);
    };
    if (mode == "exit") return 3;
    if (mode == "nothing") return 0;
    if (mode == "garbage") { send("not a reply"); return 0; }
    if (mode == "crash") TerminateProcess(GetCurrentProcess(), 0xC0000005u);
    if (mode == "stall") send(Frames::progress(1, 5));
    if (mode == "stall" || mode == "silent") { Sleep(60000); return 0; }
    // This executable's main() switched the dialogs off; MLVApp's does not.
    if (mode == "fault" || mode == "abort" || mode == "no dialogs") SetErrorMode(0);
    // From here on as in MLVApp's main().
    if (argc != 3 || !Process::useChildSettings()) return 14;
    QCoreApplication app(argc, argv);
    if (mode == "own total" || mode == "one of one") return replyByHand(app, mode == "one of one");
    const auto parts = mode == "written" ? writtenDuringSampling
        : mode == "segment" ? segmentDuringSampling
        : mode == "nomap" ? fingerprintWithNoMapInReach
        : mode == "noisy" ? noisyFingerprint
        : mode == "slow reply" ? slowToReply
        : mode == "no dialogs" ? fingerprintWithNoDialogs
        : mode == "fault" ? faultsWhileSampling
        : mode == "abort" ? abortsWhileSampling
                          : Source::fingerprint;
    return Process::serve(app, parts, sampleXml) ? 0 : 15;
}

#else

int lookAssistSamplerTestChild(int, char **) { return -1; }

#endif // Q_OS_WIN
