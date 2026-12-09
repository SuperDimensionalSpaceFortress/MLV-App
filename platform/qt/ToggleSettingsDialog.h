/*!
 * \file ToggleSettingsDialog.h
 * \brief SETTINGS-MENU-ENV-TOGGLES-1: Preferences dialog exposing owner-facing
 *        playback, GPU, display, pipeline, audio, and CPU/SIMD toggles backed by
 *        AppToggleSettings.h.
 */

#ifndef TOGGLESETTINGSDIALOG_H
#define TOGGLESETTINGSDIALOG_H

#include "AppToggleSettings.h"

#include <QDialog>
#include <QVariant>
#include <QVector>

#include <functional>

class QCheckBox;
class QComboBox;
class QDialogButtonBox;
class QLabel;
class QSpinBox;
class QTabWidget;
class QWidget;

class ToggleSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ToggleSettingsDialog(
        QWidget * parent = nullptr,
        const playback_backend::Probe * backendProbe = nullptr,
        const playback_backend::Decision * backendDecision = nullptr,
        const app_toggle_settings::EnvLookup * envOverrideForTesting = nullptr );

    ~ToggleSettingsDialog() override = default;

    bool anyRestartRequiredApplied() const { return m_anyRestartRequiredApplied; }
    bool anyChangesApplied() const { return m_anyChangesApplied; }
    bool hasPendingChanges() const;
    bool hasPendingRestartRequiredChanges() const;

    QWidget * controlForToggle( app_toggle_settings::ToggleId id ) const;
    QLabel * envBannerForToggle( app_toggle_settings::ToggleId id ) const;
    QLabel * saveErrorBanner() const { return m_saveErrorBanner; }

    /*! Test-only seams: simulate QSettings sync and rollback failures without mutating host ACLs. */
    void setSimulateSaveFailureForTesting( bool fail ) { m_simulateSaveFailureForTesting = fail; }
    void setSimulateRollbackFailureForTesting( bool fail ) { m_simulateRollbackFailureForTesting = fail; }

public slots:
    void resetControlsToDefaults();
    bool applyPendingChanges();

signals:
    void settingsApplied( bool anyRestartRequired, bool partialWriteWarning );

private:
    struct RowWidgets
    {
        app_toggle_settings::ToggleId id = app_toggle_settings::ToggleId::PlaybackBackend;
        app_toggle_settings::ResolvedToggle resolved;
        QWidget * control = nullptr;
        QCheckBox * checkBox = nullptr;
        QComboBox * comboBox = nullptr;
        QSpinBox * spinBox = nullptr;
        QLabel * envBanner = nullptr;
        QVariant initialUiValue;
    };

    void buildUi();
    QWidget * buildGroupTab( app_toggle_settings::ToggleGroup group );
    void populateFromSettings();
    QVariant currentControlValue( const RowWidgets & row ) const;
    void setControlValue( RowWidgets & row, const QVariant & value );
    QVariant defaultUiValue( const app_toggle_settings::ToggleDescriptor & d ) const;
    void updatePendingStatusLabel();
    void showSaveError( const QString & message );
    void clearSaveError();

    bool m_hasBackendProbe = false;
    playback_backend::Probe m_backendProbe;
    bool m_hasBackendDecision = false;
    playback_backend::Decision m_backendDecision;
    bool m_hasCustomEnv = false;
    app_toggle_settings::EnvLookup m_customEnv;

    QTabWidget * m_tabs = nullptr;
    QLabel * m_pendingEffectLabel = nullptr;
    QLabel * m_saveErrorBanner = nullptr;
    QDialogButtonBox * m_buttonBox = nullptr;
    QVector<RowWidgets> m_rows;

    bool m_populating = false;
    bool m_pendingResetToDefaults = false;
    bool m_forceWriteAllOnNextApply = false;
    bool m_anyChangesApplied = false;
    bool m_anyRestartRequiredApplied = false;
    bool m_simulateSaveFailureForTesting = false;
    bool m_simulateRollbackFailureForTesting = false;
};

#endif // TOGGLESETTINGSDIALOG_H
