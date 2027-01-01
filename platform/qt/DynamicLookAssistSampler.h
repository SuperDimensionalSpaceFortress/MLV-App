#ifndef DYNAMIC_LOOK_ASSIST_SAMPLER_H
#define DYNAMIC_LOOK_ASSIST_SAMPLER_H

/* LOOK-ASSIST-DYNAMIC-1: reusable background worker for Dynamic / Time-Keyframed
 * Look Assist sampling. Opens a private MLV_OPEN_FULL handle (with caching disabled
 * beforehand so all clip frames are accessible without spawning cache threads or
 * writing .MAPP files) and a private processingObject_t (freed via processingFreeClone
 * so transfer-function allocations never leak) so live GUI playback and rendering are
 * never blocked or mutated. Uses shared monotonic generation + stopped flags checked
 * both before QMetaObject::invokeMethod and inside the queued lambda, explicit
 * stopAndJoin() shutdown, and QObject::destroyed cancellation so callbacks queued
 * before stop/cancel or receiver teardown become guaranteed no-ops.
 *
 * PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: start() can be given an isolated sampler (a child process, see
 * DynamicLookAssistProcess.h) that is asked first, on this worker thread. When it gives a reason instead of a curve, the
 * sampling above runs here, once. */

#include "../../src/batch/LookAssistAnalysis.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeMapping.h"
#include "../../src/mlv_include.h"
#include "DualIsoPatternMapping.h"
#include "LookAssistLifecyclePolicy.h"
#include "ReceiptSettings.h"
#include "VisualCaptureSourceGuard.h"

#include <QCryptographicHash>
#include <QFileInfo>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace lookassist {

// What the export's solver would have sampled its curve with, for the sampler that does it later.
struct LookAssistCurveInputs
{
    ReceiptSettings receipt;   // the grade as the solver left it
    int downscaleFactor = 0;
    LookAssistKeyframe anchor;
    LookAssistWhiteBalanceBounds wbBounds;
    llrawprocObject_t raw{};   // of the solver's clip, for its settings only: what it points to is freed with that clip
    ReceiptApplier::RawState rawState;   // of that clip when it samples: not always what the receipt gives on a fresh clip
    QByteArray source;   // DynamicLookAssistSampler::sourceId() of that clip
};

} // namespace lookassist

class DynamicLookAssistSampler
{
public:
    // A cached index can omit the CURV block even when the file header
    // matches. Bind the table actually used to decode the live clip.
    static QByteArray linearisationId( const mlvObject_t *clip )
    {
        if( !clip ) return {};
        if( !clip->linearise_lut ) return QByteArrayLiteral( "none" );
        const auto bytes = QByteArray::fromRawData( reinterpret_cast<const char *>( clip->linearise_lut ),
            int( MLV_LINEARISE_LUT_ENTRIES * sizeof( *clip->linearise_lut ) ) );
        return QCryptographicHash::hash( bytes, QCryptographicHash::Sha256 ).toHex();
    }

    // What clipIndex() reads of an open clip. Only immutable indexed fields are copied (never live worker
    // counters, mutable VIDF headers, or mutex state). The copy is quick, also for a clip with millions of frames; the
    // digest is computed on the sampler thread.
    struct ClipCopy
    {
        mlvObject_t clip = {};
        std::vector<frame_index_t> frames;
        std::vector<uint16_t> table;

        explicit ClipCopy( const mlvObject_t &open )
        {
            clip.RAWI = open.RAWI;
            clip.original_black_level = open.original_black_level;
            clip.original_white_level = open.original_white_level;
            clip.MLVI = open.MLVI;
            clip.RAWC = open.RAWC;
            clip.IDNT = open.IDNT;
            clip.EXPO = open.EXPO;
            clip.WBAL = open.WBAL;
            clip.DISO = open.DISO;
            clip.DARK = open.DARK;
            clip.dark_frame_offset = open.dark_frame_offset;
            clip.filenum = open.filenum;
            clip.frames = open.frames;
            if( open.video_index && open.frames > 0 )
            {
                frames.assign( open.video_index, open.video_index + open.frames );
                clip.video_index = frames.data();
            }
            if( open.linearise_lut )
            {
                table.assign( open.linearise_lut, open.linearise_lut + MLV_LINEARISE_LUT_ENTRIES );
                clip.linearise_lut = table.data();
            }
        }
        ClipCopy( const ClipCopy & ) = delete;
        ClipCopy &operator=( const ClipCopy & ) = delete;
    };

    // Identifies the external dark frame that a clip has loaded; empty when it has none. Only for a comparison in this process.
    static QByteArray darkFrameId( mlvObject_t *clip )
    {
        if( !clip || !clip->llrawproc ) return {};
        if( const RawRead *read = RawRead::inUse( clip ) ) return read->m_darkFrame;
        pthread_mutex_lock( &clip->llrawproc_mutex );
        const ReceiptApplier::RawUnlock unlock{ &clip->llrawproc_mutex };
        return lockedDarkFrameId( clip );
    }

    static QByteArray lockedDarkFrameId( const mlvObject_t *clip )
    {
        const auto *raw = clip->llrawproc;
        if( raw->dark_frame_loaded_mode != 1 /* DF_EXT */ || !raw->dark_frame_data || !raw->dark_frame_size ) return {};
        return QByteArray::number( raw->dark_frame_size ) + '/' + QByteArray::number( raw->dark_frame_hdr.black_level )
            + '/' + QByteArray::number( qulonglong( qHashBits( raw->dark_frame_data, raw->dark_frame_size, 1 ) ) );
    }

    // ReceiptApplier::loadedDarkFrameDigest(), which is empty also while another thread holds the lock.
    static QByteArray darkFrameDigest( mlvObject_t *clip )
    {
        if( const RawRead *read = RawRead::inUse( clip ) ) return read->m_darkFrameDigest;
        return ReceiptApplier::loadedDarkFrameDigest( clip );
    }

    // What darkFrameId(), darkFrameDigest() and captureCalibration() read under the lock of the RAW state, in one read that never waits
    // for it. While a Use of it lives, they answer its thread from it and take no lock: another thread that has the lock by then changes
    // nothing. For a click that may not wait any more once it has changed something.
    class RawRead
    {
    public:
        // False when another thread holds the lock: then nothing is known.
        bool take( mlvObject_t *clip )
        {
            m_clip = nullptr;
            m_known = false;
            if( !clip || !clip->llrawproc || pthread_mutex_trylock( &clip->llrawproc_mutex ) != 0 ) return false;
            const ReceiptApplier::RawUnlock unlock{ &clip->llrawproc_mutex };
            const auto *raw = clip->llrawproc;
            m_state = { raw->diso_pattern, raw->diso_auto_correction, raw->diso_ev_correction, raw->diso_black_delta, 0, 0, 0 };
            m_darkFrame = lockedDarkFrameId( clip );
            m_darkFrameDigest = ReceiptApplier::lockedDarkFrameDigest( clip );
            m_clip = clip;
            m_known = true;
            return true;
        }
        // take(), for a request that goes on without it: while another thread has the lock, or when there is no time left to read, the
        // dark frame of the clip is "not known". While this read is in use, darkFrameId() does not wait for the lock either, and
        // captureCalibration() has no answer.
        const RawRead &takeOrUnknown( mlvObject_t *clip, bool mayRead )
        {
            if( mayRead && take( clip ) ) return *this;
            m_known = false;
            m_clip = clip;
            m_darkFrame = unknownDarkFrame();
            m_darkFrameDigest = QByteArray();
            return *this;
        }
        static QByteArray unknownDarkFrame() { return QByteArrayLiteral( "?" ); }
        const llrawproc_runtime_state_t &state() const { return m_state; }
        // Whether this read has the same external dark frame as an earlier one. The digest was not known when it is empty. One that was not
        // known at all cannot differ: its owner compares the selection of the file instead.
        bool sameDarkFrame( const QByteArray &id, const QByteArray &digest ) const
        { return id == unknownDarkFrame() || ( m_darkFrame == id && ( digest.isEmpty() || m_darkFrameDigest == digest ) ); }
        const QByteArray &darkFrameDigest() const { return m_darkFrameDigest; }
        // take(), and the Dual ISO match is still the given one.
        bool takeUnchanged( mlvObject_t *clip, const llrawproc_runtime_state_t &before )
        { return take( clip ) && llrpSharedRuntimeStateEqual( &m_state, &before ); }
        // Runs a read of the RAW state while no other thread can write it. False, and nothing is run, when another thread holds the lock.
        template<class Read> static bool whileStill( mlvObject_t *clip, Read read )
        {
            if( !clip || !clip->llrawproc || pthread_mutex_trylock( &clip->llrawproc_mutex ) != 0 ) return false;
            const ReceiptApplier::RawUnlock unlock{ &clip->llrawproc_mutex };
            const auto *raw = clip->llrawproc;
            read( { raw->diso_pattern, raw->diso_auto_correction, raw->diso_ev_correction, raw->diso_black_delta, 0, 0, 0 } );
            return true;
        }
        static const RawRead *inUse( const mlvObject_t *clip )
        {
            const RawRead *read = current();
            return read && read->m_clip && read->m_clip == clip ? read : nullptr;
        }
        class Use
        {
        public:
            explicit Use( const RawRead &read ) : m_before( current() ) { current() = &read; }
            ~Use() { current() = m_before; }
            Use( const Use & ) = delete;
            Use &operator=( const Use & ) = delete;
        private:
            const RawRead *m_before;
        };
    private:
        friend class DynamicLookAssistSampler;
        static const RawRead *&current() { static thread_local const RawRead *read = nullptr; return read; }
        const mlvObject_t *m_clip = nullptr;
        bool m_known = false;
        llrawproc_runtime_state_t m_state{};
        QByteArray m_darkFrame;
        QByteArray m_darkFrameDigest;
    };

    // For the thread of the window, which does not wait for a render: a RawRead that is in use as long as this lives. While another thread
    // has the lock, nothing is known of the RAW state. A read that is in use already stays. use = false: no read, and the caller waits.
    class TryRead
    {
    public:
        TryRead( mlvObject_t *clip, bool use )
        {
            if( use && !RawRead::inUse( clip ) ) m_use.emplace( m_read.takeOrUnknown( clip, true ) );
        }
        TryRead( const TryRead & ) = delete;
        TryRead &operator=( const TryRead & ) = delete;
    private:
        RawRead m_read;
        std::optional<RawRead::Use> m_use;
    };

    struct Job
    {
        uint64_t generation = 0;
        QString clipPath;
        QByteArray liveLinearisation;
        llrawproc_runtime_state_t calibration{};
        ReceiptSettings receipt;
        const void *receiptIdentity = nullptr;
        int cutIn0 = 0;
        int cutOut0 = 0;
        lookassist::LookAssistKeyframe anchorKeyframe;
        lookassist::LookAssistWhiteBalanceBounds wbBounds;
        lookassist::LookAssistDynamicConfig config;
        int downscaleFactor = 8;
        QByteArray expectedSourceStamp;
        QByteArray expectedDarkFrame;
        bool requireDarkFrame = false;
        bool requireSourceIdentity = false;
        // Whether the receipt sampled is the RAW state on screen at launch. The player's own fact: it is not sent to a child.
        bool rawStateMatches = true;
        // The player's own facts too. The clip on screen: a private open that reads another index is refused; null when there
        // is nothing to compare. The external dark frame on screen (darkFrameId(), empty when none is loaded): a sample taken
        // with another one is refused; not checked when the grade uses none.
        std::shared_ptr<const ClipCopy> openClip;
        bool checkDarkFrame = false;
        QByteArray liveDarkFrame;
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
        // Ends the work as the deadline does, but without an answer: for a caller that waits for the sampler. Asked on every thread that
        // samples. It is not sent to a child.
        std::function<bool()> expired;
        // Asks for the stamp of the clip that is open, on the thread of the callback and directly before it. Another one than
        // expectedSourceStamp refuses the result: a write after the sampler's own last question. The player's own fact, not sent to a child.
        std::function<QByteArray()> stampAtDelivery;
        // Private clips metered in parallel. Part of the job, so that a child process uses the player's count.
        int workerCount = qBound( 1, QThread::idealThreadCount() / 4, 4 );
        // Each private clip starts as the export's solver leaves its own when it samples, not as the player shows the clip:
        // see openConfiguredClip(). Set by useCurveInputs().
        bool solverStart = false;
        ReceiptApplier::RawState solverRaw;   // for solverStart only
    };

    // Makes the job sample the curve that the export's solver would sample inline.
    static void useCurveInputs( Job &job, const lookassist::LookAssistCurveInputs &inputs )
    {
        job.solverStart = true;
        job.solverRaw = inputs.rawState;
        job.receipt = inputs.receipt;
        job.calibration = {};   // that solver matches the Dual ISO exposures by itself
        job.downscaleFactor = inputs.downscaleFactor;
        job.anchorKeyframe = inputs.anchor;
        job.wbBounds = inputs.wbBounds;
    }

    // After useCurveInputs(): the external dark frame is the one that solver had, whatever is on screen by now.
    static void useSolversDarkFrame( Job &job )
    {
        job.checkDarkFrame = false;
        job.requireDarkFrame = job.receipt.rawFixesEnabled() && job.receipt.darkFrameEnabled() == 1;
        job.expectedDarkFrame = job.requireDarkFrame ? QByteArray::fromHex( job.receipt.darkFrameDigest().toLatin1() ) : QByteArray();
    }

    // The first and the last frame that the export's solver would sample its curve over.
    static std::pair<int, int> solverCut( const lookassist::LookAssistCurveInputs &inputs, int totalFrames )
    {
        ReceiptSettings grade = inputs.receipt;
        return ReceiptApplier::dynamicCurveCut( grade.cutIn(), grade.cutOut(), totalFrames );
    }

    // The start of the sampler: the external dark frame of the open clip, which its job needs. path: the file that is selected for it. The
    // digest stays empty, and the worker refuses the job, when it is not known or is not the one that the receipt was saved with.
    // ofTheSolver: the job samples a solver's curve for editing, with the dark frame of that solver. Another one on screen, or one that is
    // not known now, takes the credit only.
    static void fillDarkFrame( Job &job, mlvObject_t *clip, const QString &path, bool ofTheSolver = false )
    {
        if( ofTheSolver ) useSolversDarkFrame( job );
        else job.requireDarkFrame = ReceiptApplier::snapshotLiveDarkFrame( job.receipt, clip, path );
        if( !job.requireDarkFrame ) return;
        const QByteArray onScreen = darkFrameDigest( clip );
        if( ofTheSolver )
        {
            if( onScreen != job.expectedDarkFrame ) job.rawStateMatches = false;
            return;
        }
        job.expectedDarkFrame = onScreen;
        if( !job.receipt.darkFrameDigest().isEmpty()
            && job.receipt.darkFrameDigest() != QString::fromLatin1( job.expectedDarkFrame.toHex() ) )
            job.expectedDarkFrame.clear();
    }

    // Positive methods bypass automatic matching, so neither component
    // may still be asking the decoder to compute a value.
    static bool usableCalibration( const llrawproc_runtime_state_t &state )
    {
        const int method = state.diso_auto_correction;
        if( method != -1 && method != -2 && method != 1 && method != 2 ) return false;
        if( method > 0 && ( state.diso_ev_correction == 1.0 || state.diso_black_delta == -1 ) ) return false;
        return state.diso_ev_correction == 1.0
            || ( state.diso_ev_correction <= -0.5 && state.diso_ev_correction >= -6.0 );
    }

    // Snapshot the decoder under its own lock. The display can still show the
    // previous frame's sliders after a reset or a Fast-to-HQ transition.
    static bool captureCalibration( mlvObject_t *clip, ReceiptSettings &receipt,
                                    llrawproc_runtime_state_t &out )
    {
        out = {};
        const RawRead *read = RawRead::inUse( clip );
        if( read && !read->m_known ) return false;
        if( !receipt.rawFixesEnabled() || receipt.dualIso() < 1 ) return true;
        llrawproc_runtime_state_t live{};
        if( read ) live = read->state();
        if( receipt.dualIso() != 1 )
        {
            // Fast is sampled with the pattern of the controls. An edit that has not reached the decoder is no grade on screen.
            return !llrpGetDualIsoValidity( clip )
                || ( ( read || llrpGetSharedRuntimeState( clip, &live ) )
                     && dualIsoPatternIsLive( receipt.dualIsoPattern(), live.diso_pattern ) );
        }
        if( !( read || llrpGetSharedRuntimeState( clip, &live ) ) || !llrpHQDualIso( clip ) ) return false;
        // Keep the signed pattern (auto-detected vs fixed), matching method,
        // and unrounded manual values. Mutable per-frame DNG levels are unrelated.
        if( !usableCalibration( live ) ) return false;
        out = { live.diso_pattern, live.diso_auto_correction,
                live.diso_ev_correction, live.diso_black_delta, 0, 0, 0 };
        return true;
    }

    static QByteArray calibrationId( const llrawproc_runtime_state_t &state )
    {
        return QByteArray::number( state.diso_pattern ) + '/' + QByteArray::number( state.diso_auto_correction )
            + '/' + QByteArray::number( state.diso_ev_correction, 'g', 17 )
            + '/' + QByteArray::number( state.diso_black_delta );
    }

    // Whether the solve on the export's private clip measured the RAW state on screen. That clip matches HQ Dual ISO by itself,
    // as the export does, so on screen the match has to be the automatic one too: no other method and no pattern set by hand.
    // Chroma smoothing is left out: the solve can change it, and its value goes on screen with the grade. With an external dark
    // frame the answer is no: only a delivery of the sampler names the picture that its curve was measured with.
    static bool measuredAsOnScreen( const llrawprocObject_t &measured, const llrawprocObject_t &screen )
    {
        if( measured.fix_raw != screen.fix_raw ) return false;
        if( !screen.fix_raw ) return true;
        if( screen.dark_frame == 1 ) return false;
        if( measured.vertical_stripes != screen.vertical_stripes || measured.focus_pixels != screen.focus_pixels
            || measured.fpi_method != screen.fpi_method || measured.bad_pixels != screen.bad_pixels
            || measured.bps_method != screen.bps_method || measured.bpi_method != screen.bpi_method
            || measured.pattern_noise != screen.pattern_noise || measured.deflicker_target != screen.deflicker_target
            || measured.dark_frame != screen.dark_frame || measured.dual_iso != screen.dual_iso ) return false;
        if( !screen.dual_iso ) return true;
        if( measured.diso_averaging != screen.diso_averaging || measured.diso_alias_map != screen.diso_alias_map
            || measured.diso_frblending != screen.diso_frblending ) return false;
        if( screen.dual_iso == 2 )
            return llrawproc_analysis_seed( &measured ).diso_pattern == llrawproc_analysis_seed( &screen ).diso_pattern;
        return screen.diso_auto_correction < 0 && measured.diso_auto_correction == screen.diso_auto_correction
            && screen.diso_pattern <= 0;
    }

    // Whether a clip shows HQ Dual ISO with the match by ISO, which the solver's clip and the sampler's make for themselves: what
    // compute_match_exposure_scalars() in dualiso.c gives and the decoder then publishes. An edited match, one by histogram and one
    // that is still to come are others.
    static bool showsMatchByIso( const llrawprocObject_t &clip )
    {
        const int low = qMin( clip.diso1, clip.diso2 );
        int high = qMax( clip.diso1, clip.diso2 );
        if( low <= 0 || clip.diso_auto_correction != -1 ) return false;
        double stops = std::log2( high / low );   // the ratio of integers, as there
        if( high >= 6400 && stops > 0 )
        {
            high /= 2;
            stops -= 1;
        }
        const int black = clip.dark_frame ? 0 : qBound( 0, high / 100 - low / 100, 100 );
        return stops >= 0.5 && clip.diso_ev_correction == -qMin( stops, 6.0 ) && clip.diso_black_delta == black;
    }

    // The same for a curve that the sampler takes from the solver's state, against the clip on screen. That state can hold other
    // levels and another chroma smoothing than the grade that landed, so here they count too, and so does the applied Dual ISO match.
    // The sampler compares the external dark frame itself, and pixelMapsAreOnScreen() the maps.
    static bool curveInputsAreOnScreen( const lookassist::LookAssistCurveInputs &inputs, const mlvObject_t &live )
    {
        llrawprocObject_t measured = inputs.raw;
        llrawprocObject_t screen = *live.llrawproc;
        if( getMlvBlackLevel( &live ) != inputs.rawState.black || getMlvWhiteLevel( &live ) != inputs.rawState.white
            || ( screen.fix_raw && screen.chroma_smooth != inputs.rawState.chromaSmooth ) ) return false;
        if( screen.fix_raw && screen.dual_iso == 1 && !showsMatchByIso( screen ) ) return false;
        if( measured.dark_frame == 1 && screen.dark_frame == 1 ) measured.dark_frame = screen.dark_frame = 0;
        return measuredAsOnScreen( measured, screen );
    }

    // Whether the clip on screen uses the pixel maps that the solver's clip had. Another frame or a picked pixel can change them while
    // the clip stays open, so this is asked at the launch and again when the curve lands. The window asks, and a render can have the lock
    // of the RAW state for long, so this never waits for it. While another thread has it the maps are not known, and the answer is no.
    static bool pixelMapsAreOnScreen( const lookassist::LookAssistCurveInputs &inputs, mlvObject_t *live, processingObject_t *processing )
    {
        if( !processing ) return false;
        const auto sameMap = []( const pixel_map &screen, int status, const ReceiptApplier::PixelMap &solver ) {
            const size_t count = screen.pixels ? screen.count : 0;
            if( status != solver.status || count != solver.pixels.size() ) return false;
            for( size_t i = 0; i < count; ++i )
                if( screen.pixels[i].x != solver.pixels[i].first || screen.pixels[i].y != solver.pixels[i].second ) return false;
            return true;
        };
        bool same = false;
        RawRead::whileStill( live, [&]( const llrawproc_runtime_state_t & ) {
            const auto *raw = live->llrawproc;
            same = !raw->fix_raw || ( ( !raw->bad_pixels || sameMap( raw->bad_pixel_map, raw->bpm_status, inputs.rawState.badPixels ) )
                                      && ( !raw->focus_pixels
                                           || sameMap( raw->focus_pixel_map, raw->fpm_status, inputs.rawState.focusPixels ) ) );
        } );
        return same;
    }

    // Names the solver's state in the digest of the sampling inputs.
    static QByteArray rawStateId( const ReceiptApplier::RawState &state )
    {
        QCryptographicHash hash( QCryptographicHash::Sha256 );
        const auto add = [&hash]( const QByteArray &number ) { hash.addData( QByteArray( number + '/' ) ); };
        for( const int value : { state.chromaSmooth, state.black, state.white, state.dngBlack, state.dngWhite, state.processingWhite } )
            add( QByteArray::number( value ) );
        add( QByteArray::number( double( state.processingBlack ), 'g', 9 ) );
        for( const auto *map : { &state.badPixels, &state.focusPixels } )
        {
            add( QByteArray::number( map->status ) );
            add( QByteArray::number( qulonglong( map->pixels.size() ) ) );
            if( !map->pixels.empty() )
                hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( map->pixels.data() ),
                                                       int( map->pixels.size() * sizeof( map->pixels[0] ) ) ) );
        }
        return hash.result().toHex();
    }

    static bool installCalibration( mlvObject_t *clip, const llrawproc_runtime_state_t &state )
    {
        if( !clip || !clip->llrawproc || !llrpHQDualIso( clip ) || !llrpGetFixRawMode( clip ) ) return false;
        if( !usableCalibration( state ) ) return false;
        auto *raw = clip->llrawproc;
        raw->diso_pattern = state.diso_pattern;
        raw->diso_auto_correction = state.diso_auto_correction;
        raw->diso_ev_correction = state.diso_ev_correction;
        raw->diso_black_delta = state.diso_black_delta;
        raw->analysis_calibration = state;
        const auto seed = llrawproc_analysis_seed( raw );
        return llrpSharedRuntimeStateEqual( &seed, &state );
    }

    struct Result
    {
        uint64_t generation = 0;
        const void *receiptIdentity = nullptr;
        bool success = false;
        bool cancelled = false;
        bool sourceIdentityMatched = false;
        QByteArray sourceStamp;                             // openStamp() of the files that were sampled; empty when that was not checked
        lookassist::LookAssistKeyframeCurve curve;
        int workersStarted = 0;
        int workersSampled = 0;
        bool allSamplesMeasured = false;
        int openedSamplerClips = 0;                         // private clips this process opened; 0 when a child sampled
        QByteArray clipIndex;                               // clipIndex() of all those private clips; empty when they differ or lack a part of the grade
        bool sampledInChild = false;
        // Why the isolated sampler gave no curve. From this process: clip_changed, no_thread when there was none for the worker, or
        // no_memory when that ran out while the worker was at it.
        QString fallback = QStringLiteral( "none" );
        qint64 elapsedMs = 0;                               // from the start of the task to the end of its sampling (not to the callback)

        // The fields of the look_assist.dynamic.sampler record. The digest is of the sampler's curve, before manual trims.
        QString recordFields() const
        {
            return QStringLiteral( "mode=%1 fallback=%2 elapsed_ms=%3 curve_sha256=%4" )
                .arg( sampledInChild ? QStringLiteral( "child" ) : QStringLiteral( "inprocess" ), fallback )
                .arg( elapsedMs )
                .arg( curve.isEmpty() ? QStringLiteral( "none" )
                    : QString::fromLatin1( QCryptographicHash::hash(
                          curve.serialize().toUtf8(), QCryptographicHash::Sha256 ).toHex() ) );
        }
    };

    // Null. Only a test sets it, while no task runs: it is told, on the worker of that sampler, of each job that got as far as the open of its clip.
    using JobWatch = void ( * )( const DynamicLookAssistSampler &, const Job & );
    static JobWatch &jobWatchForTest() { static JobWatch watch = nullptr; return watch; }

    // Calls attempt() again, 100 ms after it has thrown, until it does not throw. Once two seconds have passed on the clock of now(), no
    // other try begins; one that runs by then may end. pause() returns true to end this earlier. True: a try succeeded.
    template<typename Attempt, typename Now, typename Pause>
    static bool triedForTwoSeconds( const Attempt &attempt, const Now &now, const Pause &pause )
    {
        const auto end = now() + std::chrono::seconds( 2 );
        for( ;; )
        {
            try { attempt(); return true; }
            catch( ... ) {}
            if( pause( std::chrono::milliseconds( 100 ) ) || now() >= end ) return false;
        }
    }

    using CompletionCallback = std::function<void( const Result & )>;
    using ProgressCallback = std::function<void( int completed, int total )>;

    // Keep an unmeasured multi-key estimate (one reading was too dark to meter) for manual editing while preserving
    // allSamplesMeasured=false so automated Play and child replies never certify it.
    static bool shouldPublishSampledCurve( bool ok, bool allSamplesMeasured,
                                           const lookassist::LookAssistKeyframeCurve &curve )
    {
        return ok && !curve.isEmpty() && ( allSamplesMeasured || curve.isDynamic() );
    }

    // Match ReceiptApplier::sampleDynamicLookAssistCurve(): fewer than 4 scheduled
    // samples always run serially on one worker, and external dark frames cap at 1.
    static int maxWorkersForSchedule( const Job &job, int64_t sampleCount = -1 )
    {
        ReceiptSettings requested = job.receipt;
        const int configuredMax = requested.darkFrameEnabled() == 1
            ? 1 : qBound( 1, job.workerCount, 4 );
        const int64_t start = qMax( 0, job.cutIn0 );
        const int64_t cutFrames = int64_t( job.cutOut0 ) - start + 1;
        const int64_t maxConfigSamples = qBound(
            2, job.config.maxKeyframes, lookassist::kLookAssistDynamicMaxSerializedKeyframes );
        const int64_t possibleSamples = sampleCount >= 0
            ? sampleCount : qMin<int64_t>( cutFrames, maxConfigSamples );
        if( possibleSamples < 2 ) return 0;
        if( possibleSamples < 4 ) return 1;
        return configuredMax;
    }

    static bool validMeasurementCounts( const Job &job,
                                        int workersStarted,
                                        int workersSampled,
                                        bool allSamplesMeasured,
                                        int64_t sampleCount = -1,
                                        int64_t nonAnchorSamples = -1 )
    {
        if( !allSamplesMeasured ) return false;
        const int maxWorkers = maxWorkersForSchedule( job, sampleCount );
        if( workersStarted < 1 || workersStarted > maxWorkers ) return false;
        // Each worker starts with a frame of its own, the anchor's last, and a complete run metered them all. So every
        // worker metered one, unless there were fewer such frames. More than one worker needs 4 samples, 3 without the anchor.
        const int64_t most = nonAnchorSamples >= 0 ? qMin<int64_t>( workersStarted, nonAnchorSamples ) : workersStarted;
        const int64_t least = nonAnchorSamples >= 0 ? most : qMin( workersStarted, 3 );
        return workersSampled >= qMax<int64_t>( 1, least ) && workersSampled <= most;
    }

    // What an isolated sampler returns: a curve with verified measurement counts, or the reason there is none. Neither: it was cancelled.
    struct IsolatedOutcome
    {
        lookassist::LookAssistKeyframeCurve curve;
        QString fallback;
        int workersStarted = 0;
        int workersSampled = 0;
        bool allSamplesMeasured = false;
        bool sourceIdentityMatched = false;
    };
    /* Called on the worker thread, which it may block. It must return soon after the cancellation query turns true, and may
     * keep neither callback. */
    using IsolatedSampler = std::function<IsolatedOutcome(
        const Job &, const std::function<bool()> &cancelled, const ProgressCallback & )>;

    // Starts a new worker thread in place of QThread::start(), for a test: the system can refuse the thread, and then it does not run.
    using ThreadStart = std::function<void( QThread & )>;
    // openStamp(), or what a test has in its place: each question to the files of a sample and of its landing.
    using SourceStamp = std::function<QByteArray( const mlvObject_t * )>;

    explicit DynamicLookAssistSampler( ThreadStart startThread = nullptr, SourceStamp stamp = nullptr )
        : m_startThread( std::move( startThread ) )
        , m_stampOf( stamp ? std::move( stamp ) : SourceStamp( []( const mlvObject_t *clip ) { return openStamp( clip ); } ) )
        , m_generation( std::make_shared<std::atomic<uint64_t>>( 0 ) )
        , m_inFlightGeneration( std::make_shared<std::atomic<uint64_t>>( 0 ) )
        , m_stopped( std::make_shared<std::atomic<bool>>( false ) )
        , m_deliveryMutex( std::make_shared<std::mutex>() )
    {
    }

    ~DynamicLookAssistSampler()
    {
        stopAndJoin();
    }

    DynamicLookAssistSampler( const DynamicLookAssistSampler & ) = delete;
    DynamicLookAssistSampler &operator=( const DynamicLookAssistSampler & ) = delete;

    uint64_t generation() const
    {
        return m_generation->load( std::memory_order_acquire );
    }

    bool isSamplingInFlight() const
    {
        const uint64_t inFlight = m_inFlightGeneration->load( std::memory_order_acquire );
        return inFlight != 0 && inFlight == m_generation->load( std::memory_order_acquire );
    }

    /* Counts the starts and the ends of the worker's tasks: odd while it works on one, a cancelled one included, and even
     * before a queued task starts and while a finished result waits in the event queue. */
    uint64_t activity() const
    {
        return m_activity.load();
    }

    uint64_t cancel()
    {
        m_inFlightGeneration->store( 0, std::memory_order_release );
        return m_generation->fetch_add( 1, std::memory_order_acq_rel ) + 1;
    }

    /* Stops the worker thread cleanly, cancels any in-flight sampling and any
     * already-queued event-loop callbacks, blocks further deliveries, and joins
     * the worker thread. Idempotent. */
    void stopAndJoin()
    {
        m_stopped->store( true, std::memory_order_release );
        cancel();
        {
            std::lock_guard<std::mutex> deliveryLock( *m_deliveryMutex );
            m_acceptingDeliveries = false;
            if( m_receiverDestroyedConn )
            {
                QObject::disconnect( m_receiverDestroyedConn );
                m_receiverDestroyedConn = QMetaObject::Connection();
            }
        }
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            m_stop = true;
            m_hasPending = false;
            m_pending.reset();
        }
        m_cv.notify_all();
        if( m_thread )
        {
            m_thread->wait();
            m_thread.reset();
        }
    }

    /* Waits until no task is pending or executing (or until timeoutMs elapses). */
    bool waitForIdle( int timeoutMs )
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        return m_idleCv.wait_for(
            lock,
            std::chrono::milliseconds( std::max( 0, timeoutMs ) ),
            [this]() { return !m_hasPending && !m_busy; } );
    }

    uint64_t start( Job job, QObject *receiver, CompletionCallback onComplete, ProgressCallback onProgress = nullptr,
                    IsolatedSampler isolated = nullptr )
    {
        std::shared_ptr<std::atomic<bool>> receiverAlive =
            std::make_shared<std::atomic<bool>>( receiver != nullptr );

        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> deliveryLock( *m_deliveryMutex );
            gen = cancel();
            job.generation = gen;
            if( !m_acceptingDeliveries || m_stopped->load( std::memory_order_acquire ) )
            {
                return gen;
            }
            if( m_receiverDestroyedConn )
            {
                QObject::disconnect( m_receiverDestroyedConn );
                m_receiverDestroyedConn = QMetaObject::Connection();
            }
            if( receiver )
            {
                auto genPtr = m_generation;
                auto inFlightGenPtr = m_inFlightGeneration;
                auto deliveryMutexPtr = m_deliveryMutex;
                const uint64_t expectedGen = gen;
                m_receiverDestroyedConn = QObject::connect(
                    receiver,
                    &QObject::destroyed,
                    receiver,
                    [deliveryMutexPtr, genPtr, inFlightGenPtr, receiverAlive, expectedGen]()
                    {
                        std::lock_guard<std::mutex> lock( *deliveryMutexPtr );
                        receiverAlive->store( false, std::memory_order_release );
                        uint64_t curInFlight = expectedGen;
                        inFlightGenPtr->compare_exchange_strong(
                            curInFlight, 0, std::memory_order_acq_rel );
                        uint64_t cur = expectedGen;
                        genPtr->compare_exchange_strong(
                            cur, expectedGen + 1, std::memory_order_acq_rel );
                    },
                    Qt::DirectConnection );
            }
        }

        std::unique_ptr<PendingTask> task( new PendingTask{
            std::move( job ),
            receiver,
            QPointer<QObject>( receiver ),
            std::move( receiverAlive ),
            std::move( onComplete ),
            std::move( onProgress ),
            std::move( isolated ),
            std::chrono::steady_clock::now()
        } );
        bool running = true;
        {
            std::lock_guard<std::mutex> lock( m_mutex );
            if( m_stop )
            {
                return gen;
            }
            if( !m_thread )
            {
                // A Qt thread: the isolated sampler drives a QProcess on it.
                m_thread.reset( QThread::create( [this]() { runLoop(); } ) );
                if( m_startThread ) m_startThread( *m_thread );
                else m_thread->start();
                running = m_thread->isRunning();
                if( !running ) m_thread.reset();
            }
            if( running )
            {
                m_pending = std::move( task );
                m_hasPending = true;
            }
            m_inFlightGeneration->store( gen, std::memory_order_release );
        }
        if( !running )
        {
            // The system gave no thread. Nobody works on the task, so it is answered here, as any other sample that failed. The next
            // start() asks for a thread again.
            Result failed;
            failed.generation = gen;
            failed.receiptIdentity = task->job.receiptIdentity;
            failed.fallback = QStringLiteral( "no_thread" );
            deliver( *task, std::move( failed ) );
            return gen;
        }
        m_cv.notify_one();
        return gen;
    }

    // Samples the curve that a receipt is still owed, here and now, and puts it into the receipt with the edits that it was given since.
    // For an export, which needs the keys before its first frame. open is that clip. False: there is no such curve, and the receipt stays
    // as it is.
    static bool finishPendingCurve( ReceiptSettings &receipt, mlvObject_t *open, const QString &clipPath )
    {
        if( !open ) return false;
        try
        {
            DynamicLookAssistSampler sampler;
            return sampler.finishPendingCurve( receipt, open, clipPath, openStamp( open ) );
        }
        catch( const std::exception & ) { return false; }   // no memory: the export goes on with the grade of the sliders
    }

    // The work of it, for a sampler that has nothing else to do. stamp: openStamp( open ), asked for once. It has to name the files that
    // the solver measured, and the sampler expects the same ones, so a write at any later moment gives no curve. expired: when it turns
    // true, no read, no frame and no question to the files begins any more, and there is no curve. One that runs by then may end.
    bool finishPendingCurve( ReceiptSettings &receipt, mlvObject_t *open, const QString &clipPath, const QByteArray &stamp,
                             std::function<bool()> expired = nullptr )
    {
        const lookassist::PendingLookCurve owed = receipt.pendingLookCurve();
        // Another file can have taken the name of the clip while an export waited. Its light has nothing to do with this grade.
        if( !owed.inputs || !isOfSource( *owed.inputs, open, stamp ) ) return false;
        const int totalFrames = int( getMlvFrames( open ) );
        Job job;
        job.clipPath = clipPath;
        job.liveLinearisation = linearisationId( open );
        useCurveInputs( job, *owed.inputs );
        useSolversDarkFrame( job );
        std::tie( job.cutIn0, job.cutOut0 ) = solverCut( *owed.inputs, totalFrames );
        if( job.cutIn0 >= job.cutOut0 ) return false;
        using visual_capture_source_difference::SourceWriteGuard;
        job.requireSourceIdentity = SourceWriteGuard::hasFileHandles( open->file, open->filenum );
        if( job.requireSourceIdentity ) job.openClip = std::make_shared<const ClipCopy>( *open );
        job.expectedSourceStamp = stamp;
        job.expired = std::move( expired );
        if( job.expired && job.expired() ) return false;
        Result sampled;
        const CompletionCallback keep = [&sampled]( const Result &result ) { sampled = result; };
        job.generation = start( job, nullptr, keep );
        while( !waitForIdle( 1000 ) ) {}
        // No thread for the worker. The caller waits for the curve anyway, so its own thread does the same work, from the same inputs.
        const PendingTask here{ std::move( job ), nullptr, {}, nullptr, keep, nullptr, nullptr, std::chrono::steady_clock::now() };
        if( sampled.fallback == QLatin1String( "no_thread" ) ) executeTask( here );
        // The limit can have passed since the worker's last question for it.
        if( here.job.expired && here.job.expired() ) return false;
        return landPendingCurve( receipt, open, stamp, sampled, m_stampOf );
    }

    // Puts a sampled curve into the receipt that is owed it, with the edits made since. stamp has to be the one that the sample was taken
    // under. A write to the clip after the sampler's own last question shows here: the light that it measured is not that of the files any
    // more. Nothing holds off a writer after this.
    static bool landPendingCurve( ReceiptSettings &receipt, mlvObject_t *open, const QByteArray &stamp, const Result &sampled,
                                  const SourceStamp &stampOf = openStamp )
    {
        if( !sampled.success || stamp.isEmpty() || sampled.sourceStamp != stamp
            || !look_assist_lifecycle::savedCurveFitsClip( sampled.curve, int( getMlvFrames( open ) ) )
            || stampOf( open ) != stamp ) return false;
        const lookassist::PendingLookCurve owed = receipt.pendingLookCurve();
        receipt.setLookAssistKeyframes( owed.edits.applied( sampled.curve ).serialize() );
        return true;
    }

    // The steps of finishForFile() that a test can take part in. An empty one is the step itself.
    struct FileSteps
    {
        std::function<mlvObject_t *( const QString & )> open;
        SourceStamp stamp;
        ThreadStart startThread;
    };

    // finishPendingCurve() for a copy of a receipt that goes into a file, which holds keys only. The clip is opened privately: neither the
    // one on screen nor the sampler of the window takes part. True: the copy is complete, also when no curve is owed. False: the owed curve
    // cannot be measured, or not before expired() turns true, and the copy has the grade of its sliders only. The caller waits here, so
    // it has to give that limit.
    static bool finishForFile( ReceiptSettings &copy, const QString &clipPath, const std::function<bool()> &expired,
                               const FileSteps &steps = {} )
    {
        if( !copy.pendingLookCurve().inputs || !copy.lookAssistEnabled() || !copy.lookAssistDynamic() ) return true;
        if( expired() ) return false;
        try
        {
            const ReceiptApplier::AnalysisIoScope io( expired );   // for the reads of the open
            const OwnClip open( steps.open ? steps.open( clipPath ) : openPrivateClipForSampling( clipPath ) );
            if( !open || expired() ) return false;   // the open can have taken the time that was left
            processingObject_t *proc = initProcessingObject();
            if( !proc ) return false;
            setMlvProcessing( open.get(), proc );
            DynamicLookAssistSampler sampler( steps.startThread, steps.stamp );
            if( expired() ) return false;
            const QByteArray stamp = sampler.m_stampOf( open.get() );
            return sampler.finishPendingCurve( copy, open.get(), clipPath, stamp, expired );
        }
        catch( const std::exception & ) { return false; }   // no memory: the file is still written
    }

    /* Opens a private full-frame-indexed clip handle with caching disabled beforehand
     * so all frames (0 .. totalFrames-1) of MLV, MCRAW, and DNG folders are readable
     * without spawning background cache threads or writing .MAPP files. */
    static mlvObject_t *openPrivateClipForSampling( const QString &clipPath )
    {
        if( clipPath.isEmpty() ) return nullptr;
        OwnClip own( initMlvObject() );
        mlvObject_t *obj = own.get();
        if( !obj ) return nullptr;
        disableMlvCaching( obj );
        setMlvCpuCores( obj, 1 );

        int mlvErr = MLV_ERR_NONE;
        char mlvErrMsg[256] = { 0 };
#ifdef Q_OS_UNIX
        QByteArray pathBytes = clipPath.toUtf8();
#else
        QByteArray pathBytes = clipPath.toLatin1();
#endif
        if( QFileInfo( clipPath ).isDir() )
        {
            mlvErr = openDngFolderClip( obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg );
        }
        else if( clipPath.endsWith( QStringLiteral(".mcraw"), Qt::CaseInsensitive ) )
        {
            mlvErr = openMcrawClip( obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg );
        }
        else
        {
            mlvErr = openMlvClip( obj, pathBytes.data(), MLV_OPEN_FULL, mlvErrMsg );
        }
        return mlvErr || getMlvFrames( obj ) <= 0 ? nullptr : own.release();
    }

    /* What an open clip was read as: which frame is at which place in which segment, and the headers its picture depends on. Two
     * opens with the same value decode the same frames, wherever each took its index from (the blocks or the .MAPP) and however
     * many segments it found. The levels are those of the open: a receipt changes the ones in RAWI. For a clip that has its
     * processing object. */
    static QByteArray clipIndex( const mlvObject_t *clip )
    {
        QCryptographicHash hash( QCryptographicHash::Sha256 );
        const auto add = [&hash]( const auto &value )
        {
            hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( &value ), int( sizeof( value ) ) ) );
        };
        mlv_rawi_hdr_t rawi = clip->RAWI;
        rawi.raw_info.black_level = clip->original_black_level;
        rawi.raw_info.white_level = clip->original_white_level;
        add( rawi );
        add( clip->MLVI );
        add( clip->RAWC );
        add( clip->IDNT );
        add( clip->EXPO );
        add( clip->WBAL );
        add( clip->DISO );
        add( clip->DARK );
        add( clip->dark_frame_offset );
        add( clip->linearise_lut != nullptr );
        if( clip->linearise_lut )   // always allocated whole
            hash.addData( QByteArray::fromRawData( reinterpret_cast<const char *>( clip->linearise_lut ),
                                                   int( MLV_LINEARISE_LUT_ENTRIES * sizeof( *clip->linearise_lut ) ) ) );
        add( clip->filenum );
        add( clip->frames );
        for( uint32_t f = 0; clip->video_index && f < clip->frames; ++f )
        {
            const frame_index_t &frame = clip->video_index[f];   // field by field: the struct has padding
            add( frame.chunk_num );
            add( frame.frame_number );
            add( frame.frame_size );
            add( frame.frame_offset );
            add( frame.frame_time );
            add( frame.block_offset );
        }
        return hash.result().toHex();
    }

    // Names the files of an open clip and what it was read as. Another file under the same name gives another id, and so does another
    // index of the same file. Empty when a file cannot be asked. For a clip that has its processing object.
    static QByteArray sourceId( const mlvObject_t *clip ) { return sourceId( clip, openStamp( clip ) ); }

    // The same with openStamp( clip ) of an earlier moment, for a caller that needs the files as they were then.
    static QByteArray sourceId( const mlvObject_t *clip, const QByteArray &stamp )
    {
        return stamp.isEmpty() ? QByteArray() : stamp + clipIndex( clip );
    }

    static QByteArray openStamp( const mlvObject_t *clip )
    {
        return visual_capture_source_difference::SourceWriteGuard::openStamp( clip->file, clip->filenum );
    }

    // Whether an open clip is the one that the solver measured. When that is not known, it is not.
    static bool isOfSource( const lookassist::LookAssistCurveInputs &inputs, const mlvObject_t *open )
    {
        return open && isOfSource( inputs, open, openStamp( open ) );
    }
    static bool isOfSource( const lookassist::LookAssistCurveInputs &inputs, const mlvObject_t *open, const QByteArray &stamp )
    {
        return open && !inputs.source.isEmpty() && inputs.source == sourceId( open, stamp );
    }

    // The rest of openConfiguredClip() for a job with solverStart. The export's solver samples before the sliders and the
    // gradation curve of its grade are on the clip, so they are not pushed here: with them the curve is another one. Gives the clip
    // back, or null when it cannot start that way; its owner closes it.
    static mlvObject_t *startAsSolver( const Job &job, mlvObject_t *clip, int requestedDualIso, int requestedDark, bool *graded )
    {
        processingObject_t *proc = clip->processing;
        ReceiptSettings receipt = job.receipt;
        if( receipt.rawFixesEnabled()
            && ( ( requestedDualIso >= 0 && llrpGetDualIsoMode( clip ) != requestedDualIso )
                 || ( requestedDark > 0 && llrpGetDarkFrameMode( clip ) != requestedDark ) ) ) return nullptr;
        if( !ReceiptApplier::applyRawState( job.solverRaw, clip, proc ) ) return nullptr;
        processingSetWhiteBalance( proc, job.anchorKeyframe.temperature,
                                   receipt_grade::tint( job.anchorKeyframe.tint ) );
        if( graded ) *graded = true;
        return clip;
    }

private:
    struct PendingTask
    {
        Job job;
        QObject *rawReceiver = nullptr;
        QPointer<QObject> receiverGuard;
        std::shared_ptr<std::atomic<bool>> receiverAlive;
        CompletionCallback onComplete;
        ProgressCallback onProgress;
        IsolatedSampler isolated;
        std::chrono::steady_clock::time_point startedAt;
    };

    // Each private clip owns separate RAW state. Cloning only the grade would
    // meter uncorrected Bayer rows on some workers and Dual ISO on others.
    // graded (optional): set to whether the whole grade is on the clip.
    // cancelled: its reads stop with it, and a clip that is ready too late is closed again.
    static mlvObject_t *openConfiguredClip( const Job &job, int cores, bool *graded,
                                            const std::function<bool()> &cancelled )
    {
        if( graded ) *graded = false;
        if( cancelled() ) return nullptr;
        const ReceiptApplier::AnalysisIoScope io( cancelled );
        OwnClip own( openPrivateClipForSampling( job.clipPath ) );
        mlvObject_t *clip = own.get();
        if( !clip ) return nullptr;
        if( !job.liveLinearisation.isEmpty() && linearisationId( clip ) != job.liveLinearisation ) return nullptr;
        processingObject_t *proc = initProcessingObject();
        if( !proc ) return nullptr;
        setMlvProcessing( clip, proc );
        disableMlvCaching( clip );
        setMlvCpuCores( clip, cores );
        ReceiptSettings receipt = job.receipt;
        const int requestedDualIso = receipt.dualIso();
        const bool checkCalibration = requestedDualIso == 1 && ReceiptApplier::hasLiveDualIsoCalibration( receipt );
        const int requestedPattern = receipt.dualIsoPattern();
        const int requestedEv = receipt.dualIsoEvCorrection();
        const int requestedBlackDelta = receipt.dualIsoBlackDelta();
        const int requestedDark = receipt.darkFrameEnabled();
        ReceiptApplier::applyToMlv( &receipt, clip, proc, nullptr,
                                    job.solverStart ? ReceiptApplier::DualIsoSelection::ImportedReceipt
                                                    : ReceiptApplier::DualIsoSelection::LiveControls, cancelled );
        if( cancelled() ) return nullptr;
        if( job.solverStart )
            return startAsSolver( job, clip, requestedDualIso, requestedDark, graded ) ? own.release() : nullptr;
        if( job.calibration.diso_auto_correction )
        {
            if( !installCalibration( clip, job.calibration ) ) return nullptr;
        }
        else if( checkCalibration )
        {
            const auto &seed = clip->llrawproc->analysis_calibration;
            if( !seed.diso_auto_correction || seed.diso_pattern != requestedPattern
                || seed.diso_ev_correction != ( requestedEv == 1 ? 1.0 : requestedEv / 200.0 )
                || seed.diso_black_delta != requestedBlackDelta ) return nullptr;
        }
        if( receipt.rawFixesEnabled() && ( ( requestedDualIso >= 0 && llrpGetDualIsoMode( clip ) != requestedDualIso )
                                       || ( requestedDualIso == 2 && requestedPattern > 0
                                            && llrawproc_analysis_seed( clip->llrawproc ).diso_pattern != requestedPattern )
                                       || ( requestedDark > 0 && llrpGetDarkFrameMode( clip ) != requestedDark ) ) ) return nullptr;
        // The grade can set the sliders yet fail to install its four curve
        // tables. Never meter that partial grade on any worker.
        if( !ReceiptApplier::applyLookAssistGradeToProcessing( &receipt, proc ) ) return nullptr;
        if( graded ) *graded = true;
        processingSetExposureStops( proc, receipt_grade::exposureStops( job.anchorKeyframe.exposure ) );
        processingSetWhiteBalance( proc, job.anchorKeyframe.temperature,
                                   receipt_grade::tint( job.anchorKeyframe.tint ) );
        return own.release();
    }

    // Owns a private clip, with its processing object once it has one, until its scope ends: also by an exception, when memory runs out.
    struct CloseClip
    {
        void operator()( mlvObject_t *clip ) const { closeConfiguredClip( clip ); }
    };
    using OwnClip = std::unique_ptr<mlvObject_t, CloseClip>;

    static void closeConfiguredClip( mlvObject_t *clip )
    {
        processingObject_t *privateProc = clip->processing;
        freeMlvObject( clip );
        /* Use processingFreeClone to ensure transfer-function strings and compiled
         * expressions are released cleanly along with the processor buffers. */
        processingFreeClone( privateProc );
    }

    void executeTask( const PendingTask &task )
    {
        auto isCancelled = [this, &task]() -> bool
        {
            return m_stopped->load( std::memory_order_acquire )
                || std::chrono::steady_clock::now() >= task.job.deadline
                || ( task.job.expired && task.job.expired() )
                || m_generation->load( std::memory_order_acquire ) != task.job.generation
                || ( task.rawReceiver && task.receiverAlive
                     && !task.receiverAlive->load( std::memory_order_acquire ) );
        };

        Result result;
        result.generation = task.job.generation;
        result.receiptIdentity = task.job.receiptIdentity;
        // Expiry is a terminal delivery for the current visit. Ordinary
        // generation cancellation, teardown and receiver loss remain silent.
        const auto reportExpiry = [&]() {
            if( std::chrono::steady_clock::now() < task.job.deadline ) return;
            result.success = false;
            result.cancelled = true;
            deliver( task, std::move( result ) );
        };

        if( isCancelled() )
        {
            reportExpiry();
            return;
        }

        auto forwardProgress = [&]( int completed, int total )
        {
            if( !task.onProgress || !task.rawReceiver || !task.receiverAlive ) return;
            if( m_stopped->load( std::memory_order_acquire ) || isCancelled() ) return;
            QPointer<QObject> guard = task.receiverGuard;
            auto genPtr = m_generation;
            auto stoppedPtr = m_stopped;
            auto alivePtr = task.receiverAlive;
            const uint64_t expectedGen = task.job.generation;
            ProgressCallback progCb = task.onProgress;
            QMetaObject::invokeMethod(
                task.rawReceiver,
                [guard, genPtr, stoppedPtr, alivePtr, expectedGen, progCb, completed, total]()
                {
                    if( guard.isNull() || !alivePtr->load( std::memory_order_acquire ) ) return;
                    if( stoppedPtr->load( std::memory_order_acquire ) ) return;
                    if( genPtr->load( std::memory_order_acquire ) != expectedGen ) return;
                    progCb( completed, total );
                },
                Qt::QueuedConnection );
        };

        if( task.job.requireDarkFrame && task.job.expectedDarkFrame.isEmpty() )
        {
            deliver( task, std::move( result ) );
            return;
        }
        if( task.isolated && !task.job.requireDarkFrame )
        {
            IsolatedOutcome outcome = task.isolated( task.job, isCancelled, forwardProgress );
            if( isCancelled() )
            {
                reportExpiry();
                return;
            }
            if( !outcome.curve.isEmpty() )
            {
                if( validMeasurementCounts( task.job,
                                            outcome.workersStarted,
                                            outcome.workersSampled,
                                            outcome.allSamplesMeasured )
                    && lookassist::lookAssistCurveWithinExcursion( outcome.curve, task.job.anchorKeyframe.exposure,
                                                                   task.job.config.maxExposureExcursion ) )
                {
                    result.success = true;
                    result.sampledInChild = true;
                    result.sourceIdentityMatched = outcome.sourceIdentityMatched;
                    if( outcome.sourceIdentityMatched ) result.sourceStamp = task.job.expectedSourceStamp;
                    result.workersStarted = outcome.workersStarted;
                    result.workersSampled = outcome.workersSampled;
                    result.allSamplesMeasured = true;
                    result.curve = std::move( outcome.curve );
                    deliver( task, std::move( result ) );
                    return;
                }
                result.fallback = outcome.fallback.isEmpty()
                    ? QStringLiteral( "incomplete_child_measurement" )
                    : outcome.fallback;
            }
            else
            {
                result.fallback = outcome.fallback.isEmpty() ? QStringLiteral( "no_curve" ) : outcome.fallback;
            }
        }

        const auto matchesExpectedSource = [&]( const mlvObject_t *obj ) -> bool
        {
            // No question to the files begins once the work is cancelled or its time is over.
            if( !obj || task.job.expectedSourceStamp.isEmpty() || isCancelled() ) return false;
            const QByteArray actual = m_stampOf( obj );
            return look_assist_lifecycle::sampleMatchesExpectedSource( task.job.expectedSourceStamp, actual );
        };
        const bool checkSourceIdentity = task.job.requireSourceIdentity || !task.job.expectedSourceStamp.isEmpty();

        const int samplerCores = qBound( 1, QThread::idealThreadCount() / 2, 8 );
        bool graded = false;
        if( isCancelled() )
        {
            reportExpiry();
            return;
        }
        mlvObject_t *privateMlv = openConfiguredClip( task.job, samplerCores, &graded, isCancelled );
        if( const auto watch = jobWatchForTest() ) watch( *this, task.job );
        if( !privateMlv )
        {
            // An open that the deadline ended is an expiry, not a failed clip.
            if( isCancelled() ) reportExpiry();
            else deliver( task, std::move( result ) );
            return;
        }
        OwnClip ownPrivate( privateMlv );
        if( checkSourceIdentity && !matchesExpectedSource( privateMlv ) )
        {
            ownPrivate.reset();
            if( !isCancelled() ) deliver( task, std::move( result ) );
            else reportExpiry();
            return;
        }
        // The segments can be the same and still be read with another index: a .MAPP replaced after the player opened the
        // clip leads to other frames. Refused before a frame is sampled, for each private clip.
        const QByteArray openIndex = task.job.openClip ? clipIndex( &task.job.openClip->clip ) : QByteArray();
        const auto readsTheOpenIndex = [&openIndex, &result]( const mlvObject_t *obj )
        {
            if( openIndex.isEmpty() || clipIndex( obj ) == openIndex ) return true;
            if( result.fallback == QLatin1String( "none" ) ) result.fallback = QStringLiteral( "clip_changed" );
            return false;
        };
        if( !readsTheOpenIndex( privateMlv ) )
        {
            ownPrivate.reset();
            deliver( task, std::move( result ) );
            return;
        }
        if( !isCancelled() )
        {
            lookassist::LookAssistKeyframeCurve curve;
            // An external dark frame may disappear or change between private
            // opens, and it loads lazily: an idle worker has no pixels to verify.
            // Validate it once on the primary handle, even if that validation
            // fell back to disabled correction.
            ReceiptSettings requested = task.job.receipt;
            const int parallelWorkerCount = task.job.requireDarkFrame ? 1 : requested.darkFrameEnabled() == 1
                ? 1 : qBound( 1, task.job.workerCount, 4 );
            std::vector<OwnClip> ownExtras;
            std::vector<mlvObject_t *> extraMlvObjects;   // the same clips
            bool sourceMatched = !checkSourceIdentity || matchesExpectedSource( privateMlv );
            for( int w = 1; w < parallelWorkerCount && sourceMatched && !isCancelled(); ++w )
            {
                bool sameGrade = false;
                mlvObject_t *extra = openConfiguredClip( task.job, qMax( 1, samplerCores / parallelWorkerCount ), &sameGrade, isCancelled );
                OwnClip own( extra );
                if( !extra || sameGrade != graded ) continue;   // with another grade it would meter another picture than the first clip
                if( ( checkSourceIdentity && !matchesExpectedSource( extra ) ) || !readsTheOpenIndex( extra ) )
                {
                    sourceMatched = false;
                    break;
                }
                extraMlvObjects.push_back( extra );
                ownExtras.push_back( std::move( own ) );
            }
            result.openedSamplerClips = 1 + static_cast<int>( extraMlvObjects.size() );
            if( graded ) result.clipIndex = clipIndex( privateMlv );
            for( const mlvObject_t *extra : extraMlvObjects )
                if( clipIndex( extra ) != result.clipIndex ) result.clipIndex.clear();
            bool threadThrew = false;
            const bool ok = sourceMatched && !isCancelled() && ReceiptApplier::sampleDynamicLookAssistCurve(
                privateMlv,
                privateMlv->processing,
                task.job.cutIn0,
                task.job.cutOut0,
                task.job.anchorKeyframe,
                task.job.wbBounds,
                task.job.downscaleFactor,
                samplerCores,
                task.job.config,
                &curve,
                isCancelled,
                forwardProgress,
                extraMlvObjects,
                &result.workersStarted,
                &result.workersSampled,
                &result.allSamplesMeasured, &requested, &threadThrew );
            if( threadThrew ) result.fallback = QStringLiteral( "no_memory" );   // as in answerWithoutMemory()
            // Only a successful decode can prove which calibration was used.
            if( ok && task.job.requireDarkFrame )
                sourceMatched = extraMlvObjects.empty()
                    && task.job.expectedDarkFrame == ReceiptApplier::loadedDarkFrameDigest( privateMlv );
            if( ok && sourceMatched && checkSourceIdentity )
            {
                sourceMatched = matchesExpectedSource( privateMlv );
                for( const mlvObject_t *extra : extraMlvObjects )
                {
                    if( !sourceMatched ) break;
                    sourceMatched = matchesExpectedSource( extra );
                }
            }
            // The private clip loaded the external dark frame by its name while it was sampled. Another file under that name
            // gave another picture than the one on screen, so its curve is no use for editing either. (With an external dark
            // frame there is no extra clip.)
            const bool sameDarkFrame = !task.job.checkDarkFrame
                || ( !task.job.liveDarkFrame.isEmpty() && darkFrameId( privateMlv ) == task.job.liveDarkFrame );
            extraMlvObjects.clear();
            ownExtras.clear();
            if( isCancelled() )
            {
                result.cancelled = true;
            }
            else if( !sourceMatched || !sameDarkFrame )
            {
                result.allSamplesMeasured = false;
                result.sourceIdentityMatched = false;
            }
            // ok already refuses a sample that was not rendered or not corrected.
            // The export's solver keeps a curve of one key too, measured or not, so a solverStart job does as well. It stays unmeasured.
            else if( shouldPublishSampledCurve( ok, result.allSamplesMeasured || task.job.solverStart, curve ) )
            {
                result.success = true;
                result.sourceIdentityMatched = checkSourceIdentity;
                if( checkSourceIdentity ) result.sourceStamp = task.job.expectedSourceStamp;
                result.curve = std::move( curve );
            }
        }
        else
        {
            result.cancelled = true;
        }

        ownPrivate.reset();

        if( !result.cancelled && !isCancelled() )
        {
            deliver( task, std::move( result ) );
        }
        else reportExpiry();
    }

    // Job::stampAtDelivery, asked now. A result of files that are others by now fails as one whose source did not match. The curve stays
    // in it for the record only.
    static Result ofTheOpenClip( Result result, const std::function<QByteArray()> &stampNow, const QByteArray &expected )
    {
        if( !stampNow || !result.success || stampNow() == expected ) return result;
        result.success = result.sourceIdentityMatched = result.allSamplesMeasured = false;
        return result;
    }

    void deliver( const PendingTask &task, Result result )
    {
        if( !task.onComplete ) return;
        // The one measured fact. The ready gate and the replay log of the player both read it: every scheduled
        // reading was rendered and metered, by a worker, with the RAW state that was on screen.
        result.allSamplesMeasured = result.success && result.allSamplesMeasured
            && result.workersSampled > 0 && task.job.rawStateMatches;
        result.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - task.startedAt ).count();
        std::unique_lock<std::mutex> deliveryLock( *m_deliveryMutex );
        if( !m_acceptingDeliveries || m_stopped->load( std::memory_order_acquire ) ) return;
        if( m_generation->load( std::memory_order_acquire ) != task.job.generation ) return;

        if( !task.rawReceiver )
        {
            /* Release *m_deliveryMutex before invoking a direct null-receiver
             * callback so callbacks that call start()/cancel() cannot deadlock. */
            uint64_t curInFlight = task.job.generation;
            m_inFlightGeneration->compare_exchange_strong(
                curInFlight, 0, std::memory_order_acq_rel );
            CompletionCallback cb = task.onComplete;
            deliveryLock.unlock();
            cb( ofTheOpenClip( std::move( result ), task.job.stampAtDelivery, task.job.expectedSourceStamp ) );
            return;
        }
        if( task.receiverAlive && !task.receiverAlive->load( std::memory_order_acquire ) )
        {
            uint64_t curInFlight = task.job.generation;
            m_inFlightGeneration->compare_exchange_strong(
                curInFlight, 0, std::memory_order_acq_rel );
            return;
        }

        /* Hold *m_deliveryMutex across both checking receiverAlive and posting via
         * Qt::QueuedConnection (which only posts an event and never invokes
         * synchronously, so no deadlock is possible). QObject::destroyed runs with
         * Qt::DirectConnection and acquires *m_deliveryMutex before ~QObject finishes,
         * preventing receiver teardown from racing invokeMethod submission. Capture
         * ONLY value/shared_ptr handles (never `this`) so even a callback already
         * queued before stopAndJoin() / cancel() / sampler destruction is a no-op. */
        QPointer<QObject> guard = task.receiverGuard;
        auto genPtr = m_generation;
        auto inFlightGenPtr = m_inFlightGeneration;
        auto stoppedPtr = m_stopped;
        auto alivePtr = task.receiverAlive;
        const uint64_t expectedGen = task.job.generation;
        CompletionCallback cb = task.onComplete;
        QMetaObject::invokeMethod(
            task.rawReceiver,
            [guard, genPtr, inFlightGenPtr, stoppedPtr, alivePtr, expectedGen, cb = std::move( cb ), res = std::move( result ),
             stampNow = task.job.stampAtDelivery, expectedStamp = task.job.expectedSourceStamp]()
            {
                uint64_t curInFlight = expectedGen;
                inFlightGenPtr->compare_exchange_strong(
                    curInFlight, 0, std::memory_order_acq_rel );
                if( !guard ) return;
                if( alivePtr && !alivePtr->load( std::memory_order_acquire ) ) return;
                if( stoppedPtr->load( std::memory_order_acquire ) ) return;
                if( genPtr->load( std::memory_order_acquire ) != expectedGen ) return;
                cb( ofTheOpenClip( res, stampNow, expectedStamp ) );
            },
            Qt::QueuedConnection );
    }

    // For a task that an exception ended, which here means that memory ran out: it is answered as any other sample that failed. The
    // delivery needs memory too, so it is tried again for two seconds, or until there is another task or the sampler stops. Without it
    // there is no answer, and the request is not in flight any more.
    void answerWithoutMemory( const PendingTask &task ) noexcept
    {
        const bool answered = triedForTwoSeconds(
            [this, &task]() {
                Result failed;
                failed.generation = task.job.generation;
                failed.receiptIdentity = task.job.receiptIdentity;
                failed.fallback = QStringLiteral( "no_memory" );
                deliver( task, std::move( failed ) );
            },
            []() { return std::chrono::steady_clock::now(); },
            [this]( std::chrono::milliseconds time ) {
                std::unique_lock<std::mutex> lock( m_mutex );
                return m_cv.wait_for( lock, time, [this]() { return m_stop || m_hasPending; } );
            } );
        if( answered ) return;
        uint64_t current = task.job.generation;
        m_inFlightGeneration->compare_exchange_strong( current, 0, std::memory_order_acq_rel );
    }

    void runLoop()
    {
        std::unique_lock<std::mutex> lock( m_mutex );
        for( ;; )
        {
            m_cv.wait( lock, [this]() { return m_stop || m_hasPending; } );
            if( m_stop )
            {
                m_busy = false;
                m_idleCv.notify_all();
                return;
            }
            const std::unique_ptr<PendingTask> task = std::move( m_pending );
            m_hasPending = false;
            m_busy = true;
            lock.unlock();
            task->startedAt = std::chrono::steady_clock::now();
            ++m_activity;
            // An exception that leaves the thread ends the process.
            try { executeTask( *task ); }
            catch( ... ) { answerWithoutMemory( *task ); }
            ++m_activity;
            lock.lock();
            m_busy = false;
            if( !m_hasPending )
            {
                m_idleCv.notify_all();
            }
        }
    }

    const ThreadStart m_startThread;
    const SourceStamp m_stampOf;
    std::shared_ptr<std::atomic<uint64_t>> m_generation;
    std::shared_ptr<std::atomic<uint64_t>> m_inFlightGeneration;
    std::shared_ptr<std::atomic<bool>> m_stopped;
    std::atomic<uint64_t> m_activity{ 0 };
    std::shared_ptr<std::mutex> m_deliveryMutex;
    bool m_acceptingDeliveries = true;
    QMetaObject::Connection m_receiverDestroyedConn;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_idleCv;
    std::unique_ptr<PendingTask> m_pending;   // by pointer: the worker takes it without an allocation
    bool m_hasPending = false;
    bool m_busy = false;
    bool m_stop = false;
    std::unique_ptr<QThread> m_thread;
};

#endif // DYNAMIC_LOOK_ASSIST_SAMPLER_H
