// Wiring test: CPU-DEBAYERED16-HONOUR-SCALE-1. An OutputDebayered16 request reaches the
// recon worker's reduced dual-ISO plan only through the GUI thread's admission
// (debayered16HonourScaleRefusal -> PresentationContext::cpuDebayered16HonourScaleAdmitted),
// and the processed8 branch's reduced plan + run block is byte-for-byte what it was before
// this card (b77baaf0). The pipeline tests Debayered16ReconReuse.HonourScale* drive the admitted
// branch; RenderFrameThread.cpp and MainWindow.cpp need the full GUI build (not linked into
// console_tests), so the sources are read as text (mirrors
// test_debayered16_recon_provenance_wiring.cpp).
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTextStream>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

// The body of `signature` up to the next function definition's closing brace.
QString functionBody(const QString & source, const QString & signature)
{
    const int at = source.indexOf(signature);
    ASSERT_TRUE(at >= 0);
    const int next = source.indexOf(QStringLiteral("\n}\n"), at);
    ASSERT_TRUE(next > at);
    return source.mid(at, next - at);
}

} // namespace

TEST(Debayered16HonourScaleWiring, Debayered16ReachesTheReducedPlanOnlyThroughTheAdmission)
{
    const QString body = functionBody(readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp")),
                                      QStringLiteral("void RenderFrameThread::reconFrameForWorker("));
    const int gateAt = body.indexOf(QStringLiteral(
        "else if( entry.request.outputMode != OutputProcessed8\n"
        "              && !( entry.request.outputMode == OutputDebayered16\n"
        "                    && reconContext.cpuDebayered16HonourScaleAdmitted ) )"));
    const int notProcessed8At = body.indexOf(QStringLiteral("QStringLiteral(\"process stage is not processed8\")"));
    const int textureAt = body.indexOf(QStringLiteral(
        "else if( wantsGpuPlaybackReconTextureNoReadback )\n"
        "        {\n"
        "            reducedReconFallbackReason =\n"
        "                QStringLiteral(\"GPU playback recon texture route owns this frame\");"));
    const int planAt = body.indexOf(QStringLiteral("mlvDualIsoPreviewScaleReconPlan( m_pMlvObject,"));
    ASSERT_TRUE(gateAt >= 0);
    ASSERT_TRUE(notProcessed8At > gateAt);
    ASSERT_TRUE(textureAt > notProcessed8At);
    ASSERT_TRUE(planAt > textureAt);
    // One CPU reduced plan in the worker, and the only admission field it reads is the
    // GUI thread's decision.
    ASSERT_EQ(1, body.count(QStringLiteral("mlvDualIsoPreviewScaleReconPlan(")));
    // CPU-SCALE8-CONSUMER-SCOPE-1 G1: read twice, by the gate and by the consumer-scoped plan scale.
    ASSERT_EQ(2, body.count(QStringLiteral("cpuDebayered16HonourScaleAdmitted")));

    // MainWindow sets the admitted flag in exactly one place, from the admission function.
    const QString mainWindow = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(1, mainWindow.count(QStringLiteral("cpuDebayered16HonourScaleAdmitted =")));
    const int decideAt = mainWindow.indexOf(QStringLiteral("debayered16HonourScaleRefusal( honourScale );"));
    const int setAt = mainWindow.indexOf(QStringLiteral(
        "requestContext.cpuDebayered16HonourScaleAdmitted =\n"
        "            honourScaleRefusal == Debayered16HonourScaleRefusal::None;"));
    ASSERT_TRUE(decideAt >= 0);
    ASSERT_TRUE(setAt > decideAt);
    // CPU-SCALE8-CONSUMER-SCOPE-1 r1 adversary A1: the overall factor the prep path presents the full frame
    // at, from the source the render hands it (pipeline-tested by
    // Debayered16ReconReuse.HonourScaleOverallFactorIsWhatThePrepDoesForEveryClipSize).
    const int prepFactorAt = mainWindow.indexOf(QStringLiteral(
        "honourScale.prepFactor = playbackPrepHonourScaleOverallFactor(\n"
        "            prepInputs, debayered16HonourScaleReducedReconScale( requestContext.playbackScaleFactor ) );"));
    ASSERT_TRUE(prepFactorAt >= 0);
    ASSERT_TRUE(prepFactorAt < decideAt);
    ASSERT_EQ(0, mainWindow.count(QStringLiteral("prepInputs.requestedScale = targetHonourScale;")));
    ASSERT_EQ(1, mainWindow.count(QStringLiteral("prepInputs.requestedScale = requestContext.playbackScaleFactor;")));
    const int debayerTypeAt = mainWindow.indexOf(QStringLiteral(
        "honourScale.debayerType = m_pMlvObject ? doesMlvAlwaysUseAmaze( m_pMlvObject ) : 0;"));
    ASSERT_TRUE(debayerTypeAt >= 0);
    ASSERT_TRUE(debayerTypeAt < decideAt);
}

TEST(Debayered16HonourScaleWiring, Processed8ReducedPlanAndRunBlockIsUnchanged)
{
    const QString body = functionBody(readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp")),
                                      QStringLiteral("void RenderFrameThread::reconFrameForWorker("));
    const int start = body.indexOf(QStringLiteral("            mlvDualIsoPreviewScaleRecon_t reducedPlan;"));
    ASSERT_TRUE(start >= 0);
    const int end = body.indexOf(QStringLiteral("        if( slot.reducedReconScale <= 1 )"), start);
    ASSERT_TRUE(end > start);
    const QString block = body.mid(start, end - start);
    // SHA-256 of the same span at b77baaf0 (LF line endings). Re-pinned by PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: the
    // reduced-recon fallback re-decode now reads the resolved SOURCE frame and records its status
    // (slot.rawImage16SourceFrame / acquisitionSucceeded); the plan and run calls are unchanged.
    // Re-pinned by CPU-SCALE8-CONSUMER-SCOPE-1 r1: the plan's scale is now cpuReducedPlanScale
    // (cpuReducedReconPlanScale, which keeps the playback scale for processed8: the block's processed8
    // behaviour is unchanged; WorkerPlansTheReducedReconAtTheScaleItsConsumerAccepts pins the call and
    // CpuDualIsoPreviewScale.EveryReducedScalePlansTheReconScaleEachConsumerAccepts drives it).
    // Re-pinned by LJ92-PREFETCH-SHARED-VIDF-HEADER-RACE-1: two lines before the run give the plan the slot's source
    // frame (hasSourceFrame / sourceFrame), whose crop offset places the full-resolution fixes.
    const QByteArray digest =
        QCryptographicHash::hash(block.toUtf8(), QCryptographicHash::Sha256).toHex();
    ASSERT_EQ(std::string("f763188894d32e5f57b1fe28833dfe338680d13ad2f9e7809e3117f784d295d9"),
              std::string(digest.constData()));
    ASSERT_EQ(3471, static_cast<int>(block.size()));
}

TEST(Debayered16HonourScaleWiring, RenderConsumesAReducedSlotOnlyForAnAdmittedRequestAtItsScale)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const int drawAt = source.indexOf(QStringLiteral("void RenderFrameThread::drawFrame( int slotIndex,"));
    ASSERT_TRUE(drawAt >= 0);
    const QString body = source.mid(drawAt);
    const int admittedAt = body.indexOf(QStringLiteral(
        "reuse.honourScaleAdmitted =\n"
        "                m_activePresentationContext.cpuDebayered16HonourScaleAdmitted\n"
        "                && slot.reducedReconScale == debayered16HonourScaleReducedReconScale( playbackScaleFactor )\n"
        "                && !slot.reducedReconOnGpu;"));
    const int dispatchAt = body.indexOf(QStringLiteral("renderDebayered16FromSlot("));
    const int dimsAt = body.indexOf(QStringLiteral("&debayered16Dims );"));
    const int resizeAt = body.indexOf(QStringLiteral("renderedImageWidth = debayered16Dims.width;"));
    ASSERT_TRUE(admittedAt >= 0);
    ASSERT_TRUE(dispatchAt > admittedAt);
    ASSERT_TRUE(dimsAt > dispatchAt);
    ASSERT_TRUE(resizeAt > dimsAt);
}

// CPU-SCALE8-CONSUMER-SCOPE-1 G1: the worker's CPU reduced plan scale is chosen per consumer. Only an admitted
// debayered16 request maps x8 to the x4 recon; processed8 plans at the playback scale, the only scale
// getMlvProcessedFrame8ScaledFromReducedReconnedRaw16 accepts. The pipeline tests
// CpuDualIsoPreviewScale.EveryReducedScalePlansTheReconScaleEachConsumerAccepts drive cpuReducedReconPlanScale
// through both consumers; this pins that the worker calls it with the consumer gate.
TEST(Debayered16HonourScaleWiring, WorkerPlansTheReducedReconAtTheScaleItsConsumerAccepts)
{
    const QString body = functionBody(readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp")),
                                      QStringLiteral("void RenderFrameThread::reconFrameForWorker("));
    const int scaleAt = body.indexOf(QStringLiteral(
        "const int cpuReducedPlanScale = cpuReducedReconPlanScale(\n"
        "                entry.request.outputMode == OutputDebayered16\n"
        "                    && reconContext.cpuDebayered16HonourScaleAdmitted,\n"
        "                reconContext.playbackScaleFactor );"));
    const int planAt = body.indexOf(QStringLiteral(
        "mlvDualIsoPreviewScaleReconPlan( m_pMlvObject,\n"
        "                                                 cpuReducedPlanScale,\n"
        "                                                 &reducedPlan )"));
    ASSERT_TRUE(scaleAt >= 0);
    ASSERT_TRUE(planAt > scaleAt);
    // The x8 -> x4 mapping is never applied to the worker's plan outside the consumer-scoped helper.
    ASSERT_EQ(0, body.count(QStringLiteral("debayered16HonourScaleReducedReconScale(")));
}

// CPU-SCALE8-CONSUMER-SCOPE-1 G2: a consumed honoured reduced recon reports the scale the frame is presented at
// (x8: an x4 recon plus the prep's x2), so render_thread_playback_scale_factor_clamped reads false on an
// honoured x8 frame. The pipeline test Debayered16ReconReuse.HonouredScale8FrameReportsPresentedScale8AndIsNotClamped
// drives the helper; this pins that drawFrame uses it before the clamped flag is computed.
TEST(Debayered16HonourScaleWiring, ConsumedReducedReconReportsThePresentedScaleAsActive)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const int drawAt = source.indexOf(QStringLiteral("void RenderFrameThread::drawFrame( int slotIndex,"));
    ASSERT_TRUE(drawAt >= 0);
    const QString body = source.mid(drawAt);
    const int consumedAt = body.indexOf(QStringLiteral("if( debayered16ReducedReconConsumed )\n    {"));
    const int activeAt = body.indexOf(QStringLiteral(
        "playbackScaleFactorActive =\n"
        "            debayered16HonourScalePresentedScale( slot.reducedReconScale, playbackScaleFactor );"));
    const int clampedAt = body.indexOf(QStringLiteral("QStringLiteral(\"render_thread_playback_scale_factor_clamped\"),"));
    ASSERT_TRUE(consumedAt >= 0);
    ASSERT_TRUE(activeAt > consumedAt);
    ASSERT_TRUE(clampedAt > activeAt);
    ASSERT_EQ(0, body.count(QStringLiteral("playbackScaleFactorActive = slot.reducedReconScale;")));
}

// CPU-SCALE8-CONSUMER-SCOPE-1 r1 (G3, adversary A3): both playback avir branches (the prep thread's cached
// hq_avir resizer, the local hq_avir one and stretch_avir) use PlaybackAvirResizer with CImageResizerParamsDef,
// the pair PlaybackHqAvirQuality measures against Ultra, and the prep's x8 residual hands the route its
// output-geometry config (adversary A2). Export resizers keep Ultra (not pinned here).
TEST(Debayered16HonourScaleWiring, PlaybackAvirBranchesUseTheMeasuredResizerAndTheResidualConfig)
{
    const QString mainWindow = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString threadState = functionBody(mainWindow, QStringLiteral("struct MainWindow::PlaybackPrepThreadState"));
    ASSERT_EQ(1, threadState.count(QStringLiteral("avir::CImageResizerParamsDef roptions;")));
    ASSERT_EQ(1, threadState.count(QStringLiteral("avirResizer = std::make_unique<PlaybackAvirResizer>( 8, 0, roptions );")));
    ASSERT_EQ(0, threadState.count(QStringLiteral("CImageResizerParamsUltra")));
    const QString prep = functionBody(mainWindow,
                                      QStringLiteral("MainWindow::PlaybackPrepResult MainWindow::buildPlaybackPrepResult("));
    ASSERT_EQ(2, prep.count(QStringLiteral("avir::CImageResizerParamsDef roptions;")));
    ASSERT_EQ(1, prep.count(QStringLiteral("localResizer = std::make_unique<PlaybackAvirResizer>( 8, 0, roptions );")));
    ASSERT_EQ(1, prep.count(QStringLiteral("PlaybackAvirResizer image_resizer( 8, 0, roptions );")));
    ASSERT_EQ(0, prep.count(QStringLiteral("CImageResizerParamsUltra")));
    ASSERT_EQ(0, prep.count(QStringLiteral("avir::CImageResizer<>")));
    const int sourceConfigAt = prep.indexOf(QStringLiteral("playbackPrepReducedSourceConfig( cpuWorkspace,"));
    const int routeAt = prep.indexOf(QStringLiteral("playbackPrepCpuRouteRun( cpuWorkspace,"));
    const int flagAt = prep.indexOf(QStringLiteral("reducedSource && reducedDecision.factor > 1 );"));
    ASSERT_TRUE(sourceConfigAt >= 0);
    ASSERT_TRUE(routeAt > sourceConfigAt);
    ASSERT_TRUE(flagAt > routeAt);
}

// CPU-DUALISO-PREVIEW-SCALE-VERIFY-1: the render's inline reduced recon decides before it
// reconstructs, resets the slot first, snapshots what the reduced debayer clears, and hands
// the slot to the same dispatch. Pipeline tests drive the shared helpers; this pins the order
// in drawFrame, which they cannot reach.
TEST(Debayered16HonourScaleWiring, InlineReducedReconRunsBeforeTheDispatchAndKeepsItsTelemetry)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    const int drawAt = source.indexOf(QStringLiteral("void RenderFrameThread::drawFrame( int slotIndex,"));
    ASSERT_TRUE(drawAt >= 0);
    const QString body = source.mid(drawAt);
    const int phase3At = body.indexOf(QStringLiteral(
        "inlineReduced.phase3Disabled = phase3Mode() == Phase3Mode::Disabled;"));
    const int cacheAt = body.indexOf(QStringLiteral(
        "!m_pMlvObject || mlvRawDebayerCacheMayServeFrame( m_pMlvObject, frameNumber ) != 0;"));
    const int wantedAt = body.indexOf(QStringLiteral("debayered16InlineReducedReconWanted( inlineReduced )"));
    const int resetAt = body.indexOf(QStringLiteral("slot.reducedReconScale = 1;"), wantedAt);
    const int runAt = body.indexOf(QStringLiteral("debayered16RunInlineReducedRecon("));
    const int snapshotAt = body.indexOf(QStringLiteral("captureRawUint16DecodeTelemetry( workerRawTelemetry,"));
    const int scaleKeyAt = body.indexOf(QStringLiteral("QStringLiteral(\"cpu_dualiso_recon_scale\")"));
    const int fallbackKeyAt = body.indexOf(QStringLiteral("QStringLiteral(\"cpu_dualiso_recon_fallback_reason\")"));
    const int admittedAt = body.indexOf(QStringLiteral("reuse.honourScaleAdmitted ="));
    const int applyAt = body.indexOf(QStringLiteral("applyDebayered16InlineReducedRecon( inlineReducedRecon,"));
    const int dispatchAt = body.indexOf(QStringLiteral("renderDebayered16FromSlot("));
    const int timingAt = body.indexOf(QStringLiteral(
        "QStringLiteral(\"debayered16_recon_worker_llrawproc_total_ms\"),\n"
        "            inlineReducedRecon.reconstructed\n"
        "                ? inlineReducedRecon.llrawprocMs"));
    ASSERT_TRUE(phase3At >= 0);
    ASSERT_TRUE(cacheAt > phase3At);
    ASSERT_TRUE(wantedAt > cacheAt);
    ASSERT_TRUE(resetAt > wantedAt);
    ASSERT_TRUE(runAt > resetAt);
    ASSERT_TRUE(snapshotAt > runAt);
    ASSERT_TRUE(scaleKeyAt > snapshotAt);
    ASSERT_TRUE(fallbackKeyAt > scaleKeyAt);
    ASSERT_TRUE(admittedAt > fallbackKeyAt);
    ASSERT_TRUE(applyAt > admittedAt);
    ASSERT_TRUE(dispatchAt > applyAt);
    ASSERT_TRUE(timingAt > dispatchAt);
    // Adversary A1: the fix-pass geometry and duration come from what the recon captured.
    const int fixMsAt = body.indexOf(QStringLiteral(
        "const double llrawprocPreDualIsoFixMs = inlineReconConsumed\n"
        "        ? inlineReducedRecon.preDualIsoFixMs"));
    const int fixActiveAt = body.indexOf(QStringLiteral(
        "const bool preDualIsoFixActive = inlineReconConsumed\n"
        "        ? inlineReducedRecon.preDualIsoFixCompleted"));
    ASSERT_TRUE(fixMsAt > timingAt);
    ASSERT_TRUE(fixActiveAt > fixMsAt);
    // r3 (ADV-A1): the decode and llrawproc records survive the reduced debayer
    // (renderDebayered16FromSlot restores them; pipeline-tested), so the export reads them.
    // The two values outside that restore come from the recon, and the debayer-exclusive
    // split subtracts only what ran inside the render thread's debayered-frame total.
    const int rawMsAt = body.indexOf(QStringLiteral(
        "const double renderThreadRawUint16Ms =\n"
        "        inlineReconConsumed ? 0.0 : getMlvLastRawUint16Milliseconds();"));
    const int llrawprocMsAt = body.indexOf(QStringLiteral(
        "const double llrawprocMs =\n"
        "        inlineReconConsumed ? inlineReducedRecon.llrawprocMs : renderThreadLlrawprocMs;"));
    const int exclusiveAt = body.indexOf(QStringLiteral(
        "- renderThreadRawUint16Ms\n"
        "                                                - renderThreadLlrawprocMs );"));
    ASSERT_TRUE(rawMsAt > fixActiveAt);
    ASSERT_TRUE(llrawprocMsAt > rawMsAt);
    ASSERT_TRUE(exclusiveAt > llrawprocMsAt);
    // One call site: the recon worker never takes this route.
    ASSERT_EQ(1, source.count(QStringLiteral("debayered16RunInlineReducedRecon(")));

    // The decode goes through the raw prefetch, the entry today's full path decodes with.
    const QString policy = readRepoFile(QStringLiteral("platform/qt/Debayered16ReconReusePolicy.h"));
    const QString helper = functionBody(policy, QStringLiteral("inline Debayered16InlineReducedRecon debayered16RunInlineReducedRecon("));
    const int planAt = helper.indexOf(QStringLiteral("mlvDualIsoPreviewScaleReconPlan("));
    const int decodeAt = helper.indexOf(QStringLiteral("getMlvRawFrameUint16( video,"));
    ASSERT_TRUE(planAt >= 0);
    ASSERT_TRUE(decodeAt > planAt);
    ASSERT_FALSE(helper.contains(QStringLiteral("getMlvRawFrameUint16Uncached")));

    // r3: only a recon the calling thread made itself keeps its records (a worker slot's
    // render thread decoded nothing, so its reset stays).
    const QString apply = functionBody(policy, QStringLiteral("inline void applyDebayered16InlineReducedRecon("));
    ASSERT_TRUE(apply.contains(QStringLiteral("in.reconOnCallingThread = recon.reconstructed;")));
    const QString render = functionBody(policy, QStringLiteral("inline Debayered16ReconRefusal renderDebayered16FromSlot("));
    const int saveAt = render.indexOf(QStringLiteral(
        "if( reuse.reconOnCallingThread ) mlvSaveLastDecodeAndLlrawprocTelemetryForCurrentThread();"));
    const int reducedAt = render.indexOf(QStringLiteral("getMlvRawFrameDebayeredFromReducedReconnedRaw16("));
    const int restoreAt = render.indexOf(QStringLiteral(
        "if( reuse.reconOnCallingThread ) mlvRestoreLastDecodeAndLlrawprocTelemetryForCurrentThread();"));
    ASSERT_TRUE(saveAt >= 0);
    ASSERT_TRUE(reducedAt > saveAt);
    ASSERT_TRUE(restoreAt > reducedAt);
    ASSERT_EQ(1, render.count(QStringLiteral("mlvSaveLastDecodeAndLlrawprocTelemetryForCurrentThread")));
}

// CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 T-S3 (HUB RULING CPU-DUALISO-REDUCED-RECON-S4-DECISION-1): the
// reduced recon runs only during active playback. Each of the four gates reads the request's
// playbackActive, which MainWindow sets from the Play action alone, and stopping Play re-renders the
// stopped frame after the prep is invalidated, so the last frame Play presented (perhaps reduced) is
// replaced by the full recon. The pipeline tests Debayered16ReconReuse.HonourScaleStillFrame* and
// HonourScaleReducedSlotRenderedNotPlaying* drive the gates' behaviour.
TEST(Debayered16HonourScaleWiring, ReducedReconIsPlayOnlyAndPlayStopRefreshesTheFullRecon)
{
    const QString mainWindow = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(1, mainWindow.count(QStringLiteral("requestContext.playbackActive = ui->actionPlay->isChecked();")));
    ASSERT_EQ(1, mainWindow.count(QStringLiteral("honourScale.playbackActive = requestContext.playbackActive;")));
    const QString render = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    ASSERT_EQ(1, render.count(QStringLiteral(
        "inlineReduced.playbackActive = m_activePresentationContext.playbackActive;")));
    ASSERT_EQ(1, render.count(QStringLiteral("reuse.playbackActive = m_activePresentationContext.playbackActive;")));
    const QString worker = functionBody(render, QStringLiteral("void RenderFrameThread::reconFrameForWorker("));
    const int notPlayingAt = worker.indexOf(QStringLiteral("else if( !reconContext.playbackActive )"));
    const int cpuRunAt = worker.indexOf(QStringLiteral("mlvDualIsoPreviewScaleReconRun("));
    ASSERT_TRUE(notPlayingAt >= 0);
    ASSERT_TRUE(cpuRunAt > notPlayingAt);

    const QString toggled = functionBody(mainWindow, QStringLiteral("void MainWindow::on_actionPlay_toggled(bool checked)"));
    const int invalidateAt = toggled.indexOf(QStringLiteral("invalidatePlaybackPrepForDisplayChange("));
    const int applyAt = toggled.indexOf(QStringLiteral("applyEffectiveDualIsoPlaybackSettings();"));
    const int refreshAt = toggled.indexOf(QStringLiteral(
        "if( !checked ) requestFrameRefresh( false, \"play-stop-full-recon\" );"));
    ASSERT_TRUE(invalidateAt >= 0);
    ASSERT_TRUE(applyAt > invalidateAt);
    ASSERT_TRUE(refreshAt > applyAt);
    ASSERT_EQ(1, mainWindow.count(QStringLiteral("\"play-stop-full-recon\"")));
}

// T-E1: export never reaches the reduced route. The reduced entries are named only by the files
// that run playback (plus one llrawproc.h doc comment), and no export body names them or renders
// through the playback renderer.
TEST(Debayered16HonourScaleWiring, ExportNeverNamesTheReducedReconEntries)
{
    const QStringList entries = {
        QStringLiteral("mlvDualIsoPreviewScaleReconRun"),
        QStringLiteral("mlvDualIsoGpuPreviewScaleReconRun"),
        QStringLiteral("getMlvRawFrameDebayeredFromReducedReconnedRaw16"),
        QStringLiteral("getMlvProcessedFrame8ScaledFromReducedReconnedRaw16"),
        QStringLiteral("debayered16RunInlineReducedRecon"),
    };
    const QString root = repo_file_path(QStringLiteral("."));
    ASSERT_FALSE(root.isEmpty());
    const QDir rootDir(root);
    const QStringList suffixes = { QStringLiteral("c"), QStringLiteral("cpp"), QStringLiteral("h"),
                                   QStringLiteral("hpp"), QStringLiteral("mm"), QStringLiteral("m") };
    QStringList naming;
    for (const QString & dir : { QStringLiteral("platform/qt"), QStringLiteral("src/mlv"), QStringLiteral("src/batch") })
    {
        QDirIterator it(rootDir.filePath(dir), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
        {
            const QString path = it.next();
            const QString rel = rootDir.relativeFilePath(path);
            // Build output (an in-tree qmake build dir) is not source.
            bool buildOutput = false;
            for (const QString & segment : rel.split(QLatin1Char('/')).mid(0, rel.count(QLatin1Char('/'))))
            {
                if (segment.startsWith(QStringLiteral("build")) || segment == QStringLiteral("release")
                    || segment == QStringLiteral("debug"))
                    buildOutput = true;
            }
            if (buildOutput) continue;
            if (!suffixes.contains(QFileInfo(path).suffix())) continue;
            QFile file(path);
            ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
            const QString text = QString::fromUtf8(file.readAll());
            for (const QString & name : entries)
            {
                if (text.contains(name))
                {
                    naming.append(rel);
                    break;
                }
            }
        }
    }
    naming.sort();
    const QStringList expected = {
        QStringLiteral("platform/qt/Debayered16ReconReusePolicy.h"),
        QStringLiteral("platform/qt/PlaybackReconWarmRun.h"),
        QStringLiteral("platform/qt/RenderFrameThread.cpp"),
        QStringLiteral("src/mlv/llrawproc/llrawproc.h"),
        QStringLiteral("src/mlv/video_mlv.c"),
        QStringLiteral("src/mlv/video_mlv.h"),
    };
    ASSERT_EQ(expected.join(QLatin1Char(',')).toStdString(), naming.join(QLatin1Char(',')).toStdString());
    // llrawproc.h names the CPU reduced run in one doc comment only.
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.h"));
    ASSERT_EQ(1, llrawproc.count(QStringLiteral("mlvDualIsoPreviewScaleReconRun")));
    ASSERT_TRUE(llrawproc.contains(QStringLiteral(" * reduced route (mlvDualIsoPreviewScaleReconRun) passes it;")));
    for (const QString & name : entries) ASSERT_FALSE(llrawproc.contains(name + QLatin1Char('(')));

    const QString mainWindow = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    QStringList exportBodies;
    for (const QString & signature : { QStringLiteral("void MainWindow::startExportPipe("),
                                       QStringLiteral("void MainWindow::startExportCdng("),
                                       QStringLiteral("void MainWindow::startExportMlv("),
                                       QStringLiteral("void MainWindow::startExportAVFoundation("),
                                       QStringLiteral("void MainWindow::on_actionExportCurrentFrame_triggered(") })
    {
        exportBodies.append(functionBody(mainWindow, signature));
    }
    exportBodies.append(readRepoFile(QStringLiteral("platform/qt/SingleFrameExportDialog.cpp")));
    // The two frame-reading export bodies call the export entry, not a playback one.
    ASSERT_TRUE(exportBodies.at(0).contains(QStringLiteral("getMlvProcessedFrame16(")));
    for (const QString & body : exportBodies)
    {
        ASSERT_TRUE(body.size() > 0);
        for (const QString & name : entries) ASSERT_FALSE(body.contains(name));
        ASSERT_FALSE(body.contains(QStringLiteral("renderFrame(")));
    }
}

// CPU-DUALISO-REDUCED-RECON-PLAYBACK-ONLY-1 r15 (master merge): the save/restore X-macro claims
// "every record the reset above clears". The merge brought CUDA-RECON-DUALISO-TIMER-SPLIT-1's
// g_llrawproc_last_dual_iso_gpu_split into the reset; a record the reset clears but the save
// misses comes back zero after the consuming debayer while dual_iso_ms is restored, so the
// split bundle's other_ms would claim the whole dual_iso. Every last-run record the reset names
// is in the macro.
TEST(Debayered16HonourScaleWiring, SaveRestoreCoversEveryRecordTheResetClears)
{
    const QString llrawproc = readRepoFile(QStringLiteral("src/mlv/llrawproc/llrawproc.c"));
    const QString reset = functionBody(llrawproc, QStringLiteral("void llrpResetLastRunTimingForCurrentThread(void)\n{"));
    const int macroAt = llrawproc.indexOf(QStringLiteral("#define LLRP_LAST_RUN_TIMING(X)"));
    ASSERT_TRUE(macroAt >= 0);
    const int macroEnd = llrawproc.indexOf(QStringLiteral("\n\n"), macroAt);
    ASSERT_TRUE(macroEnd > macroAt);
    const QString macro = llrawproc.mid(macroAt, macroEnd - macroAt);
    QStringList names;
    int at = 0;
    const QString prefix = QStringLiteral("g_llrawproc_last_");
    while ((at = reset.indexOf(prefix, at)) >= 0)
    {
        int end = at + prefix.size();
        while (end < reset.size() && (reset.at(end).isLetterOrNumber() || reset.at(end) == QLatin1Char('_'))) ++end;
        const QString name = reset.mid(at, end - at);
        if (!names.contains(name)) names.append(name);
        at = end;
    }
    ASSERT_TRUE(names.contains(QStringLiteral("g_llrawproc_last_dual_iso_gpu_split")));
    ASSERT_TRUE(names.size() >= 13);
    for (const QString & name : names) ASSERT_TRUE(macro.contains(QStringLiteral(", ") + name + QStringLiteral(")")));
    // The two helper resets clear these.
    ASSERT_TRUE(reset.contains(QStringLiteral("llrawproc_reset_dual_iso_full20bit_timing();")));
    ASSERT_TRUE(macro.contains(QStringLiteral(", g_llrawproc_last_dual_iso_full20bit_timing)")));
    ASSERT_TRUE(reset.contains(QStringLiteral("llrpResetLastPreDualIsoFixTelemetry();")));
    ASSERT_TRUE(macro.contains(QStringLiteral(", g_llrawproc_last_pre_dualiso_fix_ms)")));
    ASSERT_TRUE(macro.contains(QStringLiteral(", g_llrawproc_last_pre_dualiso_fix_completed)")));
}

// CPU-DEBAYERED-FRAME-MS-STALE-RESIDUE-1: getMlvLastDebayeredFrameMilliseconds() and the debayer-stage getters are the
// render thread's LAST recording entry. drawFrame's OutputDebayered16 branch reaches one (renderDebayered16FromSlot) only
// when its GPU branch (GPU AMaZE, GPU bilinear, or the bilinear's own CPU fallback) did not render the frame, so a frame
// that branch rendered reported the previous CPU frame's debayered_frame_ms (a warm-up's, say). drawFrame clears the
// debayer-stage records before that branch, times the bilinear's CPU fallback itself, and reads the debayered-frame
// record only through debayered16DrawDebayeredFrameMs (pipeline-tested), for both debayered_frame_ms and the exclusive split.
TEST(Debayered16HonourScaleWiring, DrawFrameReportsADebayeredFrameOnlyFromThisDrawsOwnDebayer)
{
    const QString source = readRepoFile(QStringLiteral("platform/qt/RenderFrameThread.cpp"));
    ASSERT_EQ(1, source.count(QStringLiteral("getMlvLastDebayeredFrameMilliseconds()")));
    const int drawAt = source.indexOf(QStringLiteral("void RenderFrameThread::drawFrame( int slotIndex,"));
    ASSERT_TRUE(drawAt >= 0);
    const QString body = source.mid(drawAt);
    const int flagDeclAt = body.indexOf(QStringLiteral("bool debayered16CpuEntryRan = true;"));
    const int fallbackDeclAt = body.indexOf(QStringLiteral("double debayered16GpuBranchCpuDebayerMs = 0.0;"));
    const int branchAt = body.indexOf(QStringLiteral(
        "else if ( outputMode == OutputDebayered16 && !slot.rawImage16.empty() )\n"
        "    {\n"));
    const int resetAt = body.indexOf(QStringLiteral("resetMlvLastDebayerStageMilliseconds();"), branchAt);
    const int gpuAt = body.indexOf(QStringLiteral("if ( useGpuAmazeDebayer && m_pMlvObject )"), branchAt);
    const int bilinearStartAt = body.indexOf(QStringLiteral("const double gpuBilinearFrameStart = mlv_stage_timing_now();"), gpuAt);
    const int bilinearReadAt = body.indexOf(QStringLiteral("m_gpuBilinearDebayerRawFrame.data() );"), gpuAt);
    // Adversary 3b8a688e A1: the fallback's total is its own decode + llrawproc (the raw-float read) plus its own CPU
    // debayer, never the failed GPU attempt between them.
    const int rawFloatMsAt = body.indexOf(QStringLiteral(
        "const double gpuBilinearRawFloatMs = ( mlv_stage_timing_now() - gpuBilinearFrameStart ) * 1000.0;"), gpuAt);
    const int gpuAttemptAt = body.indexOf(QStringLiteral("gpuBilinearDebayerApplyGpuOffscreen( m_gpuBilinearDebayerRawFrame.data(),"), gpuAt);
    const int fallbackStartAt = body.indexOf(QStringLiteral("const double cpuFallbackStart = mlv_stage_timing_now();"), gpuAt);
    const int cpuFallbackAt = body.indexOf(QStringLiteral("debayerBasic( slot.rawImage16.data(),"), gpuAt);
    const int cpuFallbackMsAt = body.indexOf(QStringLiteral(
        "debayered16GpuBranchCpuDebayerMs =\n"
        "                    gpuBilinearRawFloatMs + ( mlv_stage_timing_now() - cpuFallbackStart ) * 1000.0;"), gpuAt);
    ASSERT_TRUE(rawFloatMsAt > bilinearReadAt);
    ASSERT_TRUE(gpuAttemptAt > rawFloatMsAt);
    ASSERT_TRUE(fallbackStartAt > gpuAttemptAt);
    ASSERT_TRUE(cpuFallbackAt > fallbackStartAt);
    ASSERT_EQ(2, body.count(QStringLiteral("gpuBilinearFrameStart"))); // its declaration and the raw-float interval
    ASSERT_EQ(2, body.count(QStringLiteral("cpuFallbackStart")));      // its declaration and the fallback interval
    const int flagAt = body.indexOf(QStringLiteral("debayered16CpuEntryRan = !renderedDebayeredFrame;"), gpuAt);
    const int cpuBranchAt = body.indexOf(QStringLiteral("if ( !renderedDebayeredFrame )"), gpuAt);
    const int dispatchAt = body.indexOf(QStringLiteral("renderDebayered16FromSlot("), gpuAt);
    ASSERT_TRUE(flagDeclAt >= 0);
    ASSERT_TRUE(fallbackDeclAt > flagDeclAt);
    ASSERT_TRUE(branchAt > fallbackDeclAt);
    ASSERT_TRUE(resetAt > branchAt);
    ASSERT_TRUE(gpuAt > resetAt);
    // Advisory 50130df4 A1: the reset is the branch's first statement, unconditional: between the branch's opening brace
    // and its first declaration there is nothing but comments and that one call.
    const QString branchHead = QStringLiteral(
        "else if ( outputMode == OutputDebayered16 && !slot.rawImage16.empty() )\n"
        "    {\n");
    const int firstDeclAt = body.indexOf(QStringLiteral("bool usedGpuBilinearDebayer = false;"), branchAt);
    ASSERT_TRUE(firstDeclAt > resetAt);
    QString preamble = body.mid(branchAt + branchHead.size(), firstDeclAt - branchAt - branchHead.size());
    preamble.remove(QRegularExpression(QStringLiteral("/\\*.*?\\*/"), QRegularExpression::DotMatchesEverythingOption));
    preamble.remove(QRegularExpression(QStringLiteral("//[^\\n]*")));
    ASSERT_EQ(std::string("resetMlvLastDebayerStageMilliseconds();"), preamble.simplified().toStdString());
    ASSERT_TRUE(bilinearStartAt > gpuAt);
    ASSERT_TRUE(bilinearReadAt > bilinearStartAt);
    ASSERT_TRUE(cpuFallbackAt > bilinearReadAt);
    ASSERT_TRUE(cpuFallbackMsAt > cpuFallbackAt);
    ASSERT_TRUE(flagAt > cpuFallbackMsAt);
    ASSERT_TRUE(cpuBranchAt > flagAt);
    ASSERT_TRUE(dispatchAt > cpuBranchAt);
    ASSERT_EQ(2, body.count(QStringLiteral("debayered16CpuEntryRan = "))); // the declaration and the one assignment
    ASSERT_EQ(1, body.count(QStringLiteral("debayered16GpuBranchCpuDebayerMs =\n")));
    const int readAt = body.indexOf(QStringLiteral(
        "const double debayeredFrameMs =\n"
        "        debayered16DrawDebayeredFrameMs( debayered16CpuEntryRan,\n"
        "                                         getMlvLastDebayeredFrameMilliseconds(),\n"
        "                                         debayered16GpuBranchCpuDebayerMs );"));
    const int exclusiveAt = body.indexOf(QStringLiteral(
        "const double debayerExclusiveMs = qMax( 0.0,\n"
        "                                            debayeredFrameMs\n"
        "                                                - renderThreadRawUint16Ms"));
    const int insertAt = body.indexOf(QStringLiteral(
        "slot.stageTimingTelemetry.insert( QStringLiteral(\"debayered_frame_ms\"),\n"
        "                                      debayeredFrameMs );"));
    ASSERT_TRUE(readAt > dispatchAt);
    ASSERT_TRUE(exclusiveAt > readAt);
    ASSERT_TRUE(insertAt > exclusiveAt);
}