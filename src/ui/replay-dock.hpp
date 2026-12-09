#pragma once

#include "automation/stinger-director.hpp"
#include "control/api-server.hpp"
#include "core/master-clock.hpp"
#include "core/plugin-settings.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"

#include <QFrame>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QString>
#include <QTableWidget>
#include <QTimer>
#include <QWidget>

#include <array>
#include <functional>
#include <string>

namespace obs_pro_replay {

struct ReplayDockContext {
    MasterClock *clock = nullptr;
    ReplayEngine *engine = nullptr;
    SessionStore *session_store = nullptr;
    DualChannelController *dual_controller = nullptr;
    ChannelPlayer *player_a = nullptr;
    ChannelPlayer *player_b = nullptr;
    StingerDirector *stinger_director = nullptr;
    AudioProcessor *audio_processor = nullptr;
    ApiServer *api_server = nullptr;
    std::string session_id;

    std::function<ApiTelemetrySnapshot()> telemetry_provider;
    std::function<CrashRecoveryResult()> recovery_handler;
};

/// Native Qt6 OBS Dock widget for obs-pro-replay.
/// Top bar: Recording switch, large SMPTE timecode, disk free/est time, CAM1-8 drop indicators, GPU load.
/// Middle zone: A/B channel status & ON-AIR red Tally, Quick Mark (-5s/-10s/-15s), Play Last Event, speed buttons, compact event table.
/// Bottom bar: Web UI URL / QR Code button, Settings button, and one-click Crash Recovery banner.
class ReplayDock : public QWidget {
    Q_OBJECT

public:
    explicit ReplayDock(QWidget *parent = nullptr);
    ~ReplayDock() override;

    void set_context(ReplayDockContext context);
    void set_web_ui_url(const QString &url, bool pin_required = false);
    void set_dirty_session_available(bool available);

    /// Force an immediate UI refresh (useful in unit tests and after external API mutations).
    void refresh_all();
    void refresh_events();

    // Accessors & programmatic helpers for headless Qt tests
    [[nodiscard]] QString timecode_text() const;
    [[nodiscard]] QString disk_status_text() const;
    [[nodiscard]] int gpu_load_percent() const;
    [[nodiscard]] bool is_recording_checked() const;
    [[nodiscard]] bool is_channel_a_on_air() const;
    [[nodiscard]] bool is_channel_b_on_air() const;
    [[nodiscard]] bool is_recovery_banner_visible() const;
    [[nodiscard]] int event_row_count() const;
    [[nodiscard]] QString web_ui_url() const { return web_ui_url_; }

    void click_recording_toggle();
    void click_quick_mark(double seconds);
    void click_play_last_event();
    void click_speed_preset(double speed);
    void click_open_settings();
    void click_crash_recovery();

signals:
    void recordingToggled(bool recording);
    void quickMarkTriggered(double duration_sec);
    void playLastEventRequested(const QString &event_id);
    void speedSelected(double speed);
    void openSettingsRequested();
    void openWebUiRequested(const QString &url);
    void crashRecoveryCompleted(bool ok, int restored_events);

private slots:
    void on_refresh_timer();
    void on_recording_button_clicked();
    void on_play_last_event_clicked();
    void on_play_pause_clicked();
    void on_event_table_double_clicked(int row, int column);
    void on_open_web_ui_clicked();
    void on_open_settings_clicked();
    void on_crash_recovery_clicked();

private:
    void setup_ui();
    void update_status_bar();
    void update_channels_and_tally();
    void update_camera_drop_lamps(const ApiTelemetrySnapshot &tele);
    void play_event_by_id(const std::string &event_id);
    void show_web_ui_qr_dialog();

    ReplayDockContext context_{};
    QTimer refresh_timer_;
    QString web_ui_url_ = QStringLiteral("http://127.0.0.1:8990");
    bool pin_required_ = false;
    bool dirty_session_override_ = false;
    bool has_dirty_override_ = false;

    // Top status bar
    QPushButton *rec_btn_ = nullptr;
    QLabel *timecode_label_ = nullptr;
    QLabel *disk_label_ = nullptr;
    QProgressBar *gpu_bar_ = nullptr;
    QLabel *gpu_label_ = nullptr;
    std::array<QLabel *, kMaxCameraCount> cam_drop_lamps_{};

    // Middle control zone
    QLabel *ch_a_tally_ = nullptr;
    QLabel *ch_a_info_ = nullptr;
    QLabel *ch_b_tally_ = nullptr;
    QLabel *ch_b_info_ = nullptr;
    QPushButton *qm5_btn_ = nullptr;
    QPushButton *qm10_btn_ = nullptr;
    QPushButton *qm15_btn_ = nullptr;
    QPushButton *play_last_btn_ = nullptr;
    QPushButton *play_pause_btn_ = nullptr;
    QPushButton *speed_025_btn_ = nullptr;
    QPushButton *speed_050_btn_ = nullptr;
    QPushButton *speed_075_btn_ = nullptr;
    QPushButton *speed_100_btn_ = nullptr;
    QTableWidget *events_table_ = nullptr;

    // Bottom bar & Crash Recovery banner
    QFrame *recovery_banner_ = nullptr;
    QLabel *recovery_label_ = nullptr;
    QPushButton *recovery_btn_ = nullptr;
    QPushButton *web_ui_btn_ = nullptr;
    QPushButton *settings_btn_ = nullptr;
};

} // namespace obs_pro_replay
