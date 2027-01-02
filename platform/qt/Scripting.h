/*!
 * \file Scripting.h
 * \author masc4ii
 * \copyright 2018
 * \brief Scripting class
 */

#ifndef SCRIPTING_H
#define SCRIPTING_H

#include <QStringList>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>

class Scripting : public QObject
{
    Q_OBJECT
public:
    //the bundled scripts read the default folder; only tests give another one
    Scripting( QObject *parent = Q_NULLPTR, QString handoffFolder = "/tmp/mlvapp_path" );
    void scanScripts();
    QStringList getScriptNames();
    void setPostExportScript( QString name );
    void setPostExportScript( uint16_t index );
    void setExportDir( QString dir );
    void setMlvFileNames( QStringList mlvFileNames );
    void setNextScriptInputTiff(float fps , QString folderName);
    void resetNextScriptInputTiff( void ) { m_isTiff = false; } //RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: for a batch that ran no script
    void setNextScriptExportKind( bool isSequence ) { m_isSequence = isSequence; } //from the chosen codec: a batch can skip every clip
    void addNextScriptTiffFolder( QString folderName );
    QString nextScriptTiffFolders( void ) const;
    QProcessEnvironment nextScriptEnvironment( void ) const;
    QString postExportScriptName( void );
    uint16_t postExportScriptIndex( void );
    void executePostExportScript( void );
    bool installScript( QString fileName );

protected:
    virtual void startScript( QProcess &process ) { process.startDetached(); } //tests see here what is started

private:
    QString m_handoffFolder;
    QStringList m_scriptNames;
    QStringList m_mlvFileNames;
    QStringList m_tiffFolders;
    QString m_exportDir;
    bool m_isTiff;
    bool m_isSequence;
    float m_fps;
    uint16_t m_postExportScriptIndex;
};

#endif // SCRIPTING_H
