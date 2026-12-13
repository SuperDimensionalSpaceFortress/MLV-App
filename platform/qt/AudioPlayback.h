/*!
 * \file AudioPlayback.h
 * \author masc4ii
 * \copyright 2017
 * \brief Handles the mlv audio playback
 */

#ifndef AUDIOPLAYBACK_H
#define AUDIOPLAYBACK_H

#include <QtGlobal>
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
#include <QAudioOutput>
#else
#include <QAudioSink>
#endif
#include <QByteArray>
#include <QDataStream>
#include <QMutex>
#include <Qt>
#include <atomic>
#include <memory>
#include <vector>
#include "../../src/mlv_include.h"
#include "PlaybackAudioStartPolicy.h"

class QThread;
class QTimer;

class AudioPlayback : public QObject
{
    Q_OBJECT
public:
    explicit AudioPlayback( QObject *parent = Q_NULLPTR );
    ~AudioPlayback();
    void initAudioEngine( mlvObject_t *pMlvObject );
    void resetAudioEngine( void );
    void jumpToPos( int frame );
    void play( void );
    void stop( void );
    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1 r13 (sol r12 key B2 on 087255fa): GUI thread. Publishes a stop to the sync session only (no
     *  silence queued): every sync commit that checks after it, a late-open retry of a sync already past its first open included,
     *  opens nothing. Transport Stop calls it BEFORE the smoke end's barrier, so a retry the barrier waits out cannot open new PCM
     *  after Play was unchecked; stop() later invalidates again and queues the silence. */
    void invalidateSyncSession( void ) { m_session.invalidate(); }

    // PLAYBACK-STARTUP-WAIT-PREWARM-1 Row A: the audio device is opened, held and handed its content on its own thread,
    // so the GUI thread never blocks on it (the first Play-present waited ~0.3-0.65 s on Bachelor). The policy is
    // PlaybackAudioStartPolicy.h. Without startWorkerThread() (MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY=1) every call runs
    // synchronously on the caller, as before.
    using StartReport = playback_audio_start::StartReport;
    /*! Moves this (parentless) object to its own thread; every later call is queued there, in order. */
    void startWorkerThread( void );
    /*! GUI thread: resets the engine on the worker, brings the object back, quits and joins the thread, each wait
     *  bounded (PlaybackWorkerJoin.h). False when a wait timed out: the worker may still use this object, so the
     *  caller must not delete it. */
    bool shutdownWorkerThread( void );
    bool usesWorkerThread( void ) const { return m_pWorkerThread != nullptr; }
    /*! At a settled paused frame and at Play: hold the sink open, running and silent (queued; coalesced to the
     *  newest). An open sink is kept whatever \a startFrame is: the handover positions the content. No-op without
     *  the worker thread. */
    void prepare( int startFrame );
    /*! At a present: hand the audio over for \a frame, presented at \a presentWallMs (mlv_stage_timing_now() ms).
     *  Dropped on the audio thread when stop() was called after it was posted. r7 (adversary pass 16 A2): \a watch keeps
     *  this sync ticket's outcome until releaseSyncOutcome() (an awaited resync); the audio thread registers it with the
     *  ticket's note, so the GUI never takes the report lock to watch. */
    void syncAndPlay( int frame, double presentWallMs, bool watch = false );
    /*! The legacy synchronous start just ran (GUI thread): record it for the report (r7, pass 16 A2: skipped when the report
     *  lock is not free within kReportWaitMs). */
    void noteLegacyStart( int syncFrame, int displayFrame );
    /*! r7 (adversary pass 16 A2): takes no lock; the next store or read applies it. */
    void clearStartReport( void );
    /*! r7 (adversary pass 16 A2): waits at most kReportWaitMs on the report lock; unread is an invalid report. */
    StartReport startReport( void ) const;
    /*! PLAYBACK-AV-SYNC-CONTINUOUS-1: any thread. The newest syncAndPlay() posted (0: none yet), and the newest whose
     *  content the audio thread handed over. Equal and non-zero: the audio plays from the last anchor the GUI posted. */
    quint64 lastPostedSyncTicket( void ) const { return m_syncPostedTicket.load(); }
    quint64 lastLandedSyncTicket( void ) const { return m_syncLandedTicket.load(); }
    /*! r2 (adversary A2 on 2a06342c): any thread. Whether THIS ticket's sync handed its content over (Pending while the
     *  audio thread has not processed it). */
    playback_audio_start::SyncOutcomeLog::Outcome syncOutcome( quint64 ticket ) const;
    /*! r3 (adversary pass 7 A5): the smoke end's barrier. r5 (adversary pass 12 A1): false when the bounded wait
     *  (SessionStamp::kBarrierWaitMs) timed out first. r11 fix iteration 1 (sol pass 25 A1/A2): GUI thread; within ONE deadline it
     *  holds the finish gate (no committed sync unfinished, none opening meanwhile) and reads each of \a tickets' outcomes into
     *  \a outcomes (same order), all final for every ticket whose gate opened before it. False: nothing read (left unsettled). */
    bool finalSyncOutcomes( const std::vector<quint64> &tickets,
                            std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *outcomes );
    /*! r5 (adversary pass 12 A1): the GUI's outcome and landed-sync reads wait at most this on the report mutex. */
    static constexpr int kReportWaitMs = 5;
    /*! r2 (adversary pass 5 A3 on 09877b30): an awaited resync's outcome is kept until released (r7, pass 16 A2: watched by
     *  syncAndPlay( ..., true )). GUI thread: waits at most kReportWaitMs; a release it could not apply is kept and applied by
     *  the next one that can (DeferredReleases). */
    void releaseSyncOutcome( quint64 ticket );
    /*! r2 (adversary A6 on 2a06342c): any thread. The newest landed sync: its ticket, when its content is audible (the
     *  handover plus what was queued ahead of it) and where the clip's audio ends (the presents' clock, ms). */
    struct LandedSync
    {
        quint64 ticket = 0;
        double audibleFromMs = 0.0;
        double contentEndMs = 0.0;
        double contentLagMs = 0.0;   // r3 (adversary pass 6 A1): how late its gate opened after the clock read that placed it
    };
    LandedSync landedSync( void ) const;
    /*! r2 (adversary pass 4 A6 on 50f4cb3f): any thread. The output device failed (a stream or open error) since the newest
     *  successful open: whatever landed is not playing. */
    bool sinkFailed( void ) const { return m_sinkFailed.load(); }
    /*! r3 fix iteration 2 (adversary pass 8 A4): any thread. The sink underran with the gate open and content left since the
     *  newest handover: the landed sync is no clock until the next one. */
    bool sinkStalled( void ) const { return m_sinkStalled.load(); }
    /*! AUDIO-SYNC-ANTI-DOUBLING-1: any thread. True only when the loaded clip's audio passed format & buffer validation. */
    bool hasValidAudio( void ) const { return m_hasValidAudio.load(); }

private:
    void initEngineFromBytes( const QByteArray &audio, uint32_t sampleRate, uint16_t channels, double frameRate );
    void resetEngineNow( void );
    void jumpToPosNow( int frame );
    void playNow( void );
    void stopNow( void );
    void prepareNow( void );
    void syncAndPlayNow( int frame, double presentWallMs, quint64 session, quint64 ticket, bool watch, std::uint64_t reportEpoch,
                         StartReport *out );
    void noteSyncHandedOver( quint64 ticket, bool watch );
    void noteSyncOutcome( quint64 ticket, bool watch, quint64 session, StartReport report );
    void stopHeldNow( void );
    void armHoldTimer( void );
    void startStallWatchTimer( void );
    void stopStallWatchTimer( void );
    void pollStallWatchdogNow( void );
    void storeReport( const StartReport &report );
    template <typename F> void post( F &&work );
    // r13 (sol r12 key B1): the GUI's report-lock waits (playback_audio_start::tryLockBy / readBy on one steady deadline)
    static std::chrono::steady_clock::time_point reportDeadline( void );
    bool lockReportBy( std::chrono::steady_clock::time_point deadline ) const;
    template <typename Read> bool readReportBy( std::chrono::steady_clock::time_point deadline, Read &&read ) const;

    uint8_t *m_pMlvAudioData;
    uint64_t m_mlvAudioSize;
    uint32_t m_audioSampleRate;
    uint16_t m_audioChannels;

    bool m_audioEngineInitialized;
    bool m_audioEngineRunning;

    QByteArray *m_pByteArrayAudio;
    QDataStream *m_pAudioStream;
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QAudioOutput *m_pAudioOutput;
#else
    QAudioSink *m_pAudioOutput;
#endif

    double m_mlvFrameRate = 0.0;

    // Row A (worker thread only, except the report and the session stamp)
    class HeldSink;
    QThread *m_pWorkerThread = nullptr;
    std::unique_ptr<HeldSink> m_pHeldSink;              // QAudioSink + the gate it pulls from, as the engine's SinkPort
    std::unique_ptr<playback_audio_start::StartEngine> m_pEngine;
    QTimer *m_pHoldTimer = nullptr;                     // suspends a held sink after kAudioHeldRunningMs
    QTimer *m_pStallWatchTimer = nullptr;               // AUDIO-SYNC-ANTI-DOUBLING-1 r2: polls processedUSecs() progress on audio thread
    playback_audio_start::SinkProgressWatchdog m_stallWatchdog;   // audio thread only
    std::atomic<quint64> m_prepareTicket { 0 };         // GUI thread bumps it per prepare(); only the newest runs
    std::atomic<quint64> m_syncPostedTicket { 0 };      // PLAYBACK-AV-SYNC-CONTINUOUS-1: GUI thread, per syncAndPlay()
    std::atomic<quint64> m_syncLandedTicket { 0 };      // audio thread: the newest ticket whose content was handed over
    std::atomic<bool> m_sinkFailed { false };           // r2 (A6 pass 4): the sink's stream failed since its newest open
    std::atomic<bool> m_sinkStalled { false };          // r3 (pass 8 A4): underran with content left since the newest handover
    std::atomic<bool> m_hasValidAudio { false };        // AUDIO-SYNC-ANTI-DOUBLING-1: loaded clip passed audio format validation
    playback_audio_start::SessionStamp m_session;      // stop() invalidates syncs posted before it
    playback_audio_start::SyncFinishGate m_syncFinish; // r11 (pass 24 A5): a committed sync until its outcome is final
    mutable QMutex m_reportMutex;
    mutable playback_audio_start::FirstReportSlot<StartReport> m_report;   // r7 (pass 16 A2): read/store under m_reportMutex
    playback_audio_start::DeferredReleases m_deferredReleases;            // r7 (pass 16 A2): GUI thread only
    playback_audio_start::SyncOutcomeLog m_syncOutcomes;   // r2 (A2): under m_reportMutex
    LandedSync m_landedSync;                               // r2 (A6): under m_reportMutex
};

#endif // AUDIOPLAYBACK_H
