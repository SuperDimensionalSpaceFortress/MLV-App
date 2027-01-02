#include "../common/minitest.h"

#include <cstdio>
#include <string>
#include "../../src/batch/BatchRenderedVideoPlan.h"
/* GUI-free: BatchRunner.h includes only QString + the batch type/plan headers, so the static stretch
 * helpers are reachable without linking BatchRunner.cpp. */
#include "../../src/batch/BatchRunner.h"

/* Pins the pure, GUI-free pieces of the E4-1 rendered-video runner.
 *
 * Everything here is reachable without linking BatchRunner.cpp (which pulls in
 * MainWindow.h and the whole GUI), because the pure plan helpers live in
 * BatchRenderedVideoPlan.cpp. The runner's process orchestration is proven end-to-end instead, by
 * running the real binary against tests/fixtures/clips/tiny_dual_iso.mlv. */

/* ---------------------------------------------------------------------------
 * ffmpeg stream-dump parsing -- the aspect check the roadmap's blocking proof names.
 *
 * The two dumps below are VERBATIM ffmpeg n4.4 output captured from this repo's own
 * shipped binary (platform/qt/FFmpeg/ffmpegWin64.zip), not hand-written approximations.
 * That matters: the value of these tests is that they fail if ffmpeg's format changes.
 * ------------------------------------------------------------------------- */

/* Real output for a file THIS runner produced (square pixels, so no [SAR] bracket). */
static QString squarePixelDump()
{
    return QStringLiteral(
        "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from 'C:/mlvtmp/e4-1-proof/out/aspect-check.mp4':\n"
        "  Metadata:\n"
        "    encoder         : Lavf58.76.100\n"
        "  Duration: 00:00:00.08, start: 0.000000, bitrate: 265739 kb/s\n"
        "  Stream #0:0(und): Video: h264 (High) (avc1 / 0x31637661), yuv420p(tv, bt709), 5424x2268, 267513 kb/s, 23.98 fps, 23.98 tbr, 11988 tbn, 47.95 tbc (default)\n"
        "    Metadata:\n"
        "      handler_name    : VideoHandler\n" );
}

/* Real output for a deliberately NON-square file, which is how a genuine aspect defect
 * would present: the picture would be re-stretched on playback. */
static QString nonSquarePixelDump()
{
    return QStringLiteral(
        "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from 'C:/mlvtmp/e4-1-proof/out/sar-nonsquare.mp4':\n"
        "  Duration: 00:00:01.00, start: 0.000000, bitrate: 108 kb/s\n"
        "  Stream #0:0(und): Video: h264 (High) (avc1 / 0x31637661), yuv420p, 720x576 [SAR 16:15 DAR 4:3], 104 kb/s, 25 fps, 25 tbr, 12800 tbn, 50 tbc (default)\n" );
}

TEST( RenderedVideoRunner, FfmpegDumpYieldsCodecContainerAndGeometry )
{
    const BatchRenderedVideoFfmpegDumpFacts facts =
        batchRenderedVideoFfmpegDumpFacts( squarePixelDump() );

    ASSERT_TRUE( facts.parsed );
    ASSERT_EQ( std::string("h264"), (facts.codecName).toStdString() );
    ASSERT_EQ( std::string("mov,mp4,m4a,3gp,3g2,mj2"), (facts.formatNames).toStdString() );
    ASSERT_EQ( 5424, facts.width );
    ASSERT_EQ( 2268, facts.height );
}

/* The load-bearing case: no [SAR] bracket must be read as SQUARE, and must be labelled
 * as an inference rather than as something ffmpeg asserted. */
TEST( RenderedVideoRunner, AbsentSarBracketMeansSquarePixelsAndIsLabelledImplied )
{
    const BatchRenderedVideoFfmpegDumpFacts facts =
        batchRenderedVideoFfmpegDumpFacts( squarePixelDump() );

    ASSERT_EQ( std::string("1:1(implied)"), (facts.sampleAspectRatio).toStdString() );
    ASSERT_TRUE( batchRenderedVideoSampleAspectIsSquare( facts.sampleAspectRatio ) );
    /* 5424:2268 reduced by gcd 12. A wrong gcd would still "look reasonable", so the
     * exact reduced value is pinned rather than merely a non-empty string. */
    ASSERT_EQ( std::string("452:189"), (facts.displayAspectRatio).toStdString() );
}

/* The teeth. If this check cannot fail, it is not a check -- and a parser that has only
 * ever been run against good input is untested. */
TEST( RenderedVideoRunner, NonSquareSarIsParsedAndRejected )
{
    const BatchRenderedVideoFfmpegDumpFacts facts =
        batchRenderedVideoFfmpegDumpFacts( nonSquarePixelDump() );

    ASSERT_TRUE( facts.parsed );
    ASSERT_EQ( 720, facts.width );
    ASSERT_EQ( 576, facts.height );
    ASSERT_EQ( std::string("16:15"), (facts.sampleAspectRatio).toStdString() );
    ASSERT_EQ( std::string("4:3"), (facts.displayAspectRatio).toStdString() );
    ASSERT_FALSE( batchRenderedVideoSampleAspectIsSquare( facts.sampleAspectRatio ) );
}

/* Fail closed: unparsable text must report NOTHING rather than a confident default,
 * because `parsed` is what gates the codec/container/aspect failures downstream. */
TEST( RenderedVideoRunner, UnparsableDumpClaimsNothing )
{
    for( const QString & text : QStringList{ QString(),
                                             QStringLiteral("ffmpeg version n4.4\n"),
                                             QStringLiteral("Input #0, mov,mp4, from 'x':\n  Stream #0:0: Audio: aac, 48000 Hz\n") } )
    {
        const BatchRenderedVideoFfmpegDumpFacts facts =
            batchRenderedVideoFfmpegDumpFacts( text );
        ASSERT_FALSE( facts.parsed );
        ASSERT_EQ( 0, facts.width );
        ASSERT_TRUE( facts.sampleAspectRatio.isEmpty() );
    }
}

TEST( RenderedVideoRunner, EmptySampleAspectIsTreatedAsSquare )
{
    /* ffprobe renders an UNSET sample aspect ratio as "0:1"; that is not a degenerate
     * ratio and must not be reported as an aspect defect. */
    ASSERT_TRUE( batchRenderedVideoSampleAspectIsSquare( QString() ) );
    ASSERT_TRUE( batchRenderedVideoSampleAspectIsSquare( QStringLiteral("1:1") ) );
    ASSERT_TRUE( batchRenderedVideoSampleAspectIsSquare( QStringLiteral("0:1") ) );
    ASSERT_FALSE( batchRenderedVideoSampleAspectIsSquare( QStringLiteral("16:15") ) );
    ASSERT_FALSE( batchRenderedVideoSampleAspectIsSquare( QStringLiteral("64:45") ) );
}

/* ---------------------------------------------------------------------------
 * Atomic-write temporary path.
 * ------------------------------------------------------------------------- */

/* THE MARKER MUST GO BEFORE THE EXTENSION. ffmpeg selects its muxer from the output
 * file extension, so a trailing marker makes it fail with "Unable to find a suitable
 * output format" -- observed exactly that way on the first end-to-end run of this path,
 * and this test is what stops it coming back. */
TEST( RenderedVideoRunner, PartialOutputPathKeepsTheExtensionLast )
{
    ASSERT_EQ( std::string("C:/out/clip.mlvapp-partial.mp4"), (batchRenderedVideoPartialOutputPath( QStringLiteral("C:/out/clip.mp4") )).toStdString() );
    /* A dotted directory or basename must not confuse the suffix split. */
    ASSERT_EQ( std::string("C:/my.dir/clip.v2.mlvapp-partial.mov"), (batchRenderedVideoPartialOutputPath( QStringLiteral("C:/my.dir/clip.v2.mov") )).toStdString() );
    /* No extension at all -> marker simply appended. */
    ASSERT_EQ( std::string("C:/out/clip.mlvapp-partial"), (batchRenderedVideoPartialOutputPath( QStringLiteral("C:/out/clip") )).toStdString() );
}

/* Fail closed rather than writing to a bare marker file. */
TEST( RenderedVideoRunner, PartialOutputPathRefusesEmptyInput )
{
    ASSERT_TRUE( batchRenderedVideoPartialOutputPath( QString() ).isEmpty() );
    ASSERT_TRUE( batchRenderedVideoPartialOutputPath( QStringLiteral("   ") ).isEmpty() );
}

/* ---------------------------------------------------------------------------
 * Re-aiming the ffmpeg command at the atomic-write temporary.
 * ------------------------------------------------------------------------- */

static BatchRenderedVideoFfmpegCommandPlan readyCommandPlan()
{
    BatchRenderedVideoFfmpegCommandPlan plan;
    plan.ready = true;
    plan.rawInputArguments = QStringLiteral("-r 23.976 -y -f rawvideo -s 5424x2268 -pix_fmt rgb48 -i -");
    plan.videoArguments    = QStringLiteral("-c:v libx264 -preset medium -crf 14 -pix_fmt yuv420p");
    plan.colorArguments    = QStringLiteral("-color_primaries bt709 -color_trc bt709 -colorspace bt709");
    plan.filterArguments   = QStringLiteral("-vf scale=in_color_matrix=bt601:out_color_matrix=bt709");
    plan.audioArguments    = QString();
    return plan;
}

/* The comment on batchRenderedVideoFfmpegArgumentsWithOutputPath claims the ONLY
 * difference from the assembled plan is the output token. This asserts that claim
 * literally: rebuild the expected string from the same parts and compare. */
TEST( RenderedVideoRunner, ArgumentsWithOutputPathDifferOnlyInTheOutputToken )
{
    const BatchRenderedVideoFfmpegCommandPlan plan = readyCommandPlan();
    const QString retargeted = batchRenderedVideoFfmpegArgumentsWithOutputPath(
        plan, QStringLiteral("C:/out/clip.mlvapp-partial.mp4") );

    const QString expected = QStringLiteral("%1 %2 %3 %4 %5 \"%6\"")
        .arg(plan.rawInputArguments)
        .arg(plan.videoArguments)
        .arg(plan.colorArguments)
        .arg(plan.filterArguments)
        .arg(plan.audioArguments)
        .arg(QStringLiteral("C:/out/clip.mlvapp-partial.mp4"));

    ASSERT_EQ( expected.toStdString(), retargeted.toStdString() );
    /* Every encoder/colour/filter decision survived the re-aim. */
    ASSERT_TRUE( retargeted.contains( QStringLiteral("-c:v libx264") ) );
    ASSERT_TRUE( retargeted.contains( QStringLiteral("-crf 14") ) );
    ASSERT_TRUE( retargeted.contains( QStringLiteral("out_color_matrix=bt709") ) );
}

/* An unrunnable invocation is the correct answer for a caller that forgot to check --
 * far better than a truncated command that ffmpeg would partially honour. */
TEST( RenderedVideoRunner, ArgumentsWithOutputPathRefuseUnreadyPlanOrEmptyPath )
{
    BatchRenderedVideoFfmpegCommandPlan notReady = readyCommandPlan();
    notReady.ready = false;
    ASSERT_TRUE( batchRenderedVideoFfmpegArgumentsWithOutputPath(
        notReady, QStringLiteral("C:/out/clip.mp4") ).isEmpty() );

    ASSERT_TRUE( batchRenderedVideoFfmpegArgumentsWithOutputPath(
        readyCommandPlan(), QString() ).isEmpty() );
}

/* ---------------------------------------------------------------------------
 * Re-aiming the MEDIA PROBE at the file actually under verification -- [B2].
 *
 * The plan bakes the FINAL output path into its probe arguments at plan-build time. After
 * verification moved ahead of the publish ([B1]), executing that string verbatim meant the
 * ffprobe branch inspected the PREVIOUS export on any re-run, and because a successful
 * parse suppresses the ffmpeg-dump fallback, the codec / container / SAR checks passed
 * against a file that was never the one being verified.
 *
 * This is the level the defect actually lives at, so it is the level that is pinned. An
 * end-to-end test would need both a pre-existing output AND a resolvable ffprobe, which is
 * not reachable from this suite -- MLVApp ships no ffprobe and the resolver searches the
 * application directory, PATH and the ffmpeg sibling directory, none of which a console test
 * controls.
 * ------------------------------------------------------------------------- */

/* [R-1], LANE-4 review of 29af0972..6d52f0ae, folded into this block per fable SEQ 1217 [2].
 *
 * This fixture is built by the REAL builder, not hand-written. The earlier version
 * hand-wrote `plan.arguments` as a literal, which made the drift test below vacuous: the
 * format string is duplicated between batchRenderedVideoMediaProbeCommandPlanFromContracts
 * and batchRenderedVideoMediaProbeArgumentsWithPath, and that test is the ONLY thing
 * holding them together -- so if the production builder gained a flag, production would
 * drift and the test would still compare the re-aimed string against a stale literal and
 * pass. Building the fixture through the real chain means the drift test now fails when
 * the two actually diverge, which is the whole reason it exists. */
static BatchRenderedVideoMediaProbeCommandPlan readyProbePlan()
{
    BatchExportFormatRequest request =
        batchExportFormatRequestFromString(QStringLiteral("h264"));
    BatchRenderedVideoTarget target =
        batchRenderedVideoTargetFromRequest(request);
    BatchRenderedVideoOutputPlan outputPlan =
        batchRenderedVideoOutputPlanFromPaths(
            QStringLiteral("C:/clips/M16-1327.MLV"),
            QStringLiteral("C:/renders"),
            target);
    BatchRenderedVideoOutputVerificationPlan verificationPlan =
        batchRenderedVideoOutputVerificationPlanFromOutput( outputPlan, target );
    return batchRenderedVideoMediaProbeCommandPlanFromContracts(
        verificationPlan,
        batchRenderedVideoMediaProbeBinaryPlanFromResolvedPath(
            QStringLiteral("ffprobe"),
            QStringLiteral("C:/tools/ffprobe.exe") ) );
}

/* The fixture is only useful if the real chain actually produced a ready plan -- a builder
 * change that made it unready would otherwise turn every assertion below into a vacuous
 * pass against an empty string. */
TEST( RenderedVideoRunner, ProbePlanFixtureIsBuiltByTheRealBuilderAndIsReady )
{
    const BatchRenderedVideoMediaProbeCommandPlan plan = readyProbePlan();
    ASSERT_TRUE( plan.commandReady );
    ASSERT_FALSE( plan.arguments.isEmpty() );
    ASSERT_FALSE( plan.expectedOutputPath.isEmpty() );
    /* The builder derives this from the output plan; pinning it keeps the path-bearing
     * assertions below meaningful rather than accidentally true. */
    ASSERT_EQ( std::string("C:/renders/M16-1327.mp4"), plan.expectedOutputPath.toStdString() );
}

TEST( RenderedVideoRunner, MediaProbeArgumentsNameTheProbedFileNotThePlannedOutput )
{
    const BatchRenderedVideoMediaProbeCommandPlan plan = readyProbePlan();
    /* Derived from the plan's own final path via the production helper, so this stays
     * correct if the builder's output naming ever changes. */
    const QString partial = batchRenderedVideoPartialOutputPath( plan.expectedOutputPath );
    const QString args = batchRenderedVideoMediaProbeArgumentsWithPath( plan, partial );

    /* The whole point: the FINAL path must NOT appear, or the probe reads the wrong file.
     * Checked as a whole token, because the final path is a SUBSTRING of the partial path
     * only if the marker were appended -- it is not, the marker goes before the extension,
     * so an exact-token absence check is the right test. */
    ASSERT_TRUE( args.contains( partial ) );
    ASSERT_FALSE( args.endsWith( plan.expectedOutputPath ) );
    ASSERT_EQ( std::string("-v error -show_format -show_streams -of json C:/renders/M16-1327.mlvapp-partial.mp4"),
               args.toStdString() );
    /* And the plan's own declared output path is left alone -- it correctly names the
     * artefact the caller was promised, and the verification report depends on it. */
    ASSERT_EQ( std::string("C:/renders/M16-1327.mp4"), plan.expectedOutputPath.toStdString() );
}

/* Only the probed path may differ from the plan's own argument string. A drifting flag set
 * would silently change what ffprobe reports and therefore what is checked. */
TEST( RenderedVideoRunner, MediaProbeArgumentsDifferFromThePlanOnlyInThePath )
{
    const BatchRenderedVideoMediaProbeCommandPlan plan = readyProbePlan();
    const QString rebuilt =
        batchRenderedVideoMediaProbeArgumentsWithPath( plan, plan.expectedOutputPath );
    ASSERT_EQ( plan.arguments.toStdString(), rebuilt.toStdString() );
}

/* A path containing spaces must be quoted, or splitCommand() would tear it into several
 * arguments and ffprobe would read neither file. */
TEST( RenderedVideoRunner, MediaProbeArgumentsQuoteASpacedPath )
{
    const QString spaced = QStringLiteral("C:/my renders/clip.mlvapp-partial.mp4");
    const QString args = batchRenderedVideoMediaProbeArgumentsWithPath( readyProbePlan(), spaced );
    ASSERT_EQ( std::string("-v error -show_format -show_streams -of json \"C:/my renders/clip.mlvapp-partial.mp4\""),
               args.toStdString() );
}

/* Fail closed: an unrunnable invocation is far better than one silently aimed at the
 * wrong file, because the caller skips the branch and the dump fallback still checks the
 * right one. */
TEST( RenderedVideoRunner, MediaProbeArgumentsRefuseUnreadyPlanOrEmptyPath )
{
    BatchRenderedVideoMediaProbeCommandPlan notReady = readyProbePlan();
    notReady.commandReady = false;
    ASSERT_TRUE( batchRenderedVideoMediaProbeArgumentsWithPath(
        notReady, QStringLiteral("C:/renders/clip.mlvapp-partial.mp4") ).isEmpty() );

    ASSERT_TRUE( batchRenderedVideoMediaProbeArgumentsWithPath(
        readyProbePlan(), QString() ).isEmpty() );
    ASSERT_TRUE( batchRenderedVideoMediaProbeArgumentsWithPath(
        readyProbePlan(), QStringLiteral("   ") ).isEmpty() );
}

/* ---------------------------------------------------------------------------
 * Runner prerequisites.
 * ------------------------------------------------------------------------- */

/* The gate that kept E4-1 unimplemented was a hardcoded `false`. These assertions are
 * what make flipping it back a test failure rather than a silent regression. */
TEST( RenderedVideoRunner, VideoOnlyPrerequisitesAreReadyAndAudioGapIsExplicit )
{
    const BatchRenderedVideoRunnerPrerequisites prerequisites =
        batchRenderedVideoRunnerPrerequisitesForCurrentBuild();

    ASSERT_TRUE( prerequisites.processingParityReady );
    ASSERT_TRUE( prerequisites.frameProcessingReady );
    ASSERT_TRUE( prerequisites.ffmpegExecutionReady );
    ASSERT_TRUE( prerequisites.outputVerificationReady );
    ASSERT_TRUE( prerequisites.headlessRunnerReady );
    ASSERT_TRUE( prerequisites.videoOnlyRunnerReady );
    ASSERT_TRUE( prerequisites.ready );

    /* Audio muxing is deferred to E4-2, and the deferral must stay LEGIBLE: a reader of
     * the summary has to be able to see the gap rather than infer it from silence. */
    ASSERT_FALSE( prerequisites.audioMuxReady );
    ASSERT_FALSE( prerequisites.limitation.isEmpty() );
    ASSERT_TRUE( prerequisites.reason.isEmpty() );

    const QString summary =
        batchRenderedVideoRunnerPrerequisitesSummary( prerequisites );
    ASSERT_TRUE( summary.contains( QStringLiteral("runner-ready=true") ) );
    ASSERT_TRUE( summary.contains( QStringLiteral("runner-audio-mux-ready=false") ) );
    ASSERT_FALSE( summary.contains( QStringLiteral("runner-limitation=none") ) );
}

/* Stretch defaults shared by the CDNG and rendered runners. A receipt that was never
 * loaded leaves stretch at -1, and a headless export that skips the GUI's fill-in emits
 * squeezed output for binned modes (5D3 1080p is binning_x=3/binning_y=1). */
TEST( RenderedVideoRunner, UnsetStretchFallsBackToTheClipAspectBands )
{
    /* An explicit receipt value always wins. */
    ASSERT_NEAR( 2.0, BatchRunner::effectiveStretchFactorX( 2.0 ), 1e-9 );
    ASSERT_NEAR( 1.75, BatchRunner::effectiveStretchFactorY( 1.75, 3.0f ), 1e-9 );

    /* Unset (-1) falls back to the band the clip's RAWC aspect lands in. */
    ASSERT_NEAR( STRETCH_H_100, BatchRunner::effectiveStretchFactorX( -1.0 ), 1e-9 );
    ASSERT_NEAR( STRETCH_V_100, BatchRunner::effectiveStretchFactorY( -1.0, 1.0f ), 1e-9 );
    ASSERT_NEAR( STRETCH_V_167, BatchRunner::effectiveStretchFactorY( -1.0, 1.67f ), 1e-9 );
    ASSERT_NEAR( STRETCH_V_300, BatchRunner::effectiveStretchFactorY( -1.0, 3.0f ), 1e-9 );

    /* No RAWC info at all is treated as square, not as an out-of-band value. */
    ASSERT_NEAR( STRETCH_V_100, BatchRunner::effectiveStretchFactorY( -1.0, 0.0f ), 1e-9 );

    double stretchX = 0.0;
    double stretchY = 0.0;
    BatchRunner::effectiveStretchFactors( 1.0, 1.0, 0.8f,
                                          &stretchX, &stretchY );
    ASSERT_NEAR( STRETCH_H_125, stretchX, 1e-9 );
    ASSERT_NEAR( STRETCH_V_100, stretchY, 1e-9 );
    BatchRunner::effectiveStretchFactors( -1.0, -1.0, 4.0f / 3.0f,
                                          &stretchX, &stretchY );
    ASSERT_NEAR( STRETCH_H_125, stretchX, 1e-9 );
    ASSERT_NEAR( STRETCH_V_167, stretchY, 1e-9 );
    BatchRunner::effectiveStretchFactors( 2.0, 1.75, 0.8f,
                                          &stretchX, &stretchY );
    ASSERT_NEAR( 2.0, stretchX, 1e-9 );
    ASSERT_NEAR( 1.75, stretchY, 1e-9 );
}

TEST( RenderedVideoRunner, FlagsSuspiciousRawcAspectAnomaly )
{
    /* The reported clip: portrait raw data whose header says 3x5, shape 0.478. */
    ASSERT_TRUE( CdngSequenceExport::isSuspiciousRawcAspect( 1808, 2268, 3, 5 ) );
    /* The same data with 3x1, square pixels in both directions, a common 3x5 mode, and a portrait crop of one (0.561). */
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 1808, 2268, 3, 1 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 1920, 1080, 1, 1 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 1080, 1920, 1, 1 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 2160, 1200, 3, 5 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 640, 684, 3, 5 ) );
    /* Two sound crops under 1:2: only the one that meets all three conditions is flagged. */
    ASSERT_TRUE( CdngSequenceExport::isSuspiciousRawcAspect( 480, 600, 3, 5 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 400, 1000, 1, 1 ) );
}

/* Each limit with the other two conditions met, so only the limit decides. */
TEST( RenderedVideoRunner, RawcAspectAnomalyLimits )
{
    /* Ratio over 1.25; the shape is 0.48 and 0.476. */
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 600, 1000, 4, 5 ) );
    ASSERT_TRUE( CdngSequenceExport::isSuspiciousRawcAspect( 600, 1000, 100, 126 ) );
    /* Shape under 0.5: 0.5004, 0.5 and 0.4998. */
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 834, 1000, 3, 5 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 1000, 1200, 3, 5 ) );
    ASSERT_TRUE( CdngSequenceExport::isSuspiciousRawcAspect( 833, 1000, 3, 5 ) );
    /* Raw width under the raw height; the shape is 0.334, 0.333 and 0.333. */
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 1001, 1000, 1, 3 ) );
    ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( 1000, 1000, 1, 3 ) );
    ASSERT_TRUE( CdngSequenceExport::isSuspiciousRawcAspect( 999, 1000, 1, 3 ) );
}

TEST( RenderedVideoRunner, RawcAspectAnomalyIsQuietWithoutFourPositiveNumbers )
{
    const int good[4] = { 1808, 2268, 3, 5 };
    ASSERT_TRUE( CdngSequenceExport::isSuspiciousRawcAspect( good[0], good[1], good[2], good[3] ) );
    for( int i = 0; i < 4; ++i )
        for( const int bad : { 0, -1, -good[i] } )
        {
            int v[4] = { good[0], good[1], good[2], good[3] };
            v[i] = bad;
            ASSERT_FALSE( CdngSequenceExport::isSuspiciousRawcAspect( v[0], v[1], v[2], v[3] ) );
            ASSERT_TRUE( CdngSequenceExport::rawcAspectAnomalyLine( QStringLiteral("clip"), v[0], v[1], v[2], v[3] ).isEmpty() );
        }
}

/* The same three limits in whole numbers, which cannot round, over sizes and samplings a header can hold (16 bits, and the sum of
 * two bytes), with extra weight on the pairs around each limit. */
TEST( RenderedVideoRunner, RawcAspectAnomalyMatchesAnExactOracle )
{
    const auto oracle = []( long long w, long long h, long long sx, long long sy ) {
        return 4 * sy > 5 * sx && w < h && 2 * w * sx < h * sy;
    };
    uint32_t state = 20261231u;
    const auto next = [&state]( int bound ) {
        state = state * 1664525u + 1013904223u;
        return static_cast<int>( ( state >> 8 ) % static_cast<uint32_t>( bound ) ) + 1;
    };
    int flagged = 0;
    int quiet = 0;
    const int generated = 200000;
    for( int i = 0; i < generated; ++i )
    {
        const int sx = next( i % 2 ? 510 : 8 );
        const int sy = i % 3 == 0 ? sx * 5 / 4 + next( 3 ) - 2 : next( i % 2 ? 510 : 8 );
        const int h = next( 65535 );
        int w = next( 65535 );
        if( i % 5 == 0 ) w = h + next( 3 ) - 2;
        if( i % 5 == 1 ) w = static_cast<int>( static_cast<long long>( h ) * sy / ( 2 * sx ) ) + next( 3 ) - 2;
        if( w <= 0 || w > 65535 || sy <= 0 || sy > 510 ) continue; /* no header can hold it */
        const bool expected = oracle( w, h, sx, sy );
        ASSERT_EQ( expected, CdngSequenceExport::isSuspiciousRawcAspect( w, h, sx, sy ) );
        ++( expected ? flagged : quiet );
    }
    std::printf( "[RAWC-ASPECT] oracle: generated=%d compared=%d flagged=%d quiet=%d\n", generated, flagged + quiet, flagged, quiet );
    ASSERT_TRUE( flagged > 20000 );
    ASSERT_TRUE( quiet > 20000 );
}

TEST( RenderedVideoRunner, RawcAspectAnomalyLineSaysWhatItIsAbout )
{
    ASSERT_EQ( std::string("[BATCH] RAWC_ASPECT_ANOMALY plain name raw=1808x2268 sampling=3x5 ratio=1.667 header_shape=0.478"
                           " (from the clip header; the export size can differ)\n"),
               CdngSequenceExport::rawcAspectAnomalyLine( QStringLiteral("plain name"), 1808, 2268, 3, 5 ).toStdString() );
    ASSERT_TRUE( CdngSequenceExport::rawcAspectAnomalyLine( QStringLiteral("plain name"), 640, 684, 3, 5 ).isEmpty() );

    ASSERT_EQ( std::string("[BATCH] RAWC_ASPECT_ANOMALY a%2\\u000d\\u000a[BATCH] b%1 raw=1808x2268 sampling=3x5 ratio=1.667"
                           " header_shape=0.478 (from the clip header; the export size can differ)\n"),
               CdngSequenceExport::rawcAspectAnomalyLine( QStringLiteral("a%2\r\n[BATCH] b%1"), 1808, 2268, 3, 5 ).toStdString() );
}

/* Every character a name can hold: what comes out has no control character and no line separator but the line feed at the end. The
 * backslash is written like them, because it starts the escape, and so is half a surrogate pair, which the log's UTF-8 cannot hold. */
TEST( RenderedVideoRunner, RawcAspectAnomalyLineIsOneLineForEveryCharacter )
{
    const QString plain = CdngSequenceExport::rawcAspectAnomalyLine( QStringLiteral("ab"), 1808, 2268, 3, 5 );
    for( int c = 0; c <= 0xffff; ++c )
    {
        const bool escaped = c < 0x20 || ( c >= 0x7f && c <= 0x9f ) || c == 0x2028 || c == 0x2029 || c == '\\'
                          || ( c >= 0xd800 && c <= 0xdfff );
        const QString shown = escaped ? QStringLiteral("\\u") + QString::number( c, 16 ).rightJustified( 4, QLatin1Char('0') )
                                      : QString( QChar( static_cast<ushort>( c ) ) );
        const QString line = CdngSequenceExport::rawcAspectAnomalyLine(
            QStringLiteral("a") + QChar( static_cast<ushort>( c ) ) + QStringLiteral("b"), 1808, 2268, 3, 5 );
        QString expected = plain;
        expected.replace( QStringLiteral(" ab "), QStringLiteral(" a") + shown + QStringLiteral("b ") );
        ASSERT_TRUE( line == expected );
        ASSERT_EQ( 1, static_cast<int>( line.count( QLatin1Char('\n') ) ) );
        ASSERT_TRUE( line.endsWith( QLatin1Char('\n') ) );
    }
}

/* sol r4 blocker 2: a name with a line feed and a name that spells the escape with a real backslash gave the same line. Every name
 * must be readable back from its line, so no two names can share one. */
TEST( RenderedVideoRunner, RawcAspectAnomalyLineTellsTwoNamesApart )
{
    const auto lineOf = []( const QString &name ) {
        return CdngSequenceExport::rawcAspectAnomalyLine( name, 1808, 2268, 3, 5 );
    };
    const QString head = QStringLiteral("[BATCH] RAWC_ASPECT_ANOMALY ");
    const QString tail = lineOf( QString() ).mid( head.size() );
    ASSERT_TRUE( tail.startsWith( QStringLiteral(" raw=") ) );

    const QString lineFeed = QStringLiteral("take\nnext");
    const QString spelled = QStringLiteral("take\\u000anext");
    ASSERT_FALSE( lineOf( lineFeed ) == lineOf( spelled ) );
    ASSERT_EQ( ( head + QStringLiteral("take\\u000anext") + tail ).toStdString(), lineOf( lineFeed ).toStdString() );
    ASSERT_EQ( ( head + QStringLiteral("take\\u005cu000anext") + tail ).toStdString(), lineOf( spelled ).toStdString() );
    const QString ordinary = QStringLiteral("M16-1327 take%2 \"u000a\"");
    ASSERT_EQ( ( head + ordinary + tail ).toStdString(), lineOf( ordinary ).toStdString() );

    /* Adversary c5cf3770 A3: the log is UTF-8, which turns every lone half of a surrogate pair into the same character. A whole pair
     * prints as it is. */
    const QChar high( 0xd83d );
    const QChar low( 0xde00 );
    const QString oneHalf = QStringLiteral("take") + high + QLatin1Char('x');
    const QString otherHalf = QStringLiteral("take") + low + QLatin1Char('x');
    ASSERT_FALSE( lineOf( oneHalf ).toUtf8() == lineOf( otherHalf ).toUtf8() );
    const QString pair = QStringLiteral("take") + high + low + QLatin1Char('x');
    ASSERT_TRUE( lineOf( pair ) == head + pair + tail );
    ASSERT_TRUE( lineOf( QString( low ) + high ) == head + QStringLiteral("\\ude00\\ud83d") + tail );

    /* The reader's side: a backslash is always the start of \uXXXX. Null for anything else. */
    const auto readBack = []( const QString &shown ) {
        QString name;
        for( int i = 0; i < shown.size(); ++i )
        {
            if( shown.at( i ) != QLatin1Char('\\') ) { name += shown.at( i ); continue; }
            const QString digits = shown.mid( i + 2, 4 );
            const ushort code = digits.toUShort( nullptr, 16 );
            if( shown.mid( i + 1, 1 ) != QStringLiteral("u")
             || digits != QString::number( code, 16 ).rightJustified( 4, QLatin1Char('0') ) ) return QString();
            name += QChar( code );
            i += 5;
        }
        return name;
    };
    const QString alphabet = QStringLiteral("\\\\\\uu005acd%1\n\r") + QChar( 0x85 ) + QChar( 0x2028 ) + QChar( 0x2029 )
                           + high + low;
    uint32_t state = 20261231u;
    const auto next = [&state]( int bound ) {
        state = state * 1664525u + 1013904223u;
        return static_cast<int>( ( state >> 8 ) % static_cast<uint32_t>( bound ) );
    };
    for( int i = 0; i < 20000; ++i )
    {
        QString name;
        for( int n = next( 12 ) + 1; n > 0; --n ) name += alphabet.at( next( static_cast<int>( alphabet.size() ) ) );
        const QString line = QString::fromUtf8( lineOf( name ).toUtf8() ); /* as a reader of the log gets it */
        ASSERT_TRUE( line.startsWith( head ) && line.endsWith( tail ) );
        ASSERT_TRUE( readBack( line.mid( head.size(), line.size() - head.size() - tail.size() ) ) == name );
    }
}
