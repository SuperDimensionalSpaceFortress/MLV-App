#ifndef BATCHREVIEWRULES_H
#define BATCHREVIEWRULES_H

/* IN-APP-BATCH-ORCHESTRATOR-PARITY-1: the raw-level review rule. A clip whose runtime raw black or white
 * level is far from the expected value is exported but sent to Review, with a plain reason.
 *
 * Ported from MLV-Batch-Orchestrator:
 *  - evaluate():  Services/OrchestratorEngine.cs NeedsRawLevelReview (|level - expected| > tolerance, a
 *                 missing level or a tolerance of 0 skips that check); the defaults are
 *                 Models/OrchestratorConfig.cs ExpectedRawBlack 2048, ExpectedRawWhite 6000,
 *                 RawBlackTolerance 200, RawWhiteTolerance 2000.
 *  - the values:  Services/BatchLineParser.cs ParseFingerprintLine reads rawBlack= and rawWhite= from the
 *                 FINGERPRINT line. MLV App's child prints exactly those keys (ReceiptApplier::printFingerprint,
 *                 getMlvBlackLevel / getMlvWhiteLevel), and BatchProgressJson turns the line into
 *                 {event: fingerprint, kind: raw, rawBlack, rawWhite, ...}.
 *  - the reason:  Services/ClipNoteService.cs / RunManifestWriter.cs "Review: rawBlack=.. rawWhite=..",
 *                 written out in words.
 *
 * The FINGERPRINT line carries no clip name: the child prints it after the clip's FILE line, so
 * BatchFingerprintTracker attributes each fingerprint to the clip of the last file event.
 *
 * Pure and QtCore-only. */

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

struct BatchReviewConfig
{
    int expectedRawBlack = 2048;
    int expectedRawWhite = 6000;
    int rawBlackTolerance = 200;  /* 0 = do not check black */
    int rawWhiteTolerance = 2000; /* 0 = do not check white */
};

struct BatchReviewResult
{
    bool needsReview = false;
    QStringList reasons; /* one plain sentence per rule that fired */
    int rawBlack = -1;   /* from the last raw fingerprint; -1 = not reported */
    int rawWhite = -1;
};

class BatchReviewRules
{
public:
    /* Apply the rules to a clip's fingerprint events. Grade fingerprints are ignored; with several raw
     * fingerprints (a retried clip) the last one counts. */
    static BatchReviewResult evaluate( const QList<QJsonObject> &fingerprintEvents,
                                       const BatchReviewConfig &config = BatchReviewConfig() );
};

class BatchFingerprintTracker
{
public:
    /* Feed every --progress-json event of one child in order. */
    void observe( const QJsonObject &event );
    QList<QJsonObject> fingerprints( const QString &clip ) const { return m_byClip.value( clip ); }
    QString currentClip() const { return m_currentClip; }
    void clear();

private:
    QString m_currentClip;
    QMap<QString, QList<QJsonObject>> m_byClip;
};

#endif // BATCHREVIEWRULES_H
