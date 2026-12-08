// PLAYBACK-STARTUP-WAIT-PREWARM-1 r2: the device the audio sink pulls from (PlaybackAudioGate.h) and the bounded
// hand-back and join of the audio thread (PlaybackWorkerJoin.h). Qt 6.10 pulls a sink's device only for what
// bytesAvailable() reports, so a closed gate keeps the sink running on silence with nothing of the clip consumed.
#include "../common/minitest.h"

#include "../../platform/qt/PlaybackAudioGate.h"
#include "../../platform/qt/PlaybackWorkerJoin.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QThread>

#include <atomic>
#include <cstdint>
#include <vector>

namespace
{

// 48 kHz stereo 16-bit: 4 bytes a frame, 192 bytes a millisecond; every byte holds its own index (mod 256)
QByteArray content(int ms)
{
    QByteArray bytes(ms * 192, '\0');
    for (int i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i & 0xff);
    return bytes;
}

} // namespace

TEST(PlaybackAudioGate, AClosedGateServesOnlyItsPrimeOfZeros)
{
    PlaybackAudioGate gate(content(1000), 4, 48000);
    ASSERT_TRUE(gate.isSequential());
    ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable())); // never opened: nothing for the sink to pull
    gate.closeGate(gate.bytesForMs(100.0));
    ASSERT_EQ(19200, static_cast<int>(gate.bytesAvailable()));
    char buffer[32768];
    ASSERT_EQ(19200, static_cast<int>(gate.read(buffer, sizeof(buffer))));
    for (int i = 0; i < 19200; ++i) ASSERT_EQ(0, static_cast<int>(buffer[i]));
    ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
    ASSERT_EQ(0, static_cast<int>(gate.read(buffer, sizeof(buffer))));
    ASSERT_EQ(19200, static_cast<int>(gate.servedBytes()));
    ASSERT_NEAR(100.0, gate.msForBytes(gate.servedBytes()), 1e-9);
}

TEST(PlaybackAudioGate, OpeningServesTheContentFromAFrameAndTellsTheSinkAtOnce)
{
    PlaybackAudioGate gate(content(1000), 4, 48000);
    gate.closeGate(gate.bytesForMs(100.0));
    int readyRead = 0;
    QObject::connect(&gate, &QIODevice::readyRead, [&readyRead]() { ++readyRead; });
    gate.openAt(gate.bytesForMs(250.0) + 3); // rounded down to the frame
    ASSERT_EQ(1, readyRead);
    ASSERT_TRUE(gate.gateOpen());
    ASSERT_EQ(48000, static_cast<int>(gate.position()));
    ASSERT_EQ(192000 - 48000, static_cast<int>(gate.bytesAvailable())); // the unpulled prime is dropped
    char buffer[8];
    ASSERT_EQ(8, static_cast<int>(gate.read(buffer, 8)));
    ASSERT_EQ(48000 & 0xff, static_cast<unsigned char>(buffer[0]));
    ASSERT_EQ(48008, static_cast<int>(gate.position()));
}

TEST(PlaybackAudioGate, PositionsAreClampedAndSilenceStopsTheContent)
{
    PlaybackAudioGate gate(content(10), 4, 48000);
    gate.openAt(-400);
    ASSERT_EQ(0, static_cast<int>(gate.position()));
    gate.openAt(gate.bytesForMs(5000.0)); // past the end: silence, never a read past the content
    ASSERT_EQ(1920, static_cast<int>(gate.position()));
    ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
    gate.openAt(0);
    gate.closeGate(0);                    // pause: nothing more of the clip moves
    ASSERT_FALSE(gate.gateOpen());
    ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
    ASSERT_EQ(0, static_cast<int>(gate.bytesForMs(-3.0)));
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r13 fix iteration 1 (adversary pass r13 A1 on 662f165c): 25 fps, Drop Frame on, watched ticket 41's
// late-open retry passed its session check (generation 7), the worker was descheduled, Stop published generation 8, and the retry's
// open landed after it. The gate is fenced on the session generation: an open made under a generation a stop has since replaced
// serves nothing and offers nothing (Qt pulls only what bytesAvailable() reports), whenever the open landed; a sync of the new
// session (opened under 8) plays. Swept over the open landing before or after the stop, for every read size.
TEST(PlaybackAudioGate, R13A1_AnOpenAStopOutdatedServesNoFreshPcm)
{
    for (int stopBeforeOpen = 0; stopBeforeOpen <= 1; ++stopBeforeOpen)
        for (int readBytes : { 4, 64, 1920, 32768 })
        {
            std::atomic<std::uint64_t> generation { 7 };
            PlaybackAudioGate gate(content(1000), 4, 48000);
            gate.setFence(&generation);
            gate.closeGate(gate.bytesForMs(100.0));
            if (stopBeforeOpen) ++generation;           // the stop lands between the retry's check and its open
            gate.openAt(gate.bytesForMs(200.0), 7);     // opened under the generation its commit checked
            if (!stopBeforeOpen) ++generation;          // the stop lands right after the open: the open is outdated too
            ASSERT_TRUE(gate.gateOpen());
            ASSERT_TRUE(gate.fenced());
            ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
            std::vector<char> buffer(static_cast<size_t>(readBytes));
            ASSERT_EQ(0, static_cast<int>(gate.read(buffer.data(), readBytes)));
            ASSERT_EQ(0, static_cast<int>(gate.servedBytes()));
            // the next Play's sync opens under the new generation and plays
            gate.openAt(gate.bytesForMs(200.0), generation.load());
            ASSERT_FALSE(gate.fenced());
            ASSERT_EQ(readBytes, static_cast<int>(gate.read(buffer.data(), readBytes)));
        }
    // never fenced without a fence (the legacy and the unit-test gates keep their behaviour)
    PlaybackAudioGate plain(content(10), 4, 48000);
    plain.openAt(0, 99);
    ASSERT_FALSE(plain.fenced());
    ASSERT_EQ(1920, static_cast<int>(plain.bytesAvailable()));
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r15: concurrent openAt() / closeGate() and pull-thread read() / bytesAvailable()
// stay synchronized under PlaybackAudioGate::m_mutex with no out-of-bounds read or negative served counts.
TEST(PlaybackAudioGate, R15_ConcurrentOpenAndPullStayInBounds)
{
    std::atomic<std::uint64_t> generation { 1 };
    PlaybackAudioGate gate(content(200), 4, 48000);
    gate.setFence(&generation);
    std::atomic<bool> stop { false };
    std::atomic<bool> badRead { false };
    QThread *puller = QThread::create([&]()
    {
        std::vector<char> buf(4096);
        while (!stop.load())
        {
            (void)gate.bytesAvailable();
            const qint64 n = gate.read(buf.data(), static_cast<qint64>(buf.size()));
            if (n < 0 || n > static_cast<qint64>(buf.size())) badRead.store(true);
        }
    });
    puller->start();
    for (int i = 0; i < 400; ++i)
    {
        const qint64 off = (i % 2 == 0) ? 0 : gate.bytesForMs(195.0);
        gate.openAt(off, generation.load());
        if (i % 17 == 0) ++generation;
        if (i % 29 == 0) gate.closeGate(192);
    }
    stop.store(true);
    puller->wait();
    delete puller;
    ASSERT_FALSE(badRead.load());
    ASSERT_TRUE(gate.servedSinceOpenBytes() >= 0);
}

// PLAYBACK-AV-SYNC-CONTINUOUS-1 r17:
// 1. Prime zeros never increment servedSinceTicketOpenBytes().
// 2. Prior-ticket PCM pulled right before a new ticket's first openAt() is atomically zeroed inside openAt() under m_mutex
//    when markNextOpenAsNewTicket() was armed, so a Stop fence before any new-ticket pull sees 0 bytes (never falsely Landed).
// 3. PCM delivered on opening #1 of a ticket survives a retry openAt() (without markNextOpenAsNewTicket()) even if Stop
//    fences the retry before it serves any byte (servedSinceOpenBytes()==0 yet servedSinceTicketOpenBytes()>0).
TEST(PlaybackAudioGate, R17_AtomicTicketResetBlocksPriorBleedAndPreservesRetryDelivery)
{
    std::atomic<std::uint64_t> generation { 10 };
    PlaybackAudioGate gate(content(1000), 4, 48000);
    gate.setFence(&generation);
    gate.closeGate(gate.bytesForMs(50.0));
    std::vector<char> buf(4096);
    // 1. Prime zeros never count as delivered clip PCM
    ASSERT_EQ(1920, static_cast<int>(gate.read(buf.data(), 1920)));
    ASSERT_EQ(0, static_cast<int>(gate.servedSinceTicketOpenBytes()));

    // 2. Prior ticket (gen 10) actively delivers PCM right before new ticket's first openAt()
    gate.markNextOpenAsNewTicket();
    gate.openAt(gate.bytesForMs(100.0), 10);
    ASSERT_EQ(1920, static_cast<int>(gate.read(buf.data(), 1920)));
    ASSERT_EQ(1920, static_cast<int>(gate.servedSinceTicketOpenBytes()));

    // Mid-playback resync begins: arm markNextOpenAsNewTicket() FIRST, then prior ticket pulls another buffer
    // BEFORE new ticket calls openAt(), then new ticket opens and Stop immediately fences it before any new-ticket pull!
    gate.markNextOpenAsNewTicket();
    ASSERT_EQ(1920, static_cast<int>(gate.read(buf.data(), 1920)));
    ASSERT_EQ(3840, static_cast<int>(gate.servedSinceTicketOpenBytes())); // still counting prior ticket until openAt()
    gate.openAt(gate.bytesForMs(200.0), 10);
    ++generation; // Stop invalidates gen 10 -> 11 before new ticket serves a single byte
    ASSERT_TRUE(gate.fenced());
    ASSERT_EQ(0, static_cast<int>(gate.read(buf.data(), 1920)));
    ASSERT_EQ(0, static_cast<int>(gate.servedSinceTicketOpenBytes())); // zero bleed from prior ticket!

    // 3. New ticket under gen 11 delivers PCM on opening #1, retries openAt() (not new ticket), then Stop fences retry
    gate.markNextOpenAsNewTicket();
    gate.openAt(gate.bytesForMs(300.0), 11);
    ASSERT_EQ(1920, static_cast<int>(gate.read(buf.data(), 1920)));
    ASSERT_EQ(1920, static_cast<int>(gate.servedSinceTicketOpenBytes()));
    gate.openAt(gate.bytesForMs(320.0), 11); // retry resets m_openedAt -> servedSinceOpenBytes()==0
    ASSERT_EQ(0, static_cast<int>(gate.servedSinceOpenBytes()));
    ++generation; // Stop invalidates gen 11 -> 12 before retry serves a single byte
    ASSERT_TRUE(gate.fenced());
    ASSERT_EQ(0, static_cast<int>(gate.read(buf.data(), 1920)));
    ASSERT_EQ(1920, static_cast<int>(gate.servedSinceTicketOpenBytes())); // opening #1 delivery preserved!
}

namespace
{

class Worker : public QObject
{
public:
    std::atomic<int> ran { 0 };
};

} // namespace

TEST(PlaybackWorkerJoin, AHealthyWorkerHandsBackAndJoinsInTime)
{
    QThread thread;
    Worker worker;
    worker.moveToThread(&thread);
    thread.start();
    QThread *caller = QThread::currentThread();
    ASSERT_TRUE(playback_worker_join::runBounded(&worker, [&worker, caller]()
    {
        ++worker.ran;
        worker.moveToThread(caller);
    }, playback_worker_join::kHandBackTimeoutMs));
    ASSERT_EQ(1, worker.ran.load());
    ASSERT_TRUE(worker.thread() == caller);
    ASSERT_TRUE(playback_worker_join::joinBounded(&thread, playback_worker_join::kJoinTimeoutMs));
    ASSERT_TRUE(thread.isFinished());
}

TEST(PlaybackWorkerJoin, AHungWorkerTimesOutInsteadOfHangingTheCaller)
{
    QThread thread;
    Worker worker;
    worker.moveToThread(&thread);
    thread.start();
    QElapsedTimer clock;
    clock.start();
    // a WASAPI call that does not return for 1.5 s, against a 200 ms bound
    ASSERT_FALSE(playback_worker_join::runBounded(&worker, [&worker]()
    {
        QThread::msleep(1500);
        ++worker.ran;
    }, 200));
    ASSERT_TRUE(clock.elapsed() < 1000);
    ASSERT_FALSE(playback_worker_join::joinBounded(&thread, 100)); // still inside the hung call
    // the test owns the objects, so it lets the hung call finish before they go
    ASSERT_TRUE(thread.wait(5000));
    ASSERT_EQ(1, worker.ran.load());
}
