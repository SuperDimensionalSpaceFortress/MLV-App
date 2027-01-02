#ifndef LOOKASSISTLIFECYCLEPOLICY_H
#define LOOKASSISTLIFECYCLEPOLICY_H

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <new>
#include <utility>

namespace look_assist_lifecycle
{

inline bool shouldClearLookAssistStatusMessage( const QString &currentMessage,
                                                const QString &ownedMessage )
{
    return !ownedMessage.isEmpty() && currentMessage == ownedMessage;
}

// setReceipt publishes derived processing levels while the worker is away.
// Clear them only on the landing comparison's copy. The RAW controls and
// calibration remain part of the grade and the saved receipt stays intact.
template<class Receipt>
inline void clearDerivedDualIsoLevels( Receipt &snapshot )
{
    snapshot.setDualIsoWhite( 0 );
    snapshot.setDualIsoBlack( 0 );
}

// Match drawFrameReady()'s integer conversion for horizontalSliderDualIsoEvCorrection.
inline int dualIsoEvSliderValueFromCore( double evCorrection, int minValue, int maxValue )
{
    const int raw = static_cast<int>( ( evCorrection * 200.0 ) - 0.5 );
    if( raw < minValue ) return minValue;
    if( raw > maxValue ) return maxValue;
    return raw;
}

// Negative matching method with sentinel EV (1.0) or black delta (-1) means
// llrawproc has not yet resolved and published automatic HQ Dual ISO matching.
inline bool dualIsoAutoCalibrationPending( bool rawFixesEnabled,
                                           int dualIsoMode,
                                           int autoCorrection,
                                           double evCorrection,
                                           int blackDelta )
{
    return rawFixesEnabled
        && dualIsoMode == 1
        && autoCorrection < 0
        && ( evCorrection == 1.0 || blackDelta == -1 );
}

// True when Dynamic Look Assist can lock launchGrade without racing either an
// unresolved automatic match or a resolved decoder write that drawFrameReady()
// has not yet mirrored onto the receipt and Dual ISO controls.
inline bool dualIsoAutoCalibrationSettledForSampling( bool rawFixesEnabled,
                                                      int dualIsoMode,
                                                      int corePattern,
                                                      int autoCorrection,
                                                      double evCorrection,
                                                      int blackDelta,
                                                      bool receiptAutoCorrected,
                                                      int receiptPatternUi,
                                                      int expectedPatternUi,
                                                      int patternComboIndex,
                                                      int evSliderValue,
                                                      int expectedEvSliderValue,
                                                      int blackDeltaSliderValue,
                                                      int expectedBlackDeltaSliderValue )
{
    if( !rawFixesEnabled || dualIsoMode != 1 || autoCorrection >= 0 ) return true;
    if( evCorrection == 1.0 || blackDelta == -1 ) return false;
    if( !receiptAutoCorrected ) return false;
    if( corePattern < 0 && ( receiptPatternUi != expectedPatternUi || patternComboIndex != expectedPatternUi ) )
        return false;
    if( evSliderValue != expectedEvSliderValue ) return false;
    if( blackDeltaSliderValue != expectedBlackDeltaSliderValue ) return false;
    return true;
}

// m_lookAssistWorkersInFlight tracks thread lifetime for safe teardown, so an
// invalidated worker remains counted until its thread exits without owning progress.
inline int activeAsyncLookAssistWorkersForProgress( int workersInFlight,
                                                    bool hasActiveAsyncTarget )
{
    return hasActiveAsyncTarget ? workersInFlight : 0;
}

inline bool shouldClearDynamicWaitProgressOnCancel( bool hadWait,
                                                    bool samplerInFlight,
                                                    bool lookAssistPumpOpen,
                                                    int lookAssistWorkersInFlight )
{
    return hadWait
        && !samplerInFlight
        && !lookAssistPumpOpen
        && lookAssistWorkersInFlight == 0;
}

inline bool shouldClearLookAssistProgressWhenIdle( bool waitActive,
                                                   bool samplerInFlight,
                                                   bool lookAssistPumpOpen,
                                                   int activeAsyncWorkers )
{
    return !waitActive
        && !samplerInFlight
        && !lookAssistPumpOpen
        && activeAsyncWorkers == 0;
}

inline const char *dualIsoAutoCalibrationTimeoutReason( int previewsSeen,
                                                        bool calibrationPending )
{
    if( previewsSeen <= 0 ) return "no_preview";
    return calibrationPending ? "still_pending" : "ui_unsynced";
}

inline bool dualIsoAutoCalibrationWaitExpired( qint64 waitedMs, qint64 boundMs )
{
    return boundMs <= 0 || waitedMs >= boundMs;
}

// Manual sampling stays useful after a trim. Keep the source bounds and
// ordering strict, including a singleton produced by a constant scene.
template<class Curve>
inline bool curveFitsSource( const Curve &curve, int frames )
{
    if( curve.keyframes.empty() ) return false;
    int previous = -1;
    for( const auto &key : curve.keyframes )
    {
        if( key.frameIndex <= previous || key.frameIndex >= frames ) return false;
        previous = key.frameIndex;
    }
    return true;
}

inline constexpr int automatedLookTimeoutMs = 180000;

// The status bar is shared with decoder and GPU warnings. Never displace an
// active persistent GPU notice, restore it if progress cleanup leaves the bar
// blank, and only remove the progress text we actually displayed (even if the
// UI language has changed).
class ProgressMessage
{
public:
    void setPersistentNoticeProvider( std::function<QString()> provider )
    {
        m_persistentNotice = std::move( provider );
    }

    template<class StatusBar>
    void show( StatusBar *bar, const QString &text )
    {
        if( !bar || text.isEmpty() ) return;
        const QString persistent = persistentNotice();
        if( !persistent.isEmpty() )
        {
            m_text.clear();
            if( bar->currentMessage() != persistent )
                bar->showMessage( persistent, 0 );
            return;
        }
        m_text = text;
        bar->showMessage( text, 0 );
    }

    template<class StatusBar>
    void showTemporary( StatusBar *bar, const QString &text, int timeoutMs )
    {
        if( !bar || text.isEmpty() ) return;
        const QString persistent = persistentNotice();
        m_text.clear();
        if( !persistent.isEmpty() )
        {
            if( bar->currentMessage() != persistent )
                bar->showMessage( persistent, 0 );
            return;
        }
        bar->showMessage( text, timeoutMs );
    }

    template<class StatusBar>
    void clear( StatusBar *bar )
    {
        // Retire ownership before clearMessage emits messageChanged.
        QString previous;
        previous.swap( m_text );
        if( !bar ) return;
        if( shouldClearLookAssistStatusMessage( bar->currentMessage(), previous ) )
            bar->clearMessage();
        const QString persistent = persistentNotice();
        if( !persistent.isEmpty() && bar->currentMessage().isEmpty() )
            bar->showMessage( persistent, 0 );
    }

private:
    QString persistentNotice() const
    {
        return m_persistentNotice ? m_persistentNotice() : QString();
    }

    std::function<QString()> m_persistentNotice;
    QString m_text;
};

// Spend only time still available. Recompute after every event pump, including
// any nested callback. No elapsed interval ever establishes readiness.
inline int automatedLookSlice( qint64 elapsedMs, int requestedMs )
{
    if( elapsedMs < 0 || elapsedMs >= automatedLookTimeoutMs || requestedMs <= 0 ) return 0;
    return qMin( requestedMs, automatedLookTimeoutMs - static_cast<int>( elapsedMs ) );
}

// A duration that must fit before the deadline needs the number of complete
// milliseconds left. Rounding elapsed time down would lend the operation time.
inline int wholeLookBudgetMs( qint64 elapsedNs )
{
    constexpr qint64 budgetNs = qint64( automatedLookTimeoutMs ) * 1000000;
    return elapsedNs < 0 || elapsedNs >= budgetNs ? 0 : int( ( budgetNs - elapsedNs ) / 1000000 );
}

// A shared preparation can be constrained by both clocks. Negative
// remaining time is never treated as an unlimited budget.
inline bool mayStartLookWork( qint64 available, int transitionRemaining, int required )
{
    return required > 0 && available >= required && transitionRemaining >= required;
}

// The deferred observer captured the position at setup. A profile can seek
// before that first frame arrives. Only a presentation at the paused target
// is eligible. Serial, clip and generation guards remain the caller's job.
inline bool pausedBaseline( int target, int presented, int *analysisFrame )
{
    if( target < 0 || target != presented ) return false;
    if( analysisFrame ) *analysisFrame = target;
    return true;
}

// Check again when the delayed observer actually runs. A seek away and
// back can keep the frame number while replacing the presentation.
inline bool currentPausedSample( int frame, int target, quint64 recorded, quint64 current, bool settled )
{
    return settled && frame >= 0 && frame == target && recorded == current;
}

// Receipts can originate on a longer clip. A parsed curve whose second
// key is beyond EOF would evaluate as a constant across this entire clip.
template<class Curve>
inline bool applicableDynamicCurve( const Curve &curve, qint64 frameCount )
{
    if( frameCount < 2 || !curve.isDynamic() ) return false;
    qint64 previous = -1;
    for( const auto &key : curve.keyframes )
    {
        if( key.frameIndex <= previous || key.frameIndex >= frameCount ) return false;
        previous = key.frameIndex;
    }
    return true;
}

// Fresh samples must belong to this source. A previously saved edit
// can come from a longer source and has its own reuse policy.
template<class Curve>
inline bool savedCurveFitsClip( const Curve &curve, qint64 frames )
{
    if( curve.keyframes.size() == 1 )
        return curve.keyframes.front().frameIndex >= 0 && curve.keyframes.front().frameIndex < frames;
    return applicableDynamicCurve( curve, frames );
}

// A cut wholly before or after the curve clamps every frame to one endpoint.
// Interior cuts can interpolate between keys even if neither key is inside.
template<class Curve>
inline bool curveSpansCut( const Curve &curve, qint64 frames, qint64 first, qint64 last )
{
    return first >= 0 && first < last && last < frames && applicableDynamicCurve( curve, frames )
        && curve.keyframes.front().frameIndex < last && curve.keyframes.back().frameIndex > first;
}

// A slider can hit a limit, then return to its starting point. The
// edited keys already include every clamped step, even for zero net
// movement. Only the same ticket and original key positions qualify.
template<class Curve>
inline Curve deliveryCurve( const Curve &measured, const Curve &saved, bool sameNextTicket,
                            qint64 frames, int first, int last, int dExp,
                            int dTemp, int dTint, const Curve *edited,
                            bool *keptSaved = nullptr )
{
    if( keptSaved ) *keptSaved = false;
    const bool keep = sameNextTicket && curveSpansCut( saved, frames, first, last );
    if( keep && edited && edited->keyframes.size() == saved.keyframes.size() )
    {
        bool sameKeys = true;
        for( size_t i = 0; i < saved.keyframes.size(); ++i )
        {
            if( edited->keyframes[i].frameIndex != saved.keyframes[i].frameIndex )
            {
                sameKeys = false;
                break;
            }
        }
        if( sameKeys )
        {
            if( keptSaved ) *keptSaved = true;
            return *edited;
        }
    }
    // An invalid or replaced receipt must not resurrect the launch snapshot.
    Curve result = measured;
    if( dExp || dTemp || dTint ) result.applyManualOffset( dExp, dTemp, dTint );
    return result;
}

// A successful sample can collapse to its anchor when lighting stays
// constant. A single key from a saved receipt has no such provenance.
template<class Curve>
inline bool constantSampleForCut( const Curve &curve, qint64 frames, qint64 first, qint64 last, int anchor )
{
    return first >= 0 && first < last && last < frames && first <= anchor && anchor <= last
        && curve.keyframes.size() == 1 && curve.keyframes.front().frameIndex == anchor;
}

// What a fully measured cut gives: its anchor alone, or keys that reach from the first to the last frame of the cut. Both ends
// are always sampled, and the curve builder keeps them.
template<class Curve>
inline bool measuredCurveFitsCut( const Curve &curve, qint64 first, qint64 last, int anchor )
{
    if( first < 0 || first >= last || curve.keyframes.empty() ) return false;
    if( curve.keyframes.size() == 1 )
        return first <= anchor && anchor <= last && curve.keyframes.front().frameIndex == anchor;
    return curve.keyframes.front().frameIndex == first && curve.keyframes.back().frameIndex == last;
}

// A return to the same session row can reuse the receipt address. The clip
// generation and the effective Look Assist mode belong to the request too.
struct LookTarget
{
    quint64 generation = 0;
    const void *receipt = nullptr;
    bool enabled = false;
    bool dynamic = false;

    // A profile may intentionally change the look while applying a receipt,
    // but a different open (even on the same row) cannot own the request.
    bool sameVisit( const LookTarget &now ) const
    {
        return receipt && receipt == now.receipt && generation == now.generation;
    }

    // With no clip at either end, report the original window error.
    // A real visit appearing or disappearing must still refuse immediately.
    bool changedAtStartup( const LookTarget &now ) const
    {
        return ( receipt || now.receipt ) && !matches( now );
    }

    // A new cut still needs a solve if Dynamic changed while waiting for
    // the renderer. The retry uses the current mode on the same visit.
    bool acceptsCutRefresh( const LookTarget &now ) const
    {
        return enabled && now.enabled && sameVisit( now );
    }

    bool matches( const LookTarget &now ) const
    {
        return sameVisit( now ) && enabled == now.enabled && ( !enabled || dynamic == now.dynamic );
    }
};

// Session smoke may observe a running Play after Auto Next, but cannot
// inherit one started manually, even on a second visit to the same row.
struct SessionPlayOrigin
{
    quint64 starts = 0;
    quint64 automatic = 0;
    LookTarget target;

    void started() { ++starts; }
    void confirmNext( quint64 before, const LookTarget &visit, bool playing )
    {
        if( playing && starts == before + 1 )
        {
            target = visit;
            automatic = starts;
        }
    }
    bool ownsNext( const LookTarget &now ) const
    {
        return automatic && automatic == starts && target.matches( now );
    }
};

// A private reopen must prove it opened the exact file(s) the clip visit
// loaded. An empty expected stamp never proves identity when proof is required.
inline bool sampleMatchesExpectedSource( const QByteArray &expectedStamp,
                                         const QByteArray &actualStamp )
{
    return !expectedStamp.isEmpty() && actualStamp == expectedStamp;
}

// File-backed sources (hasFileHandles == true) must carry a non-empty expected
// stamp and prove the reopened worker handles matched; an unreadable metadata
// read on a file-backed clip fails closed instead of skipping verification.
// Formats without stampable handles (MotionCam RAW filenum == 0, CinemaDNG
// file[0] == nullptr) rely on the visit, generation, receipt and cut guards.
inline bool sourceIdentityAccepted( bool hasFileHandles,
                                    const QByteArray &expectedStamp,
                                    bool workerMatched )
{
    if( hasFileHandles ) return !expectedStamp.isEmpty() && workerMatched;
    return expectedStamp.isEmpty() || workerMatched;
}

// Normal interactive baseline waits stop retrying after the 6s fallback timer.
// An automated preparation keeps its frame-ready observer alive until either a
// valid frame lands, its target/generation changes, or its remaining budget ends.
inline int deferredBaselineRetryDelayMs( bool automatedWaitActive, int remainingBudgetMs )
{
    if( !automatedWaitActive || remainingBudgetMs <= 0 ) return 0;
    return qMin( 3000, remainingBudgetMs );
}

// One clock reading decides a settled preview against the limit of the Dual ISO calibration wait. True once, when it came
// in time: the wait is finished and sampling restarts. At the limit or later the wait stays open for its timeout.
inline bool takeCalibrationPreview( bool &finished, qint64 waitedMs, qint64 boundMs )
{
    if( finished || dualIsoAutoCalibrationWaitExpired( waitedMs, boundMs ) ) return false;
    finished = true;
    return true;
}

// The limit of that wait: never past the deadline of the preparation that asked for the sample. Its owner is refused there and
// gone, and a restart after it would have no deadline at all.
inline int calibrationWaitBoundMs( int boundMs, std::chrono::steady_clock::time_point deadline,
                                   std::chrono::steady_clock::time_point now )
{
    const qint64 left = std::chrono::duration_cast<std::chrono::milliseconds>( deadline - now ).count();
    return static_cast<int>( qBound( qint64( 0 ), left, qint64( boundMs ) ) );
}

// How long that wait has lasted, from the same reading its limit was made from. Both round down, so a wait that is not over by
// this number has not reached the deadline either, however long the thread was held up in between.
inline qint64 calibrationWaitedMs( std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point now )
{
    return std::chrono::duration_cast<std::chrono::milliseconds>( now - start ).count();
}

// The whole milliseconds left of that wait. Nothing is started for it when there are none: never one millisecond more.
inline int calibrationWaitLeftMs( qint64 waitedMs, int boundMs )
{
    return static_cast<int>( qBound( qint64( 0 ), boundMs - waitedMs, qint64( boundMs ) ) );
}

// When that wait may read the RAW state, on the clock's answer at this moment. 0: now. Below 0: never again, the limit is here and the
// timeout answers. Above 0: another thread had the lock ("missed"), so ask again after that many milliseconds. That ends at the limit at
// the latest, and the question asked there says never again.
template<class Clock> int calibrationReadDelayMs( const Clock &waited, int boundMs, bool missed )
{
    const int leftMs = calibrationWaitLeftMs( waited(), boundMs );
    if( leftMs <= 0 ) return -1;
    return missed ? qMin( 10, leftMs ) : 0;
}

// Asked when a read of that wait is back. It can start in time and end at the limit or after it: then nothing that it found counts, and
// the timeout answers the request. Its preview still counts as seen, because the timeout names its reason by that.
template<class Clock> bool calibrationReadTooLate( const Clock &waited, int boundMs, int &previewsSeen )
{
    const bool late = dualIsoAutoCalibrationWaitExpired( waited(), boundMs );
    previewsSeen += late;
    return late;
}

// A refresh that may only start for so long, looked at in its callback and in each retry. Until it draws it has marked nothing, so
// one that is dropped takes nothing away from a refresh that someone else asked for.
enum class RefreshStep { Drop, Wait, Draw };

inline RefreshStep boundedRefreshStep( bool fileLoaded, bool mayStart, bool busy )
{
    if( !fileLoaded || !mayStart ) return RefreshStep::Drop;
    return busy ? RefreshStep::Wait : RefreshStep::Draw;
}

// The question that such a refresh asks for the calibration wait: whether that wait is still the current one, with time left.
inline bool calibrationRefreshMayStart( quint64 waitGeneration, quint64 currentGeneration, qint64 waitedMs, int boundMs )
{
    return waitGeneration == currentGeneration && calibrationWaitLeftMs( waitedMs, boundMs ) > 0;
}

// The controls that a grade sets and that its baseline puts back. As long as they read the same as when it landed, nobody has edited it.
// RAW black and white have an owner of their own (rawlevels::levelsOwnership), and so has the tone curve: neither is put back over an edit.
inline QString gradeControls( int exposure, int contrast, int pivot, int temperature, int tint, int vibrance, int shadows, int highlights,
                              int chromaSmooth )
{
    QString state;
    for( const int value : { exposure, contrast, pivot, temperature, tint, vibrance, shadows, highlights, chromaSmooth } )
        state += QString::number( value ) + QLatin1Char( '/' );
    return state;
}

// Whether a click on Dynamic makes the grade again: one that is still being made, or one that depends on the mode (landed holds its
// controls, else it is empty) and has not been edited.
inline bool dynamicClickRegrades( bool lookAssistEnabled, bool analysing, const QString &landed, const QString &now )
{
    return lookAssistEnabled && ( analysing || landed == now );
}

// A click on Dynamic changes the mode and the grade together, or neither. A grade that depends on the mode is made again, which can
// start only when no render is running, and a click to off resets the processing, which needs the same. So for both that render is
// waited for first. A click to on that samples the clip for the grade on screen needs the RAW state of the clip, which another thread
// can hold, so it reads that first. A click that cannot have what it needs is taken back.
template<class RenderIdle, class TakeBack, class Change, class Regrade>
inline bool applyDynamicClick( bool regradeNeeded, bool dynamicOn, bool samples, RenderIdle renderIdle, TakeBack takeBack, Change change, Regrade regrade )
{
    if( ( regradeNeeded || !dynamicOn || samples ) && !renderIdle() )
    {
        takeBack();
        return false;
    }
    change();
    if( regradeNeeded ) regrade();
    return true;
}

// What such a click can have to wait for. Work that is queued counts like work that runs, because its thread can take it at any moment.
// All of it is asked for by the window's thread alone, which the click holds, so nothing new comes between the last look and the change.
struct DynamicClickWork
{
    bool render = false;       // a render or a warm-up run
    bool warmQueued = false;   // a warm-up run that nobody has taken yet
    bool prep = false;         // the preparation of a frame for the screen
    bool prepQueued = false;
    bool analysis = false;     // an analysis of the initial look on a thread of its own; only a new grade waits for those
    bool rawState = false;     // another thread holds the RAW state; only a click to on that samples without a new grade reads it

    bool busy( bool regradeNeeded ) const
    {
        return render || warmQueued || prep || prepQueued || rawState || ( regradeNeeded && analysis );
    }
};

// Everything that such a click waits for, before it changes anything: true once nothing is left, never at the limit or later. lastWait is
// the window's own wait, which also lets go of the prefetch. It finds nothing running, but takes a while, so the work and the clock are
// looked at once more after it. The limit is not a promise for the length of the click: lastWait itself has none. It can end late by the
// decode that the prefetch is busy with, and such a click is taken back late.
template<class ElapsedMs, class SleepMs, class Work, class LastWait>
inline bool waitForDynamicClick( int boundMs, bool regradeNeeded, ElapsedMs elapsedMs, SleepMs sleepMs, Work work, LastWait lastWait, int *waitedMs )
{
    bool waited = false;
    for( ;; )
    {
        const bool busy = work().busy( regradeNeeded );
        const qint64 now = elapsedMs();
        *waitedMs = static_cast<int>( now );
        if( now >= boundMs ) return false;
        if( !busy && waited ) return true;
        if( busy ) sleepMs( static_cast<int>( qMin( qint64( 4 ), boundMs - now ) ) );
        else lastWait();
        waited = !busy;
    }
}

// The sliders have become the baseline, and no grade is on them yet: pending until one lands. A file that was saved in that state holds no
// baseline, so opening it comes here too, and a second save says the same as the first.
template<class Receipt>
inline void baselineCaptured( Receipt &r )
{
    r.setLookAssistBaselineValid( true );
    r.setLookAssistRegradePending( true );
}

// What a session file holds for a receipt. A click that makes a grade again puts the baseline on the sliders first. Until the new
// grade lands, a stored baseline would make the file read as a graded one, so it says that there is none: when it is opened, those
// sliders are the baseline and the clip is graded. At any other moment, or with a slider moved since, the receipt goes in as it is.
template<class Receipt, class Owned>
inline Receipt sessionReceipt( Receipt r, const Owned &owned )
{
    if( r.lookAssistRegradePending() && r.lookAssistEnabled() && r.lookAssistBaselineGradationCurve().isEmpty()
     && r.exposure() == r.lookAssistBaselineExposure() && r.contrast() == r.lookAssistBaselineContrast()
     && r.pivot() == r.lookAssistBaselinePivot() && r.temperature() == r.lookAssistBaselineTemperature()
     && r.tint() == r.lookAssistBaselineTint() && r.vibrance() == r.lookAssistBaselineVibrance()
     && r.shadows() == r.lookAssistBaselineShadows() && r.highlights() == r.lookAssistBaselineHighlights()
     && ( owned.black || r.rawBlack() == r.lookAssistBaselineRawBlack() )
     && ( owned.white || r.rawWhite() == r.lookAssistBaselineRawWhite() )
     && r.chromaSmooth() == qBound( 0, r.lookAssistBaselineChromaSmooth(), 3 ) )
        r.setLookAssistBaselineValid( false );
    return r;
}

// The measurement of the picture after the look. Refused: the preparation had no time left for the render, or for its answer.
enum class PostRender { Refused, Failed, Done };

// What such a render leaves as the measurement. With Dynamic off a refused one leaves the earlier measurement as it was.
template<class Stats>
inline bool takePostMeasurement( PostRender render, bool dynamicLook, const Stats &fresh, Stats *stats, bool *rendered )
{
    if( render == PostRender::Refused && !dynamicLook ) return false;
    *rendered = render == PostRender::Done;
    *stats = *rendered ? fresh : Stats();
    return *rendered;
}

// The preparation that asked for the sample has ended while the wait went on: it had a deadline, and now there is none.
inline bool calibrationWaitOrphaned( std::chrono::steady_clock::time_point asked, std::chrono::steady_clock::time_point current )
{
    constexpr auto none = std::chrono::steady_clock::time_point::max();
    return asked != none && current == none;
}

// The grade a sample was measured on, against the grade on screen now. Unknown: the live grade cannot be read, or its
// Dual ISO calibration is still pending.
enum class SampledGrade { Same, Unknown, Changed };

inline SampledGrade compareSampledGrade( const QByteArray &sampled, const QByteArray &live, bool calibrationPending )
{
    if( sampled.isEmpty() || live.isEmpty() || calibrationPending ) return SampledGrade::Unknown;
    return sampled == live ? SampledGrade::Same : SampledGrade::Changed;
}

// A curve of several keys carries its own exposure and white balance. A constant look is on the sliders, so its proof
// has to hold them.
inline QByteArray sampledGrade( const QByteArray &grade, size_t keys, int exposure, int temperature, int tint )
{
    if( grade.isEmpty() || keys != 1 ) return grade;
    return grade + '/' + QByteArray::number( exposure ) + '/' + QByteArray::number( temperature )
        + '/' + QByteArray::number( tint );
}

// Transient evidence only. Never restore this from a saved or cached receipt.
// `keys` always holds the raw unedited measurement from this visit.
// `deliveredKeys` is set only for the current Auto Play Next ticket when every
// scheduled sample succeeded and the source was verified; ticket-less sites
// (gui-smoke, startup autoplay, profile) still require `keys`.
struct CompletedLookSample
{
    LookTarget target;
    quint64 generation = 0;
    int first = -1, last = -1, anchor = -1;
    QString keys;
    QString deliveredKeys;
    QByteArray grade;   // sampledGrade() at delivery. matches() does not read it: compareSampledGrade() does.

    template<class Curve>
    bool matches( const LookTarget &current, quint64 sampler, const Curve &curve,
                  qint64 frames, int cutIn, int cutOut, bool allowDelivered = false ) const
    {
        const QString serialized = curve.serialize();
        const bool curveOk = ( !keys.isEmpty() && keys == serialized )
            || ( allowDelivered && !deliveredKeys.isEmpty() && deliveredKeys == serialized );
        return generation && generation == sampler && target.enabled && target.dynamic
            && target.matches( current ) && first == cutIn && last == cutOut
            && first <= anchor && anchor <= last
            && ( constantSampleForCut( curve, frames, first, last, anchor )
                 || curveSpansCut( curve, frames, first, last ) )
            && curveOk;
    }
};

// GUI-thread only. A held delivery can outlive both its timer and its clip.
// A fresh ticket distinguishes two visits to the same receipt.
class NextClipAdmission
{
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;
    explicit NextClipAdmission( Now now = Clock::now ) : m_now( now ) {}

    quint64 begin()
    {
        m_until = m_now() + std::chrono::milliseconds( automatedLookTimeoutMs );
        m_pending = true;
        m_opened = false;
        m_refused = false;
        return ++m_ticket;
    }

    // Only the scheduled invocation carries a ticket. A recursive recovery
    // or a manual open inside an error dialog never inherits that identity.
    bool rejectOnUnexpectedOpen( quint64 openedFor = 0 )
    {
        if( !m_pending ) return false;
        if( openedFor && current( openedFor ) && !m_opened )
        {
            m_opened = true;
            return false;
        }
        return reject( m_ticket );
    }

    bool pending() const { return m_pending; }
    bool refused() const { return m_refused; }
    bool deferWhileBusy( bool sameTarget, bool busy, bool failed ) const
    {
        // The safety timer deliberately stops polling after a failure. Its
        // last callback must still complete even during the worker tail.
        return sameTarget && busy && !failed && remainingMs() > 0;
    }
    bool reject( quint64 id )
    {
        if( !current( id ) ) return false;
        m_pending = false;
        m_refused = true;
        return true;
    }
    quint64 ticket() const { return m_ticket; }
    bool current( quint64 id ) const { return m_pending && id == m_ticket; }
    bool canContinue( quint64 id ) const { return current( id ) && remainingMs() > 0; }
    int remainingMs() const
    {
        const auto left = m_until - m_now();
        if( !m_pending || left <= Clock::duration::zero() ) return 0;
        return int( std::chrono::duration_cast<std::chrono::milliseconds>( left ).count() );
    }

    template<class Pump, class Ready, class Play, class Refuse>
    void complete( Pump &pump, quint64 id, Ready ready, Play play, Refuse refuse )
    {
        pump.runOrHold( [this, id, ready, play, refuse]()
        {
            if( !current( id ) ) return;
            // Clearing the overlay and rechecking the target can take time.
            // Check the original deadline immediately before invoking Play.
            const bool prepared = ready();
            if( !current( id ) ) return;
            m_pending = false;
            if( prepared && m_now() < m_until ) play();
            else { m_refused = true; refuse(); }
        } );
    }

private:
    Now m_now;
    Clock::time_point m_until{};
    quint64 m_ticket = 0;
    bool m_pending = false;
    bool m_opened = false;
    bool m_refused = false;
};

// A valid initial analysis can precede the keyframe delivery by seconds.
// A previous curve is not usable while a replacement is being computed.
struct AutomatedLook
{
    bool enabled = false;
    bool gradeLanded = false;
    bool busy = false;
    bool needsCurve = false;
    bool curveApplied = false;
    bool safetyFallback = false;
    bool failed = false;
    bool gradeChanged = false;   // the delivered curve was measured on another grade

    // Sampling and the Dual ISO calibration wait ahead of it both hold the
    // gate. A request refused at the current sampler generation closes it.
    // Set every other field first.
    void setDynamicWork( bool sampling, bool calibrating, quint64 refused, quint64 generation )
    {
        busy = busy || sampling || calibrating;
        // Waiting cannot make a curve of another grade ready: only a new sample can.
        failed = needsCurve && !safetyFallback
            && ( ( refused != 0 && refused == generation ) || ( gradeChanged && gradeLanded && !busy ) );
    }

    bool ready() const
    {
        return !enabled || ( gradeLanded && !busy && !failed
                              && ( !needsCurve || safetyFallback || curveApplied ) );
    }

    // Only used after an enabled look was requested. A deadline never grants Play.
    const char *refusal( bool sameTarget, qint64 elapsedMs, bool alreadyPlaying ) const
    {
        if( failed ) return "LOOK_ASSIST_FAILED";
        if( !enabled || !sameTarget ) return "LOOK_ASSIST_TARGET_CHANGED";
        if( elapsedMs >= automatedLookTimeoutMs ) return "LOOK_ASSIST_TIMEOUT";
        if( alreadyPlaying && !ready() ) return "LOOK_ASSIST_ALREADY_PLAYING";
        return nullptr;
    }
};

/*! True when Look Assist analysis / async landing must skip rather than mutating
 *  live processing or reading m_pMlvObject concurrently with active playback. */
inline bool shouldSkipDueToPlayback( bool isPlaying )
{
    return isPlaying;
}

/*! True when a Look Assist analysis skipped during Play should resume on the
 *  stopped frame right after Play stops and drains prep/render. */
inline bool shouldResumeAfterPlayStop( bool fileLoaded,
                                       bool isStopped,
                                       bool activeMatchesPending,
                                       bool lookAssistEnabled,
                                       bool alreadyApplied,
                                       bool manualEditSerialUnchanged )
{
    return fileLoaded
        && isStopped
        && activeMatchesPending
        && lookAssistEnabled
        && !alreadyApplied
        && manualEditSerialUnchanged;
}

/*! True when applyLookAssistFromFrameReady must abort without invoking
 *  applyLookAssistToReceipt because the render/prep drain timed out. */
inline bool shouldAbortOnRenderDrainTimeout( bool renderIdle )
{
    return !renderIdle;
}

/*! True when a deferred frameReady callback or retry timer is stale (unloaded,
 *  superseded by a newer deferred generation, switched away, or disabled) and
 *  its QMetaObject::Connection must disconnect immediately BEFORE checking
 *  frame settlement (preventing connection leaks on early clip switches). */
inline bool shouldDisconnectDeferredFrameReadyEarly( bool fileLoaded,
                                                     bool generationMatches,
                                                     bool activeReceiptMatchesTarget,
                                                     bool lookAssistEnabled )
{
    return !fileLoaded
        || !generationMatches
        || !activeReceiptMatchesTarget
        || !lookAssistEnabled;
}

/*! True when toggling Look Assist OFF should restore the stored baseline
 *  sliders. Only restore when a Look Assist grade actually landed on the
 *  receipt; if a pending grade was canceled by a manual edit before landing,
 *  toggling OFF must NOT overwrite the user's fresh manual edit. */
inline bool shouldRestoreBaselineOnToggleOff( bool baselineValid,
                                              bool gradeLanded )
{
    return baselineValid && gradeLanded;
}

/*! True when a slider value change represents a live user edit that must
 *  invalidate an in-flight async Look Assist analysis for the active receipt. */
inline bool shouldInvalidateAsyncOnManualEdit( bool inSetSliders,
                                               int programmaticSliderDepth,
                                               bool receiptMatchesAsyncTarget )
{
    return !inSetSliders
        && programmaticSliderDepth == 0
        && receiptMatchesAsyncTarget;
}

/*! Persisted QSettings key for the user's Default Look Profile (applied to all
 *  newly opened / ungraded clips that carry no explicit saved flavor). */
inline constexpr const char *kDefaultLookAssistFlavorSettingsKey = "LookAssist/DefaultFlavor";

/*! Normalize a persisted Default Look Profile flavor ID to one of the five known
 *  machine IDs ("classic", "cinematic", "film", "vision50d", "alexa"), falling
 *  back safely to "classic" for empty or unknown values. */
inline QString normalizeDefaultLookAssistFlavor( const QString &rawFlavor )
{
    const QString key = rawFlavor.trimmed().toLower();
    if( key == QLatin1String( "classic" )
     || key == QLatin1String( "cinematic" )
     || key == QLatin1String( "film" )
     || key == QLatin1String( "vision50d" )
     || key == QLatin1String( "alexa" ) )
    {
        return key;
    }
    return QStringLiteral( "classic" );
}

/*! Effective UI flavor selector value when setSliders() loads a receipt:
 *  - If MLVAPP_LOOK_ASSIST_FLAVOR env override is active, return empty so the
 *    environment override always wins (preserves automated smoke tests).
 *  - Explicit normalized flavor from the receipt wins next (preserves clip's
 *    saved flavor).
 *  - A previously graded receipt (lookAssistBaselineValid == true) whose
 *    lookAssistFlavor is empty (e.g. a Classic receipt that omitted the XML
 *    element) selects "classic" so it never inherits another clip's flavor or
 *    the user's new default.
 *  - A fresh / ungraded receipt (baselineValid == false, empty flavor) selects
 *    the normalized user-configured defaultFlavor (falling back safely to
 *    "classic" for empty or unknown persisted values). */
inline QString effectiveSelectorFlavorForLoadedReceipt( const QString &normalizedReceiptFlavor,
                                                        bool baselineValid,
                                                        bool hasEnvOverride,
                                                        const QString &defaultFlavor )
{
    if( hasEnvOverride )
    {
        return QString();
    }
    if( !normalizedReceiptFlavor.isEmpty() )
    {
        return normalizedReceiptFlavor;
    }
    if( baselineValid )
    {
        return QStringLiteral( "classic" );
    }
    return normalizeDefaultLookAssistFlavor( defaultFlavor );
}

/*! Legacy 3-argument overload kept for existing callers/tests without an
 *  explicit default flavor preference: leaves ungraded clips with the current
 *  UI selector (empty return). */
inline QString effectiveSelectorFlavorForLoadedReceipt( const QString &normalizedReceiptFlavor,
                                                        bool baselineValid,
                                                        bool hasEnvOverride )
{
    if( hasEnvOverride )
    {
        return QString();
    }
    if( !normalizedReceiptFlavor.isEmpty() )
    {
        return normalizedReceiptFlavor;
    }
    if( baselineValid )
    {
        return QStringLiteral( "classic" );
    }
    return QString();
}

/*! Fallback flavor to pass to LookAssistFlavorOutcome::receiptValue() when
 *  setReceipt() saves live UI state into an outgoing receipt:
 *  - When Look Assist is OFF: preserve an already-explicit non-empty receipt
 *    flavor as-is (so an env override never overwrites a clip's explicit
 *    choice), keep an untouched ungraded clip empty ("") so it continues
 *    tracking the global Default Look Profile, and only fall back to
 *    selectedFlavorName when baselineValid/gradeLanded is true.
 *  - When Look Assist is ON: persist selectedFlavorName (subject to
 *    LookAssistFlavorOutcome::receiptValue for landed grade / safety fallback). */
inline QString flavorToPersistInReceipt( const QString &existingReceiptFlavor,
                                         bool lookAssistEnabled,
                                         bool baselineValid,
                                         bool gradeLanded,
                                         const QString &selectedFlavorName )
{
    if( !lookAssistEnabled )
    {
        const QString trimmedExisting = existingReceiptFlavor.trimmed();
        if( !trimmedExisting.isEmpty() )
        {
            return trimmedExisting.toLower();
        }
        if( baselineValid || gradeLanded )
        {
            return selectedFlavorName;
        }
        return QString();
    }
    return selectedFlavorName;
}

/*! True when writeXmlElementsToFile() should emit <lookAssistFlavor>:
 *  - Empty flavor (ungraded clip tracking the global default) is omitted.
 *  - Graded Classic (flavor == "classic" && baselineValid == true) is omitted
 *    so graded Classic receipts remain byte-identical to master (and reload as
 *    Classic via baselineValid == true).
 *  - Non-Classic flavors AND explicit Classic on an ungraded clip
 *    (flavor == "classic" && baselineValid == false) are written so an explicit
 *    Classic choice is preserved across save/reopen when the global default is
 *    non-Classic. */
inline bool shouldWriteLookAssistFlavorElement( const QString &receiptFlavor,
                                                bool baselineValid )
{
    return !receiptFlavor.isEmpty()
        && ( receiptFlavor != QLatin1String( "classic" )
          || !baselineValid );
}

/*! Resolve a source receipt's effective flavor when copying/pasting onto
 *  another receipt or the clipboard. A legacy graded Classic receipt carries an
 *  empty lookAssistFlavor with baselineValid/gradeLanded == true; cross-clip
 *  paste intentionally drops clip-local baselineValid, so resolve that implicit
 *  Classic to "classic" so pasting onto an ungraded target never switches to
 *  the user's global default look profile. An ungraded source with no explicit
 *  flavor remains empty. */
inline QString flavorForReceiptCopy( const QString &sourceFlavor,
                                     bool sourceBaselineValid,
                                     bool sourceGradeLanded )
{
    if( !sourceFlavor.trimmed().isEmpty() )
    {
        return sourceFlavor;
    }
    if( sourceBaselineValid || sourceGradeLanded )
    {
        return QStringLiteral( "classic" );
    }
    return QString();
}

/*! True when changing the global Default Look Profile should immediately sync
 *  comboBoxLookAssistFlavor (under QSignalBlocker) for an already-open clip:
 *  only when no env override is active and the clip is untouched and ungraded
 *  with Look Assist OFF (empty receipt flavor, baselineValid == false,
 *  gradeLanded == false). */
inline bool shouldSyncComboToNewDefaultFlavor( const QString &existingReceiptFlavor,
                                               bool lookAssistEnabled,
                                               bool baselineValid,
                                               bool gradeLanded,
                                               bool hasEnvOverride )
{
    return !hasEnvOverride
        && existingReceiptFlavor.trimmed().isEmpty()
        && !lookAssistEnabled
        && !baselineValid
        && !gradeLanded;
}

/*! Resolve the clip receipt's flavor after the user explicitly activates an
 *  item in comboBoxLookAssistFlavor (QComboBox::activated, which fires even
 *  when re-picking the already-displayed inherited default flavor). Pins an
 *  inherited empty flavor to selectedFlavorName while leaving an already-set
 *  flavor untouched (changed indexes are handled by currentIndexChanged). */
inline QString flavorAfterUserActivation( const QString &existingReceiptFlavor,
                                          const QString &selectedFlavorName )
{
    if( existingReceiptFlavor.trimmed().isEmpty() )
    {
        return selectedFlavorName;
    }
    return existingReceiptFlavor;
}

/*! True when replaceReceipt() should copy clip-local Look Assist baseline
 *  fields (baselineValid and all baseline* camera/slider fields). Cross-clip
 *  paste onto another clip copies only lookAssistEnabled and lookAssistFlavor,
 *  preserving the destination clip's own baseline. */
inline bool shouldCopyClipLocalBaselineOnPaste( const void *targetReceipt,
                                                const void *sourceReceipt,
                                                const void *clipboardReceipt )
{
    return targetReceipt == sourceReceipt
        || ( clipboardReceipt != nullptr && targetReceipt == clipboardReceipt );
}

/*! True when the session icon of a finished thumbnail job may still be painted. `made` is the job's own copy of the clip's
 *  receipt, `current` the receipt the clip has now. A grade that landed in between raised the serial, even if it was cleared
 *  again. The settings are not compared: a clip switch rewrites most of them without changing the look.
 *  A landed grade paints its own icon, so it wins. standsInForLanded: that icon could not be rendered, and this result shows its look.
 *  sameLook: what sameThumbnailLook() says. A result that was made for a landed grade needs it, also when the flag was cleared since. */
template<class Receipt>
inline bool keepThumbnailResult( const Receipt &made, Receipt &current, bool standsInForLanded = false, bool sameLook = true )
{
    return current.lookAssistEnabled() && ( !current.lookAssistGradeLanded() || standsInForLanded )
        && ( sameLook || !made.lookAssistGradeLanded() )
        && made.lookThumbnailSerial() == current.lookThumbnailSerial();
}

/*! True when that decision says no only because Look Assist is off. Such a result is put aside until the switch comes back on.
 *  iconOwed: the landed grade has no icon of its own, so a result that may not stand in for it waits until its flag is cleared. */
template<class Receipt>
inline bool thumbnailWaitsForSwitch( const Receipt &made, Receipt &current, bool iconOwed = false )
{
    return ( current.lookAssistGradeLanded() ? iconOwed : !current.lookAssistEnabled() )
        && made.lookThumbnailSerial() == current.lookThumbnailSerial();
}

/*! True when a result was made for a landed grade that is owed no icon any more: an earlier result has painted it, and this one shows
 *  nothing new, also when the landed flag was cleared in between. Only the job for an owed icon starts from a receipt with that flag. */
template<class Receipt>
inline bool landedIconIsPaid( const Receipt &made, bool iconOwed )
{
    return made.lookAssistGradeLanded() && !iconOwed;
}

/*! True when a result that was put aside shows the look that the clip asks for now: the same flavor and the same Dynamic switch.
 *  A receipt without a flavor of its own asks for the default flavor, and the job has filled that in on its copy. */
template<class Receipt>
inline bool sameThumbnailLook( const Receipt &made, const Receipt &current, const QString &defaultFlavor )
{
    const QString own = current.lookAssistFlavor().trimmed();
    return normalizeDefaultLookAssistFlavor( made.lookAssistFlavor() ) == normalizeDefaultLookAssistFlavor( own.isEmpty() ? defaultFlavor : own )
        && made.lookAssistDynamic() == current.lookAssistDynamic();
}

/*! Which clips have a graded session icon, and which of them the session smoke counts as done. Both places that write a graded icon
 *  say how it went. When the icon of a landed grade could not be rendered, the one that is there belongs to an older look: it takes
 *  the mark away, and the clip is owed an icon until one is painted. A dropped result counts its clip only when a graded icon is there. */
class GradedThumbnailClips
{
public:
    void painted( quintptr clip ) { m_graded.insert( clip ); m_counted.insert( clip ); m_owed.remove( clip ); }
    // The marks go last: without memory for the debt this throws, and everything here is as it was. Not m_owed.insert(): Qt makes a new
    // entry there without letting an exception out, so refused memory would end the app. operator[] throws and leaves the table alone.
    // Without memory for the second try alone, the debt is noted without one: an older debt must not stand for this landing.
    void notRendered( quintptr clip, int frame )
    {
        Debt debt = { frame, nullptr };
        try { debt.secondTryUsed = std::make_shared<std::atomic<bool>>( false ); }
        catch( const std::bad_alloc & ) {}
        m_owed[clip] = debt;
        m_graded.remove( clip );
        m_counted.remove( clip );
    }
    void dropped( quintptr clip ) { if( m_graded.contains( clip ) ) m_counted.insert( clip ); }
    bool counts( quintptr clip ) const { return m_counted.contains( clip ); }
    bool owed( quintptr clip ) const { return m_owed.contains( clip ); }
    int owedFrame( quintptr clip ) const { return m_owed.value( clip ).frame; }   // the frame that the landed grade was made from
    // All jobs for this debt share it: the first one that fails sets it and is queued once more, and none after that. The debt stays.
    std::shared_ptr<std::atomic<bool>> secondTryUsed( quintptr clip ) const { return m_owed.value( clip ).secondTryUsed; }
    void countAgain( void ) { m_counted.clear(); }   // the default look changed: new jobs are queued, the old icons are still there
    void forget( quintptr clip ) { m_graded.remove( clip ); m_counted.remove( clip ); m_owed.remove( clip ); }
    void clear( void ) { m_graded.clear(); m_counted.clear(); m_owed.clear(); }

private:
    struct Debt
    {
        int frame = -1;
        std::shared_ptr<std::atomic<bool>> secondTryUsed;
    };
    QSet<quintptr> m_graded;
    QSet<quintptr> m_counted;
    QHash<quintptr, Debt> m_owed;
};

/*! RAII depth counter marking programmatic Look Assist / initialization slider
 *  updates so valueChanged slots do not mistake internal writes for user edits. */
struct ProgrammaticSliderScope
{
    int &depth;
    explicit ProgrammaticSliderScope( int &d ) : depth( d ) { ++depth; }
    ~ProgrammaticSliderScope() { --depth; }
};

} // namespace look_assist_lifecycle

#endif // LOOKASSISTLIFECYCLEPOLICY_H
