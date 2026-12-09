/*!
 * \file ToggleSettingsDialog.cpp
 * \brief SETTINGS-MENU-ENV-TOGGLES-1: implementation of ToggleSettingsDialog.
 */

#include "ToggleSettingsDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>

using namespace app_toggle_settings;

namespace
{

QString timingBadgeStyle( ApplyTiming timing )
{
    if( timing == ApplyTiming::RestartRequired )
    {
        return QStringLiteral(
            "QLabel { color: #d9a05b; font-size: 11px; padding: 1px 6px; "
            "border: 1px solid rgba(217, 160, 91, 0.45); border-radius: 3px; }" );
    }
    return QStringLiteral(
        "QLabel { color: #7ec89b; font-size: 11px; padding: 1px 6px; "
        "border: 1px solid rgba(126, 200, 155, 0.45); border-radius: 3px; }" );
}

QString envBannerStyle()
{
    return QStringLiteral(
        "QLabel { color: #f0b849; background-color: rgba(240, 184, 73, 0.12); "
        "border: 1px solid rgba(240, 184, 73, 0.45); border-radius: 3px; "
        "padding: 2px 6px; font-size: 11px; }" );
}

QString errorBannerStyle()
{
    return QStringLiteral(
        "QLabel { color: #ff8a80; background-color: rgba(255, 82, 82, 0.14); "
        "border: 1px solid rgba(255, 82, 82, 0.55); border-radius: 3px; "
        "padding: 4px 8px; font-size: 12px; }" );
}

QString descriptionStyle()
{
    return QStringLiteral( "QLabel { color: palette(mid); font-size: 11px; }" );
}

} // namespace

ToggleSettingsDialog::ToggleSettingsDialog(
    QWidget * parent,
    const playback_backend::Probe * backendProbe,
    const playback_backend::Decision * backendDecision,
    const EnvLookup * envOverrideForTesting )
    : QDialog( parent )
{
    if( backendProbe )
    {
        m_hasBackendProbe = true;
        m_backendProbe = *backendProbe;
    }
    if( backendDecision )
    {
        m_hasBackendDecision = true;
        m_backendDecision = *backendDecision;
    }
    if( envOverrideForTesting )
    {
        m_hasCustomEnv = true;
        m_customEnv = *envOverrideForTesting;
    }

    setObjectName( QStringLiteral( "ToggleSettingsDialog" ) );
    setWindowTitle( tr( "Preferences — Playback & GPU Toggles" ) );
    setMinimumSize( 680, 520 );
    resize( 740, 580 );

    buildUi();
    populateFromSettings();
}

void ToggleSettingsDialog::buildUi()
{
    QVBoxLayout * rootLayout = new QVBoxLayout( this );
    rootLayout->setSpacing( 10 );

    QLabel * introLabel = new QLabel(
        tr( "Configure playback, GPU acceleration, display, preroll, audio, and CPU/SIMD options. "
            "Saved values persist across sessions. When a corresponding MLVAPP_* environment variable "
            "is set in the process environment, it overrides the saved setting and its control is locked." ),
        this );
    introLabel->setWordWrap( true );
    rootLayout->addWidget( introLabel );

    m_tabs = new QTabWidget( this );
    m_tabs->setObjectName( QStringLiteral( "toggleSettingsTabs" ) );
    const ToggleGroup groups[4] = {
        ToggleGroup::GpuPlayback,
        ToggleGroup::DisplayPresentation,
        ToggleGroup::PlaybackPipelineAudio,
        ToggleGroup::CpuSimdThreading
    };
    for( int i = 0; i < 4; ++i )
    {
        m_tabs->addTab( buildGroupTab( groups[i] ), tr( groupLabel( groups[i] ) ) );
    }
    rootLayout->addWidget( m_tabs, 1 );

    m_pendingEffectLabel = new QLabel( this );
    m_pendingEffectLabel->setObjectName( QStringLiteral( "labelPendingEffect" ) );
    m_pendingEffectLabel->setWordWrap( true );
    rootLayout->addWidget( m_pendingEffectLabel );

    m_saveErrorBanner = new QLabel( this );
    m_saveErrorBanner->setObjectName( QStringLiteral( "labelSaveErrorBanner" ) );
    m_saveErrorBanner->setWordWrap( true );
    m_saveErrorBanner->setStyleSheet( errorBannerStyle() );
    m_saveErrorBanner->setVisible( false );
    rootLayout->addWidget( m_saveErrorBanner );

    m_buttonBox = new QDialogButtonBox(
        QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Ok
            | QDialogButtonBox::Apply | QDialogButtonBox::Cancel,
        this );
    m_buttonBox->setObjectName( QStringLiteral( "toggleSettingsButtonBox" ) );

    if( QPushButton * resetBtn = m_buttonBox->button( QDialogButtonBox::RestoreDefaults ) )
    {
        resetBtn->setObjectName( QStringLiteral( "buttonResetToDefaults" ) );
        resetBtn->setText( tr( "Reset to Defaults" ) );
        connect( resetBtn, &QPushButton::clicked, this, &ToggleSettingsDialog::resetControlsToDefaults );
    }
    if( QPushButton * applyBtn = m_buttonBox->button( QDialogButtonBox::Apply ) )
    {
        applyBtn->setObjectName( QStringLiteral( "buttonApplyToggles" ) );
        connect( applyBtn, &QPushButton::clicked, this, [this]() { applyPendingChanges(); } );
    }
    connect( m_buttonBox, &QDialogButtonBox::accepted, this, [this]()
    {
        if( hasPendingChanges() || m_pendingResetToDefaults )
        {
            if( !applyPendingChanges() )
            {
                return; // Keep dialog open with error banner visible on persistence failure.
            }
        }
        accept();
    } );
    connect( m_buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject );

    rootLayout->addWidget( m_buttonBox );
}

QWidget * ToggleSettingsDialog::buildGroupTab( ToggleGroup group )
{
    QScrollArea * scroll = new QScrollArea( m_tabs );
    scroll->setWidgetResizable( true );
    scroll->setFrameShape( QFrame::NoFrame );

    QWidget * container = new QWidget( scroll );
    QVBoxLayout * layout = new QVBoxLayout( container );
    layout->setContentsMargins( 10, 10, 10, 10 );
    layout->setSpacing( 10 );

    int count = 0;
    const ToggleDescriptor * list = descriptors( &count );
    for( int i = 0; i < count; ++i )
    {
        const ToggleDescriptor & d = list[i];
        if( d.group != group ) continue;

        QFrame * card = new QFrame( container );
        card->setFrameShape( QFrame::StyledPanel );
        QVBoxLayout * cardLayout = new QVBoxLayout( card );
        cardLayout->setContentsMargins( 10, 8, 10, 8 );
        cardLayout->setSpacing( 4 );

        RowWidgets row;
        row.id = d.id;

        QHBoxLayout * headerRow = new QHBoxLayout();
        headerRow->setSpacing( 8 );

        const QString stableKey = QString::fromLatin1( d.stableKey );
        const QString controlName = QStringLiteral( "toggleControl_" ) + stableKey;
        const QString tip = QString::fromUtf8( d.description );

        if( d.kind == ValueKind::Bool )
        {
            QCheckBox * cb = new QCheckBox( tr( d.label ), card );
            cb->setObjectName( controlName );
            cb->setToolTip( tip );
            connect( cb, &QCheckBox::toggled, this, [this]( bool )
            {
                if( !m_populating )
                {
                    clearSaveError();
                    updatePendingStatusLabel();
                }
            } );
            headerRow->addWidget( cb, 1 );
            row.checkBox = cb;
            row.control = cb;
        }
        else if( d.kind == ValueKind::Enum )
        {
            QLabel * title = new QLabel( tr( d.label ), card );
            title->setToolTip( tip );
            QComboBox * combo = new QComboBox( card );
            combo->setObjectName( controlName );
            combo->setToolTip( tip );
            for( int optIdx = 0; optIdx < d.optionCount; ++optIdx )
            {
                const EnumOption & opt = d.options[optIdx];
                combo->addItem( tr( opt.label ), QString::fromLatin1( opt.token ) );
            }
            connect( combo, QOverload<int>::of( &QComboBox::currentIndexChanged ), this, [this]( int )
            {
                if( !m_populating )
                {
                    clearSaveError();
                    updatePendingStatusLabel();
                }
            } );
            headerRow->addWidget( title );
            headerRow->addWidget( combo, 1 );
            row.comboBox = combo;
            row.control = combo;
        }
        else
        {
            QLabel * title = new QLabel( tr( d.label ), card );
            title->setToolTip( tip );
            QSpinBox * spin = new QSpinBox( card );
            spin->setObjectName( controlName );
            spin->setToolTip( tip );
            spin->setRange( d.minInt, d.maxInt );
            if( d.id == ToggleId::PlaybackMaxThreads )
            {
                spin->setSpecialValueText( tr( "Auto (up to 16)" ) );
            }
            connect( spin, QOverload<int>::of( &QSpinBox::valueChanged ), this, [this]( int )
            {
                if( !m_populating )
                {
                    clearSaveError();
                    updatePendingStatusLabel();
                }
            } );
            headerRow->addWidget( title, 1 );
            headerRow->addWidget( spin );
            row.spinBox = spin;
            row.control = spin;
        }

        QLabel * timingLabel = new QLabel( tr( applyTimingLabel( d.timing ) ), card );
        timingLabel->setObjectName( QStringLiteral( "toggleTiming_" ) + stableKey );
        timingLabel->setStyleSheet( timingBadgeStyle( d.timing ) );
        headerRow->addWidget( timingLabel );
        cardLayout->addLayout( headerRow );

        QLabel * descLabel = new QLabel( tip, card );
        descLabel->setWordWrap( true );
        descLabel->setStyleSheet( descriptionStyle() );
        cardLayout->addWidget( descLabel );

        QLabel * envBanner = new QLabel( card );
        envBanner->setObjectName( QStringLiteral( "toggleEnvBanner_" ) + stableKey );
        envBanner->setWordWrap( true );
        envBanner->setStyleSheet( envBannerStyle() );
        envBanner->setVisible( false );
        cardLayout->addWidget( envBanner );
        row.envBanner = envBanner;

        m_rows.push_back( row );
        layout->addWidget( card );
    }

    layout->addStretch( 1 );
    scroll->setWidget( container );
    return scroll;
}

void ToggleSettingsDialog::populateFromSettings()
{
    m_populating = true;
    const EnvLookup env = m_hasCustomEnv ? m_customEnv : processEnvLookup();
    auto setStore = automation_settings::openAppSettings();
    QSettings & settings = *setStore;

    for( int i = 0; i < m_rows.size(); ++i )
    {
        RowWidgets & row = m_rows[i];
        const ToggleDescriptor & d = descriptor( row.id );
        row.resolved = resolve( row.id, settings, env );

        if( row.id == ToggleId::PlaybackBackend && row.comboBox )
        {
            // Manage transient "Environment (unmanaged)" display entry when externally overridden.
            const int envIdx = row.comboBox->findData( QStringLiteral( "environment" ) );
            if( row.resolved.isOverriddenByEnv && row.resolved.effectiveToken == QLatin1String( "environment" ) )
            {
                if( envIdx < 0 )
                {
                    row.comboBox->addItem( tr( "Environment (unmanaged)" ), QStringLiteral( "environment" ) );
                }
            }
            else if( envIdx >= 0 )
            {
                row.comboBox->removeItem( envIdx );
            }

            if( m_hasBackendProbe )
            {
                const playback_backend::Backend stored =
                    playback_backend::parseSetting( row.resolved.storedToken, nullptr );
                const playback_backend::Decision decision =
                    m_hasBackendDecision ? m_backendDecision : playback_backend::Decision();
                QStandardItemModel * model = qobject_cast<QStandardItemModel *>( row.comboBox->model() );
                for( int k = 0; k < playback_backend::kRowCount && k < row.comboBox->count(); ++k )
                {
                    const playback_backend::Row & bRow = playback_backend::kRows[k];
                    row.comboBox->setItemText( k, playback_backend::menuText( bRow, stored, decision, m_backendProbe ) );
                    if( model )
                    {
                        if( QStandardItem * item = model->item( k ) )
                        {
                            item->setEnabled( playback_backend::rowEnabled( bRow, stored, m_backendProbe ) );
                        }
                    }
                }
            }
        }

        if( row.spinBox )
        {
            const int effectiveMax = row.resolved.isOverriddenByEnv
                ? std::max( d.maxInt, row.resolved.effectiveInt )
                : d.maxInt;
            row.spinBox->setRange( d.minInt, effectiveMax );
        }

        QVariant uiVal;
        if( d.kind == ValueKind::Bool )
        {
            uiVal = row.resolved.effectiveBool;
        }
        else if( d.kind == ValueKind::Enum )
        {
            uiVal = row.resolved.effectiveToken;
        }
        else
        {
            uiVal = row.resolved.effectiveInt;
        }

        setControlValue( row, uiVal );
        row.initialUiValue = currentControlValue( row );

        if( row.resolved.isOverriddenByEnv )
        {
            if( row.control ) row.control->setEnabled( false );
            if( row.envBanner )
            {
                row.envBanner->setText( row.resolved.envOverrideDisplayText() );
                row.envBanner->setVisible( true );
            }
        }
        else
        {
            if( row.control ) row.control->setEnabled( true );
            if( row.envBanner )
            {
                row.envBanner->clear();
                row.envBanner->setVisible( false );
            }
        }
        row.forceWriteOnNextApply = false;
    }

    m_pendingResetToDefaults = false;
    m_populating = false;
    updatePendingStatusLabel();
}

QVariant ToggleSettingsDialog::currentControlValue( const RowWidgets & row ) const
{
    if( row.checkBox ) return QVariant( row.checkBox->isChecked() );
    if( row.comboBox ) return row.comboBox->currentData();
    if( row.spinBox ) return QVariant( row.spinBox->value() );
    return QVariant();
}

void ToggleSettingsDialog::setControlValue( RowWidgets & row, const QVariant & value )
{
    if( row.checkBox )
    {
        row.checkBox->setChecked( value.toBool() );
    }
    else if( row.comboBox )
    {
        const QString token = value.toString();
        const int idx = row.comboBox->findData( token );
        row.comboBox->setCurrentIndex( idx >= 0 ? idx : 0 );
    }
    else if( row.spinBox )
    {
        row.spinBox->setValue( value.toInt() );
    }
}

QVariant ToggleSettingsDialog::defaultUiValue( const ToggleDescriptor & d ) const
{
    if( d.kind == ValueKind::Bool ) return QVariant( d.defaultBool );
    if( d.kind == ValueKind::Enum ) return QVariant( QString::fromLatin1( d.defaultToken ) );
    return QVariant( d.defaultInt );
}

bool ToggleSettingsDialog::hasPendingChanges() const
{
    for( int i = 0; i < m_rows.size(); ++i )
    {
        const RowWidgets & row = m_rows[i];
        if( row.resolved.isOverriddenByEnv ) continue;
        if( row.forceWriteOnNextApply || currentControlValue( row ) != row.initialUiValue ) return true;
    }
    return false;
}

bool ToggleSettingsDialog::hasPendingRestartRequiredChanges() const
{
    for( int i = 0; i < m_rows.size(); ++i )
    {
        const RowWidgets & row = m_rows[i];
        if( row.resolved.isOverriddenByEnv ) continue;
        if( !row.forceWriteOnNextApply && currentControlValue( row ) == row.initialUiValue ) continue;
        if( descriptor( row.id ).timing == ApplyTiming::RestartRequired ) return true;
    }
    return false;
}

void ToggleSettingsDialog::showSaveError( const QString & message )
{
    if( !m_saveErrorBanner ) return;
    m_saveErrorBanner->setText( message );
    m_saveErrorBanner->setVisible( true );
}

void ToggleSettingsDialog::clearSaveError()
{
    if( !m_saveErrorBanner ) return;
    m_saveErrorBanner->clear();
    m_saveErrorBanner->setVisible( false );
}

void ToggleSettingsDialog::updatePendingStatusLabel()
{
    if( !m_pendingEffectLabel ) return;

    int envOverrideCount = 0;
    bool anyChanged = false;
    bool anyRestart = false;
    bool anyImmediate = false;

    for( int i = 0; i < m_rows.size(); ++i )
    {
        const RowWidgets & row = m_rows[i];
        if( row.resolved.isOverriddenByEnv )
        {
            ++envOverrideCount;
            continue;
        }
        if( row.forceWriteOnNextApply || currentControlValue( row ) != row.initialUiValue )
        {
            anyChanged = true;
            const ApplyTiming timing = descriptor( row.id ).timing;
            if( timing == ApplyTiming::RestartRequired ) anyRestart = true;
            else anyImmediate = true;
        }
    }

    if( QPushButton * applyBtn = m_buttonBox ? m_buttonBox->button( QDialogButtonBox::Apply ) : nullptr )
    {
        applyBtn->setEnabled( anyChanged || m_pendingResetToDefaults );
    }

    QString msg;
    if( !anyChanged && !m_pendingResetToDefaults )
    {
        msg = envOverrideCount > 0
            ? tr( "No unsaved changes. %1 toggle(s) currently overridden by environment variables." ).arg( envOverrideCount )
            : tr( "No unsaved changes." );
    }
    else if( anyRestart )
    {
        msg = tr( "Pending changes include settings marked 'Requires restart'; restart MLVApp after saving for those changes to take effect." );
    }
    else if( anyImmediate )
    {
        msg = tr( "Pending changes will take effect immediately (no restart required)." );
    }
    else
    {
        msg = tr( "Reset to defaults queued; click Apply or OK to clear stored overrides." );
    }
    m_pendingEffectLabel->setText( msg );
}

void ToggleSettingsDialog::resetControlsToDefaults()
{
    clearSaveError();
    m_populating = true;
    for( int i = 0; i < m_rows.size(); ++i )
    {
        RowWidgets & row = m_rows[i];
        if( row.resolved.isOverriddenByEnv ) continue;
        setControlValue( row, defaultUiValue( descriptor( row.id ) ) );
    }
    m_pendingResetToDefaults = true;
    m_populating = false;
    updatePendingStatusLabel();
}

bool ToggleSettingsDialog::applyPendingChanges()
{
    clearSaveError();

    auto setStore = automation_settings::openAppSettings();
    QSettings & settings = *setStore;

    // Snapshot ONLY the keys actually touched/staged by this Apply/Reset so a failed sync()
    // rolls back only mutated keys and never clobbers untouched concurrent edits in QSettings.
    struct StoredKeyBackup
    {
        QString key;
        bool had = false;
        QVariant value;
    };
    QVector<StoredKeyBackup> backup;
    auto snapshotKey = [&settings, &backup]( const QString & key )
    {
        StoredKeyBackup entry;
        entry.key = key;
        entry.had = settings.contains( entry.key );
        if( entry.had ) entry.value = settings.value( entry.key );
        backup.push_back( entry );
    };

    const bool hadReset = m_pendingResetToDefaults;
    bool anyStaged = false;
    bool anyRestart = false;
    QVector<bool> touchedRows( m_rows.size(), false );

    if( hadReset )
    {
        backup.reserve( kDescriptorCount );
        for( int i = 0; i < kDescriptorCount; ++i )
        {
            snapshotKey( QString::fromLatin1( kDescriptors[i].settingsKey ) );
        }
        stageResetAllToDefaults( settings );
        anyStaged = true;
    }

    for( int i = 0; i < m_rows.size(); ++i )
    {
        RowWidgets & row = m_rows[i];
        if( row.resolved.isOverriddenByEnv ) continue;

        const ToggleDescriptor & d = descriptor( row.id );
        const QVariant current = currentControlValue( row );
        const bool changed = ( current != row.initialUiValue );
        const bool forceRow = row.forceWriteOnNextApply;
        const bool differsFromDefault = ( current != defaultUiValue( d ) );
        const bool willWriteRow = ( hadReset && differsFromDefault ) || ( !hadReset && ( forceRow || changed ) );

        if( hadReset || willWriteRow )
        {
            touchedRows[i] = true;
        }

        if( ( changed || forceRow ) && d.timing == ApplyTiming::RestartRequired )
        {
            anyRestart = true;
        }

        if( willWriteRow )
        {
            if( !hadReset )
            {
                snapshotKey( QString::fromLatin1( d.settingsKey ) );
            }
            if( d.kind == ValueKind::Bool )
            {
                stageBoolSetting( row.id, current.toBool(), settings );
            }
            else if( d.kind == ValueKind::Enum )
            {
                stageTokenSetting( row.id, current.toString(), settings );
            }
            else
            {
                stageIntSetting( row.id, current.toInt(), settings );
            }
            anyStaged = true;
        }
    }

    auto rollbackCache = [&settings, &backup]()
    {
        for( int i = 0; i < backup.size(); ++i )
        {
            if( backup[i].had ) settings.setValue( backup[i].key, backup[i].value );
            else settings.remove( backup[i].key );
        }
    };

    if( !anyStaged )
    {
        m_pendingResetToDefaults = false;
        updatePendingStatusLabel();
        return true;
    }

    // Single atomic QSettings::sync() commit for the entire batch.
    bool syncOk = false;
    if( !m_simulateSaveFailureForTesting )
    {
        settings.sync();
        syncOk = ( settings.status() == QSettings::NoError );
    }

    if( !syncOk )
    {
#ifdef Q_OS_WIN
        const bool nativeRegistry = ( settings.format() == QSettings::NativeFormat );
#else
        const bool nativeRegistry = false;
#endif
        rollbackCache();
        setStore.reset();

        // Use a fresh QSettings instance for rollback sync() because QSettings::status()
        // latches the first error on an instance.
        bool rollbackClean = false;
        if( !nativeRegistry && !m_simulateRollbackFailureForTesting )
        {
            if( m_simulateSaveFailureForTesting )
            {
                rollbackClean = true;
            }
            else
            {
                auto rollbackStore = automation_settings::openAppSettings();
                QSettings & rollbackSettings = *rollbackStore;
                for( int i = 0; i < backup.size(); ++i )
                {
                    if( backup[i].had ) rollbackSettings.setValue( backup[i].key, backup[i].value );
                    else rollbackSettings.remove( backup[i].key );
                }
                rollbackSettings.sync();
                rollbackClean = ( rollbackSettings.status() == QSettings::NoError );
            }
        }
        else if( nativeRegistry && !m_simulateSaveFailureForTesting )
        {
            auto rollbackStore = automation_settings::openAppSettings();
            QSettings & rollbackSettings = *rollbackStore;
            for( int i = 0; i < backup.size(); ++i )
            {
                if( backup[i].had ) rollbackSettings.setValue( backup[i].key, backup[i].value );
                else rollbackSettings.remove( backup[i].key );
            }
            rollbackSettings.sync();
        }

        if( rollbackClean )
        {
            showSaveError( tr( "Failed to save settings; previous values restored." ) );
        }
        else
        {
            // Refresh baseline ONLY for rows touched by this failed save and mark ONLY those rows
            // for forced write on retry so:
            // - Switching a partially-written control back to its original value still writes cleanly.
            // - Untouched rows preserve concurrent edits to other keys and do not trigger false restart flags.
            const EnvLookup env = m_hasCustomEnv ? m_customEnv : processEnvLookup();
            auto actualStore = automation_settings::openAppSettings();
            QSettings & actualSettings = *actualStore;
            for( int i = 0; i < m_rows.size(); ++i )
            {
                RowWidgets & row = m_rows[i];
                if( row.resolved.isOverriddenByEnv || !touchedRows[i] ) continue;
                const ToggleDescriptor & d = descriptor( row.id );
                const ResolvedToggle actual = resolve( row.id, actualSettings, env );
                if( d.kind == ValueKind::Bool ) row.initialUiValue = actual.effectiveBool;
                else if( d.kind == ValueKind::Enum ) row.initialUiValue = actual.effectiveToken;
                else row.initialUiValue = actual.effectiveInt;
                row.forceWriteOnNextApply = true;
            }
            updatePendingStatusLabel();

            // Native Windows registry writes immediately per key, or rollback itself failed:
            // inform the user honestly and emit settingsApplied(false, /*partialWriteWarning*/true)
            // so MainWindow re-syncs immediate state from whatever is actually persisted in QSettings.
            showSaveError( tr( "Failed to save all settings cleanly (some changes may have been partially written) — please verify settings." ) );
            emit settingsApplied( false, true );
        }
        return false;
    }

    m_anyChangesApplied = true;
    if( anyRestart ) m_anyRestartRequiredApplied = true;
    populateFromSettings();
    emit settingsApplied( anyRestart, false );
    return true;
}

QWidget * ToggleSettingsDialog::controlForToggle( ToggleId id ) const
{
    for( int i = 0; i < m_rows.size(); ++i )
    {
        if( m_rows[i].id == id ) return m_rows[i].control;
    }
    return nullptr;
}

QLabel * ToggleSettingsDialog::envBannerForToggle( ToggleId id ) const
{
    for( int i = 0; i < m_rows.size(); ++i )
    {
        if( m_rows[i].id == id ) return m_rows[i].envBanner;
    }
    return nullptr;
}
