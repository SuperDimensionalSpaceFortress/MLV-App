/*!
 * \file SingleFrameExportDialog.cpp
 * \author masc4ii, bouncyball
 * \copyright 2018
 * \brief A class for exporting single frames
 */

#include "SingleFrameExportDialog.h"
#include "ui_SingleFrameExportDialog.h"
#include "StretchFactors.h"
#include "ExportClipHold.h"

#include <QCloseEvent>
#include <QFileDialog>
#include <QMessageBox>
#include <QSettings>
#include "AutomationSettings.h"
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QStandardPaths>
#include <array>
#include <cstdlib>
#include <memory>
#include "avir/avir.h"
#include "batch/BatchRunner.h"

//Constructor
SingleFrameExportDialog::SingleFrameExportDialog(QWidget *parent,
                                                 mlvObject_t *pMlvObject,
                                                 ClipLifecycleBarrier &clipBarrier,
                                                 QString fileName,
                                                 int frameNr,
                                                 double stretchX,
                                                 double stretchY) :
    QDialog(parent),
    ui(new Ui::SingleFrameExportDialog),
    m_clipBarrier(clipBarrier),
    m_clipGeneration(clipBarrier.generation())
{
    ui->setupUi(this);
    setWindowFlags( Qt::Dialog | Qt::WindowTitleHint | Qt::WindowCloseButtonHint );

    m_pMlvObject = pMlvObject;
    m_fileName = fileName;
    m_frameNr = frameNr;
    m_stretchX = stretchX;
    m_stretchY = stretchY;

    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    ui->comboBoxCodec->setCurrentIndex( set.value( "singleFrameExportCodec", 0 ).toUInt() );
    m_lastPath = set.value( "lastSingleFramePath", QDir::homePath() ).toString();
    connect( &m_runner, &SingleFrameExportRunner::finished,
             this, &SingleFrameExportDialog::onExportFinished );
}

//Destructor
SingleFrameExportDialog::~SingleFrameExportDialog()
{
    m_runner.wait();
    auto setStore = automation_settings::openAppSettings(); QSettings &set = *setStore;
    set.setValue( "singleFrameExportCodec", ui->comboBoxCodec->currentIndex() );
    set.setValue( "lastSingleFramePath", m_lastPath );
    delete ui;
}

void SingleFrameExportDialog::reject()
{
    if( m_runner.isRunning() ) return;
    QDialog::reject();
}

void SingleFrameExportDialog::closeEvent(QCloseEvent *event)
{
    if( m_runner.isRunning() )
    {
        event->ignore();
        return;
    }
    QDialog::closeEvent(event);
}

void SingleFrameExportDialog::setExportBusy(bool busy)
{
    ui->pushButtonOk->setEnabled( !busy );
    ui->pushButtonCancel->setEnabled( !busy );
    ui->comboBoxCodec->setEnabled( !busy );
    ui->pushButtonOk->setText( busy ? tr( "Exporting..." ) : tr( "Export" ) );
}

// The worker borrows the clip until the job ends. A clip that changed since the dialog opened is never read: no start.
bool SingleFrameExportDialog::startOnClip(std::function<SingleFrameExportResult()> work)
{
    return m_runner.start( export_clip_hold::withClipBorrow<SingleFrameExportResult>( m_clipBarrier, m_clipGeneration, std::move( work ) ) );
}

void SingleFrameExportDialog::onExportFinished(const SingleFrameExportResult &result)
{
    setExportBusy( false );
    if( !result.ok )
    {
        const QString title = result.title.isEmpty() ? tr( "MLV App - Export error" ) : result.title;
        const QString message = result.message.isEmpty() ? tr( "Export failed." ) : result.message;
        if( result.isWarning )
        {
            QMessageBox::warning( this, title, message );
        }
        else
        {
            QMessageBox::critical( this, title, message, QMessageBox::Cancel, QMessageBox::Cancel );
        }
        QDialog::reject();
        return;
    }
    QDialog::accept();
}

//Cancel dialog
void SingleFrameExportDialog::on_pushButtonCancel_clicked()
{
    this->reject();
}

//Ok and Export
void SingleFrameExportDialog::on_pushButtonOk_clicked()
{
    if( m_runner.isRunning() ) return;
    if( ui->comboBoxCodec->currentIndex() > 1 ) exportViaQt();
    else if( ui->comboBoxCodec->currentIndex() <= 1 ) exportDng();
}

//Qt export channel
void SingleFrameExportDialog::exportViaQt()
{
    double stretchX = m_stretchX;
    double stretchY = m_stretchY;
    if( m_stretchY == STRETCH_V_033 ) //Upscale only
    {
        stretchY = 1.0;
        stretchX *= 3.0;
    }

    //File name proposal
    QString saveFileName = m_fileName;
    saveFileName = saveFileName.left( saveFileName.lastIndexOf( "." ) );
    if( ui->comboBoxCodec->currentIndex() == 2 )
        saveFileName.append( QString( "_frame_%1.png" ).arg( m_frameNr + 1 ) );
    else
        saveFileName.append( QString( "_frame_%1.jpg" ).arg( m_frameNr + 1 ) );

    //But take the folder from last export
    saveFileName = QString( "%1/%2" ).arg( m_lastPath ).arg( QFileInfo( saveFileName ).fileName() );

    //File Dialog
    QString fileName;
    if( ui->comboBoxCodec->currentIndex() == 2 )
        fileName = QFileDialog::getSaveFileName( this, tr("Export..."),
                                                 saveFileName,
                                                 "8bit PNG (*.png)" );
    else
        fileName = QFileDialog::getSaveFileName( this, tr("Export..."),
                                                 saveFileName,
                                                 "8bit JPG (*.jpg)" );

    //Exit if not an PNG file or aborted
    if( fileName == QString( "" )
            || !( fileName.endsWith( ".png", Qt::CaseInsensitive )
               || fileName.endsWith( ".jpg", Qt::CaseInsensitive ) ) )
    {
        QDialog::accept();
        return;
    }

    //Save last path for next time
    m_lastPath = QFileInfo( fileName ).absolutePath();

    mlvObject_t *pMlvObject = m_pMlvObject;
    const int frameNr = m_frameNr;
    const int codecIdx = ui->comboBoxCodec->currentIndex();
    const QString errSaveTitle = tr( "MLV App - Export file error" );
    const QString errSaveMsg = tr( "Could not save: %1\n" ).arg( fileName );
    const QString errAllocMsg = tr( "Could not allocate the export buffers for: %1\n" ).arg( fileName );
    bool started = false;
    try
    {
        started = startOnClip( [pMlvObject, frameNr, stretchX, stretchY, fileName, codecIdx, errSaveTitle, errSaveMsg, errAllocMsg]() -> SingleFrameExportResult {
        SingleFrameExportResult res;
        //Get frame from library
        const size_t rawImageBytes = (size_t)3
            * (size_t)getMlvWidth(pMlvObject)
            * (size_t)getMlvHeight(pMlvObject)
            * sizeof(uint8_t);
        using MallocPtr = std::unique_ptr<uint8_t, decltype(&std::free)>;
        MallocPtr pRawImage( static_cast<uint8_t*>( std::malloc( rawImageBytes ) ), &std::free );
        if( !pRawImage )
        {
            res.title = errSaveTitle;
            res.message = errAllocMsg;
            return res;
        }
        getMlvProcessedFrame8( pMlvObject, frameNr, pRawImage.get(), 1 );
        if( mlvLastFrameRenderFailed() ) //RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: a black frame, not a picture (asked on the thread that rendered)
        {
            res.title = errSaveTitle;
            res.message = errSaveMsg;
            return res;
        }

        MallocPtr imgBufferScaled8(
            static_cast<uint8_t*>( std::malloc( getMlvWidth(pMlvObject) * stretchX * getMlvHeight(pMlvObject) * stretchY * 3 * sizeof( uint8_t ) ) ),
            &std::free );
        if( !imgBufferScaled8 )
        {
            res.title = errSaveTitle;
            res.message = errAllocMsg;
            return res;
        }

        // Run AVIR synchronously on this single-frame worker thread (ThreadPool = nullptr)
        // so partial pool submission can never leave queued work referencing unwound locals.
        avir::CImageResizerVars vars; vars.ThreadPool = nullptr;
        avir::CImageResizerParamsUltra roptions;
        avir::CImageResizer<> image_resizer( 8, 0, roptions );
        image_resizer.resizeImage( pRawImage.get(),
                                    getMlvWidth(pMlvObject),
                                    getMlvHeight(pMlvObject), 0,
                                    imgBufferScaled8.get(),
                                    getMlvWidth(pMlvObject) * stretchX,
                                    getMlvHeight(pMlvObject) * stretchY,
                                    3, 0, &vars );

        bool saved = false;
        if( codecIdx == 2 )
            saved = QImage( ( unsigned char *) imgBufferScaled8.get(), getMlvWidth(pMlvObject) * stretchX, getMlvHeight(pMlvObject) * stretchY, QImage::Format_RGB888 )
                    .save( fileName, "png", -1 );
        else
            saved = QImage( ( unsigned char *) imgBufferScaled8.get(), getMlvWidth(pMlvObject) * stretchX, getMlvHeight(pMlvObject) * stretchY, QImage::Format_RGB888 )
                    .save( fileName, "jpg", -1 );

        if( !saved )
        {
            res.title = errSaveTitle;
            res.message = errSaveMsg;
            return res;
        }
        res.ok = true;
        return res;
        } );
    }
    catch( ... )
    {
        started = false;
    }
    if( started )
    {
        setExportBusy( true );
    }
    else
    {
        setExportBusy( false );
        QMessageBox::critical( this, tr( "MLV App - Export error" ), tr( "Could not start the background export worker." ) );
    }
}

//DNG export channel
void SingleFrameExportDialog::exportDng()
{
    //File name proposal
    QString saveFileName = m_fileName;
    saveFileName = saveFileName.left( saveFileName.lastIndexOf( "." ) );
    saveFileName.append( QString( "_frame_%1.dng" ).arg( m_frameNr + 1 ) );
    //But take the folder from last export
    saveFileName = QString( "%1/%2" ).arg( m_lastPath ).arg( QFileInfo( saveFileName ).fileName() );

    //File Dialog
    QString fileName = QFileDialog::getSaveFileName( this, tr("Export..."), saveFileName, "Raw frame as CinemaDNG (*.dng)" );

    //Exit if not an PNG file or aborted
    if( fileName == QString( "" )
            || !fileName.endsWith( ".dng", Qt::CaseInsensitive ) )
    {
        QDialog::accept();
        return;
    }

    //Save last path for next time
    m_lastPath = QFileInfo( fileName ).absolutePath();

    //Set aspect ratio of the picture
    int32_t picAR[4] = { 0 };
    //Set horizontal stretch
    if( m_stretchX == STRETCH_H_125 )
    {
        picAR[0] = 5; picAR[1] = 4;
    }
    else if( m_stretchX == STRETCH_H_133 )
    {
        picAR[0] = 4; picAR[1] = 3;
    }
    else if( m_stretchX == STRETCH_H_150 )
    {
        picAR[0] = 3; picAR[1] = 2;
    }
    else if( m_stretchX == STRETCH_H_167 )
    {
        picAR[0] = 5; picAR[1] = 3;
    }
    else if( m_stretchX == STRETCH_H_175 )
    {
        picAR[0] = 7; picAR[1] = 4;
    }
    else if( m_stretchX == STRETCH_H_180 )
    {
        picAR[0] = 9; picAR[1] = 5;
    }
    else if( m_stretchX == STRETCH_H_200 )
    {
        picAR[0] = 2; picAR[1] = 1;
    }
    else
    {
        picAR[0] = 1; picAR[1] = 1;
    }
    //Set vertical stretch
    if( m_stretchY == STRETCH_V_167)
    {
        picAR[2] = 5; picAR[3] = 3;
    }
    else if( m_stretchY == STRETCH_V_300)
    {
        picAR[2] = 3; picAR[3] = 1;
    }
    else if( m_stretchY == STRETCH_V_033)
    {
        picAR[2] = 1; picAR[3] = 1; picAR[0] *= 3; //Upscale only
    }
    else
    {
        picAR[2] = 1; picAR[3] = 1;
    }

    const int codecIdx = ui->comboBoxCodec->currentIndex();
    const int frameNr = m_frameNr;
    mlvObject_t *pMlvObject = m_pMlvObject;
    const QString errAllocTitle = tr( "MLV App - Export file error" );
    const QString errAllocMsg = tr( "Could not allocate the DNG export buffers for: %1\n" ).arg( fileName );
    const QString warnBusyTitle = tr( "MLV App - Export folder busy" );
    const QString warnRawTitle = tr( "MLV App - Stale RAW levels record" );
    const QString warnRawMsg = tr( "Could not clear stale RAW levels record before export." );
    const std::array<int32_t, 4> picARCopy = { picAR[0], picAR[1], picAR[2], picAR[3] };
    bool started = false;
    try
    {
        started = startOnClip( [pMlvObject, codecIdx, frameNr, fileName, picARCopy,
                         errAllocTitle, errAllocMsg, warnBusyTitle, warnRawTitle, warnRawMsg]() -> SingleFrameExportResult {
        SingleFrameExportResult res;
        int32_t localPicAR[4] = { picARCopy[0], picARCopy[1], picARCopy[2], picARCopy[3] };
        //Init DNG data struct
        using DngPtr = std::unique_ptr<dngObject_t, decltype(&freeDngObject)>;
        DngPtr cinemaDng( initDngObject( pMlvObject, codecIdx, 1, localPicAR ), &freeDngObject ); // 2nd param: 0 = uncompresed, 1 = lossless
        if( !cinemaDng )
        {
            res.title = errAllocTitle;
            res.message = errAllocMsg;
            return res;
        }

        //Save cDNG frame
        // RAW-LEVELS-AUTO-DETECT-GUI-1 (adversary 25011b28 A4): coordinate via the clip-folder lock and withdraw any
        // folder .rawlevels vouch before overwriting/adding a single DNG; abort fail-closed if busy or unremovable.
        const QFileInfo outInfo( fileName );
        const QString outDirRaw = outInfo.absolutePath();
        QDir().mkpath( outDirRaw );
        const QString outDirCanonical = QFileInfo( outDirRaw ).canonicalFilePath();
        const QString clipFolder = outDirCanonical.isEmpty() ? outDirRaw : outDirCanonical;
        std::unique_ptr<QLockFile> folderLock(
            new QLockFile( BatchRunner::clipFolderLockPathForFolder( clipFolder ) ) );
        folderLock->setStaleLockTime( 0 );
        if( !folderLock->tryLock( 0 ) )
        {
            folderLock.reset();
            res.isWarning = true;
            res.title = warnBusyTitle;
            res.message = QObject::tr( "Another export holds %1." ).arg( clipFolder );
            return res;
        }
        const QString canonicalRecord = QDir( clipFolder ).filePath( QDir( clipFolder ).dirName() + QStringLiteral(".rawlevels") );
        const QString aliasRecord = QDir( clipFolder ).filePath( outInfo.dir().dirName() + QStringLiteral(".rawlevels") );
        auto withdrawRecord = []( const QString &p ) { return !QFileInfo::exists( p ) || QFile::remove( p ); };
        if( !withdrawRecord( canonicalRecord ) || ( aliasRecord != canonicalRecord && !withdrawRecord( aliasRecord ) ) )
        {
            folderLock.reset();
            res.isWarning = true;
            res.title = warnRawTitle;
            res.message = warnRawMsg;
            return res;
        }
        const QString exportFileName = QDir( clipFolder ).filePath( outInfo.fileName() );
#ifdef Q_OS_UNIX
        QString properties_fn = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        properties_fn.append("/mlv-dng-params.txt");
        const bool saveFailed = saveDngFrame( pMlvObject, cinemaDng.get(), frameNr, exportFileName.toUtf8().data(), properties_fn.toUtf8().data() );
#else
        QString properties_fn = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        properties_fn.append("/mlv-dng-params.txt");
        const bool saveFailed = saveDngFrame( pMlvObject, cinemaDng.get(), frameNr, exportFileName.toLatin1().data(), properties_fn.toLatin1().data() );
#endif
        folderLock.reset();
        if( saveFailed )
        {
            res.title = errAllocTitle;
            res.message = QObject::tr( "Could not save: %1\n" ).arg( exportFileName );
        }
        else
        {
            res.ok = true;
        }

        return res;
        } );
    }
    catch( ... )
    {
        started = false;
    }
    if( started )
    {
        setExportBusy( true );
    }
    else
    {
        setExportBusy( false );
        QMessageBox::critical( this, tr( "MLV App - Export error" ), tr( "Could not start the background export worker." ) );
    }
}
