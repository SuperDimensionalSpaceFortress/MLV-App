#ifndef DYNAMIC_LOOK_ASSIST_SOURCE_H
#define DYNAMIC_LOOK_ASSIST_SOURCE_H

/* PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: which clips the sampler child takes (DynamicLookAssistProcess.h), and how the player
 * and the child agree that they read the same files. The identity is the clip-open stamp of VisualCaptureSourceGuard.h: volume
 * and file id, size and last write time of each segment. What the child finds by name beside them, the .MAPP index and any
 * further segment, is not part of it: DynamicLookAssistSampler::clipIndex() covers both. A stamp cannot show every write (a
 * store through a mapped view leaves it as it was), so the player also holds the segments against writers while the child reads
 * them (Hold). A clip that another program has open for writing cannot be held, and is sampled in the player. So is a clip
 * whose name leads through a junction, a symbolic link or a substituted drive: the child opens the clip by name, and such a
 * name can be pointed at another clip and back. Any other name stays with the held clip: Windows renames no folder above an
 * open file. */

#include "VisualCaptureSourceGuard.h"

#ifdef Q_OS_WIN
#include <QCryptographicHash>
#include <QDir>
#include <QString>
#include <array>

class DynamicLookAssistSource
{
public:
    using Guard = visual_capture_source_difference::SourceWriteGuard;

    /* A clip on a local drive whose whole path is printable ASCII. The decoder hands a narrow path to fopen, so any other
     * character could name another file in a process with another code page. No file is opened here. */
    static bool supportedPath(const QString &path)
    {
        const auto name = QDir::fromNativeSeparators(path);
        if (name.size() < 8 || name.indexOf(QLatin1Char(':'), 2) >= 0 || QDir::cleanPath(name) != name
            || !name.endsWith(QStringLiteral(".mlv"), Qt::CaseInsensitive))
            return false;
        for (QChar c : name)
            if (c.unicode() < 32 || c.unicode() > 126) return false;
        return onLocalDrive(name);
    }

    // Whether a full path, with '/' as its separator, starts with the letter of a local drive. Nothing on it is looked up.
    static bool onLocalDrive(const QString &name)
    {
        if (name.size() < 3 || name[0].unicode() > 126 || !name[0].isLetter() || name.mid(1, 2) != QStringLiteral(":/"))
            return false;
        const wchar_t root[] = {wchar_t(name[0].unicode()), L':', L'\\', 0};
        const UINT type = GetDriveTypeW(root);
        return type != DRIVE_REMOTE && type != DRIVE_UNKNOWN && type != DRIVE_NO_ROOT_DIR;
    }

    /* Whether a folder is on the local drive its name starts with: no folder on the way is a link, which could lead to a share.
     * Each one is looked up only after all those above it, so nothing beyond a link is touched. */
    static bool localFolder(const QString &name)
    {
        if (!onLocalDrive(name)) return false;
        for (int end = name.indexOf(QLatin1Char('/'), 3);; end = name.indexOf(QLatin1Char('/'), end + 1))
        {
            const DWORD flags = GetFileAttributesW(reinterpret_cast<LPCWSTR>((end < 0 ? name : name.left(end)).utf16()));
            if (flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
            if (end < 0 || end + 1 == name.size()) return true;
        }
    }

    /* The stamp of the clip's segments as they are on disk now, equal to the clip-open stamp while the clip is unchanged.
     * Empty when the path is unsupported or a segment cannot be read. */
    static QByteArray stamp(const QString &path)
    {
        Readers readers;
        return readers.open(path);
    }

    /* Whether the clip was opened on the volume its drive letter names. Asks the local drive only, never the clip: the stamp
     * starts with the volume it was opened on, which is another one when a folder on the way is a link to a share. */
    static bool openedOnItsDrive(const QString &path, const QByteArray &openStamp)
    {
        const wchar_t root[] = {wchar_t(path.at(0).unicode()), L':', L'\\', 0};
        DWORD serial = 0;
        return GetVolumeInformationW(root, nullptr, 0, &serial, nullptr, nullptr, nullptr, 0)
            && openStamp.startsWith(QByteArray::number(quint64(serial)) + ':');
    }

    // What the request and the reply carry in place of the stamp; empty for an empty stamp.
    static QByteArray identity(const QByteArray &stamp)
    {
        return stamp.isEmpty() ? QByteArray() : QCryptographicHash::hash(stamp, QCryptographicHash::Sha256).toHex();
    }

    // The child's own reading of the clip it was given.
    static QByteArray fingerprint(const QString &path) { return identity(stamp(path)); }

private:
    struct Readers {
        std::array<FILE *, 100> files{};   // the clip, then M00 through M98
        int count = 0;
        bool indirect = false;
        ~Readers()
        {
            for (int i = 0; i < count; ++i) std::fclose(files[i]);
        }
        // Opens every segment and returns their stamp; empty when one cannot be read.
        QByteArray open(const QString &path)
        {
            if (!supportedPath(path)) return {};
            const auto name = QDir::fromNativeSeparators(path);
            // Match load_all_chunks in video_mlv.c, including its stopping
            // point at the first absent part. An inaccessible part is an error.
            if (add(name) != State::Present) return {};
            for (int i = 0; i < 99; ++i) {
                const auto suffix = QString::number(i).rightJustified(2, QLatin1Char('0'));
                const auto state = add(name.chopped(2) + suffix);
                if (state == State::Failed) return {};
                if (state == State::Absent) break;
            }
            return Guard::openStamp(files.data(), count);
        }
        enum class State { Present, Absent, Failed };
        State add(const QString &name)
        {
            const DWORD flags = GetFileAttributesW(reinterpret_cast<LPCWSTR>(name.utf16()));
            if (flags == INVALID_FILE_ATTRIBUTES)
                return GetLastError() == ERROR_FILE_NOT_FOUND ? State::Absent : State::Failed;
            if (flags & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
                return State::Failed;
            FILE *file = std::fopen(name.toLatin1().constData(), "rb");
            if (!file) return State::Failed;
            files[count++] = file;   // closed with the others, also when it is refused below
            indirect = !underItsOwnName(file, name);
            return indirect ? State::Failed : State::Present;
        }
        // Whether the open file's final name is the name it was opened by (short 8.3 parts count as their long names).
        static bool underItsOwnName(FILE *file, const QString &name)
        {
            wchar_t final[1024], given[1024];
            const DWORD length = GetFinalPathNameByHandleW(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), final,
                                                           DWORD(ARRAYSIZE(final)), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            const DWORD givenLength = GetLongPathNameW(
                reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(name).utf16()), given, DWORD(ARRAYSIZE(given)));
            return length > 0 && length < ARRAYSIZE(final) && givenLength > 0 && givenLength < ARRAYSIZE(given)
                && !QString::fromWCharArray(final, int(length)).compare(
                       QStringLiteral("\\\\?\\") + QString::fromWCharArray(given, int(givenLength)), Qt::CaseInsensitive);
        }
    };

public:
    /* The segments of the clip the player opened, kept as they are: while this exists no other program can open them for
     * writing, and readers (the child, the player) are not affected. */
    class Hold
    {
    public:
        Hold(const QString &path, const QByteArray &openStamp)
            : m_same(!openStamp.isEmpty() && m_readers.open(path) == openStamp),
              m_guard(m_readers.files.data(), m_same ? m_readers.count : 0, openStamp) {}

        bool direct() const { return !m_readers.indirect; }  // false when the name leads through a link
        bool isTheOpenClip() const { return m_same; }
        bool held() const { return m_guard.held(); }        // false when a program that can write them has them open
        bool unchanged() const { return m_guard.unchanged(); }

    private:
        Readers m_readers;
        const bool m_same;
        const Guard m_guard;
    };
};
#endif // Q_OS_WIN
#endif // DYNAMIC_LOOK_ASSIST_SOURCE_H
