/*!
 * \file ReceiptSettings.h
 * \author masc4ii
 * \copyright 2017
 * \brief Holds slider settings
 */

#ifndef RECEIPTSETTINGS_H
#define RECEIPTSETTINGS_H

#include <QObject>
#include <QStringList>

class ReceiptSettings
{
public:
    enum DebayerAlgorithm{ None = 0, Simple, Bilinear, LMMSE, IGV, AMaZE, AHD, RCD, DCB };

    ReceiptSettings();
    void setLoaded( void )          {m_neverLoaded = false;}

    void setExposure( int value )   {m_exposure = value;}
    void setContrast( int value )   {m_contrast = value;}
    void setPivot( int value )   {m_pivot = value;}
    void setTemperature( int value ){m_temperature = value;}
    void setTint( int value )       {m_tint = value;}
    void setClarity( int value )    {m_clarity = value;}
    void setVibrance( int value )   {m_vibrance = value;}
    void setSaturation( int value ) {m_saturation = value;}
    void setDr( int value )         {m_dr = value;}
    void setDs( int value )         {m_ds = value;}
    void setLr( int value )         {m_lr = value;}
    void setLs( int value )         {m_ls = value;}
    void setLightening( int value ) {m_lightening = value;}
    void setShadows( int value )    {m_shadows = value;}
    void setHighlights( int value ) {m_highlights = value;}
    static bool validGradationChannel( QString channel )
    {
        if( channel.isEmpty() ) return true;
        if( channel.endsWith( QLatin1Char(';') ) ) channel.chop( 1 );
        const auto tokens = channel.split( QLatin1Char(';') );
        if( tokens.size() % 2 ) return false;
        float last = 0;
        for( int i = 0; i < tokens.size(); ++i )
        {
            bool ok = false;
            float v = tokens.at( i ).toFloat( &ok );
            if( !ok || !qIsFinite( v ) ) return false;
            if( i % 2 == 0 )
            {
                // The spline nudges duplicate x coordinates in float precision.
                if( i && last >= v ) v = last + 0.000001;
                if( i && !( last < v ) ) return false;
                last = v;
            }
        }
        return true;
    }
    static bool normalizeGradation( QString &curve )
    {
        const auto channels = curve.split( QLatin1Char('?') );
        if( channels.size() != 4 && !( channels.size() == 5 && channels.last().isEmpty() ) )
            return false;
        for( const auto &channel : channels )
            if( !validGradationChannel( channel ) ) return false;
        // Older widgets separated the four channels with three question
        // marks. An empty last channel needs its own explicit terminator
        // for the native readers to distinguish it from a truncated curve.
        if( curve.endsWith( QLatin1Char('?') ) && curve.count( QLatin1Char('?') ) == 3 )
            curve.append( QLatin1Char('?') );
        return true;
    }
    // The texts of the default curves. To compare with one takes no second ReceiptSettings and no memory.
    static QLatin1String defaultGradationCurve()
    {
        return QLatin1String( "1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;" );
    }
    static QLatin1String defaultHueCurve() { return QLatin1String( "0;0;1;0;" ); }
    // CURVE-WIDGETS-KEEP-PREVIOUS-CLIP-CURVE-1: the one check of a curve text, for the widgets of the player and for the
    // batch. An empty text is the default curve. False = broken: the text becomes the default curve, so a widget never
    // keeps the curve of another clip, and the batch refuses the receipt.
    static bool usableGradation( QString &curve )
    {
        const bool empty = curve.trimmed().isEmpty();
        if( !empty && normalizeGradation( curve ) ) return true;
        curve = defaultGradationCurve();
        return empty;
    }
    // Only the text before the first '?' counts. Fewer than two points are no curve: the default.
    // Each point is judged alone: the rule that x values grow belongs to the gradation's spline, not to a hue curve.
    // A usable text keeps every character, because the readers take a blank after the last ';' as one more point (0,0).
    static bool usableHueCurve( QString &curve )
    {
        const QString line = curve.section( QLatin1Char('?'), 0, 0 );
        QStringList numbers = line.split( QLatin1Char(';') );
        int points = 0;
        if( numbers.last().trimmed().isEmpty() )   // what follows the last ';', or an empty line
        {
            if( !numbers.last().isEmpty() ) points = 1;
            numbers.removeLast();
        }
        points += numbers.size() / 2;
        bool usable = numbers.size() % 2 == 0;
        for( int i = 0; usable && i < numbers.size(); i += 2 )
            usable = validGradationChannel( numbers.at( i ) + QLatin1Char(';') + numbers.at( i + 1 ) + QLatin1Char(';') );
        curve = usable && points >= 2 ? line : QString( defaultHueCurve() );
        return usable;
    }
    void setGradationCurve( QString curve )
    {
        if( curve.trimmed().isEmpty() ) usableGradation( curve );
        else if( curve.endsWith( QLatin1Char('?') ) && curve.count( QLatin1Char('?') ) == 3 )
            normalizeGradation( curve );
        m_gradationCurve = curve;
    }
    // An empty text is the default curve. A broken one stays as it is, so the batch can refuse it.
    static QString hueCurveOrDefault( const QString &curve )
    {
        return curve.trimmed().isEmpty() ? QString( defaultHueCurve() ) : curve;
    }
    void setHueVsHue( QString curve ){m_hueVsHue = hueCurveOrDefault( curve );}
    void setHueVsSaturation( QString curve ){m_hueVsSat = hueCurveOrDefault( curve );}
    void setHueVsLuminance( QString curve ){m_hueVsLuma = hueCurveOrDefault( curve );}
    void setLumaVsSaturation( QString curve ){m_lumaVsSat = hueCurveOrDefault( curve );}

    void setGradientEnabled( bool on ){m_isGradientEnabled = on;}
    void setGradientExposure( int value ){m_gradientExposure = value;}
    void setGradientContrast( int value ){m_gradientContrast = value;}
    void setGradientStartX( int value ){m_gradientX1 = value;}
    void setGradientStartY( int value ){m_gradientY1 = value;}
    void setGradientLength( int value ){m_gradientLength = value;}
    void setGradientAngle( int value ){m_gradientAngle = value;}

    void setSharpen( int value )              {m_sharpen = value;}
    void setShMasking( int value )            {m_shMasking = value;}
    void setChromaBlur( int value )           {m_chromaBlur = value;}
    void setDenoiserWindow( int value )       {m_denoiserWindow = value;}
    void setDenoiserStrength( int value )     {m_denoiserStrength = value;}
    void setRbfDenoiserLuma( int value )      {m_rbfDenoiserLuma = value;}
    void setRbfDenoiserChroma( int value )    {m_rbfDenoiserChroma = value;}
    void setRbfDenoiserRange( int value )     {m_rbfDenoiserRange = value;}
    void setGrainStrength( int value )        {m_grainStrength = value;}
    void setGrainLumaWeight( int  on )        {m_grainLumaWeight = on;}
    void setHighlightReconstruction( bool on ){m_highlightReconstruction = on;}
    void setCamMatrixUsed( int8_t val )       {m_useCamMatrix = val;}
    void setChromaSeparation( bool on )       {m_chromaSeparation = on;}
    void setProfile( uint8_t num )            {m_profile = num;}
    void setTonemap( int8_t num )             {m_tonemap = num;}
    void setTransferFunction( QString str )   {m_transferFunction = str;}
    void setGamut( int8_t num )               {m_gamut = num;}
    void setGamma( int value )                {m_gamma = value;}
    void setAllowCreativeAdjustments( bool on ){m_creativeAdjustments = on;}
    void setExrMode( bool on )                {m_exrMode = on;}
    void setAgx( bool on )                    {m_agx = on;}
    void setRawWhite( int value )             {m_rawWhite = value;}
    void setRawBlack( int value )             {m_rawBlack = value;}
    // RAW-LEVELS-AUTO-DETECT-1 provenance of rawBlack/rawWhite (rawlevels::Source: 0 legacy/unknown, 1 auto, 2 user,
    // 3 header pinned, 4 pasted, 5 validation off). Written only when the source or the validator version is non-zero.
    void setRawLevelsSource( int value )            {m_rawLevelsSource = value;}
    void setRawLevelsHeaderBlack( int value )       {m_rawLevelsHeaderBlack = value;}
    void setRawLevelsHeaderWhite( int value )       {m_rawLevelsHeaderWhite = value;}
    void setRawLevelsMeasuredBlack( int value )     {m_rawLevelsMeasuredBlack = value;}
    void setRawLevelsMeasuredWhite( int value )     {m_rawLevelsMeasuredWhite = value;}
    void setRawLevelsVerdict( const QString &value ){m_rawLevelsVerdict = value;}
    void setRawLevelsValidatorVersion( int value )  {m_rawLevelsValidatorVersion = value;}
    void setRawLevelsClipKey( const QString &value ){m_rawLevelsClipKey = value;}
    void setLookAssistEnabled( bool on )      {m_lookAssistEnabled = on;}
    // "classic" / "cinematic"; empty = not recorded (Classic). Written to the receipt only when non-empty AND not
    // "classic" (a Classic receipt stays byte-identical to master's; the compare is on the normalised lower-case name).
    void setLookAssistFlavor( const QString &value ) {m_lookAssistFlavor = value;}
    // LOOK-ASSIST-DYNAMIC-1: opt-in dynamic keyframed Look Assist (off = static clip-wide look).
    // Omitted from XML when false so static receipts remain byte-identical.
    void setLookAssistDynamic( bool on )      {m_lookAssistDynamic = on;}
    void setLookAssistKeyframes( const QString &value ) {m_lookAssistKeyframes = value;}
    void setLookAssistBaselineValid( bool on ){m_lookAssistBaselineValid = on;}
    void setLookAssistBaselineExposure( int value )   {m_lookAssistBaselineExposure = value;}
    void setLookAssistBaselineContrast( int value )    {m_lookAssistBaselineContrast = value;}
    void setLookAssistBaselinePivot( int value )       {m_lookAssistBaselinePivot = value;}
    void setLookAssistBaselineTemperature( int value ) {m_lookAssistBaselineTemperature = value;}
    void setLookAssistBaselineTint( int value )        {m_lookAssistBaselineTint = value;}
    void setLookAssistBaselineVibrance( int value )    {m_lookAssistBaselineVibrance = value;}
    void setLookAssistBaselineShadows( int value )     {m_lookAssistBaselineShadows = value;}
    void setLookAssistBaselineHighlights( int value )   {m_lookAssistBaselineHighlights = value;}
    void setLookAssistBaselineRawBlack( int value )     {m_lookAssistBaselineRawBlack = value;}
    void setLookAssistBaselineRawWhite( int value )     {m_lookAssistBaselineRawWhite = value;}
    void setLookAssistBaselineChromaSmooth( int value ) {m_lookAssistBaselineChromaSmooth = value;}
    void setLookAssistBaselineStretchX( double value )  {m_lookAssistBaselineStretchX = value;}
    void setLookAssistBaselineStretchY( double value )  {m_lookAssistBaselineStretchY = value;}
    // The gradation curve the Film grade replaced; empty = the Film grade did not replace it (written only when non-empty).
    void setLookAssistBaselineGradationCurve( const QString &value ) {m_lookAssistBaselineGradationCurve = value;}
    void setTone( uint8_t value )             {m_tone = value;}
    void setToningStrength( uint8_t value )   {m_toningStrength = value;}
    void setFileName( QString fileName )      {m_fileName = fileName;}
    void setExportFileName( QString fileName ){m_exportFileName = fileName;}
    void setRawFixesEnabled( bool on )        {m_rawFixesEnabled = on;}
    void setVerticalStripes( int mode )       {m_vertical_stripes = mode;}
    void setFocusPixels( int mode )           {m_focus_pixels = mode;}
    void setFpiMethod( int mode )             {m_fpi_method = mode;}
    void setBadPixels( int mode )             {m_bad_pixels = mode;}
    void setBpsMethod( int mode )             {m_bps_method = mode;}
    void setBpiMethod( int mode )             {m_bpi_method = mode;}
    void setChromaSmooth( int mode )          {m_chroma_smooth = mode;}
    void setPatternNoise( int on )            {m_pattern_noise = on;}
    void setDeflickerTarget( int value )      {m_deflicker_target = value;}
    void setDualIsoForced( int value )        {m_dualIsoForced = value;}
    void setDualIso( int mode )               {m_dualIsoOn = mode;}
    void setDualIsoAutoCorrected( int value ) {m_dualIsoAutoCorrected = value;}
    void setDualIsoPattern( int value )       {m_dualIsoPattern = value;}
    void setDualIsoEvCorrection( int value )  {m_dualIsoEvCorrection = value;}
    void setDualIsoBlackDelta( int value )    {m_dualIsoBlackDelta = value;}
    void setDualIsoInterpolation( int mode )  {m_dualIsoInt = mode;}
    void setDualIsoAliasMap( int on )         {m_dualIsoAliasMap = on;}
    void setDualIsoFrBlending( int on )       {m_dualIsoFrBlending = on;}
    void setDualIsoWhite( uint32_t level )    {m_dualIsoWhite = level;}
    void setDualIsoBlack( uint32_t level )    {m_dualIsoBlack = level;}
    void setDarkFrameDigest( const QString &digest ) {m_darkFrameDigest = digest;}
    QString darkFrameDigest() const {return m_darkFrameDigest;}
    void setDarkFrameEnabled( int on )        {m_darkFrameSubtractionMode = on;}
    void setDarkFrameFileName( QString name ) {m_darkFrameSubtractionName = name;}
    void setStretchFactorX( double factor )   {m_stretchFactorX = factor;}
    void setStretchFactorY( double factor )   {m_stretchFactorY = factor;}
    void setUpsideDown( bool on )             {m_upsideDown = on;}
    void setVidstabEnabled( bool on )         {m_vidstabEnable = on;}
    void setVidstabZoom( int8_t value )       {m_vidstabZoom = value;}
    void setVidstabSmoothing( int8_t value )  {m_vidstabSmoothing = value;}
    void setVidstabStepsize( int8_t value )   {m_vidstabStepsize = value;}
    void setVidstabShakiness( int8_t value )  {m_vidstabShakiness = value;}
    void setVidstabAccuracy( int8_t value )   {m_vidstabAccuracy = value;}
    void setVidstabTripod( bool on )          {m_vidstabTripod = on;}
    void setLutEnabled( bool on )             {m_lutEnabled = on;}
    void setLutName( QString name )           {m_lutName = name;}
    void setLutStrength( uint8_t value )      {m_lutStrength = value;}
    void setFilterEnabled( bool on )          {m_filterEnabled = on;}
    void setFilterIndex( uint8_t idx )        {m_filterIndex = idx;}
    void setFilterStrength( int value )       {m_filterStrength = value;}
    void setVignetteStrength( int value )     {m_vignetteStrength = value;}
    void setVignetteRadius( int value )       {m_vignetteRadius = value;}
    void setVignetteShape( int value )        {m_vignetteShape = value;}
    void setCaRed( int value )                {m_caRed = value;}
    void setCaBlue( int value )               {m_caBlue = value;}
    void setCaDesaturate( int value )         {m_caDesaturate = value;}
    void setCaRadius( int value )             {m_caRadius = value;}
    void setCutIn( uint32_t frame )           {m_cutIn = frame;}
    void setCutOut( uint32_t frame )          {m_cutOut = frame;}
    void setLastPlaybackPosition( uint32_t pos ){m_lastPlaybackPosition = pos;}
    void setDebayer( uint8_t algorithm )      {m_debayer = algorithm;}
    void setMark( uint8_t mark )              {m_mark = mark;}
    void setExportSnapshot( bool on )         {m_isExportSnapshot = on;}
    void setLookAssistGradeLanded( bool landed ){m_lookAssistGradeLanded = landed; if( landed ) m_lookAssistRegradePending = false;}
    void setLookAssistRegradePending( bool on ){m_lookAssistRegradePending = on;}

    bool wasNeverLoaded( void ){return m_neverLoaded;}

    int exposure( void )   {return m_exposure;}
    int contrast( void )   {return m_contrast;}
    int pivot( void )   {return m_pivot;}
    int temperature( void ){return m_temperature;}
    int tint( void )       {return m_tint;}
    int clarity( void )    {return m_clarity;}
    int vibrance( void )   {return m_vibrance;}
    int saturation( void ) {return m_saturation;}
    int dr( void )         {return m_dr;}
    int ds( void )         {return m_ds;}
    int lr( void )         {return m_lr;}
    int ls( void )         {return m_ls;}
    int lightening( void ) {return m_lightening;}
    int shadows( void )    {return m_shadows;}
    int highlights( void ) {return m_highlights;}
    QString gradationCurve( void ){return m_gradationCurve;}
    QString hueVsHue( void ){return m_hueVsHue;}
    QString hueVsSaturation( void ){return m_hueVsSat;}
    QString hueVsLuminance( void ){return m_hueVsLuma;}
    QString lumaVsSaturation( void ){return m_lumaVsSat;}

    bool isGradientEnabled( void ){return m_isGradientEnabled;}
    int gradientExposure( void ){return m_gradientExposure;}
    int gradientContrast( void ){return m_gradientContrast;}
    int gradientStartX( void ){return m_gradientX1;}
    int gradientStartY( void ){return m_gradientY1;}
    int gradientLength( void ){return m_gradientLength;}
    int gradientAngle( void ){return m_gradientAngle;}

    int sharpen( void )    {return m_sharpen;}
    int shMasking( void )  {return m_shMasking;}
    int chromaBlur( void ) {return m_chromaBlur;}
    int denoiserWindow( void ){return m_denoiserWindow;}
    int denoiserStrength( void ){return m_denoiserStrength;}
    int rbfDenoiserLuma( void ){return m_rbfDenoiserLuma;}
    int rbfDenoiserChroma( void ){return m_rbfDenoiserChroma;}
    int rbfDenoiserRange( void ){return m_rbfDenoiserRange;}
    int grainStrength( void ){return m_grainStrength;}
    int grainLumaWeight( void ){return m_grainLumaWeight;}
    bool isHighlightReconstruction( void ){return m_highlightReconstruction;}
    int8_t camMatrixUsed( void ){return m_useCamMatrix;}
    bool isChromaSeparation( void ){return m_chromaSeparation;}
    bool rawFixesEnabled( void ){return m_rawFixesEnabled;}
    int verticalStripes( void ){return m_vertical_stripes;}
    int focusPixels( void ){return m_focus_pixels;}
    int fpiMethod( void )  {return m_fpi_method;}
    int badPixels( void )  {return m_bad_pixels;}
    int bpsMethod( void )  {return m_bps_method;}
    int bpiMethod( void )  {return m_bpi_method;}
    int chromaSmooth( void ){return m_chroma_smooth;}
    int patternNoise( void ){return m_pattern_noise;}
    int deflickerTarget( void ){return m_deflicker_target;}
    int dualIsoForced( void ){return m_dualIsoForced;}
    int dualIso( void )    {return m_dualIsoOn;}
    int dualIsoAutoCorrected( void )    {return m_dualIsoAutoCorrected;}
    int dualIsoPattern( void )    {return m_dualIsoPattern;}
    int dualIsoEvCorrection( void )    {return m_dualIsoEvCorrection;}
    int dualIsoBlackDelta( void )    {return m_dualIsoBlackDelta;}
    int dualIsoInterpolation( void ){return m_dualIsoInt;}
    int dualIsoAliasMap( void ){return m_dualIsoAliasMap;}
    int dualIsoFrBlending( void ){return m_dualIsoFrBlending;}
    uint32_t dualIsoWhite( void ){return m_dualIsoWhite;}
    uint32_t dualIsoBlack( void ){return m_dualIsoBlack;}
    int darkFrameEnabled( void ) {return m_darkFrameSubtractionMode;}
    QString darkFrameFileName( void ){return m_darkFrameSubtractionName;}
    double stretchFactorX( void ){return m_stretchFactorX;}
    double stretchFactorY( void ){return m_stretchFactorY;}
    bool upsideDown( void ){return m_upsideDown;}
    bool vidStabEnabled( void ){return m_vidstabEnable;}
    int8_t vidStabZoom( void ){return m_vidstabZoom;}
    int8_t vidStabSmoothing( void ){return m_vidstabSmoothing;}
    int8_t vidStabStepsize( void ){return m_vidstabStepsize;}
    int8_t vidStabShakiness( void ){return m_vidstabShakiness;}
    int8_t vidStabAccuracy( void ){return m_vidstabAccuracy;}
    bool vidStabTripod( void ){return m_vidstabTripod;}
    bool lutEnabled( void ){return m_lutEnabled;}
    QString lutName( void ){return m_lutName;}
    uint8_t lutStrength( void ){return m_lutStrength;}
    bool filterEnabled( void ){return m_filterEnabled;}
    uint8_t filterIndex( void ){return m_filterIndex;}
    int filterStrength( void ){return m_filterStrength;}
    int vignetteStrength( void ){return m_vignetteStrength;}
    int vignetteRadius( void ){return m_vignetteRadius;}
    int vignetteShape( void ){return m_vignetteShape;}
    int caRed( void ){return m_caRed;}
    int caBlue( void ){return m_caBlue;}
    int caDesaturate( void ){return m_caDesaturate;}
    int caRadius( void ){return m_caRadius;}
    uint32_t cutIn( void ) {return m_cutIn;}
    uint32_t cutOut( void ){return m_cutOut;}
    // SHORT-OPEN-SHORTENS-SAVED-CUT-1: cutIn() and cutOut() are the cut that is shown, played and exported. A clip that opens
    // shorter than its saved cut shows a shortened one. These give the cut to save: the one from before, until the user moves it.
    // A clip that opened with no frames shows 0..0 and has no frame to move the cut to, so there it always stays.
    uint32_t savedCutIn( void ) const  {return m_cutShortened && ( m_shownCutOut == 0 || m_cutIn  == m_shownCutIn )  ? m_keptCutIn  : m_cutIn;}
    uint32_t savedCutOut( void ) const {return m_cutShortened && ( m_shownCutOut == 0 || m_cutOut == m_shownCutOut ) ? m_keptCutOut : m_cutOut;}
    void restoreSavedCut( void )
    {
        const uint32_t in = savedCutIn();
        const uint32_t out = savedCutOut();
        m_cutIn = in;
        m_cutOut = out;
        m_cutShortened = false;
    }
    void takeCutForClip( uint32_t shownIn, uint32_t shownOut, uint32_t totalFrames )
    {
        // Only a valid cut that ends past the clip is kept. 0..0, an inverted cut, and a cut-out that no int holds (a saved -1) are
        // repaired as before. A clip without frames repairs nothing, so there any cut is kept.
        m_cutShortened = totalFrames == 0 || ( m_cutIn >= 1 && m_cutOut >= m_cutIn && m_cutOut > totalFrames && m_cutOut <= INT32_MAX );
        if( m_cutShortened )
        {
            m_keptCutIn = m_cutIn;
            m_keptCutOut = m_cutOut;
            m_shownCutIn = shownIn;
            m_shownCutOut = shownOut;
        }
        m_cutIn = shownIn;
        m_cutOut = shownOut;
    }
    uint8_t profile( void ){return m_profile;}
    int8_t tonemap( void ){return m_tonemap;}
    QString transferFunction( void ){return m_transferFunction;}
    int8_t gamut( void ){return m_gamut;}
    int gamma( void ){return m_gamma;}
    bool allowCreativeAdjustments( void ){return m_creativeAdjustments;}
    bool exrMode( void ){return m_exrMode;}
    bool agx( void ){return m_agx;}
    int rawWhite( void ) {return m_rawWhite;}
    int rawBlack( void ) {return m_rawBlack;}
    int rawLevelsSource( void ) {return m_rawLevelsSource;}
    int rawLevelsHeaderBlack( void ) {return m_rawLevelsHeaderBlack;}
    int rawLevelsHeaderWhite( void ) {return m_rawLevelsHeaderWhite;}
    int rawLevelsMeasuredBlack( void ) {return m_rawLevelsMeasuredBlack;}
    int rawLevelsMeasuredWhite( void ) {return m_rawLevelsMeasuredWhite;}
    QString rawLevelsVerdict( void ) {return m_rawLevelsVerdict;}
    int rawLevelsValidatorVersion( void ) {return m_rawLevelsValidatorVersion;}
    QString rawLevelsClipKey( void ) {return m_rawLevelsClipKey;}
    bool lookAssistEnabled( void ) {return m_lookAssistEnabled;}
    QString lookAssistFlavor( void ) {return m_lookAssistFlavor;}
    bool lookAssistDynamic( void ) const {return m_lookAssistDynamic;}
    QString lookAssistKeyframes( void ) const {return m_lookAssistKeyframes;}
    bool lookAssistBaselineValid( void ) {return m_lookAssistBaselineValid;}
    int lookAssistBaselineExposure( void ) {return m_lookAssistBaselineExposure;}
    int lookAssistBaselineContrast( void ) {return m_lookAssistBaselineContrast;}
    int lookAssistBaselinePivot( void ) {return m_lookAssistBaselinePivot;}
    int lookAssistBaselineTemperature( void ) {return m_lookAssistBaselineTemperature;}
    int lookAssistBaselineTint( void ) {return m_lookAssistBaselineTint;}
    int lookAssistBaselineVibrance( void ) {return m_lookAssistBaselineVibrance;}
    int lookAssistBaselineShadows( void ) {return m_lookAssistBaselineShadows;}
    int lookAssistBaselineHighlights( void ) {return m_lookAssistBaselineHighlights;}
    int lookAssistBaselineRawBlack( void ) {return m_lookAssistBaselineRawBlack;}
    int lookAssistBaselineRawWhite( void ) {return m_lookAssistBaselineRawWhite;}
    int lookAssistBaselineChromaSmooth( void ) {return m_lookAssistBaselineChromaSmooth;}
    double lookAssistBaselineStretchX( void ) {return m_lookAssistBaselineStretchX;}
    double lookAssistBaselineStretchY( void ) {return m_lookAssistBaselineStretchY;}
    QString lookAssistBaselineGradationCurve( void ) {return m_lookAssistBaselineGradationCurve;}
    uint8_t tone( void ) {return m_tone;}
    uint8_t toningStrength( void ){return m_toningStrength;}
    QString fileName( void ){return m_fileName;}
    QString exportFileName( void ){return m_exportFileName;}
    uint32_t lastPlaybackPosition( void ){return m_lastPlaybackPosition;}
    uint8_t debayer( void ){return m_debayer;}
    uint8_t mark( void ){return m_mark;}
    bool isExportSnapshot( void ) const {return m_isExportSnapshot;}
    bool lookAssistGradeLanded( void ) const {return m_lookAssistGradeLanded;}
    bool lookAssistRegradePending( void ) const {return m_lookAssistRegradePending;}

private:
    bool m_neverLoaded;

    int m_exposure;
    int m_contrast;
    int m_pivot;
    int m_temperature;
    int m_tint;
    int m_clarity;
    int m_vibrance;
    int m_saturation;
    int m_dr;
    int m_ds;
    int m_lr;
    int m_ls;
    int m_lightening;
    int m_shadows;
    int m_highlights;
    QString m_gradationCurve;
    QString m_hueVsHue;
    QString m_hueVsSat;
    QString m_hueVsLuma;
    QString m_lumaVsSat;

    bool m_isGradientEnabled;
    int m_gradientExposure;
    int m_gradientContrast;
    int m_gradientX1;
    int m_gradientY1;
    int m_gradientLength;
    int m_gradientAngle;

    int m_vignetteStrength;
    int m_vignetteRadius;
    int m_vignetteShape;
    int m_caRed;
    int m_caBlue;
    int m_caDesaturate;
    int m_caRadius;

    int m_sharpen;
    int m_shMasking;
    int m_chromaBlur;
    int m_denoiserWindow;
    int m_denoiserStrength;
    int m_rbfDenoiserLuma;
    int m_rbfDenoiserChroma;
    int m_rbfDenoiserRange;
    int m_grainStrength;
    int m_grainLumaWeight;
    bool m_highlightReconstruction;
    int8_t m_useCamMatrix;
    bool m_chromaSeparation;
    bool m_rawFixesEnabled; // Enable/Disable all raw fixes
    int m_vertical_stripes; // fix vertical stripes, 0 - do not fix", 1 - fix, 2 - calculate for every frame
    int m_focus_pixels;     // fix focus pixels, false - do not fix, true - fix
    int m_fpi_method;       // focus pixel interpolation method: 0 - mlvfs, 1 - raw2dng
    int m_bad_pixels;       // fix bad pixels, 0 - do not fix, 1 - fix, 2 - makes algorithm aggresive to reveal more bad pixels
    int m_bps_method;       // bad pixel search method: 0 - normal, 1 - force
    int m_bpi_method;       // bad pixel interpolation method: 0 - mlvfs, 1 - raw2dng
    int m_chroma_smooth;    // chroma smooth, 2 - cs2x2, 3 cs3x3, 5 - cs5x5
    int m_pattern_noise;    // fix pattern noise (0, 1)
    int m_deflicker_target; // deflicker value
    int m_dualIsoForced;    // -1 = uninitialized, 0 = DISO_INVALID, 1 = DISO_FORCED, 2 = DISO_VALID
    int m_dualIsoOn;        // DualISO, 0 = off, 1 = on, 2 = preview
    int m_dualIsoAutoCorrected;
    int m_dualIsoPattern;
    int m_dualIsoEvCorrection;
    int m_dualIsoBlackDelta;
    int m_dualIsoInt;       // DualIsoInterpolation method, 0 - amaze-edge, 1 - mean23
    int m_dualIsoAliasMap;  // flag for Alias Map switchin on/off
    int m_dualIsoFrBlending;// flag for Fullres Blending switching on/off
    uint32_t m_dualIsoWhite;
    uint32_t m_dualIsoBlack;
    int m_darkFrameSubtractionMode; // 0 = off, 1 = External, 2 = Internal
    QString m_darkFrameDigest; // SHA-256 of the external calibration used for Look Assist
    QString m_darkFrameSubtractionName; // FileName
    double m_stretchFactorX;
    double m_stretchFactorY;
    bool m_upsideDown;
    bool m_vidstabEnable;
    int8_t m_vidstabZoom;
    int8_t m_vidstabSmoothing;
    int8_t m_vidstabStepsize;
    int8_t m_vidstabShakiness;
    int8_t m_vidstabAccuracy;
    bool m_vidstabTripod;
    bool m_lutEnabled;
    QString m_lutName;
    uint8_t m_lutStrength;
    bool m_filterEnabled;
    uint8_t m_filterIndex;
    int m_filterStrength;
    uint32_t m_cutIn;
    uint32_t m_cutOut;
    bool m_cutShortened = false;   // m_cutIn / m_cutOut were shortened to the opened clip; never saved
    uint32_t m_keptCutIn = 0;      // the cut from before that, and the one that the app showed instead
    uint32_t m_keptCutOut = 0;
    uint32_t m_shownCutIn = 0;
    uint32_t m_shownCutOut = 0;
    uint8_t m_profile;
    int8_t m_tonemap;
    QString m_transferFunction;
    int8_t m_gamut;
    int m_gamma;
    bool m_creativeAdjustments;
    bool m_exrMode;
    bool m_agx;
    int m_rawWhite;
    int m_rawBlack;
    int m_rawLevelsSource;
    int m_rawLevelsHeaderBlack;
    int m_rawLevelsHeaderWhite;
    int m_rawLevelsMeasuredBlack;
    int m_rawLevelsMeasuredWhite;
    QString m_rawLevelsVerdict;
    int m_rawLevelsValidatorVersion;
    QString m_rawLevelsClipKey;
    bool m_lookAssistEnabled;
    QString m_lookAssistFlavor;
    bool m_lookAssistDynamic;
    QString m_lookAssistKeyframes;
    bool m_lookAssistBaselineValid;
    int m_lookAssistBaselineExposure;
    int m_lookAssistBaselineContrast;
    int m_lookAssistBaselinePivot;
    int m_lookAssistBaselineTemperature;
    int m_lookAssistBaselineTint;
    int m_lookAssistBaselineVibrance;
    int m_lookAssistBaselineShadows;
    int m_lookAssistBaselineHighlights;
    int m_lookAssistBaselineRawBlack;
    int m_lookAssistBaselineRawWhite;
    int m_lookAssistBaselineChromaSmooth;
    double m_lookAssistBaselineStretchX;
    double m_lookAssistBaselineStretchY;
    QString m_lookAssistBaselineGradationCurve;
    uint8_t m_tone;
    uint8_t m_toningStrength;
    QString m_fileName;
    QString m_exportFileName;
    uint32_t m_lastPlaybackPosition;
    uint8_t m_debayer;
    uint8_t m_mark;
    bool m_isExportSnapshot;
    bool m_lookAssistGradeLanded;
    bool m_lookAssistRegradePending = false;   // a click asked for a grade that has not landed; never saved
};

#endif // RECEIPTSETTINGS_H
