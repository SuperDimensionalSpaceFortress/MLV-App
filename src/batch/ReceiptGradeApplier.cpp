#include "ReceiptGradeApplier.h"

#include "ReceiptApplier.h"
#include "ReceiptGradeMapping.h"
#include "CdngSequenceExport.h"
#include "../../platform/qt/ReceiptSettings.h"

#include <QColor>
#include <QFileInfo>
#include <QVector>

#include <cstdlib>
#include <vector>

/* Curves::setConfiguration / HueVsDiagram::setConfiguration, without the widget: the string holds up to
 * maxLines lines, each "x;y;x;y;..." and lines separated by '?'. An empty string, or one that runs out
 * before maxLines, leaves the remaining lines out. applyGrade decides which texts are usable before it applies one. */
QList<QVector<float>> ReceiptGradeApplier::parseCurveConfiguration(const QString &configIn, int maxLines)
{
    QList<QVector<float>> lines;
    QString config = configIn;
    /* One value: up to the next ';' (consumed), or, when no ';' comes before the next '?' or the end, the rest up
     * to that '?' (kept, it ends the line). Every call consumes at least one character or reaches the '?', so a
     * curve without a trailing ';' ("0;0;1;1") parses instead of looping forever. */
    auto takeValue = [&config]() {
        const int sep = config.indexOf( QLatin1Char(';') );
        const int mark = config.indexOf( QLatin1Char('?') );
        if( sep < 0 || ( mark >= 0 && mark < sep ) )
        {
            const int end = mark < 0 ? config.size() : mark;
            const QString value = config.left( end );
            config.remove( 0, end );
            return value;
        }
        const QString value = config.left( sep );
        config.remove( 0, sep + 1 );
        return value;
    };
    for( int i = 0; i < maxLines; i++ )
    {
        if( config.size() <= 0 ) break;
        QVector<float> line;
        while( config.size() > 0 && !config.startsWith( QLatin1Char('?') ) )
        {
            const float valueX = takeValue().toFloat();
            const float valueY = takeValue().toFloat();
            line.append( valueX );
            line.append( valueY );
        }
        config.remove( 0, 1 ); /* the '?' */
        lines.append( line );
    }
    return lines;
}

static void splitPoints( const QVector<float> &line, std::vector<float> *xs, std::vector<float> *ys )
{
    xs->clear();
    ys->clear();
    for( int i = 0; i + 1 < line.size(); i += 2 )
    {
        xs->push_back( line.at( i ) );
        ys->push_back( line.at( i + 1 ) );
    }
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 11c87cea A2): spline1dccc (spline_helper.cpp) moves an x that does not
 * grow to the previous x + 0.000001 in float, which is lost at a large x, and tk::spline::set_points then asserts
 * strictly growing x. True when the engine's spline takes this line: fewer than two points (the engine resets the
 * curve without a spline), or finite points whose x, after that same move, strictly grow. */
static bool splineTakesLine( const std::vector<float> &xsIn, const std::vector<float> &ys )
{
    if( xsIn.size() < 2 ) return true;
    for( float y : ys ) if( !std::isfinite( y ) ) return false;
    std::vector<float> xs = xsIn;
    for( float x : xs ) if( !std::isfinite( x ) ) return false;
    float last = xs[0];
    for( size_t i = 1; i < xs.size(); i++ )
    {
        if( last >= xs[i] ) xs[i] = last + 0.000001;
        last = xs[i];
    }
    for( size_t i = 0; i + 1 < xs.size(); i++ )
        if( !( (double)xs[i] < (double)xs[i + 1] ) ) return false;
    return true;
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a423ff7f A4): a channel with fewer than two points goes to the native
 * setter too, which resets it (identity gradation, unused hue curve), as Curves / HueVsDiagram do when they clear the
 * line and paint it. Skipping it kept whatever curve a processing object graded before still had. The native setters
 * read no point when num < 2; the pointers still name real storage. False: the engine kept the table it had. */
static bool setGradationChannel( processingObject_t *processing, std::vector<float> &xs, std::vector<float> &ys,
                                 uint8_t channel )
{
    float none = 0.0f;
    return processingSetGCurve( processing, static_cast<int>( xs.size() ), xs.empty() ? &none : xs.data(),
                                ys.empty() ? &none : ys.data(), channel ) == 0;
}

/* CURVE-DEFAULT-POST-MERGE-FAULTS-1: the engine keeps its table when an install fails (no memory), so the picture would
 * not have the grade of the receipt. Each such channel is the typed refusal gradation-curve-install-failed:<channel>. */
static void applyGradationCurve( processingObject_t *processing, const QString &config, QStringList *unsupported )
{
    /* Curves.cpp: white, red, green, blue -> LINENR_W 0, LINENR_R 1, LINENR_G 2, LINENR_B 3. */
    const QList<QVector<float>> lines = ReceiptGradeApplier::parseCurveConfiguration( config, 4 );
    std::vector<float> xs, ys;
    for( int channel = 0; channel < lines.size(); channel++ )
    {
        splitPoints( lines.at( channel ), &xs, &ys );
        if( !setGradationChannel( processing, xs, ys, static_cast<uint8_t>( channel ) ) )
            *unsupported << QStringLiteral("gradation-curve-install-failed:%1").arg( channel );
    }
}

static void applyHueVsCurve( processingObject_t *processing, const QString &config, uint8_t channel )
{
    /* HueVsDiagram.cpp: HueVsHue 0, HueVsSaturation 1, HueVsLuminance 2, LuminanceVsSaturation 3.
     * Only a text that ReceiptSettings::usableHueCurve took reaches here, so the line has two points or more, as in
     * the widget. The flat default goes without points: the same table, and the engine resets the channel (r2,
     * adversary a423ff7f A4) without an allocation that could fail and keep an earlier curve. Its points decide, not
     * its text: "0.0;0.0;1.0;0.0;" is the flat default too. The default text itself is not even read, because reading
     * asks for memory. */
    std::vector<float> xs, ys;
    if( config != ReceiptSettings::defaultHueCurve() )
    {
        const QList<QVector<float>> lines = ReceiptGradeApplier::parseCurveConfiguration( config, 1 );
        if( !lines.isEmpty() ) splitPoints( lines.first(), &xs, &ys );
    }
    if( xs.size() == 2 && xs[0] == 0.0f && ys[0] == 0.0f && xs[1] == 1.0f && ys[1] == 0.0f )
    {
        xs.clear();
        ys.clear();
    }
    float none = 0.0f;
    processingSetHueVsCurves( processing, static_cast<int>( xs.size() ), xs.empty() ? &none : xs.data(),
                              ys.empty() ? &none : ys.data(), channel );
}

static QByteArray localPathBytes( const QString &path )
{
#ifdef Q_OS_UNIX
    return path.toUtf8();
#else
    return path.toLatin1();
#endif
}

/* INAPP-BATCH-SPLIT-A-ENGINE-1 r3 (sol r1 B2): true when raw_processing.c's compile_ternary hands te_compile a real
 * string for these bytes (read up to the first NUL, as strlen does). It returns the sentinel (char*)1 when the '?',
 * ':' and '<'/'>' counts differ, or when its one ternary has no digit from the last comparison operator to the next
 * '?'; processingSetTransferFunction checks only for NULL, so te_compile would dereference address 1. Two or more
 * ternaries give NULL, which the native refuses itself; they are refused here too. Sibling: the split value is
 * printed with %lf into a buffer of 100 + strlen bytes, so a value such as 1e300 (300 digits) would write past it;
 * a split value of 1e30 or more is refused. */
static bool nativeTernaryTakes( const QByteArray &bytes )
{
    const char *f = bytes.constData();
    const int n = static_cast<int>( qstrlen( f ) );
    int questions = 0, colons = 0, comparisons = 0, lastComparison = -1;
    for( int i = 0; i < n; ++i )
    {
        if( f[i] == '?' ) ++questions;
        else if( f[i] == ':' ) ++colons;
        else if( f[i] == '<' || f[i] == '>' ) { ++comparisons; lastComparison = i; }
    }
    if( questions != colons || comparisons != colons || questions > 1 ) return false;
    if( questions == 0 ) return true;
    for( int i = lastComparison; i < n && f[i] != '?'; ++i )
        if( f[i] >= '0' && f[i] <= '9' )
        {
            const double split = atof( f + i ); /* the native reads it the same way; never negative here */
            return split < 1e30;
        }
    return false;
}

/* r3 (sol r1 B2): the receipt's transfer function reaches the native parser only when the ternary rewrite takes it;
 * otherwise, and when the native parser refuses it, it is the typed refusal transfer-function-invalid:<text> and the
 * engine keeps the function it had. r4: a class member (it was file-static) so the differential test can take this
 * exact step per expression instead of a whole grade per expression; applyGrade still calls it, unchanged. */
void ReceiptGradeApplier::applyTransferFunction( processingObject_t *processing, const QString &text, ReceiptGradeResult *result )
{
    /* r5 (fable r4 hardening, RECEIPT-GRADE-APPLY-TRANSFER-FUNCTION-NULL-GUARD-1): the public step guards its own
     * inputs, as applyGrade guards before it. No result: nothing is applied (a refusal would have nowhere to go). No
     * engine: the typed refusal. An empty text is no function: the engine keeps the one it had, as in applyGrade. */
    if( !result ) return;
    if( !processing )
    {
        result->unsupported << QStringLiteral("transfer-function-invalid:%1").arg( text );
        return;
    }
    if( text.isEmpty() ) return;
    /* r6 (adversary r5 b77ee82b pass-2 A1b): the GUI's transfer field is one line, and the GRADE record that reports the
     * applied text is one line; the native parser would take a line break as white space, so the text is refused */
    if( text.contains( QLatin1Char('\n') ) || text.contains( QLatin1Char('\r') ) )
    {
        result->unsupported << QStringLiteral("transfer-function-invalid:%1").arg( text );
        return;
    }
    QByteArray tf = localPathBytes( text );
    if( !nativeTernaryTakes( tf ) || processingSetTransferFunction( processing, tf.data() ) != 0 )
        result->unsupported << QStringLiteral("transfer-function-invalid:%1").arg( text );
}

void ReceiptGradeApplier::applyDebayer(ReceiptSettings *receipt, mlvObject_t *mlvObject)
{
    switch( receipt->debayer() )
    {
        case ReceiptSettings::None:     setMlvUseNoneDebayer( mlvObject );      break;
        case ReceiptSettings::Simple:   setMlvUseSimpleDebayer( mlvObject );    break;
        case ReceiptSettings::Bilinear: setMlvDontAlwaysUseAmaze( mlvObject );  break;
        case ReceiptSettings::LMMSE:    setMlvUseLmmseDebayer( mlvObject );     break;
        case ReceiptSettings::IGV:      setMlvUseIgvDebayer( mlvObject );       break;
        case ReceiptSettings::AMaZE:    setMlvAlwaysUseAmaze( mlvObject );      break;
        case ReceiptSettings::AHD:      setMlvUseAhdDebayer( mlvObject );       break;
        case ReceiptSettings::RCD:      setMlvUseRcdDebayer( mlvObject );       break;
        case ReceiptSettings::DCB:      setMlvUseDcbDebayer( mlvObject );       break;
        default:                                                                break;
    }
}

static void refuseOutside( QStringList *refusals, const char *field, int value, int firstValid, int lastValid )
{
    if( value < firstValid || value > lastValid )
        *refusals << QStringLiteral("%1-out-of-range:%2").arg( QLatin1String( field ) ).arg( value );
}

QStringList ReceiptGradeApplier::receiptIndexRefusals(ReceiptSettings *receipt)
{
    using namespace receipt_grade;
    QStringList refusals;
    if( !receipt ) return refusals;
    /* receipt profile p selects default_image_profiles[p - 1]; 0 keeps the engine's profile */
    if( receipt->profile() != 0 )
        refuseOutside( &refusals, "profile", receipt->profile(), 1, processingGetImageProfileCount() );
    if( receipt->gamut() != -1 )
        refuseOutside( &refusals, "gamut", receipt->gamut(), 0, processingGetGamutCount() - 1 );
    /* tonemap_function is an id, not a table index (tonemap_functions[] is not read); the ids are the TONEMAP_ set */
    if( receipt->tonemap() != -1 )
        refuseOutside( &refusals, "tonemap", receipt->tonemap(), TONEMAP_None, TONEMAP_PanasonicVLog );
    /* filter.c picks its network from these ids and leaves it unset for any other one */
    refuseOutside( &refusals, "filter", receipt->filterIndex(), FILTER_FILM_FJ, FILTER_CINE3 );
    refuseOutside( &refusals, "denoiser-window", receipt->denoiserWindow(),
                   denoiserWindowFromComboIndex( 0 ), denoiserWindowFromComboIndex( kDenoiserWindowComboEntries - 1 ) );
    refuseOutside( &refusals, "debayer", receipt->debayer(), ReceiptSettings::None, ReceiptSettings::DCB );
    if( receipt->camMatrixUsed() != -1 )
        refuseOutside( &refusals, "cam-matrix", receipt->camMatrixUsed(), 0, kCamMatrixComboEntries - 1 );
    return refusals;
}

ReceiptGradeResult ReceiptGradeApplier::applyGrade(ReceiptSettings *receipt,
                                                   mlvObject_t *mlvObject,
                                                   processingObject_t *processing)
{
    using namespace receipt_grade;
    ReceiptGradeResult result;
    if( !receipt || !mlvObject || !processing ) return result;
    /* sol r3 A7: headless Look Assist may have rewritten grade fields since applyToMlv clamped them */
    ReceiptApplier::clampToGuiRanges( receipt );

    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (sol r8b A4): a receipt index outside its native table is refused here and
     * never reaches the engine, which keeps the value it had (no clamp, no out-of-bounds read). */
    const QStringList indexRefusals = receiptIndexRefusals( receipt );
    result.unsupported << indexRefusals;
    auto indexOk = [&indexRefusals]( const char *field ) {
        const QString prefix = QStringLiteral("%1-out-of-range:").arg( QLatin1String( field ) );
        for( const QString &token : indexRefusals ) if( token.startsWith( prefix ) ) return false;
        return true; };

    /* ---- setSliders order: exposure, contrast, pivot ---- */
    processingSetExposureStops( processing, exposureStops( receipt->exposure() ) );
    processingSetSimpleContrast( processing, contrast( receipt->contrast() ) );
    processingSetPivot( processing, pivot( receipt->pivot() ) );

    /* ---- White balance: -1 = first load, read the clip's as-shot balance (setWhiteBalanceFromMlv) ---- */
    if( receipt->temperature() == -1 )
    {
        int temperature = 6000;
        int tintValue = 0;
        ReceiptApplier::asShotWhiteBalanceControls( mlvObject, &temperature, &tintValue );
        /* setWhiteBalanceFromMlv writes the as-shot balance into the receipt unclamped, and setSliders hands
         * that value to the temperature and tint handlers (sol r4b A1) */
        receipt->setTemperature( temperature );
        receipt->setTint( tintValue );
    }
    if( receipt->camMatrixUsed() == -1 )
    {
        receipt->setCamMatrixUsed( isMcrawLoaded( mlvObject ) ? 0 : 1 );
    }
    if( indexOk( "cam-matrix" ) )
    {
        switch( receipt->camMatrixUsed() )
        {
            case 0:  processingDontUseCamMatrix( processing );  break;
            case 2:  processingUseCamMatrixDanne( processing ); break;
            default: processingUseCamMatrix( processing );      break;
        }
    }
    processingSetWhiteBalanceKelvin( processing, receipt->temperature() );
    processingSetWhiteBalanceTint( processing, tint( receipt->tint() ) );

    processingSetClarity( processing, clarity( receipt->clarity() ) );
    processingSetVibrance( processing, vibrance( receipt->vibrance() ) );
    processingSetSaturation( processing, saturation( receipt->saturation() ) );

    processingSetDCFactor( processing, dcFactor( receipt->ds() ) );
    processingSetDCRange( processing, dcRange( receipt->dr() ) );
    processingSetLCFactor( processing, lcFactor( receipt->ls() ) );
    processingSetLCRange( processing, lcRange( receipt->lr() ) );
    processingSetLightening( processing, lightening( receipt->lightening() ) );
    processingSetShadows( processing, shadows( receipt->shadows() ) );
    processingSetHighlights( processing, highlights( receipt->highlights() ) );

    /* ---- Curves ---- */
    /* sol r4b A3: a text that runs out before the fourth line is broken. The widget shows the default curve for it,
     * which is not the user's grade; report it. An empty text is the default curve already (setGradationCurve). */
    const QList<QVector<float>> gradationLines = ReceiptGradeApplier::parseCurveConfiguration( receipt->gradationCurve(), 4 );
    if( gradationLines.size() < 4 )
        result.unsupported << QStringLiteral("gradation-curve-incomplete");
    else
    {
        /* adversary 11c87cea A2: a line the spline cannot take is refused before any line reaches the engine */
        QStringList invalid;
        std::vector<float> xs, ys;
        for( int channel = 0; channel < gradationLines.size(); channel++ )
        {
            splitPoints( gradationLines.at( channel ), &xs, &ys );
            if( !ReceiptSettings::validGradationChannel( receipt->gradationCurve().section( QLatin1Char('?'), channel, channel ) )
             || !splineTakesLine( xs, ys ) ) invalid << QStringLiteral("gradation-curve-invalid:%1").arg( channel );
        }
        // Parsing stops after four channels. Reject trailing data just as the
        // widget does, without losing a more specific invalid-channel reason.
        QString curve = receipt->gradationCurve();
        if( invalid.isEmpty() && !ReceiptSettings::normalizeGradation( curve ) )
            invalid << QStringLiteral("gradation-curve-invalid:structure");
        if( invalid.isEmpty() ) applyGradationCurve( processing, receipt->gradationCurve(), &result.unsupported );
        else result.unsupported << invalid;
    }
    /* CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: the same check as HueVsDiagram::setConfiguration. The widget shows the
     * default curve for a broken text; that is not the user's grade, so the batch refuses it and sends nothing. */
    {
        QString hueCurves[4] = { receipt->hueVsHue(), receipt->hueVsSaturation(),
                                 receipt->hueVsLuminance(), receipt->lumaVsSaturation() };
        for( int channel = 0; channel < 4; channel++ )
        {
            if( ReceiptSettings::usableHueCurve( hueCurves[channel] ) )
                applyHueVsCurve( processing, hueCurves[channel], static_cast<uint8_t>( channel ) );
            else
                result.unsupported << QStringLiteral("hue-curve-invalid:%1").arg( channel );
        }
    }

    /* ---- Linear gradient (enable, exposure, contrast, then the mask from start/angle/length) ---- */
    /* INAPP-BATCH-SPLIT-A-ENGINE-1 r1 (adversary 8f704e5d A3): setMlvProcessing frees a mask it cannot size for
     * the clip, leaves it NULL and switches its stage off (video_mlv.c). The grade keeps that state: it never
     * builds into a NULL mask or switches the stage back on, and a receipt that needs the stage is refused. */
    const bool gradientMask = processing->gradient_mask != nullptr;
    if( gradientMask ) processingSetGradientEnable( processing, receipt->isGradientEnabled() );
    else
    {
        processingSetGradientEnable( processing, 0 );
        if( receipt->isGradientEnabled() ) result.unsupported << QStringLiteral("gradient-mask-unavailable");
    }
    processingSetGradientExposure( processing, exposureGradientStops( receipt->gradientExposure() ) );
    processingSetSimpleContrastGradient( processing, contrastGradient( receipt->gradientContrast() ) );
    if( gradientMask )
    {
        /* sol r4b A2: the start point goes through spinBoxGradientX/Y, whose range is -1000 to the clip's
         * width/height + 1000 (MainWindow.ui minimum, setMaximum when a clip opens) */
        receipt->setGradientStartX( qBound( -1000, receipt->gradientStartX(), (int)getMlvWidth( mlvObject ) + 1000 ) );
        receipt->setGradientStartY( qBound( -1000, receipt->gradientStartY(), (int)getMlvHeight( mlvObject ) + 1000 ) );
        double endX = 0.0, endY = 0.0;
        gradientEndPoint( receipt->gradientStartX(), receipt->gradientStartY(),
                          receipt->gradientAngle(), receipt->gradientLength(), &endX, &endY );
        processingSetGradientMask( processing,
                                   getMlvWidth( mlvObject ), getMlvHeight( mlvObject ),
                                   (float)endX, (float)endY,
                                   (float)receipt->gradientStartX(), (float)receipt->gradientStartY() );
    }

    /* ---- Detail ---- */
    processingSetSharpening( processing, sharpening( receipt->sharpen() ) );
    processingSetSharpenMasking( processing, receipt->shMasking() );
    processingSetChromaBlurRadius( processing, receipt->chromaBlur() );

    if( receipt->isHighlightReconstruction() ) processingEnableHighlightReconstruction( processing );
    else processingDisableHighlightReconstruction( processing );
    if( receipt->isChromaSeparation() ) processingEnableChromaSeparation( processing );
    else processingDisableChromaSeparation( processing );

    /* ---- Profile chain: profile (0 = keep), then tonemap / gamut / transfer function / gamma overrides ---- */
    if( receipt->profile() != 0 && indexOk( "profile" ) )
    {
        processingSetImageProfile( processing, receipt->profile() - 1 );
    }
    if( receipt->tonemap() != -1 && indexOk( "tonemap" ) )
        processingSetTonemappingFunction( processing, receipt->tonemap() );
    if( receipt->gamut() != -1 && indexOk( "gamut" ) ) processingSetGamut( processing, receipt->gamut() );
    if( !receipt->transferFunction().isEmpty() )
        applyTransferFunction( processing, receipt->transferFunction(), &result );
    processingSetGamma( processing, gamma( receipt->gamma() ) );
    {
        /* The gamma handler writes the engine's transfer function back into the line edit, whose handler
         * sets it again: reproduce the round trip so the resulting string is the same.
         * r3 (sol r1 B2, sibling :332): the same guard, so no string ever reaches the native parser unchecked.
         * r6 (adversary r6 05079e0a A1): QLineEdit emits textChanged only when its text CHANGES, so the line edit's
         * handler (which resets gamma to 1, raw_processing.c processingSetTransferFunction) runs only then. The line
         * edit holds the receipt's text when it has one (setSliders sets it just before the gamma slider), else the
         * engine's function: the round trip runs only where the engine's function differs from it, i.e. where the
         * receipt's text was refused (and the receipt is refused with it). */
        QByteArray tf = QByteArray( processingGetTransferFunction( processing ) );
        const QString lineEdit = receipt->transferFunction().isEmpty() ? QString::fromUtf8( tf ) : receipt->transferFunction();
        if( QString::fromUtf8( tf ) != lineEdit && nativeTernaryTakes( tf ) ) processingSetTransferFunction( processing, tf.data() );
    }

    if( receipt->allowCreativeAdjustments() ) processingAllowCreativeAdjustments( processing );
    else processingDontAllowCreativeAdjustments( processing );
    /* The EXR checkbox is inverted in the GUI handler: checked = EXR mode OFF. */
    ReceiptApplier::applyReceiptExrMode( receipt->exrMode(), processing );
    if( receipt->agx() ) processingEnableAgX( processing );
    else processingDisableAgX( processing );

    /* ---- Denoise and grain ---- */
    processingSetDenoiserStrength( processing, receipt->denoiserStrength() );
    if( indexOk( "denoiser-window" ) )
        processingSetDenoiserWindow( processing, denoiserWindowFromComboIndex( receipt->denoiserWindow() - 2 ) );
    processingSetRbfDenoiserLuma( processing, receipt->rbfDenoiserLuma() );
    processingSetRbfDenoiserChroma( processing, receipt->rbfDenoiserChroma() );
    processingSetRbfDenoiserRange( processing, receipt->rbfDenoiserRange() );
    processingSetGrainStrength( processing, receipt->grainStrength() );
    processingSetGrainLumaWeight( processing, receipt->grainLumaWeight() );

    /* ---- Toning (hue slider 0..255 through HSL, as on_horizontalSliderTone_valueChanged) ---- */
    {
        QColor color;
        color.setHslF( receipt->tone() / 255.0, 1.0, 0.5 );
        processingSetToning( processing, color.red(), color.green(), color.blue(), receipt->toningStrength() );
    }

    /* ---- LUT ---- */
    if( receipt->lutEnabled() ) processingEnableLut( processing );
    else processingDisableLut( processing );
    {
        const QString lutName = receipt->lutName();
        if( QFileInfo( lutName ).exists() && lutName.endsWith( QStringLiteral(".cube"), Qt::CaseInsensitive ) )
        {
            QByteArray lutBytes = localPathBytes( lutName );
            char errorMessage[256] = { 0 };
            /* INAPP-BATCH-SPLIT-A-ENGINE-1 r2 (adversary a423ff7f A3): start from no table, so a file the reader
             * comes back from without a size line can never leave an earlier LUT in place; and a load that ends
             * without a table apply_lut can use (dimension below 2, no cube) is as unloadable as a load error,
             * never an enabled stage that apply_lut silently skips. */
            unload_lut( processing->lut );
            const int loaded = load_lut( processing->lut, lutBytes.data(), errorMessage );
            if( loaded >= 0 && ( processing->lut->dimension < 2 || !processing->lut->cube ) )
                qstrncpy( errorMessage, "No LUT table.", sizeof( errorMessage ) );
            if( loaded < 0 || processing->lut->dimension < 2 || !processing->lut->cube )
            {
                unload_lut( processing->lut );
                result.warnings << QStringLiteral("LUT failed to load: %1 (%2)").arg( lutName, QString( errorMessage ) );
                if( receipt->lutEnabled() ) result.unsupported << QStringLiteral("lut-unloadable:%1").arg( lutName );
            }
        }
        else
        {
            unload_lut( processing->lut );
            /* r2 (adversary f832fae2 A1): an enabled stage with NO file name is refused too. The GUI unloads and draws
             * without a table (MainWindow's LUT name handler), but the receipt asks for a LUT stage nobody can
             * honour, so the export refuses it like a missing file instead of silently skipping the stage. */
            if( receipt->lutEnabled() )
            {
                result.warnings << QStringLiteral("LUT file not found: %1").arg( lutName.isEmpty() ? QStringLiteral("(no file name)") : lutName );
                result.unsupported << QStringLiteral("lut-missing:%1").arg( lutName );
            }
        }
    }
    processingSetLutStrength( processing, receipt->lutStrength() );

    /* ---- Film filter ---- */
    if( receipt->filterEnabled() ) processingEnableFilters( processing );
    else processingDisableFilters( processing );
    if( indexOk( "filter" ) ) filterObjectSetFilter( processing->filter, receipt->filterIndex() );
    filterObjectSetFilterStrength( processing->filter, filterStrength( receipt->filterStrength() ) );

    /* ---- Vignette (mask drawn with the GUI's stretch pair) ---- */
    {
        /* The effective stretch the runners export with (first-load de-squeeze included), which is what
         * setSliders puts in the stretch combos the vignette handler reads. */
        double stretchX = 1.0, stretchY = 1.0;
        CdngSequenceExport::effectiveStretchFactors( receipt->stretchFactorX(), receipt->stretchFactorY(),
                                                     getMlvAspectRatio( mlvObject ), &stretchX, &stretchY );
        /* sol r7b A1: a pair the GUI's combos cannot show is drawn there with another stretch (any other X as
         * 2.0, any other Y as the 1/3 squeeze), so the headless picture would differ: refuse, never approximate. */
        double guiX = 0.0, guiY = 0.0;
        guiStretchPair( receipt->stretchFactorX(), receipt->stretchFactorY(), getMlvAspectRatio( mlvObject ),
                        &guiX, &guiY );
        if( !stretchMapsExactly( stretchX, stretchY ) || stretchX != guiX || stretchY != guiY )
        {
            result.warnings << QStringLiteral("stretch %1 x %2 is not a stretch the GUI can show").arg( stretchX ).arg( stretchY );
            result.unsupported << QStringLiteral("stretch-unmappable:x=%1,y=%2").arg( stretchX ).arg( stretchY );
        }
        /* MainWindow::getHorizontalStretchFactor(false) draws the vignette with 1.0 instead of a 3.0 factor when
         * MLVAPP_EXPERIMENTAL_DUALISO_SKIP_STRETCH_X3 is set; the headless engine does not follow that switch. */
        else if( vignetteStretchX( stretchX, stretchY ) == 3.0
              && qEnvironmentVariableIsSet( "MLVAPP_EXPERIMENTAL_DUALISO_SKIP_STRETCH_X3" )
              && qEnvironmentVariable( "MLVAPP_EXPERIMENTAL_DUALISO_SKIP_STRETCH_X3" ).trimmed() != QStringLiteral("0") )
        {
            result.unsupported << QStringLiteral("stretch-dualiso-skip-x3");
        }
        /* adversary 8f704e5d A3: as the gradient above, a NULL vignette mask is never built into and its stage
         * stays off (strength 0); a receipt with a vignette is refused. */
        if( processing->vignette_mask )
        {
            processingSetVignetteStrength( processing, vignetteStrength( receipt->vignetteStrength() ) );
            processingSetVignetteMask( processing,
                                       getMlvWidth( mlvObject ), getMlvHeight( mlvObject ),
                                       vignetteRadius( receipt->vignetteRadius() ),
                                       vignetteShape( receipt->vignetteShape() ),
                                       vignetteStretchX( stretchX, stretchY ),
                                       vignetteStretchY( stretchY ) );
        }
        else
        {
            processingSetVignetteStrength( processing, 0 );
            if( receipt->vignetteStrength() != 0 ) result.unsupported << QStringLiteral("vignette-mask-unavailable");
        }
    }

    /* ---- Chromatic aberration ---- */
    setMlvCaCorrectionRed( mlvObject, caCorrection( receipt->caRed() ) );
    setMlvCaCorrectionBlue( mlvObject, caCorrection( receipt->caBlue() ) );
    processingSetCaDesaturate( processing, receipt->caDesaturate() );
    processingSetCaRadius( processing, receipt->caRadius() );

    /* ---- Stabilisation is an ffmpeg filter pass in the GUI export, not a processing stage ---- */
    if( receipt->vidStabEnabled() ) result.unsupported << QStringLiteral("vidstab");
    /* fable key3 B5: an external dark frame (mode 1) whose file is missing or not a clip cannot be subtracted;
     * ReceiptApplier would turn the stage off silently, so the rendered export refuses it like a missing LUT. */
    if( receipt->darkFrameEnabled() == 1 )
    {
        const QString darkFrame = receipt->darkFrameFileName();
        const QFileInfo darkInfo( darkFrame );
        if( darkFrame.isEmpty() || !darkInfo.exists()
         || darkInfo.suffix().compare( QLatin1String("mlv"), Qt::CaseInsensitive ) != 0 )
        {
            result.warnings << QStringLiteral("dark frame file not found: %1").arg( darkFrame );
            result.unsupported << QStringLiteral("dark-frame-missing:%1").arg( darkFrame );
        }
        /* sol r3 A6: a file that exists can still be refused by the engine (another resolution, a lossless
         * clip, unreadable); ReceiptApplier ran first and left the external frame unloaded, so ask the engine
         * instead of re-checking the file here. */
        else if( !llrpGetDarkFrameExtStatus( mlvObject ) )
        {
            result.warnings << QStringLiteral("dark frame file rejected: %1").arg( darkFrame );
            result.unsupported << QStringLiteral("dark-frame-rejected:%1").arg( darkFrame );
        }
    }
    /* Sibling of A6: an internal dark frame (mode 2) on a clip that carries none is turned off the same way. */
    else if( receipt->darkFrameEnabled() == 2 && !llrpGetDarkFrameIntStatus( mlvObject ) )
    {
        result.warnings << QStringLiteral("clip has no internal dark frame");
        result.unsupported << QStringLiteral("dark-frame-internal-missing");
    }

    resetMlvCache( mlvObject );
    resetMlvCachedFrame( mlvObject );
    return result;
}

bool ReceiptGradeApplier::stretchMapsExactly(double stretchX, double stretchY)
{
    /* The combo entries, compared with == as MainWindow::setSliders compares the receipt values. */
    static const double horizontal[] = { STRETCH_H_100, STRETCH_H_125, STRETCH_H_133, STRETCH_H_150,
                                         STRETCH_H_167, STRETCH_H_175, STRETCH_H_180, STRETCH_H_200 };
    static const double vertical[] = { STRETCH_V_100, STRETCH_V_167, STRETCH_V_300, STRETCH_V_033 };
    bool xOk = false;
    for( double h : horizontal ) if( stretchX == h ) xOk = true;
    bool yOk = false;
    for( double v : vertical ) if( stretchY == v ) yOk = true;
    return xOk && yOk;
}

void ReceiptGradeApplier::guiStretchPair(double receiptStretchX, double receiptStretchY, float clipAspectRatio,
                                         double *stretchX, double *stretchY)
{
    static const double horizontal[] = { STRETCH_H_100, STRETCH_H_125, STRETCH_H_133, STRETCH_H_150,
                                         STRETCH_H_167, STRETCH_H_175, STRETCH_H_180, STRETCH_H_200 };
    static const double vertical[] = { STRETCH_V_100, STRETCH_V_167, STRETCH_V_300, STRETCH_V_033 };
    /* MainWindow::setSliders: the clip's aspect (0 = square) picks the combos for a receipt Y of -1, or for a
     * neutral receipt (mainWindowShouldApplyMlvAspectForNeutralReceiptStretch, transcribed here because its
     * header is a GUI one); otherwise each receipt value is compared with == and anything else is the last
     * entry (2.0, the 1/3 squeeze). */
    const double aspect = clipAspectRatio == 0.0f ? 1.0 : clipAspectRatio;
    const RawAspectStretchSelection selection = rawAspectStretchSelectionForRatio( aspect );
    bool neutral = false;
    if( !( selection.valid && selection.horizontalIndex == 0 && selection.verticalIndex == 0 )
     && ( selection.valid || ( std::isfinite( aspect ) && aspect > 0.0 ) ) )
    {
        neutral = std::isfinite( receiptStretchX ) && std::isfinite( receiptStretchY )
               && std::fabs( receiptStretchX - 1.0 ) <= 0.0001 && std::fabs( receiptStretchY - 1.0 ) <= 0.0001;
    }
    int h = 7, v = 3;
    if( receiptStretchY == -1 || neutral )
    {
        h = selection.valid ? selection.horizontalIndex : 0;
        v = selection.valid ? selection.verticalIndex : 3;
    }
    else
    {
        for( int i = 0; i < 7; ++i ) if( receiptStretchX == horizontal[i] ) { h = i; break; }
        for( int i = 0; i < 3; ++i ) if( receiptStretchY == vertical[i] ) { v = i; break; }
    }
    if( stretchX ) *stretchX = horizontal[h];
    if( stretchY ) *stretchY = vertical[v];
}

QString ReceiptGradeApplier::gradeFingerprint(processingObject_t *p)
{
    if( !p ) return QString();
    return QStringLiteral("[BATCH] GRADE exposure=%1 contrast=%2 pivot=%3 kelvin=%4 tint=%5 clarity=%6"
                          " vibrance=%7 saturation=%8 shadows=%9 highlights=%10 sharpen=%11 camMatrix=%12"
                          " gamut=%13 tonemap=%14 gamma=%15 lut=%16 filter=%17 vignette=%18 exr=%19 agx=%20"
                          " transfer=%21\n")
        .arg( processingGetExposureStops( p ), 0, 'f', 4 )
        .arg( processingGetSimpleContrast( p ), 0, 'f', 4 )
        .arg( processingGetPivot( p ), 0, 'f', 4 )
        .arg( processingGetWhiteBalanceKelvin( p ), 0, 'f', 1 )
        .arg( processingGetWhiteBalanceTint( p ), 0, 'f', 2 )
        .arg( processingGetClarity( p ), 0, 'f', 4 )
        .arg( processingGetVibrance( p ), 0, 'f', 4 )
        .arg( processingGetSaturation( p ), 0, 'f', 4 )
        .arg( p->shadows_highlights.shadows, 0, 'f', 4 )
        .arg( p->shadows_highlights.highlights, 0, 'f', 4 )
        .arg( p->sharpen, 0, 'f', 4 )
        .arg( p->use_cam_matrix )
        .arg( processingGetGamut( p ) )
        .arg( processingGetTonemappingFunction( p ) )
        .arg( processingGetGamma( p ), 0, 'f', 4 )
        .arg( p->lut_on )
        .arg( p->filter_on )
        .arg( p->vignette_strength )
        .arg( p->exr_mode )
        .arg( p->AgX )
        .arg( QString::fromLatin1( processingGetTransferFunction( p ) ) );
}
