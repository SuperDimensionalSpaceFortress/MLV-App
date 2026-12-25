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
        stream << version << generation
               << job.cutIn0 << job.cutOut0 << job.downscaleFactor << job.workerCount
               << a.frameIndex << a.exposure << a.temperature << a.tint
               << w.minTemperature << w.maxTemperature << w.minTint << w.maxTint
               << c.sampleIntervalSeconds << c.maxKeyframes << c.exposureDeadbandUnits
               << c.miredDeadband << c.tintDeadbandUnits << c.emaAlpha
               << c.maxExposureExcursion << c.maxMiredExcursion << c.maxTintExcursion;
        if (stream.status() != QDataStream::Ok) return {};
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

        // Only fixed-width scalars are read: no input-controlled allocation lengths.
        QDataStream stream(body);
        stream.setVersion(QDataStream::Qt_5_12);
        DynamicLookAssistRequest next;
        auto &j = next.job;
        j.clipPath = path;
        auto &a = j.anchorKeyframe;
        auto &w = j.wbBounds;
        auto &c = j.config;
        quint32 format = 0;
        stream >> format >> next.generation
               >> j.cutIn0 >> j.cutOut0 >> j.downscaleFactor >> j.workerCount
               >> a.frameIndex >> a.exposure >> a.temperature >> a.tint
               >> w.minTemperature >> w.maxTemperature >> w.minTint >> w.maxTint
               >> c.sampleIntervalSeconds >> c.maxKeyframes >> c.exposureDeadbandUnits
               >> c.miredDeadband >> c.tintDeadbandUnits >> c.emaAlpha
               >> c.maxExposureExcursion >> c.maxMiredExcursion >> c.maxTintExcursion;
        if (format != version || stream.status() != QDataStream::Ok
            || !next.generation || !next.valid() || stream.device()->bytesAvailable() <= 32)
            return false;
        next.nonce = stream.device()->read(32);
        if (!hex(next.nonce, 32)) return false;
        const auto xml = stream.device()->readAll();
        if (!ReceiptLoader::loadFromBytes(xml, &j.receipt, nullptr)
            || next.encode(parts, writer) != packet)
            return false;
        result = std::move(next);
        return true;
    }

private:
    static constexpr quint32 version = 1;
    static constexpr int digestBytes = 32;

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
            && (job.downscaleFactor == 6 || job.downscaleFactor == 8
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
            && c.maxTintExcursion >= 0 && c.maxTintExcursion <= 200;
    }
};

#endif // DYNAMIC_LOOK_ASSIST_REQUEST_H
