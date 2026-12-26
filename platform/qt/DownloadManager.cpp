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

#include "DownloadManager.h"
#include "AtomicFileReplace.h"
#include "FpmNameValidator.h"

#include <chrono>
#include <utility>

static constexpr int kInMemoryIdleMs = 30000;
static constexpr qint64 kInMemoryMaxBytes = 8 * 1024 * 1024;

DownloadManager::DownloadManager(QNetworkAccessManager *externalManager, QObject *parent, bool keepInMemory)
    : QObject(parent), m_keepInMemory(keepInMemory)
{
    if (externalManager) {
        manager = externalManager;
        m_ownsManager = false;
    } else {
        manager = new QNetworkAccessManager(this);
        m_ownsManager = true;
    }
    m_downloadSucess = false;
    m_operationFailed = false;
    m_now = []() {
        return static_cast<qint64>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    m_later = [this](int ms, std::function<void()> wake) { QTimer::singleShot(ms, this, std::move(wake)); };
    connect(manager, SIGNAL(finished(QNetworkReply*)),
            SLOT(downloadFinished(QNetworkReply*)));
}

void DownloadManager::doDownload(const QUrl &url)
{
    if (currentDownloads.isEmpty()) {
        // Idle -> starting a fresh operation: reset the sticky failure flag.
        m_operationFailed = false;
    }
    m_downloadSucess = false;
    QNetworkRequest request(url);

    QNetworkReply *reply = manager->get(request);

    currentDownloads.append(reply);
    if (m_keepInMemory) {
        // Not Qt's transfer timeout: a followed redirect stops that one, and it
        // starts again only with the first byte of the new answer.
        const auto lastSign = std::make_shared<qint64>(m_now());
        const auto sign = [this, lastSign]() { *lastSign = m_now(); };
        connect(reply, &QNetworkReply::redirected, this, sign);
        connect(reply, &QNetworkReply::metaDataChanged, this, sign);   // the header of the answer
        // What has arrived is counted, so the length need not be named. The
        // abort ends in downloadFinished() as a failed request.
        connect(reply, &QIODevice::readyRead, this, [reply, sign]() {
            sign();
            if (reply->bytesAvailable() > kInMemoryMaxBytes) reply->abort();
        });
        endWhenIdle(reply, lastSign);
    }

    if (reply->isFinished()) {
        // Edge case: the fake/real reply was already finished at the moment
        // we registered it (e.g. a synchronous fake in tests). Handle it now
        // rather than waiting for the manager's aggregate finished() signal.
        // downloadFinished() removes the reply from currentDownloads, so if
        // the manager's finished(reply) signal also fires later for the same
        // reply, its membership guard makes that a no-op -- no double
        // dispatch.
        downloadFinished(reply);
    }
}

void DownloadManager::setIdleClock(std::function<qint64()> now, Later later)
{
    if (!now || !later) return;
    m_now = std::move(now);
    m_later = std::move(later);
}

// Looks at the request when its limit would be over, and again after what is
// left when something has arrived since. So there is one timer at a time,
// however many pieces the answer comes in.
void DownloadManager::endWhenIdle(const QPointer<QNetworkReply> &reply, const std::shared_ptr<qint64> &lastSign)
{
    if (!reply || !currentDownloads.contains(reply.data())) return;
    const qint64 left = *lastSign + kInMemoryIdleMs - m_now();
    if (left <= 0) {
        reply->abort();
        return;
    }
    m_later(static_cast<int>(left), [this, reply, lastSign]() { endWhenIdle(reply, lastSign); });
}

void DownloadManager::abortDownloads()
{
    const QList<QNetworkReply *> snapshot = currentDownloads;
    if (snapshot.isEmpty()) {
        // Idle, or an operation already aborted/finished: nothing active to
        // tear down. Completion must emit exactly once per active operation,
        // so a repeated or idle abort() call is a silent no-op.
        return;
    }
    currentDownloads.clear();
    m_operationFailed = true;
    // Aggregate failure sticks even if an earlier reply in this operation
    // had already succeeded -- do not leave a stale success getter behind.
    m_downloadSucess = false;

    for (QNetworkReply *reply : snapshot) {
        reply->abort();
        reply->deleteLater();
    }

    emit downloadsFinished(false);
}

QString DownloadManager::saveFileName(const QUrl &url)
{
    return allowedDownloadBasenameForUrl(url);
}

bool DownloadManager::saveToDisk(const QString &filename, QIODevice *data)
{
    if (!writeAtomically(filename, data->readAll())) {
        fprintf(stderr, "Could not atomically save %s\n", qPrintable(filename));
        return false;
    }

    return true;
}

bool DownloadManager::isDownloadReady()
{
    return currentDownloads.empty();
}

bool DownloadManager::downloadSuccess()
{
    // Must agree with the downloadsFinished(bool) signal's aggregate: a
    // fail-first/succeed-last sequence within one operation is still an
    // overall failure, so this cannot simply reflect the last reply's
    // individual outcome (m_downloadSucess).
    return m_downloadSucess && !m_operationFailed;
}

void DownloadManager::execute()
{
    QStringList args = QCoreApplication::instance()->arguments();
    args.takeFirst();           // skip the first argument, which is the program's name
    if (args.isEmpty()) {
        printf("Qt Download example - downloads all URLs in parallel\n"
               "Usage: download url1 [url2... urlN]\n"
               "\n"
               "Downloads the URLs passed in the command-line to the local directory\n"
               "If the target file already exists, a .0, .1, .2, etc. is appended to\n"
               "differentiate.\n");
        QCoreApplication::instance()->quit();
        return;
    }

    foreach (QString arg, args) {
        QUrl url = QUrl::fromEncoded(arg.toLocal8Bit());
        doDownload(url);
    }
}

void DownloadManager::downloadFinished(QNetworkReply *reply)
{
    if (!currentDownloads.contains(reply)) {
        // Already finalized: either a late queued finished() arriving after
        // abort()/timeout already removed this reply, or a duplicate
        // dispatch for a reply that was already-finished at registration
        // time. Ignore it -- do NOT resurrect finalized state or write a
        // stale file.
        return;
    }
    currentDownloads.removeAll(reply);

    m_downloadSucess = false;
    QUrl url = reply->url();
    if (reply->error()) {
        fprintf(stderr, "Download of %s failed: %s\n",
                url.toEncoded().constData(),
                qPrintable(reply->errorString()));
        m_downloadSucess = false;
    } else if (m_keepInMemory) {
        // Qt reports no error for a final answer such as 300.
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        m_downloadSucess = status >= 200 && status < 300 && reply->bytesAvailable() <= kInMemoryMaxBytes;
        if (m_downloadSucess) {
            m_body = reply->readAll();
        } else {
            fprintf(stderr, "Refused the answer from %s: status %d, %lld bytes\n",
                    url.toEncoded().constData(), status,
                    static_cast<long long>(reply->bytesAvailable()));
        }
    } else {
        QString filename = saveFileName(url);
        if (filename.isEmpty()) {
            fprintf(stderr, "Rejected invalid pixel-map filename from %s\n",
                    url.toEncoded().constData());
        } else {
            m_downloadSucess = saveToDisk(filename, reply);
        }
    }

    if (!m_downloadSucess) {
        m_operationFailed = true;
    }

    reply->deleteLater();

    if (currentDownloads.isEmpty()) {
        // Operation idle: emit exactly once, aggregate failure sticks even
        // if this particular reply succeeded.
        emit downloadsFinished(!m_operationFailed);
    }
}
