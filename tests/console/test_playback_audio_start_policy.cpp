// PLAYBACK-STARTUP-WAIT-PREWARM-1 Row A: the audio start moves off the GUI thread. While paused and at Play the audio
// worker holds the sink open, running on silence from a closed gate (prepare); at the first present it hands the
// content over where the video will be when the content is audible, after a resume or a re-open when one is needed.
// r2 (both keys on 8f64fe85): r1 resumed a suspended sink at the prepared frame, and a 0.3-0.63 s resume left the
// audio that far behind; the handover re-anchors it (behaviour: test_playback_audio_start_engine.cpp).
// MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY=1 keeps today's synchronous stop / jumpToPos / play on the GUI thread.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/PlaybackAudioStartPolicy.h"

#include <QFile>
#include <QString>
#include <QTextStream>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>

using playback_audio_start::Mode;
using playback_audio_start::chooseMode;
using playback_audio_start::kAudioResumeSlackMs;

namespace
{

constexpr double kFps = 24000.0 / 1001.0; // 23.976

QString sourceFile(const char *relative)
{
    const QString path = repo_file_path(QString::fromLatin1(relative));
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

QString bodyBetween(const QString & source, const QString & signature, const QString & nextSignature)
{
    const int at = source.indexOf(signature);
    const int next = source.indexOf(nextSignature, at);
    if (at < 0 || next <= at) return QString();
    return source.mid(at, next - at);
}

} // namespace

TEST(PlaybackAudioStartPolicy, AnOpenHealthySinkIsUsedAtAnyFrameAndLag)
{
    ASSERT_NEAR(42.0, kAudioResumeSlackMs, 1e-9); // one frame at 23.976: the slow-resume line
    ASSERT_TRUE(Mode::Prepared == chooseMode(false, true, true));
}

TEST(PlaybackAudioStartPolicy, AMissingOrUnhealthySinkIsReopened)
{
    ASSERT_TRUE(Mode::Reopen == chooseMode(false, true, false));   // device change or stream error since the prepare
    ASSERT_TRUE(Mode::Reopen == chooseMode(false, false, true));   // never prepared, or closed by a clip change
    ASSERT_TRUE(Mode::Reopen == chooseMode(false, false, false));
}

TEST(PlaybackAudioStartPolicy, TheContentStartsWhereTheVideoIsWhenItIsAudible)
{
    // presented frame 120, handed over 600 ms later (a slow resume), 46 ms queued ahead of it
    ASSERT_NEAR(120 * 1000.0 / kFps + 600.0 + 46.0, playback_audio_start::handoverContentMs(120, 600.0, 46.0, kFps), 1e-9);
    // never before the presented frame, never negative
    ASSERT_NEAR(0.0, playback_audio_start::handoverContentMs(-5, -10.0, -1.0, kFps), 1e-9);
    ASSERT_NEAR(0.0, playback_audio_start::frameMs(30, 0.0), 1e-9); // an unknown fps leaves frame time 0
    // what plays first: the ring's queue (served minus processed), then the host buffer
    ASSERT_NEAR(54.0 + 46.0, playback_audio_start::outputLatencyMs(100.0, 46.0, 46.0), 1e-9);
    ASSERT_NEAR(46.0, playback_audio_start::outputLatencyMs(100.0, 100.0, 46.0), 1e-9);
    ASSERT_NEAR(46.0, playback_audio_start::outputLatencyMs(100.0, 140.0, 46.0), 1e-9); // never a negative queue
}

TEST(PlaybackAudioStartPolicy, TheLegacyFlagSelectsTheLegacyPath)
{
    ASSERT_TRUE(Mode::Legacy == chooseMode(true, true, true));
    ASSERT_TRUE(Mode::Legacy == chooseMode(true, false, false));
    ASSERT_EQ(std::string("legacy"), std::string(playback_audio_start::modeName(Mode::Legacy)));
    ASSERT_EQ(std::string("prepared"), std::string(playback_audio_start::modeName(Mode::Prepared)));
    ASSERT_EQ(std::string("reopen"), std::string(playback_audio_start::modeName(Mode::Reopen)));
}

TEST(PlaybackAudioStartPolicy, TheOffsetIsAudioContentMinusVideoTimelineAndAudioLateIsNegative)
{
    // prepared at the presented frame, resumed 30 ms after the present, 5 ms played silently while prepared
    ASSERT_NEAR(5.0 - 30.0, playback_audio_start::avOffsetEstMs(120, 5.0, 120, 30.0, kFps), 1e-9);
    // re-opened 20 frames ahead, audible 800 ms after the present: 834.2 ms of content for 800 ms of video
    ASSERT_NEAR(20 * 1000.0 / kFps - 800.0, playback_audio_start::avOffsetEstMs(140, 0.0, 120, 800.0, kFps), 1e-9);
}

// MERGE-MASTER r6 (AUDIO-A1 residual, Dot 6544364013): the consumer's duplicate test, and a forgotten memo (a stop outside
// the consumer) is never a duplicate. The conform on/off trace that needs it: PlaybackConformPendingAudio.AConformOnOff*.
TEST(PlaybackAudioStartPolicy, ASecondSyncAtTheSameFrameWithinTheWindowIsTheSameSync)
{
    using playback_audio_start::isDuplicateSync;
    ASSERT_NEAR(100.0, playback_audio_start::kDuplicateSyncWindowMs, 1e-9);
    ASSERT_TRUE(isDuplicateSync(120, 10.0, 120, 10.0));
    ASSERT_TRUE(isDuplicateSync(120, 10.0, 120, 10.09));
    ASSERT_FALSE(isDuplicateSync(120, 10.0, 120, 10.15)); // outside the window: a new sync
    ASSERT_FALSE(isDuplicateSync(120, 10.0, 121, 10.01)); // another frame: a new sync
    // the forgotten memo (frame -1, time 0) is never a duplicate, early in the clock or at frame -1
    ASSERT_FALSE(isDuplicateSync(-1, 0.0, 120, 0.05));
    ASSERT_FALSE(isDuplicateSync(-1, 0.0, -1, 0.05));
    ASSERT_FALSE(isDuplicateSync(120, 10.0, 120, std::numeric_limits<double>::quiet_NaN())); // fail toward applying
}

TEST(PlaybackAudioStartWiring, TheGuiThreadNeverStartsTheAudioDeviceUnlessLegacy)
{
    const QString source = sourceFile("platform/qt/MainWindow.cpp");
    // read once, from the exact value set (PlaybackEnvFlags.h)
    ASSERT_TRUE(source.contains(QStringLiteral(
        "static const bool requested = playbackEnvSwitch( \"MLVAPP_PLAYBACK_AUDIO_SYNC_LEGACY\", false );")));
    const QString finish = bodyBetween(source, QStringLiteral("void MainWindow::finishPresentedFrame( uint64_t displayFrame,"),
                                       QStringLiteral("void MainWindow::drawFrameReady()"));
    ASSERT_FALSE(finish.isEmpty());
    // exactly one play() in finishPresentedFrame, and it is inside the legacy branch
    ASSERT_EQ(1, finish.count(QStringLiteral("m_pAudioPlayback->play()")));
    ASSERT_EQ(0, finish.count(QStringLiteral("m_pAudioPlayback->start(")));
    const int legacy = finish.indexOf(QStringLiteral("if( mlvappPlaybackAudioSyncLegacyRequested() )"));
    const int stop = finish.indexOf(QStringLiteral("                m_pAudioPlayback->stop();\n"));
    const int jump = finish.indexOf(QStringLiteral("                m_pAudioPlayback->jumpToPos( syncFrame );\n"));
    const int play = finish.indexOf(QStringLiteral("                m_pAudioPlayback->play();\n"));
    const int async = finish.indexOf(QStringLiteral("m_pAudioPlayback->syncAndPlay( static_cast<int>( displayFrame ),"));
    ASSERT_TRUE(legacy >= 0);
    ASSERT_TRUE(stop > legacy);
    ASSERT_TRUE(jump > stop);
    ASSERT_TRUE(play > jump);
    ASSERT_TRUE(async > play); // the else branch
    ASSERT_TRUE(finish.mid(play, async - play).contains(QStringLiteral("else")));
    // r1 venue leg a702dab3: a sink opened only at Play (0.61 s cold) was still opening at the first present (0.135 s).
    // A settled paused frame keeps it held.
    const int pausedPrepare = finish.indexOf(QStringLiteral(
        "        m_pAudioPlayback->prepare( static_cast<int>( displayFrame ) );"));
    ASSERT_TRUE(pausedPrepare > async);
    const QString guard = finish.mid(pausedPrepare - 400, 400);
    ASSERT_TRUE(guard.contains(QStringLiteral("if( !ui->actionPlay->isChecked()")));
    ASSERT_TRUE(guard.contains(QStringLiteral("&& !mlvappPlaybackAudioSyncLegacyRequested()")));
    // only the newest queued prepare runs
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    ASSERT_TRUE(audio.contains(QStringLiteral("if( ticket != m_prepareTicket.load() ) return;")));
    // r1 venue leg d1426fe1: a window resize (resizeEvent stops the audio) just before Play closed the prepared sink.
    // A public stop() silences a held sink and keeps it; only a clip change or shutdown closes it.
    const QString stopBody = bodyBetween(audio, QStringLiteral("void AudioPlayback::stop()"),
                                         QStringLiteral("void AudioPlayback::stopHeldNow()"));
    ASSERT_FALSE(stopBody.isEmpty());
    const int invalidate = stopBody.indexOf(QStringLiteral("m_session.invalidate();"));
    const int post = stopBody.indexOf(QStringLiteral("post( [this]()"));
    const int keep = stopBody.indexOf(QStringLiteral("stopHeldNow();"));
    const int close = stopBody.indexOf(QStringLiteral("stopNow();"));
    ASSERT_TRUE(invalidate >= 0);
    ASSERT_TRUE(post > invalidate); // r2 row c: on the GUI thread, before the stop is queued
    ASSERT_TRUE(keep > post);
    ASSERT_TRUE(close > keep);
    // a sync carries the session it was posted in and is dropped when a stop came after it
    const QString sync = bodyBetween(audio, QStringLiteral("void AudioPlayback::syncAndPlayNow("),
                                     QStringLiteral("//The legacy synchronous start"));
    ASSERT_TRUE(sync.contains(QStringLiteral("if( !m_session.isCurrent( session ) ) return;")));
    ASSERT_TRUE(audio.contains(QStringLiteral("const quint64 session = m_session.current();")));
}

TEST(PlaybackAudioStartWiring, PlayPostsThePrepareAndTheAudioObjectLivesOnItsOwnThread)
{
    const QString source = sourceFile("platform/qt/MainWindow.cpp");
    const QString triggered = bodyBetween(source, QStringLiteral("void MainWindow::on_actionPlay_triggered(bool checked)"),
                                          QStringLiteral("void MainWindow::applyEffectiveDualIsoPlaybackSettings( void )"));
    ASSERT_FALSE(triggered.isEmpty());
    // MERGE-MASTER r5 (CI-2, DISTINGUISH; Dot 6541731407): PLAYBACK-HFR-CONFORM-DEFAULT-1 raises the sync request through
    // ONE conform-gated helper, requestPlaybackAudioSync(), which is the only writer of "m_tryToSyncAudio = true;"
    // (PlaybackConformWiring.AudioSyncFlagIsRaisedInExactlyOneGatedPlace pins a count of 1, so the literal can no longer also
    // sit in this handler). The order guarded here is unchanged: the request comes before the prepare, the prepare is gated
    // on !legacy, and the helper raises the flag the first present's consumer reads.
    const int sync = triggered.indexOf(QStringLiteral("requestPlaybackAudioSync();"));
    const int prepare = triggered.indexOf(QStringLiteral(
        "m_pAudioPlayback->prepare( ui->horizontalSliderPosition->value() );"));
    ASSERT_TRUE(sync >= 0);
    ASSERT_TRUE(prepare > sync);
    ASSERT_TRUE(triggered.mid(sync, prepare - sync).contains(QStringLiteral("!mlvappPlaybackAudioSyncLegacyRequested()")));
    const QString request = bodyBetween(source, QStringLiteral("void MainWindow::requestPlaybackAudioSync( void )"),
                                        QStringLiteral("void MainWindow::refreshPlaybackFpsStatus( void )"));
    ASSERT_FALSE(request.isEmpty());
    ASSERT_TRUE(request.contains(QStringLiteral("m_tryToSyncAudio = true;")));
    // constructed without a parent and moved to its own thread unless legacy; joined (bounded) in the destructor
    // before the mlvObject is freed, and never deleted when the join timed out
    ASSERT_TRUE(source.contains(QStringLiteral(
        "    m_pAudioPlayback = new AudioPlayback( mlvappPlaybackAudioSyncLegacyRequested() ? this : nullptr );\n"
        "    if( !mlvappPlaybackAudioSyncLegacyRequested() ) m_pAudioPlayback->startWorkerThread();\n")));
    const QString dtor = bodyBetween(source, QStringLiteral("MainWindow::~MainWindow()"), QStringLiteral("delete m_pAudioPlayback;"));
    ASSERT_FALSE(dtor.isEmpty());
    const int join = dtor.indexOf(QStringLiteral("if( m_pAudioPlayback && !m_pAudioPlayback->shutdownWorkerThread() )"));
    const int leak = dtor.indexOf(QStringLiteral("m_pAudioPlayback = nullptr;"));
    const int freeMlv = dtor.indexOf(QStringLiteral("freeActiveMlvObjectAfterLifecycleBarrier( \"destructor\" );"));
    ASSERT_TRUE(join >= 0);
    ASSERT_TRUE(leak > join);
    ASSERT_TRUE(freeMlv > leak);

    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    ASSERT_TRUE(audio.contains(QStringLiteral("moveToThread( m_pWorkerThread );")));
    ASSERT_TRUE(audio.contains(QStringLiteral("CoInitializeEx( nullptr, COINIT_APARTMENTTHREADED )")));
    ASSERT_FALSE(audio.contains(QStringLiteral("Qt::BlockingQueuedConnection")));
    ASSERT_TRUE(audio.contains(QStringLiteral("playback_worker_join::runBounded( this,")));
    ASSERT_TRUE(audio.contains(QStringLiteral("playback_worker_join::joinBounded( m_pWorkerThread,")));
    // a fresh gate per open (Qt 6.10 leaves a stream's readyRead connection on its device)
    const QString open = bodyBetween(audio, QStringLiteral("    bool open( double primeMs ) override"),
                                     QStringLiteral("    void close() override"));
    ASSERT_TRUE(open.contains(QStringLiteral("m_gate.reset( new PlaybackAudioGate(")));
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r7, adversary pass 16 A2 on 80f4a523: the GUI never takes the report mutex with an unbounded lock.
// The watch of a resync's ticket is registered by the audio worker with the ticket's own note (one lock the worker already takes),
// so a GUI release that ran before the worker processed the ticket (a stop forgot the resync) must leave no watch behind.
TEST(PlaybackAudioStartSession, R7P16A2a_AReleaseBeforeTheWorkerWatchesLeavesNoWatch)
{
    using playback_audio_start::SyncOutcomeLog;
    SyncOutcomeLog log;
    const std::uint64_t later = 2 * SyncOutcomeLog::kCapacity;
    log.release(5);        // the GUI forgot the resync before the worker reached its ticket
    log.watch(5);          // the worker: watch then note, under one lock
    log.note(5, true);
    for (std::uint64_t t = 6; t < 6 + later; ++t) log.note(t, true);
    ASSERT_TRUE(log.outcome(5) == SyncOutcomeLog::Outcome::NotLanded);   // nothing kept it (no leaked watch)
    // the control: a watch registered with the note keeps the outcome however many tickets pass, until its release
    const std::uint64_t kept = 6 + later;
    log.watch(kept);
    log.note(kept, true);
    for (std::uint64_t t = kept + 1; t < kept + 1 + later; ++t) log.note(t, true);
    ASSERT_TRUE(log.outcome(kept) == SyncOutcomeLog::Outcome::Landed);
    log.release(kept);
    ASSERT_TRUE(log.outcome(kept) == SyncOutcomeLog::Outcome::NotLanded);
    // a release of a ticket already noted unwatched leaves nothing behind for a later watch
    log.release(7);
    const std::uint64_t again = kept + later + 3;
    log.watch(again);
    log.note(again, true);
    for (std::uint64_t t = again + 1; t < again + 1 + later; ++t) log.note(t, true);
    ASSERT_TRUE(log.outcome(again) == SyncOutcomeLog::Outcome::Landed);
    log.release(again);
}

// r7, pass 16 A2: a GUI release that cannot take the report lock within its bound is kept and applied, in order, by the next one
// that can; a busy lock never blocks the GUI.
TEST(PlaybackAudioStartSession, R7P16A2b_AGuiReleaseNeverWaitsOnABusyReportLock)
{
    using playback_audio_start::SyncOutcomeLog;
    SyncOutcomeLog log;
    playback_audio_start::DeferredReleases releases;
    log.watch(1);
    log.note(1, true);
    log.watch(2);
    log.note(2, true);
    bool busy = true;
    int tries = 0;
    int unlocks = 0;
    auto tryLock = [&]() { ++tries; return !busy; };
    auto unlock = [&]() { ++unlocks; };
    ASSERT_FALSE(releases.release(log, 1, tryLock, unlock));   // the worker holds the lock: kept, never waited on
    ASSERT_EQ(1u, releases.pending());
    ASSERT_EQ(0, unlocks);
    busy = false;
    ASSERT_TRUE(releases.release(log, 2, tryLock, unlock));
    ASSERT_EQ(0u, releases.pending());
    ASSERT_EQ(1, unlocks);
    ASSERT_EQ(2, tries);
    for (std::uint64_t t = 3; t < 3 + 2 * SyncOutcomeLog::kCapacity; ++t) log.note(t, true);
    ASSERT_TRUE(log.outcome(1) == SyncOutcomeLog::Outcome::NotLanded);   // both released
    ASSERT_TRUE(log.outcome(2) == SyncOutcomeLog::Outcome::NotLanded);
}

// r7, pass 16 A2 (siblings clearStartReport / storeReport): the GUI's clear of the Play's start report takes no lock at all; the
// worker's next store (or a read) applies it first, so the new Play's first start is the one kept.
TEST(PlaybackAudioStartSession, R7P16A2c_TheStartReportClearTakesNoLock)
{
    struct Report
    {
        bool valid = false;
        int frame = 0;
        std::uint64_t epoch = 0;            // r9 (sol pass 20 A1): the Play the report belongs to (the slot's epoch at its post)
    };
    playback_audio_start::FirstReportSlot<Report> slot;
    slot.store(Report { true, 1, 0 });
    slot.store(Report { true, 2, 0 });
    ASSERT_EQ(1, slot.read().frame);        // a later re-sync keeps the Play's first start
    slot.requestClear();                    // the GUI: lock-free
    ASSERT_FALSE(slot.read().valid);
    slot.store(Report { true, 3, 1 });
    slot.requestClear();
    slot.store(Report { true, 4, 2 });      // the worker applies the clear before it stores
    ASSERT_EQ(4, slot.read().frame);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r9, sol adversary pass 20 A1 on 66f8f2e6: Play P's worker holds the report lock with P's frame-100
// report about to be stored; P is paused, Play Q clears the slot (lock-free) and the old store then runs. It consumed Q's clear and
// filled the slot with P's report, so Q's own first start (frame 200) was refused and Q's summary printed P's. A report carries the
// slot epoch of the Play that posted its sync; a store from an earlier epoch is dropped.
TEST(PlaybackAudioStartSession, R9P20A1a_AnEarlierPlaysLateStoreNeverFillsTheNewPlaysSlot)
{
    struct Report
    {
        bool valid = false;
        int frame = 0;
        std::uint64_t epoch = 0;
    };
    playback_audio_start::FirstReportSlot<Report> slot;   // Play P posts its sync at epoch 0
    slot.requestClear();                                  // Play Q: epoch 1
    slot.store(Report { true, 100, 0 });                  // P's descheduled store runs late
    ASSERT_FALSE(slot.read().valid);
    slot.store(Report { true, 200, 1 });                  // Q's first start
    ASSERT_EQ(200, slot.read().frame);
}

// r9, pass 20 A1 (property): every interleaving of up to seven steps of { a Play's clear, a store from the current Play, a late
// store from the previous Play }, read after each step, against a model oracle: the slot holds the FIRST store of the newest Play
// since its clear, or nothing; a store from an earlier Play never shows.
TEST(PlaybackAudioStartSession, R9P20A1b_EveryInterleavingKeepsTheNewestPlaysFirstStart)
{
    struct Report
    {
        bool valid = false;
        int frame = 0;
        std::uint64_t epoch = 0;
    };
    int checked = 0;
    for (int len = 1; len <= 7; ++len)
    {
        int total = 1;
        for (int i = 0; i < len; ++i) total *= 3;
        for (int code = 0; code < total; ++code)
        {
            playback_audio_start::FirstReportSlot<Report> slot;
            std::uint64_t epoch = 0;          // the clears so far: the current Play's epoch
            bool modelValid = false;
            int modelFrame = 0;
            int c = code;
            for (int i = 0; i < len; ++i, c /= 3)
            {
                const int op = c % 3;         // 0 clear, 1 store from the current Play, 2 late store from the previous Play
                if (op == 0)
                {
                    slot.requestClear();
                    ++epoch;
                    modelValid = false;
                }
                else if (op == 1 || epoch > 0)
                {
                    const std::uint64_t e = op == 1 ? epoch : epoch - 1;
                    const int frame = static_cast<int>(e) * 100 + i + 1;
                    slot.store(Report { true, frame, e });
                    if (e == epoch && !modelValid)
                    {
                        modelValid = true;
                        modelFrame = frame;
                    }
                }
                const Report r = slot.read();
                ASSERT_TRUE(r.valid == modelValid);
                if (modelValid) ASSERT_EQ(modelFrame, r.frame);
                ++checked;
            }
        }
    }
    ASSERT_TRUE(checked > 9000);
}

// r9, sol adversary pass 21 A1 on 279b5dfc: Play A (Drop Frame on) starts its audio at frame 100; Pause, Drop Frame off, Play B,
// Drop Frame on mid-B. B skipped the only clear (it ran only with Drop Frame on), so B's later sync was posted under A's epoch and
// B's summary printed A's sync_frame=100. Every Play start clears the slot (a new epoch), whatever Audio Output and Drop Frame are.
// r10 design machine (a), sol pass 22 A1 on 5ae42410: the clear sat in the checked branch AFTER the no-audio early return, so a Play
// of a clip with no audio (MLVI.audioClass=0) kept the previous Play's report (sync_frame=100). The clear is the first audio
// statement of every Play start, before that return.
TEST(PlaybackAudioStartSession, R9P21A1_EveryPlayStartClearsItsStartReport)
{
    const QString mw = sourceFile("platform/qt/MainWindow.cpp");
    const QString play = bodyBetween(mw, QStringLiteral("void MainWindow::on_actionPlay_triggered(bool checked)"),
                                     QStringLiteral("m_pAudioPlayback->prepare( ui->horizontalSliderPosition->value() );"));
    ASSERT_FALSE(play.isEmpty());
    const int clear = play.indexOf(QStringLiteral("if( checked && m_pAudioPlayback ) m_pAudioPlayback->clearStartReport();"));
    const int noAudioReturn = play.indexOf(QStringLiteral("if( !doesMlvHaveAudio( m_pMlvObject ) )"));
    const int audioGate = play.indexOf(QStringLiteral("if( ui->actionAudioOutput->isChecked()"));
    ASSERT_TRUE(clear >= 0);
    ASSERT_TRUE(noAudioReturn >= 0);
    ASSERT_TRUE(audioGate >= 0);
    ASSERT_TRUE(clear < noAudioReturn);   // r10 (p22-A1): before the no-audio early return
    ASSERT_TRUE(clear < audioGate);       // before any Audio Output / Drop Frame / conform condition
    ASSERT_EQ(1, mw.count(QStringLiteral("clearStartReport();")));   // still only the Play start clears it
}

// r10 design machine (b), invariant b-I1 (sol pass 22 A2 on 5ae42410): a watched resync ticket that a commit landed reads Pending
// until its sync is FINAL (every late-open retry done), so the GUI books its landing after the retained open, never the first.
TEST(PlaybackAudioStartSession, R10B1_ALandedTicketIsPendingUntilItsSyncIsFinal)
{
    using playback_audio_start::SyncOutcomeLog;
    SyncOutcomeLog log;
    log.watch(5);
    log.noteCommit(5);   // the first open
    ASSERT_TRUE(log.outcome(5) == SyncOutcomeLog::Outcome::Pending);
    log.noteCommit(5);   // a late-open retry commits again
    ASSERT_TRUE(log.outcome(5) == SyncOutcomeLog::Outcome::Pending);
    log.finish(5);       // the worker's end of the sync
    ASSERT_TRUE(log.outcome(5) == SyncOutcomeLog::Outcome::Landed);
    log.release(5);
    ASSERT_TRUE(log.outcome(5) == SyncOutcomeLog::Outcome::Landed);   // the ring still holds the finished landing
    // the control: a sync that never handed over is final at its note
    log.watch(6);
    log.note(6, false);
    ASSERT_TRUE(log.outcome(6) == SyncOutcomeLog::Outcome::NotLanded);
    log.release(6);
    // the wiring: the commit notes without finishing; the end of the sync finishes a handed-over ticket
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString commit = bodyBetween(audio, QStringLiteral("void AudioPlayback::noteSyncHandedOver"),
                                       QStringLiteral("void AudioPlayback::noteSyncOutcome"));
    ASSERT_TRUE(commit.contains(QStringLiteral("m_syncOutcomes.noteCommit( ticket );")));
    ASSERT_FALSE(commit.contains(QStringLiteral("m_syncOutcomes.note(")));
    const QString outcome = bodyBetween(audio, QStringLiteral("void AudioPlayback::noteSyncOutcome"),
                                        QStringLiteral("bool AudioPlayback::finalSyncOutcomes("));
    ASSERT_TRUE(outcome.contains(QStringLiteral("else m_syncOutcomes.finish( ticket );")));
}

// r9, sol adversary pass 20 A2 on 66f8f2e6: ticket 1's first handover commits (watch, note); the GUI settles and releases it; the
// worker, descheduled past the handover slack, retries and commits again. The retry registered a second watch nobody releases,
// so ticket 1 read Landed forever and each accepted retry grew the watch list. A ticket already noted is never watched again.
TEST(PlaybackAudioStartSession, R9P20A2_AHandoverRetryNeverRewatchesAReleasedTicket)
{
    using playback_audio_start::SyncOutcomeLog;
    SyncOutcomeLog log;
    log.watch(1);                      // the first handover's commit
    log.note(1, true);
    log.release(1);                    // the GUI settled ticket 1
    for (int retry = 0; retry < 3; ++retry)
    {
        log.watch(1);                  // a late-open retry commits again
        log.note(1, true);
    }
    for (std::uint64_t t = 2; t <= 33; ++t) log.note(t, true);
    ASSERT_TRUE(log.outcome(1) == SyncOutcomeLog::Outcome::NotLanded);   // no ownerless watch kept it
    // the control: a watch not yet released survives its own retry and keeps the outcome until its release
    log.watch(34);
    log.note(34, true);
    log.watch(34);
    log.note(34, true);
    for (std::uint64_t t = 35; t <= 70; ++t) log.note(t, true);
    ASSERT_TRUE(log.outcome(34) == SyncOutcomeLog::Outcome::Landed);
    log.release(34);
    ASSERT_TRUE(log.outcome(34) == SyncOutcomeLog::Outcome::NotLanded);
}

// r7, pass 16 A2 wiring: no GUI-thread entry of AudioPlayback takes m_reportMutex with a blocking lock (the watch moved to the
// worker's note; release, the start report read and the legacy store are bounded; the clear takes no lock), and MainWindow no
// longer watches a ticket itself: it asks syncAndPlay to have the worker watch it.
TEST(PlaybackAudioStartSession, R7P16A2d_NoGuiEntryBlocksOnTheReportMutex)
{
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    ASSERT_FALSE(audio.contains(QStringLiteral("void AudioPlayback::watchSyncOutcome")));
    const struct { const char *from; const char *to; } guiEntries[] = {
        { "void AudioPlayback::releaseSyncOutcome", "AudioPlayback::LandedSync AudioPlayback::landedSync" },
        { "void AudioPlayback::noteLegacyStart", "void AudioPlayback::storeReport" },
        { "void AudioPlayback::clearStartReport", "AudioPlayback::StartReport AudioPlayback::startReport" },
        { "AudioPlayback::StartReport AudioPlayback::startReport", "\n}\n" },
    };
    for (const auto &entry : guiEntries)
    {
        const QString body = bodyBetween(audio, QString::fromLatin1(entry.from), QString::fromLatin1(entry.to));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_FALSE(body.contains(QStringLiteral("QMutexLocker")));
        ASSERT_FALSE(body.contains(QStringLiteral("m_reportMutex.lock(")));
    }
    const QString mainWindow = sourceFile("platform/qt/MainWindow.cpp");
    ASSERT_FALSE(mainWindow.contains(QStringLiteral("watchSyncOutcome(")));
    ASSERT_TRUE(mainWindow.contains(QStringLiteral("m_pAudioPlayback->syncAndPlay( static_cast<int>( displayFrame ), syncAnchorMs, avSyncResync );")));
}

// r11 (sol adversary pass 24 A5 on 246b9232): watched ticket 17 is the only resync; its gate opens (the commit), the worker leaves the
// retry loop and is descheduled before finish() with both locks free; the smoke end's barrier then passed and read the ticket Pending
// (audio_resyncs=0 audio_resyncs_unsettled=1). The barrier now covers a sync from its first commit to its finish(): SyncFinishGate is
// entered inside the commit and left after the outcome is final. Swept over every point of the worker's sequence the barrier can fall
// on (before the commit, after it, after a late-open retry's commit, after finish), deterministically: the worker advances one step
// per permission and the barrier waits zero ms (no sleep). Invariant: a barrier that passes never reads an opened ticket Pending.
TEST(PlaybackAudioStartSession, R11B5_TheSmokeBarrierCoversASyncUntilItsFinish)
{
    using playback_audio_start::SessionStamp;
    using playback_audio_start::SyncFinishGate;
    using playback_audio_start::SyncOutcomeLog;
    using Outcome = SyncOutcomeLog::Outcome;
    for (int barrierAt = 0; barrierAt <= 3; ++barrierAt)
    {
        SessionStamp stamp;
        SyncOutcomeLog log;
        SyncFinishGate finishGate;
        std::mutex logMutex;   // stands in for m_reportMutex
        const std::uint64_t session = stamp.current();
        const std::uint64_t ticket = 17;
        std::atomic<int> allowed { -1 };
        std::atomic<int> done { -1 };
        std::thread worker([&]()
        {
            auto step = [&](int k, const std::function<void()> &work)
            {
                while (allowed.load() < k) std::this_thread::yield();
                work();
                done.store(k);
            };
            auto commit = [&]()
            {
                stamp.runIfCurrent(session, [&]()
                {
                    finishGate.enter();
                    std::lock_guard<std::mutex> lock(logMutex);
                    log.watch(ticket);
                    log.noteCommit(ticket);
                });
            };
            step(0, commit);   // the first open
            step(1, commit);   // a late-open retry
            step(2, [&]()      // the end of the sync: the retained open is final
            {
                {
                    std::lock_guard<std::mutex> lock(logMutex);
                    log.finish(ticket);
                }
                finishGate.leave();
            });
        });
        auto runTo = [&](int k)
        {
            allowed.store(k);
            while (done.load() < k) std::this_thread::yield();
        };
        runTo(barrierAt - 1);
        const bool passed = stamp.barrier() && finishGate.wait(0);
        Outcome outcome;
        {
            std::lock_guard<std::mutex> lock(logMutex);
            outcome = log.outcome(ticket);
        }
        runTo(2);
        worker.join();
        if (barrierAt == 0) ASSERT_TRUE(passed);                       // no gate opened yet: nothing to wait for
        else if (barrierAt < 3) ASSERT_FALSE(passed);                  // an opened ticket is not final yet
        else ASSERT_TRUE(passed && outcome == Outcome::Landed);        // the control: after finish it is booked
        if (passed && barrierAt > 0) ASSERT_TRUE(outcome != Outcome::Pending);
        ASSERT_TRUE(finishGate.wait(0));                               // left exactly once, whatever the retries
    }
    // the production wiring: entered inside the commit, left after the outcome, and the smoke barrier waits on both
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString commit = bodyBetween(audio, QStringLiteral("return m_session.runIfCurrent( session, [&]()"), QStringLiteral("} );"));
    ASSERT_TRUE(commit.contains(QStringLiteral("m_syncFinish.enter();")));
    ASSERT_TRUE(commit.indexOf(QStringLiteral("m_syncFinish.enter();")) < commit.indexOf(QStringLiteral("handOver();")));
    const QString posted = bodyBetween(audio, QStringLiteral("void AudioPlayback::syncAndPlay( int frame, double presentWallMs, bool watch )"),
                                       QStringLiteral("\n}\n"));
    const int outcomeAt = posted.indexOf(QStringLiteral("noteSyncOutcome( ticket, watch,"));
    const int leaveAt = posted.indexOf(QStringLiteral("m_syncFinish.leave();"));
    ASSERT_TRUE(outcomeAt > 0 && leaveAt > outcomeAt);
    const QString barrier = bodyBetween(audio, QStringLiteral("bool AudioPlayback::finalSyncOutcomes("), QStringLiteral("\n}\n"));
    ASSERT_TRUE(barrier.contains(QStringLiteral("playback_audio_start::finalOutcomeSnapshot( m_syncFinish, deadline,")));
}

// r11 fix iteration 1 (sol adversary pass 25 A1/A2 on c85eced8). A1: the session wait and the finish wait each had a fresh 100 ms
// (a commit held to +90 ms and a finish at +150 ms passed). A2: the GUI read the outcomes after the barrier, with its own 5 ms report
// wait, so a ticket that opened after the barrier, or a report mutex held 10 ms by an ordinary ticket, read Pending after a barrier
// that passed. Now ONE deadline covers the finish-gate hold and the report-lock wait, and the outcomes are read while the gate is
// held (no sync can open its gate meanwhile): a snapshot that passes holds every opened ticket's final outcome.
// The snapshot swept over {free, gate held by an unfinished sync, report lock held} with an expired deadline. (r12, sol pass 27
// A1/A2: the msUntil remainder sweep left with msUntil itself; the steady poll that replaced it is swept in R12P27A1A2_TryLockBy...)
TEST(PlaybackAudioStartSession, R11P25A1A2_OneDeadlineSnapshotOfFinalOutcomes)
{
    using playback_audio_start::SyncFinishGate;
    using playback_audio_start::SyncOutcomeLog;
    using Outcome = SyncOutcomeLog::Outcome;
    using Clock = std::chrono::steady_clock;
    for (int state = 0; state < 3; ++state)   // 0 free, 1 an unfinished sync holds the gate, 2 another holder has the report lock
    {
        SyncFinishGate gate;
        std::mutex reportLock;
        SyncOutcomeLog log;
        log.watch(17);
        log.noteCommit(17);
        std::atomic<int> phase { 0 };
        std::thread holder([&]()
        {
            if (state == 1) gate.enter();
            if (state == 2) reportLock.lock();
            phase.store(1);
            while (phase.load() < 2) std::this_thread::yield();
            if (state == 1) { log.finish(17); gate.leave(); }
            if (state == 2) reportLock.unlock();
        });
        while (phase.load() < 1) std::this_thread::yield();
        if (state != 1) log.finish(17);
        Outcome seen = Outcome::Pending;
        const Clock::time_point expired = Clock::now();   // no budget left: a second wait gets none either
        const bool passed = playback_audio_start::finalOutcomeSnapshot(gate, expired,
            [&](Clock::time_point d)
            {
                return playback_audio_start::tryLockBy(d, [&]() { return reportLock.try_lock(); }, [&]() { return expired; }, []() {});
            },
            [&]() { reportLock.unlock(); },
            [&]() { seen = log.outcome(17); },
            [&]() { return expired; });   // r11 fix iteration 2: the fake clock still at the deadline after the lock
        phase.store(2);
        holder.join();
        ASSERT_EQ(state == 0, passed);
        if (passed) ASSERT_TRUE(seen == Outcome::Landed);
        ASSERT_TRUE(gate.wait(0));   // the snapshot released the gate
    }
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString snap = bodyBetween(audio, QStringLiteral("bool AudioPlayback::finalSyncOutcomes("), QStringLiteral("\n}\n"));
    // one deadline is taken; the report wait polls it on the steady clock (r12: no remainder handed to a relative wait)
    ASSERT_EQ(1, snap.count(QStringLiteral("std::chrono::steady_clock::now() + std::chrono::milliseconds(")));
    ASSERT_EQ(2, snap.count(QStringLiteral("std::chrono::steady_clock::now()")));   // + the snapshot's post-lock / post-read clock
    ASSERT_TRUE(snap.contains(QStringLiteral("playback_audio_start::tryLockBy( d, [this]() { return m_reportMutex.tryLock(); },")));
    ASSERT_FALSE(audio.contains(QStringLiteral("bool AudioPlayback::syncBarrier()")));
    const QString mw = sourceFile("platform/qt/MainWindow.cpp");
    ASSERT_TRUE(mw.contains(QStringLiteral("m_pAudioPlayback->finalSyncOutcomes( m_avSyncResyncAwaitTickets, &avSyncFinalOutcomes )")));
    ASSERT_TRUE(mw.contains(QStringLiteral("if( avSyncBarrierPassed ) settleAvSyncResyncAwait( &avSyncFinalOutcomes );")));
}

// r11 fix iteration 2 (sol adversary pass 26 A1 on 3bda267b): the report wait is relative (QMutex::tryLock(ms)); a GUI descheduled
// between msUntil and the call, or a lock taken late, returned true after the one deadline. The snapshot reads only when the clock,
// read after the report lock, is still inside the deadline. Swept with a fake clock: the post-lock time from deadline - 50 ms to
// deadline + 50 ms in 1 ms steps (101 points); passed exactly when it is not past the deadline, and nothing is read otherwise.
TEST(PlaybackAudioStartSession, R11P26A1_ASnapshotPastItsDeadlineReadsNothing)
{
    using playback_audio_start::SyncFinishGate;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + std::chrono::hours(1);   // the gate hold itself never runs out here
    int points = 0;
    for (int offsetMs = -50; offsetMs <= 50; ++offsetMs)
    {
        SyncFinishGate gate;
        int locks = 0;
        int unlocks = 0;
        int reads = 0;
        const Clock::time_point afterLock = deadline + std::chrono::milliseconds(offsetMs);
        const bool passed = playback_audio_start::finalOutcomeSnapshot(gate, deadline,
            [&](Clock::time_point) { ++locks; return true; },
            [&]() { ++unlocks; },
            [&]() { ++reads; },
            [&]() { return afterLock; });
        ASSERT_EQ(offsetMs <= 0, passed);
        ASSERT_EQ(passed ? 1 : 0, reads);
        ASSERT_EQ(1, locks);
        ASSERT_EQ(1, unlocks);              // the report lock is released either way
        ASSERT_TRUE(gate.wait(0));          // and so is the gate
        ++points;
    }
    ASSERT_EQ(101, points);
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString snap = bodyBetween(audio, QStringLiteral("bool AudioPlayback::finalSyncOutcomes("), QStringLiteral("\n}\n"));
    ASSERT_TRUE(snap.contains(QStringLiteral("[]() { return std::chrono::steady_clock::now(); }")));
}

// r12 (sol adversary pass 27 A1 on 2ff21bc1, first schedule): the post-lock sample read 99 ms against a 100 ms deadline, the GUI was
// descheduled, and the read ran at 150 ms; the snapshot passed. Now the clock is read again AFTER the read, both locks still held:
// a snapshot passes only when the read itself ended inside the deadline (a timeout leaves the tickets unsettled). Swept with a fake
// clock: the post-lock time from deadline - 50 ms to deadline + 10 ms in 5 ms steps, times a read (deschedule) of 0..100 ms in 5 ms
// steps (273 points); passed exactly when the read ended at or before the deadline, and a lock past the deadline reads nothing.
TEST(PlaybackAudioStartSession, R12P27A1_ASnapshotWhoseReadEndsPastTheDeadlineIsNotTimely)
{
    using playback_audio_start::SyncFinishGate;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline = Clock::now() + std::chrono::hours(1);   // the gate hold itself never runs out here
    int points = 0;
    for (int lockMs = -50; lockMs <= 10; lockMs += 5)
        for (int readMs = 0; readMs <= 100; readMs += 5)
        {
            SyncFinishGate gate;
            Clock::time_point t = deadline - std::chrono::milliseconds(100);   // the snapshot starts with its whole budget
            int reads = 0;
            int unlocks = 0;
            const bool passed = playback_audio_start::finalOutcomeSnapshot(gate, deadline,
                [&](Clock::time_point) { t = deadline + std::chrono::milliseconds(lockMs); return true; },
                [&]() { ++unlocks; },
                [&]() { ++reads; t += std::chrono::milliseconds(readMs); },   // the GUI descheduled inside the read
                [&]() { return t; });
            const bool oracle = lockMs + readMs <= 0;
            ASSERT_EQ(oracle, passed);
            ASSERT_EQ(lockMs <= 0 ? 1 : 0, reads);   // a lock past the deadline reads nothing (r11 pass 26 A1)
            ASSERT_EQ(1, unlocks);
            ASSERT_TRUE(gate.wait(0));
            ++points;
        }
    ASSERT_EQ(273, points);
}

// r12 (sol adversary pass 27 A1 second schedule, A2 on 2ff21bc1): every bounded wait on this card polls a non-timed try against ONE
// steady deadline. A2: MinGW's libstdc++ timed_mutex (try_lock_for / try_lock_until) converts through system_clock, and a wall-clock
// step stretched the 100 ms gate wait and SessionStamp::invalidate's 5 ms wait to about a minute. A1: the report wait was relative
// (QMutex::tryLock(msUntil(...))) and started late after a deschedule. No timed lock is left in the policy header, and the snapshot's
// report wait polls QMutex::tryLock() against the deadline.
TEST(PlaybackAudioStartSession, R12P27A1A2_EveryBoundedWaitPollsOneSteadyDeadline)
{
    const QString h = sourceFile("platform/qt/PlaybackAudioStartPolicy.h");
    ASSERT_FALSE(h.contains(QStringLiteral("try_lock_for")));
    ASSERT_FALSE(h.contains(QStringLiteral("try_lock_until")));
    ASSERT_FALSE(h.contains(QStringLiteral("timed_mutex")));
    ASSERT_FALSE(h.contains(QStringLiteral("msUntil")));
    ASSERT_TRUE(h.contains(QStringLiteral("inline bool tryLockBy( std::chrono::steady_clock::time_point deadline,")));
    for (const char *wait : { "void invalidate()", "bool barrier()", "bool wait( int ms )", "bool holdBy(" })
    {
        const QString body = bodyBetween(h, QLatin1String(wait), QStringLiteral("\n    }\n"));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_TRUE(body.contains(QStringLiteral("tryLockBy(")));
    }
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString snap = bodyBetween(audio, QStringLiteral("bool AudioPlayback::finalSyncOutcomes("), QStringLiteral("\n}\n"));
    ASSERT_FALSE(snap.contains(QStringLiteral("msUntil")));
    ASSERT_TRUE(snap.contains(QStringLiteral("playback_audio_start::tryLockBy( d, [this]() { return m_reportMutex.tryLock(); },")));
}

// r12 (sol adversary pass 27 A1/A2 on 2ff21bc1). TIMING_SWEEP of the steady poll every bounded wait now uses, on a fake steady clock
// (integer microseconds, no sleep): the lock frees at 0..200 ms in 2.5 ms steps against a 100 ms deadline, times a pause slice of
// 0.1, 1 and 5 ms, times a deschedule of 0 or 60 s injected into the first pause (a stalled GUI; and the size of A2's wall-clock step,
// which the steady poll never reads). Oracle (exact, integer): tries run at 0, then after each pause, until a failed try finds the clock
// at or past the deadline; true exactly when some try ran at or after the free time; a false return ends at most one slice past the
// deadline (or at the deschedule's end, when that already passed it) after at most deadline/slice + 2 tries.
TEST(PlaybackAudioStartSession, R12P27A1A2_TryLockBySweepEndsWithinOneSliceOfTheDeadline)
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point origin = Clock::now();
    const long long deadlineUs = 100000;
    int points = 0;
    for (const long long stallUs : { 0LL, 60000000LL })
        for (const long long sliceUs : { 100LL, 1000LL, 5000LL })
            for (long long freeUs = 0; freeUs <= 200000; freeUs += 2500)
            {
                long long t = 0;
                int tries = 0;
                int pauses = 0;
                const bool got = playback_audio_start::tryLockBy(origin + std::chrono::microseconds(deadlineUs),
                    [&]() { ++tries; return t >= freeUs; },
                    [&]() { return origin + std::chrono::microseconds(t); },
                    [&]() { t += sliceUs + (pauses++ == 0 ? stallUs : 0); });
                // the oracle: the try times are 0, then 0 + stall + slice, then one slice apart
                long long tryAt = 0;
                bool expect = false;
                long long endAt = 0;
                int expectTries = 0;
                for (int k = 0;; ++k)
                {
                    ++expectTries;
                    if (tryAt >= freeUs) { expect = true; endAt = tryAt; break; }
                    if (tryAt >= deadlineUs) { endAt = tryAt; break; }
                    tryAt += sliceUs + (k == 0 ? stallUs : 0);
                }
                ASSERT_EQ(expect, got);
                ASSERT_EQ(endAt, t);
                ASSERT_EQ(expectTries, tries);
                if (!got) ASSERT_TRUE(t <= (stallUs > deadlineUs ? stallUs + sliceUs : deadlineUs + sliceUs));
                ASSERT_TRUE(tries <= deadlineUs / sliceUs + 2);
                // no stall: the last try runs at the first slice boundary at or past the deadline, and no lock freeing later is taken
                // (a stalled first pause tries once more after the stall: a late lock, which finalOutcomeSnapshot re-checks)
                if (stallUs == 0) ASSERT_EQ(freeUs <= (deadlineUs + sliceUs - 1) / sliceUs * sliceUs, got);
                ++points;
            }
    ASSERT_EQ(2 * 3 * 81, points);

    // the waits built on it end: a held gate and a held session lock with an expired steady deadline make one try and return false
    playback_audio_start::SyncFinishGate gate;
    gate.enter();
    std::atomic<bool> held { false };
    std::thread other([&]() { held.store(!gate.holdBy(Clock::now(), []() { return Clock::now(); })); });
    other.join();
    ASSERT_TRUE(held.load());
    gate.leave();
    ASSERT_TRUE(gate.holdBy(Clock::now(), []() { return Clock::now(); }));   // free: the first, immediate try takes it
    gate.release();
}

// r11 fix iteration 1 (sol adversary pass 25 A4 on c85eced8): 24 fps; the frame-0 sync's slow reopen is rejected as stale (Drop
// Frame off during it), then Drop Frame on and frame 12 lands in the same Play. The stale report used to fill the Play's slot, so the
// summary read sync_frame=0 seek_frame=-1 sink=stale. A stale report is no audio start: a later one replaces it; a real start is kept.
TEST(PlaybackAudioStartSession, R11P25A4_AStaleReportIsNoAudioStart)
{
    using playback_audio_start::StartReport;
    for (int laterFrames = 1; laterFrames <= 4; ++laterFrames)
    {
        playback_audio_start::FirstReportSlot<StartReport> slot;
        StartReport stale;
        stale.valid = true;
        stale.stale = true;
        stale.sink = "stale";
        stale.syncFrame = 0;
        stale.epoch = slot.epoch();
        slot.store(stale);
        StartReport secondStale = stale;
        secondStale.syncFrame = 6;
        slot.store(secondStale);
        for (int k = 0; k < laterFrames; ++k)
        {
            StartReport landed;
            landed.valid = true;
            landed.handedOver = true;
            landed.sink = "running";
            landed.syncFrame = 12 * (k + 1);
            landed.seekFrame = 12 * (k + 1);
            landed.epoch = slot.epoch();
            slot.store(landed);
        }
        const StartReport kept = slot.read();
        ASSERT_EQ(12, kept.syncFrame);       // the first real start, never the stale one or a later restart
        ASSERT_FALSE(kept.stale);
    }
    const QString policy = sourceFile("platform/qt/PlaybackAudioStartPolicy.h");
    const QString staleReturn = bodyBetween(policy, QStringLiteral("if( !handedOver )"), QStringLiteral("return report;"));
    ASSERT_TRUE(staleReturn.contains(QStringLiteral("report.stale = true;")));
}
