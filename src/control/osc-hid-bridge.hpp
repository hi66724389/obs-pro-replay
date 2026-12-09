#pragma once

#include "control/obs-hotkeys.hpp"
#include "core/plugin-settings.hpp"
#include "core/replay-engine.hpp"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QUdpSocket>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace obs_pro_replay {

inline constexpr uint16_t kDefaultOscPort = 18422;

using OscArg = std::variant<int32_t, float, double, std::string, bool>;

struct OscMessage {
    std::string address;
    std::vector<OscArg> args;
};

struct HidShuttleReport {
    /// Shuttle ring detent in [-7, +7] (0 = center stop).
    int8_t shuttle_detent = 0;
    /// Wrapping 8-bit jog wheel encoder counter [0..255].
    uint8_t jog_counter = 0;
    /// 16-bit button bitmask (bits 0..14 for Contour ShuttlePRO v2).
    uint16_t buttons_mask = 0;
};

enum class HidButtonActionKind {
    None,
    TriggerHotkey,
    ToggleActiveChannel,
};

struct HidButtonBinding {
    HidButtonActionKind kind = HidButtonActionKind::None;
    HotkeyId hotkey = HotkeyId::PlayPauseA;
};

struct HidShuttleProfile {
    /// Mapping from shuttle detent [-7..+7] (index = detent + 7) to playback/shuttle rate [-4.0..+4.0].
    std::array<double, 15> detent_rates = {
        -4.0, -3.0, -2.0, -1.0, -0.75, -0.5, -0.25,
        0.0,
        0.25, 0.5, 0.75, 1.0, 2.0, 3.0, 4.0,
    };
    /// Programmable button map (button index 0..15).
    std::map<uint8_t, HidButtonBinding> button_bindings;
    /// Minimum interval in ms before the same button can re-trigger (software debounce).
    int64_t button_debounce_ms = 35;

    [[nodiscard]] static HidShuttleProfile make_shuttle_pro_v2_default();
    [[nodiscard]] double rate_for_detent(int8_t detent) const noexcept;
};

struct OscHidStats {
    uint64_t osc_packets_received = 0;
    uint64_t osc_messages_parsed = 0;
    uint64_t osc_parse_errors = 0;
    uint64_t jog_inputs_received = 0;
    uint64_t jog_commands_dispatched = 0;
    uint64_t speed_inputs_received = 0;
    uint64_t speed_commands_dispatched = 0;
    uint64_t shuttle_inputs_received = 0;
    uint64_t shuttle_commands_dispatched = 0;
    uint64_t immediate_commands_dispatched = 0;
    uint64_t hid_reports_processed = 0;
    uint64_t hid_button_triggers = 0;
};

/// UDP OSC Listener (QUdpSocket, default port 18422) + Command Coalescer + USB HID ShuttlePRO bridge.
/// Coalesces high-frequency jog wheel pulses (net step accumulation) and T-Bar/shuttle continuous
/// axis updates (latest value wins per coalesce window) before dispatching to ReplayEngine Command Bus.
class OscHidBridge : public QObject {
    Q_OBJECT

public:
    explicit OscHidBridge(QObject *parent = nullptr);
    ~OscHidBridge() override;

    void set_engine(ReplayEngine *engine);
    void set_hotkey_controller(ObsHotkeysAndVendor *controller);
    void set_hid_profile(HidShuttleProfile profile);
    [[nodiscard]] const HidShuttleProfile &hid_profile() const noexcept { return hid_profile_; }

    /// Active target channel for HID shuttle/jog controls (default Channel A).
    void set_hid_active_channel(ReplayChannel channel);
    [[nodiscard]] ReplayChannel hid_active_channel() const noexcept { return hid_active_channel_; }

    /// Start/stop UDP OSC listener + coalesce timer using OscHidSettings.
    bool start(const OscHidSettings &settings, QString *error_out = nullptr);
    void stop();

    [[nodiscard]] bool is_osc_listening() const noexcept;
    [[nodiscard]] uint16_t bound_osc_port() const noexcept;
    [[nodiscard]] const OscHidSettings &settings() const noexcept { return settings_; }
    [[nodiscard]] OscHidStats stats() const noexcept { return stats_; }
    void reset_stats() noexcept { stats_ = OscHidStats{}; }

    /// Process a raw OSC UDP datagram directly (also used by unit tests).
    bool process_osc_datagram(const QByteArray &datagram);

    /// Process a parsed OSC message directly.
    bool handle_osc_message(const OscMessage &msg);

    /// Feed a parsed or raw Contour ShuttlePRO v2 5-byte HID report.
    /// `now_ms` can be supplied explicitly in tests for deterministic button debouncing.
    bool feed_hid_report(const HidShuttleReport &report, std::optional<int64_t> now_ms = std::nullopt);
    bool feed_raw_shuttle_pro_report(const uint8_t *data, size_t size, std::optional<int64_t> now_ms = std::nullopt);

    /// Flush all coalesced Jog/Speed/Shuttle commands immediately to ReplayEngine Command Bus.
    /// Returns the number of commands dispatched during this flush.
    size_t flush_coalesced();

    /// Standard OSC 1.0 packet parser & encoder helpers.
    [[nodiscard]] static bool parse_osc_packet(const QByteArray &packet, std::vector<OscMessage> &out_messages);
    [[nodiscard]] static QByteArray encode_osc_message(const std::string &address, const std::vector<OscArg> &args = {});
    [[nodiscard]] static QByteArray encode_osc_bundle(const std::vector<QByteArray> &elements, uint64_t timetag = 1);

    /// Standard 5-byte Contour ShuttlePRO v2 HID report parser & 8-bit wrapping jog delta helper.
    [[nodiscard]] static std::optional<HidShuttleReport> parse_shuttle_pro_v2_report(const uint8_t *data, size_t size);
    [[nodiscard]] static int32_t compute_wrapping_jog_delta(uint8_t previous_counter, uint8_t current_counter) noexcept;

signals:
    void oscMessageReceived(const QString &address);
    void coalescedFlushCompleted(int dispatched_count);

private slots:
    void on_udp_ready_read();
    void on_coalesce_timer();

private:
    static bool parse_osc_message_bytes(const char *data, size_t size, OscMessage &out_msg);
    static std::optional<double> osc_arg_as_double(const OscArg &arg);
    static std::optional<int64_t> osc_arg_as_int(const OscArg &arg);

    void enqueue_jog(ReplayChannel ch, int64_t delta);
    void enqueue_speed(ReplayChannel ch, double speed);
    void enqueue_shuttle(ReplayChannel ch, double rate);
    void dispatch_to_engine(CommandType type, CommandPayload payload);

    static int64_t current_steady_ms();

    struct PendingChannelCoalesce {
        int64_t jog_delta = 0;
        bool has_jog = false;
        std::optional<double> speed;
        std::optional<double> shuttle_rate;
    };

    QUdpSocket udp_socket_;
    QTimer coalesce_timer_;
    OscHidSettings settings_{};

    ReplayEngine *engine_ = nullptr;
    ObsHotkeysAndVendor *hotkey_controller_ = nullptr;

    std::array<PendingChannelCoalesce, 2> pending_{};
    OscHidStats stats_{};

    // HID Shuttle runtime tracking
    HidShuttleProfile hid_profile_ = HidShuttleProfile::make_shuttle_pro_v2_default();
    ReplayChannel hid_active_channel_ = ReplayChannel::A;
    bool hid_initialized_ = false;
    uint8_t hid_last_jog_counter_ = 0;
    int8_t hid_last_shuttle_detent_ = 0;
    uint16_t hid_last_buttons_mask_ = 0;
    std::array<int64_t, 16> hid_last_button_press_ms_{};
};

} // namespace obs_pro_replay
