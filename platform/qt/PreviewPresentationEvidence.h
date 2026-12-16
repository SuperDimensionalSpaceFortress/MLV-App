/*!
 * \file PreviewPresentationEvidence.h
 * \brief GPU-PREVIEW-PRESENTATION-RUNTIME-1 (D1): the opt-in per-presentation evidence writer.
 *
 * Writes the JSONL schema `mlvapp.preview-presentation-evidence.v1` that tools/repo_hygiene/gpu_preview_matrix.py
 * consumes (docs/gpu-preview-matrix-producer.md, docs/gpu-preview-presentation-runtime.md). Default off: nothing is
 * opened, hashed or written unless a GUI smoke run passes --preview-evidence. Qt Core only, so the console fixture
 * (tests/console/preview_evidence_fixture.pro) links the very same writer the app runs.
 *
 * A `present` record is written only when BOTH halves of one presentation serial have arrived:
 *  - the presentation facts from MainWindow::recordPresentedFrame, called by finishPresentedFrame (serial, original frame, clip token, requested and
 *    effective scale, backend, route, fallback or clamp reason), and
 *  - the paint: the serial the presenter's paintGL() actually drew, with the digest of the video pixels it drew at
 *    display size (GpuPresentedFrameDigest; overlays are never in it).
 * The two arrive in either order (a paint-per-submit window paints before finishPresentedFrame runs). A serial
 * whose paint never comes is still written, with painted_serial naming the serial that was painted instead (or
 * null at the end of the session), so the producer refuses it as MISSED_PRESENT instead of never seeing it.
 * A paint without its facts is never written: nothing is substituted for a presentation.
 */
#ifndef PREVIEWPRESENTATIONEVIDENCE_H
#define PREVIEWPRESENTATIONEVIDENCE_H

#include <QByteArray>
#include <QFile>
#include <QJsonObject>
#include <QMap>
#include <QString>

#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <utility>

namespace preview_evidence
{

extern const char *const kSchema;            // "mlvapp.preview-presentation-evidence.v1"
extern const char *const kBasisGpu;          // "gpu_presented_digest"
extern const char *const kBasisUnavailable;  // "unavailable" -- the producer refuses it (never a substitute)
extern const char *const kDeclaredClamp;     // "DECLARED_CLAMP"

struct SessionHeader
{
    QString source;          // 40-hex clean build stamp sha, else what the stamp says (refused downstream)
    QString exeSha256;
    QString dllSha256;
    QString host;            // "bachelor" | "ultra-magnus" (derived from the machine name, never claimed)
    qint64 pid = 0;
    int requestedScale = 0;
    QMap<QString, QString> clips;   // slot ("A", "B") -> clip token
};

struct Presentation
{
    quint64 serial = 0;
    QString clipToken;
    qint64 frame = -1;   // the clip's ORIGINAL frame number (VIDF frameNumber), not the timeline index (r2, b9f92abc A16)
    int requestedScale = 0;
    int actualScale = 0;
    QString backend;   // "cuda" | "cpu-fallback" | another backend name (refused downstream)
    QString route;     // "texture_no_readback" | "readback" | "cpu"
    QString reason;    // "" | "DECLARED_CLAMP" | the fallback's own reason
};

struct PaintDigest
{
    quint64 serial = 0;     // the serial this paint drew (the presenter's promoted serial)
    bool ok = false;
    QString basis;          // kBasisGpu when ok
    QString sha256;         // 64 lowercase hex when ok
    int width = 0;
    int height = 0;
    QString failure;        // why no digest (ok == false)
};

/* The pure join of presentation facts and paints, by serial. Emits records through a callback so the
 * writer and the unit fixture share it. Single-threaded (GUI thread). */
class PresentJoin
{
public:
    struct Emitted
    {
        Presentation presentation;
        bool painted = false;           // painted under its own serial
        bool hasPaintedSerial = false;  // false: no paint at all followed (end of session)
        quint64 paintedSerial = 0;
        PaintDigest digest;
    };

    template <typename Sink>
    void notePresentation(const Presentation &p, Sink &&sink)
    {
        auto paint = m_paints.find(p.serial);
        if ( paint != m_paints.end() )
        {
            Emitted e{ p, true, true, p.serial, paint->second };
            m_paints.erase(m_paints.begin(), std::next(paint));
            sink(e);
            return;
        }
        if ( m_highestPaint > p.serial )
        {
            // a later serial is already on screen: this one was superseded before it was ever painted
            Emitted e{ p, false, true, m_highestPaint, PaintDigest() };
            sink(e);
            return;
        }
        m_pending[p.serial] = p;
    }

    template <typename Sink>
    void notePaint(const PaintDigest &d, Sink &&sink)
    {
        if ( d.serial == 0 ) return;
        if ( d.serial > m_highestPaint ) m_highestPaint = d.serial;
        // every pending presentation older than this paint was superseded unpainted
        while ( !m_pending.empty() && m_pending.begin()->first < d.serial )
        {
            Emitted e{ m_pending.begin()->second, false, true, d.serial, PaintDigest() };
            m_pending.erase(m_pending.begin());
            sink(e);
        }
        auto it = m_pending.find(d.serial);
        if ( it != m_pending.end() )
        {
            Emitted e{ it->second, true, true, d.serial, d };
            m_pending.erase(it);
            sink(e);
            return;
        }
        // facts not here yet (paint-per-submit paints inside the present call); the first paint of a serial wins,
        // a repaint of the same serial (expose, resize) is not a second presentation
        if ( m_paints.find(d.serial) == m_paints.end() && d.serial > m_lastEmittedSerial ) m_paints[d.serial] = d;
    }

    template <typename Sink>
    void flush(Sink &&sink)
    {
        for ( auto &kv : m_pending )
        {
            Emitted e{ kv.second, false, false, 0, PaintDigest() };
            sink(e);
        }
        m_pending.clear();
        m_paints.clear();
    }

    int pendingCount() const { return static_cast<int>(m_pending.size()); }
    void noteEmitted(quint64 serial) { if ( serial > m_lastEmittedSerial ) m_lastEmittedSerial = serial; }
    quint64 lastEmittedSerial() const { return m_lastEmittedSerial; }

private:
    std::map<quint64, Presentation> m_pending;
    std::map<quint64, PaintDigest> m_paints;
    quint64 m_highestPaint = 0;
    quint64 m_lastEmittedSerial = 0;
};

/* r2 (adversary A3/A5 on 58c1e858): the session is held in memory and written whole by end(), so the session record
 * carries identities only known later -- the recon DLL the backend actually LOADED (setDllSha256, from its resolved
 * module) and the token of the clip actually LOADED (setClip, from the opened clip's own MLVI). open() only reserves
 * the new file. A session that never reaches end() leaves that file empty, which the producer refuses. */
class Writer
{
public:
    bool open(const QString &path, const SessionHeader &header, QString *error);
    bool isOpen() const { return m_file.isOpen(); }
    QString path() const { return m_file.fileName(); }
    void setDllSha256(const QString &sha256) { m_header.dllSha256 = sha256; }
    void setClip(const QString &slot, const QString &token) { m_header.clips.insert(slot, token); }

    /* r2 (adversary A2 on 58c1e858): a paint drawn inside an offscreen capture reaches the screen only if the capture's
     * swap happens. Its paint is held, committed after that swap, and dropped when the capture fails, so a frame that
     * never reached the screen can never discharge its presentation. */
    /* r2 continuation (adversary 88dd8c7e A1): a paint held while intake is closed stays outside the window even if
     * its commit comes after a phase opens */
    void holdOffscreenPaint(const PaintDigest &d) { m_heldPaint = d; m_heldPaintValid = true; markIfOutsideWindow(&m_heldPaint); }
    /* swappedSerial: the serial the capture's swap put on screen; a held paint of any other serial is dropped */
    void commitOffscreenPaint(quint64 swappedSerial);
    void dropOffscreenPaint() { m_heldPaintValid = false; }

    /* firstSerial: the first render request serial the newly loaded clip can receive. A presentation whose serial
     * is older belongs to the clip loaded before it (clipForSerial), so a stale present after a switch shows the
     * old clip's token and the producer refuses it as CROSS_CLIP. */
    void clipOpen(const QString &token, quint64 firstSerial = 0);
    QString clipForSerial(quint64 serial) const;
    void phase(const QString &mode);
    /* targetFrame / frame: original frame numbers, as a present's `frame` (the producer compares them) */
    void seek(qint64 targetFrame, quint64 requestSerial);
    void pause(qint64 frame);
    void loop();   // written only if a loop ever happens: the producer refuses the whole session
    /* r2 continuation (adversary 88dd8c7e A19): the session is published whole or not at all. end() writes it to a
     * temporary file beside the reserved one and renames it over the reservation only once every byte is written
     * (QSaveFile), so a short write leaves the reservation empty and no prefix under the final name. */
    bool end();
    /* A failing exit with a typed reason: nothing is written, the reservation stays empty (the producer refuses it). */
    void abandon(const QString &reason);
    /* Test seam only (tests/console/preview_evidence_fixture.cpp): end() hands the file system only the first `bytes`
     * of the session, as a disk that accepts a prefix and then fails. Negative (the default) writes everything. */
    void setWriteLimitForTest(qint64 bytes) { m_writeLimitForTest = bytes; }
    /* Test seam only: runs inside end() after the reservation is closed and before the session is published, where
     * another writer could replace the path (r2 continuation, adversary e5edc7ad A19). */
    void setBeforePublishForTest(std::function<void()> hook) { m_beforePublishForTest = std::move(hook); }
    // r6 (adversary 8b07f68d A6): runs right after the reservation was checked as this process's own, empty file and
    // before publication; and (Windows) after the reservation was moved off the name and before the session takes it
    void setAfterOwnershipCheckForTest(std::function<void()> hook) { m_afterOwnershipCheckForTest = std::move(hook); }
    void setAfterReservationMovedForTest(std::function<void()> hook) { m_afterReservationMovedForTest = std::move(hook); }

    /* Presentation facts are taken only while a phase is open and intake has not been stopped: a presentation
     * outside every phase belongs to no row (open/settle frames before the first phase, frames after the window).
     * r2 continuation (adversary 88dd8c7e A1): a paint taken while intake is closed is not dropped silently either:
     * it reaches the join as a failed digest ("painted_before_window" / "painted_after_window"), so a presentation
     * whose only paint happened outside the measured window -- a held capture paint committed after stopIntake, whose
     * readback the closed intake did not count, included -- is written with a typed unavailable digest that the
     * producer refuses, never as a proven frame. */
    void notePresentation(const Presentation &p);
    void notePaint(const PaintDigest &d);
    void stopIntake() { if ( m_intakeOpen ) m_intakeStopped = true; m_intakeOpen = false; }
    bool intakeOpen() const { return m_file.isOpen() && m_intakeOpen; }
    int paintsOutsideWindow() const { return m_paintsOutsideWindow; }

    /* The GPU digest's self-check, once per session and only in a `cold` phase (never in `no-readback`): the presenter
     * reads its digest target back one time (counted as a capture readback) and compares the GPU digest with
     * referencePresentedDigest. A mismatch or a failed read makes every later digest of the session a failure
     * ("gpu_digest_self_check_*"), so the producer refuses them instead of trusting an unproven shader. */
    bool wantsDigestSelfCheck() const { return intakeOpen() && m_phase == QLatin1String("cold") && m_selfCheck.isEmpty(); }
    void noteDigestSelfCheck(bool match, const QString &detail);
    QString digestSelfCheck() const { return m_selfCheck.isEmpty() ? QStringLiteral("not_run") : m_selfCheck; }
    int pendingCount() const { return m_join.pendingCount(); }
    int ignoredOutsidePhase() const { return m_ignoredOutsidePhase; }
    /* r3 (adversary 15359056 A1/A18/A20): scoped to the open phase -- a frame download (processing) or a framebuffer
     * capture is counted only while intake is open, at the site that performs it */
    void noteProcessingReadback() { if ( intakeOpen() ) ++m_processingReadbacks; }
    void noteCaptureReadback() { if ( intakeOpen() ) ++m_captureReadbacks; }
    /* r3 (adversary 15359056 A17): the session's requested scale is the policy decision when the phase starts */
    void setRequestedScale(int scale) { m_header.requestedScale = scale; }
    /* r2 continuation (adversary b9f92abc A22): the loaded clip's display size (RAWI times the getMlvAspectRatio
     * stretch, as the texture route presents it), set when the phase starts. The GL window digests at this size on
     * every route; the host-image route's own size is the scene (letterbox) size, never the clip's. */
    void setClipDisplaySize(int width, int height) { m_clipDisplayWidth = width; m_clipDisplayHeight = height; }
    int clipDisplayWidth() const { return m_clipDisplayWidth; }
    int clipDisplayHeight() const { return m_clipDisplayHeight; }

    quint64 processingReadbacks() const { return m_processingReadbacks; }
    quint64 captureReadbacks() const { return m_captureReadbacks; }
    quint64 lastEmittedSerial() const { return m_join.lastEmittedSerial(); }
    int presentsWritten() const { return m_presentsWritten; }
    int unpaintedWritten() const { return m_unpaintedWritten; }
    QString currentClip() const { return m_currentClip; }
    QString lastError() const { return m_error; }

private:
    void write(QJsonObject record);
    void writeEmitted(const PresentJoin::Emitted &e);
    void markIfOutsideWindow(PaintDigest *paint);

    QFile m_file;
    QByteArray m_reservationIdentity;   // r2 continuation (e5edc7ad A19): the reserved file's identity, taken at open
    std::function<void()> m_beforePublishForTest;
    std::function<void()> m_afterOwnershipCheckForTest;
    std::function<void()> m_afterReservationMovedForTest;
    SessionHeader m_header;
    QByteArray m_records;   // every record after the session record, written by end()
    PaintDigest m_heldPaint;
    bool m_heldPaintValid = false;
    qint64 m_seq = 0;
    quint64 m_processingReadbacks = 0;
    quint64 m_captureReadbacks = 0;
    int m_presentsWritten = 0;
    int m_unpaintedWritten = 0;
    int m_ignoredOutsidePhase = 0;
    int m_paintsOutsideWindow = 0;
    int m_clipDisplayWidth = 0;
    int m_clipDisplayHeight = 0;
    qint64 m_writeLimitForTest = -1;
    bool m_intakeOpen = false;
    bool m_intakeStopped = false;   // the measured window ended (stopIntake after a phase)
    QString m_phase;
    QString m_selfCheck;          // "" not run, "match", or the failure
    bool m_digestUntrusted = false;
    QString m_currentClip;
    std::map<quint64, QString> m_clipByFirstSerial;
    QString m_error;
    PresentJoin m_join;
};

/* How a presented frame reached the screen (MainWindow maps its GpuPlaybackPipelineStatus onto this). */
enum class RouteKind { TextureNoReadback, Readback, Cpu };

/* backend / route / reason for one presentation, shared by the app and the fixture. A CUDA frame at another scale
 * than requested is the declared clamp only on the texture route; a CPU frame keeps its own fallback reason (empty
 * stays empty, so the producer refuses a silent fallback); GL compute is named as itself, never as cuda. */
void classifyPresentation(RouteKind route, bool glCompute, const QString &fallbackReason, Presentation *p);
/* The route a frame is counted on after classifyPresentation (Readback counts a processing readback). */
RouteKind classifiedRoute(const Presentation &p);

/* The process-wide writer the app uses; enabled() is false until a run opens it. */
Writer &global();
bool enabled();

/* First 16 hex of sha256("mlvapp.preview-clip.v1\0" + the clip's MLVI block), as the producer recomputes it. */
QString clipTokenForFile(const QString &path, QString *error);
/* The same token over an MLVI block already in memory (the opened clip's own header); empty unless the block's
 * blockSize field equals its length, which is the only case where it is the file's whole first block. */
QString clipTokenForMlviBlock(const QByteArray &block);
/* Lowercase hex sha256 of a whole file; empty on any error. */
QString fileSha256(const QString &path);
/* "bachelor" / "ultra-magnus" from a machine name; otherwise the lowercased name (refused downstream). */
QString venueHostForMachineName(const QString &machineName);
/* The 40-hex sha of a clean MLVAPP_BUILDSTAMP_v1 stamp; otherwise "dirty:<sha>" or "unknown" (refused downstream). */
QString sourceFromBuildStamp(const char *stamp);

/* The presented-frame digest definition `mlvapp.presented-digest.v1`, CPU reference of the GPU shader:
 * row_i = SHA-256 of image row i (top row first) as bytes R,G,B,0xFF per pixel, left to right;
 * digest = SHA-256( be32(width) || be32(height) || row_0 || ... || row_{h-1} ).
 * rgba points at the top row; the alpha byte of the input is ignored. Returns 64 lowercase hex. */
QString referencePresentedDigest(const uint8_t *rgba, int width, int height, int bytesPerLine);
/* The final step alone, over row digests the GPU produced (exposed for the shader self-check). */
QString combineRowDigests(int width, int height, const QByteArray &rowDigests);

} // namespace preview_evidence

#endif // PREVIEWPRESENTATIONEVIDENCE_H
