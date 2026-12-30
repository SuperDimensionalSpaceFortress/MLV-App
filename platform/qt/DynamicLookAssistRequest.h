#ifndef DYNAMIC_LOOK_ASSIST_REQUEST_H
#define DYNAMIC_LOOK_ASSIST_REQUEST_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: one Keyframed Look Assist sampling job as the player sends it to its sampler
 * child (DynamicLookAssistProcess.h). Same build on both ends, private pipe. The child gets the clip path on its command
 * line and works out the clip identity itself, so neither is ever taken from the packet. */

#include "DynamicLookAssistSampler.h"
#include "../../src/batch/ReceiptLoader.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QIODevice>
#include <QtEndian>
#include <cmath>
#include <utility>

struct DynamicLookAssistRequest
{
    using Job = DynamicLookAssistSampler::Job;
    using Writer = QByteArray (*)(ReceiptSettings);
    static constexpr int maxBytes = 65536;

    Job job;
    QByteArray nonce;         // 32 hex characters, fresh per launch
    quint64 generation = 0;

    using Clock = std::chrono::steady_clock;
    static constexpr qint64 noDeadline = -1;

    /* job.deadline as the packet holds it: the reading of the monotonic clock itself, never a time left, which would start
     * again when the child reads it. The child runs on the same computer, where every process reads that same clock. */
    static qint64 deadlineNs(Clock::time_point deadline)
    {
        if (deadline == Clock::time_point::max()) return noDeadline;
        return qMax<qint64>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch()).count());
    }

    static Clock::time_point deadlineAt(qint64 ns)
    {
        if (ns == noDeadline) return Clock::time_point::max();
        return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns)));
    }

    /* The packet, or empty when the job is outside what the child accepts. parts: the clip identity (64 hex characters). */
    QByteArray encode(const QByteArray &parts, Writer writer) const
    {
        if (!writer || !valid() || !hex(parts, 64) || !hex(nonce, 32) || !generation)
            return {};
        const QByteArray xml = writer(job.receipt);
        if (xml.isEmpty() || xml.size() > maxBytes) return {};

        QByteArray body;
        QDataStream stream(&body, QIODevice::WriteOnly);
        stream.setVersion(QDataStream::Qt_5_12);
        const auto &a = job.anchorKeyframe;
        const auto &w = job.wbBounds;
        const auto &c = job.config;
        const auto &cal = job.calibration;
        const auto &raw = job.solverRaw;
        const QByteArray badMap = packed(raw.badPixels);
        const QByteArray focusMap = packed(raw.focusPixels);
        const quint8 linKind = job.liveLinearisation.isEmpty() ? 0
            : (job.liveLinearisation == QByteArrayLiteral("none") ? 1 : 2);
        stream << version << generation
               << job.cutIn0 << job.cutOut0 << job.downscaleFactor << job.workerCount
               << a.frameIndex << a.exposure << a.temperature << a.tint
               << w.minTemperature << w.maxTemperature << w.minTint << w.maxTint
               << c.sampleIntervalSeconds << c.maxKeyframes << c.exposureDeadbandUnits
               << c.miredDeadband << c.tintDeadbandUnits << c.emaAlpha
               << c.maxExposureExcursion << c.maxMiredExcursion << c.maxTintExcursion
               << linKind
               << cal.diso_pattern << cal.diso_auto_correction
               << cal.diso_ev_correction << cal.diso_black_delta << deadlineNs(job.deadline)
               << quint8(job.solverStart) << raw.chromaSmooth << raw.black << raw.white << raw.dngBlack << raw.dngWhite
               << raw.processingWhite << raw.processingBlack
               << raw.badPixels.status << quint32(badMap.size()) << raw.focusPixels.status << quint32(focusMap.size());
        if (stream.status() != QDataStream::Ok) return {};
        if (linKind == 2) body += job.liveLinearisation;
        body += badMap;
        body += focusMap;
        body += nonce;
        body += xml;
        if (body.size() + digestBytes > maxBytes) return {};
        return checksum(job.clipPath, parts, body) + body;
    }

    /* Re-encodes what it read and accepts only the identical packet: a receipt field the reader and the writer do not
     * agree on refuses the job (the player then samples in-process) instead of changing the grade. */
    static bool decode(const QByteArray &packet, const QString &path, const QByteArray &parts,
                       Writer writer, DynamicLookAssistRequest &result)
    {
        if (!writer || path.isEmpty() || !hex(parts, 64)
            || packet.size() <= digestBytes || packet.size() > maxBytes)
            return false;
        const auto body = packet.mid(digestBytes);
        if (packet.left(digestBytes) != checksum(path, parts, body)) return false;

        // Only fixed-width scalars are read from the stream. The two pixel maps have lengths of their own, each checked first.
        QDataStream stream(body);
        stream.setVersion(QDataStream::Qt_5_12);
        DynamicLookAssistRequest next;
        auto &j = next.job;
        j.clipPath = path;
        auto &a = j.anchorKeyframe;
        auto &w = j.wbBounds;
        auto &c = j.config;
        auto &raw = j.solverRaw;
        quint32 format = 0;
        quint8 linKind = 0;
        quint8 solverStart = 0;
        quint32 badBytes = 0, focusBytes = 0;
        qint64 deadline = 0;
        stream >> format >> next.generation
               >> j.cutIn0 >> j.cutOut0 >> j.downscaleFactor >> j.workerCount
               >> a.frameIndex >> a.exposure >> a.temperature >> a.tint
               >> w.minTemperature >> w.maxTemperature >> w.minTint >> w.maxTint
               >> c.sampleIntervalSeconds >> c.maxKeyframes >> c.exposureDeadbandUnits
               >> c.miredDeadband >> c.tintDeadbandUnits >> c.emaAlpha
               >> c.maxExposureExcursion >> c.maxMiredExcursion >> c.maxTintExcursion
               >> linKind
               >> j.calibration.diso_pattern >> j.calibration.diso_auto_correction
               >> j.calibration.diso_ev_correction >> j.calibration.diso_black_delta >> deadline >> solverStart
               >> raw.chromaSmooth >> raw.black >> raw.white >> raw.dngBlack >> raw.dngWhite
               >> raw.processingWhite >> raw.processingBlack
               >> raw.badPixels.status >> badBytes >> raw.focusPixels.status >> focusBytes;
        j.solverStart = solverStart == 1;   // any other number is no packet of encode(), so the comparison at the end refuses it
        if (format != version || stream.status() != QDataStream::Ok || linKind > 2 || !next.generation || (deadline != noDeadline && deadline < 1))
            return false;
        j.deadline = deadlineAt(deadline);
        const qint64 linBytes = linKind == 2 ? 64 : 0;
        if (stream.device()->bytesAvailable() <= linBytes + qint64(badBytes) + qint64(focusBytes) + 32) return false;
        if (linKind == 1) j.liveLinearisation = QByteArrayLiteral("none");
        else if (linKind == 2) j.liveLinearisation = stream.device()->read(64);
        if (!unpack(stream.device()->read(badBytes), raw.badPixels)
            || !unpack(stream.device()->read(focusBytes), raw.focusPixels) || !next.valid()) return false;
        next.nonce = stream.device()->read(32);
        if (!hex(next.nonce, 32)) return false;
        const auto xml = stream.device()->readAll();
        if (!ReceiptLoader::loadFromBytes(xml, &j.receipt, nullptr)
            || next.encode(parts, writer) != packet)
            return false;
        result = std::move(next);
        return true;
    }

    static constexpr int pixelBytes = 8;
    static constexpr int maxMapPixels = 1 << 20;

    /* The pixels of a map, each as its step from the one before, compressed. A map of focus pixels is a regular grid with tens
     * of thousands of them, and its steps shrink to a few kilobytes. A map that is still too large makes the packet too large:
     * then the player samples in-process. */
    static QByteArray packed(const ReceiptApplier::PixelMap &map)
    {
        if (map.pixels.empty()) return {};
        QByteArray steps(qsizetype(map.pixels.size()) * pixelBytes, Qt::Uninitialized);
        char *at = steps.data();
        quint32 x = 0, y = 0;
        for (const auto &pixel : map.pixels)
        {
            qToLittleEndian(quint32(pixel.first) - x, at);
            qToLittleEndian(quint32(pixel.second) - y, at + 4);
            x = quint32(pixel.first);
            y = quint32(pixel.second);
            at += pixelBytes;
        }
        return qCompress(steps);
    }

    static bool unpack(const QByteArray &bytes, ReceiptApplier::PixelMap &map)
    {
        map.pixels.clear();
        if (bytes.isEmpty()) return true;
        quint32 size = 0;
        QDataStream(bytes) >> size;   // qCompress() puts the length in front, big-endian. Fewer bytes than that leave 0.
        if (!size || size % pixelBytes || size > quint32(maxMapPixels) * pixelBytes) return false;
        const QByteArray steps = qUncompress(bytes);
        if (quint32(steps.size()) != size) return false;
        map.pixels.reserve(size / pixelBytes);
        quint32 x = 0, y = 0;
        for (qsizetype i = 0; i + pixelBytes <= steps.size(); i += pixelBytes)
        {
            x += qFromLittleEndian<quint32>(steps.constData() + i);
            y += qFromLittleEndian<quint32>(steps.constData() + i + 4);
            map.pixels.emplace_back(int(x), int(y));
        }
        return true;
    }

private:
    static constexpr quint32 version = 4;
    static constexpr int digestBytes = 32;

    static bool validMap(const ReceiptApplier::PixelMap &map)
    {
        return map.status >= 0 && map.status <= 3 && map.pixels.size() <= size_t(maxMapPixels);
    }

    static bool hex(const QByteArray &value, int length)
    {
        return value.size() == length && QByteArray::fromHex(value).toHex() == value;
    }

    // Corruption and mix-up check for a private pipe, not authentication.
    static QByteArray checksum(const QString &path, const QByteArray &parts, const QByteArray &body)
    {
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256));
        hash.addData(parts);
        hash.addData(body);
        return hash.result();
    }

    bool valid() const
    {
        const auto &a = job.anchorKeyframe;
        const auto &w = job.wbBounds;
        const auto &c = job.config;
        return !job.clipPath.isEmpty() && !job.clipPath.contains(QChar::Null)
            && job.cutIn0 >= 0 && job.cutIn0 < job.cutOut0
            && job.workerCount >= 1 && job.workerCount <= 4
            // 3 and 4: what the export's solver takes for a picture whose RAW thumbnail is a flat floor.
            && (job.downscaleFactor == 3 || job.downscaleFactor == 4
                || job.downscaleFactor == 6 || job.downscaleFactor == 8
                || job.downscaleFactor == 10 || job.downscaleFactor == 12)
            && a.frameIndex >= job.cutIn0 && a.frameIndex <= job.cutOut0
            && a.exposure >= lookassist::kLookAssistExposureMin
            && a.exposure <= lookassist::kLookAssistExposureMax
            && a.temperature >= 2000 && a.temperature <= 10000 && a.tint >= -100 && a.tint <= 100
            && w.minTemperature >= 2000 && w.minTemperature <= w.maxTemperature && w.maxTemperature <= 10000
            && w.minTint >= -100 && w.minTint <= w.maxTint && w.maxTint <= 100
            && c.sampleIntervalSeconds > 0.05 && c.sampleIntervalSeconds <= 3600.0
            && c.maxKeyframes >= 2 && c.maxKeyframes <= lookassist::kLookAssistDynamicMaxSerializedKeyframes
            && c.exposureDeadbandUnits >= 0 && c.tintDeadbandUnits >= 0
            && c.miredDeadband >= 0 && std::isfinite(c.miredDeadband)
            && c.emaAlpha >= 0.01 && c.emaAlpha <= 1.0
            && c.maxExposureExcursion >= 0 && c.maxExposureExcursion <= 800
            && c.maxMiredExcursion >= 0 && std::isfinite(c.maxMiredExcursion)
            && c.maxTintExcursion >= 0 && c.maxTintExcursion <= 200
            && (job.liveLinearisation.isEmpty()
                || job.liveLinearisation == QByteArrayLiteral("none")
                || hex(job.liveLinearisation, 64))
            && std::isfinite(job.calibration.diso_ev_correction)
            && (job.calibration.diso_auto_correction == 0
                ? (job.calibration.diso_pattern == 0
                   && job.calibration.diso_ev_correction == 0.0
                   && job.calibration.diso_black_delta == 0)
                : !job.solverStart && DynamicLookAssistSampler::usableCalibration(job.calibration))
            && (job.solverStart ? job.solverRaw.chromaSmooth >= 0 && job.solverRaw.chromaSmooth <= 3
                                      && std::isfinite(job.solverRaw.processingBlack)
                                      && validMap(job.solverRaw.badPixels) && validMap(job.solverRaw.focusPixels)
                                : job.solverRaw == ReceiptApplier::RawState())
            && job.calibration.dng_bit_depth == 0
            && job.calibration.dng_black_level == 0
            && job.calibration.dng_white_level == 0;
    }
};

#endif // DYNAMIC_LOOK_ASSIST_REQUEST_H
