#pragma once

#include "core/plugin-settings.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSpinBox>
#include <QStringList>
#include <QTabWidget>

#include <array>

namespace obs_pro_replay {

struct SettingsDialogOptions {
    QStringList available_video_sources;
    QStringList available_audio_sources;
    QStringList available_scenes;
    QStringList available_transitions;
};

/// Native Qt6 multi-tab settings window for obs-pro-replay:
/// Tab 1: Camera Bindings (1-8 OBS Sources, sync_offset_ms -500..+500ms, Audio Source & Audio Lock)
/// Tab 2: Encoding & Storage (Mode A Inherit+Smart GOP vs Mode B Custom HW NVENC/AMF/QSV/x264, Ring Buffer, Disk Reserve)
/// Tab 3: Transitions & Audio (Intro/Outro Stinger & Cut Point ms, Auto Return to Live, Slow-Mo Mute <0.75x, BGM)
/// Tab 4: Network & API (Listen IP default 127.0.0.1, LAN access mandatory 4-6 digit PIN, Port & Token)
class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    explicit SettingsDialog(
        const PluginSettings &initial_settings = PluginSettings::make_default(),
        const SettingsDialogOptions &options = {},
        QWidget *parent = nullptr);
    ~SettingsDialog() override = default;

    void set_available_options(const SettingsDialogOptions &options);
    void load_settings(const PluginSettings &settings);
    [[nodiscard]] PluginSettings collect_settings() const;

    /// Validate all tabs (including mandatory 4-6 digit PIN when LAN access is enabled).
    [[nodiscard]] bool validate_settings(QString *error_out = nullptr) const;

    /// Programmatic apply helper (returns false if validation fails).
    bool apply_settings();

    // Inspection helpers for unit tests
    [[nodiscard]] int tab_count() const;
    [[nodiscard]] QString validation_error_text() const;
    void set_lan_access_enabled(bool enabled);
    void set_pin_code(const QString &pin);
    void set_listen_port(uint16_t port);
    void set_osc_enabled(bool enabled);
    void set_osc_port(uint16_t port);
    void set_camera_sync_offset(uint32_t camera_id, int32_t offset_ms);
    void set_encoder_mode(EncoderProfileMode mode);

signals:
    void settingsApplied(const obs_pro_replay::PluginSettings &settings);

private slots:
    void on_encoder_mode_changed();
    void on_lan_access_toggled(bool checked);
    void on_network_field_changed();
    void on_browse_buffer_dir();
    void on_apply_clicked();
    void on_ok_clicked();

private:
    struct CameraRowWidgets {
        QCheckBox *enabled_check = nullptr;
        QComboBox *source_combo = nullptr;
        QSpinBox *sync_offset_spin = nullptr;
    };

    QWidget *build_cameras_tab();
    QWidget *build_encoding_storage_tab();
    QWidget *build_transitions_audio_tab();
    QWidget *build_network_api_tab();
    void update_network_validation_banner();

    SettingsDialogOptions options_{};
    QTabWidget *tabs_ = nullptr;
    QLabel *validation_banner_ = nullptr;

    // Tab 1: Cameras & Audio Lock
    std::array<CameraRowWidgets, kMaxCameraCount> camera_rows_{};
    QComboBox *audio_source_combo_ = nullptr;
    QComboBox *audio_mode_combo_ = nullptr;
    QComboBox *audio_lock_cam_combo_ = nullptr;

    // Tab 2: Encoding & Storage
    QRadioButton *mode_a_radio_ = nullptr;
    QRadioButton *mode_b_radio_ = nullptr;
    QGroupBox *mode_a_group_ = nullptr;
    QGroupBox *mode_b_group_ = nullptr;
    QCheckBox *smart_gop_check_ = nullptr;
    QComboBox *protected_gop_combo_ = nullptr;

    QComboBox *backend_combo_ = nullptr;
    QComboBox *codec_combo_ = nullptr;
    QComboBox *custom_gop_combo_ = nullptr;
    QSpinBox *max_b_frames_spin_ = nullptr;
    QComboBox *rate_control_combo_ = nullptr;
    QSpinBox *bitrate_kbps_spin_ = nullptr;
    QSpinBox *qp_level_spin_ = nullptr;
    QSpinBox *gpu_index_spin_ = nullptr;
    QSpinBox *override_width_spin_ = nullptr;
    QSpinBox *override_height_spin_ = nullptr;

    QLineEdit *buffer_dir_edit_ = nullptr;
    QComboBox *container_combo_ = nullptr;
    QSpinBox *ring_minutes_spin_ = nullptr;
    QDoubleSpinBox *disk_reserve_spin_ = nullptr;

    // Tab 3: Transitions & Audio
    QCheckBox *stinger_enabled_check_ = nullptr;
    QComboBox *intro_stinger_combo_ = nullptr;
    QComboBox *replay_scene_combo_ = nullptr;
    QSpinBox *cut_point_spin_ = nullptr;
    QComboBox *outro_stinger_combo_ = nullptr;
    QSpinBox *outro_lead_spin_ = nullptr;
    QCheckBox *auto_return_live_check_ = nullptr;
    QComboBox *live_scene_combo_ = nullptr;

    QCheckBox *mute_slowmo_check_ = nullptr;
    QDoubleSpinBox *mute_threshold_spin_ = nullptr;
    QCheckBox *bgm_toggle_check_ = nullptr;
    QDoubleSpinBox *bgm_gain_spin_ = nullptr;
    QCheckBox *bgm_replaces_check_ = nullptr;
    QDoubleSpinBox *fade_ms_spin_ = nullptr;

    // Tab 4: Network & API + OSC/HID External Control
    QLineEdit *listen_ip_edit_ = nullptr;
    QSpinBox *port_spin_ = nullptr;
    QCheckBox *lan_access_check_ = nullptr;
    QLineEdit *pin_code_edit_ = nullptr;
    QLineEdit *auth_token_edit_ = nullptr;
    QSpinBox *ws_tick_hz_spin_ = nullptr;
    QLabel *pin_hint_label_ = nullptr;
    QCheckBox *osc_enabled_check_ = nullptr;
    QSpinBox *osc_port_spin_ = nullptr;
    QSpinBox *coalesce_interval_spin_ = nullptr;
    QCheckBox *hid_shuttle_check_ = nullptr;

    QPushButton *apply_btn_ = nullptr;
    QPushButton *ok_btn_ = nullptr;
    QPushButton *cancel_btn_ = nullptr;
};

} // namespace obs_pro_replay
