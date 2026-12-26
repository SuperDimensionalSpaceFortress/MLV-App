#ifndef CUPDATERDIALOG_H
#define CUPDATERDIALOG_H

#include "../Updater.h"
#include <QDialog>
#include <QTimer>

namespace Ui {
	class CUpdaterDialog;
}

class CUpdaterDialog : public QDialog
{
public:
	explicit CUpdaterDialog(QWidget *parent, const QString& githubRepoAddress, const QString& versionString, bool silentCheck = false);
	~CUpdaterDialog();

    // Call before exec(): the dialog shows this update and makes no request of its own.
    void setFinishedResult( const Updater::ChangeLog &found, const QString &downloadUrl );
    // Read after exec(): false when the check failed or the dialog was closed before its answer.
    bool checkSucceeded( void ) const { return _updater.checkSucceeded(); }
    // Read after exec(): the day of that answer; invalid for a result that was handed over.
    QDate answeredOn( void ) const { return _updater.answeredOn(); }

private slots:
    void checkUpdate( void );
    void onUpdateCheckFinished( bool available, bool success );

private:
	Ui::CUpdaterDialog *ui;
    void applyUpdate();

    const bool _silent;
    bool _cancelled = false;
	QString _latestUpdateUrl;
    Updater _updater;
};

#endif // CUPDATERDIALOG_H
