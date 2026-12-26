#include "BatchPanel.h"

#include "AutomationSettings.h"
#include "BatchManager.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeData>
#include <QProgressBar>
#include <QPushButton>
#include <QShowEvent>
#include <QStandardItemModel>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace {

enum Column { ColClip = 0, ColFormat, ColState, ColProgress, ColFrames, ColFps, ColEta, ColMessage, ColCount };

QString formatLabel( const BatchJob &job )
{
    if( job.exportFormat.compare( QLatin1String("cdng"), Qt::CaseInsensitive ) == 0 )
        return QStringLiteral("CinemaDNG %1").arg( job.cdngCodec.isEmpty() ? QStringLiteral("uncompressed") : job.cdngCodec );
    return QStringLiteral("%1 %2").arg( job.renderedCodec, job.renderedContainer ).trimmed();
}

} // namespace

QList<BatchPanel::Preset> BatchPanel::presets()
{
    return {
        { tr( "CinemaDNG - uncompressed" ), QStringLiteral("cdng"), QStringLiteral("uncompressed"), QString(), QString() },
        { tr( "CinemaDNG - lossless" ),     QStringLiteral("cdng"), QStringLiteral("lossless"),     QString(), QString() },
        { tr( "CinemaDNG - fast pass" ),    QStringLiteral("cdng"), QStringLiteral("fast-pass"),    QString(), QString() },
        { tr( "ProRes MOV (rendered)" ),    QStringLiteral("rendered"), QString(), QStringLiteral("prores"), QStringLiteral("mov") },
        { tr( "H.264 MP4 (rendered)" ),     QStringLiteral("rendered"), QString(), QStringLiteral("h264"),   QStringLiteral("mp4") },
    };
}

QString BatchPanel::formatDuration( qint64 ms )
{
    if( ms < 0 ) return QStringLiteral("-");
    const qint64 s = ( ms + 500 ) / 1000;
    if( s >= 3600 ) return QStringLiteral("%1:%2:%3").arg( s / 3600 ).arg( ( s / 60 ) % 60, 2, 10, QLatin1Char('0') ).arg( s % 60, 2, 10, QLatin1Char('0') );
    return QStringLiteral("%1:%2").arg( s / 60 ).arg( s % 60, 2, 10, QLatin1Char('0') );
}

BatchPanel::BatchPanel( BatchManager *manager, QWidget *parent )
    : QDockWidget( tr( "Batch Queue" ), parent )
    , m_manager( manager )
{
    setObjectName( QStringLiteral("dockWidgetBatchQueue") );
    setAcceptDrops( true );

    QWidget *body = new QWidget( this );
    QVBoxLayout *layout = new QVBoxLayout( body );
    layout->setContentsMargins( 4, 4, 4, 4 );

    /* Preset, destination, naming. */
    QHBoxLayout *choices = new QHBoxLayout();
    m_preset = new QComboBox( body );
    const bool renderedAllowed = BatchManager::renderedJobsAllowed();
    const QList<Preset> list = presets();
    for( int i = 0; i < list.size(); ++i )
    {
        m_preset->addItem( list.at( i ).label );
        if( list.at( i ).format != QLatin1String("cdng") && !renderedAllowed )
        {
            if( QStandardItemModel *model = qobject_cast<QStandardItemModel *>( m_preset->model() ) )
            {
                model->item( i )->setEnabled( false );
                model->item( i )->setToolTip( tr( "Waits for the receipt parity check; use the Export dialog for rendered video." ) );
            }
        }
    }
    m_destination = new QLineEdit( body );
    m_destination->setPlaceholderText( tr( "Destination folder" ) );
    QToolButton *browse = new QToolButton( body );
    browse->setText( QStringLiteral("...") );
    m_naming = new QLineEdit( body );
    m_naming->setToolTip( tr( "Output name: {clip} clip name, {index} / {index:3} position, {job} job name" ) );
    choices->addWidget( new QLabel( tr( "Preset" ), body ) );
    choices->addWidget( m_preset, 1 );
    choices->addWidget( new QLabel( tr( "To" ), body ) );
    choices->addWidget( m_destination, 2 );
    choices->addWidget( browse );
    choices->addWidget( new QLabel( tr( "Name" ), body ) );
    choices->addWidget( m_naming, 1 );
    layout->addLayout( choices );

    /* GPU export (IN-APP-BATCH-GPU-EXPORT-GATE-1, owner ruling 2026-11-29): available wherever the developers' dev proof
     * is recorded and the CUDA backend is usable. Compare GPU and CPU export is an opt-in check; a delta never locks. */
    QHBoxLayout *gpuRow = new QHBoxLayout();
    m_gpu = new QCheckBox( tr( "Use GPU for Dual ISO (CUDA)" ), body );
    m_verifyGpu = new QPushButton( tr( "Compare GPU and CPU export" ), body );
    m_verifyGpu->setToolTip( tr( "Exports the selected CinemaDNG job once on the CPU and once on the GPU, in a local "
                                 "scratch folder (.mlvapp-gpu-proof), and compares every file byte for byte. A "
                                 "difference is saved as a report for a defect; the GPU option stays available." ) );
    m_gpuStatus = new QLabel( body );
    m_gpuStatus->setWordWrap( true );
    gpuRow->addWidget( m_gpu );
    gpuRow->addWidget( m_verifyGpu );
    gpuRow->addWidget( m_gpuStatus, 1 );
    layout->addLayout( gpuRow );

    /* Job controls. */
    QHBoxLayout *jobButtons = new QHBoxLayout();
    m_add = new QPushButton( tr( "Add selected clips" ), body );
    m_remove = new QPushButton( tr( "Remove" ), body );
    m_up = new QPushButton( tr( "Up" ), body );
    m_down = new QPushButton( tr( "Down" ), body );
    m_pauseResume = new QPushButton( tr( "Pause" ), body );
    m_cancel = new QPushButton( tr( "Cancel" ), body );
    m_retry = new QPushButton( tr( "Retry" ), body );
    for( QPushButton *b : { m_add, m_remove, m_up, m_down, m_pauseResume, m_cancel, m_retry } ) jobButtons->addWidget( b );
    jobButtons->addStretch( 1 );
    layout->addLayout( jobButtons );

    /* The rows. */
    m_tree = new QTreeWidget( body );
    m_tree->setColumnCount( ColCount );
    m_tree->setHeaderLabels( { tr( "Clip" ), tr( "Format" ), tr( "State" ), tr( "Progress" ), tr( "Frames" ),
                               tr( "fps" ), tr( "ETA" ), tr( "Message" ) } );
    m_tree->setRootIsDecorated( false );
    m_tree->setSelectionMode( QAbstractItemView::SingleSelection );
    m_tree->setUniformRowHeights( true );
    m_tree->header()->setStretchLastSection( true );
    m_tree->setColumnWidth( ColClip, 160 );
    m_tree->setColumnWidth( ColProgress, 140 );
    layout->addWidget( m_tree, 1 );

    /* Overall. */
    QHBoxLayout *overall = new QHBoxLayout();
    m_overall = new QProgressBar( body );
    m_overall->setRange( 0, 1000 );
    m_overall->setTextVisible( false );
    m_overallLabel = new QLabel( body );
    overall->addWidget( new QLabel( tr( "Batch" ), body ) );
    overall->addWidget( m_overall, 1 );
    overall->addWidget( m_overallLabel );
    layout->addLayout( overall );

    QHBoxLayout *queueButtons = new QHBoxLayout();
    m_startQueue = new QPushButton( tr( "Start queue" ), body );
    m_pauseQueue = new QPushButton( tr( "Pause queue" ), body );
    m_cancelAll = new QPushButton( tr( "Cancel all" ), body );
    m_clearFinished = new QPushButton( tr( "Clear finished" ), body );
    for( QPushButton *b : { m_startQueue, m_pauseQueue, m_cancelAll, m_clearFinished } ) queueButtons->addWidget( b );
    queueButtons->addStretch( 1 );
    layout->addLayout( queueButtons );

    setWidget( body );

    /* Remembered choices. */
    {
        auto store = automation_settings::openAppSettings();
        const int preset = store->value( QStringLiteral("batchQueue/preset"), 0 ).toInt();
        m_preset->setCurrentIndex( ( preset >= 0 && preset < list.size() && ( list.at( preset ).format == QLatin1String("cdng") || renderedAllowed ) ) ? preset : 0 );
        m_destination->setText( store->value( QStringLiteral("batchQueue/destination") ).toString() );
        m_naming->setText( store->value( QStringLiteral("batchQueue/naming"), QStringLiteral("{clip}") ).toString() );
        m_gpu->setChecked( store->value( QStringLiteral("batchQueue/gpuExport"), false ).toBool() );
    }

    connect( browse, &QToolButton::clicked, this, &BatchPanel::browseDestination );
    connect( m_preset, qOverload<int>( &QComboBox::currentIndexChanged ), this, &BatchPanel::saveChoices );
    connect( m_destination, &QLineEdit::editingFinished, this, &BatchPanel::saveChoices );
    connect( m_naming, &QLineEdit::editingFinished, this, &BatchPanel::saveChoices );

    connect( m_add, &QPushButton::clicked, this, &BatchPanel::addSelectedClipsRequested );
    connect( m_remove, &QPushButton::clicked, this, [this]() { m_manager->removeJob( currentJobId() ); } );
    connect( m_up, &QPushButton::clicked, this, [this]() { m_manager->moveJob( currentJobId(), -1 ); } );
    connect( m_down, &QPushButton::clicked, this, [this]() { m_manager->moveJob( currentJobId(), +1 ); } );
    connect( m_pauseResume, &QPushButton::clicked, this, [this]() {
        const QString id = currentJobId();
        const QueuedJob *q = m_manager->store().find( id );
        if( !q ) return;
        if( q->state == QueuedJobState::Paused ) m_manager->resumeJob( id );
        else m_manager->pauseJob( id );
    } );
    connect( m_cancel, &QPushButton::clicked, this, [this]() { m_manager->cancelJob( currentJobId() ); } );
    connect( m_retry, &QPushButton::clicked, this, [this]() { m_manager->retryJob( currentJobId() ); } );
    connect( m_startQueue, &QPushButton::clicked, m_manager, &BatchManager::startQueue );
    connect( m_pauseQueue, &QPushButton::clicked, m_manager, &BatchManager::pauseQueue );
    connect( m_cancelAll, &QPushButton::clicked, m_manager, &BatchManager::cancelAll );
    connect( m_clearFinished, &QPushButton::clicked, m_manager, &BatchManager::clearFinished );
    connect( m_tree, &QTreeWidget::itemSelectionChanged, this, &BatchPanel::updateButtons );
    connect( m_gpu, &QCheckBox::toggled, this, &BatchPanel::saveChoices );
    connect( m_verifyGpu, &QPushButton::clicked, this, &BatchPanel::verifyGpuExport );
    connect( m_manager, &BatchManager::gpuProofChanged, this, &BatchPanel::updateGpuGate );
    connect( m_manager, &BatchManager::gpuProofChanged, this, &BatchPanel::updateButtons );
    connect( m_manager, &BatchManager::gpuProofStatus, m_gpuStatus, &QLabel::setText );
    connect( m_manager, &BatchManager::gpuCompareDelta, this, &BatchPanel::showGpuCompareDelta );
    connect( m_manager, &BatchManager::queueChanged, this, [this]() {
        updateGpuGate();
        m_manager->refreshGpuGateAsync( false );
    } );

    connect( m_manager, &BatchManager::queueChanged, this, &BatchPanel::rebuildRows );
    connect( m_manager, &BatchManager::jobChanged, this, [this]( const QString &id ) {
        updateRow( id );
        updateOverall();
        updateButtons();
    } );

    rebuildRows();
    updateGpuGate();
    m_manager->refreshGpuGateAsync( false );
}

void BatchPanel::showEvent( QShowEvent *event )
{
    QDockWidget::showEvent( event );
    m_manager->refreshGpuGateAsync( false );
}

bool BatchPanel::gpuExportChecked() const
{
    return m_gpu->isEnabled() && m_gpu->isChecked() && m_manager->cachedGpuGateSnapshot().allowed;
}

void BatchPanel::updateGpuGate()
{
    const bool verifying = m_manager->gpuVerificationRunning();
    const bool cancelling = m_manager->gpuVerificationCancelling();
    m_verifyGpu->setEnabled( !cancelling );
    m_verifyGpu->setText( cancelling ? tr( "Cancelling..." )
                                     : ( verifying ? tr( "Cancel compare" ) : tr( "Compare GPU and CPU export" ) ) );
    if( verifying )
    {
        /* Keep UI strictly non-blocking while the compare runs; gpuProofStatus() drives m_gpuStatus. */
        m_gpu->setEnabled( false );
        return;
    }
    /* Read ONLY the off-thread cached gate snapshot: zero binary hashing, disk reads, or nvidia-smi
     * calls ever execute on the GUI thread during gpuProofChanged / queueChanged / verifyGpuExport. */
    const BatchManager::GpuGateSnapshot snap = m_manager->cachedGpuGateSnapshot();
    const bool allowed = snap.allowed;
    m_gpu->setEnabled( allowed );
    m_gpu->setToolTip( allowed ? tr( "Dual ISO reconstruction runs on the GPU (validated byte-identical by the developers). "
                                     "Use Compare to check this machine." )
                               : tr( "Unavailable: %1" ).arg( snap.reason ) );
    /* adversary 6e788946 A1: the latest compare's final status (identical, DELTA, inconclusive or cancelled, with any
     * report-save warning) stays visible after the compare ends; it never changes the option. */
    const QString lastCompare = m_manager->lastGpuCompareStatus();
    if( !lastCompare.isEmpty() )
    {
        m_gpuStatus->setText( lastCompare );
        return;
    }
    m_gpuStatus->setText( allowed ? tr( "GPU export available." ) : tr( "GPU export unavailable: %1." ).arg( snap.reason ) );
}

void BatchPanel::verifyGpuExport()
{
    if( m_manager->gpuVerificationRunning() )
    {
        m_manager->cancelGpuVerification();
        return;
    }
    QString error;
    if( !m_manager->verifyGpuExport( currentJobId(), &error ) )
        QMessageBox::information( this, tr( "Compare GPU and CPU export" ), error );
    updateGpuGate();
}

void BatchPanel::showGpuCompareDelta( const QString &defectReport, const QString &reportPath )
{
    /* open(), not exec(): the manager is still finishing the compare when it emits this, so no nested loop. */
    QMessageBox *box = new QMessageBox( QMessageBox::Warning, tr( "GPU and CPU exports differ" ), QString(),
                                        QMessageBox::Ok, this );
    box->setAttribute( Qt::WA_DeleteOnClose );
    box->setText( tr( "The GPU export differs from the CPU export. Please raise a defect with this report." ) );
    box->setInformativeText( defectReport
                             + ( reportPath.isEmpty()
                                     ? tr( "\nThe report could not be saved." )
                                     : tr( "\nReport saved to %1" ).arg( QDir::toNativeSeparators( reportPath ) ) ) );
    box->setTextInteractionFlags( Qt::TextSelectableByMouse );
    box->open();
}

bool BatchPanel::jobTemplate( BatchJob *job, QString *error ) const
{
    const QList<Preset> list = presets();
    const int index = m_preset->currentIndex();
    if( index < 0 || index >= list.size() )
    {
        if( error ) *error = tr( "Choose a preset." );
        return false;
    }
    const QString destination = m_destination->text().trimmed();
    if( destination.isEmpty() )
    {
        if( error ) *error = tr( "Choose a destination folder first." );
        return false;
    }
    const Preset &p = list.at( index );
    *job = BatchJob();
    job->outputPath = destination;
    job->exportFormat = p.format;
    job->cdngCodec = p.cdngCodec;
    job->renderedCodec = p.renderedCodec;
    job->renderedContainer = p.renderedContainer;
    job->namingRule = m_naming->text().trimmed().isEmpty() ? QStringLiteral("{clip}") : m_naming->text().trimmed();
    return true;
}

QString BatchPanel::currentJobId() const
{
    const QList<QTreeWidgetItem *> selected = m_tree->selectedItems();
    return selected.isEmpty() ? QString() : selected.first()->data( ColClip, Qt::UserRole ).toString();
}

void BatchPanel::rebuildRows()
{
    const QString keep = currentJobId();
    m_tree->clear();
    m_rows.clear();
    for( const QueuedJob &q : m_manager->store().jobs() )
    {
        QTreeWidgetItem *item = new QTreeWidgetItem( m_tree );
        item->setData( ColClip, Qt::UserRole, q.job.id );
        QStringList names;
        for( const BatchJobClip &clip : q.job.clips ) names << QFileInfo( clip.path ).completeBaseName();
        item->setText( ColClip, names.join( QStringLiteral(", ") ) );
        item->setToolTip( ColClip, q.job.clips.isEmpty() ? QString() : q.job.clips.first().path );
        item->setText( ColFormat, q.gpuExport ? tr( "%1 (GPU)" ).arg( formatLabel( q.job ) ) : formatLabel( q.job ) );
        QProgressBar *bar = new QProgressBar( m_tree );
        bar->setRange( 0, 1000 );
        bar->setTextVisible( true );
        m_tree->setItemWidget( item, ColProgress, bar );
        m_rows.insert( q.job.id, item );
        updateRow( q.job.id );
        if( q.job.id == keep ) item->setSelected( true );
    }
    updateOverall();
    updateButtons();
}

void BatchPanel::updateRow( const QString &id )
{
    QTreeWidgetItem *item = m_rows.value( id );
    const QueuedJob *q = m_manager->store().find( id );
    if( !item || !q ) return;
    item->setText( ColState, BatchJobStore::stateName( q->state ) );
    const qint64 total = qMax( q->framesTotal, q->framesDone );
    const double fraction = BatchJobStore::frameFraction( *q ); /* r8 A3: -1 = unknown total, no percent */
    item->setText( ColFrames, fraction >= 0.0 && total > 0 ? QStringLiteral("%1/%2").arg( q->framesDone ).arg( total )
                                                           : QString::number( q->framesDone ) );
    item->setText( ColFps, q->state == QueuedJobState::Running && q->fps > 0.0 ? QString::number( q->fps, 'f', 1 ) : QString() );
    item->setText( ColEta, q->state == QueuedJobState::Running ? formatDuration( q->etaMs ) : QString() );
    item->setText( ColMessage, q->message );
    item->setToolTip( ColMessage, q->message );
    if( QProgressBar *bar = qobject_cast<QProgressBar *>( m_tree->itemWidget( item, ColProgress ) ) )
    {
        const int value = fraction < 0.0 ? 0 : static_cast<int>( 1000.0 * fraction );
        bar->setValue( value );
        bar->setFormat( fraction < 0.0 ? QString() : QStringLiteral("%1%").arg( value / 10 ) );
    }
}

void BatchPanel::updateOverall()
{
    const QList<QueuedJob> &jobs = m_manager->store().jobs();
    const double fraction = BatchJobStore::cumulativeFraction( jobs );
    m_overall->setValue( fraction < 0.0 ? 0 : static_cast<int>( fraction * 1000.0 ) );
    int done = 0, active = 0;
    for( const QueuedJob &q : jobs )
    {
        if( q.state == QueuedJobState::Done ) ++done;
        if( !BatchJobStore::isFinished( q.state ) ) ++active;
    }
    const qint64 eta = BatchJobStore::cumulativeEtaMs( jobs );
    const QString frames = fraction < 0.0
        ? tr( "%1 frames" ).arg( BatchJobStore::cumulativeFramesDone( jobs ) )
        : tr( "%1% - %2/%3 frames" ).arg( static_cast<int>( fraction * 100.0 ) )
              .arg( BatchJobStore::cumulativeFramesDone( jobs ) ).arg( BatchJobStore::cumulativeFramesTotal( jobs ) );
    m_overallLabel->setText( tr( "%1 - %2 of %3 jobs done%4" )
                             .arg( frames ).arg( done ).arg( jobs.size() )
                             .arg( eta >= 0 ? tr( " - ETA %1" ).arg( formatDuration( eta ) ) : QString() ) );
    Q_UNUSED( active );
}

void BatchPanel::updateButtons()
{
    const QueuedJob *q = m_manager->store().find( currentJobId() );
    const bool running = q && q->state == QueuedJobState::Running;
    m_remove->setEnabled( q && !running );
    m_up->setEnabled( q );
    m_down->setEnabled( q );
    m_pauseResume->setEnabled( q && ( running || q->state == QueuedJobState::Queued || q->state == QueuedJobState::Paused ) );
    m_pauseResume->setText( q && q->state == QueuedJobState::Paused ? tr( "Resume" ) : tr( "Pause" ) );
    m_cancel->setEnabled( q && !BatchJobStore::isFinished( q->state ) );
    m_retry->setEnabled( q && ( q->state == QueuedJobState::Failed || q->state == QueuedJobState::Cancelled ) );
    m_startQueue->setEnabled( !m_manager->queueRunning() && !m_manager->gpuVerificationRunning() );
    m_pauseQueue->setEnabled( m_manager->queueRunning() );
}

void BatchPanel::browseDestination()
{
    const QString dir = QFileDialog::getExistingDirectory( this, tr( "Batch destination folder" ), m_destination->text() );
    if( dir.isEmpty() ) return;
    m_destination->setText( dir );
    saveChoices();
}

void BatchPanel::saveChoices()
{
    auto store = automation_settings::openAppSettings();
    store->setValue( QStringLiteral("batchQueue/preset"), m_preset->currentIndex() );
    store->setValue( QStringLiteral("batchQueue/destination"), m_destination->text().trimmed() );
    store->setValue( QStringLiteral("batchQueue/naming"), m_naming->text().trimmed() );
    store->setValue( QStringLiteral("batchQueue/gpuExport"), m_gpu->isChecked() );
}

QStringList BatchPanel::droppedClipPaths( const QMimeData *mime )
{
    QStringList paths;
    if( !mime || !mime->hasUrls() ) return paths;
    for( const QUrl &url : mime->urls() )
    {
        const QFileInfo info( url.toLocalFile() );
        if( info.isFile() && info.suffix().compare( QLatin1String("mlv"), Qt::CaseInsensitive ) == 0 )
            paths << info.absoluteFilePath();
    }
    return paths;
}

void BatchPanel::dragEnterEvent( QDragEnterEvent *event )
{
    if( !droppedClipPaths( event->mimeData() ).isEmpty() ) event->acceptProposedAction();
    else event->ignore();
}

void BatchPanel::dropEvent( QDropEvent *event )
{
    const QStringList paths = droppedClipPaths( event->mimeData() );
    if( paths.isEmpty() )
    {
        event->ignore();
        return;
    }
    event->acceptProposedAction();
    emit clipFilesDropped( paths );
}
