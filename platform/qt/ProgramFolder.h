#ifndef PROGRAM_FOLDER_H
#define PROGRAM_FOLDER_H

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

namespace program_folder_detail {

inline bool isWorkingFolder(const QString &folder)
{
    const QString there = QFileInfo(folder).canonicalFilePath();
    return !there.isEmpty() && QDir::current().canonicalPath() == there;
}

inline bool sameBytes(const QString &one, const QString &other)
{
    QFile a(one), b(other);
    return a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly) && a.size() == b.size() && a.readAll() == b.readAll();
}

} // namespace program_folder_detail

// Makes the program folder the working folder, because the C part opens its pixel maps there.
//
// Older versions made the first call below and nothing else. It fails for letters outside Latin-1, and on Linux and macOS
// for every letter outside ASCII. The app then stayed in the folder it was started from, and used the .fpm and .bpm files
// of that folder. The call is still made because it leads to exactly the folder that older versions used from here: when
// that is not the program folder, its maps are copied to the program folder first. No file is replaced or removed.
inline bool copyPixelMap(const QString &from, const QString &to) { return QFile::copy(from, to); }

inline ProgramFolderEntry enterProgramFolder(const QString &programFolder, const ProgramFolderCopy &copy = copyPixelMap,
                                             const QStringList & = QStringList())
{
    ProgramFolderEntry entry;
    const int oldCall = ::chdir(programFolder.toLatin1().constData());
    Q_UNUSED(oldCall);   // it may also lead somewhere else, so only the folder counts
    if (program_folder_detail::isWorkingFolder(programFolder)) {
        entry.entered = true;
        return entry;
    }

    const QDir used = QDir::current();
    const QDir program(programFolder);
    entry.from = used.absolutePath();
    static const QRegularExpression mapName(QStringLiteral("\\A[0-9a-f]+_[0-9]+x[0-9]+\\.(?:fpm|bpm)\\z"));
    const QStringList names = used.entryList(QDir::Files | QDir::Hidden, QDir::Name).filter(mapName);
    for (const QString &name : names) {
        const QString from = used.absoluteFilePath(name);
        const QString to = program.absoluteFilePath(name);
        if (QFileInfo::exists(to)) {
            if (!program_folder_detail::sameBytes(from, to)) entry.differing.append(name);
        } else if (!copy(from, to)) {
            entry.notCopied.append(name);
        }
    }
    // Files that are in use now must stay in use.
    if (entry.notCopied.isEmpty()) entry.entered = QDir::setCurrent(programFolder);
    return entry;
}

#endif // PROGRAM_FOLDER_H
