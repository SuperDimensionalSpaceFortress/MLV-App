// PLAYBACK-AUTOHIDE-EDIT-PANEL-1: pure state-machine + settings/env + MainWindow wiring tests
// for automatically hiding dockWidgetEdit during windowed playback (default ON) while honoring
// manual Show Edit Area changes, Fullscreen enter/exit, Play-menu toggling, and --scope overrides.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/PlaybackAutoHideEditPanelPolicy.h"

#include <QDir>
#include <QFile>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QUuid>
#include <QVariant>

#include <memory>

namespace
{

using playback_autohide_edit_panel::EditPanelPlaybackState;
using playback_autohide_edit_panel::EditPanelVisibilityAction;
using playback_autohide_edit_panel::effectiveEnabledFromSettingsAndEnv;
using playback_autohide_edit_panel::kEnvOverrideName;
using playback_autohide_edit_panel::kSettingsDefault;
using playback_autohide_edit_panel::kSettingsKey;
using playback_autohide_edit_panel::onAutoHideSettingToggled;
using playback_autohide_edit_panel::onFullscreenEntered;
using playback_autohide_edit_panel::onManualEditPanelVisibilityChanged;
using playback_autohide_edit_panel::onPlayStateChanged;
using playback_autohide_edit_panel::parseEnvOverrideToken;
using playback_autohide_edit_panel::readEnabledFromSettings;
using playback_autohide_edit_panel::resolveEnabled;
using playback_autohide_edit_panel::shouldRestoreEditPanelOnFullscreenExit;
using playback_autohide_edit_panel::writeEnabledToSettings;

QStringList &capturedLog()
{
    static QStringList lines;
    return lines;
}

void captureLog( QtMsgType, const QMessageLogContext &, const QString &message )
{
    capturedLog() << message;
}

class ScopedAutoHideLaunch
{
public:
    ScopedAutoHideLaunch()
        : m_envWasSet( qEnvironmentVariableIsSet( kEnvOverrideName() ) )
        , m_env( qgetenv( kEnvOverrideName() ) )
    {
        qunsetenv( kEnvOverrideName() );
        automation_settings::releaseForTest();
        std::unique_ptr<QSettings> store = automation_settings::openAppSettings();
        m_saved = store->value( QLatin1String( kSettingsKey() ) );
        store->remove( QLatin1String( kSettingsKey() ) );
        store->sync();
        capturedLog().clear();
        m_previousHandler = qInstallMessageHandler( captureLog );
    }

    ~ScopedAutoHideLaunch()
    {
        qInstallMessageHandler( m_previousHandler );
        automation_settings::releaseForTest();
        if ( !m_runDir.isEmpty() ) QDir( m_runDir ).removeRecursively();
        std::unique_ptr<QSettings> store = automation_settings::openAppSettings();
        if ( m_saved.isValid() ) store->setValue( QLatin1String( kSettingsKey() ), m_saved );
        else store->remove( QLatin1String( kSettingsKey() ) );
        store->sync();
        if ( m_envWasSet ) qputenv( kEnvOverrideName(), m_env );
        else qunsetenv( kEnvOverrideName() );
    }

    void enterAutomationRun()
    {
        m_runDir = QDir::tempPath() + QStringLiteral( "/mlvapp-autohide-edit-panel-" )
                 + QUuid::createUuid().toString( QUuid::WithoutBraces );
        ASSERT_FALSE( automation_settings::isolate( m_runDir ).isEmpty() );
        ASSERT_TRUE( automation_settings::isolated() );
    }

private:
    bool m_envWasSet = false;
    QByteArray m_env;
    QVariant m_saved;
    QString m_runDir;
    QtMessageHandler m_previousHandler = nullptr;
};

int overrideDisclosures()
{
    int count = 0;
    for ( const QString &line : capturedLog() )
        if ( line.contains( QLatin1String( kEnvOverrideName() ) ) ) ++count;
    return count;
}

QString readRepoFile( const QString &relativePath )
{
    const QString path = repo_file_path( relativePath );
    ASSERT_FALSE( path.isEmpty() );
    QFile file( path );
    ASSERT_TRUE( file.open( QIODevice::ReadOnly | QIODevice::Text ) );
    QTextStream stream( &file );
    return stream.readAll();
}

QString functionBody( const QString &source, const QString &signature, const QString &nextSignature )
{
    const int at = source.indexOf( signature );
    const int next = source.indexOf( nextSignature, at );
    if ( at < 0 || next <= at ) return QString();
    return source.mid( at, next - at );
}

} // namespace

TEST(PlaybackAutoHideEditPanel, DefaultIsOnAndSettingsRoundTrip)
{
    ScopedAutoHideLaunch launch;
    ASSERT_TRUE( kSettingsDefault() );
    ASSERT_TRUE( readEnabledFromSettings() );

    writeEnabledToSettings( false );
    ASSERT_FALSE( readEnabledFromSettings() );
    writeEnabledToSettings( true );
    ASSERT_TRUE( readEnabledFromSettings() );
}

TEST(PlaybackAutoHideEditPanel, EnvOverrideTokensParseAndOnlyApplyInsideAutomationRun)
{
    ASSERT_EQ( 1, parseEnvOverrideToken( QByteArrayLiteral( "1" ) ) );
    ASSERT_EQ( 1, parseEnvOverrideToken( QByteArrayLiteral( " TRUE " ) ) );
    ASSERT_EQ( 1, parseEnvOverrideToken( QByteArrayLiteral( "Yes" ) ) );
    ASSERT_EQ( 1, parseEnvOverrideToken( QByteArrayLiteral( "on" ) ) );
    ASSERT_EQ( 0, parseEnvOverrideToken( QByteArrayLiteral( "0" ) ) );
    ASSERT_EQ( 0, parseEnvOverrideToken( QByteArrayLiteral( "false" ) ) );
    ASSERT_EQ( 0, parseEnvOverrideToken( QByteArrayLiteral( "No" ) ) );
    ASSERT_EQ( 0, parseEnvOverrideToken( QByteArrayLiteral( " off " ) ) );
    ASSERT_EQ( -1, parseEnvOverrideToken( QByteArrayLiteral( "maybe" ) ) );
    ASSERT_EQ( -1, parseEnvOverrideToken( QByteArray() ) );

    ASSERT_FALSE( resolveEnabled( 0, true ) );
    ASSERT_TRUE( resolveEnabled( 1, false ) );
    ASSERT_TRUE( resolveEnabled( -1, true ) );
    ASSERT_FALSE( resolveEnabled( -1, false ) );

    ScopedAutoHideLaunch launch;
    qputenv( kEnvOverrideName(), QByteArrayLiteral( "0" ) );
    ASSERT_FALSE( automation_settings::isolated() );
    ASSERT_TRUE( effectiveEnabledFromSettingsAndEnv() );
    ASSERT_EQ( 0, overrideDisclosures() );

    launch.enterAutomationRun();
    ASSERT_FALSE( effectiveEnabledFromSettingsAndEnv() );
    ASSERT_EQ( 1, overrideDisclosures() );

    qputenv( kEnvOverrideName(), QByteArrayLiteral( "true" ) );
    writeEnabledToSettings( false );
    ASSERT_TRUE( effectiveEnabledFromSettingsAndEnv() );
    ASSERT_EQ( 2, overrideDisclosures() );
}

TEST(PlaybackAutoHideEditPanel, WindowedPlayStartHidesVisiblePanelAndStopRestoresIt)
{
    EditPanelPlaybackState state;
    const EditPanelVisibilityAction start =
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
    ASSERT_TRUE( start.changeVisibility );
    ASSERT_FALSE( start.targetVisible );
    ASSERT_TRUE( state.hiddenForPlayback );

    const EditPanelVisibilityAction stop =
        onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/false );
    ASSERT_TRUE( stop.changeVisibility );
    ASSERT_TRUE( stop.targetVisible );
    ASSERT_FALSE( state.hiddenForPlayback );
}

TEST(PlaybackAutoHideEditPanel, PreHiddenDisabledOrScopeSuppressedPlayNeverChangesVisibility)
{
    {
        EditPanelPlaybackState state;
        const EditPanelVisibilityAction start =
            onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/false );
        ASSERT_FALSE( start.changeVisibility );
        ASSERT_FALSE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stop =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/false );
        ASSERT_FALSE( stop.changeVisibility );
    }

    {
        EditPanelPlaybackState state;
        state.enabled = false;
        const EditPanelVisibilityAction start =
            onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_FALSE( start.changeVisibility );
        ASSERT_FALSE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stop =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_FALSE( stop.changeVisibility );
    }

    {
        EditPanelPlaybackState state;
        state.suppressedByScopeOption = true;
        const EditPanelVisibilityAction start =
            onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_FALSE( start.changeVisibility );
        ASSERT_FALSE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stop =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_FALSE( stop.changeVisibility );
    }
}

TEST(PlaybackAutoHideEditPanel, ManualToggleDuringPlaybackPreventsStopFromFightingUserChoice)
{
    // Case 1: auto-hidden on Play start, user manually re-opens Edit Panel during playback -> Stop keeps it open.
    {
        EditPanelPlaybackState state;
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_TRUE( state.hiddenForPlayback );

        onManualEditPanelVisibilityChanged( state );
        ASSERT_FALSE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stop =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_FALSE( stop.changeVisibility );
    }

    // Case 2: user opens Edit Panel mid-play and closes it manually again -> Stop leaves it hidden.
    {
        EditPanelPlaybackState state;
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        onManualEditPanelVisibilityChanged( state ); // showed
        onManualEditPanelVisibilityChanged( state ); // hid
        ASSERT_FALSE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stop =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/false );
        ASSERT_FALSE( stop.changeVisibility );
    }
}

TEST(PlaybackAutoHideEditPanel, FullscreenEnterAndExitPreservePrePlayPreferenceAndPlaybackAutoHide)
{
    // Case 1: playing windowed (panel auto-hidden) -> enter fullscreen -> stop in fullscreen -> exit fullscreen.
    // editWasActive captures true pre-play preference, Stop in fullscreen doesn't open dock, exit restores it.
    {
        EditPanelPlaybackState state;
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_TRUE( state.hiddenForPlayback );

        const bool editWasActive = onFullscreenEntered( state, /*editPanelVisible*/false );
        ASSERT_TRUE( editWasActive );
        ASSERT_FALSE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stopInFullscreen =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/true, /*editPanelVisible*/false );
        ASSERT_FALSE( stopInFullscreen.changeVisibility );

        ASSERT_TRUE( shouldRestoreEditPanelOnFullscreenExit(
            state, editWasActive, /*editPanelVisible*/false, /*playing*/false ) );
        ASSERT_FALSE( state.hiddenForPlayback );
    }

    // Case 2: playing windowed (panel auto-hidden) -> enter fullscreen -> exit fullscreen while STILL playing.
    // Exit keeps dock hidden while playback continues, re-arming hiddenForPlayback so Stop restores it later.
    {
        EditPanelPlaybackState state;
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        const bool editWasActive = onFullscreenEntered( state, /*editPanelVisible*/false );
        ASSERT_TRUE( editWasActive );

        ASSERT_FALSE( shouldRestoreEditPanelOnFullscreenExit(
            state, editWasActive, /*editPanelVisible*/false, /*playing*/true ) );
        ASSERT_TRUE( state.hiddenForPlayback );

        const EditPanelVisibilityAction stopLater =
            onPlayStateChanged( state, /*playing*/false, /*fullscreen*/false, /*editPanelVisible*/false );
        ASSERT_TRUE( stopLater.changeVisibility );
        ASSERT_TRUE( stopLater.targetVisible );
    }

    // Case 3: panel was OFF before play -> enter fullscreen -> exit fullscreen never pops it open.
    {
        EditPanelPlaybackState state;
        const bool editWasActive = onFullscreenEntered( state, /*editPanelVisible*/false );
        ASSERT_FALSE( editWasActive );
        ASSERT_FALSE( shouldRestoreEditPanelOnFullscreenExit(
            state, editWasActive, /*editPanelVisible*/false, /*playing*/false ) );
    }

    // Case 4: user disabled auto-hide while in fullscreen -> exit fullscreen while playing restores Edit panel.
    {
        EditPanelPlaybackState state;
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        const bool editWasActive = onFullscreenEntered( state, /*editPanelVisible*/false );
        onAutoHideSettingToggled( state, /*newEnabled*/false, /*playing*/true, /*fullscreen*/true, /*editPanelVisible*/false );
        ASSERT_TRUE( shouldRestoreEditPanelOnFullscreenExit(
            state, editWasActive, /*editPanelVisible*/false, /*playing*/true ) );
        ASSERT_FALSE( state.hiddenForPlayback );
    }
}

TEST(PlaybackAutoHideEditPanel, MidPlaySettingToggleAppliesImmediatelyInWindowedMode)
{
    // Toggling OFF while hidden for playback restores the panel right away.
    {
        EditPanelPlaybackState state;
        onPlayStateChanged( state, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        const EditPanelVisibilityAction off = onAutoHideSettingToggled(
            state, /*newEnabled*/false, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/false );
        ASSERT_FALSE( state.enabled );
        ASSERT_FALSE( state.hiddenForPlayback );
        ASSERT_TRUE( off.changeVisibility );
        ASSERT_TRUE( off.targetVisible );
    }

    // Toggling ON while playing windowed with panel open hides it and arms Stop restore.
    {
        EditPanelPlaybackState state;
        state.enabled = false;
        const EditPanelVisibilityAction on = onAutoHideSettingToggled(
            state, /*newEnabled*/true, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_TRUE( state.enabled );
        ASSERT_TRUE( state.hiddenForPlayback );
        ASSERT_TRUE( on.changeVisibility );
        ASSERT_FALSE( on.targetVisible );
    }

    // Toggling ON while playing windowed with panel already hidden leaves Stop restore disarmed.
    {
        EditPanelPlaybackState state;
        state.enabled = false;
        const EditPanelVisibilityAction on = onAutoHideSettingToggled(
            state, /*newEnabled*/true, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/false );
        ASSERT_TRUE( state.enabled );
        ASSERT_FALSE( state.hiddenForPlayback );
        ASSERT_FALSE( on.changeVisibility );
    }

    // Toggling ON when suppressed by --scope does not hide the panel.
    {
        EditPanelPlaybackState state;
        state.enabled = false;
        state.suppressedByScopeOption = true;
        const EditPanelVisibilityAction on = onAutoHideSettingToggled(
            state, /*newEnabled*/true, /*playing*/true, /*fullscreen*/false, /*editPanelVisible*/true );
        ASSERT_FALSE( on.changeVisibility );
        ASSERT_FALSE( state.hiddenForPlayback );
    }
}

TEST(PlaybackAutoHideEditPanel, UiAndMainWindowWiringMatchesPolicy)
{
    const QString ui = readRepoFile( QStringLiteral( "platform/qt/MainWindow.ui" ) );
    const QString qualityMenu = functionBody(
        ui,
        QStringLiteral( "<widget class=\"QMenu\" name=\"menuPlaybackQuality\">" ),
        QStringLiteral( "<addaction name=\"menuPlaybackPreviewMode\"/>" ) );
    ASSERT_FALSE( qualityMenu.isEmpty() );
    ASSERT_TRUE( qualityMenu.contains( QStringLiteral(
        "<addaction name=\"menuPlaybackScopesDuringPlayback\"/>\n"
        "     <addaction name=\"actionAutoHideEditPanelDuringPlayback\"/>" ) ) );

    const QString actionBlock = functionBody(
        ui,
        QStringLiteral( "<action name=\"actionAutoHideEditPanelDuringPlayback\">" ),
        QStringLiteral( "</action>" ) );
    ASSERT_FALSE( actionBlock.isEmpty() );
    ASSERT_TRUE( actionBlock.contains( QStringLiteral( "<property name=\"checkable\">\n    <bool>true</bool>" ) ) );
    ASSERT_TRUE( actionBlock.contains( QStringLiteral( "<property name=\"checked\">\n    <bool>true</bool>" ) ) );

    const QString header = readRepoFile( QStringLiteral( "platform/qt/MainWindow.h" ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "#include \"PlaybackAutoHideEditPanelPolicy.h\"" ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "void on_actionAutoHideEditPanelDuringPlayback_triggered();" ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "void setEditPanelVisibleProgrammatically( bool visible );" ) ) );
    ASSERT_TRUE( header.contains( QStringLiteral( "void syncAutoHideEditPanelForPlayback( bool playing );" ) ) );

    const QString cpp = readRepoFile( QStringLiteral( "platform/qt/MainWindow.cpp" ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "m_pPlaybackQualityToolButtonMenu->addAction( ui->actionAutoHideEditPanelDuringPlayback );" ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "m_autoHideEditPanelState.enabled = playback_autohide_edit_panel::effectiveEnabledFromSettingsAndEnv();" ) ) );
    ASSERT_TRUE( cpp.contains( QStringLiteral( "m_autoHideEditPanelState.suppressedByScopeOption = scopesEnabled;" ) ) );

    const QString dockSlot = functionBody(
        cpp,
        QStringLiteral( "void MainWindow::on_dockWidgetEdit_visibilityChanged(bool visible)" ),
        QStringLiteral( "\n}" ) );
    ASSERT_FALSE( dockSlot.isEmpty() );
    ASSERT_TRUE( dockSlot.contains( QStringLiteral( "playback_autohide_edit_panel::onManualEditPanelVisibilityChanged( m_autoHideEditPanelState );" ) ) );
    const int captureAt = dockSlot.indexOf( QStringLiteral( "const bool wasProgrammatic = m_programmaticEditPanelToggle;" ) );
    const int clearAt = dockSlot.indexOf( QStringLiteral( "m_programmaticEditPanelToggle = false;" ) );
    const int processAt = dockSlot.indexOf( QStringLiteral( "if( !wasProgrammatic ) qApp->processEvents();" ) );
    ASSERT_TRUE( captureAt >= 0 );
    ASSERT_TRUE( clearAt > captureAt );
    ASSERT_TRUE( processAt > clearAt );

    const QString fullscreenSlot = functionBody(
        cpp,
        QStringLiteral( "void MainWindow::on_actionFullscreen_triggered( bool checked )" ),
        QStringLiteral( "void MainWindow::exportHandler( void )" ) );
    ASSERT_FALSE( fullscreenSlot.isEmpty() );
    ASSERT_TRUE( fullscreenSlot.contains( QStringLiteral( "playback_autohide_edit_panel::onFullscreenEntered(" ) ) );
    ASSERT_TRUE( fullscreenSlot.contains( QStringLiteral( "playback_autohide_edit_panel::shouldRestoreEditPanelOnFullscreenExit(" ) ) );

    const QString playToggleSlot = functionBody(
        cpp,
        QStringLiteral( "void MainWindow::on_actionPlay_toggled(bool checked)" ),
        QStringLiteral( "double MainWindow::playGateNativeFps() const" ) );
    ASSERT_FALSE( playToggleSlot.isEmpty() );
    const int syncAt = playToggleSlot.indexOf( QStringLiteral( "syncAutoHideEditPanelForPlayback( checked );" ) );
    const int debayerAt = playToggleSlot.indexOf( QStringLiteral( "selectDebayerAlgorithm();" ) );
    const int dualIsoAt = playToggleSlot.indexOf( QStringLiteral( "applyEffectiveDualIsoPlaybackSettings();" ) );
    ASSERT_TRUE( syncAt >= 0 );
    ASSERT_TRUE( debayerAt > syncAt );
    ASSERT_TRUE( dualIsoAt > debayerAt );
}
