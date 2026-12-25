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

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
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
    ASSERT_EQ(48008, static_cast<int>(gate.position()));
    // AUDIO-SYNC-ANTI-DOUBLING-1: first 4 ms apply cosine fade-in from silence; raw content passes verbatim right after
    const qint64 fadeBytes = gate.bytesForMs(PlaybackAudioGate::kFadeInMs);
    std::vector<char> restOfFade(static_cast<size_t>(fadeBytes - 8));
    ASSERT_EQ(static_cast<int>(restOfFade.size()), static_cast<int>(gate.read(restOfFade.data(), static_cast<qint64>(restOfFade.size()))));
    ASSERT_EQ(8, static_cast<int>(gate.read(buffer, 8)));
    ASSERT_EQ(static_cast<int>((48000 + fadeBytes) & 0xff), static_cast<int>(static_cast<unsigned char>(buffer[0])));
    ASSERT_EQ(static_cast<int>(48000 + fadeBytes + 8), static_cast<int>(gate.position()));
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

QByteArray constantStereoPcm(int ms, int sampleRate, std::int16_t left, std::int16_t right)
{
    const int frames = (ms * sampleRate) / 1000;
    QByteArray out(frames * 4, '\0');
    char *p = out.data();
    for (int f = 0; f < frames; ++f)
    {
        std::memcpy(p + f * 4, &left, sizeof(left));
        std::memcpy(p + f * 4 + 2, &right, sizeof(right));
    }
    return out;
}

std::int16_t readSample(const char *buf, int frame, int ch, int channels)
{
    std::int16_t s = 0;
    std::memcpy(&s, buf + (frame * channels + ch) * 2, sizeof(s));
    return s;
}

} // namespace

// AUDIO-SYNC-ANTI-DOUBLING-1: mid-playback openAt applies a 6 ms cosine micro-crossfade from the old read cursor to the
// new position with zero large step discontinuity, preserving exact byte count, channel separation, chunk invariance,
// int16 clamping, and end-of-buffer clamping.
TEST(PlaybackAudioGate, AntiDoubling_MidPlaybackCrossfadeIsSmoothAndExact)
{
    // First 200 ms: (+20000, -15000); second 200 ms: (-20000, +15000) -- worst-case polarity inversion
    QByteArray pcm = constantStereoPcm(200, 48000, 20000, -15000);
    pcm.append(constantStereoPcm(200, 48000, -20000, 15000));

    PlaybackAudioGate gate(pcm, 4, 48000);
    gate.openAt(0);
    // Advance past the initial 4 ms fade-in so we are in steady state at (+20000, -15000)
    const int warmBytes = static_cast<int>(gate.bytesForMs(20.0));
    std::vector<char> warm(static_cast<size_t>(warmBytes));
    ASSERT_EQ(warmBytes, static_cast<int>(gate.read(warm.data(), warmBytes)));
    const int warmFrames = warmBytes / 4;
    ASSERT_EQ(20000, static_cast<int>(readSample(warm.data(), warmFrames - 1, 0, 2)));
    ASSERT_EQ(-15000, static_cast<int>(readSample(warm.data(), warmFrames - 1, 1, 2)));

    // Mid-playback resync jump into the opposite-polarity second half (250 ms)
    const qint64 jumpPos = gate.bytesForMs(250.0);
    const qint64 expectedAvail = pcm.size() - jumpPos;
    gate.openAt(jumpPos);
    ASSERT_EQ(expectedAvail, gate.bytesAvailable());

    const int readBytes = static_cast<int>(gate.bytesForMs(12.0)); // 6 ms crossfade + 6 ms steady state
    std::vector<char> out(static_cast<size_t>(readBytes));
    ASSERT_EQ(readBytes, static_cast<int>(gate.read(out.data(), readBytes)));
    ASSERT_EQ(jumpPos + readBytes, gate.position());
    ASSERT_EQ(readBytes, static_cast<int>(gate.servedSinceOpenBytes()));

    const int crossfadeFrames = static_cast<int>(gate.bytesForMs(PlaybackAudioGate::kCrossfadeMs) / 4);
    ASSERT_EQ(288, crossfadeFrames);
    const int totalFrames = readBytes / 4;
    int maxStepL = 0;
    int maxStepR = 0;
    std::int16_t prevL = 20000;
    std::int16_t prevR = -15000;
    for (int f = 0; f < totalFrames; ++f)
    {
        const std::int16_t curL = readSample(out.data(), f, 0, 2);
        const std::int16_t curR = readSample(out.data(), f, 1, 2);
        maxStepL = std::max(maxStepL, std::abs(static_cast<int>(curL) - static_cast<int>(prevL)));
        maxStepR = std::max(maxStepR, std::abs(static_cast<int>(curR) - static_cast<int>(prevR)));
        prevL = curL;
        prevR = curR;
    }
    // Without crossfade, step would be 40000 L / 30000 R; with 6 ms cosine crossfade, max step is ~218 L / ~164 R
    ASSERT_TRUE(maxStepL < 400);
    ASSERT_TRUE(maxStepR < 300);
    // Midpoint is near 0; post-crossfade frames are exact raw target samples
    ASSERT_TRUE(std::abs(static_cast<int>(readSample(out.data(), crossfadeFrames / 2, 0, 2))) < 400);
    ASSERT_EQ(-20000, static_cast<int>(readSample(out.data(), crossfadeFrames, 0, 2)));
    ASSERT_EQ(15000, static_cast<int>(readSample(out.data(), crossfadeFrames, 1, 2)));

    // Chunk-size invariance (including odd-byte reads): reading in small irregular slices yields byte-identical output
    PlaybackAudioGate chunked(pcm, 4, 48000);
    chunked.openAt(0);
    std::vector<char> warm2(static_cast<size_t>(warmBytes));
    ASSERT_EQ(warmBytes, static_cast<int>(chunked.read(warm2.data(), warmBytes)));
    chunked.openAt(jumpPos);
    std::vector<char> outChunked(static_cast<size_t>(readBytes));
    int pos = 0;
    const int chunks[] = { 3, 5, 17, 64, 192, 513 };
    int ci = 0;
    while (pos < readBytes)
    {
        const int want = std::min(chunks[ci++ % 6], readBytes - pos);
        const int got = static_cast<int>(chunked.read(outChunked.data() + pos, want));
        ASSERT_EQ(want, got);
        pos += got;
    }
    ASSERT_TRUE(std::memcmp(out.data(), outChunked.data(), static_cast<size_t>(readBytes)) == 0);

    // End-of-buffer clamping + full-scale int16 clamping: jumping within 2 ms of EOF never reads past end
    QByteArray fullScale = constantStereoPcm(20, 48000, 32767, -32768);
    fullScale.append(constantStereoPcm(20, 48000, -32768, 32767));
    PlaybackAudioGate eofGate(fullScale, 4, 48000);
    eofGate.openAt(eofGate.bytesForMs(19.0)); // old cursor only 1 ms from mid-seam / 21 ms from EOF
    const qint64 nearEnd = eofGate.bytesForMs(38.0); // only 2 ms (< 6 ms) left before EOF
    eofGate.openAt(nearEnd);
    const qint64 rem = fullScale.size() - nearEnd;
    ASSERT_EQ(rem, eofGate.bytesAvailable());
    std::vector<char> tail(static_cast<size_t>(rem + 64));
    ASSERT_EQ(rem, eofGate.read(tail.data(), static_cast<qint64>(tail.size())));
    ASSERT_EQ(0, static_cast<int>(eofGate.bytesAvailable()));
}

TEST(PlaybackAudioGate, AntiDoubling_FadeInFromClosedSmoothlyRampsFromSilence)
{
    QByteArray pcm = constantStereoPcm(50, 48000, 24000, -18000);
    PlaybackAudioGate gate(pcm, 4, 48000);
    gate.closeGate(0);
    gate.openAt(0);
    const int fadeFrames = static_cast<int>(gate.bytesForMs(PlaybackAudioGate::kFadeInMs) / 4);
    ASSERT_EQ(192, fadeFrames);
    const int readBytes = (fadeFrames + 32) * 4;
    std::vector<char> out(static_cast<size_t>(readBytes));
    ASSERT_EQ(readBytes, static_cast<int>(gate.read(out.data(), readBytes)));

    // Starts smoothly from silence (0), monotonic ramp, small sample-to-sample step, exact steady state after 4 ms
    int maxStepL = 0;
    std::int16_t prevL = 0;
    for (int f = 0; f < fadeFrames + 32; ++f)
    {
        const std::int16_t curL = readSample(out.data(), f, 0, 2);
        maxStepL = std::max(maxStepL, std::abs(static_cast<int>(curL) - static_cast<int>(prevL)));
        prevL = curL;
    }
    ASSERT_TRUE(std::abs(static_cast<int>(readSample(out.data(), 0, 0, 2))) < 20);
    ASSERT_TRUE(maxStepL < 300);
    ASSERT_EQ(24000, static_cast<int>(readSample(out.data(), fadeFrames, 0, 2)));
    ASSERT_EQ(-18000, static_cast<int>(readSample(out.data(), fadeFrames, 1, 2)));
}

TEST(PlaybackAudioGate, CorruptedAudio_InvalidFormatOddLengthAndOverflowTimestampsAreSafe)
{
    // Zero/negative sampleRate or bytesPerFrame never divides by zero or serves audio
    PlaybackAudioGate badRate(content(10), 4, 0);
    ASSERT_FALSE(badRate.validFormat());
    badRate.openAt(0);
    char buf[64];
    ASSERT_EQ(0, static_cast<int>(badRate.bytesAvailable()));
    ASSERT_EQ(0, static_cast<int>(badRate.read(buf, sizeof(buf))));
    ASSERT_EQ(0, static_cast<int>(badRate.bytesForMs(100.0)));
    ASSERT_NEAR(0.0, badRate.msForBytes(400), 1e-12);

    PlaybackAudioGate badBpf(content(10), 0, 48000);
    ASSERT_FALSE(badBpf.validFormat());
    badBpf.openAt(0);
    ASSERT_EQ(0, static_cast<int>(badBpf.bytesAvailable()));
    ASSERT_EQ(0, static_cast<int>(badBpf.read(buf, sizeof(buf))));

    // Odd / truncated buffer lengths never serve a split partial frame
    QByteArray odd(1923, '\x2a'); // 480 complete 4-byte frames + 3 stray bytes
    PlaybackAudioGate oddGate(odd, 4, 48000);
    oddGate.openAt(0);
    ASSERT_EQ(1920, static_cast<int>(oddGate.bytesAvailable()));
    std::vector<char> drain(4096);
    ASSERT_EQ(1920, static_cast<int>(oddGate.read(drain.data(), 4096)));
    ASSERT_EQ(0, static_cast<int>(oddGate.bytesAvailable()));

    QByteArray tiny(3, '\x2a'); // shorter than 1 frame
    PlaybackAudioGate tinyGate(tiny, 4, 48000);
    tinyGate.openAt(0);
    ASSERT_EQ(0, static_cast<int>(tinyGate.bytesAvailable()));
    ASSERT_EQ(0, static_cast<int>(tinyGate.read(buf, sizeof(buf))));

    // Extreme / Inf / NaN timestamps never overflow qint64 or wrap back to offset 0
    PlaybackAudioGate gate(content(100), 4, 48000);
    ASSERT_EQ(0, static_cast<int>(gate.bytesForMs(std::numeric_limits<double>::quiet_NaN())));
    ASSERT_EQ(0, static_cast<int>(gate.bytesForMs(-std::numeric_limits<double>::infinity())));
    ASSERT_NEAR(0.0, gate.msForBytes(-100), 1e-12);
    gate.openAt(gate.bytesForMs(std::numeric_limits<double>::infinity()));
    ASSERT_EQ(19200, static_cast<int>(gate.position()));
    ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
    gate.openAt(gate.bytesForMs(1e20));
    ASSERT_EQ(19200, static_cast<int>(gate.position()));
    ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r2: an odd-sized readData (e.g. 3 bytes of a 4-byte stereo frame) followed by openAt()
// must finish emitting the in-progress frame's remaining byte(s) BEFORE starting the frame-aligned crossfade / new cursor,
// so the combined output stream keeps exact (L, R) channel byte alignment with zero sample shift or click.
TEST(PlaybackAudioGate, R2_OddSizedReadFollowedByOpenAtPreservesStereoChannelAlignment)
{
    // First 200 ms: L = +20000, R = -15000; second 200 ms: L = -20000, R = +15000
    QByteArray pcm = constantStereoPcm(200, 48000, 20000, -15000);
    pcm.append(constantStereoPcm(200, 48000, -20000, 15000));

    // Case 1: Steady state -> 3-byte odd read -> mid-playback openAt() -> subsequent reads
    {
        PlaybackAudioGate gate(pcm, 4, 48000);
        gate.openAt(0);
        // Drain past initial 4 ms fade-in so stream is in steady state (+20000, -15000)
        const int warmBytes = static_cast<int>(gate.bytesForMs(10.0));
        std::vector<char> warm(static_cast<size_t>(warmBytes));
        ASSERT_EQ(warmBytes, static_cast<int>(gate.read(warm.data(), warmBytes)));

        // Read 3 bytes (L0, L1, R0 of the next stereo frame)
        std::vector<char> combined;
        char oddBuf[3];
        ASSERT_EQ(3, static_cast<int>(gate.read(oddBuf, 3)));
        combined.insert(combined.end(), oddBuf, oddBuf + 3);

        // Now jump mid-playback to 250 ms (-20000, +15000)
        const qint64 jumpPos = gate.bytesForMs(250.0);
        gate.openAt(jumpPos);
        // bytesAvailable includes the 1 remaining alignment tail byte + remaining aligned content
        ASSERT_EQ((pcm.size() - jumpPos) + 1, gate.bytesAvailable());

        // Read 12 ms + 1 tail byte in irregular chunks
        const int wantAfter = static_cast<int>(gate.bytesForMs(12.0)) + 1;
        std::vector<char> tail(static_cast<size_t>(wantAfter));
        int gotTotal = 0;
        const int slices[] = { 1, 2, 7, 19, 128, 1024 };
        int si = 0;
        while (gotTotal < wantAfter)
        {
            const int req = std::min(slices[si++ % 6], wantAfter - gotTotal);
            const int got = static_cast<int>(gate.read(tail.data() + gotTotal, req));
            ASSERT_EQ(req, got);
            gotTotal += got;
        }
        combined.insert(combined.end(), tail.begin(), tail.end());
        ASSERT_EQ(0, static_cast<int>(combined.size() % 4));

        // Frame 0 (assembled from 3 bytes pre-openAt + 1 tail byte post-openAt) must be exact (+20000, -15000)!
        ASSERT_EQ(20000, static_cast<int>(readSample(combined.data(), 0, 0, 2)));
        ASSERT_EQ(-15000, static_cast<int>(readSample(combined.data(), 0, 1, 2)));

        // Frames 1..288 crossfade smoothly without channel swap; frames 289+ are exact (-20000, +15000)
        const int totalFrames = static_cast<int>(combined.size() / 4);
        int maxStepL = 0;
        int maxStepR = 0;
        std::int16_t prevL = 20000;
        std::int16_t prevR = -15000;
        for (int f = 1; f < totalFrames; ++f)
        {
            const std::int16_t curL = readSample(combined.data(), f, 0, 2);
            const std::int16_t curR = readSample(combined.data(), f, 1, 2);
            maxStepL = std::max(maxStepL, std::abs(static_cast<int>(curL) - static_cast<int>(prevL)));
            maxStepR = std::max(maxStepR, std::abs(static_cast<int>(curR) - static_cast<int>(prevR)));
            prevL = curL;
            prevR = curR;
        }
        ASSERT_TRUE(maxStepL < 400);
        ASSERT_TRUE(maxStepR < 300);
        ASSERT_EQ(-20000, static_cast<int>(readSample(combined.data(), 289, 0, 2)));
        ASSERT_EQ(15000, static_cast<int>(readSample(combined.data(), 289, 1, 2)));
    }

    // Case 2: Odd 3-byte read DURING active fade-in -> openAt() finishes the faded frame smoothly (no unfaded high-byte spike)
    {
        PlaybackAudioGate gate(pcm, 4, 48000);
        gate.openAt(0); // starts 4 ms fade-in from silence
        char first3[3];
        ASSERT_EQ(3, static_cast<int>(gate.read(first3, 3)));
        gate.openAt(gate.bytesForMs(250.0));
        char rest[5];
        ASSERT_EQ(5, static_cast<int>(gate.read(rest, 5)));
        char frame0[4] = { first3[0], first3[1], first3[2], rest[0] };
        // Both L and R of frame 0 started near 0 during fade-in (no unfaded high-byte garbage)
        ASSERT_TRUE(std::abs(static_cast<int>(readSample(frame0, 0, 0, 2))) < 30);
        ASSERT_TRUE(std::abs(static_cast<int>(readSample(frame0, 0, 1, 2))) < 30);
    }
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r3: an odd-sized readData (3 of 4 stereo bytes) followed by closeGate() (Stop/Pause) and
// a subsequent openAt() (Play) must NOT discard the alignment tail and split the stereo frame on the held sink!
TEST(PlaybackAudioGate, R3_OddSizedReadThenCloseGateThenOpenAtPreservesStereoChannelAlignment)
{
    // First 200 ms: L = +20000, R = -15000; second 200 ms: L = -20000, R = +15000
    QByteArray pcm = constantStereoPcm(200, 48000, 20000, -15000);
    pcm.append(constantStereoPcm(200, 48000, -20000, 15000));

    // Case 1: 3-byte read -> closeGate(0) -> openAt(jumpPos) -> reads
    {
        PlaybackAudioGate gate(pcm, 4, 48000);
        gate.openAt(0);
        const int warmBytes = static_cast<int>(gate.bytesForMs(10.0));
        std::vector<char> warm(static_cast<size_t>(warmBytes));
        ASSERT_EQ(warmBytes, static_cast<int>(gate.read(warm.data(), warmBytes)));

        std::vector<char> wire;
        char oddBuf[3];
        ASSERT_EQ(3, static_cast<int>(gate.read(oddBuf, 3)));
        wire.insert(wire.end(), oddBuf, oddBuf + 3);

        // Stop/Pause: closed gate with 0 prime must offer 0 bytes while paused, yet remember the 1-byte phase tail
        gate.closeGate(0);
        ASSERT_FALSE(gate.gateOpen());
        ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
        char tmp[16];
        ASSERT_EQ(0, static_cast<int>(gate.read(tmp, sizeof(tmp))));

        // Resume at 250 ms (-20000, +15000)
        const qint64 jumpPos = gate.bytesForMs(250.0);
        gate.openAt(jumpPos);
        ASSERT_EQ((pcm.size() - jumpPos) + 1, gate.bytesAvailable());

        const int afterBytes = static_cast<int>(gate.bytesForMs(10.0)) + 1; // 1 tail pad byte + 10 ms (4 ms fade-in + 6 ms steady)
        std::vector<char> after(static_cast<size_t>(afterBytes));
        ASSERT_EQ(afterBytes, static_cast<int>(gate.read(after.data(), afterBytes)));
        wire.insert(wire.end(), after.begin(), after.end());
        ASSERT_EQ(0, static_cast<int>(wire.size() % 4));

        // Frame 0: L is exact +20000, R high byte was zero-padded cleanly (frame completed at byte 4)
        ASSERT_EQ(20000, static_cast<int>(readSample(wire.data(), 0, 0, 2)));
        // Frame 1 starts fade-in from silence on exact stereo alignment; after 4 ms (192 frames), frames 193+ are exact (-20000, +15000)!
        ASSERT_TRUE(std::abs(static_cast<int>(readSample(wire.data(), 1, 0, 2))) < 30);
        ASSERT_TRUE(std::abs(static_cast<int>(readSample(wire.data(), 1, 1, 2))) < 30);
        ASSERT_EQ(-20000, static_cast<int>(readSample(wire.data(), 193, 0, 2)));
        ASSERT_EQ(15000, static_cast<int>(readSample(wire.data(), 193, 1, 2)));
    }

    // Case 2: 3-byte read -> closeGate(prime) -> drain prime -> openAt(jumpPos) -> exact alignment
    {
        PlaybackAudioGate gate(pcm, 4, 48000);
        gate.openAt(0);
        char oddBuf[3];
        ASSERT_EQ(3, static_cast<int>(gate.read(oddBuf, 3)));
        gate.closeGate(16); // 4 prime frames + 1 alignment tail byte = 17 bytes
        ASSERT_EQ(17, static_cast<int>(gate.bytesAvailable()));
        std::vector<char> prime(32);
        ASSERT_EQ(17, static_cast<int>(gate.read(prime.data(), 32)));
        ASSERT_EQ(0, static_cast<int>(gate.bytesAvailable()));
        // Now total emitted bytes == 20 (exact multiple of 4!), so next openAt starts on frame boundary with no tail
        const qint64 jumpPos = gate.bytesForMs(250.0);
        gate.openAt(jumpPos);
        ASSERT_EQ(pcm.size() - jumpPos, gate.bytesAvailable());
        const int afterBytes = static_cast<int>(gate.bytesForMs(10.0));
        std::vector<char> after(static_cast<size_t>(afterBytes));
        ASSERT_EQ(afterBytes, static_cast<int>(gate.read(after.data(), afterBytes)));
        ASSERT_EQ(-20000, static_cast<int>(readSample(after.data(), 192, 0, 2)));
        ASSERT_EQ(15000, static_cast<int>(readSample(after.data(), 192, 1, 2)));
    }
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
