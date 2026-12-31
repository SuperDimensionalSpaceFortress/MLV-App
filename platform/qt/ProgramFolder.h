#ifndef PROGRAM_FOLDER_H
#define PROGRAM_FOLDER_H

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
};

// Copies one file and returns whether that worked. It must not replace a file.
using ProgramFolderCopy = std::function<bool(const QString &from, const QString &to)>;

// Makes the program folder the working folder, because the C part opens its pixel maps there.
inline ProgramFolderEntry enterProgramFolder(const QString &programFolder,
                                             const ProgramFolderCopy & = ProgramFolderCopy())
{
    ProgramFolderEntry entry;
    entry.entered = ::chdir(programFolder.toLatin1().constData()) == 0;
    return entry;
}

#endif // PROGRAM_FOLDER_H
