/*!
 * \file PreviewPresentationEvidence.cpp
 * \brief GPU-PREVIEW-PRESENTATION-RUNTIME-1 (D1): see PreviewPresentationEvidence.h.
 */
#include "PreviewPresentationEvidence.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonValue>
#include <QRegularExpression>
#include <QSaveFile>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include <QDir>
#include <QFileInfo>
#include <cstring>
#include <string>
#include <vector>
#else
#include <sys/stat.h>
#endif

namespace preview_evidence
{

const char *const kSchema = "mlvapp.preview-presentation-evidence.v1";
const char *const kBasisGpu = "gpu_presented_digest";
const char *const kBasisUnavailable = "unavailable";
const char *const kDeclaredClamp = "DECLARED_CLAMP";

namespace
{
Writer g_writer;

// r2 continuation (adversary e5edc7ad A19): which file an open handle is (volume and file index; device and inode),
// so publication can tell its own reservation from a file put at the same path since
#ifdef Q_OS_WIN
QByteArray handleIdentity(const BY_HANDLE_FILE_INFORMATION &info)
{
    return QByteArray::number(static_cast<quint64>(info.dwVolumeSerialNumber)) + ':'
         + QByteArray::number(static_cast<quint64>(info.nFileIndexHigh)) + ':'
         + QByteArray::number(static_cast<quint64>(info.nFileIndexLow));
}
#endif

QByteArray fileIdentity(const QFile &file)
{
    if ( !file.isOpen() || file.handle() < 0 ) return QByteArray();
#ifdef Q_OS_WIN
    const intptr_t os = _get_osfhandle(file.handle());
    BY_HANDLE_FILE_INFORMATION info;
    if ( os == -1 || !GetFileInformationByHandle(reinterpret_cast<HANDLE>(os), &info) ) return QByteArray();
    return handleIdentity(info);
#else
    struct stat st;
    if ( fstat(file.handle(), &st) != 0 ) return QByteArray();
    return QByteArray::number(static_cast<qint64>(st.st_dev)) + ':' + QByteArray::number(static_cast<qint64>(st.st_ino));
#endif
}
}

Writer &global() { return g_writer; }
bool enabled() { return g_writer.isOpen(); }

bool Writer::open(const QString &path, const SessionHeader &header, QString *error)
{
    if ( m_file.isOpen() )
    {
        if ( error ) *error = QStringLiteral("PREVIEW_EVIDENCE_ALREADY_OPEN");
        return false;
    }
    m_file.setFileName(path);
    // A new file per process: an existing file is never appended to or overwritten (one JSONL per app process).
    if ( m_file.exists() )
    {
        if ( error ) *error = QStringLiteral("PREVIEW_EVIDENCE_FILE_EXISTS");
        return false;
    }
    // reserve the new file now; its content is written whole by end()
    if ( !m_file.open(QIODevice::WriteOnly | QIODevice::NewOnly) )
    {
        if ( error ) *error = QStringLiteral("PREVIEW_EVIDENCE_OPEN_FAILED");
        return false;
    }
    m_header = header;
    m_records.clear();
    m_seq = 0;
    m_reservationIdentity = fileIdentity(m_file);
    return true;
}

void Writer::write(QJsonObject record)
{
    if ( !m_file.isOpen() ) return;
    record.insert(QStringLiteral("seq"), ++m_seq);
    m_records.append(QJsonDocument(record).toJson(QJsonDocument::Compact));
    m_records.append('\n');
}

void Writer::commitOffscreenPaint(quint64 swappedSerial)
{
    if ( !m_heldPaintValid ) return;
    m_heldPaintValid = false;
    if ( m_heldPaint.serial != swappedSerial || swappedSerial == 0 ) return;
    notePaint(m_heldPaint);
}

QString Writer::clipForSerial(quint64 serial) const
{
    auto it = m_clipByFirstSerial.upper_bound(serial);
    if ( it == m_clipByFirstSerial.begin() ) return QString();   // requested before any declared clip was loaded
    return std::prev(it)->second;
}

void Writer::clipOpen(const QString &token, quint64 firstSerial)
{
    m_currentClip = token;
    m_clipByFirstSerial[firstSerial] = token;
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("clip_open"));
    r.insert(QStringLiteral("token"), token);
    write(r);
}

void Writer::noteDigestSelfCheck(bool match, const QString &detail)
{
    m_selfCheck = match ? QStringLiteral("match") : (detail.isEmpty() ? QStringLiteral("mismatch") : detail);
    if ( !match ) m_digestUntrusted = true;
}

void Writer::phase(const QString &mode)
{
    m_intakeOpen = true;
    m_phase = mode;
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("phase"));
    r.insert(QStringLiteral("phase"), mode);
    r.insert(QStringLiteral("processing_readbacks"), static_cast<qint64>(m_processingReadbacks));
    r.insert(QStringLiteral("capture_readbacks"), static_cast<qint64>(m_captureReadbacks));
    write(r);
}

void Writer::seek(qint64 targetFrame, quint64 requestSerial)
{
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("seek"));
    r.insert(QStringLiteral("target_frame"), targetFrame);
    r.insert(QStringLiteral("request_serial"), static_cast<qint64>(requestSerial));
    write(r);
}

void Writer::pause(qint64 frame)
{
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("pause"));
    r.insert(QStringLiteral("frame"), frame);
    write(r);
}

void Writer::loop()
{
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("loop"));
    write(r);
}

bool Writer::end()
{
    if ( !m_file.isOpen() ) return false;
    m_intakeOpen = false;
    m_join.flush([this](const PresentJoin::Emitted &e) { writeEmitted(e); });
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("end"));
    r.insert(QStringLiteral("processing_readbacks"), static_cast<qint64>(m_processingReadbacks));
    r.insert(QStringLiteral("capture_readbacks"), static_cast<qint64>(m_captureReadbacks));
    write(r);
    QJsonObject clips;
    for ( auto it = m_header.clips.constBegin(); it != m_header.clips.constEnd(); ++it ) clips.insert(it.key(), it.value());
    QJsonObject head;
    head.insert(QStringLiteral("schema"), QString::fromLatin1(kSchema));
    head.insert(QStringLiteral("kind"), QStringLiteral("session"));
    head.insert(QStringLiteral("source"), m_header.source);
    head.insert(QStringLiteral("exe_sha256"), m_header.exeSha256);
    head.insert(QStringLiteral("dll_sha256"), m_header.dllSha256);
    head.insert(QStringLiteral("host"), m_header.host);
    head.insert(QStringLiteral("pid"), m_header.pid);
    head.insert(QStringLiteral("requested_scale"), m_header.requestedScale);
    head.insert(QStringLiteral("loop"), false);
    head.insert(QStringLiteral("clips"), clips);
    QByteArray all = QJsonDocument(head).toJson(QJsonDocument::Compact);   // the session record carries no seq
    all.append('\n');
    all.append(m_records);
    m_records.clear();
    // r2 continuation (adversary 88dd8c7e A19): the reservation is closed empty first (a rename cannot replace a file
    // this process still holds open); the session goes to a temporary file beside it, which replaces the reservation
    // only after every byte was written. Any failure discards the temporary file and leaves the reservation empty.
    const QString path = m_file.fileName();
    m_file.close();
    if ( m_beforePublishForTest ) m_beforePublishForTest();
#ifdef Q_OS_WIN
    // r6 (adversary 8b07f68d A6): a check of the name followed by a rename by name leaves an instant in which another
    // writer can replace the reservation and lose its file. So the reservation is HELD while it is checked and moved:
    //   1. the session is written whole to a new temporary file beside it;
    //   2. the reservation is opened by name with DELETE access and NO sharing, so while this handle is open nobody can
    //      open, rename over or delete it; its identity (from open()) and empty size are checked on that handle;
    //   3. the held reservation is renamed off the name BY HANDLE (the very file checked);
    //   4. the temporary file is moved to the name WITHOUT replace: a file someone put there since step 3 is never
    //      overwritten, and the session is refused;
    //   5. the held reservation is deleted by handle.
    // Any failure removes the temporary file; the name keeps the reservation or whatever another writer put there.
    // r17 (adversary 3f565770 A4): only the reservation was held. The temporary file was closed after its last byte and
    // then moved by name, so another writer could replace it in between and its bytes were published as a success. It is
    // now created, written, flushed and renamed onto the name through ONE handle opened with NO sharing (GENERIC_WRITE |
    // DELETE, share 0, CREATE_NEW): nobody can open, delete or rename over it while this run holds it, and the file renamed
    // is the very file written. 57fe0914 A16 (C++ sibling): the side names are short and fixed-length in the same folder,
    // never the destination name plus a suffix, so they do not outgrow a destination component that fits.
    {
        const QString pid = QString::number(static_cast<qulonglong>(GetCurrentProcessId()));
        const QDir folder = QFileInfo(path).absoluteDir();
        const QString tmpPath = folder.filePath(QStringLiteral(".pe-%1.publish").arg(pid));
        const QString sidePath = folder.filePath(QStringLiteral(".pe-%1.reserved").arg(pid));
        const auto wide = [](const QString &p) { return QDir::toNativeSeparators(QFileInfo(p).absoluteFilePath()).toStdWString(); };
        // rename the file a handle holds (DELETE access) to `to`, never replacing a file already there
        const auto renameHeld = [](HANDLE h, const std::wstring &to) {
            std::vector<char> buf(sizeof(FILE_RENAME_INFO) + (to.size() + 1) * sizeof(wchar_t), 0);
            FILE_RENAME_INFO *info = reinterpret_cast<FILE_RENAME_INFO *>(buf.data());
            info->ReplaceIfExists = FALSE;
            info->RootDirectory = nullptr;
            info->FileNameLength = static_cast<DWORD>(to.size() * sizeof(wchar_t));
            memcpy(info->FileName, to.c_str(), (to.size() + 1) * sizeof(wchar_t));
            return SetFileInformationByHandle(h, FileRenameInfo, info, static_cast<DWORD>(buf.size())) != 0;
        };
        // delete the file a handle holds, and close the handle
        const auto discardHeld = [](HANDLE h) {
            FILE_DISPOSITION_INFO dispose;
            dispose.DeleteFile = TRUE;
            SetFileInformationByHandle(h, FileDispositionInfo, &dispose, sizeof(dispose));
            CloseHandle(h);
        };
        const HANDLE tmp = CreateFileW(wide(tmpPath).c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        bool written = false;
        if ( tmp != INVALID_HANDLE_VALUE )
        {
            const QByteArray out = m_writeLimitForTest >= 0 ? all.left(static_cast<int>(m_writeLimitForTest)) : all;
            DWORD wrote = 0;
            written = WriteFile(tmp, out.constData(), static_cast<DWORD>(out.size()), &wrote, nullptr) != 0
                   && wrote == static_cast<DWORD>(all.size()) && FlushFileBuffers(tmp) != 0;   // a prefix is a failure
            if ( !written ) discardHeld(tmp);
        }
        if ( !written )
        {
            m_error = QStringLiteral("PREVIEW_EVIDENCE_WRITE_FAILED");
            return false;
        }
        const std::wstring nameW = wide(path);
        const HANDLE held = CreateFileW(nameW.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        bool owned = false;
        if ( held != INVALID_HANDLE_VALUE )
        {
            BY_HANDLE_FILE_INFORMATION info;
            owned = !m_reservationIdentity.isEmpty() && GetFileInformationByHandle(held, &info)
                 && handleIdentity(info) == m_reservationIdentity && info.nFileSizeHigh == 0 && info.nFileSizeLow == 0;
        }
        if ( !owned )
        {
            if ( held != INVALID_HANDLE_VALUE ) CloseHandle(held);
            discardHeld(tmp);
            m_error = QStringLiteral("PREVIEW_EVIDENCE_RESERVATION_REPLACED");
            return false;
        }
        if ( m_afterOwnershipCheckForTest ) m_afterOwnershipCheckForTest();
        if ( !renameHeld(held, wide(sidePath)) )
        {
            CloseHandle(held);   // still the empty reservation under its own name
            discardHeld(tmp);
            m_error = QStringLiteral("PREVIEW_EVIDENCE_WRITE_FAILED");
            return false;
        }
        if ( m_afterReservationMovedForTest ) m_afterReservationMovedForTest();
        // the held temporary file itself goes to the name, without replace: a file someone put there since is kept
        const bool published = renameHeld(tmp, nameW);
        if ( !published )
        {
            // r18 pass 1 (adversary bbb82791 A6): only a file now under the name is a replacement. Any other failure (the
            // name still vacant, e.g. ERROR_ACCESS_DENIED) puts the empty reservation back under its own name, so the
            // destination is never left absent, and reports a write failure.
            const DWORD why = GetLastError();
            const bool taken = why == ERROR_ALREADY_EXISTS || why == ERROR_FILE_EXISTS;
            if ( taken || !renameHeld(held, nameW) ) discardHeld(held);
            else CloseHandle(held);
            discardHeld(tmp);
            m_error = taken ? QStringLiteral("PREVIEW_EVIDENCE_RESERVATION_REPLACED")
                            : QStringLiteral("PREVIEW_EVIDENCE_WRITE_FAILED");
            return false;
        }
        discardHeld(held);   // the moved-off reservation
        CloseHandle(tmp);
        return m_error.isEmpty();
    }
#else
    // Elsewhere the evidence session never reaches end(): the source guard excludes no writer there, so the session
    // is refused (SOURCE_GUARD_UNAVAILABLE) first. This path serves the console fixture only.
    QSaveFile save(path);
    bool written = save.open(QIODevice::WriteOnly);
    if ( written )
    {
        const QByteArray out = m_writeLimitForTest >= 0 ? all.left(static_cast<int>(m_writeLimitForTest)) : all;
        written = save.write(out) == all.size();   // a prefix is a failure, whatever the device reported
        if ( !written ) save.cancelWriting();
    }
    // r2 continuation (adversary e5edc7ad A19): the commit replaces only this process's own reservation. The path must
    // still be that same file (identity taken at open) and still empty; anything else put there since is never
    // overwritten. (Checked immediately before the rename; a replacement in the instant between them is not detected.)
    bool reservationOwned = false;
    if ( written )
    {
        QFile current(path);
        reservationOwned = !m_reservationIdentity.isEmpty() && current.open(QIODevice::ReadOnly)
                        && fileIdentity(current) == m_reservationIdentity && current.size() == 0;
        current.close();
        if ( !reservationOwned ) save.cancelWriting();
        if ( reservationOwned && m_afterOwnershipCheckForTest ) m_afterOwnershipCheckForTest();
    }
    if ( !save.commit() || !written )
        m_error = written && !reservationOwned ? QStringLiteral("PREVIEW_EVIDENCE_RESERVATION_REPLACED")
                                               : QStringLiteral("PREVIEW_EVIDENCE_WRITE_FAILED");
    return m_error.isEmpty();
#endif
}

void Writer::abandon(const QString &reason)
{
    if ( !m_file.isOpen() ) return;
    m_intakeOpen = false;
    m_heldPaintValid = false;
    m_records.clear();
    m_file.close();   // nothing was ever written to the reservation: it stays empty
    m_error = reason.isEmpty() ? QStringLiteral("PREVIEW_EVIDENCE_ABANDONED") : reason;
}

void Writer::notePresentation(const Presentation &p)
{
    if ( !m_file.isOpen() ) return;
    if ( !m_intakeOpen )
    {
        ++m_ignoredOutsidePhase;
        return;
    }
    m_join.notePresentation(p, [this](const PresentJoin::Emitted &e) { writeEmitted(e); });
}

void Writer::notePaint(const PaintDigest &d)
{
    if ( !m_file.isOpen() ) return;
    PaintDigest paint = d;
    markIfOutsideWindow(&paint);
    if ( m_digestUntrusted && paint.ok )
    {
        paint.ok = false;
        paint.sha256.clear();
        paint.failure = QStringLiteral("gpu_digest_self_check_") + m_selfCheck;
    }
    m_join.notePaint(paint, [this](const PresentJoin::Emitted &e) { writeEmitted(e); });
}

void Writer::markIfOutsideWindow(PaintDigest *paint)
{
    // r2 continuation (adversary 88dd8c7e A1): outside the measured window a paint proves nothing; it still joins its
    // presentation, as a typed failure, so that presentation is refused instead of discharged or silently dropped
    if ( m_intakeOpen || paint->serial == 0 || paint->failure.startsWith(QLatin1String("painted_")) ) return;
    paint->ok = false;
    paint->sha256.clear();
    paint->failure = m_intakeStopped ? QStringLiteral("painted_after_window") : QStringLiteral("painted_before_window");
    ++m_paintsOutsideWindow;
}

void Writer::writeEmitted(const PresentJoin::Emitted &e)
{
    const Presentation &p = e.presentation;
    QJsonObject r;
    r.insert(QStringLiteral("kind"), QStringLiteral("present"));
    r.insert(QStringLiteral("serial"), static_cast<qint64>(p.serial));
    r.insert(QStringLiteral("painted_serial"),
             e.hasPaintedSerial ? QJsonValue(static_cast<qint64>(e.paintedSerial)) : QJsonValue(QJsonValue::Null));
    r.insert(QStringLiteral("clip"), p.clipToken);
    r.insert(QStringLiteral("frame"), p.frame);
    r.insert(QStringLiteral("requested_scale"), p.requestedScale);
    r.insert(QStringLiteral("actual_scale"), p.actualScale);
    r.insert(QStringLiteral("backend"), p.backend);
    r.insert(QStringLiteral("route"), p.route);
    r.insert(QStringLiteral("reason"), p.reason);
    QJsonObject digest;
    if ( e.painted && e.digest.ok )
    {
        digest.insert(QStringLiteral("basis"), e.digest.basis);
        digest.insert(QStringLiteral("sha256"), e.digest.sha256);
        digest.insert(QStringLiteral("width"), e.digest.width);
        digest.insert(QStringLiteral("height"), e.digest.height);
    }
    else
    {
        // no paint, or a paint whose digest could not be made: never a substitute image
        digest.insert(QStringLiteral("basis"), QString::fromLatin1(kBasisUnavailable));
        digest.insert(QStringLiteral("failure"), e.painted ? e.digest.failure : QStringLiteral("not_painted"));
    }
    r.insert(QStringLiteral("digest"), digest);
    write(r);
    m_join.noteEmitted(p.serial);
    ++m_presentsWritten;
    if ( !e.painted ) ++m_unpaintedWritten;
}

RouteKind classifiedRoute(const Presentation &p)
{
    if ( p.route == QLatin1String("texture_no_readback") ) return RouteKind::TextureNoReadback;
    if ( p.route == QLatin1String("readback") ) return RouteKind::Readback;
    return RouteKind::Cpu;
}

void classifyPresentation(RouteKind route, bool glCompute, const QString &fallbackReason, Presentation *p)
{
    p->reason.clear();
    if ( route == RouteKind::Cpu )
    {
        p->route = QStringLiteral("cpu");
        p->backend = QStringLiteral("cpu-fallback");
        p->reason = fallbackReason;
        return;
    }
    p->route = route == RouteKind::TextureNoReadback ? QStringLiteral("texture_no_readback") : QStringLiteral("readback");
    p->backend = glCompute ? QStringLiteral("gl-compute") : QStringLiteral("cuda");
    if ( p->actualScale != p->requestedScale )
        p->reason = route == RouteKind::TextureNoReadback ? QString::fromLatin1(kDeclaredClamp)
                                                          : QStringLiteral("undeclared_scale_change");
}

QString clipTokenForFile(const QString &path, QString *error)
{
    QFile f(path);
    if ( !f.open(QIODevice::ReadOnly) )
    {
        if ( error ) *error = QStringLiteral("CLIP_OPEN_FAILED");
        return QString();
    }
    const QByteArray head = f.read(16);
    if ( head.size() < 16 || !head.startsWith("MLVI") )
    {
        if ( error ) *error = QStringLiteral("CLIP_NOT_MLV");
        return QString();
    }
    const quint32 size = static_cast<quint32>(static_cast<uint8_t>(head[4]))
                       | (static_cast<quint32>(static_cast<uint8_t>(head[5])) << 8)
                       | (static_cast<quint32>(static_cast<uint8_t>(head[6])) << 16)
                       | (static_cast<quint32>(static_cast<uint8_t>(head[7])) << 24);
    if ( size < 16 || size > (1u << 20) )
    {
        if ( error ) *error = QStringLiteral("CLIP_MLVI_SIZE");
        return QString();
    }
    QByteArray block = head + f.read(static_cast<qint64>(size) - 16);
    if ( block.size() != static_cast<int>(size) )
    {
        if ( error ) *error = QStringLiteral("CLIP_MLVI_SHORT");
        return QString();
    }
    return clipTokenForMlviBlock(block);
}

QString clipTokenForMlviBlock(const QByteArray &block)
{
    if ( block.size() < 16 || !block.startsWith("MLVI") ) return QString();
    const quint32 size = static_cast<quint32>(static_cast<uint8_t>(block[4]))
                       | (static_cast<quint32>(static_cast<uint8_t>(block[5])) << 8)
                       | (static_cast<quint32>(static_cast<uint8_t>(block[6])) << 16)
                       | (static_cast<quint32>(static_cast<uint8_t>(block[7])) << 24);
    if ( size != static_cast<quint32>(block.size()) ) return QString();
    QByteArray message("mlvapp.preview-clip.v1");
    message.append('\0');
    message.append(block);
    return QString::fromLatin1(QCryptographicHash::hash(message, QCryptographicHash::Sha256).toHex().left(16));
}

QString fileSha256(const QString &path)
{
    QFile f(path);
    if ( path.isEmpty() || !f.open(QIODevice::ReadOnly) ) return QString();
    QCryptographicHash h(QCryptographicHash::Sha256);
    if ( !h.addData(&f) ) return QString();
    return QString::fromLatin1(h.result().toHex());
}

QString venueHostForMachineName(const QString &machineName)
{
    const QString lower = machineName.trimmed().toLower();
    QString compact = lower;
    compact.remove(QLatin1Char('-')).remove(QLatin1Char('_'));
    if ( compact == QStringLiteral("bachelor") ) return QStringLiteral("bachelor");
    if ( compact == QStringLiteral("ultramagnus") ) return QStringLiteral("ultra-magnus");
    return lower;
}

QString sourceFromBuildStamp(const char *stamp)
{
    const QString text = QString::fromLatin1(stamp ? stamp : "");
    static const QRegularExpression re(QStringLiteral("^MLVAPP_BUILDSTAMP_v1\\|sha=([0-9a-f]{40})\\|dirty=([01])$"));
    const QRegularExpressionMatch m = re.match(text);
    if ( !m.hasMatch() ) return QStringLiteral("unknown");
    if ( m.captured(2) != QStringLiteral("0") ) return QStringLiteral("dirty:") + m.captured(1);
    return m.captured(1);
}

static void appendBe32(QByteArray *out, quint32 v)
{
    out->append(static_cast<char>((v >> 24) & 0xFF));
    out->append(static_cast<char>((v >> 16) & 0xFF));
    out->append(static_cast<char>((v >> 8) & 0xFF));
    out->append(static_cast<char>(v & 0xFF));
}

QString combineRowDigests(int width, int height, const QByteArray &rowDigests)
{
    if ( width <= 0 || height <= 0 || rowDigests.size() != height * 32 ) return QString();
    QByteArray message;
    message.reserve(8 + rowDigests.size());
    appendBe32(&message, static_cast<quint32>(width));
    appendBe32(&message, static_cast<quint32>(height));
    message.append(rowDigests);
    return QString::fromLatin1(QCryptographicHash::hash(message, QCryptographicHash::Sha256).toHex());
}

QString referencePresentedDigest(const uint8_t *rgba, int width, int height, int bytesPerLine)
{
    if ( !rgba || width <= 0 || height <= 0 || bytesPerLine < width * 4 ) return QString();
    QByteArray rows;
    rows.reserve(height * 32);
    QByteArray row(width * 4, '\0');
    for ( int y = 0; y < height; ++y )
    {
        const uint8_t *src = rgba + static_cast<size_t>(y) * static_cast<size_t>(bytesPerLine);
        for ( int x = 0; x < width; ++x )
        {
            row[4 * x + 0] = static_cast<char>(src[4 * x + 0]);
            row[4 * x + 1] = static_cast<char>(src[4 * x + 1]);
            row[4 * x + 2] = static_cast<char>(src[4 * x + 2]);
            row[4 * x + 3] = static_cast<char>(0xFF);
        }
        rows.append(QCryptographicHash::hash(row, QCryptographicHash::Sha256));
    }
    return combineRowDigests(width, height, rows);
}

} // namespace preview_evidence
