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
#include <climits>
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
    // Both synchronous and deferred presentations call the same guarded consumer.
    const QString consumer = bodyBetween(source, QStringLiteral("void MainWindow::syncAudioAtPresentation("),
                                         QStringLiteral("void MainWindow::finishPresentedFrame("));
    const int handoff = finish.indexOf(QStringLiteral("syncAudioAtPresentation(static_cast<int>(displayFrame), splitFirst);"));
    ASSERT_TRUE(handoff >= 0);
    ASSERT_EQ(0, finish.count(QStringLiteral("m_pAudioPlayback->play()")));
    ASSERT_EQ(1, consumer.count(QStringLiteral("m_pAudioPlayback->play()")));
    ASSERT_EQ(0, consumer.count(QStringLiteral("m_pAudioPlayback->start(")));
    ASSERT_EQ(0, finish.count(QStringLiteral("m_pAudioPlayback->start(")));
    const int legacy = consumer.indexOf(QStringLiteral("if( mlvappPlaybackAudioSyncLegacyRequested() )"));
    const int stop = consumer.indexOf(QStringLiteral("                m_pAudioPlayback->stop();\n"));
    const int jump = consumer.indexOf(QStringLiteral("                m_pAudioPlayback->jumpToPos( syncFrame );\n"));
    const int play = consumer.indexOf(QStringLiteral("                m_pAudioPlayback->play();\n"));
    const int async = consumer.indexOf(QStringLiteral("m_pAudioPlayback->syncAndPlay( static_cast<int>( displayFrame ),"));
    ASSERT_TRUE(legacy >= 0);
    ASSERT_TRUE(stop > legacy);
    ASSERT_TRUE(jump > stop);
    ASSERT_TRUE(play > jump);
    ASSERT_TRUE(async > play); // the else branch
    ASSERT_TRUE(consumer.mid(play, async - play).contains(QStringLiteral("else")));
    // r1 venue leg a702dab3: a sink opened only at Play (0.61 s cold) was still opening at the first present (0.135 s).
    // A settled paused frame keeps it held.
    const int pausedPrepare = finish.indexOf(QStringLiteral(
        "        m_pAudioPlayback->prepare( static_cast<int>( displayFrame ) );"));
    ASSERT_TRUE(pausedPrepare > handoff);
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
        // r13 (sol r12 key B3): wait(0) admits no try past its (already reached) deadline; a short live budget probes the gate now
        const bool passed = stamp.barrier() && finishGate.wait(50);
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
        ASSERT_TRUE(finishGate.wait(1000));                            // left exactly once, whatever the retries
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
// The snapshot swept over {free, gate held by an unfinished sync, report lock held}. (r12, sol pass 27 A1/A2: the msUntil remainder
// sweep left with msUntil itself; the steady poll that replaced it is swept in R13B3_TryLockBy...) r13 (sol r12 key B3): an expired
// deadline admits no try at all, so the free state runs with a live budget and each held state with a short real one (a yield poll,
// no sleep) that runs out while the other holder keeps its lock; the expired case is its own row below (nothing taken, nothing read).
TEST(PlaybackAudioStartSession, R11P25A1A2_OneDeadlineSnapshotOfFinalOutcomes)
{
    using playback_audio_start::SyncFinishGate;
    using playback_audio_start::SyncOutcomeLog;
    using Outcome = SyncOutcomeLog::Outcome;
    using Clock = std::chrono::steady_clock;
    for (int state = 0; state < 4; ++state)   // 0 free, 1 an unfinished sync holds the gate, 2 another holder has the report lock,
    {                                         // 3 free but the deadline already passed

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
        int reads = 0;
        const Clock::time_point deadline = state == 0 ? Clock::now() + std::chrono::hours(1)
                                         : state == 3 ? Clock::now() - std::chrono::milliseconds(1)
                                                      : Clock::now() + std::chrono::milliseconds(20);
        const bool passed = playback_audio_start::finalOutcomeSnapshot(gate, deadline,
            [&](Clock::time_point d)
            {
                return playback_audio_start::tryLockBy(d, [&]() { return reportLock.try_lock(); }, [&]() { reportLock.unlock(); },
                                                       []() { return Clock::now(); }, []() { std::this_thread::yield(); });
            },
            [&]() { reportLock.unlock(); },
            [&]() { ++reads; seen = log.outcome(17); },
            []() { return Clock::now(); });
        phase.store(2);
        holder.join();
        ASSERT_EQ(state == 0, passed);
        ASSERT_EQ(state == 0 ? 1 : 0, reads);   // a snapshot that could not hold both locks inside the deadline reads nothing
        if (passed) ASSERT_TRUE(seen == Outcome::Landed);
        ASSERT_TRUE(gate.wait(1000));   // the snapshot released the gate (r13: wait(0) admits no try)
        ASSERT_TRUE(reportLock.try_lock());   // and the report lock
        reportLock.unlock();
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
        // r13 (sol r12 key B3): a clock already past the deadline takes no gate hold, so no report lock is tried either
        ASSERT_EQ(offsetMs <= 0 ? 1 : 0, locks);
        ASSERT_EQ(locks, unlocks);          // the report lock is released whenever it was taken
        ASSERT_TRUE(gate.wait(1000));       // and so is the gate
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
            ASSERT_TRUE(gate.wait(1000));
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

// r13 (sol r12 key B3 on 087255fa): the r12 poll tried first and checked the clock only after a FAILED try, so a GUI resumed at 120 ms
// against a 100 ms deadline took the free finish gate (and could then be descheduled holding it while a worker commit waited), and a
// try after a yield past the deadline succeeded too; the r12 sweep accepted that late acquisition. Now the clock is read before every
// try, and a lock taken past the deadline is let go at once. The schedule harness below drives tryLockBy (and readBy, for B1) on a
// fake steady clock in integer microseconds; a stall (the thread descheduled) is injected at one position per run:
//   0 before the first check (resumed late before its first try), 1 between a check and the first try, 2 between a successful
//   take and the post-take check, 3 inside the first pause, 4 inside the read (readBy only).
namespace r13_sched
{
struct Run
{
    bool got = false;
    long long endUs = 0;              // the fake clock when the call returned
    int tries = 0;
    int takes = 0;
    int unlocks = 0;
    int reads = 0;
    bool held = false;                // still held after the call
    bool tryAfterLateCheck = false;   // a try issued after a check that read past the deadline
    bool readUnheld = false;          // a read ran without the lock
    long long readEndUs = -1;         // the clock when the read ended
};

template <typename Call>
Run drive(long long deadlineUs, long long sliceUs, int pos, long long freeUs, long long stallUs, Call &&call)
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point origin = Clock::time_point() + std::chrono::hours(1);
    Run r;
    long long t = pos == 0 ? stallUs : 0;
    long long lastRead = LLONG_MIN;
    bool firstTry = true, firstTake = true, firstPause = true;
    auto now = [&]() { lastRead = t; return origin + std::chrono::microseconds(t); };
    auto tryLock = [&]()
    {
        if (pos == 1 && firstTry) t += stallUs;
        firstTry = false;
        ++r.tries;
        if (lastRead > deadlineUs) r.tryAfterLateCheck = true;
        if (t < freeUs) return false;
        r.held = true;
        ++r.takes;
        if (pos == 2 && firstTake) t += stallUs;
        firstTake = false;
        return true;
    };
    auto unlock = [&]() { r.held = false; ++r.unlocks; };
    auto pause = [&]() { t += sliceUs + (pos == 3 && firstPause ? stallUs : 0); firstPause = false; };
    auto read = [&]()
    {
        if (!r.held) r.readUnheld = true;
        ++r.reads;
        if (pos == 4) t += stallUs;
        r.readEndUs = t;
    };
    r.got = call(origin + std::chrono::microseconds(deadlineUs), tryLock, unlock, now, pause, read);
    r.endUs = t;
    return r;
}

// the specification, step by step: check, try, (take: check again), else pause; a take kept only when the clock is inside
inline bool oracle(long long deadlineUs, long long sliceUs, int pos, long long freeUs, long long stallUs, bool withRead,
                   long long *endUs, int *tries)
{
    long long t = pos == 0 ? stallUs : 0;
    bool first = true;
    *tries = 0;
    for (;;)
    {
        if (t > deadlineUs) { *endUs = t; return false; }
        if (pos == 1 && *tries == 0) t += stallUs;
        ++*tries;
        if (t >= freeUs)
        {
            if (pos == 2) t += stallUs;
            if (t > deadlineUs) { *endUs = t; return false; }
            if (withRead && pos == 4) t += stallUs;
            *endUs = t;
            return t <= deadlineUs;
        }
        t += sliceUs + (pos == 3 && first ? stallUs : 0);
        first = false;
    }
}
}   // namespace r13_sched

// TIMING_SWEEP (r13, B3): tryLockBy over deadline {5 ms (the report wait), 100 ms (the barrier)} x pause slice {0.1, 1, 5} ms x stall
// position {0..3} x lock free time 0..2*deadline in 41 steps x stall 0..2*deadline in 41 steps (40344 points), against the contract:
// no try after a check past the deadline; true only with the lock held at a clock at or before the deadline (sol's 120 ms resume and
// its 99 / 100.5 / 101 ms yield both fail this on the r12 poll); false always with the lock released; the call ends at most one slice
// past the deadline plus the injected stall, after at most deadline/slice + 2 tries; and the exact step-by-step oracle.
TEST(PlaybackAudioStartSession, R13B3_TryLockByAdmitsNothingAfterItsDeadline)
{
    int points = 0;
    int lateResumes = 0;
    for (const long long deadlineUs : { 5000LL, 100000LL })
        for (const long long sliceUs : { 100LL, 1000LL, 5000LL })
            for (int pos = 0; pos <= 3; ++pos)
                for (int fi = 0; fi <= 40; ++fi)
                    for (int si = 0; si <= 40; ++si)
                    {
                        const long long freeUs = 2 * deadlineUs * fi / 40;
                        const long long stallUs = 2 * deadlineUs * si / 40;
                        const r13_sched::Run r = r13_sched::drive(deadlineUs, sliceUs, pos, freeUs, stallUs,
                            [](auto d, auto &tryLock, auto &unlock, auto &now, auto &pause, auto &)
                            { return playback_audio_start::tryLockBy(d, tryLock, unlock, now, pause); });
                        ASSERT_FALSE(r.tryAfterLateCheck);
                        ASSERT_EQ(r.got, r.held);                        // true: held; false: released
                        ASSERT_EQ(r.got ? 1 : 0, r.takes - r.unlocks);
                        if (r.got) ASSERT_TRUE(r.endUs <= deadlineUs);   // never kept past the deadline
                        ASSERT_TRUE(r.endUs <= deadlineUs + sliceUs + stallUs);
                        if (stallUs == 0) ASSERT_TRUE(r.endUs <= deadlineUs + sliceUs);
                        ASSERT_TRUE(r.tries <= deadlineUs / sliceUs + 2);
                        long long endUs = 0;
                        int tries = 0;
                        ASSERT_EQ(r13_sched::oracle(deadlineUs, sliceUs, pos, freeUs, stallUs, false, &endUs, &tries), r.got);
                        ASSERT_EQ(endUs, r.endUs);
                        ASSERT_EQ(tries, r.tries);
                        if (pos == 0 && stallUs > deadlineUs) { ASSERT_EQ(0, r.tries); ++lateResumes; }   // sol's 120 ms resume
                        ++points;
                    }
    ASSERT_EQ(2 * 3 * 4 * 41 * 41, points);
    ASSERT_TRUE(lateResumes > 0);

    // sol's two literal schedules (100 ms deadline): resumed at 120 ms with the gate free: nothing taken. A failed try at 99 ms, the
    // lock free at 100.5 ms, the yield back at 101 ms: no retry.
    {
        const r13_sched::Run r = r13_sched::drive(100000, 1000, 0, 0, 120000,
            [](auto d, auto &tryLock, auto &unlock, auto &now, auto &pause, auto &)
            { return playback_audio_start::tryLockBy(d, tryLock, unlock, now, pause); });
        ASSERT_FALSE(r.got);
        ASSERT_EQ(0, r.takes);
    }
    {
        const r13_sched::Run r = r13_sched::drive(100000, 2000, 0, 100500, 99000,
            [](auto d, auto &tryLock, auto &unlock, auto &now, auto &pause, auto &)
            { return playback_audio_start::tryLockBy(d, tryLock, unlock, now, pause); });
        ASSERT_FALSE(r.got);
        ASSERT_EQ(1, r.tries);
        ASSERT_EQ(0, r.takes);
    }

    // the waits built on it: a held gate with an expired steady deadline is refused; a free gate with a live one is taken at once;
    // a free gate with an expired deadline is not taken (r13)
    using Clock = std::chrono::steady_clock;
    playback_audio_start::SyncFinishGate gate;
    gate.enter();
    std::atomic<bool> held { false };
    std::thread other([&]() { held.store(!gate.holdBy(Clock::now(), []() { return Clock::now(); })); });
    other.join();
    ASSERT_TRUE(held.load());
    gate.leave();
    ASSERT_FALSE(gate.holdBy(Clock::now() - std::chrono::milliseconds(1), []() { return Clock::now(); }));
    ASSERT_TRUE(gate.holdBy(Clock::now() + std::chrono::hours(1), []() { return Clock::now(); }));
    gate.release();
    ASSERT_TRUE(gate.wait(1000));
}

// TIMING_SWEEP (r13, sol r12 key B1 on 087255fa): the GUI's report reads (syncOutcome, landedSync, startReport) use readBy: the read runs
// only under a lock tryLockBy took inside the deadline, and is kept only when it ENDED inside it. Sol's literal schedule: a 5 ms wait,
// the worker frees the lock at 12 ms, the GUI resumes at 20 ms inside its try: the outcome is Pending (not read as Landed). Swept like
// R13B3 with the read stall position 4 added (50430 points): reads only under the lock; the lock released every time; true exactly when
// the read ended at or before the deadline (the exact oracle).
TEST(PlaybackAudioStartSession, R13B1_AReportReadPastItsDeadlineIsDiscarded)
{
    int points = 0;
    for (const long long deadlineUs : { 5000LL, 100000LL })
        for (const long long sliceUs : { 100LL, 1000LL, 5000LL })
            for (int pos = 0; pos <= 4; ++pos)
                for (int fi = 0; fi <= 40; ++fi)
                    for (int si = 0; si <= 40; ++si)
                    {
                        const long long freeUs = 2 * deadlineUs * fi / 40;
                        const long long stallUs = 2 * deadlineUs * si / 40;
                        const r13_sched::Run r = r13_sched::drive(deadlineUs, sliceUs, pos, freeUs, stallUs,
                            [](auto d, auto &tryLock, auto &unlock, auto &now, auto &pause, auto &read)
                            { return playback_audio_start::readBy(d, tryLock, unlock, read, now, pause); });
                        ASSERT_FALSE(r.tryAfterLateCheck);
                        ASSERT_FALSE(r.readUnheld);
                        ASSERT_FALSE(r.held);                    // released either way
                        ASSERT_EQ(r.takes, r.unlocks);
                        if (r.got) ASSERT_TRUE(r.reads == 1 && r.readEndUs <= deadlineUs);
                        long long endUs = 0;
                        int tries = 0;
                        ASSERT_EQ(r13_sched::oracle(deadlineUs, sliceUs, pos, freeUs, stallUs, true, &endUs, &tries), r.got);
                        ASSERT_EQ(endUs, r.endUs);
                        ASSERT_EQ(tries, r.tries);
                        ++points;
                    }
    ASSERT_EQ(2 * 3 * 5 * 41 * 41, points);
    {   // sol's B1 repro: free at 12 ms, the GUI's first try resumed at 20 ms (stall inside the try), 5 ms deadline: Pending
        const r13_sched::Run r = r13_sched::drive(5000, 100, 1, 12000, 20000,
            [](auto d, auto &tryLock, auto &unlock, auto &now, auto &pause, auto &read)
            { return playback_audio_start::readBy(d, tryLock, unlock, read, now, pause); });
        ASSERT_FALSE(r.got);
        ASSERT_EQ(0, r.reads);
        ASSERT_EQ(1, r.takes);
        ASSERT_EQ(1, r.unlocks);
    }

    // the production wiring: no timed QMutex::tryLock( ms ) is left on the report mutex; the reads go through readBy and the
    // write and the release through tryLockBy, on one kReportWaitMs steady deadline
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    ASSERT_EQ(audio.count(QStringLiteral("m_reportMutex.tryLock(")), audio.count(QStringLiteral("m_reportMutex.tryLock()")));
    ASSERT_FALSE(audio.contains(QStringLiteral("tryLock( kReportWaitMs )")));
    for (const char *reader : { "AudioPlayback::syncOutcome( quint64 ticket ) const", "AudioPlayback::LandedSync AudioPlayback::landedSync() const",
                                "AudioPlayback::StartReport AudioPlayback::startReport() const" })
    {
        const QString body = bodyBetween(audio, QLatin1String(reader), QStringLiteral("\n}\n"));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_TRUE(body.contains(QStringLiteral("readReportBy( reportDeadline(),")));
    }
    for (const char *locker : { "void AudioPlayback::releaseSyncOutcome( quint64 ticket )", "void AudioPlayback::noteLegacyStart(" })
    {
        const QString body = bodyBetween(audio, QLatin1String(locker), QStringLiteral("\n}\n"));
        ASSERT_FALSE(body.isEmpty());
        ASSERT_TRUE(body.contains(QStringLiteral("lockReportBy(")));
    }
    ASSERT_TRUE(audio.contains(QStringLiteral("return playback_audio_start::readBy( deadline, [this]() { return m_reportMutex.tryLock(); }, [this]() { m_reportMutex.unlock(); },")));
}

// r13 (sol r12 key B2 on 087255fa): 25 fps, Drop Frame on, watched ticket 41 opened its gate once and the worker is paused before its
// post-open clock read. Stop: on_actionPlay_toggled( false ) ran the smoke end's barrier BEFORE on_actionPlay_triggered's stop()
// invalidated the session, so the retry the barrier waited out passed runIfCurrent and opened the gate again after Play was
// unchecked. Now the toggle invalidates the sync session first. The order is read from MainWindow.cpp and replayed on the policy
// pieces: the worker's retry runs while the barrier waits on the finish gate; zero new opens after the stop.
TEST(PlaybackAudioStartSession, R13B2_StopFencesTheSyncSessionBeforeTheSmokeBarrier)
{
    const QString mw = sourceFile("platform/qt/MainWindow.cpp");
    const QString toggled = bodyBetween(mw, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"), QStringLiteral("\n}\n"));
    ASSERT_FALSE(toggled.isEmpty());
    const int stopBlock = toggled.indexOf(QStringLiteral("if( !checked )\n    {"));
    // r13 fix iteration 1 (adversary pass r13 A1 on 662f165c): the fence is the toggle's FIRST statement (no GUI work between Play
    // turning off and it), and Stop and the clip end fence again before they uncheck Play
    const int fenceAt = toggled.indexOf(QStringLiteral("if( !checked && m_pAudioPlayback ) m_pAudioPlayback->invalidateSyncSession();"));
    const int firstWorkAt = toggled.indexOf(QStringLiteral("invalidatePlaybackPrepForDisplayChange("));
    const int barrierAt = toggled.indexOf(QStringLiteral("finishPlaybackSmokeTelemetry( \"play-stop\" );"), stopBlock);
    ASSERT_TRUE(stopBlock >= 0 && barrierAt > stopBlock);
    const bool fenceFirst = fenceAt >= 0 && fenceAt < firstWorkAt && fenceAt < barrierAt;
    const QString stopAction = bodyBetween(mw, QStringLiteral("void MainWindow::on_actionStop_triggered()"), QStringLiteral("\n}\n"));
    const int stopFence = stopAction.indexOf(QStringLiteral("if( m_pAudioPlayback ) m_pAudioPlayback->invalidateSyncSession();"));
    ASSERT_TRUE(stopFence > 0 && stopFence < stopAction.indexOf(QStringLiteral("ui->actionPlay->setChecked( false );")));
    const int clipEndAt = mw.indexOf(QStringLiteral("//Stop on last frame of clip"));
    const int clipEndFence = mw.indexOf(QStringLiteral("m_pAudioPlayback->invalidateSyncSession();"), clipEndAt);
    ASSERT_TRUE(clipEndAt > 0 && clipEndFence > clipEndAt
                && clipEndFence < mw.indexOf(QStringLiteral("ui->actionPlay->setChecked( false );"), clipEndAt));

    using playback_audio_start::SessionStamp;
    using playback_audio_start::SyncFinishGate;
    using playback_audio_start::SyncOutcomeLog;
    using Clock = std::chrono::steady_clock;
    SessionStamp stamp;
    SyncFinishGate gate;
    SyncOutcomeLog log;
    std::mutex reportLock;
    const std::uint64_t session = stamp.current();
    const std::uint64_t ticket = 41;
    std::atomic<int> opens { 0 };
    std::atomic<int> opensAfterStop { 0 };
    std::atomic<bool> stopped { false };
    std::atomic<int> phase { 0 };
    auto commit = [&]()
    {
        return stamp.runIfCurrent(session, [&]()
        {
            gate.enter();
            ++opens;
            if (stopped.load()) ++opensAfterStop;
            std::lock_guard<std::mutex> lock(reportLock);
            log.watch(ticket);
            log.noteCommit(ticket);
        });
    };
    std::thread worker([&]()
    {
        commit();                                                 // the first open
        phase.store(1);
        while (phase.load() < 2) std::this_thread::yield();       // paused before the post-open clock read, until the barrier waits
        commit();                                                 // the late-open retry
        {
            std::lock_guard<std::mutex> lock(reportLock);
            log.finish(ticket);
        }
        gate.leave();
    });
    while (phase.load() < 1) std::this_thread::yield();
    // Stop (the toggle): play off, then the fence (when it comes first), then the barrier; the worker resumes inside the barrier
    stopped.store(true);
    if (fenceFirst) stamp.invalidate();
    std::vector<SyncOutcomeLog::Outcome> outcomes;
    const bool passed = playback_audio_start::finalOutcomeSnapshot(gate, Clock::now() + std::chrono::hours(1),
        [&](Clock::time_point d)
        {
            return playback_audio_start::tryLockBy(d, [&]() { return reportLock.try_lock(); }, [&]() { reportLock.unlock(); },
                                                   []() { return Clock::now(); }, []() { std::this_thread::yield(); });
        },
        [&]() { reportLock.unlock(); },
        [&]() { outcomes.push_back(log.outcome(ticket)); },
        [&]()
        {
            phase.store(2);   // the worker resumes once the barrier is under way (its first clock read)
            return Clock::now();
        });
    worker.join();
    if (!fenceFirst) stamp.invalidate();   // the transport stop()'s invalidate, after the barrier (the r12 order)
    ASSERT_TRUE(passed);
    ASSERT_EQ(0, opensAfterStop.load());   // no new PCM after Play was unchecked
    ASSERT_EQ(1, opens.load());
    ASSERT_TRUE(fenceFirst);
    // the transport stop path still invalidates and queues the silence after the toggle
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString stop = bodyBetween(audio, QStringLiteral("void AudioPlayback::stop()"), QStringLiteral("\n}\n"));
    ASSERT_TRUE(stop.contains(QStringLiteral("m_session.invalidate();")));
    const QString header = sourceFile("platform/qt/AudioPlayback.h");
    ASSERT_TRUE(header.contains(QStringLiteral("void invalidateSyncSession( void ) { m_session.invalidate(); }")));
    // r13 fix iteration 1 (pass r13 A1, second schedule): a retry past its check when the fence lands opens a FENCED gate. The held
    // sink's gate is fenced on the session generation, and the commit arms the generation it checked before the open.
    ASSERT_TRUE(audio.contains(QStringLiteral("m_gate->setFence( m_owner.m_session.generationSource() );")));
    ASSERT_TRUE(audio.contains(QStringLiteral("if( m_gate ) m_gate->openAt( m_gate->bytesForMs( contentMs ), m_openGeneration );")));
    const QString commitBody = bodyBetween(audio, QStringLiteral("return m_session.runIfCurrent( session, [&]()"), QStringLiteral("} );"));
    const int armAt = commitBody.indexOf(QStringLiteral("if( m_pHeldSink ) m_pHeldSink->armOpenGeneration( session );"));
    ASSERT_TRUE(armAt > 0 && armAt < commitBody.indexOf(QStringLiteral("handOver();")));
}

// r13 fix iteration 2 (adversary pass r13-2 A2 on fa3efbf4): watched resync ticket 42 committed (noteCommit: Landed, not final), the
// worker was descheduled, both Stop fences landed, and the worker then finished: the gate it opened is fenced (zero bytes served), yet
// finish() made the earlier Landed final and the smoke settle charged the booking (audio_resyncs + 1); the stale handover also took
// the Play's first-start report. Now an outcome whose session a stop outdated is noted final NotLanded (refunded), and its report
// is stale (replaced by the next real start). Replayed on the policy log, then the production branch pinned.
TEST(PlaybackAudioStartSession, R13P2A2_AHandoverAStopOutdatedIsNeverCharged)
{
    using playback_audio_start::SyncOutcomeLog;
    using Outcome = SyncOutcomeLog::Outcome;
    for (int stopped = 0; stopped <= 1; ++stopped)
    {
        SyncOutcomeLog log;
        log.watch(42);
        log.noteCommit(42);                               // the commit opened the (to be fenced) gate
        ASSERT_TRUE(log.outcome(42) == Outcome::Pending);  // in flight until the outcome
        if (stopped) log.note(42, false);                  // the r13 branch: outdated before its outcome
        else log.finish(42);                               // still current: the retained open is the landing
        ASSERT_TRUE(log.outcome(42) == (stopped ? Outcome::NotLanded : Outcome::Landed));
        log.release(42);
    }
    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString outcome = bodyBetween(audio, QStringLiteral("void AudioPlayback::noteSyncOutcome("), QStringLiteral("\n}\n"));
    const int curAt = outcome.indexOf(QStringLiteral("const bool sessionCurrent = m_session.isCurrent( session );"));
    const int pcmAt = outcome.indexOf(QStringLiteral("const bool deliveredPcm = m_pHeldSink && ( m_pHeldSink->ticketServedContentBytes() > 0 );"));
    const int fenceAt = outcome.indexOf(QStringLiteral("const bool fencedNoAudio = report.handedOver && !report.stale && !sessionCurrent && !deliveredPcm;"));
    const int staleAt = outcome.indexOf(QStringLiteral("else if( !landed ) m_syncOutcomes.note( ticket, false );"));
    ASSERT_TRUE(curAt > 0 && pcmAt > curAt && fenceAt > pcmAt);
    ASSERT_TRUE(fenceAt < outcome.indexOf(QStringLiteral("if( report.valid ) m_report.store( report );")));
    ASSERT_TRUE(outcome.contains(QStringLiteral("report.stale = true;")));
    ASSERT_TRUE(staleAt > 0 && staleAt < outcome.indexOf(QStringLiteral("else m_syncOutcomes.finish( ticket );")));
    ASSERT_TRUE(audio.contains(QStringLiteral("noteSyncOutcome( ticket, watch, session, report );")));
    ASSERT_TRUE(audio.contains(QStringLiteral("if( m_pHeldSink ) m_pHeldSink->beginTicketCommit();")));
}

// r15: a failed frame-0 open (valid=true, handedOver=false, stale=false) must not block a later real landed start in the same Play,
// and toggling Drop Frame off while playing pre-fences the audio session before prep/label work.
TEST(PlaybackAudioStartSession, R15_FailedFrameZeroYieldsToLaterStartAndDropFrameOffPreFences)
{
    using playback_audio_start::StartReport;
    playback_audio_start::FirstReportSlot<StartReport> slot;
    StartReport failed;
    failed.valid = true;
    failed.handedOver = false;
    failed.stale = false;
    failed.sink = "failed";
    failed.syncFrame = 0;
    failed.epoch = slot.epoch();
    slot.store(failed);
    ASSERT_EQ(0, slot.read().syncFrame);
    ASSERT_FALSE(slot.read().handedOver);
    StartReport landed;
    landed.valid = true;
    landed.handedOver = true;
    landed.stale = false;
    landed.sink = "running";
    landed.syncFrame = 24;
    landed.seekFrame = 24;
    landed.epoch = slot.epoch();
    slot.store(landed);
    ASSERT_EQ(24, slot.read().syncFrame);
    ASSERT_TRUE(slot.read().handedOver);
    StartReport later = landed;
    later.syncFrame = 48;
    slot.store(later);
    ASSERT_EQ(24, slot.read().syncFrame); // first real start is kept
    const QString mw = sourceFile("platform/qt/MainWindow.cpp");
    const QString dfToggle = bodyBetween(mw, QStringLiteral("connect( ui->actionDropFrameMode,"), QStringLiteral("updatePlaybackInfoLabel();"));
    const int preFence = dfToggle.indexOf(QStringLiteral("m_pAudioPlayback->invalidateSyncSession();"));
    const int prep = dfToggle.indexOf(QStringLiteral("invalidatePlaybackPrepForDisplayChange("));
    ASSERT_TRUE(preFence > 0 && preFence < prep);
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

// AUDIO-SYNC-ANTI-DOUBLING-1: missing, empty, truncated, or malformed audio headers are rejected cleanly without
// divide-by-zero or integer overflow, and valid odd-length buffers are aligned down to whole frames.
TEST(PlaybackAudioStartPolicy, CorruptedAudio_FormatValidationAndOverflowSafeOffsets)
{
    using playback_audio_start::AudioFormatSpec;
    using playback_audio_start::AudioFormatValidation;
    using playback_audio_start::frameToByteOffset;
    using playback_audio_start::validateAudioFormat;

    std::uint8_t dummy[1024] = {};
    auto validBase = [&]()
    {
        AudioFormatSpec s;
        s.hasAudioFlag = true;
        s.data = dummy;
        s.sizeBytes = sizeof(dummy);
        s.sampleRate = 48000;
        s.channels = 2;
        s.bitsPerSample = 16;
        s.frameRate = 24.0;
        return s;
    };

    // Valid baseline
    {
        const AudioFormatValidation v = validateAudioFormat(validBase());
        ASSERT_TRUE(v.valid);
        ASSERT_EQ(4, v.bytesPerFrame);
        ASSERT_EQ(static_cast<std::uint64_t>(1024), v.alignedSizeBytes);
    }

    // Odd-length valid buffer truncates cleanly to whole frames
    {
        AudioFormatSpec s = validBase();
        s.sizeBytes = 1003;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_TRUE(v.valid);
        ASSERT_EQ(static_cast<std::uint64_t>(1000), v.alignedSizeBytes);
    }

    // Missing audio flag
    {
        AudioFormatSpec s = validBase();
        s.hasAudioFlag = false;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("no_audio"), std::string(v.reason));
    }

    // Null pointer / zero-byte buffer
    {
        AudioFormatSpec s = validBase();
        s.data = nullptr;
        ASSERT_FALSE(validateAudioFormat(s).valid);
        s = validBase();
        s.sizeBytes = 0;
        ASSERT_FALSE(validateAudioFormat(s).valid);
    }

    // Truncated shorter than 1 frame
    {
        AudioFormatSpec s = validBase();
        s.sizeBytes = 3;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("truncated_buffer"), std::string(v.reason));
    }

    // Corrupted sample rate (0, too low, absurdly high)
    for (std::uint32_t badRate : { 0u, 100u, 7999u, 384001u, 0xffffffffu })
    {
        AudioFormatSpec s = validBase();
        s.sampleRate = badRate;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("invalid_sample_rate"), std::string(v.reason));
    }

    // Corrupted channel count (0, > 8)
    for (std::uint16_t badCh : { std::uint16_t(0), std::uint16_t(9), std::uint16_t(65535) })
    {
        AudioFormatSpec s = validBase();
        s.channels = badCh;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("invalid_channels"), std::string(v.reason));
    }

    // Corrupted bits per sample (0, non-byte-aligned, unsupported)
    for (std::uint16_t badBps : { std::uint16_t(0), std::uint16_t(7), std::uint16_t(12), std::uint16_t(24), std::uint16_t(32) })
    {
        AudioFormatSpec s = validBase();
        s.bitsPerSample = badBps;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("invalid_bits_per_sample"), std::string(v.reason));
    }

    // Non-PCM WAVI.format (0=unset/corrupt, 3=IEEE float, 6=alaw, 7=mulaw, 65535=garbage)
    for (std::uint16_t badFmt : { std::uint16_t(0), std::uint16_t(3), std::uint16_t(6), std::uint16_t(7), std::uint16_t(65535) })
    {
        AudioFormatSpec s = validBase();
        s.audioFormat = badFmt;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("unsupported_audio_format"), std::string(v.reason));
    }

    // Corrupted video frame rate (0, negative, NaN, Inf)
    for (double badFps : { 0.0, -24.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity() })
    {
        AudioFormatSpec s = validBase();
        s.frameRate = badFps;
        const AudioFormatValidation v = validateAudioFormat(s);
        ASSERT_FALSE(v.valid);
        ASSERT_EQ(std::string("invalid_frame_rate"), std::string(v.reason));
    }

    // Overflow-safe frameToByteOffset: normal, negative, div-by-zero, and 32-bit-overflowing frame indices
    ASSERT_EQ(static_cast<std::int64_t>(0), frameToByteOffset(-10, 48000, 4, 24.0, 192000));
    ASSERT_EQ(static_cast<std::int64_t>(0), frameToByteOffset(10, 48000, 4, 0.0, 192000));
    ASSERT_EQ(static_cast<std::int64_t>(0), frameToByteOffset(10, 48000, 0, 24.0, 192000));
    ASSERT_EQ(static_cast<std::int64_t>(192000), frameToByteOffset(24, 48000, 4, 24.0, 384000));
    // Frame 100000 at 48 kHz would overflow 32-bit int (frame * sampleRate = 4.8e9); must compute exact 64-bit byte offset!
    const std::uint64_t hugeBuf = 1000000000ULL;
    ASSERT_EQ(static_cast<std::int64_t>(800000000LL), frameToByteOffset(100000, 48000, 4, 24.0, hugeBuf));
    // Past EOF clamps cleanly to aligned buffer size
    ASSERT_EQ(static_cast<std::int64_t>(192000), frameToByteOffset(std::numeric_limits<int>::max(), 384000, 4, 24.0, 192000));
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r2: wall-clock stall watchdog catches a frozen audio device even with a full ring
// (where served - processed stays == ringCapMs forever), while pauses/stops/EOF never falsely trip it.
TEST(PlaybackAudioStartPolicy, R2_SinkProgressWatchdogDetectsFullRingFreezeAndResetsCleanly)
{
    using playback_audio_start::SinkProgressWatchdog;
    SinkProgressWatchdog wd;
    ASSERT_FALSE(wd.stalled());

    // Normal advancing processedUSecs() never stalls
    ASSERT_FALSE(wd.observe(true, 100.0, 1000.0));
    ASSERT_FALSE(wd.observe(true, 300.0, 1200.0));
    ASSERT_FALSE(wd.observe(true, 500.0, 1400.0));
    ASSERT_FALSE(wd.stalled());

    // Pause / EOF (active=false) disarms without tripping even across a 5 s pause
    ASSERT_FALSE(wd.observe(false, 500.0, 1500.0));
    ASSERT_FALSE(wd.observe(false, 500.0, 6500.0));
    ASSERT_FALSE(wd.stalled());

    // Resume, then device freezes at processedMs=500.0 with full ring: < 750 ms stays armed, >= 750 ms latches stalled!
    ASSERT_FALSE(wd.observe(true, 500.0, 7000.0));
    ASSERT_FALSE(wd.observe(true, 500.0, 7400.0));
    ASSERT_FALSE(wd.observe(true, 500.0, 7749.0));
    ASSERT_FALSE(wd.stalled());
    ASSERT_TRUE(wd.observe(true, 500.0, 7750.0));
    ASSERT_TRUE(wd.stalled());
    // Stays latched until explicitly reset (e.g. seek/new handover/stop/init)
    ASSERT_TRUE(wd.observe(true, 600.0, 8000.0));
    wd.reset();
    ASSERT_FALSE(wd.stalled());
    ASSERT_FALSE(wd.observe(true, 600.0, 8100.0));
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r3: Play/Stop on silent or rejected-audio clips must never early-return before stop(),
// and AudioPlayback's stall watchdog must stay active across IdleState while the gate is open before EOF.
TEST(PlaybackAudioStartWiring, R3_PlayStopNeverEarlyReturnsOnInvalidAudioAndWatchdogPollsIdleState)
{
    const QString mainWindow = sourceFile("platform/qt/MainWindow.cpp");
    const QString play = bodyBetween(mainWindow,
                                     QStringLiteral("void MainWindow::on_actionPlay_triggered(bool checked)"),
                                     QStringLiteral("void MainWindow::applyEffectiveDualIsoPlaybackSettings( void )"));
    ASSERT_FALSE(play.isEmpty());
    // No early return for invalid audio before the Stop branch
    const int stopBranch = play.indexOf(QStringLiteral("if( !checked )"));
    ASSERT_TRUE(stopBranch >= 0);
    const QString beforeStop = play.left(stopBranch);
    ASSERT_FALSE(beforeStop.contains(QStringLiteral("hasValidAudio")));
    // Audio-start branch is strictly gated on hasValidAudio()
    ASSERT_TRUE(play.mid(stopBranch).contains(QStringLiteral("else if( m_pAudioPlayback && m_pAudioPlayback->hasValidAudio() )")));

    const QString audio = sourceFile("platform/qt/AudioPlayback.cpp");
    const QString poll = bodyBetween(audio,
                                     QStringLiteral("void AudioPlayback::pollStallWatchdogNow()"),
                                     QStringLiteral("//Row A, at a present:"));
    ASSERT_FALSE(poll.isEmpty());
    ASSERT_TRUE(poll.contains(QStringLiteral("isOpenBeforeEof()")));
    ASSERT_TRUE(poll.contains(QStringLiteral("isRunningOrIdleBeforeEof()")));
    ASSERT_TRUE(audio.contains(QStringLiteral("st == QAudio::ActiveState || st == QAudio::IdleState")));
}
