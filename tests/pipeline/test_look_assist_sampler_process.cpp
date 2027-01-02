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
#include "../../src/batch/ReceiptLoader.h"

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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <QtCore/private/qabstractfileengine_p.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <tlhelp32.h>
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
        + "</focusPixels><badPixels>" + QByteArray::number(receipt.badPixels()) + "</badPixels></receipt>";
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

// While a thread is named here, new on it refuses anything larger than one word, once: the unwinding after that needs memory again.
std::atomic<DWORD> refusedThread{0};
std::atomic<int> refusedAllocations{0};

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

// The child has read the whole request by now. It says so, and samples once the player waits for its end and reads nothing until then.
const QString requestIsHere = QStringLiteral(".request");
const QString playerWaits = QStringLiteral(".waits");
QByteArray fingerprintOnceThePlayerWaits(const QString &path)
{
    static bool told = false;
    const QString log = QString::fromLocal8Bit(qgetenv(childLogName));
    if (!told)
    {
        told = writeFile(log + requestIsHere, "");
        for (int look = 0; look < 3000 && !QFile::exists(log + playerWaits); ++look) Sleep(10);
    }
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

// The end of a record that no child gave the curve for.
const QString noChildTimes = QStringLiteral(
    " launch_ms=-1 first_sample_ms=-1 last_sample_ms=-1 samples=-1 child_cpu_ms=-1 child_read_mb=-1");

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
    ASSERT_TRUE(arm.result.recordFields().endsWith(noChildTimes));
}

} // namespace

// Asked by every operator new(size_t) of this program: pipeline_tests.pro links with --wrap=_Znwy, and curve_engine_faults.cpp defines
// that function. The Qt and runtime libraries keep theirs.
void look_assist_sampler_faults::beforeOperatorNew(std::size_t size)
{
    if (size <= sizeof(void *)) return;
    const DWORD refused = refusedThread.load(std::memory_order_relaxed);
    if (!refused || refused != GetCurrentThreadId()) return;
    refusedThread = 0;
    ++refusedAllocations;
    throw std::bad_alloc();
}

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
    const auto digest = [](const Arm &arm) {
        return arm.result.recordFields().section(QStringLiteral("curve_sha256="), 1).section(QLatin1Char(' '), 0, 0);
    };
    ASSERT_EQ(64, static_cast<int>(digest(child).size()));
    ASSERT_EQ(digest(here).toStdString(), digest(child).toStdString());
    ASSERT_TRUE(child.result.recordFields().startsWith(QStringLiteral("mode=child fallback=none elapsed_ms=")));
    // Where the child's time went: behind the older fields, in this order.
    QStringList names;
    for (const QString &field : child.result.recordFields().split(QLatin1Char(' '))) names << field.section(QLatin1Char('='), 0, 0);
    ASSERT_EQ(std::string("mode fallback elapsed_ms curve_sha256 launch_ms first_sample_ms last_sample_ms samples child_cpu_ms child_read_mb"),
              names.join(QLatin1Char(' ')).toStdString());
    const Sampler::ChildTimes &times = child.result.child;
    ASSERT_TRUE(times.launchMs != -1 && times.launchMs <= times.firstSampleMs && times.firstSampleMs <= times.lastSampleMs
                && times.lastSampleMs <= child.result.elapsedMs);
    ASSERT_EQ(qint64(child.progress.size()), times.samples);
    ASSERT_TRUE(times.cpuMs >= 1);    // it repaired several frames
    ASSERT_TRUE(times.readMb > 0);   // and it read them from a clip of several MB
    ASSERT_TRUE(child.result.recordFields().endsWith(
        QStringLiteral(" launch_ms=%1 first_sample_ms=%2 last_sample_ms=%3 samples=%4 child_cpu_ms=%5 child_read_mb=%6")
            .arg(times.launchMs).arg(times.firstSampleMs).arg(times.lastSampleMs).arg(times.samples).arg(times.cpuMs).arg(times.readMb)));
    ASSERT_TRUE(here.result.recordFields().endsWith(noChildTimes));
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

    // The times that an outcome tells are moved to the start of the task. The largest one stays the largest, an unknown one unknown.
    const Arm timed = runArm(job, [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
        Sampler::IsolatedOutcome outcome{reference.result.curve, QString(), 1, 1, true};
        outcome.times.firstSampleMs = outcome.times.lastSampleMs = INT64_MAX;
        outcome.calledMs = 100;
        return outcome;
    });
    ASSERT_TRUE(timed.result.sampledInChild);
    ASSERT_EQ(qint64(-1), timed.result.child.launchMs);
    ASSERT_EQ(qint64(INT64_MAX), timed.result.child.firstSampleMs);
    ASSERT_EQ(qint64(INT64_MAX), timed.result.child.lastSampleMs);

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

// The lines of the launches are written on another thread, which the player never waits for. After this, those of every launch that has
// returned are written, or this is false.
bool waitForLogs()
{
    for (int i = 0; Process::logsUnderWay().load() > 0 && i < 30000; ++i) QThread::msleep(1);
    return Process::logsUnderWay().load() == 0;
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
        ASSERT_TRUE(waitForLogs());   // or a line could come after the end of this and be missed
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

/* LOOK-ASSIST-SAMPLER-FINISH-TIME-1: the player reads all records at once here, and is then held up by the first one. All of them
 * were there at the same time, so the times of the first and of the last one are the same, and that time was over before the player
 * was held up. A caller without a callback gets its curve as well. */
TEST(LookAssistSamplerProcess, WhatThePlayerDoesWithARecordIsNotTheTimeOfTheNext)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("children.txt"));
    const ScopedEnv logName(childLogName, log.toLocal8Bit());
    const ScopedEnv childMode(childModeName, "handshake");
    int counted = 0;
    bool ended = false;
    qint64 told = -1;
    QElapsedTimer clock;
    clock.start();   // before the call, so no time of the call is later than this clock says
    const auto outcome = outcomeOf(child, clipJob(path, 2, 1),
                                   [&] {
                                       // Before the child has the whole request, a wait for its end would wait for nothing.
                                       if (ended || !QFile::exists(log + requestIsHere)) return false;
                                       QFile file(log);
                                       bool gone = false;
                                       const HANDLE process = file.open(QIODevice::ReadOnly)
                                           ? ChildId::fromLine(file.readAll()).open(SYNCHRONIZE, &gone) : nullptr;
                                       if (!process) return false;
                                       writeFile(log + playerWaits, "");
                                       ended = WaitForSingleObject(process, 60000) == WAIT_OBJECT_0;
                                       CloseHandle(process);
                                       return false;
                                   },
                                   [&](int, int) {
                                       if (++counted != 1) return;
                                       told = clock.elapsed();
                                       QThread::msleep(300);
                                   });
    ASSERT_TRUE(ended);
    ASSERT_EQ(std::string(), outcome.fallback.toStdString());
    ASSERT_TRUE(counted >= 2);
    ASSERT_EQ(qint64(counted), outcome.times.samples);
    ASSERT_TRUE(outcome.times.launchMs != -1 && outcome.times.launchMs <= outcome.times.firstSampleMs);
    ASSERT_EQ(outcome.times.firstSampleMs, outcome.times.lastSampleMs);
    ASSERT_TRUE(outcome.times.lastSampleMs <= told);

    const auto silent = outcomeOf(child, clipJob(path, 2, 1), [] { return false; }, Sampler::ProgressCallback());
    ASSERT_EQ(std::string(), silent.fallback.toStdString());
    ASSERT_TRUE(silent.curve.keyframes == outcome.curve.keyframes);
    ASSERT_EQ(outcome.times.samples, silent.times.samples);
}

/* The first sample comes alone. The others are read only after the child has ended, 300 ms later or more, because the player is held up
 * until then. The read of an ended child is the last one, and it counts like any other: last_sample_ms is the time of that read. */
TEST(LookAssistSamplerProcess, SamplesThatComeWithTheEndOfTheChildSetTheTimeOfTheLast)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("children.txt"));
    const ScopedEnv logName(childLogName, log.toLocal8Bit());
    const ScopedEnv childMode(childModeName, "first alone");
    int counted = 0, alone = 0;
    bool ended = false;
    qint64 heldFor = -1, told = -1;
    QElapsedTimer clock;
    clock.start();   // before the call, so no time of the call is later than this clock says
    const auto outcome = outcomeOf(child, clipJob(path, 2, 1),
                                   [&] {
                                       if (!counted || alone) return false;
                                       QElapsedTimer held;
                                       held.start();
                                       alone = counted;
                                       QFile file(log);
                                       bool gone = false;
                                       const HANDLE process = file.open(QIODevice::ReadOnly)
                                           ? ChildId::fromLine(file.readAll()).open(SYNCHRONIZE, &gone) : nullptr;
                                       if (!process) return false;
                                       writeFile(log + playerWaits, "");
                                       ended = WaitForSingleObject(process, 60000) == WAIT_OBJECT_0;
                                       CloseHandle(process);
                                       QThread::msleep(300);
                                       heldFor = held.elapsed();
                                       return false;
                                   },
                                   [&](int, int) { if (++counted == 2) told = clock.elapsed(); });
    ASSERT_TRUE(ended);
    ASSERT_EQ(1, alone);
    ASSERT_EQ(std::string(), outcome.fallback.toStdString());
    ASSERT_TRUE(counted >= 2);
    ASSERT_EQ(qint64(counted), outcome.times.samples);
    ASSERT_TRUE(heldFor >= 290);
    ASSERT_TRUE(outcome.times.launchMs != -1 && outcome.times.launchMs <= outcome.times.firstSampleMs);
    ASSERT_TRUE(outcome.times.lastSampleMs - outcome.times.firstSampleMs >= heldFor);
    ASSERT_TRUE(outcome.times.lastSampleMs <= told);
}

/* The key on ac56540a: the record counts from the start of the task. The time between that start and the call of the isolated sampler
 * belongs to it, whoever held the thread up in between, and what is not known stays unknown. */
TEST(LookAssistSamplerProcess, TheTimesOfAChildCountFromTheStartOfTheTask)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const Sampler::Job job = clipJob(path, 2, 1);

    // The child itself, called 2 seconds after the sampler had its last look at the clock.
    const auto child = childFor(path);
    const Arm late = runArm(job, [&](const Sampler::Job &sent, const std::function<bool()> &cancelled, const Sampler::ProgressCallback &progress) {
        QThread::msleep(2000);
        return child(sent, cancelled, progress);
    });
    ASSERT_EQ(std::string("none"), late.result.fallback.toStdString());
    ASSERT_TRUE(late.result.sampledInChild);
    const Sampler::ChildTimes &real = late.result.child;
    ASSERT_TRUE(real.launchMs >= 2000);
    ASSERT_TRUE(real.launchMs <= real.firstSampleMs && real.firstSampleMs <= real.lastSampleMs && real.lastSampleMs <= late.result.elapsedMs);

    // The literal numbers of the key: 10, 20 and 30 ms after a call that came 100 ms after the start.
    const Arm told = runArm(job, [&](const Sampler::Job &, const std::function<bool()> &, const Sampler::ProgressCallback &) {
        Sampler::IsolatedOutcome outcome{late.result.curve, QString(), 1, 1, true};
        outcome.times.launchMs = 10;
        outcome.times.firstSampleMs = 20;
        outcome.times.lastSampleMs = 30;
        outcome.calledMs = 100;
        return outcome;
    });
    ASSERT_TRUE(told.result.sampledInChild);
    ASSERT_EQ(std::string("launch_ms=110 first_sample_ms=120 last_sample_ms=130 samples=-1 child_cpu_ms=-1 child_read_mb=-1"),
              told.result.recordFields().section(QLatin1Char(' '), 4).toStdString());
}

/* The key on bbeea242: launch_ms ends when the child has started. The player asks whether to stop directly before the start (its fifth
 * question here) and directly after it (the sixth). Two seconds in the first belong to launch_ms, two seconds in the second do not. The
 * limits have a clock of their own, which goes on in both, and with it the time of the first sample. */
TEST(LookAssistSamplerProcess, TheLaunchTimeOfAChildEndsWithItsStart)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    for (const int question : {5, 6})
    {
        int asked = 0;
        qint64 askedAt = -1, heldFor = -1;
        QElapsedTimer clock;
        clock.start();   // before the call, so no time of the call is later than this clock says
        const auto outcome = outcomeOf(child, clipJob(path, 2, 1), [&] {
            if (++asked != question) return false;
            askedAt = clock.elapsed();
            QElapsedTimer held;
            held.start();
            QThread::msleep(2000);
            heldFor = held.elapsed();
            return false;
        });
        ASSERT_EQ(std::string(), outcome.fallback.toStdString());
        ASSERT_TRUE(heldFor >= 1900);
        ASSERT_TRUE(outcome.times.launchMs != -1);
        if (question == 5) ASSERT_TRUE(outcome.times.launchMs >= heldFor);
        else ASSERT_TRUE(outcome.times.launchMs <= askedAt);
        ASSERT_TRUE(outcome.times.firstSampleMs >= outcome.times.launchMs && outcome.times.firstSampleMs >= heldFor);
    }
}

/* The key on ac56540a: the log says when the first and the last sample were seen, in the numbers that the limits were asked with. On a
 * fake clock, over every time input of the wait: how long one wait may be, how long the player is held up after it, when the first
 * sample comes, and how far apart the samples are, on both sides of both limits. */
TEST(LookAssistSamplerProcess, TheLogHasTheTimesThatTheLimitsWereAskedWith)
{
    constexpr int firstMs = 1200, nextMs = 600;
    int points = 0, whole = 0;
    for (int most : {1, 7, 20, 250})
        for (int held : {0, 3, 40, 599})
            for (int first = firstMs - 300; first <= firstMs + 300; first += 50)
                for (int gap = 0; gap <= nextMs + 300; gap += 50)
                {
                    ++points;
                    DynamicLookAssistSilence silence(firstMs, nextMs);
                    ASSERT_EQ(qint64(-1), silence.firstSeenMs());
                    ASSERT_EQ(qint64(-1), silence.lastSeenMs());
                    std::vector<qint64> reads;   // those that brought a sample
                    qint64 now = 0;
                    quint32 records = 0;
                    while (records < 4)
                    {
                        now += silence.waitMs(now, most) + held;
                        if (!silence.late(now).isEmpty()) break;
                        const quint32 there = now < first ? 0 : gap ? quint32(qMin<qint64>(4, 1 + (now - first) / gap)) : 4;
                        if (there != records) reads.push_back(now);
                        silence.seen(now, records = there);
                    }
                    ASSERT_EQ(reads.empty() ? qint64(-1) : reads.front(), silence.firstSeenMs());
                    ASSERT_EQ(reads.empty() ? qint64(-1) : reads.back(), silence.lastSeenMs());
                    if (records < 4) continue;
                    ++whole;
                    ASSERT_TRUE(reads.front() < firstMs);
                    for (size_t at = 1; at < reads.size(); ++at) ASSERT_TRUE(reads[at] - reads[at - 1] < nextMs);
                }
    ASSERT_EQ(4 * 4 * 13 * 19, points);
    ASSERT_TRUE(whole > points / 10 && whole < points / 2);
}

/* The key on ac56540a: the times are for the log only, so no failed allocation for them may end the player. Nothing here catches one
 * while the player waits for the child. From its first look at the child on, this thread gets no memory from new for anything that is
 * larger than the one word in which the samples are counted: first with a child that says nothing, then until the last sample is there. */
TEST(LookAssistSamplerProcess, TheWaitForTheChildAllocatesNothingForTheLog)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const auto child = childFor(path);
    bool works = false;   // the refusal itself: without it nothing below would show a thing
    refusedThread = GetCurrentThreadId();
    try
    {
        void *volatile memory = ::operator new(24);
        ::operator delete(memory);
    }
    catch (const std::bad_alloc &) { works = true; }
    refusedThread = 0;
    ASSERT_TRUE(works);
    for (const char *mode : {"silent", ""})
    {
        const ScopedEnv childMode(childModeName, mode);
        const bool silent = *mode;
        Sampler::Job job = clipJob(path, 2, 1);
        job.generation = 1;
        Sampler::IsolatedOutcome outcome;
        int looks = 0, counted = 0, total = 0;
        bool escaped = false;
        refusedAllocations = 0;
        onASamplerThread([&] {
            try
            {
                // The sixth query is the first one after the launch: the five before it precede it.
                outcome = child(job,
                                [&] {
                                    ++looks;
                                    const bool over = silent && looks > 25;
                                    refusedThread = looks >= 6 && !over && (!total || counted < total) ? GetCurrentThreadId() : 0;
                                    return over;
                                },
                                [&](int, int all) {
                                    total = all;
                                    if (++counted == total) refusedThread = 0;
                                });
            }
            catch (const std::bad_alloc &) { escaped = true; }
            refusedThread = 0;
        });
        ASSERT_FALSE(escaped);
        ASSERT_EQ(0, refusedAllocations.load());
        ASSERT_TRUE(looks > 6);
        ASSERT_EQ(std::string(), outcome.fallback.toStdString());
        ASSERT_EQ(silent, outcome.curve.isEmpty());
        ASSERT_EQ(silent ? qint64(-1) : qint64(counted), outcome.times.samples);
        ASSERT_EQ(silent, counted == 0);
    }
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
    ASSERT_TRUE(arm.result.recordFields().endsWith(noChildTimes));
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
    using ChildPriority = DynamicLookAssistProcess::ChildPriority;
    using LaunchLog = DynamicLookAssistProcess::LaunchLog;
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
        Sampler::ChildTimes times;
        job.readUse(times);   // there is no job yet: what cannot be read stays unknown
        ASSERT_TRUE(times.cpuMs == -1 && times.readMb == -1);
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

// The launch itself takes two seconds here, inside QProcess::start(), and so does the answer to the question after it. The time that the
// log takes for the end of the launch has the first two whole and nothing of the others.
TEST(LookAssistSamplerProcess, ASlowStartOfAChildCountsWhole)
{
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::duration time) { return std::chrono::duration_cast<std::chrono::milliseconds>(time).count(); };
    LookAssistTempFolderTestAccess::JobObject job;
    QProcess child;
    child.setProgram(QStringLiteral("cmd.exe"));
    child.setArguments({QStringLiteral("/c"), QStringLiteral("pause")});   // until its input is closed or it is ended
    bool stopped = false;
    int asked = 0;
    Clock::time_point holdFrom, holdTo, askedAt;
    QObject::connect(&child, &QProcess::stateChanged, [&](QProcess::ProcessState state) {
        if (state != QProcess::Starting) return;
        holdFrom = Clock::now();
        QThread::msleep(2000);
        holdTo = Clock::now();
    });
    const bool taken = job.start(child, [&] {
        if (++asked == 2)
        {
            askedAt = Clock::now();
            QThread::msleep(2000);
        }
        return false;
    }, stopped);
    job.close();
    child.waitForFinished(30000);
    ASSERT_TRUE(taken && !stopped);
    ASSERT_EQ(2, asked);
    ASSERT_TRUE(ms(holdTo - holdFrom) >= 1900);
    ASSERT_TRUE(job.startedAt >= holdTo);
    ASSERT_TRUE(job.startedAt <= askedAt);
}

// ---- LOOK-ASSIST-SAMPLER-YIELDS-TO-PLAY-1: while Play is on, the child runs below the normal class, unless it is silent for long

namespace {

using PlayFlag = std::shared_ptr<std::atomic<bool>>;

PlayFlag playFlag(bool on) { return std::make_shared<std::atomic<bool>>(on); }

// The class of this test process, which a child without a class of its own inherits when it is below normal. A scheduled task can
// have started the tests there.
struct ScopedOwnClass
{
    const DWORD before = GetPriorityClass(GetCurrentProcess());
    const bool set;
    explicit ScopedOwnClass(DWORD wanted)
        : set(SetPriorityClass(GetCurrentProcess(), wanted) && GetPriorityClass(GetCurrentProcess()) == wanted) {}
    ScopedOwnClass(const ScopedOwnClass &) = delete;
    ScopedOwnClass &operator=(const ScopedOwnClass &) = delete;
    ~ScopedOwnClass() { SetPriorityClass(GetCurrentProcess(), before); }
};

/* One run of a real child that logs its class when it has read its whole request, sends one sample and then sleeps. So the sample is no
 * older than the request, and the class that it was taken at is the logged one. It is watched from the questions that run() asks: the sixth comes
 * directly after the launch, the seventh is the first of the wait, and each pass of the wait asks one. The class is read from a
 * handle of that very child. onSample is called once, at the sample. pass is called at each question after it, with the class, until it
 * says that enough was seen. The number of passes is fixed, so a run that never shows it ends and fails. Nothing is asserted on the
 * sampler thread. */
struct ClassWatch
{
    DWORD launchClass = 0;                         // given to the child directly after its launch; 0: it keeps what it has
    // Called at the seventh question, with a clock that was started at the fifth: just after the one of run().
    std::function<void(const QElapsedTimer &)> beforeFirstWait = [](const QElapsedTimer &) {};
    std::function<void()> onSample = [] {};
    std::function<bool(DWORD)> pass;

    DWORD beforeRequest = 0;                        // at the seventh question: the request is sent, and no pass has done anything yet
    DWORD atSample = 0;
    DWORD atRequest = 0;                            // the child's own class, as it logged it before that sample; 0: it logged none
    bool enough = false;
    std::string lines;                              // of the launch on this process's stderr, with N for each time
    Sampler::IsolatedOutcome outcome;

    void run(const QString &path, const Process::Options &options)
    {
        QTemporaryDir dir;
        const QString log = dir.filePath(QStringLiteral("children.txt"));
        const ScopedEnv mode(childModeName, "own class");
        const ScopedEnv logName(childLogName, log.toLocal8Bit());
        struct Child
        {
            HANDLE handle = nullptr;
            ~Child() { if (handle) CloseHandle(handle); }
        } child;
        // The child logs itself as it starts. This holds run() until then, so what is read is what run() did before the question.
        const auto open = [&] {
            for (int i = 0; !child.handle && i < 1500; ++i)
            {
                const QByteArray line = contentOf(log);
                bool gone = false;
                if (line.endsWith('\n')) child.handle = ChildId::fromLine(line).open(PROCESS_SET_INFORMATION, &gone);
                if (!child.handle) QThread::msleep(20);
            }
        };
        const auto classNow = [&]() -> DWORD { return child.handle ? GetPriorityClass(child.handle) : 0; };
        int questions = 0, passes = 0;
        bool sampled = false;
        QElapsedTimer clock;
        const auto sampler = childFor(path, options);
        const QByteArray text = stderrOf([&] {
            outcome = outcomeOf(sampler, clipJob(path, 2, 1),
                [&] {
                    ++questions;
                    if (questions == 5) clock.start();
                    if (questions == 6) open();
                    if (questions == 6 && launchClass) SetPriorityClass(child.handle, launchClass);
                    if (questions == 7)
                    {
                        beforeRequest = classNow();
                        beforeFirstWait(clock);
                    }
                    if (!sampled) return false;
                    enough = pass(classNow());
                    return enough || ++passes >= 500;
                },
                [&](int, int) {
                    if (sampled) return;
                    sampled = true;
                    atSample = classNow();
                    const QList<QByteArray> logged = contentOf(log).split('\n');
                    // the child itself, its class, and the end of the last line
                    atRequest = logged.size() == 3 ? DWORD(logged.at(1).toULong()) : 0;
                    onSample();
                });
        });
        lines = QString::fromStdString(markedLines(text))
            .replace(QRegularExpression(QStringLiteral("at_ms=\\d+")), QStringLiteral("at_ms=N")).toStdString();
    }
};

// Stand-ins for SetPriorityClass. They are asked on the sampler thread.
std::atomic<int> classCalls{0};
std::atomic<int> refusalsLeft{0};

BOOL WINAPI countedClass(HANDLE process, DWORD wanted)
{
    ++classCalls;
    return SetPriorityClass(process, wanted);
}

BOOL WINAPI refusedClass(HANDLE, DWORD)
{
    ++classCalls;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

// Sets the class late: a child that already has its request gets the time to say so first. One that still waits for it says nothing.
BOOL WINAPI lateClass(HANDLE process, DWORD wanted)
{
    const QString log = QString::fromLocal8Bit(qgetenv(childLogName));
    for (int i = 0; i < 150 && contentOf(log).count('\n') < 2; ++i) QThread::msleep(20);
    return countedClass(process, wanted);
}

// Lets the child go down, and refuses the way back as often as refusalsLeft says.
BOOL WINAPI stickyClass(HANDLE process, DWORD wanted)
{
    if (wanted == BELOW_NORMAL_PRIORITY_CLASS || refusalsLeft-- <= 0) return countedClass(process, wanted);
    return refusedClass(process, wanted);
}

// Says that it worked and changes nothing, as Windows does for a process in a job with a class of its own.
BOOL WINAPI silentlyIgnoredClass(HANDLE, DWORD)
{
    ++classCalls;
    return TRUE;
}

// A process that waits until its input is closed. Its class can be anything, because it needs no processor time.
struct IdleProcess
{
    QProcess process;
    HANDLE handle = nullptr;
    IdleProcess()
    {
        process.start(QStringLiteral("cmd.exe"), {QStringLiteral("/c"), QStringLiteral("pause")});
        ASSERT_TRUE(process.waitForStarted(30000));
        handle = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(process.processId()));
        ASSERT_TRUE(handle != nullptr);
    }
    ~IdleProcess()
    {
        if (handle) CloseHandle(handle);
        process.kill();
        process.waitForFinished(30000);
    }
    DWORD now() const { return GetPriorityClass(handle); }
};

// The name of a launch, for the lines of a class that is changed without one.
QString idleLaunch() { return QStringLiteral("sampler_%1_").arg(QCoreApplication::applicationPid()) + QString(32, QLatin1Char('a')); }

} // namespace

// Row A. The class is there before the child gets its request, so no sample is taken above it during Play.
TEST(LookAssistSamplerProcess, AChildGivesWayToAPlayThatIsOnBeforeItsLaunch)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    ClassWatch watch;
    watch.pass = [](DWORD) { return true; };
    watch.run(path, Process::yieldingTo(playFlag(true)));
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.beforeRequest);
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.atRequest);
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.atSample);
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=N"), watch.lines);
}

// The same with a class that is set late: the request still comes after it. The wait in lateClass proves nothing; without it a request
// that is sent too early could go unseen.
TEST(LookAssistSamplerProcess, AChildThatGivesWayGetsItsRequestAfterItsClass)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    Process::Options options = Process::yieldingTo(playFlag(true));
    options.setPriorityClass = lateClass;
    classCalls = 0;
    ClassWatch watch;
    watch.pass = [](DWORD) { return true; };
    watch.run(path, options);
    ASSERT_EQ(1, classCalls.load());
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.atRequest);

    // The child says so for a whole request only. One byte and the end of the input is none.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString log = dir.filePath(QStringLiteral("children.txt"));
    const ScopedEnv mode(childModeName, "own class");
    const ScopedEnv logName(childLogName, log.toLocal8Bit());
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), {Process::option(), path});
    ASSERT_TRUE(child.waitForStarted(30000));
    child.write(QByteArray(1, '\0'));
    child.closeWriteChannel();
    const bool ended = child.waitForFinished(30000);
    if (!ended) child.kill();
    child.waitForFinished(30000);
    ASSERT_TRUE(ended);
    ASSERT_EQ(20, child.exitCode());
    ASSERT_EQ(1, int(contentOf(log).count('\n')));   // the child itself, and no class
    ASSERT_TRUE(child.readAllStandardError().isEmpty());
}

// Row B, also for a child that was started in a class above normal: it gets that one back, not the normal one.
TEST(LookAssistSamplerProcess, AChildGetsItsOwnClassBackWhenPlayStops)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    struct Launch { DWORD given, expected; const char *lines; };
    const Launch launches[] = {
        {0, NORMAL_PRIORITY_CLASS,
         "priority=below_normal from=normal at_ms=N\npriority=normal at_ms=N reason=play_stopped"},
        {ABOVE_NORMAL_PRIORITY_CLASS, ABOVE_NORMAL_PRIORITY_CLASS,
         "priority=below_normal from=above_normal at_ms=N\npriority=above_normal at_ms=N reason=play_stopped"},
    };
    for (const Launch &launch : launches)
    {
        const PlayFlag playing = playFlag(true);
        ClassWatch watch;
        watch.launchClass = launch.given;
        watch.onSample = [&] { playing->store(false); };
        watch.pass = [&](DWORD now) { return now == launch.expected; };
        watch.run(path, Process::yieldingTo(playing));
        ASSERT_TRUE(watch.enough);
        ASSERT_EQ(std::string(launch.lines), watch.lines);
        ASSERT_TRUE(watch.outcome.curve.isEmpty() && watch.outcome.fallback.isEmpty());   // cancelled, and nothing else
    }
}

// Row C.
TEST(LookAssistSamplerProcess, AChildGivesWayToAPlayThatStartsAfterItsLaunch)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    const PlayFlag playing = playFlag(false);
    ClassWatch watch;
    watch.onSample = [&] { playing->store(true); };
    watch.pass = [](DWORD now) { return now == BELOW_NORMAL_PRIORITY_CLASS; };
    watch.run(path, Process::yieldingTo(playing));
    ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), watch.beforeRequest);
    ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), watch.atSample);
    ASSERT_TRUE(watch.enough);
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=N"), watch.lines);
}

// Row D. Without a Play, and for a caller that names none, nothing is set and nothing is said.
TEST(LookAssistSamplerProcess, AChildKeepsItsClassWhileNothingPlays)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    for (const PlayFlag &playing : {playFlag(false), PlayFlag()})
    {
        Process::Options options = Process::yieldingTo(playing);
        options.setPriorityClass = countedClass;
        classCalls = 0;
        int passes = 0, others = 0;
        ClassWatch watch;
        watch.pass = [&](DWORD now) { if (now != NORMAL_PRIORITY_CLASS) ++others; return ++passes == 10; };
        watch.run(path, options);
        ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), watch.beforeRequest);
        ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), watch.atSample);
        ASSERT_TRUE(watch.enough);
        ASSERT_EQ(0, others);
        ASSERT_EQ(0, classCalls.load());
        ASSERT_EQ(std::string(), watch.lines);
    }
}

// Row E. A player that runs below normal itself has a child there too. No Play and no end of one raises it.
TEST(LookAssistSamplerProcess, AChildStartedBelowNormalIsNeverRaised)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(BELOW_NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    const PlayFlag playing = playFlag(true);
    Process::Options options = Process::yieldingTo(playing);
    options.setPriorityClass = countedClass;
    classCalls = 0;
    int passes = 0, others = 0;
    ClassWatch watch;
    watch.pass = [&](DWORD now) {
        if (now != BELOW_NORMAL_PRIORITY_CLASS) ++others;
        if (++passes == 10) playing->store(false);
        return passes == 20;
    };
    watch.run(path, options);
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.beforeRequest);
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.atSample);
    ASSERT_TRUE(watch.enough);
    ASSERT_EQ(0, others);
    ASSERT_EQ(0, classCalls.load());
    ASSERT_EQ(std::string(), watch.lines);
}

// Row F. The child keeps its class, that is said once, and the sampling is what it is without a Play.
TEST(LookAssistSamplerProcess, AChildThatCannotGiveWaySaysSoOnceAndSamplesAsBefore)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    const Sampler::Job job = clipJob(path, 2, 1);
    const auto reference = outcomeOf(childFor(path), job);
    ASSERT_FALSE(reference.curve.isEmpty());
    Process::Options options = Process::yieldingTo(playFlag(true));
    options.setPriorityClass = refusedClass;
    classCalls = 0;
    const auto child = childFor(path, options);
    Sampler::IsolatedOutcome outcome;
    const QByteArray text = stderrOf([&] { outcome = outcomeOf(child, job); });
    ASSERT_EQ(std::string("priority_not_set error=5"), markedLines(text));
    ASSERT_EQ(1, classCalls.load());
    ASSERT_EQ(std::string(), outcome.fallback.toStdString());
    ASSERT_EQ(reference.curve.serialize().toStdString(), outcome.curve.serialize().toStdString());
    ASSERT_TRUE(reference.curve.keyframes == outcome.curve.keyframes);
}

// Row G, on a fake clock: one ms before the half and at it, before the first sample and between two, and the next sample clears it.
TEST(LookAssistSamplerProcess, HalfOfTheSilenceLimitCountsFromTheLastSample)
{
    DynamicLookAssistSilence silence(1200, 600);
    ASSERT_FALSE(silence.halfPassed(0));
    ASSERT_FALSE(silence.halfPassed(599));
    ASSERT_TRUE(silence.halfPassed(600));
    ASSERT_TRUE(silence.halfPassed(1200));
    silence.seen(700, 1);
    ASSERT_FALSE(silence.halfPassed(700));
    ASSERT_FALSE(silence.halfPassed(999));
    ASSERT_TRUE(silence.halfPassed(1000));
    silence.seen(1100, 1);   // a look without a new sample
    ASSERT_TRUE(silence.halfPassed(1100));
    silence.seen(1200, 2);
    ASSERT_FALSE(silence.halfPassed(1499));
    ASSERT_TRUE(silence.halfPassed(1500));

    const DynamicLookAssistSilence odd(601, 600);
    ASSERT_FALSE(odd.halfPassed(300));
    ASSERT_TRUE(odd.halfPassed(301));
    ASSERT_TRUE(odd.halfPassed(std::numeric_limits<qint64>::max()));

    DynamicLookAssistSilence defaults(Process::Options().firstSampleMs, Process::Options().noProgressMs);
    ASSERT_FALSE(defaults.halfPassed(59999));
    ASSERT_TRUE(defaults.halfPassed(60000));
    defaults.seen(60000, 1);
    ASSERT_FALSE(defaults.halfPassed(89999));
    ASSERT_TRUE(defaults.halfPassed(90000));
}

/* The same clock on a real process, which has every class in turn. Giving way ends at half of the limit and begins again with the next
 * sample. A class at or under below normal is left alone. Each change is one call and one line. */
TEST(LookAssistSamplerProcess, ASilentChildGetsItsClassBackUntilTheNextSample)
{
    using ChildPriority = LookAssistTempFolderTestAccess::ChildPriority;
    using LaunchLog = LookAssistTempFolderTestAccess::LaunchLog;
    IdleProcess child;
    struct Case { DWORD own; const char *name; };   // no name: left alone
    // Without a privilege Windows gives HIGH for REALTIME, so that one is not in the list.
    for (const Case &one : {Case{IDLE_PRIORITY_CLASS, nullptr}, Case{BELOW_NORMAL_PRIORITY_CLASS, nullptr},
                            Case{NORMAL_PRIORITY_CLASS, "normal"}, Case{ABOVE_NORMAL_PRIORITY_CLASS, "above_normal"},
                            Case{HIGH_PRIORITY_CLASS, "high"}})
    {
        ASSERT_TRUE(SetPriorityClass(child.handle, one.own) != FALSE);
        ASSERT_EQ(one.own, child.now());
        const PlayFlag playing = playFlag(true);
        Process::Options options = Process::yieldingTo(playing);
        options.setPriorityClass = countedClass;
        classCalls = 0;
        std::vector<DWORD> classes;
        const QByteArray text = stderrOf([&] {
            DynamicLookAssistSilence silence(1200, 600);
            LaunchLog log(idleLaunch());
            ChildPriority priority(log, child.process.processId(), options);
            const auto at = [&](qint64 now) { priority.apply(now, silence); classes.push_back(child.now()); };
            at(0);
            at(599);
            at(600);     // half of the first limit
            at(610);
            silence.seen(620, 1);
            at(630);     // a sample, and Play is still on
            at(919);
            at(920);     // half of the second one
            silence.seen(930, 2);
            at(940);
            playing->store(false);
            at(950);
            at(960);
        });
        const DWORD low = one.name ? DWORD(BELOW_NORMAL_PRIORITY_CLASS) : one.own;
        const std::vector<DWORD> expected = {low, low, one.own, one.own, low, low, one.own, low, one.own, one.own};
        ASSERT_TRUE(expected == classes);
        ASSERT_EQ(one.name ? 6 : 0, classCalls.load());
        const QString lines = one.name ? QStringLiteral(
            "priority=below_normal from=%1 at_ms=0\npriority=%1 at_ms=600 reason=silence\n"
            "priority=below_normal from=%1 at_ms=630\npriority=%1 at_ms=920 reason=silence\n"
            "priority=below_normal from=%1 at_ms=940\npriority=%1 at_ms=950 reason=play_stopped").arg(QLatin1String(one.name)) : QString();
        ASSERT_EQ(lines.toStdString(), markedLines(text));
    }
}

// What fails is said once in a launch. A class that did not go down is not tried again, one that did not come back is.
TEST(LookAssistSamplerProcess, AClassThatDoesNotChangeIsSaidOnce)
{
    using ChildPriority = LookAssistTempFolderTestAccess::ChildPriority;
    using LaunchLog = LookAssistTempFolderTestAccess::LaunchLog;
    IdleProcess child;
    const DynamicLookAssistSilence silence(120000, 60000);
    const auto linesOf = [&](qint64 pid, const Process::Options &options, const std::function<void(ChildPriority &)> &steps) {
        classCalls = 0;
        return markedLines(stderrOf([&] {
            LaunchLog log(idleLaunch());
            ChildPriority priority(log, pid, options);
            steps(priority);
        }));
    };
    ASSERT_TRUE(SetPriorityClass(child.handle, NORMAL_PRIORITY_CLASS) != FALSE);

    const PlayFlag playing = playFlag(true);
    Process::Options options = Process::yieldingTo(playing);
    options.setPriorityClass = stickyClass;
    refusalsLeft = 3;
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=1\npriority_not_restored error=5\n"
                          "priority=normal at_ms=6 reason=play_stopped"),
              linesOf(child.process.processId(), options, [&](ChildPriority &priority) {
                  priority.apply(1, silence);
                  playing->store(false);
                  for (qint64 now = 3; now < 9; ++now) priority.apply(now, silence);
              }));
    ASSERT_EQ(5, classCalls.load());
    ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), child.now());

    // Another program's change is not fought over: nothing is set until Play asks for another class, here at its end.
    playing->store(true);
    options.setPriorityClass = countedClass;
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=1\npriority=normal at_ms=9 reason=play_stopped"),
              linesOf(child.process.processId(), options, [&](ChildPriority &priority) {
                  priority.apply(1, silence);
                  SetPriorityClass(child.handle, ABOVE_NORMAL_PRIORITY_CLASS);
                  for (qint64 now = 2; now < 9; ++now) priority.apply(now, silence);
                  playing->store(child.now() != ABOVE_NORMAL_PRIORITY_CLASS);   // it still has the class it was given
                  priority.apply(9, silence);
              }));
    ASSERT_EQ(2, classCalls.load());
    ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), child.now());

    // A refused way down, and one that Windows accepts without doing it: neither is ever reported as below normal.
    struct Refusal { BOOL (WINAPI *set)(HANDLE, DWORD); const char *line; };
    for (const Refusal &refusal : {Refusal{refusedClass, "priority_not_set error=5"},
                                   Refusal{silentlyIgnoredClass, "priority_not_set error=0"}})
    {
        options.setPriorityClass = refusal.set;
        ASSERT_EQ(std::string(refusal.line), linesOf(child.process.processId(), options, [&](ChildPriority &priority) {
            for (qint64 now = 0; now < 9; ++now)
            {
                playing->store(now % 3 != 2);
                priority.apply(now, silence);
            }
        }));
        ASSERT_EQ(1, classCalls.load());
        ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), child.now());
    }

    // No such process: 0 is no pid that can be opened.
    playing->store(true);
    options.setPriorityClass = countedClass;
    ASSERT_EQ(std::string("priority_not_set error=87"), linesOf(0, options, [&](ChildPriority &priority) {
        for (qint64 now = 0; now < 9; ++now) priority.apply(now, silence);
    }));
    ASSERT_EQ(0, classCalls.load());
}

// The setter is an option for the tests. A caller that empties it gets the one of Windows, and the child gives way as always.
TEST(LookAssistSamplerProcess, ACallerThatNamesNoClassSetterGetsTheOneOfWindows)
{
    using ChildPriority = LookAssistTempFolderTestAccess::ChildPriority;
    using LaunchLog = LookAssistTempFolderTestAccess::LaunchLog;
    IdleProcess child;
    ASSERT_TRUE(SetPriorityClass(child.handle, NORMAL_PRIORITY_CLASS) != FALSE);
    Process::Options options = Process::yieldingTo(playFlag(true));
    options.setPriorityClass = nullptr;
    const QByteArray text = stderrOf([&] {
        LaunchLog log(idleLaunch());
        ChildPriority priority(log, child.process.processId(), options);
        priority.apply(1, DynamicLookAssistSilence(120000, 60000));
    });
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), child.now());
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=1"), markedLines(text));
}

/* A look 1 ms before half of the limit, and a sample that comes during the wait after it and is read 19 ms after the half: before the
 * first sample, and between two. The child still gets its class back, before the caller is told of the sample, and has it for as long as
 * the player has not looked again. */
TEST(LookAssistSamplerProcess, ASampleDoesNotHideThatHalfOfTheLimitHadPassed)
{
    using ChildPriority = LookAssistTempFolderTestAccess::ChildPriority;
    using LaunchLog = LookAssistTempFolderTestAccess::LaunchLog;
    IdleProcess child;
    for (const bool between : {false, true})
    {
        ASSERT_TRUE(SetPriorityClass(child.handle, NORMAL_PRIORITY_CLASS) != FALSE);
        const Process::Options options = Process::yieldingTo(playFlag(true));
        DynamicLookAssistSilence silence(options.firstSampleMs, options.noProgressMs);
        LaunchLog log(idleLaunch());
        ChildPriority priority(log, child.process.processId(), options);
        const qint64 look = between ? 36999 : 59999, read = between ? 37019 : 60019;
        priority.apply(0, silence);
        if (between) priority.afterWait(7000, silence, [] { return 1u; });
        std::vector<DWORD> classes;
        priority.apply(look, silence);
        classes.push_back(child.now());
        priority.afterWait(read, silence, [&] {
            classes.push_back(child.now());   // when the caller is told of the sample
            return between ? 2u : 1u;
        });
        classes.push_back(child.now());
        priority.apply(read, silence);   // the next look: the sample is there, and Play is still on
        classes.push_back(child.now());
        const std::vector<QByteArray> lines = std::exchange(log.lines, {});   // nothing for stderr
        const QByteArray at = " at_ms=" + QByteArray::number(read);
        const std::vector<DWORD> expected = {BELOW_NORMAL_PRIORITY_CLASS, NORMAL_PRIORITY_CLASS, NORMAL_PRIORITY_CLASS,
                                             BELOW_NORMAL_PRIORITY_CLASS};
        ASSERT_TRUE(expected == classes);
        const std::vector<QByteArray> expectedLines = {"priority=below_normal from=normal at_ms=0",
                                                       "priority=normal" + at + " reason=silence", "priority=below_normal from=normal" + at};
        ASSERT_TRUE(expectedLines == lines);
    }
}

/* The same through a real child, whose sample is there long before the player looks, 5 ms before half of the limit. It is read when the wait
 * ends, at the half, and the child has its own class by the time the caller is told. A sample or a look that is later than that proves
 * nothing and does not fail. */
TEST(LookAssistSamplerProcess, AHalfThatPassesInTheWaitOfASampleGivesTheClassBackFirst)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    Process::Options options = Process::yieldingTo(playFlag(true));
    options.firstSampleMs = 10000;
    ClassWatch watch;
    watch.beforeFirstWait = [&](const QElapsedTimer &launched) {
        const qint64 until = options.firstSampleMs / 2 - 5;
        while (launched.elapsed() < until - 40) QThread::msleep(10);
        while (launched.elapsed() < until) {}
    };
    watch.pass = [](DWORD now) { return now == BELOW_NORMAL_PRIORITY_CLASS; };
    watch.run(path, options);
    ASSERT_EQ(DWORD(BELOW_NORMAL_PRIORITY_CLASS), watch.beforeRequest);
    ASSERT_EQ(DWORD(NORMAL_PRIORITY_CLASS), watch.atSample);
    ASSERT_TRUE(watch.enough);   // and the sample lets it give way again
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=N\npriority=normal at_ms=N reason=silence\n"
                          "priority=below_normal from=normal at_ms=N"), watch.lines);
}

/* Every time input of the wait as run() has it, on a fake clock: the first sample comes from 60 ms before to 60 ms after half of its
 * limit, the second one the same after the first was read, waits are of several lengths, time passes after each reading of the clock before
 * the wait, and the player is late by up to 40 ms after it. At every look the child gives way exactly when less than half of the limit has
 * passed. After every wait it has its own class exactly when half had passed by then, also when a sample came in that wait, and before the
 * caller is told of it. No wait goes past the half, so the class comes back there, or later by no more than the player is. */
TEST(LookAssistSamplerProcess, EveryCrossingOfHalfTheLimitGivesTheClassBack)
{
    using ChildPriority = LookAssistTempFolderTestAccess::ChildPriority;
    using LaunchLog = LookAssistTempFolderTestAccess::LaunchLog;
    constexpr int firstMs = 1200, nextMs = 600;
    IdleProcess child;
    const Process::Options options = Process::yieldingTo(playFlag(true));
    int points = 0, crossedInTheWaitOfASample = 0;
    struct Late { int before, after; };   // ms after each reading of the clock before the wait, and after the wait
    for (const int most : {7, 20, 250})
        for (const Late &by : {Late{0, 0}, Late{0, 3}, Late{0, 40}, Late{1, 0}, Late{30, 3}})
            for (int first = firstMs / 2 - 60; first <= firstMs / 2 + 60; first += 5)
                for (int gap = nextMs / 2 - 60; gap <= nextMs / 2 + 60; gap += 5)
                {
                    ASSERT_TRUE(SetPriorityClass(child.handle, NORMAL_PRIORITY_CLASS) != FALSE);
                    DynamicLookAssistSilence silence(firstMs, nextMs);
                    LaunchLog log(idleLaunch());
                    ChildPriority priority(log, child.process.processId(), options);
                    qint64 now = 0, since = 0, arrival = first;
                    quint32 records = 0;
                    bool right = true;
                    const auto half = [&](qint64 at) { return at - since >= (records ? nextMs : firstMs) / 2; };
                    const auto classIsRight = [&](qint64 at) {
                        return child.now() == (half(at) ? DWORD(NORMAL_PRIORITY_CLASS) : DWORD(BELOW_NORMAL_PRIORITY_CLASS));
                    };
                    while (right && records < 2)
                    {
                        const qint64 look = now;
                        const int wait = priority.beforeWait([&] { return std::exchange(now, now + by.before); }, silence, most);
                        right = classIsRight(look);
                        const bool halfBefore = half(look);
                        now += wait + by.after;
                        right = right && (halfBefore || now - since <= (records ? nextMs : firstMs) / 2 + by.before + by.after);
                        if (!silence.late(now).isEmpty()) break;
                        const bool sampled = now >= arrival;
                        priority.afterWait(now, silence, [&] {
                            right = right && classIsRight(now);
                            return records + (sampled ? 1 : 0);
                        });
                        right = right && classIsRight(now);
                        if (!sampled) continue;
                        if (!halfBefore && half(now)) ++crossedInTheWaitOfASample;
                        ++records;
                        since = now;
                        arrival = now + gap;
                    }
                    log.lines.clear();   // nothing for stderr
                    ASSERT_TRUE(right);
                    ++points;
                }
    ASSERT_EQ(3 * 5 * 25 * 25, points);
    ASSERT_TRUE(crossedInTheWaitOfASample > 1000);
}

namespace {

/* A stderr that is a pipe with room for so many bytes, which nobody reads until finish(). A run that waits for its log is held until the reader starts after
 * a minute all the same; then heldUp says so. */
struct UnreadStderr
{
    int filled = 0;         // bytes that were in the pipe before anything was logged
    QByteArray text;        // all that came through it, after finish()
    std::atomic<bool> heldUp{false};

    explicit UnreadStderr(int room = 0)
    {
        std::fflush(stderr);
        HANDLE write = nullptr;
        if (!CreatePipe(&m_read, &write, nullptr, 4096)) return;
        DWORD mode = PIPE_NOWAIT, count = 0;
        SetNamedPipeHandleState(write, &mode, nullptr, nullptr);
        while (WriteFile(write, ".", 1, &count, nullptr) && count) ++filled;
        mode = PIPE_WAIT;
        SetNamedPipeHandleState(write, &mode, nullptr, nullptr);
        char byte = 0;
        for (int i = 0; i < room && ReadFile(m_read, &byte, 1, &count, nullptr) && count; ++i) --filled;
        m_own = _dup(_fileno(stderr));
        const int pipe = _open_osfhandle(reinterpret_cast<intptr_t>(write), _O_TEXT);
        _dup2(pipe, _fileno(stderr));
        _close(pipe);
        m_reader = std::thread([this] {
            for (int i = 0; !m_readNow && i < 3000; ++i) Sleep(20);
            heldUp = !m_readNow;
            char chunk[4096];
            DWORD got = 0;
            while (ReadFile(m_read, chunk, sizeof(chunk), &got, nullptr) && got) text.append(chunk, int(got));
        });
    }
    UnreadStderr(const UnreadStderr &) = delete;
    UnreadStderr &operator=(const UnreadStderr &) = delete;
    ~UnreadStderr() { finish(); }

    // Reads what waits, gives this process its own stderr back, and with it closes the pipe.
    void finish()
    {
        if (m_own < 0) return;
        m_readNow = true;
        waitForLogs();
        std::fflush(stderr);
        _dup2(m_own, _fileno(stderr));
        _close(m_own);
        m_own = -1;
        m_reader.join();
        CloseHandle(m_read);
    }

    // What came after the filling, with the ends of lines as they were written.
    QByteArray logged() const { return text.mid(filled).replace("\r\n", "\n"); }

private:
    HANDLE m_read = nullptr;
    int m_own = -1;
    std::atomic<bool> m_readNow{false};
    std::thread m_reader;
};

} // namespace

/* While a log cannot be written, everything else goes on: the request reaches the child and its curve comes back, a limit ends a silent
 * child, a cancel ends a stalled one, and closing the sampler ends one and joins its thread. When the log is read at last, each of the
 * four launches has its lines, with the times at which they happened. */
TEST(LookAssistSamplerProcess, ALogThatNobodyReadsHoldsNothingUp)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    Process::Options options = Process::yieldingTo(playFlag(true));
    const auto child = childFor(path, options);
    options.firstSampleMs = 4000;
    const auto limited = childFor(path, options);
    const Sampler::Job job = clipJob(path, 2, 1);
    Sampler::IsolatedOutcome whole, late, cancelled;
    Arm closed;
    bool sampled = false;
    UnreadStderr log;
    const int filled = log.filled;
    if (filled > 0)
    {
        whole = outcomeOf(child, job);
        {
            const ScopedEnv mode(childModeName, "silent");
            late = outcomeOf(limited, job);
        }
        {
            const ScopedEnv mode(childModeName, "stall");
            cancelled = outcomeOf(child, job, [&] { return sampled; }, [&](int, int) { sampled = true; });
        }
        closed = runArm(job, child, "stall", [](Sampler &sampler) { sampler.stopAndJoin(); });
    }
    const int waiting = Process::logsUnderWay().load();
    log.finish();
    ASSERT_TRUE(filled > 0);
    ASSERT_FALSE(log.heldUp.load());
    ASSERT_EQ(1, waiting);   // so nothing above came after its log
    ASSERT_EQ(std::string(), whole.fallback.toStdString());
    ASSERT_FALSE(whole.curve.isEmpty());
    ASSERT_EQ(std::string("first_sample_timeout"), late.fallback.toStdString());
    ASSERT_TRUE(sampled && cancelled.curve.isEmpty() && cancelled.fallback.isEmpty());
    ASSERT_EQ(0, closed.deliveries);
    ASSERT_EQ(size_t(1), closed.childPids.size());
    ASSERT_TRUE(closed.childrenGone());
    const QByteArray text = log.text.mid(filled);
    ASSERT_EQ(4, int(text.count(" priority=below_normal from=normal at_ms=")));
    const auto back = QRegularExpression(QStringLiteral(" priority=normal at_ms=(\\d+) reason=silence")).match(QString::fromLatin1(text));
    ASSERT_TRUE(back.hasMatch());
    ASSERT_TRUE(back.captured(1).toInt() >= 2000 && back.captured(1).toInt() < 4000);   // half of that limit, not the end
    ASSERT_EQ(5, int(text.count("[look-assist-sampler-timing] launch=")));
}

/* Another program holds a file in the child's folder, so that the end of the sampler has that to tell too. Nobody reads the log: with room
 * for one line, which an earlier launch has taken while its second one waits, and with no room and no other line. Closing the sampler
 * takes as long as ever, and the folder is named when the log is read. */
TEST(LookAssistSamplerProcess, AFolderThatStaysIsToldWithoutHoldingUpTheEnd)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    const Sampler::Job job = clipJob(path, 2, 1);
    struct Case { bool playing; int room; };
    for (const Case &one : {Case{true, 160}, Case{false, 0}})
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const ScopedEnv temp("TEMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const ScopedEnv tmp("TMP", QDir::toNativeSeparators(dir.path()).toLocal8Bit());
        const auto child = childFor(path, Process::yieldingTo(playFlag(one.playing)));
        QString folder;
        HANDLE held = INVALID_HANDLE_VALUE;
        qint64 closing = -1;
        Arm closed;
        UnreadStderr log(one.room);
        const int filled = log.filled;
        if (filled > 0)
        {
            if (one.playing) outcomeOf(child, job);
            closed = runArm(job, child, "stall", [&](Sampler &sampler) {
                const QStringList folders = QDir(dir.path()).entryList({QStringLiteral("MLVApp-????????????")}, QDir::Dirs);
                folder = dir.filePath(folders.value(0));
                if (folders.size() == 1)
                    held = CreateFileW(reinterpret_cast<LPCWSTR>((folder + QStringLiteral("/held")).utf16()), GENERIC_WRITE, 0, nullptr,
                                       CREATE_NEW, 0, nullptr);
                QElapsedTimer clock;
                clock.start();
                sampler.stopAndJoin();
                closing = clock.elapsed();
            });
        }
        log.finish();
        const bool wasHeld = held != INVALID_HANDLE_VALUE;
        if (wasHeld) CloseHandle(held);
        ASSERT_TRUE(filled > 0 && wasHeld);
        ASSERT_FALSE(log.heldUp.load());
        ASSERT_TRUE(closing >= 0 && closing < 20000);
        ASSERT_EQ(0, closed.deliveries);
        ASSERT_TRUE(closed.childrenGone());
        const QByteArray text = log.logged();
        ASSERT_EQ(1, int(text.count(" folder_not_removed path=" + QDir::toNativeSeparators(folder).toLocal8Bit() + '\n')));
        ASSERT_EQ(one.playing ? 2 : 0, int(text.count(" priority=below_normal from=normal at_ms=")));
        ASSERT_EQ(one.playing ? 3 : 1, int(text.count("[look-assist-sampler-timing] launch=")));
    }
}

namespace {

int threadsOfThisProcess()
{
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (all == INVALID_HANDLE_VALUE) return -1;
    THREADENTRY32 thread = {};
    thread.dwSize = sizeof(thread);
    int count = 0;
    for (BOOL more = Thread32First(all, &thread); more; more = Thread32Next(all, &thread))
        if (thread.th32OwnerProcessID == GetCurrentProcessId()) ++count;
    CloseHandle(all);
    return count;
}

// The end of one launch with these lines.
void endALaunch(const std::vector<QByteArray> &lines)
{
    LookAssistTempFolderTestAccess::LaunchLog log(idleLaunch());
    log.lines = lines;
}

QByteArray numbered(int number) { return "line=" + QByteArray::number(number); }

} // namespace

/* 128 launches end while nobody reads the log: one thread writes for all of them, and it has every line in its order. Then the log is read
 * at once, so that the writer ends and begins again all the time, and four threads have launches: there is still never more than one. The
 * count of Windows allows for threads of its own. */
TEST(LookAssistSamplerProcess, AllLaunchesShareOneLogWriter)
{
    constexpr int launches = 128;
    std::string expected;
    int most = 0, before = 0, after = 0;
    UnreadStderr log;
    const int filled = log.filled;
    if (filled > 0)
    {
        before = threadsOfThisProcess();
        for (int i = 0; i < launches; ++i)
        {
            endALaunch({numbered(i)});
            most = std::max(most, Process::logsUnderWay().load());
            expected += (i ? "\n" : "") + numbered(i).toStdString();
        }
        after = threadsOfThisProcess();
    }
    log.finish();
    ASSERT_TRUE(filled > 0 && before > 0);
    ASSERT_EQ(1, most);
    ASSERT_TRUE(after - before <= 16);
    ASSERT_EQ(expected, markedLines(log.logged()));

    std::atomic<int> mostAgain{0};
    const QByteArray text = stderrOf([&] {
        std::vector<std::thread> samplers;
        for (int sampler = 0; sampler < 4; ++sampler)
            samplers.emplace_back([&, sampler] {
                for (int i = 0; i < 50; ++i)
                {
                    endALaunch({numbered(100 * sampler + i)});
                    const int now = Process::logsUnderWay().load();
                    for (int seen = mostAgain.load(); now > seen && !mostAgain.compare_exchange_weak(seen, now);) {}
                }
            });
        for (std::thread &sampler : samplers) sampler.join();
    });
    ASSERT_TRUE(mostAgain.load() <= 1);
    QStringList lines = QString::fromStdString(markedLines(text)).split(QLatin1Char('\n'));
    ASSERT_EQ(200, int(lines.size()));
    lines.removeDuplicates();
    ASSERT_EQ(200, int(lines.size()));
    ASSERT_FALSE(text.contains("lines_lost"));
}

/* More lines than may wait, in launches of ten: the first ones are written, in order, and then how many are not. The writer takes the first
 * one at any time, and then waits. When launches still end after that, the next line that comes has its place: the one after the first
 * ones, or the first of a later launch. A launch keeps no more than that by itself either. */
TEST(LookAssistSamplerProcess, AFullLogLosesLinesAndSaysHowMany)
{
    constexpr int bound = int(Process::maxLogLines), launches = bound / 10 + 15, all = launches * 10;
    {
        UnreadStderr log;
        const int filled = log.filled;
        if (filled > 0)
            for (int launch = 0; launch < launches; ++launch)
            {
                std::vector<QByteArray> lines;
                for (int i = 0; i < 10; ++i) lines.push_back(numbered(launch * 10 + i));
                endALaunch(lines);
            }
        log.finish();
        ASSERT_TRUE(filled > 0);
        const std::string got = markedLines(log.logged());
        const auto expected = [&](int oneMore) {   // -1: none
            std::string lines;
            for (int i = 0; i < bound; ++i) lines += numbered(i).toStdString() + '\n';
            if (oneMore >= 0) lines += numbered(oneMore).toStdString() + '\n';
            return lines + "(not marked) [look-assist-sampler-timing] lines_lost count="
                + std::to_string(all - bound - (oneMore >= 0 ? 1 : 0));
        };
        bool right = got == expected(-1) || got == expected(bound);
        for (int later = (bound / 10 + 1) * 10; later < all; later += 10) right = right || got == expected(later);
        ASSERT_TRUE(right);
    }
    ASSERT_EQ(std::string("again"), markedLines(stderrOf([] { endALaunch({"again"}); })));   // said once

    IdleProcess child;
    ASSERT_TRUE(SetPriorityClass(child.handle, NORMAL_PRIORITY_CLASS) != FALSE);
    const PlayFlag playing = playFlag(false);
    size_t kept = 0;
    const QByteArray text = stderrOf([&] {
        LookAssistTempFolderTestAccess::LaunchLog log(idleLaunch());
        LookAssistTempFolderTestAccess::ChildPriority priority(log, child.process.processId(), Process::yieldingTo(playing));
        for (int change = 0; change < bound + 20; ++change)
        {
            playing->store(change % 2 == 0);
            priority.apply(change, DynamicLookAssistSilence(120000, 60000));
        }
        kept = log.lines.size();
    });
    ASSERT_EQ(size_t(bound), kept);
    ASSERT_EQ(bound, int(text.count(" at_ms=")));
    ASSERT_TRUE(text.contains(" at_ms=" + QByteArray::number(bound - 1) + ' '));
    ASSERT_TRUE(text.contains("[look-assist-sampler-timing] lines_lost count=20"));
}

namespace {

// Stands for a hand-over that fails, as when there is no memory or no thread for it.
std::atomic<int> handOverFailure{0};

void failingHandOver()
{
    switch (handOverFailure.load())
    {
    case 1: throw std::bad_alloc();
    case 2: throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    case 3: throw 3;
    default: return;
    }
}

struct ScopedFailingHandOver
{
    ScopedFailingHandOver() { Process::beforeLogThread() = failingHandOver; }
    ScopedFailingHandOver(const ScopedFailingHandOver &) = delete;
    ScopedFailingHandOver &operator=(const ScopedFailingHandOver &) = delete;
    ~ScopedFailingHandOver()
    {
        handOverFailure = 0;
        Process::beforeLogThread() = nullptr;
    }
};

} // namespace

/* The lines cannot be handed over, for want of memory, of a thread, or for anything else. The sampler has its curve all the same, and only
 * the lines are lost. The next launch whose lines can be written says how many. */
TEST(LookAssistSamplerProcess, ALogThatCannotBeHandedOverCostsOnlyItsLines)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    const ScopedFailingHandOver failing;
    const auto child = childFor(path, Process::yieldingTo(playFlag(true)));
    handOverFailure = 1;
    Sampler::IsolatedOutcome outcome;
    const QByteArray none = stderrOf([&] { outcome = outcomeOf(child, clipJob(path, 2, 1)); });
    ASSERT_EQ(std::string(), none.toStdString());
    ASSERT_EQ(std::string(), outcome.fallback.toStdString());
    ASSERT_FALSE(outcome.curve.isEmpty());
    for (int failure = 1; failure <= 3; ++failure)
    {
        handOverFailure = failure;
        ASSERT_EQ(std::string(), stderrOf([] { endALaunch({"one", "two"}); }).toStdString());
        ASSERT_EQ(0, Process::logsUnderWay().load());
    }
    handOverFailure = 0;
    ASSERT_EQ(std::string("three\n(not marked) [look-assist-sampler-timing] lines_lost count=7"),
              markedLines(stderrOf([] { endALaunch({"three"}); })));
}

/* A stderr that takes nothing: here a file that is open for reading only. Each line and each count that it refused is told as soon as one
 * takes them. */
TEST(LookAssistSamplerProcess, LinesThatStderrRefusesAreCountedUntilItTakesThem)
{
    std::fflush(stderr);
    const int own = _dup(_fileno(stderr)), refusing = _open("NUL", _O_RDONLY);
    _dup2(refusing, _fileno(stderr));
    _close(refusing);
    endALaunch({"one", "two"});
    const bool first = waitForLogs();
    endALaunch({"three"});
    const bool second = waitForLogs();
    _dup2(own, _fileno(stderr));
    _close(own);
    ASSERT_TRUE(refusing >= 0 && first && second);
    ASSERT_EQ(std::string("four\n(not marked) [look-assist-sampler-timing] lines_lost count=3"),
              markedLines(stderrOf([] { endALaunch({"four"}); })));
    ASSERT_EQ(std::string("five"), markedLines(stderrOf([] { endALaunch({"five"}); })));   // said once

    const QByteArray many = stderrOf([] {
        LookAssistTempFolderTestAccess::LaunchLog log(idleLaunch());
        log.lost = Q_UINT64_C(0x100000001);
    });
    ASSERT_EQ(std::string("[look-assist-sampler-timing] lines_lost count=4294967297\n"), many.toStdString());
}

/* A writer that is stuck does not have the C stream of stderr. Another part of the player that uses it, here for nothing but its lock, is not
 * held up by a line of the sampler. */
TEST(LookAssistSamplerProcess, AStuckLogWriterLeavesTheStreamToOthers)
{
    int waiting = 0;
    UnreadStderr log;
    const int filled = log.filled;
    if (filled > 0)
    {
        endALaunch({"one"});
        QThread::msleep(500);   // the writer is at its line by then; if it is not, the row proves nothing and does not fail
        std::fflush(stderr);    // there is nothing in it
        waiting = Process::logsUnderWay().load();
    }
    log.finish();
    ASSERT_TRUE(filled > 0);
    ASSERT_FALSE(log.heldUp.load());
    ASSERT_EQ(1, waiting);
    ASSERT_EQ(std::string("one"), markedLines(log.logged()));
}

/* The log is almost full: a line of the sampler does not fit, but the short ones of others do. They are not held up until somebody reads,
 * whenever they come: ten of them, at ten points of the half second in which the writer tries and rests. Its line is kept whole and comes
 * once, when the log is read. */
TEST(LookAssistSamplerProcess, ALineThatDoesNotFitLeavesTheRoomToOthers)
{
    constexpr int others = 10;
    const QByteArray line(150, 'x');
    int waiting = 0;
    qint64 longest = 0;
    UnreadStderr log(100);
    const int filled = log.filled;
    if (filled > 0)
    {
        endALaunch({line});
        for (int i = 0; i < others; ++i)
        {
            QThread::msleep(130);   // so they come at 130, 260, 390, 20, 150 ... ms of the writer's turn
            QElapsedTimer clock;
            clock.start();
            std::fprintf(stderr, "other\n");
            std::fflush(stderr);
            longest = std::max(longest, clock.elapsed());
        }
        waiting = Process::logsUnderWay().load();
    }
    log.finish();
    ASSERT_TRUE(filled > 0);
    ASSERT_TRUE(longest < 20000);   // the log is read after a minute
    ASSERT_FALSE(log.heldUp.load());
    ASSERT_EQ(1, waiting);
    const QByteArray text = log.logged(), before = QByteArray("other\n").repeated(others);
    ASSERT_TRUE(text.startsWith(before));
    ASSERT_EQ(line.toStdString(), markedLines(text.mid(before.size())));
}

namespace {

/* A stderr that takes a part of a line: a pipe for one byte in no-wait mode, whose reader already waits with room for some bytes. It gets
 * those, and what they leave is refused, like all that follows until readOn(). A pipe that has room for a whole line takes no part of one. */
struct PartStderr
{
    std::atomic<int> taken{0};   // bytes that the reader got before readOn()
    QByteArray text;             // all that came through it, after finish()

    explicit PartStderr(int room)
    {
        std::fflush(stderr);
        HANDLE write = nullptr;
        if (!CreatePipe(&m_read, &write, nullptr, 1)) return;
        DWORD mode = PIPE_NOWAIT;
        SetNamedPipeHandleState(write, &mode, nullptr, nullptr);
        m_own = _dup(_fileno(stderr));
        const int pipe = _open_osfhandle(reinterpret_cast<intptr_t>(write), _O_TEXT);
        _dup2(pipe, _fileno(stderr));
        _close(pipe);
        m_reader = std::thread([this, room] {
            char chunk[4096];
            DWORD got = 0;
            if (!ReadFile(m_read, chunk, DWORD(room), &got, nullptr)) return;
            text.append(chunk, int(got));
            taken = int(got);
            while (!m_readOn) Sleep(1);
            while (ReadFile(m_read, chunk, sizeof(chunk), &got, nullptr) && got) text.append(chunk, int(got));
        });
    }
    PartStderr(const PartStderr &) = delete;
    PartStderr &operator=(const PartStderr &) = delete;
    ~PartStderr() { finish(); }

    // From here on it takes everything.
    void readOn()
    {
        DWORD mode = PIPE_WAIT;
        SetNamedPipeHandleState(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stderr))), &mode, nullptr, nullptr);
        m_readOn = true;
    }

    // Gives this process its own stderr back, and with it closes the pipe.
    void finish()
    {
        if (m_own < 0) return;
        m_readOn = true;
        waitForLogs();
        std::fflush(stderr);
        _dup2(m_own, _fileno(stderr));
        _close(m_own);
        m_own = -1;
        m_reader.join();
        CloseHandle(m_read);
    }

private:
    HANDLE m_read = nullptr;
    int m_own = -1;
    std::atomic<bool> m_readOn{false};
    std::thread m_reader;
};

} // namespace

/* Stderr takes a part of a line, or of a count, of every length from one byte on. The next line begins with an end of line, so that it does
 * not become the rest of the piece, also when a later launch writes it on a thread of its own. The piece counts as lost. */
TEST(LookAssistSamplerProcess, ALineAfterAPieceOfOneBeginsALineOfItsOwn)
{
    const QByteArray mark = "[look-assist-sampler-timing] ";
    const QByteArray launch = mark + "launch=" + idleLaunch().toLatin1() + ' ';
    int pieces = 0;
    for (const bool count : {false, true})
    {
        const int whole = int((count ? mark + "lines_lost count=1\r\n" : launch + "one\r\n").size());
        for (int room = 1; room < whole - 1; ++room)   // the pipe itself has room for one byte more
        {
            int tries = 0;
            PartStderr log(room);
            for (; !log.taken && tries < 200; ++tries)   // again when the reader was not there yet: all of it is refused then
            {
                Sleep(1);
                {
                    LookAssistTempFolderTestAccess::LaunchLog one(idleLaunch());
                    if (count) one.lost = 1;
                    else one.lines = {"one"};
                }
                if (!waitForLogs()) break;
            }
            const int taken = log.taken;
            log.readOn();
            endALaunch({"two"});
            log.finish();
            ASSERT_EQ(room, taken);
            ASSERT_TRUE(log.text.startsWith(mark.left(room)));
            ASSERT_EQ(("\r\n" + launch + "two\r\n" + mark + "lines_lost count=" + QByteArray::number(tries) + "\r\n").toStdString(),
                      log.text.mid(room).toStdString());
            ++pieces;
        }
    }
    ASSERT_TRUE(pieces > 100);
}

namespace {

const char *const fullLogOption = "--look-assist-sampler-test-full-log";

// A player that ends while the writer waits for a stderr that nobody reads: 7. Its pipe would be read after a minute.
int samplerTestFullLog()
{
    const auto *log = new UnreadStderr;   // never ended, as that would read it
    endALaunch({"one"});
    Sleep(1000);
    return log->filled > 0 && Process::logsUnderWay().load() == 1 ? 7 : 8;
}

} // namespace

// Ending the program does not wait for the writer either. Windows ends that thread, and its lines are lost.
TEST(LookAssistSamplerProcess, APlayerEndsWhileItsLogIsNotRead)
{
    QProcess player;
    player.start(QCoreApplication::applicationFilePath(), {QString::fromLatin1(fullLogOption)});
    ASSERT_TRUE(player.waitForStarted(30000));
    const bool ended = player.waitForFinished(30000);
    if (!ended) player.kill();
    player.waitForFinished(30000);
    ASSERT_TRUE(ended);
    ASSERT_TRUE(player.exitStatus() == QProcess::NormalExit);
    ASSERT_EQ(7, player.exitCode());
}

// Row H. The class decides when a frame is metered, never what is measured.
TEST(LookAssistSamplerProcess, TheCurveIsTheSameWithAndWithoutAPlay)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    Sampler::Job job = clipJob(path, 2, 1);
    job.receipt.setDualIso(DISO_20BIT);
    const Arm here = runArm(job, {});
    ASSERT_TRUE(here.result.success);
    for (const bool on : {false, true})
    {
        const auto child = childFor(path, Process::yieldingTo(playFlag(on)));
        Arm arm;
        const QByteArray text = stderrOf([&] { arm = runArm(job, child); });
        ASSERT_TRUE(arm.result.success && arm.result.sampledInChild);
        ASSERT_EQ(on, text.contains(" priority=below_normal from=normal "));
        ASSERT_EQ(here.result.curve.serialize().toStdString(), arm.result.curve.serialize().toStdString());
        ASSERT_TRUE(here.result.curve.keyframes == arm.result.curve.keyframes);
        ASSERT_TRUE(here.progress == arm.progress);
    }
}

/* LOOK-ASSIST-SAMPLER-FINISH-TIME-1: the wait for the child has a line for each change of its class, and nothing around that wait catches
 * a failed allocation. Play stops at the sample, and the sampler thread gets no memory from new for the line that says so. That line is
 * lost and counted. The wait goes on, and the line before it is told. */
TEST(LookAssistSamplerProcess, ALineThatFindsNoMemoryInTheWaitIsLostAlone)
{
    const QString path = tinyClip();
    if (!QFile::exists(path)) SKIP_TEST("the clip fixture is not available");
    const ScopedOwnClass own(NORMAL_PRIORITY_CLASS);
    ASSERT_TRUE(own.set);
    const PlayFlag playing = playFlag(true);
    const auto child = childFor(path, Process::yieldingTo(playing));
    const ScopedEnv childMode(childModeName, "stall");
    Sampler::Job job = clipJob(path, 2, 1);
    job.generation = 1;
    Sampler::IsolatedOutcome outcome;
    int passes = 0;
    bool sampled = false, escaped = false;
    refusedAllocations = 0;
    const QByteArray text = stderrOf([&] {
        onASamplerThread([&] {
            try
            {
                outcome = child(job,
                                [&] {
                                    if (!sampled) return false;
                                    const bool over = ++passes > 10;
                                    refusedThread = over || refusedAllocations ? 0 : GetCurrentThreadId();
                                    return over;
                                },
                                [&](int, int) { sampled = true; playing->store(false); });
            }
            catch (const std::bad_alloc &) { escaped = true; }
            refusedThread = 0;
        });
    });
    ASSERT_FALSE(escaped);
    ASSERT_EQ(1, refusedAllocations.load());
    ASSERT_EQ(11, passes);
    ASSERT_TRUE(outcome.curve.isEmpty() && outcome.fallback.isEmpty());   // cancelled, and nothing else
    const QString lines = QString::fromStdString(markedLines(text))
        .replace(QRegularExpression(QStringLiteral("at_ms=\\d+")), QStringLiteral("at_ms=N"));
    ASSERT_EQ(std::string("priority=below_normal from=normal at_ms=N\n(not marked) [look-assist-sampler-timing] lines_lost count=1"),
              lines.toStdString());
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

// The child's side by hand: the real sampler and its real reply. "one of one": in place of its records, one that says it is all of them.
// "first alone": its first record, and all the rest only when the player waits for the end of the child.
int replyByHand(QCoreApplication &app, const QByteArray &mode)
{
    const int pipe = _dup(_fileno(stderr));   // the decoder writes to stderr too
    if (pipe < 0 || !std::freopen("NUL", "w", stderr)) return 16;
    _setmode(pipe, _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
    QFile input;
    if (!input.open(stdin, QIODevice::ReadOnly)) return 17;
    const QByteArray packet = input.readAll();
    QByteArray records;
    int first = 0;   // the size of the first one
    const QByteArray response = DynamicLookAssistWorker::sample(
        app, packet, app.arguments().at(2), Source::fingerprint, sampleXml,
        [&](int completed, int total) {
            records += Frames::progress(completed, total);
            if (!first) first = int(records.size());
        });
    if (response.isEmpty()) return 18;
    QByteArray stream = (mode == "one of one" ? Frames::progress(1, 1) : records) + Frames::reply(response);
    if (mode == "first alone")
    {
        if (_write(pipe, stream.constData(), unsigned(first)) != first) return 19;
        stream.remove(0, first);
        const QString waits = QString::fromLocal8Bit(qgetenv(childLogName)) + playerWaits;
        for (int look = 0; look < 3000 && !QFile::exists(waits); ++look) Sleep(10);
    }
    return _write(pipe, stream.constData(), unsigned(stream.size())) == stream.size() ? 0 : 19;
}

int lookAssistSamplerTestChild(int argc, char **argv)
{
    if (argc == 3 && qstrcmp(argv[1], testPlayerOption) == 0) return samplerTestPlayer(argc, argv);
    if (argc == 2 && qstrcmp(argv[1], fullLogOption) == 0) return samplerTestFullLog();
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
    if (mode == "own class")   // logs its class once it has the whole request, and goes on as a stalled one
    {
        const QCoreApplication app(argc, argv);
        const QString clip = app.arguments().value(2);
        QByteArray packet;
        char chunk[4096];
        DWORD count = 0;
        while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), chunk, sizeof(chunk), &count, nullptr) && count) packet.append(chunk, int(count));
        Request request;
        if (!Request::decode(packet, clip, Source::fingerprint(clip), sampleXml, request)) return 20;   // cut off, or none at all
        writeFile(QString::fromLocal8Bit(qgetenv(childLogName)),
                  QByteArray::number(qulonglong(GetPriorityClass(GetCurrentProcess()))) + '\n', QIODevice::Append);
    }
    if (mode == "stall" || mode == "own class") send(Frames::progress(1, 5));
    if (mode == "stall" || mode == "own class" || mode == "silent") { Sleep(60000); return 0; }
    // This executable's main() switched the dialogs off; MLVApp's does not.
    if (mode == "fault" || mode == "abort" || mode == "no dialogs") SetErrorMode(0);
    // From here on as in MLVApp's main().
    if (argc != 3 || !Process::useChildSettings()) return 14;
    QCoreApplication app(argc, argv);
    if (mode == "own total" || mode == "one of one" || mode == "first alone") return replyByHand(app, mode);
    const auto parts = mode == "written" ? writtenDuringSampling
        : mode == "segment" ? segmentDuringSampling
        : mode == "nomap" ? fingerprintWithNoMapInReach
        : mode == "noisy" ? noisyFingerprint
        : mode == "slow reply" ? slowToReply
        : mode == "handshake" ? fingerprintOnceThePlayerWaits
        : mode == "no dialogs" ? fingerprintWithNoDialogs
        : mode == "fault" ? faultsWhileSampling
        : mode == "abort" ? abortsWhileSampling
                          : Source::fingerprint;
    return Process::serve(app, parts, sampleXml) ? 0 : 15;
}

#else

int lookAssistSamplerTestChild(int, char **) { return -1; }

#endif // Q_OS_WIN
