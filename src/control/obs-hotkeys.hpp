#pragma once

#include "automation/clip-exporter.hpp"
#include "automation/stinger-director.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace obs_pro_replay {

inline constexpr const char *kObsWebsocketVendorName = "obs-pro-replay";

/// Canonical OBS Hotkey identifiers for all obs-pro-replay operator actions.
enum class HotkeyId {
    ToggleRecording,
    MarkIn,
    MarkOut,
    QuickMark5s,
    QuickMark10s,
    QuickMark15s,
    QuickMark20s,
    Rollback3s,
    Rollback5s,
    Rollback10s,
    FrameStepBack,
    FrameStepForward,
    PlayPauseA,
    PlayPauseB,
    ToggleABLink,
    Speed25,
    Speed33,
    Speed50,
    Speed75,
    Speed100,
    SwitchAngleA1,
    SwitchAngleA2,
    SwitchAngleA3,
    SwitchAngleA4,
    SwitchAngleA5,
    SwitchAngleA6,
    SwitchAngleA7,
    SwitchAngleA8,
    SwitchAngleB1,
    SwitchAngleB2,
    SwitchAngleB3,
    SwitchAngleB4,
    SwitchAngleB5,
    SwitchAngleB6,
    SwitchAngleB7,
    SwitchAngleB8,
    PlayLastEvent,
    PlaySelectedEvent,
    NextEvent,
    PrevEvent,
    JumpToLive,
};

struct HotkeyDescriptor {
    HotkeyId id = HotkeyId::ToggleRecording;
    const char *name = "";
    const char *description = "";
};

using HotkeyTriggerCallback = std::function<void()>;

/// Host abstraction for registering OBS frontend hotkeys (implemented via libobs in plugin-main.cpp
/// and via an in-memory mock in unit tests).
class IObsHotkeyRegistrar {
public:
    virtual ~IObsHotkeyRegistrar() = default;

    virtual uint64_t register_hotkey(
        const std::string &name,
        const std::string &description,
        HotkeyTriggerCallback callback) = 0;

    virtual void unregister_hotkey(uint64_t handle) = 0;
};

using VendorRequestHandler = std::function<nlohmann::json(const nlohmann::json &request)>;

/// Optional runtime bridge to obs-websocket (implemented via libobs proc_handler lookup
/// "obs_websocket_api_get_ph" so obs-pro-replay.dll has zero link-time dependency on obs-websocket).
class IObsWebsocketBridge {
public:
    virtual ~IObsWebsocketBridge() = default;

    [[nodiscard]] virtual bool is_available() const = 0;
    virtual bool register_vendor(const std::string &vendor_name) = 0;
    virtual bool register_request(const std::string &request_type, VendorRequestHandler handler) = 0;
    virtual void unregister_all() = 0;
    virtual bool emit_event(const std::string &event_type, const nlohmann::json &event_data) = 0;
};

/// Shared runtime pointers needed by OBS Hotkeys, obs-websocket Vendor API, and OSC/HID Bridge.
struct ControlContext {
    MasterClock *clock = nullptr;
    ReplayEngine *engine = nullptr;
    SessionStore *session_store = nullptr;
    DualChannelController *dual_controller = nullptr;
    ChannelPlayer *player_a = nullptr;
    ChannelPlayer *player_b = nullptr;
    StingerDirector *stinger_director = nullptr;
    AudioProcessor *audio_processor = nullptr;
    ClipExporter *clip_exporter = nullptr;
    std::array<ChunkIndex *, kMaxCameraCount> camera_indices{};
    std::string session_id;
    std::function<void()> on_state_changed;
    std::function<void()> on_events_changed;
};

struct VendorEventRecord {
    std::string event_type;
    nlohmann::json data;
};

/// Unified OBS Hotkey registry + obs-websocket Vendor API controller.
/// All hotkey triggers and vendor mutations route through ReplayEngine's Command Bus.
class ObsHotkeysAndVendor {
public:
    using VendorEventListener = std::function<void(const std::string &event_type, const nlohmann::json &data)>;

    ObsHotkeysAndVendor();
    ~ObsHotkeysAndVendor();

    ObsHotkeysAndVendor(const ObsHotkeysAndVendor &) = delete;
    ObsHotkeysAndVendor &operator=(const ObsHotkeysAndVendor &) = delete;

    /// Returns the complete ordered catalog of all obs-pro-replay hotkeys.
    [[nodiscard]] static const std::vector<HotkeyDescriptor> &all_hotkeys();
    [[nodiscard]] static std::optional<HotkeyId> hotkey_id_from_name(std::string_view name);
    [[nodiscard]] static const char *hotkey_name(HotkeyId id) noexcept;

    /// Returns the complete ordered list of obs-websocket vendor request names.
    [[nodiscard]] static const std::vector<std::string> &all_vendor_requests();

    /// Configure runtime dependencies. Optionally installs the unified ReplayEngine command handler
    /// and attaches engine state/event listeners for automatic Vendor Event broadcasting.
    void set_context(ControlContext context, bool attach_engine_hooks = true);
    [[nodiscard]] const ControlContext &context() const noexcept { return context_; }

    void set_session_id(std::string session_id);

    /// Register / unregister all hotkeys through the supplied host registrar.
    size_t register_hotkeys(IObsHotkeyRegistrar *registrar);
    void unregister_hotkeys();
    [[nodiscard]] size_t registered_hotkey_count() const noexcept;

    /// Trigger a hotkey programmatically (dispatches through ReplayEngine Command Bus).
    CommandResult trigger_hotkey(HotkeyId id);
    CommandResult trigger_hotkey_by_name(std::string_view name);

    /// Selected event cursor used by PlaySelectedEvent / NextEvent / PrevEvent hotkeys.
    void set_selected_event_id(std::string event_id);
    [[nodiscard]] std::string selected_event_id() const;

    /// Attach an optional obs-websocket runtime bridge and register vendor "obs-pro-replay".
    /// Returns false safely when bridge is null or obs-websocket is unavailable.
    bool register_websocket_vendor(IObsWebsocketBridge *bridge);
    void unregister_websocket_vendor();
    [[nodiscard]] bool is_websocket_vendor_registered() const noexcept;

    /// Direct JSON routing entry point for obs-websocket Vendor Requests (also callable in unit tests).
    [[nodiscard]] nlohmann::json handle_vendor_request(
        const std::string &request_type,
        const nlohmann::json &request_data = nlohmann::json::object());

    /// Emit a named Vendor Event (ReplayStarted, EventCreated, ChannelStateChanged, AngleSwitched, PlaybackEnded).
    bool emit_vendor_event(const std::string &event_type, const nlohmann::json &event_data);

    /// Explicit helpers for external callers (e.g. playback end detection or REST server) to emit Vendor Events.
    void notify_replay_started(const std::string &reason, ReplayChannel channel = ReplayChannel::A, const std::string &event_id = {});
    void notify_event_created(const ReplayEventRecord &event);
    void notify_channel_state_changed(ReplayChannel channel, const std::string &action = {});
    void notify_angle_switched(ReplayChannel channel, uint32_t camera_id);
    void notify_playback_ended(ReplayChannel channel, const std::string &reason = "ended", const std::string &event_id = {});

    /// Subscribe to emitted Vendor Events (useful for diagnostics, WebSocket mirroring, and unit tests).
    void add_vendor_event_listener(VendorEventListener listener);

    /// Build JSON state snapshot matching REST GET /api/v1/state.
    [[nodiscard]] nlohmann::json build_state_json() const;
    [[nodiscard]] nlohmann::json build_channel_json(ReplayChannel ch) const;
    [[nodiscard]] nlohmann::json build_event_json(const ReplayEventRecord &ev) const;

    /// Execute a CommandResult through ReplayEngine Command Bus synchronously (if bus isn't started, pumps queue).
    CommandResult dispatch_engine_command(CommandType type, CommandPayload payload = {});

private:
    CommandResult execute_bus_command(const EngineCommand &cmd, EngineState current_state);
    CommandResult execute_custom_command(const CustomPayload &custom, EngineState current_state);

    std::optional<ReplayEventRecord> resolve_event_for_selection(int step_delta);
    CommandResult play_event_internal(
        const std::string &event_id,
        ReplayChannel ch,
        uint32_t camera_id,
        std::optional<double> speed,
        bool use_stinger,
        nlohmann::json *response_out = nullptr);

    nlohmann::json handle_req_get_state();
    nlohmann::json handle_req_start_recording();
    nlohmann::json handle_req_stop_recording();
    nlohmann::json handle_req_mark_in(const nlohmann::json &req);
    nlohmann::json handle_req_mark_out(const nlohmann::json &req);
    nlohmann::json handle_req_quick_mark(const nlohmann::json &req);
    nlohmann::json handle_req_channel_transport(const nlohmann::json &req);
    nlohmann::json handle_req_set_speed(const nlohmann::json &req);
    nlohmann::json handle_req_switch_angle(const nlohmann::json &req);
    nlohmann::json handle_req_play_event(const nlohmann::json &req);
    nlohmann::json handle_req_get_events(const nlohmann::json &req);
    nlohmann::json handle_req_set_bank(const nlohmann::json &req);
    nlohmann::json handle_req_delete_event(const nlohmann::json &req);
    nlohmann::json handle_req_patch_event(const nlohmann::json &req);
    nlohmann::json handle_req_trigger_hotkey(const nlohmann::json &req);

    static ReplayChannel parse_channel(const nlohmann::json &req, const char *key = "channel");
    static MarkSource parse_mark_source(const nlohmann::json &req);
    static std::vector<std::string> parse_string_array(const nlohmann::json &req, const char *key);

    mutable std::mutex mutex_;
    ControlContext context_{};
    IObsHotkeyRegistrar *hotkey_registrar_ = nullptr;
    std::vector<uint64_t> registered_hotkey_handles_;

    IObsWebsocketBridge *ws_bridge_ = nullptr;
    bool ws_vendor_registered_ = false;
    std::vector<VendorEventListener> vendor_event_listeners_;

    std::string selected_event_id_;
    bool engine_hooks_attached_ = false;
};

} // namespace obs_pro_replay
