/*!
 * \file Scripting.cpp
 * \author masc4ii
 * \copyright 2018
 * \brief Scripting class
 */

#include "Scripting.h"
#include <QDir>
#include <QCoreApplication>
#include <QDebug>
#include <QProcess>

//Constructur
Scripting::Scripting(QObject *parent, QString handoffFolder) :
    QObject( parent ),
    m_handoffFolder( handoffFolder )
{
    scanScripts();
    m_postExportScriptIndex = 0;
    m_isTiff = false;
    m_isSequence = false;
}

//Scan all installed scripts in application folder
void Scripting::scanScripts()
{
    QDir *pDir = new QDir( QCoreApplication::applicationDirPath() );
    QStringList filters;
    filters << "*.command";
    m_scriptNames = pDir->entryList( filters, QDir::Files, QDir::Name );
    m_scriptNames.prepend( "None" );
    m_postExportScriptIndex = 0;
}

//Read out scanned script file list
QStringList Scripting::getScriptNames()
{
    return m_scriptNames;
}

//Set post export script by file name
void Scripting::setPostExportScript(QString name)
{
    int index = m_scriptNames.indexOf( name );
    if( index > 0 ) m_postExportScriptIndex = index;
    else m_postExportScriptIndex = 0;
}

//Set post export script by index
void Scripting::setPostExportScript(uint16_t index)
{
    m_postExportScriptIndex = index;
}

//Set export directory
void Scripting::setExportDir(QString dir)
{
    m_exportDir = dir;
    //called once for each batch, before its first job: the folders of the last batch do not belong to this one
    m_tiffFolders.clear();
}

//Set all mlv filenames
void Scripting::setMlvFileNames(QStringList mlvFileNames)
{
    m_mlvFileNames = mlvFileNames;
}

//Define that next script looks for tiff and fps file
void Scripting::setNextScriptInputTiff(float fps, QString folderName)
{
    //qDebug() << QString( "%1/fps" ).arg( folderName ) << m_postExportScriptIndex;

    if( m_postExportScriptIndex )
    {
        m_isTiff = true;
        m_fps = fps;

        //Solving the . and , problem at fps in the command
        QLocale locale = QLocale(QLocale::English, QLocale::UnitedKingdom);
        locale.setNumberOptions(QLocale::OmitGroupSeparator);

        //we also need to know HDR fps from the actual MLV files since tif doesn´t reveal frames per second.
        QString fps = locale.toString( m_fps );
        QFile file( QString( "%1/fps" ).arg( folderName ) );
        file.open(QIODevice::WriteOnly);
        file.write(fps.toUtf8());
        file.close();
    }
}

//Add a folder that this batch has written TIFF frames to. The script gets one folder per line, so a name with a line break cannot
//be handed over. Its line says that instead. It does not start with a slash, so no script takes it for a folder
void Scripting::addNextScriptTiffFolder(QString folderName)
{
    if( folderName.contains( '\n' ) || folderName.contains( '\r' ) )
    {
        folderName.replace( '\n', ' ' ).replace( '\r', ' ' );
        folderName.prepend( "not processed because of a line break in its name, its files are kept: " );
    }
    if( !m_tiffFolders.contains( folderName ) ) m_tiffFolders.append( folderName );
}

//Get the TIFF folders of this batch, one per line
QString Scripting::nextScriptTiffFolders() const
{
    return m_tiffFolders.join( "\n" );
}

//Get the environment of the next script. The files in /tmp/mlvapp_path belong to the newest export, these variables to the
//export that starts the script. All are always set, so that no inherited value gets through
QProcessEnvironment Scripting::nextScriptEnvironment() const
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert( "MLVAPP_EXPORT_KIND", m_isSequence ? "sequence" : "plain" );
    environment.insert( "MLVAPP_OUTPUT_FOLDER", m_exportDir );
    environment.insert( "MLVAPP_TIFF_FOLDERS", nextScriptTiffFolders() );
    return environment;
}

//Get name of chosen export script
QString Scripting::postExportScriptName()
{
    return m_scriptNames.at( m_postExportScriptIndex );
}

//Get index of chosen export script
uint16_t Scripting::postExportScriptIndex()
{
    return m_postExportScriptIndex;
}

//Start chosen post export script
void Scripting::executePostExportScript()
{
    //if none selected do nothing
    if( !m_postExportScriptIndex ) return;

    //Create temp folder
    QDir().mkdir( m_handoffFolder );

    //path to MacOS folder(applications. Before appending
    QString filename = m_handoffFolder + "/app_path.txt";
    QFile file2(filename);
    file2.open(QIODevice::WriteOnly);
    file2.write(QCoreApplication::applicationDirPath().toUtf8());
    file2.close();

    //path to output folder. Needed for bash script workflows
    filename = m_handoffFolder + "/output_folder.txt";
    QFile file1(filename);
    file1.open(QIODevice::WriteOnly);
    file1.write(m_exportDir.toUtf8());
    file1.close();

    //path to output folder. Needed for bash script workflows
    filename = m_handoffFolder + "/file_names.txt";
    QFile file4(filename);
    file4.open(QIODevice::WriteOnly);
    for( int i = 0; i < m_mlvFileNames.count(); i++ )
    {
        file4.write( QString( "%1\n" ).arg( m_mlvFileNames.at(i) ).toUtf8() );
    }
    file4.close();

    filename = m_handoffFolder + "/tif_creation";
    if( m_isTiff )
    {
        //working with HDR tif files. Bash script need to know about this. Send a file tmp which bash can look for
        QFile file3(filename);
        file3.open(QIODevice::WriteOnly);
        file3.close();
    }
    else
    {
        //a script need not delete the marker, so the one of an earlier export can still be there
        QFile::remove( filename );
    }

    //enabling HDR processing, no questions asked. Yet.
    QProcess process;
    process.setProgram( "/bin/bash" );
    process.setArguments( QStringList() << m_scriptNames.at( m_postExportScriptIndex ) );
    process.setProcessEnvironment( nextScriptEnvironment() );
    startScript( process );

    //set back for next time
    m_isTiff = false;
}

//Install a new script to MLVApp
bool Scripting::installScript(QString fileName)
{
    //Where to install it?
    QString newFileName = QCoreApplication::applicationDirPath().append( "/" ).append( QFileInfo(fileName).fileName() );
    //Remove existing script
    if( QFileInfo( newFileName ).exists() )
    {
        QFile( newFileName ).remove();
    }
    //Copy new one to app
    bool ret = QFile::copy( fileName, newFileName );
    if( ret )
    {
        //if successful update application
        scanScripts();
    }
    return ret;
}
