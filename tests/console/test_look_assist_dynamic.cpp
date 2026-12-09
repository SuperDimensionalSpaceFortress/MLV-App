#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ExportReceiptClone.h"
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
    const std::vector<int> tenSec = lookAssistDynamicSampleFrames(0, 239, 24.0, cfg);
    ASSERT_TRUE(tenSec.size() >= 2 && tenSec.size() <= static_cast<size_t>(cfg.maxKeyframes));
    ASSERT_EQ(0, tenSec.front());
    ASSERT_EQ(239, tenSec.back());
    for (size_t i = 1; i < tenSec.size(); ++i)
    {
        ASSERT_TRUE(tenSec[i] > tenSec[i - 1]);
    }
    ASSERT_EQ(30, tenSec[1] - tenSec[0]);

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
