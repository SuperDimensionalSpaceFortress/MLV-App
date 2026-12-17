#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ExportReceiptClone.h"
#include "../../platform/qt/look_assist_dynamic_prewarm.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QByteArray>
#include <QFile>
#include <QRegularExpression>
#include <QStringList>
#include <QTemporaryDir>
#include <QXmlStreamWriter>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace lookassist;

TEST(LookAssistDynamic, SampleScheduleRespectsIntervalEndpointsAndCap)
{
    LookAssistDynamicConfig cfg;
    cfg.sampleIntervalSeconds = 1.25;
    cfg.maxKeyframes = 48;

    // Invalid range -> empty
    ASSERT_TRUE(lookAssistDynamicSampleFrames(10, 5, 24.0, cfg).empty());

    // Single frame -> {cutIn0}
    const std::vector<int> single = lookAssistDynamicSampleFrames(42, 42, 24.0, cfg);
    ASSERT_EQ(static_cast<size_t>(1), single.size());
    ASSERT_EQ(42, single[0]);

    // 10-second 24 fps clip (frames 0..239): step = round(24 * 1.25) = 30
    const std::vector<int> mediumClip = lookAssistDynamicSampleFrames(0, 239, 24.0, cfg);
    ASSERT_TRUE(mediumClip.size() >= 2 && mediumClip.size() <= static_cast<size_t>(cfg.maxKeyframes));
    ASSERT_EQ(0, mediumClip.front());
    ASSERT_EQ(239, mediumClip.back());
    for (size_t i = 1; i < mediumClip.size(); ++i)
    {
        ASSERT_TRUE(mediumClip[i] > mediumClip[i - 1]);
    }
    ASSERT_EQ(30, mediumClip[1] - mediumClip[0]);

    // Very long clip (600 s @ 24 fps = 14400 frames): capped to cfg.maxKeyframes (48)
    const std::vector<int> longClip = lookAssistDynamicSampleFrames(100, 14499, 24.0, cfg);
    ASSERT_EQ(static_cast<size_t>(48), longClip.size());
    ASSERT_EQ(100, longClip.front());
    ASSERT_EQ(14499, longClip.back());
    for (size_t i = 1; i < longClip.size(); ++i)
    {
        ASSERT_TRUE(longClip[i] > longClip[i - 1]);
    }
}

TEST(LookAssistDynamic, MonotoneCubicHermiteZeroOvershootAndMiredWb)
{
    // Plateau -> Ramp -> Plateau: zero overshoot anywhere.
    LookAssistKeyframeCurve plateauCurve;
    plateauCurve.keyframes = {
        { 0,   0, 5000,  0 },
        { 50,  0, 5000,  0 },
        { 100, 100, 5000, 10 },
        { 150, 100, 5000, 10 }
    };

    for (int f = -10; f <= 50; ++f)
    {
        const LookAssistKeyframe kf = plateauCurve.evaluate(f);
        ASSERT_EQ(0, kf.exposure);
        ASSERT_EQ(0, kf.tint);
    }
    int prevExp = 0;
    int prevTint = 0;
    for (int f = 50; f <= 100; ++f)
    {
        const LookAssistKeyframe kf = plateauCurve.evaluate(f);
        ASSERT_TRUE(kf.exposure >= prevExp && kf.exposure <= 100);
        ASSERT_TRUE(kf.tint >= prevTint && kf.tint <= 10);
        prevExp = kf.exposure;
        prevTint = kf.tint;
    }
    for (int f = 100; f <= 180; ++f)
    {
        const LookAssistKeyframe kf = plateauCurve.evaluate(f);
        ASSERT_EQ(100, kf.exposure);
        ASSERT_EQ(10, kf.tint);
    }

    // Mired-space WB interpolation: midpoint of 3000 K (333.33 mired) and 6000 K (166.67 mired)
    // is 250 mired = 4000 K (NOT linear Kelvin 4500 K), quantized to 10 K steps.
    LookAssistKeyframeCurve wbCurve;
    wbCurve.keyframes = {
        { 0,   0, 3000, 0 },
        { 100, 0, 6000, 0 }
    };
    const LookAssistKeyframe mid = wbCurve.evaluate(50);
    ASSERT_EQ(4000, mid.temperature);
    for (int f = 0; f <= 100; f += 7)
    {
        const LookAssistKeyframe kf = wbCurve.evaluate(f);
        ASSERT_EQ(0, kf.temperature % 10);
        ASSERT_TRUE(kf.temperature >= 3000 && kf.temperature <= 6000);
    }
}

TEST(LookAssistDynamic, HysteresisAntiPumpMedian3SpikeRejectionAndBounds)
{
    LookAssistDynamicConfig cfg;
    LookAssistKeyframe anchor{ 0, 50, 5600, -4 };
    LookAssistWhiteBalanceBounds daylightBounds;
    daylightBounds.minTemperature = 4800;
    daylightBounds.maxTemperature = 10000;
    daylightBounds.minTint = -35;
    daylightBounds.maxTint = 10;

    // 1. Constant lighting with sub-deadband jitter -> collapses to 1 anchor keyframe (no pumping).
    std::vector<LookAssistDynamicSample> jitterSamples;
    for (int i = 0; i < 12; ++i)
    {
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        s.exposure = anchor.exposure + ((i % 2 == 0) ? 5 : -5);
        s.temperature = anchor.temperature + ((i % 2 == 0) ? 80 : -80); // ~2.5 mired < 8 mired deadband
        s.tint = anchor.tint + ((i % 2 == 0) ? 1 : -1);
        jitterSamples.push_back(s);
    }
    const LookAssistKeyframeCurve flatCurve =
        buildLookAssistKeyframeCurve(jitterSamples, anchor, daylightBounds, cfg);
    ASSERT_EQ(static_cast<size_t>(1), flatCurve.keyframes.size());
    ASSERT_FALSE(flatCurve.isDynamic());
    ASSERT_EQ(anchor.exposure, flatCurve.keyframes[0].exposure);
    ASSERT_EQ(anchor.temperature, flatCurve.keyframes[0].temperature);
    ASSERT_EQ(anchor.tint, flatCurve.keyframes[0].tint);

    // 2. Single interior flash spike -> 3-tap median completely rejects it -> collapses to 1 keyframe.
    std::vector<LookAssistDynamicSample> spikeSamples;
    for (int i = 0; i < 9; ++i)
    {
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        s.exposure = anchor.exposure;
        s.temperature = anchor.temperature;
        s.tint = anchor.tint;
        if (i == 4)
        {
            s.exposure = anchor.exposure + 190;
            s.temperature = 3200;
            s.tint = 20;
        }
        spikeSamples.push_back(s);
    }
    const LookAssistKeyframeCurve despikedCurve =
        buildLookAssistKeyframeCurve(spikeSamples, anchor, daylightBounds, cfg);
    ASSERT_EQ(static_cast<size_t>(1), despikedCurve.keyframes.size());
    ASSERT_FALSE(despikedCurve.isDynamic());

    // 3. Real lighting shift with plateau before and after + extreme excursion / WB out-of-bounds.
    std::vector<LookAssistDynamicSample> rampSamples;
    for (int i = 0; i < 16; ++i)
    {
        LookAssistDynamicSample s;
        s.frameIndex = i * 30;
        s.valid = true;
        if (i < 6)
        {
            s.exposure = anchor.exposure;
            s.temperature = anchor.temperature;
            s.tint = anchor.tint;
        }
        else
        {
            // Push past excursion cap (+350 > +200) and below daylight WB min (3000 < 4800).
            s.exposure = anchor.exposure + 350;
            s.temperature = 3000;
            s.tint = 40;
        }
        rampSamples.push_back(s);
    }
    const LookAssistKeyframeCurve rampCurve =
        buildLookAssistKeyframeCurve(rampSamples, anchor, daylightBounds, cfg);
    ASSERT_TRUE(rampCurve.isDynamic());
    ASSERT_TRUE(rampCurve.keyframes.size() >= 2);
    // Every knot must respect daylight WB bounds and excursion caps around anchor.
    for (const LookAssistKeyframe &kf : rampCurve.keyframes)
    {
        ASSERT_TRUE(kf.exposure >= anchor.exposure - cfg.maxExposureExcursion
                 && kf.exposure <= anchor.exposure + cfg.maxExposureExcursion);
        ASSERT_TRUE(kf.temperature >= daylightBounds.minTemperature
                 && kf.temperature <= daylightBounds.maxTemperature);
        ASSERT_TRUE(kf.tint >= daylightBounds.minTint
                 && kf.tint <= daylightBounds.maxTint);
    }
    // End of clip must be significantly brighter than start.
    const LookAssistKeyframe startEval = rampCurve.evaluate(0);
    const LookAssistKeyframe endEval = rampCurve.evaluate(15 * 30);
    ASSERT_TRUE(endEval.exposure > startEval.exposure + 100);
}

TEST(LookAssistDynamic, ManualOffsetAndStrictSerialization)
{
    LookAssistKeyframeCurve curve;
    curve.keyframes = {
        { 0,   20, 5000, -5 },
        { 60,  80, 6200,  2 },
        { 120, 380, 9800, 95 }
    };

    const QString encoded = curve.serialize();
    ASSERT_EQ(std::string("0:20:5000:-5;60:80:6200:2;120:380:9800:95"), encoded.toStdString());

    LookAssistKeyframeCurve parsed;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(encoded, &parsed));
    ASSERT_EQ(curve.keyframes.size(), parsed.keyframes.size());
    for (size_t i = 0; i < curve.keyframes.size(); ++i)
    {
        ASSERT_TRUE(curve.keyframes[i] == parsed.keyframes[i]);
    }

    // Manual offset shifts every keyframe and clamps to slider bounds.
    parsed.applyManualOffset(50, 500, 10);
    ASSERT_EQ(70, parsed.keyframes[0].exposure);
    ASSERT_EQ(5500, parsed.keyframes[0].temperature);
    ASSERT_EQ(5, parsed.keyframes[0].tint);
    ASSERT_EQ(400, parsed.keyframes[2].exposure);
    ASSERT_EQ(10000, parsed.keyframes[2].temperature);
    ASSERT_EQ(100, parsed.keyframes[2].tint);

    // Strict parser rejection cases.
    LookAssistKeyframeCurve bad;
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QString(), &bad));
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:20:5000:0;"), &bad));          // trailing ;
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:20:5000"), &bad));            // 3 fields
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("-1:0:5000:0"), &bad));          // negative frame
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("10:0:5000:0;10:5:5000:0"), &bad)); // non-increasing
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("10:0:5000:0;5:5:5000:0"), &bad));  // decreasing
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:401:5000:0"), &bad));         // exp > 400
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:0:1999:0"), &bad));           // temp < 2000
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:0:5000:101"), &bad));         // tint > 100
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(QStringLiteral("0:abc:5000:0"), &bad));         // non-int

    // Cap at 256 keyframes: 256 parses, 257 fails.
    QStringList list256;
    for (int i = 0; i < 256; ++i)
        list256.append(QStringLiteral("%1:0:5600:0").arg(i));
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(list256.join(QLatin1Char(';')), &bad));
    ASSERT_EQ(static_cast<size_t>(256), bad.keyframes.size());

    list256.append(QStringLiteral("256:0:5600:0"));
    ASSERT_FALSE(LookAssistKeyframeCurve::parse(list256.join(QLatin1Char(';')), &bad));
    ASSERT_TRUE(bad.isEmpty());
}

TEST(LookAssistDynamic, XmlRoundTripAndByteIdenticalStaticXml)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    const QString dynamicXmlPath = dir.filePath(QStringLiteral("dynamic.marxml"));
    {
        QFile f(dynamicXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistDynamic"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistKeyframes"), QStringLiteral("0:10:5200:-3;60:90:6100:4"));
        w.writeEndElement();
        w.writeEndDocument();
    }

    ReceiptSettings loaded;
    QString err;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(dynamicXmlPath, &loaded, &err));
    ASSERT_TRUE(loaded.lookAssistEnabled());
    ASSERT_TRUE(loaded.lookAssistDynamic());
    ASSERT_EQ(std::string("0:10:5200:-3;60:90:6100:4"), loaded.lookAssistKeyframes().toStdString());

    // Loading a Static XML (no dynamic tags) into an already-dynamic ReceiptSettings MUST reset both fields.
    const QString staticXmlPath = dir.filePath(QStringLiteral("static.marxml"));
    {
        QFile f(staticXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeEndElement();
        w.writeEndDocument();
    }
    ASSERT_TRUE(ReceiptLoader::loadFromFile(staticXmlPath, &loaded, &err));
    ASSERT_FALSE(loaded.lookAssistDynamic());
    ASSERT_TRUE(loaded.lookAssistKeyframes().isEmpty());

    // Verify MainWindow::writeXmlElementsToFile omits dynamic tags whenever lookAssistDynamic() is false
    // (preserving byte-identical static XML).
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(mainWindowPath.isEmpty());
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwSource = QString::fromUtf8(mwFile.readAll());
    ASSERT_TRUE(mwSource.contains(QStringLiteral("if( receipt->lookAssistDynamic() )")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("xmlWriter->writeTextElement( \"lookAssistDynamic\"")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("xmlWriter->writeTextElement( \"lookAssistKeyframes\"")));
}

TEST(LookAssistDynamic, ExportReceiptCloneAndApplyDynamicForFrameParity)
{
    ReceiptSettings src;
    src.setLookAssistEnabled(true);
    src.setLookAssistDynamic(true);
    src.setLookAssistKeyframes(QStringLiteral("0:0:5000:0;100:120:6400:-8"));

    ReceiptSettings dst;
    export_receipt::copyLookAssistAndRawLevelsForExport(&dst, &src, true);
    ASSERT_TRUE(dst.lookAssistDynamic());
    ASSERT_EQ(src.lookAssistKeyframes().toStdString(), dst.lookAssistKeyframes().toStdString());

    LookAssistKeyframeCurve curve;
    ASSERT_TRUE(LookAssistKeyframeCurve::parse(dst.lookAssistKeyframes(), &curve));

    auto processing = std::make_unique<processingObject_t>();
    *processing = {};
    ReceiptApplier::DynamicLookAssistFrameState state;

    // Frame 0: first apply updates processing and returns true.
    ASSERT_TRUE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 0, &state));
    ASSERT_NEAR(receipt_grade::exposureStops(0), processing->exposure_stops, 1e-9);
    ASSERT_NEAR(5000.0, processing->kelvin, 1e-9);
    ASSERT_NEAR(receipt_grade::tint(0), processing->wb_tint, 1e-9);

    // Repeating frame 0 (identical quantized values): returns false (no redundant LUT rebuild).
    ASSERT_FALSE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 0, &state));

    // Frame 100: quantized values changed -> returns true and matches receipt_grade mapping.
    ASSERT_TRUE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 100, &state));
    ASSERT_NEAR(receipt_grade::exposureStops(120), processing->exposure_stops, 1e-9);
    ASSERT_NEAR(6400.0, processing->kelvin, 1e-9);
    ASSERT_NEAR(receipt_grade::tint(-8), processing->wb_tint, 1e-9);
    ASSERT_FALSE(ReceiptApplier::applyDynamicLookAssistForFrame(curve, processing.get(), 100, &state));
}

TEST(LookAssistDynamic, StrictXmlBoundaryValidationAndCanonicalization)
{
    bool valid = false;
    ASSERT_TRUE(parseLookAssistDynamicXmlFlag(QStringLiteral("1"), &valid));
    ASSERT_TRUE(valid);
    ASSERT_TRUE(parseLookAssistDynamicXmlFlag(QStringLiteral(" true "), &valid));
    ASSERT_TRUE(valid);
    ASSERT_TRUE(parseLookAssistDynamicXmlFlag(QStringLiteral("TRUE"), &valid));
    ASSERT_TRUE(valid);

    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("0"), &valid));
    ASSERT_TRUE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("false"), &valid));
    ASSERT_TRUE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("FALSE"), &valid));
    ASSERT_TRUE(valid);

    // Garbage flags must fail closed to false with valid=false.
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("2"), &valid));
    ASSERT_FALSE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("yes"), &valid));
    ASSERT_FALSE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral("abc"), &valid));
    ASSERT_FALSE(valid);
    ASSERT_FALSE(parseLookAssistDynamicXmlFlag(QStringLiteral(""), &valid));
    ASSERT_FALSE(valid);

    // Keyframe canonicalizer accepts valid curves and strips invalid/unsorted ones.
    ASSERT_EQ(std::string("0:10:5200:-3;60:90:6100:4"),
              canonicalizeLookAssistKeyframes(QStringLiteral(" 0:10:5200:-3;60:90:6100:4 ")).toStdString());
    ASSERT_TRUE(canonicalizeLookAssistKeyframes(QStringLiteral("10:0:5000:0;5:0:5000:0")).isEmpty());
    ASSERT_TRUE(canonicalizeLookAssistKeyframes(QStringLiteral("0:999:5000:0")).isEmpty());
    ASSERT_TRUE(canonicalizeLookAssistKeyframes(QStringLiteral("garbage")).isEmpty());

    // End-to-end ReceiptLoader XML boundary rejection.
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString badXmlPath = dir.filePath(QStringLiteral("malformed_dynamic.marxml"));
    {
        QFile f(badXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistDynamic"), QStringLiteral("2"));
        w.writeTextElement(QStringLiteral("lookAssistKeyframes"), QStringLiteral("10:0:5000:0;5:0:5000:0"));
        w.writeEndElement();
        w.writeEndDocument();
    }
    ReceiptSettings loaded;
    QString err;
    ASSERT_TRUE(ReceiptLoader::loadFromFile(badXmlPath, &loaded, &err));
    ASSERT_FALSE(loaded.lookAssistDynamic());
    ASSERT_TRUE(loaded.lookAssistKeyframes().isEmpty());

    // Valid "true" flag + valid keyframes round-trip canonically.
    const QString trueXmlPath = dir.filePath(QStringLiteral("true_dynamic.marxml"));
    {
        QFile f(trueXmlPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QXmlStreamWriter w(&f);
        w.setAutoFormatting(true);
        w.writeStartDocument();
        w.writeStartElement(QStringLiteral("receipt"));
        w.writeAttribute(QStringLiteral("version"), QStringLiteral("4"));
        w.writeTextElement(QStringLiteral("lookAssistEnabled"), QStringLiteral("1"));
        w.writeTextElement(QStringLiteral("lookAssistDynamic"), QStringLiteral("true"));
        w.writeTextElement(QStringLiteral("lookAssistKeyframes"), QStringLiteral("0:10:5200:-3;60:90:6100:4"));
        w.writeEndElement();
        w.writeEndDocument();
    }
    ASSERT_TRUE(ReceiptLoader::loadFromFile(trueXmlPath, &loaded, &err));
    ASSERT_TRUE(loaded.lookAssistDynamic());
    ASSERT_EQ(std::string("0:10:5200:-3;60:90:6100:4"), loaded.lookAssistKeyframes().toStdString());
}

TEST(LookAssistDynamic, CdngResumeDigestDistinguishesCurvesAndSkipsStatic)
{
    LookAssistKeyframeCurve emptyCurve;
    ASSERT_TRUE(lookAssistDynamicCurveDigest(emptyCurve).isEmpty());

    LookAssistKeyframeCurve staticCurve;
    staticCurve.keyframes = { { 0, 20, 5600, 0 } };
    ASSERT_TRUE(lookAssistDynamicCurveDigest(staticCurve).isEmpty());

    LookAssistKeyframeCurve curveA;
    curveA.keyframes = { { 0, 20, 5400, -2 }, { 60, 100, 6200, 4 } };
    const QString digestA1 = lookAssistDynamicCurveDigest(curveA);
    const QString digestA2 = lookAssistDynamicCurveDigest(curveA);
    ASSERT_EQ(16, digestA1.size());
    ASSERT_EQ(digestA1.toStdString(), digestA2.toStdString());

    LookAssistKeyframeCurve curveB = curveA;
    curveB.keyframes[1].exposure = 110;
    const QString digestB = lookAssistDynamicCurveDigest(curveB);
    ASSERT_EQ(16, digestB.size());
    ASSERT_TRUE(digestA1 != digestB);
}

TEST(LookAssistDynamic, ExportReadinessAndInFlightManualTrimWiring)
{
    // Static Look Assist landed -> frozen.
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, false, QString()));
    // Dynamic Look Assist landed with valid curve -> frozen (preserves user trims).
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QStringLiteral("0:10:5200:0;30:80:6000:2")));
    // Dynamic Look Assist landed but curve still pending (empty or malformed) -> NOT frozen.
    ASSERT_FALSE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QString()));
    ASSERT_FALSE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QStringLiteral("malformed")));
    // r4 #3: Dynamic Look Assist that ALREADY reverted via safety fallback -> settled, freeze baseline verbatim!
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, true, true, QString(), true));
    // Look Assist disabled -> stays frozen even if dynamic bit is set.
    ASSERT_TRUE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        true, false, true, QString()));
    // Base not frozen -> stays not frozen.
    ASSERT_FALSE(export_receipt::shouldFreezeLookAssistWithDynamicReadiness(
        false, true, true, QStringLiteral("0:10:5200:0;30:80:6000:2")));

    // Verify async Look Assist landing, clean sampler shutdown, and in-flight trim wiring in MainWindow.cpp.
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_FALSE(mainWindowPath.isEmpty());
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwSource = QString::fromUtf8(mwFile.readAll());
    ASSERT_TRUE(mwSource.contains(QStringLiteral("m_dynamicLookAssistSampler.stopAndJoin();")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("startDynamicLookAssistSamplingForReceipt( activeReceipt, r.analysisFrame, m_lastLookAssistWbBounds );")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("landedCurve.applyManualOffset( dExp, dTemp, dTint );")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("export_receipt::shouldFreezeLookAssistWithDynamicReadiness(")));

    // Source-pin RenderFrameThread.cpp: must use mlvSetThreadLocalProcessingOverride, never mutate m_pMlvObject->processing.
    const QString rftPath = repo_file_path(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    QFile rftFile(rftPath);
    ASSERT_TRUE(rftFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString rftSource = QString::fromUtf8(rftFile.readAll());
    ASSERT_TRUE(rftSource.contains(QStringLiteral("mlvSetThreadLocalProcessingOverride")));
    ASSERT_FALSE(rftSource.contains(QStringLiteral("processingSetExposureStops( m_pMlvObject->processing")));

    // Source-pin DynamicLookAssistSampler.h: must open with MLV_OPEN_FULL (not MLV_OPEN_PREVIEW) and join on shutdown.
    const QString samplerPath = repo_file_path(QStringLiteral("platform/qt/DynamicLookAssistSampler.h"));
    QFile samplerFile(samplerPath);
    ASSERT_TRUE(samplerFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString samplerSource = QString::fromUtf8(samplerFile.readAll());
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("MLV_OPEN_FULL")));
    ASSERT_FALSE(samplerSource.contains(QStringLiteral("MLV_OPEN_PREVIEW")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("void stopAndJoin()")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("m_thread.join()")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("processingFreeClone( privateProc )")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("if( stoppedPtr->load( std::memory_order_acquire ) ) return;")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("Qt::DirectConnection")));
    ASSERT_TRUE(samplerSource.contains(QStringLiteral("genPtr->compare_exchange_strong(")));

    // Major #3 + r4 #2: pending manual trim delta math + <=1-keyframe direct receipt application (with bounds clamping).
    const export_receipt::DynamicPendingTrimDelta noTrim =
        export_receipt::computeDynamicPendingTrimDelta(40, 5600, -2, 40, 5600, -2);
    ASSERT_FALSE(noTrim.active);
    const export_receipt::DynamicPendingTrimDelta trim =
        export_receipt::computeDynamicPendingTrimDelta(75, 5950, 3, 40, 5600, -2);
    ASSERT_TRUE(trim.active);
    ASSERT_EQ(35, trim.dExp);
    ASSERT_EQ(350, trim.dTemp);
    ASSERT_EQ(5, trim.dTint);
    LookAssistKeyframeCurve sampledCurve;
    sampledCurve.keyframes = { { 0, 40, 5600, -2 }, { 60, 120, 6200, 4 } };
    sampledCurve.applyManualOffset(trim.dExp, trim.dTemp, trim.dTint);
    ASSERT_EQ(75, sampledCurve.keyframes[0].exposure);
    ASSERT_EQ(5950, sampledCurve.keyframes[0].temperature);
    ASSERT_EQ(3, sampledCurve.keyframes[0].tint);
    ASSERT_EQ(155, sampledCurve.keyframes[1].exposure);
    ASSERT_EQ(6550, sampledCurve.keyframes[1].temperature);
    ASSERT_EQ(9, sampledCurve.keyframes[1].tint);

    // <= 1 keyframe (constant-lighting collapse or 1-frame cut): pending trim applies directly onto receipt & clamps.
    ReceiptSettings singleKfReceipt;
    singleKfReceipt.setExposure(380);
    singleKfReceipt.setTemperature(9800);
    singleKfReceipt.setTint(98);
    export_receipt::applyDynamicPendingTrimToReceipt(&singleKfReceipt, trim);
    ASSERT_EQ(400, singleKfReceipt.exposure());
    ASSERT_EQ(10000, singleKfReceipt.temperature());
    ASSERT_EQ(100, singleKfReceipt.tint());

    ReceiptSettings defaultTempReceipt;
    defaultTempReceipt.setExposure(20);
    defaultTempReceipt.setTemperature(-1);
    defaultTempReceipt.setTint(-5);
    export_receipt::applyDynamicPendingTrimToReceipt(&defaultTempReceipt, trim);
    ASSERT_EQ(55, defaultTempReceipt.exposure());
    ASSERT_EQ(6350, defaultTempReceipt.temperature());
    ASSERT_EQ(0, defaultTempReceipt.tint());

    // Blocker #2 + Majors #3, #4, #5 + r4/r5 source pins in MainWindow.cpp.
    // CPU-MASTER-BASELINE-FREEZE-1 r3: the playing prewarm snapshot is the owner-thread render-override clone.
    ASSERT_TRUE(mwSource.contains(QStringLiteral("processingCloneForRenderOverrideOnOwnerThread( m_pProcessingObject )")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("m_exportPendingDynamicTrims")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.remove( receiptTarget )")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("&& !m_exportQueue.first()->isExportSnapshot()")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("&& !m_lastLookAssistSafetyFallback")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("avfDynamicActive")));
}

TEST(LookAssistDynamic, R7SafetyFallbackToggleResetKeyframesAndBatchNoLookAssistParity)
{
    // 1. Dynamic toggle after safety fallback (or MLVAPP_NO_LOOK_ASSIST=1) must NOT sample or erase fallback state.
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, true, true, false));
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, true, false, true));
    ASSERT_TRUE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, true, false, false));
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(true, false, false, false));
    ASSERT_FALSE(export_receipt::shouldStartDynamicLookAssistOnToggle(false, true, false, false));

    // 2. setReceipt() only persists an active curve owned by the target receipt;
    //    reset/replace with an empty curve clears stored keyframes.
    const QString savedCurve = QStringLiteral("0:20:5400:0;30:80:6000:4");
    ASSERT_EQ(savedCurve.toStdString(),
              export_receipt::serializedDynamicKeyframesForSetReceipt(true, true, true, savedCurve).toStdString());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(true, true, false, savedCurve).isEmpty());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(true, true, true, QString()).isEmpty());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(false, true, true, savedCurve).isEmpty());
    ASSERT_TRUE(export_receipt::serializedDynamicKeyframesForSetReceipt(true, false, true, savedCurve).isEmpty());

    // 3. Batch export Dynamic gate requires lookAssistApplied (MLVAPP_NO_LOOK_ASSIST=1 parity
    //    between rendered video export and CinemaDNG export).
    ReceiptSettings dynamicReceipt;
    dynamicReceipt.setLookAssistEnabled(true);
    dynamicReceipt.setLookAssistDynamic(true);
    dynamicReceipt.setLookAssistKeyframes(savedCurve);

    LookAssistKeyframeCurve resolvedCurve;
    ASSERT_FALSE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(false, &dynamicReceipt, &resolvedCurve));
    ASSERT_TRUE(resolvedCurve.isEmpty());

    ASSERT_TRUE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(true, &dynamicReceipt, &resolvedCurve));
    ASSERT_TRUE(resolvedCurve.isDynamic());
    ASSERT_EQ(static_cast<size_t>(2), resolvedCurve.keyframes.size());

    // Static / disabled / single-keyframe receipts stay inactive even when lookAssistApplied == true.
    ReceiptSettings singleKfReceipt = dynamicReceipt;
    singleKfReceipt.setLookAssistKeyframes(QStringLiteral("0:20:5400:0"));
    ASSERT_FALSE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(true, &singleKfReceipt, &resolvedCurve));
    ASSERT_TRUE(resolvedCurve.isEmpty());

    ReceiptSettings disabledReceipt = dynamicReceipt;
    disabledReceipt.setLookAssistEnabled(false);
    ASSERT_FALSE(ReceiptApplier::resolveBatchDynamicLookAssistCurve(true, &disabledReceipt, &resolvedCurve));

    // Source wiring pins in MainWindow.cpp & BatchRunner.cpp.
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwSource = QString::fromUtf8(mwFile.readAll());

    const int togglePos = mwSource.indexOf(QStringLiteral("void MainWindow::on_checkBoxLookAssistDynamic_clicked("));
    ASSERT_TRUE(togglePos >= 0);
    const int toggleEnd = mwSource.indexOf(QStringLiteral("void MainWindow::on_checkBoxLutEnable_clicked("), togglePos);
    ASSERT_TRUE(toggleEnd > togglePos);
    const QString toggleBody = mwSource.mid(togglePos, toggleEnd - togglePos);
    ASSERT_FALSE(toggleBody.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.remove(")));
    ASSERT_TRUE(toggleBody.contains(QStringLiteral("export_receipt::shouldStartDynamicLookAssistOnToggle(")));
    ASSERT_TRUE(toggleBody.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.contains( ACTIVE_RECEIPT )")));

    const int resetPos = mwSource.indexOf(QStringLiteral("void MainWindow::on_actionResetReceipt_triggered()"));
    ASSERT_TRUE(resetPos >= 0);
    const int resetEnd = mwSource.indexOf(QStringLiteral("void MainWindow::on_actionCopyRecept_triggered()"), resetPos);
    ASSERT_TRUE(resetEnd > resetPos);
    const QString resetBody = mwSource.mid(resetPos, resetEnd - resetPos);
    const int clearKfPos = resetBody.indexOf(QStringLiteral("resetDynamicLookAssistStateForReceipt( ACTIVE_RECEIPT );"));
    const int setReceiptPos = resetBody.indexOf(QStringLiteral("setReceipt( ACTIVE_RECEIPT );"));
    ASSERT_TRUE(clearKfPos >= 0 && setReceiptPos > clearKfPos);
    const QString mwHeaderPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.h"));
    QFile mwHeaderFile(mwHeaderPath);
    ASSERT_TRUE(mwHeaderFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mwHeaderSource = QString::fromUtf8(mwHeaderFile.readAll());
    const int helperPos = mwHeaderSource.indexOf(QStringLiteral("void resetDynamicLookAssistStateForReceipt("));
    ASSERT_TRUE(helperPos >= 0);
    const int helperEnd = mwHeaderSource.indexOf(QStringLiteral("\n    }"), helperPos);
    ASSERT_TRUE(helperEnd > helperPos);
    const QString helperBody = mwHeaderSource.mid(helperPos, helperEnd - helperPos);
    ASSERT_TRUE(helperBody.contains(QStringLiteral("receipt->setLookAssistKeyframes( QString() );")));
    ASSERT_TRUE(helperBody.contains(QStringLiteral("m_activeDynamicLookCurve.keyframes.clear();")));
    ASSERT_TRUE(helperBody.contains(QStringLiteral("m_lookAssistSafetyFallbackReceipts.remove( receipt );")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("export_receipt::serializedDynamicKeyframesForSetReceipt(")));

    const QString batchPath = repo_file_path(QStringLiteral("src/batch/BatchRunner.cpp"));
    QFile batchFile(batchPath);
    ASSERT_TRUE(batchFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString batchSource = QString::fromUtf8(batchFile.readAll());
    ASSERT_TRUE(batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\n"
        "            lookAssistApplied, receipt, &renderedDynamicCurve )"))
        || batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\r\n"
        "            lookAssistApplied, receipt, &renderedDynamicCurve )")));
    ASSERT_TRUE(batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\n"
        "            lookAssistApplied, receipt, &cdngDynamicCurve )"))
        || batchSource.contains(QStringLiteral(
        "ReceiptApplier::resolveBatchDynamicLookAssistCurve(\r\n"
        "            lookAssistApplied, receipt, &cdngDynamicCurve )")));

    // r8 #1: MLVAPP_NO_LOOK_ASSIST=1 suppresses GUI Dynamic toggle, background sampling, preview, and GUI exports.
    ASSERT_TRUE(toggleBody.contains(QStringLiteral("export_receipt::isLookAssistDisabledByEnv()")));
    ASSERT_TRUE(mwSource.contains(QStringLiteral("!export_receipt::isLookAssistDisabledByEnv()")));
    const int samplerStartPos = mwSource.indexOf(QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_TRUE(samplerStartPos >= 0);
    const QString samplerStartHead = mwSource.mid(samplerStartPos, 400);
    ASSERT_TRUE(samplerStartHead.contains(QStringLiteral("if( export_receipt::isLookAssistDisabledByEnv() )")));

    // r8 #2: flavor switch (via on_checkBoxLookAssistEnable_clicked(true)) unconditionally clears previous flavor's
    // active and serialized dynamic keyframes so the new flavor never reloads the previous flavor's curve.
    const int enablePos = mwSource.indexOf(QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked("));
    ASSERT_TRUE(enablePos >= 0);
    const QString enableHead = mwSource.mid(enablePos, 5000);
    const int clearCurvePos = enableHead.indexOf(QStringLiteral("m_activeDynamicLookCurve.keyframes.clear();"));
    const int clearReceiptKfPos = enableHead.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistKeyframes( QString() );"));
    const int ifCheckedPos = enableHead.indexOf(QStringLiteral("if( checked )"));
    ASSERT_TRUE(clearCurvePos >= 0 && clearReceiptKfPos >= 0 && ifCheckedPos > clearReceiptKfPos && ifCheckedPos > clearCurvePos);

    // r12/r13 #4: exercise applyDynamicLookaheadPreviewConfig directly for both GPU and CPU preview modes,
    // verifying an active current frame followed by an inactive lookahead frame restores baseCfg on both fields.
    struct FakePreviewConfig { int expTag = 0; };
    const FakePreviewConfig baseCfg{ 10 };
    const FakePreviewConfig currentOverriddenCfg{ 250 };
    const FakePreviewConfig futureDynCfg{ 180 };

    // GPU preview mode: current active -> future inactive restores BOTH gpuPreviewProcessingConfig and gpuPresentationOptions.previewProcessing.
    FakePreviewConfig gpuCfg = currentOverriddenCfg;
    FakePreviewConfig gpuPresCfg = currentOverriddenCfg;
    int dynBuilds = 0;
    int baseBuilds = 0;
    export_receipt::applyDynamicLookaheadPreviewConfig(
        true, false, true, false, &gpuCfg, &gpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(0, dynBuilds);
    ASSERT_EQ(1, baseBuilds);
    ASSERT_EQ(baseCfg.expTag, gpuCfg.expTag);
    ASSERT_EQ(baseCfg.expTag, gpuPresCfg.expTag);

    // CPU preview mode: current active -> future inactive restores gpuPreviewProcessingConfig (leaving gpuPresCfg untouched).
    FakePreviewConfig cpuCfg = currentOverriddenCfg;
    FakePreviewConfig cpuPresCfg = currentOverriddenCfg;
    export_receipt::applyDynamicLookaheadPreviewConfig(
        false, true, true, false, &cpuCfg, &cpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(0, dynBuilds);
    ASSERT_EQ(2, baseBuilds);
    ASSERT_EQ(baseCfg.expTag, cpuCfg.expTag);
    ASSERT_EQ(currentOverriddenCfg.expTag, cpuPresCfg.expTag);

    // GPU preview mode: future active updates BOTH fields to futureDynCfg.
    export_receipt::applyDynamicLookaheadPreviewConfig(
        true, false, true, true, &gpuCfg, &gpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(1, dynBuilds);
    ASSERT_EQ(2, baseBuilds);
    ASSERT_EQ(futureDynCfg.expTag, gpuCfg.expTag);
    ASSERT_EQ(futureDynCfg.expTag, gpuPresCfg.expTag);

    // Both inactive: neither builder runs.
    export_receipt::applyDynamicLookaheadPreviewConfig(
        true, false, false, false, &gpuCfg, &gpuPresCfg,
        [&]() { ++dynBuilds; return futureDynCfg; },
        [&]() { ++baseBuilds; return baseCfg; });
    ASSERT_EQ(1, dynBuilds);
    ASSERT_EQ(2, baseBuilds);

    ASSERT_TRUE(mwSource.contains(QStringLiteral("export_receipt::applyDynamicLookaheadPreviewConfig(")));
}

TEST(LookAssistDynamic, RejectedPatchSolveFallsBackToNeutralBalanceWhiteBalance)
{
    LookAssistStats stats;
    stats.balanceSamples = 250;
    stats.balanceR = 148.0;
    stats.balanceG = 132.0;
    stats.balanceB = 112.0; // warm cast: B - R = -36

    LookAssistAutoWhiteBalancePatch patch;
    patch.valid = true;
    patch.luma = 180.0;
    patch.chroma = 1.0;

    LookAssistKeyframe anchor;
    anchor.frameIndex = 0;
    anchor.exposure = 0;
    anchor.temperature = 6000;
    anchor.tint = 0;

    LookAssistWhiteBalanceBounds bounds;
    bounds.minTemperature = 2500;
    bounds.maxTemperature = 10000;
    bounds.minTint = -50;
    bounds.maxTint = 50;

    int rejectedTemp = 0;
    int rejectedTint = 0;
    lookAssistResolveDynamicSampleWhiteBalance(
        stats, patch, /*hasPatchSolve=*/false,
        anchor.temperature, anchor.tint,
        anchor, bounds, &rejectedTemp, &rejectedTint );
    ASSERT_TRUE( rejectedTemp < anchor.temperature - 500 );

    int acceptedTemp = 0;
    int acceptedTint = 0;
    lookAssistResolveDynamicSampleWhiteBalance(
        stats, patch, /*hasPatchSolve=*/true,
        anchor.temperature, anchor.tint,
        anchor, bounds, &acceptedTemp, &acceptedTint );
    ASSERT_EQ( anchor.temperature, acceptedTemp );
    ASSERT_EQ( anchor.tint, acceptedTint );

    const QString applierPath = repo_file_path(QStringLiteral("src/batch/ReceiptApplier.cpp"));
    QFile applierFile(applierPath);
    ASSERT_TRUE(applierFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString applierSrc = QString::fromUtf8(applierFile.readAll());
    const int assignPos = applierSrc.indexOf(QStringLiteral("hasPatchSolve = ( findMlvWhiteBalanceIsolated("));
    ASSERT_TRUE(assignPos >= 0);
    const int semiPos = applierSrc.indexOf(QLatin1Char(';'), assignPos);
    ASSERT_TRUE(semiPos > assignPos);
    ASSERT_TRUE(applierSrc.mid(assignPos, semiPos - assignPos + 1).contains(QStringLiteral("!= 0 );")));
}

// CPU-MASTER-BASELINE-FREEZE-1: BACHELOR-MASTER-BASELINE-1 r22 showed one ~1.0-1.27 s present gap on every leg, at
// the frame where the Dynamic Look Assist sampler landed during play. The landing lambda ran the dynamic GPU config
// prewarm synchronously on the GUI thread. While playing, the prewarm order starts at the current frame so the tuples
// the playhead reaches first are built first, and it is capped as the synchronous prewarm always was. (r2: the build
// itself moved to a worker thread; see the PrewarmWorker* tests below.)
TEST(LookAssistDynamic, PrewarmOrderStartsAtPlayheadAndIsCapped)
{
    using lookassist_prewarm::Tuple;

    // a) An r22-shaped curve: M16-1243 has 937 frames and the sampler landed 13 keyframes.
    LookAssistKeyframeCurve curve;
    curve.keyframes = {
        {   0,  40, 5200, -2 }, {  78,  65, 5350,  0 }, { 156, 110, 5600,  3 }, { 234,  95, 5900,  5 },
        { 312,  60, 6150,  2 }, { 390,  20, 6400, -1 }, { 468, -15, 6250, -4 }, { 546,  10, 6000, -2 },
        { 624,  55, 5750,  1 }, { 702,  90, 5500,  4 }, { 780, 120, 5300,  6 }, { 858,  80, 5450,  2 },
        { 936,  45, 5600,  0 }
    };
    ASSERT_TRUE(curve.isDynamic());
    const int totalFrames = 937;
    const size_t maxTuples = 256u - 8u; // kDynamicGpuConfigCacheCapacity - 8, as the synchronous prewarm caps it
    const auto eval = [&curve](int f) {
        const LookAssistKeyframe kf = curve.evaluate(f);
        return Tuple{ kf.exposure, kf.temperature, kf.tint };
    };
    const auto quant = [](int &e, int &t, int &ti) { lookassist_prewarm::quantizePlaybackDynamicOverride(e, t, ti); };

    // The quantizer is the playback one MainWindow uses: steps 5 / 25 / 2, rounding half away from zero.
    int qe = 42, qt = 5212, qti = -3;
    lookassist_prewarm::quantizePlaybackDynamicOverride(qe, qt, qti);
    ASSERT_EQ(40, qe);
    ASSERT_EQ(5200, qt);
    ASSERT_EQ(-4, qti);
    qe = -43; qt = 5238; qti = 3;
    lookassist_prewarm::quantizePlaybackDynamicOverride(qe, qt, qti);
    ASSERT_EQ(-45, qe);
    ASSERT_EQ(5250, qt);
    ASSERT_EQ(4, qti);

    const int startFrame = 130; // r22 3ba8365a: the curve landed at position=130 with play on
    const std::vector<Tuple> order = lookassist_prewarm::buildPrewarmOrder(totalFrames, startFrame, eval, quant, maxTuples);
    ASSERT_TRUE(order.size() > 2);
    ASSERT_TRUE(order.size() <= maxTuples);
    Tuple first = eval(startFrame);
    quant(first.exposure, first.temperature, first.tint);
    ASSERT_EQ(first.exposure, order.front().exposure);
    ASSERT_EQ(first.temperature, order.front().temperature);
    ASSERT_EQ(first.tint, order.front().tint);
    for (size_t i = 0; i < order.size(); ++i)
    {
        for (size_t j = i + 1; j < order.size(); ++j)
        {
            ASSERT_FALSE(order[i] == order[j]);
        }
    }
    // Every quantized tuple the clip can reach is in the order (it is under the cap), in first-reach order from
    // startFrame, wrapping past the last frame.
    std::vector<Tuple> expected;
    for (int i = 0; i < totalFrames; ++i)
    {
        Tuple t = eval((startFrame + i) % totalFrames);
        quant(t.exposure, t.temperature, t.tint);
        bool seen = false;
        for (const Tuple &e : expected) seen = seen || e == t;
        if (!seen) expected.push_back(t);
    }
    ASSERT_EQ(expected.size(), order.size());
    for (size_t i = 0; i < order.size(); ++i)
    {
        ASSERT_TRUE(expected[i] == order[i]);
    }
    // From frame 0 the order is exactly what the synchronous prewarm walks today.
    const std::vector<Tuple> fromZero = lookassist_prewarm::buildPrewarmOrder(totalFrames, 0, eval, quant, maxTuples);
    ASSERT_EQ(order.size(), fromZero.size());
    Tuple zero = eval(0);
    quant(zero.exposure, zero.temperature, zero.tint);
    ASSERT_TRUE(zero == fromZero.front());

    // The cap holds on a curve that reaches more unique tuples than the cache can keep.
    LookAssistKeyframeCurve wide;
    wide.keyframes = { { 0, -400, 2000, -100 }, { 936, 400, 10000, 100 } };
    const auto wideEval = [&wide](int f) {
        const LookAssistKeyframe kf = wide.evaluate(f);
        return Tuple{ kf.exposure, kf.temperature, kf.tint };
    };
    ASSERT_EQ(maxTuples, lookassist_prewarm::buildPrewarmOrder(totalFrames, 0, wideEval, quant, maxTuples).size());
    // Degenerate inputs: no frames -> empty; an out-of-range start is clamped.
    ASSERT_TRUE(lookassist_prewarm::buildPrewarmOrder(0, 0, eval, quant, maxTuples).empty());
    ASSERT_TRUE(lookassist_prewarm::buildPrewarmOrder(totalFrames, 5000, eval, quant, maxTuples).size() == order.size());

    // d) Source pins: both call sites route through the scheduler; the landing lambda no longer prewarms synchronously.
    const QString mainWindowPath = repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp"));
    QFile mwFile(mainWindowPath);
    ASSERT_TRUE(mwFile.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString mw = QString::fromUtf8(mwFile.readAll());
    const int fnAt = mw.indexOf(QStringLiteral("void MainWindow::startDynamicLookAssistSamplingForReceipt("));
    ASSERT_TRUE(fnAt >= 0);
    const int lambdaAt = mw.indexOf(QStringLiteral("m_dynamicLookAssistSampler.start("), fnAt);
    const int progressAt = mw.indexOf(QStringLiteral("[this]( int completed, int total )"), lambdaAt);
    ASSERT_TRUE(lambdaAt > fnAt && progressAt > lambdaAt);
    const QString landing = mw.mid(lambdaAt, progressAt - lambdaAt);
    ASSERT_TRUE(landing.contains(QStringLiteral("scheduleDynamicGpuConfigCachePrewarm( \"landing\" );")));
    ASSERT_FALSE(landing.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve();")));
    // The prewarm is scheduled before sample_complete is logged, as the synchronous call was.
    ASSERT_TRUE(landing.indexOf(QStringLiteral("scheduleDynamicGpuConfigCachePrewarm(")) <
                landing.indexOf(QStringLiteral("look_assist.dynamic.sample_complete")));

    const int queueAt = mw.indexOf(QStringLiteral("&m_lastQueuedPlaybackProcessingReason );"));
    ASSERT_TRUE(queueAt >= 0);
    const int queueEnd = mw.indexOf(QStringLiteral("if( playbackProcessingSelected"), queueAt);
    ASSERT_TRUE(queueEnd > queueAt);
    const QString queue = mw.mid(queueAt, queueEnd - queueAt);
    ASSERT_TRUE(queue.contains(QStringLiteral("scheduleDynamicGpuConfigCachePrewarm( \"queue\" );")));
    ASSERT_FALSE(queue.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve();")));

    // The synchronous prewarm is reached only through the scheduler (definition + its one call there).
    ASSERT_EQ(2, static_cast<int>(mw.count(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve("))));
    const int schedAt = mw.indexOf(QStringLiteral("void MainWindow::scheduleDynamicGpuConfigCachePrewarm( const char *site )"));
    ASSERT_TRUE(schedAt >= 0);
    const int schedEnd = mw.indexOf(QStringLiteral("\nvoid MainWindow::"), schedAt + 10);
    ASSERT_TRUE(schedEnd > schedAt);
    const QString sched = mw.mid(schedAt, schedEnd - schedAt);
    ASSERT_TRUE(sched.contains(QStringLiteral("ui->actionPlay->isChecked()")));
    ASSERT_TRUE(sched.contains(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve(")));
    ASSERT_TRUE(mw.contains(QStringLiteral("look_assist.dynamic.prewarm")));
    // r2: the 0 ms QTimer slice chain is gone; the build runs on m_dynamicPrewarmWorker instead.
    ASSERT_FALSE(mw.contains(QStringLiteral("QTimer::singleShot( 0, this, [this]() { runDynamicGpuConfigCachePrewarmSlice(); } );")));
}

// CPU-MASTER-BASELINE-FREEZE-1 r2: r1's 0 ms slice chain still held presentation, because one dynamic config build costs
// 70-135 ms on Bachelor and a slice always builds at least one (5aabf5ff: max_slice_ms=78.6, ui_latency 475 ms at frame
// 98). While playing, the configs are now built on lookassist_prewarm::SerialPrewarmWorker from one GUI-thread snapshot,
// and the GUI thread only inserts the finished results.
namespace
{

struct PrewarmGate
{
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    void release()
    {
        {
            std::lock_guard<std::mutex> lock(m);
            open = true;
        }
        cv.notify_all();
    }
    void wait()
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [this]() { return open; });
    }
};

// Declared AFTER the worker it guards, so it runs first during unwinding and a failed assertion never leaves the worker
// joined on a build that is still waiting for the gate.
struct PrewarmGateReleaser
{
    PrewarmGate &gate;
    ~PrewarmGateReleaser() { gate.release(); }
};

struct PrewarmPostLog
{
    std::mutex m;
    std::condition_variable cv;
    std::vector<uint64_t> generations;
    std::vector<lookassist_prewarm::Tuple> tuples;
    std::vector<int> results;
    void add(uint64_t gen, const lookassist_prewarm::Tuple &t, int result)
    {
        {
            std::lock_guard<std::mutex> lock(m);
            generations.push_back(gen);
            tuples.push_back(t);
            results.push_back(result);
        }
        cv.notify_all();
    }
    bool waitForCount(size_t n, int timeoutMs)
    {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() { return tuples.size() >= n; });
    }
    size_t count()
    {
        std::lock_guard<std::mutex> lock(m);
        return tuples.size();
    }
};

std::vector<lookassist_prewarm::Tuple> prewarmTestOrder(int n)
{
    std::vector<lookassist_prewarm::Tuple> order;
    for (int i = 0; i < n; ++i)
    {
        order.push_back(lookassist_prewarm::Tuple{ -30 + 5 * i, 5200 + 25 * i, -4 + 2 * (i % 5) });
    }
    return order;
}

bool waitForFlag(const std::atomic<bool> &flag, int timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!flag.load())
    {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

QString prewarmReadMainWindowSource()
{
    QFile file(repo_file_path(QStringLiteral("platform/qt/MainWindow.cpp")));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    return QString::fromUtf8(file.readAll());
}

// The text of a MainWindow.cpp function from its signature to its closing brace at column 0 (empty when absent).
QString prewarmFunctionBody(const QString &src, const QString &signature)
{
    const int at = src.indexOf(signature);
    if (at < 0) return QString();
    const int end = src.indexOf(QStringLiteral("\n}\n"), at);
    if (end < 0) return QString();
    return src.mid(at, end - at + 2);
}

} // namespace

TEST(LookAssistDynamic, PrewarmWorkerBuildsOffGuiThreadInPlayheadOrder)
{
    using lookassist_prewarm::SerialPrewarmWorker;
    using lookassist_prewarm::Tuple;

    const std::vector<Tuple> order = prewarmTestOrder(13);   // the owner curve has 13-15 unique tuples
    const std::thread::id testThread = std::this_thread::get_id();
    std::mutex buildMutex;
    std::vector<std::thread::id> buildThreads;
    std::vector<Tuple> built;
    std::atomic<int> threadStarts{ 0 };
    PrewarmPostLog log;
    uint64_t gen = 0;
    {
        SerialPrewarmWorker<int> worker;
        worker.setOnThreadStart([&]() { ++threadStarts; });
        gen = worker.start(
            order,
            [&](const Tuple &t) {
                std::lock_guard<std::mutex> lock(buildMutex);
                buildThreads.push_back(std::this_thread::get_id());
                built.push_back(t);
                return t.exposure * 1000 + t.tint;
            },
            [&](uint64_t g, const Tuple &t, int &&result) { log.add(g, t, result); });
        ASSERT_TRUE(gen != 0);
        ASSERT_EQ(gen, worker.generation());
        ASSERT_TRUE(log.waitForCount(order.size(), 20000));
        worker.stopAndJoin();
    }
    ASSERT_EQ(1, threadStarts.load());
    ASSERT_EQ(order.size(), built.size());
    ASSERT_EQ(order.size(), log.tuples.size());
    for (size_t i = 0; i < order.size(); ++i)
    {
        ASSERT_TRUE(buildThreads[i] != testThread);
        ASSERT_TRUE(buildThreads[i] == buildThreads[0]);   // one serial worker thread
        ASSERT_TRUE(built[i] == order[i]);                  // each tuple built exactly once, in playhead order
        ASSERT_TRUE(log.tuples[i] == order[i]);             // one post per tuple, in order
        ASSERT_EQ(gen, log.generations[i]);
        ASSERT_EQ(order[i].exposure * 1000 + order[i].tint, log.results[i]);
    }

    // Source pins: the playing branch starts the worker, the 0 ms slice timer is gone, and the build lambda reads only
    // the run's snapshot (never the live processing object, the clip, the UI or MainWindow).
    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const QString sched = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::scheduleDynamicGpuConfigCachePrewarm( const char *site )"));
    ASSERT_FALSE(sched.isEmpty());
    const int pausedAt = sched.indexOf(QStringLiteral("prewarmDynamicGpuConfigCacheForActiveCurve("));
    const int startAt = sched.indexOf(QStringLiteral("m_dynamicPrewarmWorker.start("));
    ASSERT_TRUE(pausedAt >= 0);
    ASSERT_TRUE(startAt > pausedAt);
    ASSERT_FALSE(mw.contains(QStringLiteral("QTimer::singleShot( 0, this, [this]() { runDynamicGpuConfigCachePrewarmSlice(); } );")));
    ASSERT_FALSE(mw.contains(QStringLiteral("runDynamicGpuConfigCachePrewarmSlice")));
    const int buildAt = sched.indexOf(QStringLiteral("::BuildFn build ="));
    const int postAt = sched.indexOf(QStringLiteral("::PostFn post ="), buildAt);
    ASSERT_TRUE(buildAt >= 0 && postAt > buildAt && startAt > postAt);
    const QString buildLambda = sched.mid(buildAt, postAt - buildAt);
    ASSERT_TRUE(buildLambda.contains(QStringLiteral("[job]")));
    ASSERT_TRUE(buildLambda.contains(QStringLiteral("gpuPreviewBuildDynamicOverride(")));
    ASSERT_FALSE(buildLambda.contains(QStringLiteral("m_pProcessingObject")));
    ASSERT_FALSE(buildLambda.contains(QStringLiteral("m_pMlvObject")));
    ASSERT_FALSE(buildLambda.contains(QStringLiteral("ui->")));
    ASSERT_FALSE(buildLambda.contains(QStringLiteral("this")));
    // The snapshot's dual_iso points at the job's own copy, never at the clip's llrawproc.
    ASSERT_TRUE(sched.contains(QStringLiteral("processingCloneForRenderOverrideOnOwnerThread( m_pProcessingObject )")));
    ASSERT_TRUE(sched.contains(QStringLiteral("->dual_iso = &job->dualIsoValue")));
}

TEST(LookAssistDynamic, PrewarmLateWorkerResultIsDroppedAfterDigestOrGenerationChange)
{
    using lookassist_prewarm::RunTicket;
    using lookassist_prewarm::SerialPrewarmWorker;
    using lookassist_prewarm::Tuple;
    using lookassist_prewarm::acceptResult;

    // Truth table: accepted only with the guards holding, the same nonzero generation and the same digest.
    const RunTicket ticket{ 7, 0xABCULL };
    ASSERT_TRUE(acceptResult(ticket, 7, true, 0xABCULL));
    ASSERT_FALSE(acceptResult(ticket, 7, false, 0xABCULL));
    ASSERT_FALSE(acceptResult(ticket, 8, true, 0xABCULL));
    ASSERT_FALSE(acceptResult(ticket, 6, true, 0xABCULL));
    ASSERT_FALSE(acceptResult(ticket, 7, true, 0xABDULL));
    ASSERT_FALSE(acceptResult(ticket, 8, false, 0xABDULL));
    ASSERT_FALSE(acceptResult(RunTicket{ 0, 0xABCULL }, 0, true, 0xABCULL));

    const std::vector<Tuple> order = prewarmTestOrder(13);

    // a) A gen1 build is in flight when the curve changes and gen2 starts: no gen1 result reaches the cache, every gen2
    // result does, in order.
    {
        PrewarmGate gate;
        std::atomic<bool> gen1Building{ false };
        std::atomic<uint64_t> currentDigest{ 0xA1ULL };
        std::mutex cacheMutex;
        std::vector<std::pair<uint64_t, Tuple>> cache;
        std::atomic<int> dropped{ 0 };
        std::condition_variable cacheCv;
        SerialPrewarmWorker<int> worker;
        PrewarmGateReleaser releaser{ gate };
        // Stands in for the GUI insert handler: the same acceptResult gate before the insert.
        const auto deliverFor = [&](uint64_t runDigest) {
            return [&, runDigest](uint64_t g, const Tuple &t, int &&) {
                if (acceptResult(RunTicket{ g, runDigest }, worker.generation(), true, currentDigest.load()))
                {
                    std::lock_guard<std::mutex> lock(cacheMutex);
                    cache.push_back({ g, t });
                    cacheCv.notify_all();
                }
                else
                {
                    ++dropped;
                }
            };
        };
        const uint64_t gen1 = worker.start(
            order,
            [&](const Tuple &) {
                gen1Building = true;
                gate.wait();
                return 1;
            },
            deliverFor(0xA1ULL));
        ASSERT_TRUE(waitForFlag(gen1Building, 10000));
        currentDigest = 0xB2ULL;
        const uint64_t gen2 = worker.start(order, [](const Tuple &) { return 2; }, deliverFor(0xB2ULL));
        ASSERT_TRUE(gen2 > gen1);
        gate.release();
        {
            std::unique_lock<std::mutex> lock(cacheMutex);
            ASSERT_TRUE(cacheCv.wait_for(lock, std::chrono::seconds(20), [&]() { return cache.size() >= order.size(); }));
        }
        worker.stopAndJoin();
        ASSERT_EQ(order.size(), cache.size());
        for (size_t i = 0; i < cache.size(); ++i)
        {
            ASSERT_EQ(gen2, cache[i].first);
            ASSERT_TRUE(cache[i].second == order[i]);
        }
    }

    // b) cancel() while a gen1 build is in flight: nothing is posted at all.
    {
        PrewarmGate gate;
        std::atomic<bool> building{ false };
        PrewarmPostLog log;
        SerialPrewarmWorker<int> worker;
        PrewarmGateReleaser releaser{ gate };
        const uint64_t gen1 = worker.start(
            order,
            [&](const Tuple &) {
                building = true;
                gate.wait();
                return 1;
            },
            [&](uint64_t g, const Tuple &t, int &&r) { log.add(g, t, r); });
        ASSERT_TRUE(waitForFlag(building, 10000));
        const uint64_t afterCancel = worker.cancel();
        ASSERT_TRUE(afterCancel > gen1);
        ASSERT_EQ(afterCancel, worker.generation());
        gate.release();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        worker.stopAndJoin();
        ASSERT_EQ(static_cast<size_t>(0), log.count());
    }

    // c) Results already queued to the GUI thread before the change (posted, not yet handled) are dropped at the
    // handler: a digest change alone drops them, and so does a generation change alone.
    {
        PrewarmPostLog queued;
        SerialPrewarmWorker<int> worker;
        const uint64_t digest = 0xC3ULL;
        const uint64_t gen1 = worker.start(order, [](const Tuple &t) { return t.exposure; },
                                           [&](uint64_t g, const Tuple &t, int &&r) { queued.add(g, t, r); });
        ASSERT_TRUE(queued.waitForCount(order.size(), 20000));
        int acceptedSameRun = 0;
        int acceptedAfterDigestChange = 0;
        for (uint64_t g : queued.generations)
        {
            ASSERT_EQ(gen1, g);
            if (acceptResult(RunTicket{ g, digest }, worker.generation(), true, digest)) ++acceptedSameRun;
            if (acceptResult(RunTicket{ g, digest }, worker.generation(), true, digest + 1)) ++acceptedAfterDigestChange;
        }
        ASSERT_EQ(static_cast<int>(order.size()), acceptedSameRun);
        ASSERT_EQ(0, acceptedAfterDigestChange);
        worker.cancel();
        int acceptedAfterCancel = 0;
        for (uint64_t g : queued.generations)
        {
            if (acceptResult(RunTicket{ g, digest }, worker.generation(), true, digest)) ++acceptedAfterCancel;
        }
        ASSERT_EQ(0, acceptedAfterCancel);
        worker.stopAndJoin();
    }

    // Source pin: the MainWindow insert handler re-checks the guards and digest, then the worker generation, before it
    // inserts, and rebinds the clone's dual_iso to the live processing object (never the job's copy).
    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const QString handler = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::onDynamicPrewarmWorkerResult("));
    ASSERT_FALSE(handler.isEmpty());
    const int digestAt = handler.indexOf(QStringLiteral("dynamicPrewarmDigestForActiveCurve("));
    const int acceptAt = handler.indexOf(QStringLiteral("lookassist_prewarm::acceptResult("));
    const int genAt = handler.indexOf(QStringLiteral("m_dynamicPrewarmWorker.generation()"));
    const int rebindAt = handler.indexOf(QStringLiteral("->dual_iso = m_pProcessingObject->dual_iso"));
    const int insertAt = handler.indexOf(QStringLiteral("insertDynamicGpuConfigCacheEntry("));
    ASSERT_TRUE(digestAt >= 0);
    ASSERT_TRUE(acceptAt > digestAt);
    ASSERT_TRUE(genAt > digestAt);
    ASSERT_TRUE(rebindAt > acceptAt);
    ASSERT_TRUE(insertAt > rebindAt);
}

TEST(LookAssistDynamic, PrewarmPendingTupleMissDefersToWorkerWhilePlaying)
{
    using lookassist_prewarm::Tuple;
    using lookassist_prewarm::deferMissToWorker;
    using lookassist_prewarm::tupleKey;

    const std::vector<Tuple> order = prewarmTestOrder(13);
    std::unordered_set<uint64_t> pending;
    for (size_t i = 0; i < 5; ++i) pending.insert(tupleKey(order[i]));

    ASSERT_TRUE(deferMissToWorker(true, true, pending, order[0]));
    ASSERT_TRUE(deferMissToWorker(true, true, pending, order[4]));
    ASSERT_FALSE(deferMissToWorker(false, true, pending, order[0]));   // no run in flight
    ASSERT_FALSE(deferMissToWorker(true, false, pending, order[0]));   // paused: the lazy build runs as before
    ASSERT_FALSE(deferMissToWorker(false, false, pending, order[0]));
    ASSERT_FALSE(deferMissToWorker(true, true, pending, order[7]));    // the run will not deliver this tuple
    ASSERT_FALSE(deferMissToWorker(true, true, std::unordered_set<uint64_t>(), order[0]));
    pending.erase(tupleKey(order[0]));                                  // landed: a later miss builds lazily
    ASSERT_FALSE(deferMissToWorker(true, true, pending, order[0]));

    // Source pin: dynamicOverrideCacheEntry defers before its lazy build, and the lazy build is the shared
    // gpuPreviewBuildDynamicOverride (one copy of the build for both paths).
    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const QString entry = prewarmFunctionBody(mw, QStringLiteral("const MainWindow::DynamicGpuConfigCacheEntry *MainWindow::dynamicOverrideCacheEntry("));
    ASSERT_FALSE(entry.isEmpty());
    const int deferAt = entry.indexOf(QStringLiteral("lookassist_prewarm::deferMissToWorker("));
    const int buildAt = entry.indexOf(QStringLiteral("gpuPreviewBuildDynamicOverride("));
    ASSERT_TRUE(deferAt >= 0);
    ASSERT_TRUE(buildAt > deferAt);
    ASSERT_TRUE(entry.indexOf(QStringLiteral("return nullptr;"), deferAt) < buildAt);
    ASSERT_FALSE(entry.contains(QStringLiteral("processingCloneForRenderOverride(")));
    ASSERT_TRUE(entry.contains(QStringLiteral("insertDynamicGpuConfigCacheEntry(")));
}

TEST(LookAssistDynamic, PrewarmWorkerStopJoinsWithBuildInFlightAndPostsNothingAfter)
{
    using lookassist_prewarm::SerialPrewarmWorker;
    using lookassist_prewarm::Tuple;

    const std::vector<Tuple> order = prewarmTestOrder(13);
    PrewarmGate gate;
    std::atomic<bool> building{ false };
    PrewarmPostLog log;
    std::unique_ptr<SerialPrewarmWorker<int>> worker(new SerialPrewarmWorker<int>());
    PrewarmGateReleaser releaser{ gate };
    worker->start(
        order,
        [&](const Tuple &) {
            building = true;
            gate.wait();
            return 1;
        },
        [&](uint64_t g, const Tuple &t, int &&r) { log.add(g, t, r); });
    ASSERT_TRUE(waitForFlag(building, 10000));
    std::thread opener([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        gate.release();
    });
    worker->stopAndJoin();   // returns once the in-flight build is released and the thread exits
    opener.join();
    ASSERT_EQ(static_cast<size_t>(0), log.count());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    ASSERT_EQ(static_cast<size_t>(0), log.count());
    worker->stopAndJoin();   // idempotent
    const uint64_t genAfterStop = worker->generation();
    ASSERT_EQ(genAfterStop, worker->start(order, [](const Tuple &) { return 3; },
                                          [&](uint64_t g, const Tuple &t, int &&r) { log.add(g, t, r); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ASSERT_EQ(static_cast<size_t>(0), log.count());
    worker.reset();          // the destructor is a no-op after stopAndJoin
    ASSERT_EQ(static_cast<size_t>(0), log.count());
    {
        SerialPrewarmWorker<int> neverStarted;
        neverStarted.stopAndJoin();
        neverStarted.stopAndJoin();
    }

    // Source pins: ~MainWindow joins the worker next to the sampler, and the clip lifecycle barrier cancels it before
    // the dynamic config cache is cleared.
    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const int samplerJoinAt = mw.indexOf(QStringLiteral("m_dynamicLookAssistSampler.stopAndJoin();"));
    const int workerJoinAt = mw.indexOf(QStringLiteral("m_dynamicPrewarmWorker.stopAndJoin();"));
    ASSERT_TRUE(samplerJoinAt >= 0);
    ASSERT_TRUE(workerJoinAt > samplerJoinAt && workerJoinAt - samplerJoinAt < 400);
    const int freeAt = mw.indexOf(QStringLiteral("QStringLiteral(\"clip_lifecycle.free\")"));
    ASSERT_TRUE(freeAt > 600);
    const QString barrier = mw.mid(freeAt - 600, 600);
    const int cancelAt = barrier.indexOf(QStringLiteral("m_dynamicPrewarmWorker.cancel();"));
    const int clearAt = barrier.indexOf(QStringLiteral("m_dynamicGpuConfigCache.clear();"));
    ASSERT_TRUE(cancelAt >= 0);
    ASSERT_TRUE(clearAt > cancelAt);
}

// CPU-MASTER-BASELINE-FREEZE-1 r3 (r2 PARTIAL SNAPSHOT_OVER_BUDGET; Grok G3 / G4, hub ACK on #1069).
namespace
{

QString r3ReadRepoText(const char *relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    return QString::fromUtf8(file.readAll());
}

// One pointer-holding member of processingObject_t: its dotted path (cs_zone.pre_calc_rgb_to_YCbCr), whether it is an
// array of pointers, and whether it is an aggregate that holds a pointer (te_variable::address).
struct ProcessingPointerMember
{
    QString path;
    bool array = false;
    bool aggregate = false;
};

// Every pointer member declared in the processingObject_t typedef of processing_object.h, nested structs included.
std::vector<ProcessingPointerMember> processingObjectPointerMembers(const QString &header)
{
    std::vector<ProcessingPointerMember> out;
    const int endAt = header.indexOf(QStringLiteral("} processingObject_t;"));
    if (endAt < 0) return out;
    const int startAt = header.lastIndexOf(QStringLiteral("typedef struct {"), endAt);
    if (startAt < 0) return out;
    const QString body = header.mid(startAt + 16, endAt - startAt - 16);
    const QRegularExpression pointerRe(QStringLiteral("^[A-Za-z_][\\w\\s]*\\*\\s*([A-Za-z_]\\w*)\\s*(\\[\\s*\\d+\\s*\\])?\\s*;$"));
    const QRegularExpression aggregateRe(QStringLiteral("^te_variable\\s+([A-Za-z_]\\w*)\\s*;$"));
    const QRegularExpression nestedEndRe(QStringLiteral("^\\}\\s*([A-Za-z_]\\w*)\\s*;$"));
    bool inBlockComment = false;
    bool nested = false;
    std::vector<ProcessingPointerMember> pendingNested;
    for (const QString &rawLine : body.split(QLatin1Char('\n')))
    {
        QString clean;
        int i = 0;
        while (i < rawLine.size())
        {
            if (inBlockComment)
            {
                const int close = rawLine.indexOf(QStringLiteral("*/"), i);
                if (close < 0) { i = rawLine.size(); }
                else { inBlockComment = false; i = close + 2; }
                continue;
            }
            if (rawLine.mid(i, 2) == QStringLiteral("/*")) { inBlockComment = true; i += 2; continue; }
            if (rawLine.mid(i, 2) == QStringLiteral("//")) break;
            clean += rawLine.at(i);
            ++i;
        }
        clean = clean.trimmed();
        if (clean.isEmpty()) continue;
        if (!nested && clean.startsWith(QStringLiteral("struct")) && clean.contains(QLatin1Char('{')))
        {
            nested = true;
            pendingNested.clear();
            continue;
        }
        if (nested)
        {
            const QRegularExpressionMatch close = nestedEndRe.match(clean);
            if (close.hasMatch())
            {
                for (ProcessingPointerMember m : pendingNested)
                {
                    m.path = close.captured(1) + QLatin1Char('.') + m.path;
                    out.push_back(m);
                }
                pendingNested.clear();
                nested = false;
                continue;
            }
        }
        ProcessingPointerMember member;
        const QRegularExpressionMatch p = pointerRe.match(clean);
        const QRegularExpressionMatch a = aggregateRe.match(clean);
        if (p.hasMatch())
        {
            member.path = p.captured(1);
            member.array = !p.captured(2).isEmpty();
        }
        else if (a.hasMatch())
        {
            member.path = a.captured(1);
            member.aggregate = true;
        }
        else
        {
            continue;
        }
        if (nested) pendingNested.push_back(member);
        else out.push_back(member);
    }
    return out;
}

// True when the clone function body rebinds the member to clone-owned (or cleared) memory.
bool processingCloneRebinds(const ProcessingPointerMember &m, const QString &cloneBody)
{
    if (m.aggregate) return cloneBody.contains(QStringLiteral("clone->") + m.path + QStringLiteral(".address ="));
    if (cloneBody.contains(QStringLiteral("clone->") + m.path + QStringLiteral(" ="))) return true;
    return m.array && cloneBody.contains(QStringLiteral("clone->") + m.path + QStringLiteral("[i] ="));
}

// True when the prewarm snapshot rebinds the member to the job's own copy and the insert handler rebinds the finished
// clone back to the live processing object.
bool processingPrewarmSnapshotRebinds(const ProcessingPointerMember &m, const QString &sched, const QString &handler)
{
    return sched.contains(QStringLiteral("job->snapshot->") + m.path + QStringLiteral(" = &job->"))
        && handler.contains(QStringLiteral("->") + m.path + QStringLiteral(" = m_pProcessingObject->") + m.path);
}

// The static allow-list: members that point at process-lifetime tables, never at per-object memory.
const QStringList &processingStaticPointerAllowList()
{
    static const QStringList allow = { QStringLiteral("image_profile") };
    return allow;
}

QStringList unclassifiedProcessingPointerMembers(const std::vector<ProcessingPointerMember> &members,
                                                 const QString &cloneBody, const QString &sched, const QString &handler)
{
    QStringList out;
    for (const ProcessingPointerMember &m : members)
    {
        if (processingCloneRebinds(m, cloneBody)) continue;
        if (processingPrewarmSnapshotRebinds(m, sched, handler)) continue;
        if (processingStaticPointerAllowList().contains(m.path)) continue;
        out << m.path;
    }
    return out;
}

} // namespace

// SNAPSHOT_OVER_BUDGET: r2's GUI snapshot was processingCloneForRenderOverride, i.e. processingCloneForAnalysis, which
// FNV-hashes the whole object (about 5.5 MB inline) and its 30 x 256 KB tables byte by byte before AND after the copy
// to detect a writer on another thread: about 27 MB hashed per snapshot, 28-64 ms on Bachelor. The playing snapshot is
// now one copy on the owner (GUI) thread, with no fingerprint passes, and the worker clones that private snapshot the
// same way.
TEST(LookAssistDynamic, PlayingPrewarmSnapshotIsOneOwnerThreadCopyWithoutFingerprintPasses)
{
    const QString raw = r3ReadRepoText("src/processing/raw_processing.c");
    ASSERT_FALSE(raw.isEmpty());
    const QString owner = prewarmFunctionBody(raw, QStringLiteral("processingObject_t * processingCloneForRenderOverrideOnOwnerThread(const processingObject_t * src)"));
    ASSERT_FALSE(owner.isEmpty());
    ASSERT_TRUE(owner.contains(QStringLiteral("processingCloneForAnalysisOnce(src)")));
    ASSERT_FALSE(owner.contains(QStringLiteral("processingCloneForAnalysis(src)")));
    ASSERT_FALSE(owner.contains(QStringLiteral("processing_analysis_source_fingerprint(")));
    // The vignette / gradient mask copies are one shared helper, so the two clones cannot drift.
    const QString full = prewarmFunctionBody(raw, QStringLiteral("processingObject_t * processingCloneForRenderOverride(const processingObject_t * src)"));
    ASSERT_FALSE(full.isEmpty());
    ASSERT_TRUE(full.contains(QStringLiteral("processingCloneForAnalysis(src)")));
    ASSERT_TRUE(full.contains(QStringLiteral("processing_clone_attach_render_override_masks(")));
    ASSERT_TRUE(owner.contains(QStringLiteral("processing_clone_attach_render_override_masks(")));

    // Declared with explicit C linkage next to processingCloneForRenderOverride.
    const QString header = r3ReadRepoText("src/processing/raw_processing.h");
    const int externAt = header.indexOf(QStringLiteral("extern \"C\" {"));
    const int declAt = header.indexOf(QStringLiteral("processingObject_t * processingCloneForRenderOverrideOnOwnerThread(const processingObject_t * processing);"));
    const int closeAt = header.indexOf(QStringLiteral("#ifdef __cplusplus\n}"), externAt);
    ASSERT_TRUE(externAt >= 0 && declAt > externAt && closeAt > declAt);

    // MainWindow's playing branch takes the owner-thread snapshot; the worker's build marks its source private; the
    // GUI-thread lazy build keeps the fingerprinted clone of the live object.
    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const QString sched = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::scheduleDynamicGpuConfigCachePrewarm( const char *site )"));
    ASSERT_TRUE(sched.contains(QStringLiteral("processingCloneForRenderOverrideOnOwnerThread( m_pProcessingObject )")));
    ASSERT_FALSE(sched.contains(QStringLiteral("processingCloneForRenderOverride( m_pProcessingObject )")));
    const int buildAt = sched.indexOf(QStringLiteral("::BuildFn build ="));
    const int postAt = sched.indexOf(QStringLiteral("::PostFn post ="), buildAt);
    ASSERT_TRUE(buildAt >= 0 && postAt > buildAt);
    ASSERT_TRUE(sched.mid(buildAt, postAt - buildAt).contains(QStringLiteral("GpuPreviewDynamicOverrideSource::PrivateSnapshot")));
    const QString entry = prewarmFunctionBody(mw, QStringLiteral("const MainWindow::DynamicGpuConfigCacheEntry *MainWindow::dynamicOverrideCacheEntry("));
    ASSERT_FALSE(entry.isEmpty());
    ASSERT_FALSE(entry.contains(QStringLiteral("PrivateSnapshot")));
    const QString gpp = r3ReadRepoText("platform/qt/GpuPreviewProcessing.cpp");
    const QString build = prewarmFunctionBody(gpp, QStringLiteral("GpuPreviewDynamicOverrideBuild gpuPreviewBuildDynamicOverride("));
    ASSERT_TRUE(build.contains(QStringLiteral("processingCloneForRenderOverrideOnOwnerThread( source )")));
    ASSERT_TRUE(build.contains(QStringLiteral("processingCloneForRenderOverride( source )")));
}

// Grok G3 (b): a liveness cap. While a worker run is active, a pending miss renders the base look; once the run is older
// than kDynamicPrewarmLivenessCapMs the miss builds lazily again, so posts that never arrive (a pump hold that never
// releases, a lost queued call) cannot leave the base look up for the rest of the session. Swept with a fake clock.
TEST(LookAssistDynamic, PrewarmLivenessCapBuildsMissesLazilyWhenPostsNeverArrive)
{
    using lookassist_prewarm::SerialPrewarmWorker;
    using lookassist_prewarm::Tuple;
    using lookassist_prewarm::deferMissToWorker;
    using lookassist_prewarm::kDynamicPrewarmLivenessCapMs;
    using lookassist_prewarm::tupleKey;

    const std::vector<Tuple> order = prewarmTestOrder(13);
    std::unordered_set<uint64_t> pending;
    for (const Tuple &t : order) pending.insert(tupleKey(t));

    // Posts never arrive: the worker builds every tuple but its post drops each result, so no key leaves pendingKeys.
    std::atomic<int> builds{ 0 };
    {
        SerialPrewarmWorker<int> worker;
        worker.start(order, [&](const Tuple &) { ++builds; return 1; }, [](uint64_t, const Tuple &, int &&) {});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (builds.load() < static_cast<int>(order.size()) && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        worker.stopAndJoin();
    }
    ASSERT_EQ(static_cast<int>(order.size()), builds.load());
    ASSERT_EQ(order.size(), pending.size());

    // The cap is finite, longer than r2's slowest landing run (total_ms 2790) and shorter than a clip.
    ASSERT_TRUE(kDynamicPrewarmLivenessCapMs >= 3000);
    ASSERT_TRUE(kDynamicPrewarmLivenessCapMs <= 10000);

    // Sweep: the run age from 0 to past twice the cap in 25 ms steps, against several caps, on both sides of the bound.
    const int64_t caps[] = { 25, 250, 1000, kDynamicPrewarmLivenessCapMs, 2 * kDynamicPrewarmLivenessCapMs };
    int points = 0;
    for (const int64_t cap : caps)
    {
        for (int64_t elapsed = 0; elapsed <= 2 * cap + 50; elapsed += 25)
        {
            const Tuple &t = order[static_cast<size_t>(points) % order.size()];
            ASSERT_EQ(elapsed < cap, deferMissToWorker(true, true, pending, t, elapsed, cap));
            // Whatever the clock: never deferred while paused, without a run, or for a tuple the run will not deliver.
            ASSERT_FALSE(deferMissToWorker(true, false, pending, t, elapsed, cap));
            ASSERT_FALSE(deferMissToWorker(false, true, pending, t, elapsed, cap));
            ASSERT_FALSE(deferMissToWorker(true, true, std::unordered_set<uint64_t>(), t, elapsed, cap));
            ++points;
        }
        ASSERT_TRUE(deferMissToWorker(true, true, pending, order[0], cap - 1, cap));
        ASSERT_FALSE(deferMissToWorker(true, true, pending, order[0], cap, cap));
        ASSERT_FALSE(deferMissToWorker(true, true, pending, order[0], cap + 1, cap));
    }
    ASSERT_TRUE(points > 900);
    // Fail toward liveness: a non-positive cap or a negative age never defers.
    ASSERT_FALSE(deferMissToWorker(true, true, pending, order[0], 0, 0));
    ASSERT_FALSE(deferMissToWorker(true, true, pending, order[0], 0, -5));
    ASSERT_FALSE(deferMissToWorker(true, true, pending, order[0], -1, 1000));

    // Source pin: dynamicOverrideCacheEntry passes the run's age and the cap, and counts the lazy builds after the cap.
    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const QString entry = prewarmFunctionBody(mw, QStringLiteral("const MainWindow::DynamicGpuConfigCacheEntry *MainWindow::dynamicOverrideCacheEntry("));
    ASSERT_FALSE(entry.isEmpty());
    ASSERT_TRUE(entry.contains(QStringLiteral("m_dynamicPrewarmRun.clock.elapsed()")));
    ASSERT_TRUE(entry.contains(QStringLiteral("lookassist_prewarm::kDynamicPrewarmLivenessCapMs")));
    ASSERT_TRUE(entry.contains(QStringLiteral("++m_dynamicPrewarmRun.lazyAfterCap;")));
    const QString finish = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::finishDynamicGpuConfigCachePrewarmRun( bool aborted )"));
    ASSERT_TRUE(finish.contains(QStringLiteral("lazy_after_cap=")));
}

// Grok G3 (a): every frame drawn with the base look because its tuple was deferred to the worker carries a per-frame
// dynamic_deferred=1 marker, so the venue look verdict can exclude it from the dynamic-look frames.
TEST(LookAssistDynamic, DeferredDynamicFrameCarriesPerFrameMarker)
{
    const QString rft = r3ReadRepoText("platform/qt/RenderFrameThread.h");
    const int structAt = rft.indexOf(QStringLiteral("struct DynamicLookOverride"));
    ASSERT_TRUE(structAt >= 0);
    const QString ovStruct = rft.mid(structAt, rft.indexOf(QStringLiteral("};"), structAt) - structAt);
    ASSERT_TRUE(ovStruct.contains(QStringLiteral("bool deferred = false;")));

    const QString mw = prewarmReadMainWindowSource();
    ASSERT_FALSE(mw.isEmpty());
    const QString entry = prewarmFunctionBody(mw, QStringLiteral("const MainWindow::DynamicGpuConfigCacheEntry *MainWindow::dynamicOverrideCacheEntry("));
    ASSERT_TRUE(entry.contains(QStringLiteral("int exposure, int temperature, int tint, bool *deferred )")));
    const int deferAt = entry.indexOf(QStringLiteral("lookassist_prewarm::deferMissToWorker("));
    const int markAt = entry.indexOf(QStringLiteral("if( deferred ) *deferred = true;"), deferAt);
    const int buildAt = entry.indexOf(QStringLiteral("gpuPreviewBuildDynamicOverride("));
    ASSERT_TRUE(deferAt >= 0 && markAt > deferAt && buildAt > markAt);
    ASSERT_TRUE(entry.indexOf(QStringLiteral("return nullptr;"), markAt) < buildAt);

    const QString forFrame = prewarmFunctionBody(mw, QStringLiteral("RenderFrameThread::DynamicLookOverride MainWindow::dynamicLookOverrideForFrame( int frameIndex )"));
    ASSERT_TRUE(forFrame.contains(QStringLiteral("dynamicOverrideCacheEntry( effExp, effTemp, effTint, &ov.deferred )")));

    // drawFrame logs the marker for the frame it requests, with the frame number and the tuple.
    const int drawAt = mw.indexOf(QStringLiteral("dynamicLookOverrideForFrame( requestedFrame );"));
    ASSERT_TRUE(drawAt >= 0);
    const QString draw = mw.mid(drawAt, 2500);
    const int gateAt = draw.indexOf(QStringLiteral("if( dynamicLookOverride.deferred )"));
    const int markerAt = draw.indexOf(QStringLiteral("frame=%1 dynamic_deferred=1"));
    ASSERT_TRUE(gateAt >= 0 && markerAt > gateAt);
    ASSERT_TRUE(draw.indexOf(QStringLiteral("++m_dynamicPrewarmRun.deferredFrames;"), gateAt) > gateAt);
    const QString finish = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::finishDynamicGpuConfigCachePrewarmRun( bool aborted )"));
    ASSERT_TRUE(finish.contains(QStringLiteral("deferred_frames=")));
}

// Grok G4: every pointer member of processingObject_t is rebound by the clone (processingCloneForAnalysisOnce, which
// both render-override clones share), rebound by the prewarm snapshot (and back on insert), or allow-listed as static.
// A new pointer field that is none of these fails here instead of leaking a shared pointer into a worker build.
TEST(LookAssistDynamic, EveryProcessingObjectPointerMemberIsClassified)
{
    const QString header = r3ReadRepoText("src/processing/processing_object.h");
    ASSERT_FALSE(header.isEmpty());
    const QString raw = r3ReadRepoText("src/processing/raw_processing.c");
    const QString cloneBody = prewarmFunctionBody(raw, QStringLiteral("static processingObject_t * processingCloneForAnalysisOnce(const processingObject_t * src)"));
    ASSERT_FALSE(cloneBody.isEmpty());
    const QString mw = prewarmReadMainWindowSource();
    const QString sched = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::scheduleDynamicGpuConfigCachePrewarm( const char *site )"));
    const QString handler = prewarmFunctionBody(mw, QStringLiteral("void MainWindow::onDynamicPrewarmWorkerResult("));
    ASSERT_FALSE(sched.isEmpty());
    ASSERT_FALSE(handler.isEmpty());

    const std::vector<ProcessingPointerMember> members = processingObjectPointerMembers(header);
    // The census is not vacuous: the known members are found, nested and array ones included.
    ASSERT_TRUE(members.size() >= 20);
    QStringList paths;
    for (const ProcessingPointerMember &m : members) paths << m.path;
    for (const char *known : { "filter", "lut", "image_profile", "pre_calc_matrix", "pre_calc_matrix_gradient",
                               "cs_zone.pre_calc_rgb_to_YCbCr", "cs_zone.pre_calc_YCbCr_to_rgb",
                               "shadows_highlights.blur_image", "shadows_highlights.blur_image_half_in",
                               "shadows_highlights.blur_image_half_out", "dual_iso", "denoiser_context",
                               "gradient_mask", "vignette_mask", "vignette_end", "sharpen_mask_gray",
                               "sharpen_mask_sobel_h", "sharpen_mask_sobel_v", "sharpen_mask_contour",
                               "transfer_function_string", "transfer_function_string_formatted",
                               "transfer_function", "x_variable" })
    {
        ASSERT_TRUE(paths.contains(QString::fromLatin1(known)));
    }
    ASSERT_FALSE(paths.contains(QStringLiteral("blur_image")));          // the commented-out cs_zone member is skipped
    ASSERT_FALSE(paths.contains(QStringLiteral("cs_zone.blur_image")));

    const QStringList unclassified = unclassifiedProcessingPointerMembers(members, cloneBody, sched, handler);
    if (!unclassified.isEmpty()) std::fprintf(stderr, "unclassified processingObject_t pointers: %s\n", qPrintable(unclassified.join(QStringLiteral(", "))));
    ASSERT_TRUE(unclassified.isEmpty());

    // Each class is real: dual_iso is the snapshot's (the clone keeps the source pointer), the allow-list names live
    // members the clone does not rebind.
    for (const ProcessingPointerMember &m : members)
    {
        if (m.path == QStringLiteral("dual_iso"))
        {
            ASSERT_FALSE(processingCloneRebinds(m, cloneBody));
            ASSERT_TRUE(processingPrewarmSnapshotRebinds(m, sched, handler));
        }
    }
    for (const QString &allowed : processingStaticPointerAllowList())
    {
        ASSERT_TRUE(paths.contains(allowed));
        for (const ProcessingPointerMember &m : members)
        {
            if (m.path == allowed)
            {
                ASSERT_FALSE(processingCloneRebinds(m, cloneBody));
            }
        }
    }

    // A new unclassified pointer field fails, top-level or nested.
    QString mutatedTop = header;
    mutatedTop.replace(QStringLiteral("} processingObject_t;"), QStringLiteral("    uint16_t * r3_new_scratch;\n} processingObject_t;"));
    const QStringList topMiss = unclassifiedProcessingPointerMembers(processingObjectPointerMembers(mutatedTop), cloneBody, sched, handler);
    ASSERT_EQ(1, static_cast<int>(topMiss.size()));
    ASSERT_TRUE(topMiss.first() == QStringLiteral("r3_new_scratch"));
    QString mutatedNested = header;
    mutatedNested.replace(QStringLiteral("    } shadows_highlights;"), QStringLiteral("        float * r3_nested_scratch;\n    } shadows_highlights;"));
    const QStringList nestedMiss = unclassifiedProcessingPointerMembers(processingObjectPointerMembers(mutatedNested), cloneBody, sched, handler);
    ASSERT_EQ(1, static_cast<int>(nestedMiss.size()));
    ASSERT_TRUE(nestedMiss.first() == QStringLiteral("shadows_highlights.r3_nested_scratch"));
    // Removing a rebind from the clone body fails too.
    QString cloneWithoutLut = cloneBody;
    cloneWithoutLut.replace(QStringLiteral("clone->lut = clone_lut;"), QString());
    ASSERT_TRUE(unclassifiedProcessingPointerMembers(members, cloneWithoutLut, sched, handler).contains(QStringLiteral("lut")));
}
