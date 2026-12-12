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
#include <QTemporaryDir>
#include <QXmlStreamWriter>

#include <cmath>
#include <memory>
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
    ASSERT_TRUE(mwSource.contains(QStringLiteral("processingCloneForRenderOverride( m_pProcessingObject )")));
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
// prewarm synchronously on the GUI thread (up to 248 tuples x ~4 ms each). While playing, the prewarm must now run in
// time-boxed slices; the order starts at the current frame so the tuples the playhead reaches first are built first.
TEST(LookAssistDynamic, PrewarmIsTimeSlicedDuringPlayback)
{
    using lookassist_prewarm::SliceCursor;
    using lookassist_prewarm::SliceResult;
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

    // b) Fake clock, 4 ms per build, 6 ms budget: one slice builds at most 2 tuples, and the slices together build every
    // tuple exactly once.
    double fakeNowMs = 0.0;
    std::vector<int> buildCounts(order.size(), 0);
    const auto build = [&](const Tuple &t) {
        for (size_t i = 0; i < order.size(); ++i)
        {
            if (order[i] == t) ++buildCounts[i];
        }
        fakeNowMs += 4.0;
    };
    const auto now = [&]() { return fakeNowMs; };
    SliceCursor cursor;
    lookassist_prewarm::syncCursorDigest(cursor, 0xC0FFEEULL);
    SliceResult r = lookassist_prewarm::runSlice(order, cursor, build, now, 6.0);
    ASSERT_TRUE(r.built >= 1 && r.built <= 2);
    ASSERT_FALSE(r.done);
    ASSERT_TRUE(r.sliceMs <= 8.0);
    size_t slices = 1;
    size_t totalBuilt = r.built;
    while (!r.done && slices < order.size() + 2)
    {
        r = lookassist_prewarm::runSlice(order, cursor, build, now, 6.0);
        ASSERT_TRUE(r.built >= 1 && r.built <= 2);
        ASSERT_TRUE(r.sliceMs <= 8.0);
        totalBuilt += r.built;
        ++slices;
    }
    ASSERT_TRUE(r.done);
    ASSERT_EQ(order.size(), totalBuilt);
    ASSERT_EQ(order.size(), cursor.next);
    for (int c : buildCounts) ASSERT_EQ(1, c);
    // A finished cursor builds nothing more.
    const SliceResult again = lookassist_prewarm::runSlice(order, cursor, build, now, 6.0);
    ASSERT_EQ(static_cast<size_t>(0), again.built);
    ASSERT_TRUE(again.done);
    // A slow build still makes progress: always at least one per slice.
    SliceCursor slow;
    double slowNow = 0.0;
    const SliceResult s = lookassist_prewarm::runSlice(order, slow, [&](const Tuple &) { slowNow += 50.0; },
                                                       [&]() { return slowNow; }, 6.0);
    ASSERT_EQ(static_cast<size_t>(1), s.built);
    ASSERT_EQ(static_cast<size_t>(1), slow.next);

    // c) The same digest keeps the cursor; a changed digest (curve, base config or clip changed) restarts at next=0.
    ASSERT_FALSE(lookassist_prewarm::syncCursorDigest(cursor, 0xC0FFEEULL));
    ASSERT_EQ(order.size(), cursor.next);
    ASSERT_TRUE(lookassist_prewarm::syncCursorDigest(cursor, 0xBEEFULL));
    ASSERT_EQ(static_cast<size_t>(0), cursor.next);
    ASSERT_EQ(static_cast<uint64_t>(0xBEEFULL), cursor.digest);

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
    ASSERT_TRUE(mw.contains(QStringLiteral("QTimer::singleShot( 0, this, [this]() { runDynamicGpuConfigCachePrewarmSlice(); } );")));
}
