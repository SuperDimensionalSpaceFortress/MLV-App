// LOOK-ASSIST-FLAVOR-LABELS-AND-SUBTITLE-1: pins self-describing comboBoxLookAssistFlavor
// display labels, concise 1-line inline summary subtitles in labelLookAssistFlavorSummary,
// unchanged Qt::UserRole flavor IDs / settings / XML / Look: overlay strings / tooltips,
// and MainWindow startup + load + switch wiring.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/LookAssistFlavorUiLabels.h"
#include "../../platform/qt/LookLabelPolicy.h"
#include "../../src/batch/LookAssistAnalysis.h"

#include <QFile>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

namespace
{

QString readRepoFile( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    ASSERT_FALSE( path.isEmpty() );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    return QString::fromUtf8( file.readAll() );
}

QString functionBody( const QString &source, const QString &signature, const QString &nextSignature )
{
    const int at = source.indexOf( signature );
    const int next = source.indexOf( nextSignature, at );
    if ( at < 0 || next <= at ) return QString();
    return source.mid( at, next - at );
}

} // namespace

TEST(LookAssistFlavorUiLabels, DropdownLabelsAndSummariesCoverAllFiveFlavorsAndFallback)
{
    struct Expected
    {
        lookassist::LookAssistFlavor flavor;
        const char *id;
        QString label;
        QString summary;
    };

    const Expected cases[] = {
        {
            lookassist::LookAssistFlavor::Classic,
            "classic",
            QStringLiteral( "Classic \u2014 Balanced Neutral" ),
            QStringLiteral( "Balanced contrast and natural colour \u2014 safe starting point for any clip." ),
        },
        {
            lookassist::LookAssistFlavor::Cinematic,
            "cinematic",
            QStringLiteral( "Cinematic \u2014 Punchy Contrast" ),
            QStringLiteral( "Punchy S-curve with deep shadows, dense mids and richer colour." ),
        },
        {
            lookassist::LookAssistFlavor::Film,
            "film",
            QStringLiteral( "Film \u2014 Matte Teal / Warm" ),
            QStringLiteral( "Matte lifted blacks, muted colour, cool teal shadows and warm highlights." ),
        },
        {
            lookassist::LookAssistFlavor::Vision50d,
            "vision50d",
            QStringLiteral( "Vision3 50D \u2014 Vivid Daylight" ),
            QStringLiteral( "Crisp daylight stock with open shadows, bright highlights and rich colour." ),
        },
        {
            lookassist::LookAssistFlavor::Alexa,
            "alexa",
            QStringLiteral( "ARRI Alexa \u2014 Soft Highlights" ),
            QStringLiteral( "LogC-to-Rec.709 roll-off: soft highlights, gentle contrast and natural skin." ),
        },
    };

    ASSERT_EQ( 5, static_cast<int>( lookassist::lookAssistFlavors().size() ) );
    for ( const Expected &c : cases )
    {
        const QString id = lookassist::lookAssistFlavorName( c.flavor );
        ASSERT_EQ( std::string( c.id ), id.toStdString() );
        ASSERT_EQ( c.label.toStdString(), lookassist_ui::dropdownLabelForFlavorId( id ).toStdString() );
        ASSERT_EQ( c.summary.toStdString(), lookassist_ui::summarySubtitleForFlavorId( id ).toStdString() );
        ASSERT_EQ( c.label.toStdString(),
                   lookassist_ui::dropdownLabelForFlavorId( QStringLiteral( " %1 " ).arg( id.toUpper() ) ).toStdString() );
        ASSERT_EQ( c.summary.toStdString(),
                   lookassist_ui::summarySubtitleForFlavorId( QStringLiteral( " %1 " ).arg( id.toUpper() ) ).toStdString() );
    }

    // Unknown or blank IDs cleanly fall back to Classic's label and summary.
    ASSERT_EQ( cases[0].label.toStdString(),
               lookassist_ui::dropdownLabelForFlavorId( QStringLiteral( "unknown" ) ).toStdString() );
    ASSERT_EQ( cases[0].summary.toStdString(),
               lookassist_ui::summarySubtitleForFlavorId( QStringLiteral( "" ) ).toStdString() );
}

TEST(LookAssistFlavorUiLabels, MachineIdsTooltipsAndLookLabelTextRemainUnchanged)
{
    ASSERT_EQ( std::string( "Look: Classic" ),
               look_label::text( true, QStringLiteral( "classic" ) ).toStdString() );
    ASSERT_EQ( std::string( "Look: Cinematic" ),
               look_label::text( true, QStringLiteral( "cinematic" ) ).toStdString() );
    ASSERT_EQ( std::string( "Look: Film grade" ),
               look_label::text( true, QStringLiteral( "film" ) ).toStdString() );
    ASSERT_EQ( std::string( "Look: Kodak Vision3 50D" ),
               look_label::text( true, QStringLiteral( "vision50d" ) ).toStdString() );
    ASSERT_EQ( std::string( "Look: ARRI Alexa" ),
               look_label::text( true, QStringLiteral( "alexa" ) ).toStdString() );

    const QString cpp = readRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "ui->comboBoxLookAssistFlavor->setItemData( 0, lookAssistFlavorName( LookAssistFlavor::Classic ) );" ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "ui->comboBoxLookAssistFlavor->setItemData( 1, lookAssistFlavorName( LookAssistFlavor::Cinematic ) );" ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "ui->comboBoxLookAssistFlavor->setItemData( 2, lookAssistFlavorName( LookAssistFlavor::Film ) );" ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "ui->comboBoxLookAssistFlavor->setItemData( 3, lookAssistFlavorName( LookAssistFlavor::Vision50d ) );" ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "ui->comboBoxLookAssistFlavor->setItemData( 4, lookAssistFlavorName( LookAssistFlavor::Alexa ) );" ) ) );
}

TEST(LookAssistFlavorUiLabels, UiItemsAndSummaryLabelMatchHelperAndWireUpdatePaths)
{
    const QString ui = readRepoFile( QStringLiteral( "platform/qt/MainWindow.ui" ) );
    const QString comboSection = functionBody(
        ui,
        QStringLiteral( "<widget class=\"QComboBox\" name=\"comboBoxLookAssistFlavor\">" ),
        QStringLiteral( "</widget>" ) );
    ASSERT_FALSE( comboSection.isEmpty() );

    const char *orderedIds[] = { "classic", "cinematic", "film", "vision50d", "alexa" };
    QRegularExpression itemRegex( QStringLiteral( "<item>\\s*<property name=\"text\">\\s*<string>([^<]+)</string>" ) );
    QRegularExpressionMatchIterator it = itemRegex.globalMatch( comboSection );
    QStringList uiItems;
    while ( it.hasNext() ) uiItems << it.next().captured( 1 );
    ASSERT_EQ( 5, static_cast<int>( uiItems.size() ) );
    for ( int i = 0; i < 5; ++i )
    {
        const QString expected = lookassist_ui::dropdownLabelForFlavorId( QLatin1String( orderedIds[i] ) );
        ASSERT_EQ( expected.toStdString(), uiItems.at( i ).toStdString() );
    }

    // Concise inline summary widget lives directly beneath comboBoxLookAssistFlavor (row 4).
    const int comboRowAt = ui.indexOf( QStringLiteral( "<widget class=\"QComboBox\" name=\"comboBoxLookAssistFlavor\">" ) );
    const int summaryRowAt = ui.indexOf( QStringLiteral( "<widget class=\"QLabel\" name=\"labelLookAssistFlavorSummary\">" ), comboRowAt );
    ASSERT_TRUE( comboRowAt >= 0 && summaryRowAt > comboRowAt );
    const QString summaryWidget = functionBody(
        ui.mid( summaryRowAt ),
        QStringLiteral( "<widget class=\"QLabel\" name=\"labelLookAssistFlavorSummary\">" ),
        QStringLiteral( "</widget>" ) );
    ASSERT_FALSE( summaryWidget.isEmpty() );
    ASSERT_TRUE( summaryWidget.contains( QStringLiteral( "name=\"wordWrap\"" ) ) );
    ASSERT_TRUE( summaryWidget.contains( QStringLiteral( "<bool>true</bool>" ) ) );
    ASSERT_TRUE( summaryWidget.contains( QStringLiteral( "color: palette(placeholder-text);" ) ) );
    ASSERT_TRUE( summaryWidget.contains( lookassist_ui::summarySubtitleForFlavorId( QStringLiteral( "classic" ) ) ) );

    const QString darkStyle = readRepoFile( QStringLiteral( "platform/qt/DarkStyle.h" ) );
    const QString darkStyleModern = readRepoFile( QStringLiteral( "platform/qt/DarkStyleModern.h" ) );
    ASSERT_TRUE( darkStyle.contains( QStringLiteral( "QPalette::PlaceholderText" ) ) );
    ASSERT_TRUE( darkStyleModern.contains( QStringLiteral( "QPalette::PlaceholderText" ) ) );

    const QString header = readRepoFile( QStringLiteral( "platform/qt/MainWindow.h" ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "#include \"LookAssistFlavorUiLabels.h\"" ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "void updateLookAssistFlavorSummary( void );" ) ) );

    const QString cpp = readRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    const QString summaryHelper = functionBody(
        cpp,
        QStringLiteral( "void MainWindow::updateLookAssistFlavorSummary( void )" ),
        QStringLiteral( "\n}" ) );
    ASSERT_FALSE( summaryHelper.isEmpty() );
    ASSERT_TRUE( summaryHelper.contains( QStringLiteral( "ui->comboBoxLookAssistFlavor->currentData().toString()" ) ) );
    ASSERT_TRUE( summaryHelper.contains( QStringLiteral( "lookassist_ui::summarySubtitleForFlavorId(" ) ) );
    ASSERT_TRUE( summaryHelper.contains( QStringLiteral( "ui->labelLookAssistFlavorSummary->setText(" ) ) );

    // Startup ctor, settings load, clip setSliders (both signals blocked), and combo switch all sync the summary.
    ASSERT_EQ( 4, static_cast<int>( cpp.count( QStringLiteral( "updateLookAssistFlavorSummary();" ) ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "updateLookLabel();   // both signals were blocked above\n        updateLookAssistFlavorSummary();" ) ) );
}
