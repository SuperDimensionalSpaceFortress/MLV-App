// EVERY-FRAME-PHASE3-OFF-LOOKAHEAD-IDLE-STALL-1: with Phase 3 off for a request (MLVAPP_DISABLE_PHASE3 / _3C, the kill switch
// the shipped Phase 3 tooltip names), publishRenderedSlot sets slot.ready and leaves the state Idle. hasReadyPlaybackLookaheadFrame
// and the forward-window prune's active-generation loop also required SlotState::Ready, so a published lookahead frame was never
// seen as ready: drawFrame(N) set m_frameStillDrawing, no drawFrameReady was posted, and every tick returned until stop or seek.
// "Published" is slot.ready alone (the r28 ruling on hasReadyFrameForPlaybackTarget). RenderFrameThread.cpp needs a full GUI
// build, so it is read as text, mirroring test_resize_playback_policy.cpp A1b.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../platform/qt/PlaybackSlotRelease.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QTextStream>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    if (path.isEmpty()) return QString();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    QTextStream stream(&file);
    return stream.readAll();
}

// One RenderFrameThread function body (to the first column-0 closing brace), // comments removed; '' when absent.
QString renderThreadFunction(const QString & signature)
{
    QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    source.remove(QRegularExpression(QStringLiteral("//[^\\n]*")));
    const int at = source.indexOf(signature);
    if (at < 0) return QString();
    const int next = source.indexOf(QStringLiteral("\n}\n"), at);
    if (next < 0) return QString();
    return source.mid(at, next - at);
}

// The RenderFrameThread slot states the B2 model needs (Phase 3 off leaves a published slot Idle; Phase 3 on makes it Ready).
enum class ModelSlotState
{
    Idle,
    Ready
};

struct ModelSlot
{
    uint32_t frame;
    bool ready;
    bool busy;
    bool lookahead;
    uint64_t generation;
    ModelSlotState state;
};

using PublishedProbe = std::function<bool(const ModelSlot &, uint64_t, uint32_t)>;

struct ModelOutcome
{
    std::vector<uint32_t> accepted;
    bool stalled = false;
};

// A4 model of MainWindow drawFrame + timerFrameEvent after the advance to the lookahead frame: its frameReady callback was
// already consumed with nothing taken, stillDrawing is set, and the frame is covered (ready || busy), so no new request is
// queued. A tick returns while stillDrawing; drawFrameReady is posted only when the published probe sees the frame, and it
// takes (acquires) that slot and clears stillDrawing. A run that ends with stillDrawing still set and nothing taken stalls.
// (not "slots": Qt defines that as a keyword macro)
ModelOutcome runLookaheadModel(std::vector<ModelSlot> modelSlots,
                               uint32_t target,
                               uint64_t activeGeneration,
                               const PublishedProbe & published,
                               int maxTicks)
{
    ModelOutcome outcome;
    bool stillDrawing = true;
    for (int tick = 0; tick < maxTicks; ++tick) {
        if (!stillDrawing) break;
        bool covered = false;
        for (const ModelSlot & slot : modelSlots) {
            if (slot.frame == target && (slot.ready || slot.busy)) covered = true;
        }
        if (!covered) break; // the real path would queue a request; not the case this model pins
        bool posted = false;
        for (ModelSlot & slot : modelSlots) {
            if (!slot.ready) continue;
            if (!published(slot, activeGeneration, target)) continue;
            slot.ready = false; // acquireReadySlotLocked clears ready
            outcome.accepted.push_back(slot.frame);
            posted = true;
            break;
        }
        if (posted) stillDrawing = false;
    }
    outcome.stalled = stillDrawing;
    return outcome;
}

} // namespace

TEST(PlaybackLookaheadPublishedReadyPolicy, B1TheLookaheadPublishedPredicateTruthTable)
{
    ASSERT_TRUE(playbackLookaheadSlotPublishedFor(true, true, 7, 7, 6, 6));
    ASSERT_FALSE(playbackLookaheadSlotPublishedFor(false, true, 7, 7, 6, 6));
    ASSERT_FALSE(playbackLookaheadSlotPublishedFor(true, false, 7, 7, 6, 6));
    ASSERT_FALSE(playbackLookaheadSlotPublishedFor(true, true, 8, 7, 6, 6));
    ASSERT_FALSE(playbackLookaheadSlotPublishedFor(true, true, 7, 7, 5, 6));
}

TEST(PlaybackLookaheadPublishedReadyPolicy, B2APublishedIdleLookaheadFrameIsAcceptedOnceNotStalled)
{
    const std::vector<ModelSlot> modelSlots = {
        { 6u, true, false, true, 7u, ModelSlotState::Idle },
    };
    const PublishedProbe fixed = [](const ModelSlot & slot, uint64_t generation, uint32_t frame) {
        return playbackLookaheadSlotPublishedFor(slot.ready, slot.lookahead, slot.generation, generation, slot.frame, frame);
    };
    const ModelOutcome green = runLookaheadModel(modelSlots,6u, 7u, fixed, 3);
    ASSERT_FALSE(green.stalled);
    ASSERT_EQ(green.accepted.size(), static_cast<size_t>(1));
    ASSERT_EQ(green.accepted[0], 6u);

    // The master-equivalent probe also required SlotState::Ready: the same Idle published slot is never seen, so it stalls.
    const PublishedProbe masterEquivalent = [](const ModelSlot & slot, uint64_t generation, uint32_t frame) {
        return slot.state == ModelSlotState::Ready
            && playbackLookaheadSlotPublishedFor(slot.ready, slot.lookahead, slot.generation, generation, slot.frame, frame);
    };
    const ModelOutcome red = runLookaheadModel(modelSlots,6u, 7u, masterEquivalent, 3);
    ASSERT_TRUE(red.stalled);
    ASSERT_TRUE(red.accepted.empty());

    // Phase 3 on (state Ready) is accepted by both probes, so the fix changes nothing there.
    const std::vector<ModelSlot> phase3On = {
        { 6u, true, false, true, 7u, ModelSlotState::Ready },
    };
    const ModelOutcome onFixed = runLookaheadModel(phase3On, 6u, 7u, fixed, 3);
    const ModelOutcome onMaster = runLookaheadModel(phase3On, 6u, 7u, masterEquivalent, 3);
    ASSERT_FALSE(onFixed.stalled);
    ASSERT_FALSE(onMaster.stalled);
    ASSERT_EQ(onFixed.accepted.size(), static_cast<size_t>(1));
    ASSERT_EQ(onMaster.accepted.size(), static_cast<size_t>(1));
}

TEST(PlaybackLookaheadPublishedReadyWiring, W1TheLookaheadReadyProbeTestsPublishedNotTheSlotState)
{
    const QString body = renderThreadFunction(QStringLiteral("bool RenderFrameThread::hasReadyPlaybackLookaheadFrame("));
    ASSERT_FALSE(body.isEmpty());
    ASSERT_TRUE(body.contains(QStringLiteral("if( !slot.ready ) continue;")));
    ASSERT_FALSE(body.contains(QStringLiteral("SlotState::")));
    ASSERT_TRUE(body.contains(QStringLiteral("playbackLookaheadSlotPublishedFor(")));
}

TEST(PlaybackLookaheadPublishedReadyWiring, W2TheForwardWindowPruneReleasesAPublishedIdleLookaheadSlot)
{
    const QString body = renderThreadFunction(QStringLiteral("int RenderFrameThread::prunePlaybackLookaheadOutsideForwardWindow("));
    ASSERT_FALSE(body.isEmpty());
    const QString release = QStringLiteral("releaseRetiredPlaybackLookaheadSlotsLocked( activeGeneration );");
    const int at = body.indexOf(release);
    ASSERT_TRUE(at > 0);
    const QString activeLoop = body.mid(at + release.size());
    ASSERT_TRUE(activeLoop.contains(QStringLiteral("if( !slot.ready ) continue;")));
    ASSERT_FALSE(activeLoop.contains(QStringLiteral("SlotState::Ready")));
}

// r2 (adversary A2 on fd68982e): W1/W2 passed with the state filter respelled through decltype, with a literal false fed to
// the predicate, and with the prune's window test inverted. These rows read the whitespace-free text, refuse any slot-state
// read in either loop, and pin the exact argument list and the keep/release order.
TEST(PlaybackLookaheadPublishedReadyWiring, W3TheProbeAndPruneReadNoSlotStateAndPinTheirExactTests)
{
    const QRegularExpression whitespace(QStringLiteral("\\s+"));
    QString probe = renderThreadFunction(QStringLiteral("bool RenderFrameThread::hasReadyPlaybackLookaheadFrame("));
    probe.remove(whitespace);
    ASSERT_FALSE(probe.isEmpty());
    // pass 2 A2: a loop disabled by #if 0 or a block comment kept the text checks green
    ASSERT_FALSE(probe.contains(QStringLiteral("#if")));
    ASSERT_FALSE(probe.contains(QStringLiteral("/*")));
    ASSERT_FALSE(probe.contains(QStringLiteral(".state")));
    ASSERT_FALSE(probe.contains(QStringLiteral("phase3Mode")));
    ASSERT_TRUE(probe.contains(QStringLiteral(
        "if(!slot.ready)continue;"
        "if(playbackLookaheadSlotPublishedFor(slot.ready,slot.presentationContext.playbackLookaheadRequest,"
        "slot.presentationContext.presentationGeneration,activeGeneration,slot.frameNumber,frameNumber)){returntrue;}")));

    QString prune = renderThreadFunction(QStringLiteral("int RenderFrameThread::prunePlaybackLookaheadOutsideForwardWindow("));
    prune.remove(whitespace);
    ASSERT_FALSE(prune.contains(QStringLiteral("#if")));
    ASSERT_FALSE(prune.contains(QStringLiteral("/*")));
    // pass 2 A3: the queued-request loop erases only a request OUTSIDE the window
    ASSERT_TRUE(prune.contains(QStringLiteral("&&!playbackFrameWithinLookaheadWindow(it->frameNumber,activePlaybackTarget,")));
    const QString release = QStringLiteral("releaseRetiredPlaybackLookaheadSlotsLocked(activeGeneration);");
    const int at = prune.indexOf(release);
    ASSERT_TRUE(at > 0);
    const QString activeLoop = prune.mid(at + release.size());
    ASSERT_FALSE(activeLoop.contains(QStringLiteral(".state")));
    ASSERT_FALSE(activeLoop.contains(QStringLiteral("phase3Mode")));
    ASSERT_TRUE(activeLoop.contains(QStringLiteral(
        "if(!slot.ready)continue;"
        "if(!slot.presentationContext.playbackLookaheadRequest||slot.presentationContext.presentationGeneration!=activeGeneration){continue;}"
        "if(playbackFrameWithinLookaheadWindow(slot.frameNumber,activePlaybackTarget,cutInFrame,cutOutFrame,lookaheadDepth,loopEnabled)){continue;}"
        "releaseSlotLocked(i);")));
}

// r2 (adversary A1 on fd68982e): with a published Idle slot now reaching the prune's window test, a target near INT_MAX
// overflowed `target + depth` (signed overflow; wrapped, it rejected an in-window frame and the prune released it).
TEST(PlaybackLookaheadWindowPolicy, A1AnInWindowFrameNearIntMaxIsKept)
{
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(2147483646u, 2147483645, 0, 2147483646, 3, false));
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(2147483647u, 2147483645, 0, 2147483647, 3, false));
    ASSERT_FALSE(playbackFrameWithinLookaheadWindow(2147483644u, 2147483645, 0, 2147483647, 3, false));
    // Loop over the full positive range: the span is 2^31, which does not fit in an int.
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(0u, 2147483647, 0, 2147483647, 1, true));
    ASSERT_FALSE(playbackFrameWithinLookaheadWindow(2u, 2147483647, 0, 2147483647, 1, true));
    // Reversed cut and target outside the cut use the uncapped forward range.
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(2147483647u, 2147483645, 5, 1, 3, false));
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(2147483647u, 2147483646, 0, 10, 2, true));
    // Pass 2 A4: a frame above INT_MAX is compared as its own value, not a wrapped negative int.
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(2147483648u, 2147483646, 5, 1, 2, false));
    ASSERT_FALSE(playbackFrameWithinLookaheadWindow(2147483649u, 2147483646, 5, 1, 2, false));
}

// r2 (adversary pass 2 A1 on 25e5a576): 12-frame clip, cut edited from 1-12 to 9-10 mid-play (0-based 8..9) while frame 10
// sat published in the only slot. The target (8) is inside the new cut and frame 10 is outside it, so the enqueue would never
// have queued it: it is stale and the prune must release it, with Loop on or off. A target outside the cut keeps the uncapped
// forward range.
TEST(PlaybackLookaheadWindowPolicy, A1Pass2AFrameOutsideTheCutOfAnInCutTargetIsReleased)
{
    ASSERT_FALSE(playbackFrameWithinLookaheadWindow(10u, 8, 8, 9, 2, true));
    ASSERT_FALSE(playbackFrameWithinLookaheadWindow(10u, 8, 8, 9, 2, false));
    ASSERT_FALSE(playbackFrameWithinLookaheadWindow(7u, 8, 8, 9, 2, true));
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(9u, 8, 8, 9, 2, false));
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(8u, 9, 8, 9, 2, true));
    ASSERT_TRUE(playbackFrameWithinLookaheadWindow(11u, 10, 8, 9, 2, false));
}

namespace
{

// Exact oracle: enumerate the frames the window holds (the target, then each step forward, capped at the cut or wrapped
// under Loop) in 64-bit arithmetic that cannot overflow for 32-bit inputs, and ask whether frameNumber is one of them.
bool lookaheadWindowOracle(int64_t frame, int64_t target, int64_t cutInFrame, int64_t cutOutFrame, int64_t depth, bool loop)
{
    if (target < 0 || depth < 0) return true;
    if (frame == target) return true;
    const bool reversed = cutOutFrame < cutInFrame;
    const int64_t cutIn = std::max<int64_t>(0, cutInFrame);
    const int64_t cutOut = std::max<int64_t>(cutIn, cutOutFrame);
    const bool uncapped = reversed || target < cutIn || target > cutOut;
    // With the target inside the cut, the enqueue never queues a frame outside it (pass 2 A1), so such a frame is stale.
    if (!uncapped && (frame < cutIn || frame > cutOut)) return false;
    for (int64_t step = 0; step <= depth; ++step) {
        int64_t at = target + step;
        if (!uncapped) {
            if (loop) {
                at = cutIn + ((target - cutIn + step) % (cutOut - cutIn + 1));
            } else if (at > cutOut) {
                break;
            }
        }
        if (at == frame) return true;
    }
    return false;
}

} // namespace

TEST(PlaybackLookaheadWindowPolicy, A1PropertyTheWindowMatchesAnExactOracleAcrossTheIntRange)
{
    const int64_t intMax = 2147483647;
    const std::vector<int64_t> targets = { 0, 1, 5, 9, 10, intMax - 6, intMax - 3, intMax - 2, intMax - 1, intMax };
    const std::vector<int64_t> cutBounds = { -1, 0, 3, 10, intMax - 4, intMax - 1, intMax };
    const std::vector<int64_t> depths = { -1, 0, 1, 2, 3, 4 };
    const std::vector<int64_t> frameOffsets = { -3, -1, 0, 1, 2, 3, 4, 5 };
    int checked = 0;
    int mismatches = 0;
    for (const int64_t target : targets) {
        for (const int64_t cutIn : cutBounds) {
            for (const int64_t cutOut : cutBounds) {
                for (const int64_t depth : depths) {
                    for (const bool loop : { false, true }) {
                        std::vector<int64_t> frames;
                        for (const int64_t offset : frameOffsets) frames.push_back(target + offset);
                        frames.push_back(std::max<int64_t>(0, cutIn));
                        frames.push_back(std::max<int64_t>(0, cutIn) + 1);
                        for (const int64_t frame : frames) {
                            if (frame < 0 || frame > intMax) continue; // a frame number is a non-negative int
                            const bool expected = lookaheadWindowOracle(frame, target, cutIn, cutOut, depth, loop);
                            const bool actual = playbackFrameWithinLookaheadWindow(static_cast<uint32_t>(frame),
                                                                                   static_cast<int>(target),
                                                                                   static_cast<int>(cutIn),
                                                                                   static_cast<int>(cutOut),
                                                                                   static_cast<int>(depth),
                                                                                   loop);
                            ++checked;
                            if (expected != actual) ++mismatches;
                        }
                    }
                }
            }
        }
    }
    ASSERT_TRUE(checked > 20000);
    ASSERT_EQ(0, mismatches);
}
