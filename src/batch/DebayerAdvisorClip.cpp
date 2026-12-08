#include "DebayerAdvisorClip.h"

#include "../../src/mlv/llrawproc/llrawproc.h"

#include <QFile>
#include <QtGlobal>

#include <memory>

using namespace debayeradvisor;

namespace
{

struct ShippedRules
{
    bool valid = false;
    DebayerAdvisorRules rules;
};

/* Parsed once (a function-local static: thread-safe initialisation). */
const ShippedRules &shippedRules()
{
    static const ShippedRules s_rules = [] {
        ShippedRules out;
        QFile file( QStringLiteral(":/debayer-advisor/DebayerAdvisorRules.json") );
        if( !file.open( QIODevice::ReadOnly ) ) return out;
        QString error;
        out.valid = parseDebayerAdvisorRules( file.readAll(), &out.rules, &error );
        return out;
    }();
    return s_rules;
}

ClipFacts clipFacts( mlvObject_t *mlvObject, int currentDebayer, uint32_t cutIn1, uint32_t cutOut1 )
{
    ClipFacts facts;
    facts.currentDebayer = currentDebayer;
    facts.cutIn1 = cutIn1;
    facts.cutOut1 = cutOut1;
    if( !mlvObject ) return facts;
    /* r4 G1: a CURV clip's samples come back through its linearise table (video_mlv.c), not in RAWI's level domain. */
    facts.curvDomain = mlvObject->linearise_lut != nullptr;
    facts.width = static_cast<int>( getMlvWidth( mlvObject ) );
    facts.height = static_cast<int>( getMlvHeight( mlvObject ) );
    facts.black = static_cast<int>( getMlvBlackLevel( mlvObject ) );
    facts.white = static_cast<int>( getMlvWhiteLevel( mlvObject ) );
    facts.iso = static_cast<int>( getMlvIso( mlvObject ) );
    facts.totalFrames = static_cast<uint32_t>( getMlvFrames( mlvObject ) );
    facts.dualIsoValidity = mlvObject->llrawproc ? llrpGetDualIsoValidity( mlvObject ) : 0;
    return facts;
}

} // namespace

QString debayerAdvisorShippedRulesId()
{
    const ShippedRules &shipped = shippedRules();
    return shipped.valid ? shipped.rules.id : QStringLiteral("invalid");
}

Verdict debayerAdvisorErrorVerdict( int currentDebayer, bool applyRequested, mlvObject_t *mlvObject )
{
    const ClipFacts facts = clipFacts( mlvObject, currentDebayer, 0, 0 );
    return debayerAdvisorStatusVerdict( Status::Error, facts, QStringLiteral("none"), applyRequested );
}

Verdict debayerAdvisorNotReachedVerdict( int currentDebayer, bool applyRequested, mlvObject_t *mlvObject )
{
    const ClipFacts facts = clipFacts( mlvObject, currentDebayer, 0, 0 );
    return debayerAdvisorStatusVerdict( Status::NotReached, facts, QStringLiteral("none"), applyRequested );
}

Verdict adviseClipDebayer( mlvObject_t *mlvObject, int currentDebayer, uint32_t cutIn1, uint32_t cutOut1,
                           bool applyRequested )
{
    static const bool s_disabled = qEnvironmentVariableIntValue( "MLVAPP_NO_DEBAYER_ADVISOR" ) != 0;
    const ClipFacts facts = clipFacts( mlvObject, currentDebayer, cutIn1, cutOut1 );
    if( s_disabled ) return debayerAdvisorStatusVerdict( Status::Disabled, facts, QStringLiteral("none"), applyRequested );
    const ShippedRules &shipped = shippedRules();
    if( !shipped.valid )
        return debayerAdvisorStatusVerdict( Status::RulesInvalid, facts, QStringLiteral("invalid"), applyRequested );
    if( !mlvObject ) return debayerAdvisorStatusVerdict( Status::Geometry, facts, shipped.rules.id, applyRequested );

    const size_t pixels = static_cast<size_t>( facts.width > 0 ? facts.width : 0 )
                        * static_cast<size_t>( facts.height > 0 ? facts.height : 0 );
    const uint32_t totalFrames = facts.totalFrames;
    const FrameProvider provider = [mlvObject, pixels, totalFrames]( uint32_t frameIndex0, std::vector<uint16_t> *frame ) {
        if( !frame || pixels == 0 || frameIndex0 >= totalFrames ) return false;
        frame->assign( pixels, 0 );
        return getMlvRawFrameUint16Uncached( mlvObject, frameIndex0, frame->data() ) == 0;
    };
    /* r13 (sol r7 B2 sibling): any other throw out of the core is status=error built from this clip's facts, so a CURV
     * clip keeps confidence=low reason=curv-domain (the core already does this for std::bad_alloc). */
    try
    {
        return adviseDebayer( facts, provider, shipped.rules, applyRequested );
    }
    catch( ... )
    {
        return debayerAdvisorStatusVerdict( Status::Error, facts, shipped.rules.id, applyRequested );
    }
}
