#ifndef PROGRAM_FOLDER_H
#define PROGRAM_FOLDER_H

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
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

// Saves the marks and returns whether that worked.
using ProgramFolderMarks = std::function<bool(const QStringList &marks)>;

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

// Returns whether the settings have all of these marks now. If not, none of them stays, not even for a later write: the map
// of such a mark would be left behind at the next start.
inline bool rememberCarriedPixelMaps(QSettings &settings, const QStringList &marks)
{
    if (marks.isEmpty()) return true;
    const QString group = carriedPixelMapsGroup() + '/';
    for (const QString &mark : marks) settings.setValue(group + mark, true);
    settings.sync();
    bool saved = settings.status() == QSettings::NoError;
    for (const QString &mark : marks) saved = saved && settings.contains(group + mark);
    if (saved) return true;
    for (const QString &mark : marks) settings.remove(group + mark);
    settings.sync();
    return false;
}

// Removes a copy that this start made, as long as it still has the bytes of that copy.
inline void takeBackPixelMap(const QString &path, const QByteArray &digest)
{
    const QByteArray there = pixelMapDigest(path);
    if (there.isEmpty() ? !QFileInfo::exists(path) : there != digest) return;
    // The copy of a read-only file is read-only, and Windows does not remove such a file.
    if (!there.isEmpty() && (QFile::remove(path)
        || (QFile::setPermissions(path, QFile::permissions(path) | QFileDevice::WriteOwner) && QFile::remove(path)))) return;
    qWarning().noquote() << "This copy of a pixel map could not be taken back:" << path;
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
// that is not the program folder, its maps are copied to the program folder first. No file is replaced, and none is removed
// but a copy of this very start: when the app stays in the other folder after all, a copy left behind would bring back a map
// that the user deletes there later.
//
// A map comes along once. Pass what `carried` held after earlier starts: such a map is left alone while its bytes are the
// same, so a copy that the user has deleted or edited since then stays deleted or edited. `save` keeps the marks of this start.
// Without them that would fail, so the app stays in the other folder when they cannot be saved.
inline ProgramFolderEntry enterProgramFolder(const QString &programFolder, const ProgramFolderCopy &copy = copyPixelMap,
                                             const QStringList &carriedBefore = QStringList(),
                                             const ProgramFolderMarks &save = ProgramFolderMarks())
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

    // First look at all of them: when one cannot come along the app stays here, and then no other one is copied either.
    QMap<QString, QByteArray> toCopy;   // the name and the digest of each one
    for (const QString &name : names) {
        const QString from = used.absoluteFilePath(name);
        const QString to = program.absoluteFilePath(name);
        if (!QFileInfo(from).isFile()) continue;   // capitals, and the decoder did not find it under its own name
        const QByteArray digest = pixelMapDigest(from);
        if (!digest.isEmpty() && carriedBefore.contains(carriedPixelMapMark(from, to, digest))) continue;
        if (!QFileInfo::exists(to)) {
            if (digest.isEmpty()) entry.notCopied.append(name);
            else toCopy.insert(name, digest);
            continue;
        }
        const QByteArray there = pixelMapDigest(to);
        if (digest.isEmpty() || there.isEmpty()) entry.notCopied.append(name);
        else if (there != digest) entry.differing.append(name);
        else entry.carried.append(carriedPixelMapMark(from, to, digest));
    }
    QMap<QString, QByteArray> made;   // the path and the digest of each copy that this call made
    for (auto map = toCopy.cbegin(); map != toCopy.cend() && entry.notCopied.isEmpty(); ++map) {
        const QString from = used.absoluteFilePath(map.key());
        const QString to = program.absoluteFilePath(map.key());
        const bool copied = copy(from, to);
        const QByteArray there = pixelMapDigest(to);
        // The file here can have changed between the first look and the copy.
        if (!there.isEmpty() && (there == map.value() || there == pixelMapDigest(from))) {
            // After a refused copy these are the bytes that another start brought there meanwhile.
            entry.carried.append(carriedPixelMapMark(from, to, there));
            if (copied) made.insert(to, there);
        } else if (copied && !there.isEmpty()) {
            entry.differing.append(map.key());   // another program has written to it since
        } else {
            entry.notCopied.append(map.key());
        }
    }
    // Files that are in use now must stay in use.
    if (entry.notCopied.isEmpty()) entry.entered = QDir::setCurrent(programFolder);
    if (entry.entered && save && !entry.carried.isEmpty() && !save(entry.carried)) {
        entry.marksSaved = false;
        entry.entered = !QDir::setCurrent(entry.from);
    }
    if (!entry.entered) {
        entry.carried.clear();
        for (auto map = made.cbegin(); map != made.cend(); ++map) takeBackPixelMap(map.key(), map.value());
    }
    return entry;
}

// The same with the marks in these settings. The window starts with this one.
inline ProgramFolderEntry enterProgramFolder(const QString &programFolder, QSettings &settings,
                                             const ProgramFolderCopy &copy = copyPixelMap)
{
    return enterProgramFolder(programFolder, copy, carriedPixelMaps(settings),
                              [&settings](const QStringList &marks) { return rememberCarriedPixelMaps(settings, marks); });
}

#endif // PROGRAM_FOLDER_H
