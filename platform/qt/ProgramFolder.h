#ifndef PROGRAM_FOLDER_H
#define PROGRAM_FOLDER_H

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <QString>
#include <QStringList>

#include <functional>

#include <unistd.h>

// What enterProgramFolder() did.
struct ProgramFolderEntry
{
    bool entered = false;    // the working folder is the program folder now
    QString from;            // the folder the maps below lie in
    QStringList differing;   // maps left alone: the program folder has other bytes under that name
    QStringList notCopied;   // maps that could not be copied: the working folder stays, and no other map is copied after one
    QStringList carried;     // marks of the maps that the program folder has now: give them to the next start
    bool marksSaved = true;  // false: the settings did not take these marks
};

// Copies one file and returns whether that worked. It must not replace a file.
using ProgramFolderCopy = std::function<bool(const QString &from, const QString &to)>;

inline bool copyPixelMap(const QString &from, const QString &to) { return QFile::copy(from, to); }

// SHA-1 of a file, read piece by piece, or nothing when it is no file that can be read.
inline QByteArray pixelMapDigest(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha1);
    if (!QFileInfo(path).isFile() || !file.open(QIODevice::ReadOnly) || !hash.addData(&file)) return QByteArray();
    return hash.result();
}

// Stands for one map that came along: from where, to where and with which bytes.
inline QString carriedPixelMapMark(const QString &from, const QString &to, const QByteArray &digest)
{
    const QByteArray all = from.toUtf8() + '\0' + to.toUtf8() + '\0' + digest;
    return QString::fromLatin1(QCryptographicHash::hash(all, QCryptographicHash::Sha1).toHex());
}

// The marks in the settings. Each one is a key of its own, so two apps that start together do not remove each other's marks.
inline QString carriedPixelMapsGroup() { return QStringLiteral("PixelMapsFromStartFolder"); }

inline QStringList carriedPixelMaps(QSettings &settings)
{
    settings.beginGroup(carriedPixelMapsGroup());
    const QStringList marks = settings.childKeys();
    settings.endGroup();
    return marks;
}

inline void rememberCarriedPixelMaps(QSettings &settings, const QStringList &marks)
{
    for (const QString &mark : marks) settings.setValue(carriedPixelMapsGroup() + '/' + mark, true);
}

inline bool isWorkingFolder(const QString &folder)
{
    const QString there = QFileInfo(folder).canonicalFilePath();
    return !there.isEmpty() && QDir::current().canonicalPath() == there;
}

// Makes the program folder the working folder, because the C part opens its pixel maps there.
//
// Older versions made the first call below and nothing else. It fails for letters outside Latin-1, and on Linux and macOS
// for every letter outside ASCII. The app then stayed in the folder it was started from, and used the .fpm and .bpm files
// of that folder. The call is still made because it leads to exactly the folder that older versions used from here: when
// that is not the program folder, its maps are copied to the program folder first. No file is replaced or removed.
//
// A map comes along once. Pass what `carried` held after earlier starts: such a map is left alone while its bytes are the
// same, so a copy that the user has deleted or edited since then stays deleted or edited.
inline ProgramFolderEntry enterProgramFolder(const QString &programFolder, const ProgramFolderCopy &copy = copyPixelMap,
                                             const QStringList &carriedBefore = QStringList())
{
    ProgramFolderEntry entry;
    const int oldCall = ::chdir(programFolder.toLatin1().constData());
    Q_UNUSED(oldCall);   // it may also lead somewhere else, so only the folder counts
    if (isWorkingFolder(programFolder)) {
        entry.entered = true;
        return entry;
    }

    const QDir used = QDir::current();
    const QDir program(programFolder);
    entry.from = used.absolutePath();
    // The decoder can open a map in a folder that nobody can list.
    if (!used.isReadable()) entry.notCopied.append(QStringLiteral("(the folder cannot be listed)"));
    // The decoder asks for small letters. Where the system does not tell the letters apart, that opens a name in capitals too.
    static const QRegularExpression mapName(QStringLiteral("\\A[0-9a-f]+_[0-9]+x[0-9]+\\.(?:fpm|bpm)\\z"),
                                            QRegularExpression::CaseInsensitiveOption);
    QStringList names = used.entryList(QDir::Files | QDir::Hidden, QDir::Name).filter(mapName);
    for (QString &name : names) name = name.toLower();
    names.removeDuplicates();

    // First look at all of them: when one cannot come along the app stays here, and then no other one is copied either. A copy
    // left behind would bring back a map that the user deletes here later.
    QStringList toCopy;
    for (const QString &name : names) {
        const QString from = used.absoluteFilePath(name);
        const QString to = program.absoluteFilePath(name);
        if (!QFileInfo(from).isFile()) continue;   // capitals, and the decoder did not find it under its own name
        const QByteArray digest = pixelMapDigest(from);
        if (!digest.isEmpty() && carriedBefore.contains(carriedPixelMapMark(from, to, digest))) continue;
        if (!QFileInfo::exists(to)) {
            if (digest.isEmpty()) entry.notCopied.append(name);
            else toCopy.append(name);
            continue;
        }
        const QByteArray there = pixelMapDigest(to);
        if (there.isEmpty()) entry.notCopied.append(name);
        else if (there != digest) entry.differing.append(name);
        else entry.carried.append(carriedPixelMapMark(from, to, digest));
    }
    for (const QString &name : toCopy) {
        if (!entry.notCopied.isEmpty()) break;
        const QString from = used.absoluteFilePath(name);
        const QString to = program.absoluteFilePath(name);
        if (copy(from, to)) entry.carried.append(carriedPixelMapMark(from, to, pixelMapDigest(to)));
        else entry.notCopied.append(name);
    }
    // Files that are in use now must stay in use.
    if (entry.notCopied.isEmpty()) entry.entered = QDir::setCurrent(programFolder);
    return entry;
}

// The same with the marks in these settings. The window starts with this one.
inline ProgramFolderEntry enterProgramFolder(const QString &programFolder, QSettings &settings,
                                             const ProgramFolderCopy &copy = copyPixelMap)
{
    const ProgramFolderEntry entry = enterProgramFolder(programFolder, copy, carriedPixelMaps(settings));
    rememberCarriedPixelMaps(settings, entry.carried);
    return entry;
}

#endif // PROGRAM_FOLDER_H
