/*!
 * \file SingleFrameExportDialog.h
 * \author masc4ii, bouncyball
 * \copyright 2018
 * \brief A class for exporting single frames
 */

#ifndef SINGLEFRAMEEXPORTDIALOG_H
#define SINGLEFRAMEEXPORTDIALOG_H

#include <QDialog>
#include "SingleFrameExportRunner.h"
#include "ClipLifecycleBarrier.h"
#include "../../src/mlv_include.h"

class QCloseEvent;

namespace Ui {
class SingleFrameExportDialog;
}

class SingleFrameExportDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SingleFrameExportDialog(QWidget *parent, mlvObject_t *pMlvObject, ClipLifecycleBarrier &clipBarrier, QString fileName, int frameNr, double stretchX, double stretchY);
    ~SingleFrameExportDialog();

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void on_pushButtonCancel_clicked();
    void on_pushButtonOk_clicked();
    void onExportFinished(const SingleFrameExportResult &result);

private:
    void setExportBusy(bool busy);
    bool startOnClip(std::function<SingleFrameExportResult()> work);
    void exportViaQt( void );
    void exportDng( void );

    Ui::SingleFrameExportDialog *ui;
    SingleFrameExportRunner m_runner;
    mlvObject_t *m_pMlvObject;
    ClipLifecycleBarrier &m_clipBarrier;
    const uint64_t m_clipGeneration;
    QString m_fileName;
    QString m_lastPath;
    int m_frameNr;
    double m_stretchX;
    double m_stretchY;
};

#endif // SINGLEFRAMEEXPORTDIALOG_H
