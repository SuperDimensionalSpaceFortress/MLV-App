#include "BatchPanel.h"

#include "AutomationSettings.h"
#include "BatchManager.h"
#include "BatchPreflight.h"
#include "BatchWatchFolder.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QMessageBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QSpinBox>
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

    /* Watch folder (IN-APP-BATCH-ORCHESTRATOR-PARITY-1, the orchestrator's input folder): a clip that lands
     * there is queued once its files stop growing and open cleanly, with the preset and destination above. */
    QHBoxLayout *watchRow = new QHBoxLayout();
    QCheckBox *watchOn = new QCheckBox( tr( "Watch folder" ), body );
    QLineEdit *watchPath = new QLineEdit( body );
    watchPath->setPlaceholderText( tr( "New clips here are queued automatically" ) );
    QToolButton *watchBrowse = new QToolButton( body );
    watchBrowse->setText( QStringLiteral("...") );
    watchRow->addWidget( watchOn );
    watchRow->addWidget( watchPath, 1 );
    watchRow->addWidget( watchBrowse );
    QCheckBox *route = new QCheckBox( tr( "Move finished clips to Processed / Review / Failed" ), body );
    route->setToolTip( tr( "After export, a clip from the watch folder moves into a subfolder of it by outcome. Moves "
                           "never overwrite, and one cut short by a crash is finished or undone at the next start." ) );
    route->setChecked( automation_settings::openAppSettings()->value( QStringLiteral("batchQueue/routeSources"), false ).toBool() );
    connect( route, &QCheckBox::toggled, this, []( bool on ) {
        automation_settings::openAppSettings()->setValue( QStringLiteral("batchQueue/routeSources"), on );
    } );
    watchRow->addWidget( route );
    layout->addLayout( watchRow );
    if( !m_manager->routeRepairSummary().isEmpty() )
    {
        QLabel *repair = new QLabel( m_manager->routeRepairSummary(), body );
        repair->setWordWrap( true );
        layout->addWidget( repair );
    }
    m_watch = new BatchWatchFolder( this );
    {
        auto store = automation_settings::openAppSettings();
        watchPath->setText( store->value( QStringLiteral("batchQueue/watchFolder") ).toString() );
        watchOn->setChecked( store->value( QStringLiteral("batchQueue/watchEnabled"), false ).toBool() && !watchPath->text().isEmpty() );
    }
    auto applyWatch = [this, watchOn, watchPath]() {
        auto store = automation_settings::openAppSettings();
        store->setValue( QStringLiteral("batchQueue/watchFolder"), watchPath->text() );
        store->setValue( QStringLiteral("batchQueue/watchEnabled"), watchOn->isChecked() );
        QSet<QString> keys;
        for( const QueuedJob &q : m_manager->store().jobs() )
            for( const BatchJobClip &clip : q.job.clips ) keys.insert( BatchWatchRules::clipKey( QFileInfo( clip.path ).completeBaseName() ) );
        m_watch->setQueuedKeys( keys );
        m_watch->setFolder( watchPath->text() );
        m_watch->setEnabled( watchOn->isChecked() && !watchPath->text().isEmpty() );
    };
    connect( watchOn, &QCheckBox::toggled, this, applyWatch );
    connect( watchPath, &QLineEdit::editingFinished, this, applyWatch );
    connect( watchBrowse, &QToolButton::clicked, this, [this, watchPath, applyWatch]() {
        const QString dir = QFileDialog::getExistingDirectory( this, tr( "Watch folder" ), watchPath->text() );
        if( dir.isEmpty() ) return;
        watchPath->setText( QDir::toNativeSeparators( dir ) );
        applyWatch();
    } );
    connect( m_watch, &BatchWatchFolder::clipsReady, this, [this]( const QList<BatchClipFileSet> &clips ) {
        QStringList paths;
        for( const BatchClipFileSet &clip : clips ) paths << clip.mainPath;
        if( !paths.isEmpty() ) emit clipFilesDropped( paths );
    } );
    applyWatch();

    /* GPU export (IN-APP-BATCH-GPU-EXPORT-GATE-1): locked until verified bit-exact on this machine. */
    QHBoxLayout *gpuRow = new QHBoxLayout();
    m_gpu = new QCheckBox( tr( "Use GPU for Dual ISO (CUDA)" ), body );
    m_verifyGpu = new QPushButton( tr( "Verify GPU export" ), body );
    m_verifyGpu->setToolTip( tr( "Exports the selected CinemaDNG job once on the CPU and once on the GPU, in a scratch "
                                 "folder under its destination, and compares every file byte for byte. The GPU option "
                                 "unlocks only if they are identical, and only for this MLV App build, CUDA backend, "
                                 "GPU and driver." ) );
    m_gpuStatus = new QLabel( body );
    m_gpuStatus->setWordWrap( true );
    gpuRow->addWidget( m_gpu );
    gpuRow->addWidget( m_verifyGpu );
    gpuRow->addWidget( m_gpuStatus, 1 );
    layout->addLayout( gpuRow );

    /* CDNG-LOOK-ASSIST-SIDECAR-1: the Look Assist look beside each CinemaDNG folder (job "lookSidecar"). */
    m_lookSidecar = new QCheckBox( tr( "Include Look Assist look (sidecar)" ), body );
    m_lookSidecar->setToolTip( tr( "CinemaDNG jobs only. Writes each clip's Look Assist look as a .cube LUT and a notes "
                                   "file beside its DNG folder, as a starting point in Resolve or another NLE. The DNG "
                                   "frames stay raw and byte-identical." ) );
    layout->addWidget( m_lookSidecar );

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

    /* Parallel jobs (IN-APP-BATCH-ORCHESTRATOR-PARITY-1): how many run at once follows CPU load and heat. */
    QHBoxLayout *resources = new QHBoxLayout();
    m_maxWorkers = new QSpinBox( body );
    m_maxWorkers->setRange( 1, 64 );
    m_maxWorkers->setValue( m_manager->scheduler().maxWorkers );
    m_maxWorkers->setToolTip( tr( "The most exports that run at once. More start only while the CPU is below the target "
                                  "and the CPU is not slowing down from heat." ) );
    m_cpuTarget = new QSpinBox( body );
    m_cpuTarget->setRange( 20, 100 );
    m_cpuTarget->setSuffix( QStringLiteral(" %") );
    m_cpuTarget->setValue( m_manager->scheduler().targetPercent );
    m_cpuTarget->setToolTip( tr( "Another export starts while CPU use stays more than 10 points below this. Exports run "
                                 "at below-normal priority, so the computer stays responsive even near 100 %." ) );
    m_resources = new QLabel( body );
    resources->addWidget( new QLabel( tr( "Parallel jobs up to" ), body ) );
    resources->addWidget( m_maxWorkers );
    resources->addWidget( new QLabel( tr( "CPU target" ), body ) );
    resources->addWidget( m_cpuTarget );
    resources->addWidget( m_resources, 1 );
    layout->addLayout( resources );

    QHBoxLayout *queueButtons = new QHBoxLayout();
    m_startQueue = new QPushButton( tr( "Start queue" ), body );
    m_pauseQueue = new QPushButton( tr( "Pause queue" ), body );
    m_cancelAll = new QPushButton( tr( "Cancel all" ), body );
    m_clearFinished = new QPushButton( tr( "Clear finished" ), body );
    for( QPushButton *b : { m_startQueue, m_pauseQueue, m_cancelAll, m_clearFinished } ) queueButtons->addWidget( b );
    /* Orchestrator parity: automatic retries (resuming from the frames on disk) and the run report. */
    QSpinBox *retries = new QSpinBox( body );
    retries->setRange( 0, 10 );
    retries->setValue( m_manager->maxRetries() );
    retries->setToolTip( tr( "How many times a failed or stalled export is restarted by itself. CinemaDNG picks up from "
                             "the frames already written. Setup failures (bad settings, missing DLLs) are never retried." ) );
    connect( retries, qOverload<int>( &QSpinBox::valueChanged ), m_manager, &BatchManager::setMaxRetries );
    QPushButton *openReport = new QPushButton( tr( "Open last report" ), body );
    openReport->setToolTip( tr( "Each time the queue finishes, a run report (Markdown, CSV and JSON) is saved." ) );
    openReport->setEnabled( false );
    connect( openReport, &QPushButton::clicked, this, [this]() {
        QDesktopServices::openUrl( QUrl::fromLocalFile( m_manager->lastReportPath() ) );
    } );
    connect( m_manager, &BatchManager::runReportWritten, openReport, [openReport]() { openReport->setEnabled( true ); } );
    queueButtons->addWidget( new QLabel( tr( "Retries" ), body ) );
    queueButtons->addWidget( retries );
    queueButtons->addWidget( openReport );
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
    connect( m_startQueue, &QPushButton::clicked, this, &BatchPanel::startQueueChecked );
    connect( m_pauseQueue, &QPushButton::clicked, m_manager, &BatchManager::pauseQueue );
    connect( m_cancelAll, &QPushButton::clicked, m_manager, &BatchManager::cancelAll );
    connect( m_clearFinished, &QPushButton::clicked, m_manager, &BatchManager::clearFinished );
    connect( m_tree, &QTreeWidget::itemSelectionChanged, this, &BatchPanel::updateButtons );
    connect( m_gpu, &QCheckBox::toggled, this, &BatchPanel::saveChoices );
    connect( m_lookSidecar, &QCheckBox::toggled, this, &BatchPanel::saveChoices );
    connect( m_verifyGpu, &QPushButton::clicked, this, &BatchPanel::verifyGpuExport );
    connect( m_manager, &BatchManager::gpuProofChanged, this, &BatchPanel::updateGpuGate );
    connect( m_manager, &BatchManager::gpuProofStatus, m_gpuStatus, &QLabel::setText );
    connect( m_manager, &BatchManager::queueChanged, this, &BatchPanel::updateGpuGate );
    connect( m_maxWorkers, qOverload<int>( &QSpinBox::valueChanged ), m_manager, &BatchManager::setMaxWorkers );
    connect( m_cpuTarget, qOverload<int>( &QSpinBox::valueChanged ), m_manager, &BatchManager::setCpuTargetPercent );
    connect( m_manager, &BatchManager::resourcesChanged, this, &BatchPanel::updateResources );
    connect( m_manager, &BatchManager::jobChanged, this, &BatchPanel::updateResources );

    connect( m_manager, &BatchManager::queueChanged, this, &BatchPanel::rebuildRows );
    connect( m_manager, &BatchManager::jobChanged, this, [this]( const QString &id ) {
        updateRow( id );
        updateOverall();
        updateButtons();
    } );

    {
        auto store = automation_settings::openAppSettings();
        /* Read both before setting either: each toggle saves every choice. */
        const bool gpuExport = store->value( QStringLiteral("batchQueue/gpuExport"), false ).toBool();
        const bool lookSidecar = store->value( QStringLiteral("batchQueue/lookSidecar"), false ).toBool();
        m_lookSidecar->blockSignals( true );
        m_lookSidecar->setChecked( lookSidecar );
        m_lookSidecar->blockSignals( false );
        m_gpu->setChecked( gpuExport );
    }

    rebuildRows();
    updateGpuGate();
}

void BatchPanel::updateResources()
{
    const BatchCpuScheduler &s = m_manager->scheduler();
    int running = 0;
    for( const QueuedJob &q : m_manager->store().jobs() )
        if( q.state == QueuedJobState::Running ) ++running;
    QString text = tr( "%1 running" ).arg( running );
    if( m_manager->lastCpuPercent() >= 0.0 ) text += tr( " - CPU %1 %" ).arg( m_manager->lastCpuPercent(), 0, 'f', 0 );
    if( m_manager->lastPerformancePercent() >= 0.0 ) text += tr( " - speed %1 %" ).arg( m_manager->lastPerformancePercent(), 0, 'f', 0 );
    if( s.throttling() )
        text += tr( " - CPU slowing from heat: at most %1 job(s) until it recovers" ).arg( s.thermalCap() );
    m_resources->setText( text );
}

bool BatchPanel::gpuExportChecked() const
{
    return m_gpu->isEnabled() && m_gpu->isChecked() && m_manager->gpuExportAllowed();
}

void BatchPanel::updateGpuGate()
{
    QString why;
    const bool allowed = m_manager->gpuExportAllowed( &why );
    const bool verifying = m_manager->gpuVerificationRunning();
    m_gpu->setEnabled( allowed && !verifying );
    m_gpu->setToolTip( allowed ? tr( "Dual ISO reconstruction runs on the GPU. Verified identical to the CPU export on this machine." )
                               : tr( "Locked: %1. Use Verify GPU export." ).arg( why ) );
    m_verifyGpu->setText( verifying ? tr( "Cancel verification" ) : tr( "Verify GPU export" ) );
    if( verifying ) return; /* the manager's status line is showing progress */
    GpuExportProof proof;
    if( allowed && m_manager->latestGpuProof( &proof ) )
        m_gpuStatus->setText( tr( "GPU verified %1: %2 files identical to the CPU export (%3 frames from the GPU)." )
                              .arg( proof.createdUtc.left( 10 ) ).arg( proof.filesCompared ).arg( proof.gpuFramesTotal() ) );
    else
        m_gpuStatus->setText( tr( "GPU locked: %1." ).arg( why ) );
}

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: preflight before Start (the orchestrator's PreflightValidator).
 * Blockers stop the start; warnings ask. The CDNG size guess is 1.2x the source clips (16-bit DNG
 * samples against the clip's packed 12/14-bit raw); other formats give no estimate. */
void BatchPanel::startQueueChecked()
{
    QList<batch_preflight::PreflightInput> inputs;
    for( const QueuedJob &queued : m_manager->store().jobs() )
    {
        if( queued.state != QueuedJobState::Queued ) continue;
        batch_preflight::PreflightInput input;
        input.job = queued.job;
        if( queued.job.exportFormat.compare( QLatin1String( "cdng" ), Qt::CaseInsensitive ) == 0 )
        {
            qint64 source = 0;
            for( const BatchJobClip &clip : queued.job.clips ) source += QFileInfo( clip.path ).size();
            input.estimatedBytes = source / 5 * 6;
        }
        inputs.append( input );
    }
    batch_preflight::PreflightOptions options;
    options.createMissingDirectories = true;
    const QList<batch_preflight::PreflightIssue> issues =
        batch_preflight::run( inputs, batch_preflight::realProbes(), options );
    if( !issues.isEmpty() )
    {
        QStringList lines;
        for( const batch_preflight::PreflightIssue &issue : issues )
            lines << ( issue.severity == batch_preflight::PreflightSeverity::Blocker ? tr( "Blocker: " ) : tr( "Warning: " ) ) + issue.message;
        if( batch_preflight::hasBlockers( issues ) )
        {
            QMessageBox::warning( this, tr( "Batch queue" ), tr( "The queue cannot start:\n\n" ) + lines.join( QStringLiteral( "\n" ) ) );
            return;
        }
        if( QMessageBox::question( this, tr( "Batch queue" ), lines.join( QStringLiteral( "\n" ) ) + tr( "\n\nStart anyway?" ) ) != QMessageBox::Yes )
            return;
    }
    m_manager->startQueue();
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
        QMessageBox::information( this, tr( "Verify GPU export" ), error );
    updateGpuGate();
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
    job->lookSidecar = m_lookSidecar->isChecked() && p.format == QLatin1String("cdng");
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
        item->setText( ColFormat, formatLabel( q.job ) );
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
    item->setText( ColFrames, total > 0 ? QStringLiteral("%1/%2").arg( q->framesDone ).arg( total ) : QString::number( q->framesDone ) );
    item->setText( ColFps, q->state == QueuedJobState::Running && q->fps > 0.0 ? QString::number( q->fps, 'f', 1 ) : QString() );
    item->setText( ColEta, q->state == QueuedJobState::Running ? formatDuration( q->etaMs ) : QString() );
    item->setText( ColMessage, q->message );
    item->setToolTip( ColMessage, q->message );
    if( QProgressBar *bar = qobject_cast<QProgressBar *>( m_tree->itemWidget( item, ColProgress ) ) )
    {
        const int value = q->state == QueuedJobState::Done ? 1000
                        : ( total > 0 ? static_cast<int>( 1000 * q->framesDone / total ) : 0 );
        bar->setValue( value );
        bar->setFormat( QStringLiteral("%1%").arg( value / 10 ) );
    }
}

void BatchPanel::updateOverall()
{
    const QList<QueuedJob> &jobs = m_manager->store().jobs();
    const double fraction = BatchJobStore::cumulativeFraction( jobs );
    m_overall->setValue( static_cast<int>( fraction * 1000.0 ) );
    int done = 0, active = 0;
    for( const QueuedJob &q : jobs )
    {
        if( q.state == QueuedJobState::Done ) ++done;
        if( !BatchJobStore::isFinished( q.state ) ) ++active;
    }
    const qint64 eta = BatchJobStore::cumulativeEtaMs( jobs );
    m_overallLabel->setText( tr( "%1% - %2/%3 frames - %4 of %5 jobs done%6" )
                             .arg( static_cast<int>( fraction * 100.0 ) )
                             .arg( BatchJobStore::cumulativeFramesDone( jobs ) )
                             .arg( BatchJobStore::cumulativeFramesTotal( jobs ) )
                             .arg( done ).arg( jobs.size() )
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
    m_startQueue->setEnabled( !m_manager->queueRunning() );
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
    store->setValue( QStringLiteral("batchQueue/lookSidecar"), m_lookSidecar->isChecked() );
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
