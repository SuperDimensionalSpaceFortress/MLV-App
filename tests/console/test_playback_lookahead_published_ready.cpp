// EVERY-FRAME-PHASE3-OFF-LOOKAHEAD-IDLE-STALL-1: with Phase 3 off for a request (MLVAPP_DISABLE_PHASE3 / _3C, the kill switch
// the shipped Phase 3 tooltip names), publishRenderedSlot sets slot.ready and leaves the state Idle. hasReadyPlaybackLookaheadFrame
// and the forward-window prune's active-generation loop also required SlotState::Ready, so a published lookahead frame was never
// seen as ready: drawFrame(N) set m_frameStillDrawing, no drawFrameReady was posted, and every tick returned until stop or seek.
// "Published" is slot.ready alone (the r28 ruling on hasReadyFrameForPlaybackTarget). RenderFrameThread.cpp needs a full GUI
// build, so it is read as text, mirroring test_resize_playback_policy.cpp A1b.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QTextStream>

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

} // namespace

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
