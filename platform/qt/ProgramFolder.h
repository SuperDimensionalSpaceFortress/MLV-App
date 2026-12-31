#ifndef PROGRAM_FOLDER_H
#define PROGRAM_FOLDER_H

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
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
    QStringList notCopied;   // maps that could not be copied: the working folder stays where they are
    QStringList carried;     // marks of the maps that the program folder has now: give them to the next start
};

// Copies one file and returns whether that worked. It must not replace a file.
using ProgramFolderCopy = std::function<bool(const QString &from, const QString &to)>;

inline bool copyPixelMap(const QString &from, const QString &to) { return QFile::copy(from, to); }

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
    // The decoder asks for small letters. Where the system does not tell the letters apart, that opens a name in capitals too.
    static const QRegularExpression mapName(QStringLiteral("\\A[0-9a-f]+_[0-9]+x[0-9]+\\.(?:fpm|bpm)\\z"),
                                            QRegularExpression::CaseInsensitiveOption);
    QStringList names = used.entryList(QDir::Files | QDir::Hidden, QDir::Name).filter(mapName);
    for (QString &name : names) name = name.toLower();
    names.removeDuplicates();
    for (const QString &name : names) {
        QFile map(used.absoluteFilePath(name));
        if (!map.exists()) continue;   // capitals, and the decoder did not find it under its own name
        const QString to = program.absoluteFilePath(name);
        const bool readable = map.open(QIODevice::ReadOnly);
        const QByteArray bytes = readable ? map.readAll() : QByteArray();
        map.close();

        QCryptographicHash hash(QCryptographicHash::Sha1);
        for (const QString &part : { map.fileName(), to }) hash.addData(part.toUtf8() + '\0');
        hash.addData(bytes);
        const QString mark = QString::fromLatin1(hash.result().toHex());
        if (readable && carriedBefore.contains(mark)) continue;

        if (QFileInfo::exists(to)) {
            QFile other(to);
            if (!QFileInfo(to).isFile() || !other.open(QIODevice::ReadOnly)) entry.notCopied.append(name);
            else if (!readable || other.readAll() != bytes) entry.differing.append(name);
            else entry.carried.append(mark);
        } else if (copy(map.fileName(), to)) {
            entry.carried.append(mark);
        } else {
            entry.notCopied.append(name);
        }
    }
    // Files that are in use now must stay in use.
    if (entry.notCopied.isEmpty()) entry.entered = QDir::setCurrent(programFolder);
    return entry;
}

#endif // PROGRAM_FOLDER_H
