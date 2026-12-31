/****************************************************************************
**
** Copyright (C) 2009 Nokia Corporation and/or its subsidiary(-ies).
** All rights reserved.
** Contact: Nokia Corporation (qt-info@nokia.com)
**
** This file is part of the examples of the Qt Toolkit.
**
** $QT_BEGIN_LICENSE:LGPL$
** Commercial Usage
** Licensees holding valid Qt Commercial licenses may use this file in
** accordance with the Qt Commercial License Agreement provided with the
** Software or, alternatively, in accordance with the terms contained in
** a written agreement between you and Nokia.
**
** GNU Lesser General Public License Usage
** Alternatively, this file may be used under the terms of the GNU Lesser
** General Public License version 2.1 as published by the Free Software
** Foundation and appearing in the file LICENSE.LGPL included in the
** packaging of this file.  Please review the following information to
** ensure the GNU Lesser General Public License version 2.1 requirements
** will be met: http://www.gnu.org/licenses/old-licenses/lgpl-2.1.html.
**
** In addition, as a special exception, Nokia gives you certain additional
** rights.  These rights are described in the Nokia Qt LGPL Exception
** version 1.1, included in the file LGPL_EXCEPTION.txt in this package.
**
** GNU General Public License Usage
** Alternatively, this file may be used under the terms of the GNU
** General Public License version 3.0 as published by the Free Software
** Foundation and appearing in the file LICENSE.GPL included in the
** packaging of this file.  Please review the following information to
** ensure the GNU General Public License version 3.0 requirements will be
** met: http://www.gnu.org/copyleft/gpl.html.
**
** If you have questions regarding the use of this file, please contact
** Nokia at qt-info@nokia.com.
** $QT_END_LICENSE$
**
****************************************************************************/

#ifndef DOWNLOADMANAGER_H
#define DOWNLOADMANAGER_H

#include <QObject>
#include <QCoreApplication>
#include <QDate>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QList>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QPointer>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <functional>
#include <utility>

class DownloadManager : public QObject
{
    Q_OBJECT
    // Not owned when injected externally (tests supply a fake manager); when
    // nullptr is passed to the constructor, an internal one is created and
    // parented to `this` so it is destroyed automatically.
    QNetworkAccessManager *manager;
    bool m_ownsManager;
    QList<QNetworkReply *> currentDownloads;
    bool m_downloadSucess;
    // Sticky failure flag for the current "operation" (the run of requests
    // between idle points): once any request in the operation fails, a
    // later request finishing successfully must not flip the aggregate
    // result back to success.
    bool m_operationFailed;
    // Every request of the operation has ended and its result is still to be sent: see downloadsFinished. This is the
    // number of the queued call that sends it, or 0 when no result waits.
    quint64 m_waitingResult = 0;
    quint64 m_lastResult = 0;
    void sendResultOnNextTurn();
    const bool m_keepInMemory;
    QString m_folder;
    QByteArray m_body;
    QDate m_bodyDay;
    std::function<QDate()> m_today = []() { return QDate::currentDate(); };
    std::function<qint64()> m_now;
    std::function<void(int, std::function<void()>)> m_later;
    // For each running request that is kept in memory: when it last gave a
    // sign of life. Empty for file downloads.
    QHash<QNetworkReply *, qint64> m_lastSign;
    bool idleLimitOver(QNetworkReply *reply, qint64 now) const;
    bool signOfLife(QNetworkReply *reply);
    void endWhenIdle(const QPointer<QNetworkReply> &reply);

public:
    // externalManager: optional, not owned by DownloadManager -- purely for
    // deterministic tests with a fake QNetworkAccessManager subclass.
    // Passing nullptr (the default, matching the historic no-arg
    // constructor's behaviour) creates and owns one internally.
    // keepInMemory (the Updater): no file is written, and body() holds what
    // the last successful request received. Such a request fails after 30 s
    // without a byte or a redirect, also when its answer comes before the
    // timer does, over 8 MiB, and with any final HTTP status but 2xx.
    // Otherwise the download is the file saveFileName(url) in the folder of
    // setFolder(), or in CWD without one, with none of these limits, and body()
    // stays empty.
    explicit DownloadManager(QNetworkAccessManager *externalManager = nullptr, QObject *parent = nullptr, bool keepInMemory = false);
    // The folder that downloaded files are saved in, kept as an absolute path. Empty (the default) means CWD at the
    // time of saving. With a folder, a redirect to an address with another file name fails.
    void setFolder(const QString &folder);
    // Runs a callback once on the event loop after that many milliseconds.
    using Later = std::function<void(int ms, std::function<void()> wake)>;
    // For tests: the clock (in milliseconds) and the timer of the 30 s limit.
    // An empty one is refused.
    void setIdleClock(std::function<qint64()> now, Later later);
    // For tests: the clock that bodyDay() is taken from. An empty one is refused.
    void setToday(std::function<QDate()> today) { if (today) m_today = std::move(today); }
    void doDownload(const QUrl &url);
    QByteArray body() const { return m_body; }
    // The day on which the request that body() is from ended, however long the result waits after that.
    QDate bodyDay() const { return m_bodyDay; }
    QString saveFileName(const QUrl &url);
    bool saveToDisk(const QString &filename, QIODevice *data);
    // True once the operation's result has been sent, or when there is none.
    bool isDownloadReady();
    // All requests have ended and downloadsFinished(downloadSuccess()) is still to be sent.
    bool resultWaits() const { return m_waitingResult != 0; }
    bool downloadSuccess();
    // Aborts all currently-tracked requests for the active operation. Active
    // replies are snapshotted and removed from tracking BEFORE abort() is
    // called on each snapshot copy, because QNetworkReply::abort() can
    // synchronously re-emit finished() through the manager; downloadFinished()
    // ignores replies no longer present in the tracking list, so this
    // ordering prevents a reentrant abort-triggered finish from being
    // double-processed. Marks the operation failed and emits
    // downloadsFinished(false) exactly once, also when all requests had ended
    // and only the result was still to be sent.
    void abortDownloads();

signals:
    // Emitted exactly once per operation (the run of requests between idle
    // points) when the manager becomes idle again -- i.e. all currently
    // tracked requests for that operation have finished, whether by success,
    // failure, or abort. `success` is false if ANY request in the operation
    // failed or was aborted.
    // STARTUP-UPDATE-CHECK-CRASH-1: except from abortDownloads(), it comes on a
    // fresh turn of the event loop and never inside
    // QNetworkAccessManager::finished. Qt reads the reply once more after that
    // signal, and a receiver may run an event loop of its own or delete this
    // object, which can delete the reply. A request made before the result is
    // sent joins the operation.
    void downloadsFinished(bool success);

public slots:
    void execute();
    void downloadFinished(QNetworkReply *reply);
};

#endif // DOWNLOADMANAGER_H
