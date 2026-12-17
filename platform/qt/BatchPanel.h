#ifndef BATCHPANEL_H
#define BATCHPANEL_H

/* IN-APP-BATCH-QUEUE-1: the dockable Batch panel (Phase 1).
 *
 * A view on BatchManager: one row per job with its own progress bar, frames, fps and ETA, and an overall
 * bar weighted by frames, so a 2,000-frame clip moves it more than a 50-frame one. Clips come from the
 * session (Add selected clips, handled by MainWindow, which owns the receipts) or by dropping clip files
 * on the panel. A preset sets format and codec; destination and naming apply to the jobs added next. */

#include "../../src/batch/BatchTypes.h"

#include <QDockWidget>
#include <QHash>
#include <QString>
#include <QStringList>

class BatchManager;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QMimeData;
class QProgressBar;
class QPushButton;
class QShowEvent;
class QTreeWidget;
class QTreeWidgetItem;

class BatchPanel : public QDockWidget
{
    Q_OBJECT
public:
    explicit BatchPanel( BatchManager *manager, QWidget *parent = nullptr );

    /* A job carrying the current preset, destination and naming rule, without clips or id.
     * False with *error when no destination is set. */
    bool jobTemplate( BatchJob *job, QString *error ) const;
    /* "Use GPU" is ticked and available (the dev proof is recorded and this machine's CUDA backend is usable). */
    bool gpuExportChecked() const;

    static QString formatDuration( qint64 ms );

signals:
    void addSelectedClipsRequested();
    void clipFilesDropped( const QStringList &paths );

protected:
    void dragEnterEvent( QDragEnterEvent *event ) override;
    void dropEvent( QDropEvent *event ) override;
    void showEvent( QShowEvent *event ) override;

private slots:
    void rebuildRows();
    void updateRow( const QString &id );
    void updateOverall();
    void updateButtons();
    void browseDestination();
    void saveChoices();
    void updateGpuGate();
    void verifyGpuExport();
    /* A compare found a delta: show the defect report (selectable text) and ask the user to raise a defect. */
    void showGpuCompareDelta( const QString &defectReport, const QString &reportPath );

private:
    struct Preset
    {
        QString label;
        QString format;
        QString cdngCodec;
        QString renderedCodec;
        QString renderedContainer;
    };
    static QList<Preset> presets();

    QString currentJobId() const;
    static QStringList droppedClipPaths( const QMimeData *mime );

    BatchManager *m_manager;
    QComboBox *m_preset;
    QLineEdit *m_destination;
    QLineEdit *m_naming;
    QTreeWidget *m_tree;
    QProgressBar *m_overall;
    QLabel *m_overallLabel;
    QPushButton *m_add;
    QPushButton *m_remove;
    QPushButton *m_up;
    QPushButton *m_down;
    QPushButton *m_pauseResume;
    QPushButton *m_cancel;
    QPushButton *m_retry;
    QPushButton *m_startQueue;
    QPushButton *m_pauseQueue;
    QPushButton *m_cancelAll;
    QPushButton *m_clearFinished;
    QCheckBox *m_gpu;
    QPushButton *m_verifyGpu;
    QLabel *m_gpuStatus;
    QHash<QString, QTreeWidgetItem *> m_rows;
};

#endif // BATCHPANEL_H
