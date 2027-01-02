#include "DualIsoPixelCheck.h"

#include "../../platform/qt/DualIsoPatternMapping.h"
#include "../../platform/qt/LookAssistLifecyclePolicy.h"
#include "../../platform/qt/ReceiptSettings.h"

#include <QStringList>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace dualisopixels
{

namespace
{

double steadyNowMs()
{
    using namespace std::chrono;
    return duration<double, std::milli>( steady_clock::now().time_since_epoch() ).count();
}

/* The same test as llrpSetDualIsoValidity( video, 0 ): the header alone makes the clip Dual ISO. */
bool headerSaysDualIso( const mlvObject_t *mlvObject )
{
    return mlvObject->DISO.blockType[0] && mlvObject->DISO.dualMode;
}

const char *answerName( llrpDualIsoPixelAnswer_t answer )
{
    switch( answer )
    {
        case LLRP_DISO_PIXELS_YES: return "yes";
        case LLRP_DISO_PIXELS_NO: return "no";
        default: return "unknown";
    }
}

const char *decisionName( Decision decision )
{
    switch( decision )
    {
        case Decision::Found: return "found";
        case Decision::NotFound: return "not_found";
        default: return "incomplete";
    }
}

/* Both receipts give the same Dual ISO picture. With the mode off nothing else counts. A clip whose header names it opens at automatic
 * whatever pattern, EV and black delta its receipt holds. */
bool sameDualIsoPicture( ReceiptSettings &a, ReceiptSettings &b )
{
    if( a.rawFixesEnabled() != b.rawFixesEnabled() || a.dualIso() != b.dualIso() ) return false;
    if( a.dualIso() == DISO_OFF ) return true;
    if( a.dualIsoForced() != b.dualIsoForced() || a.dualIsoInterpolation() != b.dualIsoInterpolation()
     || a.dualIsoAliasMap() != b.dualIsoAliasMap() || a.dualIsoFrBlending() != b.dualIsoFrBlending() )
        return false;
    return a.dualIsoForced() == DISO_VALID || forcedMatchOf( a ) == forcedMatchOf( b );
}

Decision decide( const std::vector<llrpDualIsoPixelAnswer_t> &answers, uint32_t frameCount )
{
    const int yes = static_cast<int>( std::count( answers.begin(), answers.end(), LLRP_DISO_PIXELS_YES ) );
    if( std::count( answers.begin(), answers.end(), LLRP_DISO_PIXELS_NO ) ) return Decision::NotFound;
    if( frameCount < 5 )
        return yes == static_cast<int>( frameCount ) && yes >= kFramesForFoundShort ? Decision::Found : Decision::NotFound;
    return yes >= kFramesForFound ? Decision::Found : Decision::NotFound;
}

}

Result checkFrames( const rawlevels::Input &input, const rawlevels::FrameReader &reader, const rawlevels::Clock &clock )
{
    const rawlevels::Clock now = clock ? clock : rawlevels::Clock( steadyNowMs );
    const double start = now();
    Result result;
    const std::vector<uint32_t> frames = rawlevels::sampleFrames( input.frameCount );
    result.framesRequested = static_cast<int>( frames.size() );

    auto incomplete = [&]( const char *reason )
    {
        result.decision = Decision::Incomplete;
        result.reason = QString::fromLatin1( reason );
        result.ms = now() - start;
        return result;
    };

    if( frames.empty() || !reader || input.width <= 0 || input.height <= 0 ) return incomplete( "read" );
    try
    {
        std::vector<uint16_t> pixels( static_cast<size_t>( input.width ) * static_cast<size_t>( input.height ) );
        for( const uint32_t frame : frames )
        {
            if( now() - start >= rawlevels::kBudgetMs ) return incomplete( "budget" );
            const bool read = reader( frame, pixels.data() );
            /* the look at the pixels is work too: none of it starts after the budget */
            if( now() - start >= rawlevels::kBudgetMs ) return incomplete( "budget" );
            if( !read ) return incomplete( "read" );
            const llrpDualIsoPixelAnswer_t answer = llrpDetectDualIsoRows( pixels.data(), input.width, input.height, input.bpp,
                                                                           input.headerBlack, input.headerWhite );
            result.answers.push_back( answer );
            if( answer == LLRP_DISO_PIXELS_NO ) break;
        }
    }
    catch( ... )
    {
        return incomplete( "error" );   /* no memory for the frame, or the reader threw */
    }
    /* as in the RAW levels step: a decision reached after the budget is not a decision. One clock reading is both tested
     * and reported, so a decision never carries a time at or over the budget. */
    result.ms = now() - start;
    if( result.ms >= rawlevels::kBudgetMs ) return incomplete( "budget" );
    result.decision = decide( result.answers, input.frameCount );
    return result;
}

bool disabledByEnvironment()
{
    return qEnvironmentVariableIsSet( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK" )
        && qEnvironmentVariable( "MLVAPP_NO_DUAL_ISO_PIXEL_CHECK" ).trimmed() != QStringLiteral( "0" );
}

Resolution resolveReceiptDualIso( ReceiptSettings *receipt, mlvObject_t *mlvObject, const rawlevels::Policy &rawLevels,
                                  const rawlevels::FrameReader &reader, const rawlevels::Clock &clock, bool mayReadFirst )
{
    Resolution r;
    if( !receipt || !mlvObject ) return r;
    r.checkBefore = receipt->dualIsoPixelCheck();
    r.checkAfter = r.checkBefore;
    if( r.checkBefore != NotAsked || receipt->dualIso() != DISO_OFF || !receipt->rawFixesEnabled() ) return r;
    if( headerSaysDualIso( mlvObject ) || disabledByEnvironment() ) return r;
    /* A preview opens one frame; the full open asks. A clip of one frame can never be found, so it is not read. */
    if( mlvObject->is_preview_open || !rawlevels::clipIsValidatable( mlvObject ) || getMlvFrames( mlvObject ) < 2 ) return r;
    /* The editor waits for these reads. With the validation on, an import already waits for the same frames. */
    r.validationOff = !rawLevels.enabled || receipt->rawLevelsSource() == rawlevels::SourceValidationOff;
    if( r.validationOff ) return r;
    r.framesNotRead = !mayReadFirst;
    if( r.framesNotRead ) return r;

    rawlevels::Input input = rawlevels::inputForClip( mlvObject );
    /* The RAW levels step just ran: a pair it measured is better than the header's. */
    if( receipt->rawLevelsSource() == rawlevels::SourceAuto && receipt->rawBlack() >= 0 && receipt->rawWhite() > 0 )
    {
        input.headerBlack = static_cast<int>( std::lround( receipt->rawBlack() / 10.0 ) );
        input.headerWhite = receipt->rawWhite();
    }

    r.asked = true;
    r.result = checkFrames( input, reader ? reader : rawlevels::defaultReader( mlvObject ), clock );
    if( r.result.decision == Decision::Found )
    {
        receipt->setDualIso( DISO_20BIT );
        receipt->setDualIsoForced( DISO_FORCED );
        receipt->setDualIsoAutoCorrected( 0 );
        receipt->setDualIsoPattern( 0 );
        receipt->setDualIsoEvCorrection( 1 );
        receipt->setDualIsoBlackDelta( -1 );
        receipt->setDualIsoPixelCheck( Found );
    }
    else if( r.result.decision == Decision::NotFound ) receipt->setDualIsoPixelCheck( Decided );
    r.checkAfter = receipt->dualIsoPixelCheck();
    return r;
}

int savedPatternToStartWith( int check, int forced, int autoCorrected, int receiptPattern )
{
    if( check == Found && forced == DISO_FORCED ) return dualIsoCorePatternFromUiIndex( receiptPattern );
    const bool kept = check == Found || ( forced == DISO_FORCED && autoCorrected );
    return kept && receiptPattern == 5 ? 5 : 0;
}

ForcedMatch forcedMatchOf( ReceiptSettings &r )
{
    ForcedMatch match;
    match.pattern = r.dualIsoAutoCorrected() ? dualIsoCorePatternFromUiIndex( r.dualIsoPattern() )
                  : savedPatternToStartWith( r.dualIsoPixelCheck(), r.dualIsoForced(), r.dualIsoAutoCorrected(), r.dualIsoPattern() );
    const int ev = r.dualIsoEvCorrection();
    const int black = r.dualIsoBlackDelta();
    const bool usable = ( ev == 1 || ( ev >= -1200 && ev <= -100 ) ) && black >= -1 && black <= 100;
    if( !r.dualIsoAutoCorrected() && !usable ) return match;
    match.evSlider = ev;
    match.blackDelta = black;
    return match;
}

bool holdsOwnMatch( ReceiptSettings &r )
{
    return r.dualIsoPixelCheck() == Found && r.dualIsoForced() == DISO_FORCED;
}

void keepHeldMatch( ReceiptSettings *receipt, ReceiptSettings &before )
{
    if( !receipt || !holdsOwnMatch( before ) ) return;
    receipt->setDualIsoPattern( before.dualIsoPattern() );
    receipt->setDualIsoEvCorrection( before.dualIsoEvCorrection() );
    receipt->setDualIsoBlackDelta( before.dualIsoBlackDelta() );
}

bool holdMatchEdit( ReceiptSettings *receipt, MatchEdit edit, int value, const ForcedMatch &shown )
{
    if( !receipt || !holdsOwnMatch( *receipt ) ) return false;
    const bool again = edit == MatchEdit::Pattern || edit == MatchEdit::MatchAgain;
    if( edit == MatchEdit::Pattern ) receipt->setDualIsoPattern( value );
    receipt->setDualIsoEvCorrection( again ? 1 : edit == MatchEdit::Ev ? value : shown.evSlider );
    receipt->setDualIsoBlackDelta( again ? -1 : edit == MatchEdit::BlackDelta ? value : shown.blackDelta );
    receipt->setDualIsoAutoCorrected( 1 );   /* so that a chosen EV 0 is one: see forcedMatchOf */
    return true;
}

ForcedMatch matchOfDecoder( double evCorrection, int blackDelta )
{
    ForcedMatch match;
    if( evCorrection != 1.0 ) match.evSlider = look_assist_lifecycle::dualIsoEvSliderValueFromCore( evCorrection, -1200, 0 );
    match.blackDelta = blackDelta;
    return match;
}

int checkAfterUserChoice( int check )
{
    return check == Found ? Found : Decided;
}

int checkAfterPaste( int targetCheck, int sourceCheck )
{
    return checkAfterUserChoice( targetCheck == Found ? targetCheck : sourceCheck );
}

void keepFindAfterPaste( ReceiptSettings *target, int sourceCheck )
{
    if( !target || target->dualIsoPixelCheck() != Found ) return;
    if( sourceCheck != Found && target->dualIsoPattern() != 5 ) target->setDualIsoPattern( 0 );
    if( target->dualIsoForced() == DISO_FORCED ) return;
    target->setDualIsoForced( DISO_FORCED );
    target->setDualIsoAutoCorrected( 0 );
    target->setDualIsoPattern( target->dualIsoPattern() == 5 ? 5 : 0 );
    target->setDualIsoEvCorrection( 1 );
    target->setDualIsoBlackDelta( -1 );
    target->setDualIsoWhite( 0 );
    target->setDualIsoBlack( 0 );
}

bool thumbnailStillFits( ReceiptSettings &started, ReceiptSettings &made, ReceiptSettings &now, bool validationOn )
{
    if( made.dualIsoPixelCheck() == Found && now.dualIsoPixelCheck() != Found )
    {
        const bool sameLevels = started.rawLevelsSource() == now.rawLevelsSource() && started.rawBlack() == now.rawBlack()
                             && started.rawWhite() == now.rawWhite();
        if( !now.wasNeverLoaded() || !validationOn || !sameLevels ) return false;
    }
    return ( started.dualIsoPixelCheck() == now.dualIsoPixelCheck() && sameDualIsoPicture( started, now ) )
        || sameDualIsoPicture( made, now );
}

void clearForDefaultReceipt( ReceiptSettings *receipt )
{
    if( !receipt ) return;
    if( receipt->dualIsoPixelCheck() == Found && receipt->dualIso() == DISO_20BIT )
    {
        ReceiptSettings fresh;
        receipt->setDualIso( fresh.dualIso() );
        receipt->setDualIsoForced( fresh.dualIsoForced() );
        receipt->setDualIsoAutoCorrected( fresh.dualIsoAutoCorrected() );
        receipt->setDualIsoPattern( fresh.dualIsoPattern() );
        receipt->setDualIsoEvCorrection( fresh.dualIsoEvCorrection() );
        receipt->setDualIsoBlackDelta( fresh.dualIsoBlackDelta() );
    }
    receipt->setDualIsoPixelCheck( NotAsked );
}

QString formatFields( const Resolution &resolution )
{
    if( resolution.validationOff || resolution.framesNotRead )
        return QStringLiteral( "decision=skipped check=%1->%2 reason=%3" )
            .arg( resolution.checkBefore )
            .arg( resolution.checkAfter )
            .arg( resolution.validationOff ? QStringLiteral( "raw_levels_validation_off" ) : QStringLiteral( "frames_not_read_yet" ) );
    QStringList answers;
    for( const llrpDualIsoPixelAnswer_t answer : resolution.result.answers ) answers << QString::fromLatin1( answerName( answer ) );
    QString fields = QStringLiteral( "decision=%1 frames=%2/%3 answers=%4 check=%5->%6 ms=%7" )
        .arg( QString::fromLatin1( decisionName( resolution.result.decision ) ) )
        .arg( resolution.result.answers.size() )
        .arg( resolution.result.framesRequested )
        .arg( answers.isEmpty() ? QStringLiteral( "none" ) : answers.join( QLatin1Char( ',' ) ) )
        .arg( resolution.checkBefore )
        .arg( resolution.checkAfter )
        .arg( std::floor( resolution.result.ms * 10.0 ) / 10.0, 0, 'f', 1 );   /* never rounded up to the budget */
    if( !resolution.result.reason.isEmpty() ) fields += QStringLiteral( " reason=%1" ).arg( resolution.result.reason );
    return fields;
}

}
