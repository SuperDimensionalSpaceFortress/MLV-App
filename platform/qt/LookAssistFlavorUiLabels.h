/*!
 * \file LookAssistFlavorUiLabels.h
 * \brief LOOK-ASSIST-FLAVOR-LABELS-AND-SUBTITLE-1: self-describing dropdown display labels
 *        and 1-line inline summaries for comboBoxLookAssistFlavor and
 *        labelLookAssistFlavorSummary. Machine IDs (Qt::UserRole), receipt XML, settings,
 *        Look: status-bar/overlay text, and full hover tooltips remain unchanged.
 */

#ifndef LOOKASSISTFLAVORUILABELS_H
#define LOOKASSISTFLAVORUILABELS_H

#include <QLatin1String>
#include <QString>

namespace lookassist_ui
{

/*! \brief Display text shown in comboBoxLookAssistFlavor for a machine flavor ID. */
inline QString dropdownLabelForFlavorId( const QString &id )
{
    const QString key = id.trimmed().toLower();
    if ( key == QLatin1String( "cinematic" ) ) return QStringLiteral( "Cinematic \u2014 Punchy Contrast" );
    if ( key == QLatin1String( "film" ) )      return QStringLiteral( "Film \u2014 Matte Teal / Warm" );
    if ( key == QLatin1String( "vision50d" ) ) return QStringLiteral( "Vision3 50D \u2014 Vivid Daylight" );
    if ( key == QLatin1String( "alexa" ) )     return QStringLiteral( "ARRI Alexa \u2014 Soft Highlights" );
    return QStringLiteral( "Classic \u2014 Balanced Neutral" );
}

/*! \brief Concise 1-line inline summary shown in labelLookAssistFlavorSummary beneath
 *  comboBoxLookAssistFlavor for the selected machine flavor ID. */
inline QString summarySubtitleForFlavorId( const QString &id )
{
    const QString key = id.trimmed().toLower();
    if ( key == QLatin1String( "cinematic" ) )
        return QStringLiteral( "Punchy S-curve with deep shadows, dense mids and richer colour." );
    if ( key == QLatin1String( "film" ) )
        return QStringLiteral( "Matte lifted blacks, muted colour, cool teal shadows and warm highlights." );
    if ( key == QLatin1String( "vision50d" ) )
        return QStringLiteral( "Crisp daylight stock with open shadows, bright highlights and rich colour." );
    if ( key == QLatin1String( "alexa" ) )
        return QStringLiteral( "LogC-to-Rec.709 roll-off: soft highlights, gentle contrast and natural skin." );
    return QStringLiteral( "Balanced contrast and natural colour \u2014 safe starting point for any clip." );
}

} // namespace lookassist_ui

#endif // LOOKASSISTFLAVORUILABELS_H
