/*!
 * \file PresentSetupSampleReader.h
 * PLAYBACK-WINDOWED-S2-BLUR-UPLOAD-STALL-1 r7 (CoS G10): the readers that turn a present's setup timing into the
 * PresentSetupSample the slip histogram counts. They were static functions in MainWindow.cpp, where only source-text pins
 * could reach them (r6 pass 13 A1: a whole-struct reassignment that drops the allocation flag passes every such pin).
 * Here a console test drives them: a fresh allocation must arrive flagged on every route MainWindow uses (the presenter
 * snapshot, the telemetry read-back, and the presented frame's full sample). The test also counts every mention of the
 * flag in this file, so keep it to the two reader assignments.
 * Qt Core only (QJsonObject); the presenter's GpuPresentSetupTiming is taken as a template so this header never pulls
 * the OpenGL headers into the console tests.
 */
#pragma once

#include "GpuPresentTailWindow.h"
#include "PlaybackSlipHistogram.h"

#include <QJsonObject>
#include <QString>

namespace present_setup_reader
{

inline double telemetryMs( const QJsonObject &timing, const char *key )
{
    return timing.value( QString::fromLatin1( key ) ).toDouble();
}

/*! A present's setup total and timed parts as stageTimingTelemetry carries them (one reader for the presented frame and
 *  the present that showed nothing). */
inline playback_slip::PresentSetupSample fromTelemetry( const QJsonObject &timing )
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample s;
    s.totalMs = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_ms" );
    const auto part = [&s]( SetupPart p ) -> double & { return s.partsMs[static_cast<size_t>( p )]; };
    part( SetupPart::Program ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_program_ms" );
    part( SetupPart::Lut ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_lut_ms" );
    part( SetupPart::BlurDrain ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_blur_drain_ms" );
    part( SetupPart::BlurUpload ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_blur_upload_ms" );
    part( SetupPart::BlurCheck ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_blur_check_ms" );
    part( SetupPart::Realloc ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_realloc_ms" );
    part( SetupPart::Sampling ) = telemetryMs( timing, "gpu_playback_recon_texture_present_setup_sampling_ms" );
    // r5 (r4 adversary pass 10 A1): the presenter allocated a fresh texture (never startup)
    s.textureAllocated = timing.value(
        QStringLiteral( "gpu_playback_recon_texture_present_setup_texture_allocated" ) ).toBool();
    return s;
}

/*! The same, straight from a presenter's setup snapshot (GpuPresentSetupTiming) and its setup_ms, before a later
 *  presenter replaces them. */
template <class SetupTiming>
inline playback_slip::PresentSetupSample fromTiming( const SetupTiming &st, double setupMs )
{
    using playback_slip::SetupPart;
    playback_slip::PresentSetupSample s;
    s.totalMs = setupMs;
    const auto part = [&s]( SetupPart p ) -> double & { return s.partsMs[static_cast<size_t>( p )]; };
    part( SetupPart::Program ) = st.program_ms;
    part( SetupPart::Lut ) = st.lut_ms;
    part( SetupPart::BlurDrain ) = st.blur_drain_ms;
    part( SetupPart::BlurUpload ) = st.blur_upload_ms;
    part( SetupPart::BlurCheck ) = st.blur_check_ms;
    part( SetupPart::Realloc ) = st.realloc_ms;
    part( SetupPart::Sampling ) = st.sampling_ms;
    s.textureAllocated = st.texture_allocated;   // r5 (r4 adversary pass 10 A1)
    return s;
}

/*! The presented frame's full sample, as notePresentSetup receives it: the telemetry read-back plus the LUT rebuild, this
 *  frame's own tail (PLAYBACK-PRESENT-TAIL-TIMING-1), the fullscreen state and the display frame (startup vs steady).
 *  \a lutMiss must outlive the notePresentSetup call (it copies the string). Every field the read-back set is kept. */
inline playback_slip::PresentSetupSample forPresentedFrame( const QJsonObject &timing, const char *lutMiss, bool tailKnown,
                                                            const GpuPresentTailTiming &tail, bool fullscreen,
                                                            int displayFrame )
{
    playback_slip::PresentSetupSample s = fromTelemetry( timing );
    s.lutRebuilt = timing.value( QStringLiteral( "gpu_playback_recon_texture_present_setup_lut_rebuilt" ) ).toBool();
    s.lutMiss = lutMiss;
    s.tailKnown = tailKnown;
    s.tail.prevKnown = tail.prev_known;
    s.tail.prevPostPaintMs = tail.prev_post_paint_ms;
    s.tail.prevPostSwapMs = tail.prev_post_swap_ms;
    s.tail.swapReturnToSetupMs = tail.swap_return_to_setup_ms;
    s.tail.qtPaintSwaps = tail.qt_paint_swaps;
    s.tail.qtPaintSwapMaxMs = tail.qt_paint_swap_max_ms;
    s.tail.grabSwaps = tail.grab_swaps;
    s.tail.guiIdleKnown = tail.gui_idle_known;
    s.tail.guiIdleMs = tail.gui_idle_ms;
    s.tail.guiIdleWaits = tail.gui_idle_waits;
    s.tail.runnerSleepMs = tail.runner_sleep_ms;
    s.tail.runnerSleeps = tail.runner_sleeps;
    s.fullscreen = fullscreen;
    s.displayFrame = displayFrame;
    return s;
}

} // namespace present_setup_reader
