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
ModelOutcome runLookaheadModel(std::vector<ModelSlot> slots,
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
        for (const ModelSlot & slot : slots) {
            if (slot.frame == target && (slot.ready || slot.busy)) covered = true;
        }
        if (!covered) break; // the real path would queue a request; not the case this model pins
        bool posted = false;
        for (ModelSlot & slot : slots) {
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
    const std::vector<ModelSlot> slots = {
        { 6u, true, false, true, 7u, ModelSlotState::Idle },
    };
    const PublishedProbe fixed = [](const ModelSlot & slot, uint64_t generation, uint32_t frame) {
        return playbackLookaheadSlotPublishedFor(slot.ready, slot.lookahead, slot.generation, generation, slot.frame, frame);
    };
    const ModelOutcome green = runLookaheadModel(slots, 6u, 7u, fixed, 3);
    ASSERT_FALSE(green.stalled);
    ASSERT_EQ(green.accepted.size(), static_cast<size_t>(1));
    ASSERT_EQ(green.accepted[0], 6u);

    // The master-equivalent probe also required SlotState::Ready: the same Idle published slot is never seen, so it stalls.
    const PublishedProbe masterEquivalent = [](const ModelSlot & slot, uint64_t generation, uint32_t frame) {
        return slot.state == ModelSlotState::Ready
            && playbackLookaheadSlotPublishedFor(slot.ready, slot.lookahead, slot.generation, generation, slot.frame, frame);
    };
    const ModelOutcome red = runLookaheadModel(slots, 6u, 7u, masterEquivalent, 3);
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
