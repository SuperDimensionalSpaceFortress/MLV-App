#ifndef DYNAMIC_LOOK_ASSIST_DELIVERY_H
#define DYNAMIC_LOOK_ASSIST_DELIVERY_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: what the sampler child sends back (DynamicLookAssistProcess.h): one small
 * progress record per sampled frame, then one reply holding the curve, bound to the exact request and child. */

#include "DynamicLookAssistRequest.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QThread>
#include <QtEndian>

#include <functional>
#include <vector>

// One request, one terminal result. The caller first checks normal exit, cancellation and clip identity, and supplies the
// pid from the process it started, never from the reply. Use on a single thread.
class DynamicLookAssistDelivery
{
    using Curve = lookassist::LookAssistKeyframeCurve;
    using Request = DynamicLookAssistRequest;

public:
    static constexpr int maxBytes = 16384;   // 256 keyframes (the serializer's own cap) at their longest text fit

    // openIndex: DynamicLookAssistSampler::clipIndex() of the clip the player has open.
    DynamicLookAssistDelivery(const QByteArray &request, qint64 pid, const QByteArray &openIndex)
        : m_packet(request), m_pid(pid), m_openIndex(openIndex) {}
    DynamicLookAssistDelivery(const DynamicLookAssistDelivery &) = delete;
    DynamicLookAssistDelivery &operator=(const DynamicLookAssistDelivery &) = delete;

    struct Measurement
    {
        int workersStarted = 0;
        int workersSampled = 0;
        bool allSamplesMeasured = false;
    };

    static QByteArray reply(const QByteArray &request, qint64 pid, int clips,
                            int workersStarted, int workersSampled, bool allSamplesMeasured,
                            const QByteArray &clipIndex, const Curve &curve)
    {
        if (request.isEmpty() || request.size() > Request::maxBytes || pid <= 0
            || clips < 1 || clips > 4
            || workersStarted < 1 || workersStarted > clips
            || workersSampled < 1 || workersSampled > workersStarted
            || !allSamplesMeasured
            || clipIndex.size() != 64 || curve.isEmpty()
            || curve.keyframes.size() > size_t(lookassist::kLookAssistDynamicMaxSerializedKeyframes))
            return {};

        // serialize() can truncate or clamp. A curve that does not survive it unchanged is not sent at all.
        const auto text = curve.serialize();
        Curve check;
        if (!Curve::parse(text, &check) || check.keyframes != curve.keyframes)
            return {};
        const auto data = QByteArray("curve2|") + QByteArray::number(pid) + '|'
            + QByteArray::number(clips) + '|'
            + QByteArray::number(workersStarted) + '|'
            + QByteArray::number(workersSampled) + '|'
            + QByteArray(allSamplesMeasured ? "1" : "0") + '|'
            + clipIndex + '|' + digest(request) + '|' + text.toLatin1();
        const auto bytes = digest(data) + '|' + data;
        return bytes.size() <= maxBytes ? bytes : QByteArray();
    }

    // The index the child says it sampled by; empty for bytes that are no reply.
    static QByteArray clipIndexOf(const QByteArray &bytes)
    {
        const auto fields = bytes.split('|');
        return fields.size() == 10 && fields.at(1) == "curve2" ? fields.at(7) : QByteArray();
    }

    bool take(const QByteArray &bytes, const Request &current, const QByteArray &parts,
              Request::Writer writer, Curve &output, Measurement &measurement)
    {
        measurement = {};
        if (m_consumed) return false;
        m_consumed = true;
        if (bytes.isEmpty() || bytes.size() > maxBytes || m_packet.isEmpty()
            || current.encode(parts, writer) != m_packet)
            return false;

        const auto fields = bytes.split('|');
        if (fields.size() != 10 || fields.at(1) != "curve2") return false;
        bool startedOk = false, sampledOk = false;
        const int workersStarted = fields.at(4).toInt(&startedOk);
        const int workersSampled = fields.at(5).toInt(&sampledOk);
        const QByteArray &measuredField = fields.at(6);
        const bool allSamplesMeasured = measuredField == "1";
        const auto &job = current.job;
        if (!startedOk || !sampledOk || measuredField != "1"
            || !DynamicLookAssistSampler::validMeasurementCounts(
                   job, workersStarted, workersSampled, allSamplesMeasured))
            return false;
        Curve curve;
        if (!Curve::parse(QString::fromLatin1(fields.last()), &curve) || curve.isEmpty())
            return false;
        if (curve.keyframes.size() > size_t(job.config.maxKeyframes)
            || !look_assist_lifecycle::measuredCurveFitsCut(curve, job.cutIn0, job.cutOut0, job.anchorKeyframe.frameIndex)
            || !lookassist::lookAssistCurveWithinExcursion(curve, job.anchorKeyframe.exposure, job.config.maxExposureExcursion))
            return false;
        // Constant lighting collapses to the anchor as the curve builder quantizes and bounds it, not the raw slider values.
        if (!curve.isDynamic()
            && curve.keyframes != lookassist::buildLookAssistKeyframeCurve(
                   {}, job.anchorKeyframe, job.wbBounds, job.config).keyframes)
            return false;

        // Rebuild the whole reply from fields the player owns. A child that opened fewer private clips than asked,
        // failed to measure every sample, or read the clip by another index, is refused.
        if (bytes != reply(m_packet, m_pid, job.workerCount, workersStarted, workersSampled,
                           allSamplesMeasured, m_openIndex, curve))
            return false;
        output = std::move(curve);
        measurement = {workersStarted, workersSampled, allSamplesMeasured};
        return true;
    }

private:
    static QByteArray digest(const QByteArray &data)
    {
        return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    }

    const QByteArray m_packet;
    const qint64 m_pid;
    const QByteArray m_openIndex;
    bool m_consumed = false;
};

/* The child's output stream: 'P' completed:u32 total:u32 for each sampled frame, then 'R' length:u32 reply, then nothing.
 * Little-endian. The reader refuses anything else, so a stray write into the pipe is a failed child, never a curve. */
class DynamicLookAssistFrames
{
public:
    using Progress = std::function<void(int completed, int total)>;

    static QByteArray progress(int completed, int total)
    {
        return QByteArray(1, 'P') + number(quint32(completed)) + number(quint32(total));
    }

    static QByteArray reply(const QByteArray &bytes)
    {
        return QByteArray(1, 'R') + number(quint32(bytes.size())) + bytes;
    }

    // False once the stream is malformed (it stays so). Calls onProgress for each complete record.
    bool feed(const QByteArray &bytes, const Progress &onProgress)
    {
        if (m_bad) return false;
        m_data += bytes;
        while (!m_data.isEmpty())
        {
            const char kind = m_data.at(0);
            if (m_complete || (kind != 'P' && kind != 'R')) return bad();
            if (kind == 'P')
            {
                if (m_data.size() < 9) return true;
                const quint32 completed = value(1);
                const quint32 total = value(5);
                if (!total || total > maxTotal || (m_total && total != m_total) || !completed || completed > total)
                    return bad();
                m_total = total;
                m_seen.resize(size_t(total) + 1);
                if (m_seen[completed]) return bad();   // each count comes once
                m_seen[completed] = true;
                ++m_records;
                m_data.remove(0, 9);
                if (onProgress) onProgress(int(completed), int(total));
                continue;
            }
            if (m_data.size() < 5) return true;
            const quint32 size = value(1);
            if (!size || size > quint32(DynamicLookAssistDelivery::maxBytes)) return bad();
            if (m_records != m_total) return bad();   // every announced sample is reported before the reply
            if (quint32(m_data.size() - 5) < size) return true;
            m_reply = m_data.mid(5, int(size));
            m_complete = true;
            m_data.remove(0, 5 + int(size));
        }
        return true;
    }

    bool complete() const { return m_complete && !m_bad; }
    const QByteArray &replyBytes() const { return m_reply; }
    quint32 records() const { return m_records; }

private:
    static constexpr quint32 maxTotal = 65536;

    static QByteArray number(quint32 v)
    {
        QByteArray out(4, Qt::Uninitialized);
        qToLittleEndian(v, out.data());
        return out;
    }

    quint32 value(int at) const { return qFromLittleEndian<quint32>(m_data.constData() + at); }

    bool bad()
    {
        m_bad = true;
        return false;
    }

    QByteArray m_data;
    QByteArray m_reply;
    quint32 m_total = 0;
    quint32 m_records = 0;
    std::vector<bool> m_seen;
    bool m_complete = false;
    bool m_bad = false;
};

/* The child's side: decode one request, run the ordinary sampler on it and build the reply. Runs in a QCoreApplication of
 * its own, before that application's first event loop. The player owns every time limit and ends the child. The
 * one limit sent along is the job's own deadline, at which the sampler here stops too. */
class DynamicLookAssistWorker
{
public:
    using Parts = QByteArray (*)(const QString &);
    using Request = DynamicLookAssistRequest;
    using Sampler = DynamicLookAssistSampler;

    static QByteArray sample(QCoreApplication &app, const QByteArray &packet,
                             const QString &path, Parts parts, Request::Writer writer,
                             Sampler::ProgressCallback progress)
    {
        if (QCoreApplication::instance() != &app || app.inherits("QGuiApplication")
            || QThread::currentThread() != app.thread() || app.thread()->loopLevel() != 0
            || !parts || !writer || path.isEmpty() || packet.isEmpty()
            || packet.size() > Request::maxBytes)
            return {};

        Request request;
        if (!Request::decode(packet, path, parts(path), writer, request)) return {};
        QObject receiver;
        request.job.receiptIdentity = &receiver;
        Sampler sampler;
        uint64_t generation = 0;
        QByteArray response;
        int deliveries = 0;
        generation = sampler.start(request.job, &receiver, [&](const Sampler::Result &result) {
            if (++deliveries != 1 || !result.success || result.cancelled
                || result.generation != generation || result.receiptIdentity != &receiver
                || result.openedSamplerClips != request.job.workerCount
                || !Sampler::validMeasurementCounts(request.job,
                                                    result.workersStarted,
                                                    result.workersSampled,
                                                    result.allSamplesMeasured)) {
                QCoreApplication::exit(1);
                return;
            }
            response = DynamicLookAssistDelivery::reply(packet, QCoreApplication::applicationPid(),
                                                        result.openedSamplerClips,
                                                        result.workersStarted, result.workersSampled,
                                                        result.allSamplesMeasured,
                                                        result.clipIndex, result.curve);
            QCoreApplication::exit(response.isEmpty() ? 1 : 0);
        }, std::move(progress));
        const int status = QCoreApplication::exec();
        sampler.stopAndJoin();
        // The clip is identified again: a file replaced while it was sampled gives no reply. Nor does a result that waited in
        // the queue past the deadline, which is read last: identifying the clip takes time too.
        if (status != 0 || deliveries != 1 || request.encode(parts(path), writer) != packet
            || std::chrono::steady_clock::now() >= request.job.deadline)
            return {};
        return response;
    }
};

#endif // DYNAMIC_LOOK_ASSIST_DELIVERY_H
