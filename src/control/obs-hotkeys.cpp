#include "control/obs-hotkeys.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace obs_pro_replay {

namespace {

uint32_t channel_to_index(ReplayChannel ch) noexcept {
    return ch == ReplayChannel::B ? 1u : 0u;
}

ReplayChannel index_to_channel(uint32_t idx) noexcept {
    return idx == 1u ? ReplayChannel::B : ReplayChannel::A;
}

const char *channel_letter(ReplayChannel ch) noexcept {
    return ch == ReplayChannel::B ? "B" : "A";
}

} // namespace

ObsHotkeysAndVendor::ObsHotkeysAndVendor() = default;

ObsHotkeysAndVendor::~ObsHotkeysAndVendor() {
    unregister_hotkeys();
    unregister_websocket_vendor();
}

const std::vector<HotkeyDescriptor> &ObsHotkeysAndVendor::all_hotkeys() {
    static const std::vector<HotkeyDescriptor> kHotkeys = {
        {HotkeyId::ToggleRecording, "obs_pro_replay.toggle_recording", "OBS Pro Replay: Start/Stop Recording"},
        {HotkeyId::MarkIn, "obs_pro_replay.mark_in", "OBS Pro Replay: Mark In"},
        {HotkeyId::MarkOut, "obs_pro_replay.mark_out", "OBS Pro Replay: Mark Out"},
        {HotkeyId::QuickMark5s, "obs_pro_replay.quick_mark_5s", "OBS Pro Replay: Quick Mark 5s"},
        {HotkeyId::QuickMark10s, "obs_pro_replay.quick_mark_10s", "OBS Pro Replay: Quick Mark 10s"},
        {HotkeyId::QuickMark15s, "obs_pro_replay.quick_mark_15s", "OBS Pro Replay: Quick Mark 15s"},
        {HotkeyId::QuickMark20s, "obs_pro_replay.quick_mark_20s", "OBS Pro Replay: Quick Mark 20s"},
        {HotkeyId::Rollback3s, "obs_pro_replay.rollback_3s", "OBS Pro Replay: Rollback -3s"},
        {HotkeyId::Rollback5s, "obs_pro_replay.rollback_5s", "OBS Pro Replay: Rollback -5s"},
        {HotkeyId::Rollback10s, "obs_pro_replay.rollback_10s", "OBS Pro Replay: Rollback -10s"},
        {HotkeyId::FrameStepBack, "obs_pro_replay.frame_step_back", "OBS Pro Replay: Frame -1"},
        {HotkeyId::FrameStepForward, "obs_pro_replay.frame_step_forward", "OBS Pro Replay: Frame +1"},
        {HotkeyId::PlayPauseA, "obs_pro_replay.play_pause_a", "OBS Pro Replay: Play/Pause Channel A"},
        {HotkeyId::PlayPauseB, "obs_pro_replay.play_pause_b", "OBS Pro Replay: Play/Pause Channel B"},
        {HotkeyId::ToggleABLink, "obs_pro_replay.toggle_ab_link", "OBS Pro Replay: Toggle A/B Link"},
        {HotkeyId::Speed25, "obs_pro_replay.speed_25", "OBS Pro Replay: Speed 25%"},
        {HotkeyId::Speed33, "obs_pro_replay.speed_33", "OBS Pro Replay: Speed 33%"},
        {HotkeyId::Speed50, "obs_pro_replay.speed_50", "OBS Pro Replay: Speed 50%"},
        {HotkeyId::Speed75, "obs_pro_replay.speed_75", "OBS Pro Replay: Speed 75%"},
        {HotkeyId::Speed100, "obs_pro_replay.speed_100", "OBS Pro Replay: Speed 100%"},
        {HotkeyId::SwitchAngleA1, "obs_pro_replay.switch_angle_a_1", "OBS Pro Replay: Switch Channel A to CAM1"},
        {HotkeyId::SwitchAngleA2, "obs_pro_replay.switch_angle_a_2", "OBS Pro Replay: Switch Channel A to CAM2"},
        {HotkeyId::SwitchAngleA3, "obs_pro_replay.switch_angle_a_3", "OBS Pro Replay: Switch Channel A to CAM3"},
        {HotkeyId::SwitchAngleA4, "obs_pro_replay.switch_angle_a_4", "OBS Pro Replay: Switch Channel A to CAM4"},
        {HotkeyId::SwitchAngleA5, "obs_pro_replay.switch_angle_a_5", "OBS Pro Replay: Switch Channel A to CAM5"},
        {HotkeyId::SwitchAngleA6, "obs_pro_replay.switch_angle_a_6", "OBS Pro Replay: Switch Channel A to CAM6"},
        {HotkeyId::SwitchAngleA7, "obs_pro_replay.switch_angle_a_7", "OBS Pro Replay: Switch Channel A to CAM7"},
        {HotkeyId::SwitchAngleA8, "obs_pro_replay.switch_angle_a_8", "OBS Pro Replay: Switch Channel A to CAM8"},
        {HotkeyId::SwitchAngleB1, "obs_pro_replay.switch_angle_b_1", "OBS Pro Replay: Switch Channel B to CAM1"},
        {HotkeyId::SwitchAngleB2, "obs_pro_replay.switch_angle_b_2", "OBS Pro Replay: Switch Channel B to CAM2"},
        {HotkeyId::SwitchAngleB3, "obs_pro_replay.switch_angle_b_3", "OBS Pro Replay: Switch Channel B to CAM3"},
        {HotkeyId::SwitchAngleB4, "obs_pro_replay.switch_angle_b_4", "OBS Pro Replay: Switch Channel B to CAM4"},
        {HotkeyId::SwitchAngleB5, "obs_pro_replay.switch_angle_b_5", "OBS Pro Replay: Switch Channel B to CAM5"},
        {HotkeyId::SwitchAngleB6, "obs_pro_replay.switch_angle_b_6", "OBS Pro Replay: Switch Channel B to CAM6"},
        {HotkeyId::SwitchAngleB7, "obs_pro_replay.switch_angle_b_7", "OBS Pro Replay: Switch Channel B to CAM7"},
        {HotkeyId::SwitchAngleB8, "obs_pro_replay.switch_angle_b_8", "OBS Pro Replay: Switch Channel B to CAM8"},
        {HotkeyId::PlayLastEvent, "obs_pro_replay.play_last_event", "OBS Pro Replay: Play Last Event"},
        {HotkeyId::PlaySelectedEvent, "obs_pro_replay.play_selected_event", "OBS Pro Replay: Play Selected Event"},
        {HotkeyId::NextEvent, "obs_pro_replay.next_event", "OBS Pro Replay: Next Event"},
        {HotkeyId::PrevEvent, "obs_pro_replay.prev_event", "OBS Pro Replay: Previous Event"},
        {HotkeyId::JumpToLive, "obs_pro_replay.jump_to_live", "OBS Pro Replay: Jump to Live"},
    };
    return kHotkeys;
}

std::optional<HotkeyId> ObsHotkeysAndVendor::hotkey_id_from_name(std::string_view name) {
    for (const auto &desc : all_hotkeys()) {
        if (name == desc.name) {
            return desc.id;
        }
    }
    return std::nullopt;
}

const char *ObsHotkeysAndVendor::hotkey_name(HotkeyId id) noexcept {
    for (const auto &desc : all_hotkeys()) {
        if (desc.id == id) {
            return desc.name;
        }
    }
    return "";
}

const std::vector<std::string> &ObsHotkeysAndVendor::all_vendor_requests() {
    static const std::vector<std::string> kRequests = {
        "GetState",
        "StartRecording",
        "StopRecording",
        "MarkIn",
        "MarkOut",
        "QuickMark",
        "ChannelTransport",
        "SetSpeed",
        "SwitchAngle",
        "PlayEvent",
        "GetEvents",
        "SetBank",
        "DeleteEvent",
        "PatchEvent",
        "TriggerHotkey",
    };
    return kRequests;
}

void ObsHotkeysAndVendor::set_context(ControlContext context, bool attach_engine_hooks) {
    ReplayEngine *engine_to_hook = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool engine_changed = (context_.engine != context.engine);
        context_ = std::move(context);
        if (attach_engine_hooks && context_.engine != nullptr && (engine_changed || !engine_hooks_attached_)) {
            engine_to_hook = context_.engine;
            engine_hooks_attached_ = true;
        }
    }

    if (engine_to_hook != nullptr) {
        engine_to_hook->set_command_handler(
            [this](const EngineCommand &cmd, EngineState current_state) {
                return execute_bus_command(cmd, current_state);
            });

        engine_to_hook->add_state_listener(
            [this](EngineState previous, EngineState current) {
                if (current == EngineState::Recording && previous != EngineState::Recording) {
                    notify_replay_started("recording_started", ReplayChannel::A);
                }
            });

        engine_to_hook->add_event_created_listener(
            [this](const ReplayEventRecord &event) {
                set_selected_event_id(event.event_id);
                notify_event_created(event);
            });
    }
}

void ObsHotkeysAndVendor::set_session_id(std::string session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    context_.session_id = std::move(session_id);
}

size_t ObsHotkeysAndVendor::register_hotkeys(IObsHotkeyRegistrar *registrar) {
    unregister_hotkeys();
    if (registrar == nullptr) {
        return 0;
    }

    hotkey_registrar_ = registrar;
    const auto &catalog = all_hotkeys();
    registered_hotkey_handles_.reserve(catalog.size());
    for (const auto &desc : catalog) {
        const HotkeyId id = desc.id;
        const uint64_t handle = registrar->register_hotkey(
            desc.name,
            desc.description,
            [this, id]() { (void)trigger_hotkey(id); });
        registered_hotkey_handles_.push_back(handle);
    }
    return registered_hotkey_handles_.size();
}

void ObsHotkeysAndVendor::unregister_hotkeys() {
    if (hotkey_registrar_ != nullptr) {
        for (uint64_t handle : registered_hotkey_handles_) {
            hotkey_registrar_->unregister_hotkey(handle);
        }
    }
    registered_hotkey_handles_.clear();
    hotkey_registrar_ = nullptr;
}

size_t ObsHotkeysAndVendor::registered_hotkey_count() const noexcept {
    return registered_hotkey_handles_.size();
}

void ObsHotkeysAndVendor::set_selected_event_id(std::string event_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    selected_event_id_ = std::move(event_id);
}

std::string ObsHotkeysAndVendor::selected_event_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return selected_event_id_;
}

CommandResult ObsHotkeysAndVendor::dispatch_engine_command(CommandType type, CommandPayload payload) {
    ReplayEngine *engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        engine = context_.engine;
    }
    if (engine == nullptr) {
        return CommandResult{
            .ok = false,
            .state = EngineState::Idle,
            .message = "ReplayEngine unavailable",
        };
    }

    auto fut = engine->dispatch(type, std::move(payload));
    if (!engine->is_bus_running()) {
        engine->process_pending();
    }
    return fut.get();
}

CommandResult ObsHotkeysAndVendor::trigger_hotkey(HotkeyId id) {
    switch (id) {
    case HotkeyId::ToggleRecording: {
        ReplayEngine *engine = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            engine = context_.engine;
        }
        if (engine == nullptr) {
            return CommandResult{.ok = false, .state = EngineState::Idle, .message = "ReplayEngine unavailable"};
        }
        const EngineState st = engine->state();
        if (st == EngineState::Recording) {
            (void)dispatch_engine_command(CommandType::StopRecording);
            return dispatch_engine_command(CommandType::CompleteDrain);
        }
        if (st == EngineState::Draining) {
            return dispatch_engine_command(CommandType::CompleteDrain);
        }
        if (st == EngineState::Idle) {
            const auto armed = dispatch_engine_command(CommandType::Arm);
            if (!armed.ok) {
                return armed;
            }
        }
        return dispatch_engine_command(CommandType::StartRecording);
    }
    case HotkeyId::MarkIn:
        return dispatch_engine_command(CommandType::MarkIn, MarkInPayload{});
    case HotkeyId::MarkOut:
        return dispatch_engine_command(CommandType::MarkOut, MarkOutPayload{});
    case HotkeyId::QuickMark5s:
        return dispatch_engine_command(CommandType::QuickMark, QuickMarkPayload{.duration_sec = 5.0});
    case HotkeyId::QuickMark10s:
        return dispatch_engine_command(CommandType::QuickMark, QuickMarkPayload{.duration_sec = 10.0});
    case HotkeyId::QuickMark15s:
        return dispatch_engine_command(CommandType::QuickMark, QuickMarkPayload{.duration_sec = 15.0});
    case HotkeyId::QuickMark20s:
        return dispatch_engine_command(CommandType::QuickMark, QuickMarkPayload{.duration_sec = 20.0});
    case HotkeyId::Rollback3s:
        return dispatch_engine_command(CommandType::Rollback, RollbackPayload{.seconds = 3.0});
    case HotkeyId::Rollback5s:
        return dispatch_engine_command(CommandType::Rollback, RollbackPayload{.seconds = 5.0});
    case HotkeyId::Rollback10s:
        return dispatch_engine_command(CommandType::Rollback, RollbackPayload{.seconds = 10.0});
    case HotkeyId::FrameStepBack:
        return dispatch_engine_command(CommandType::FrameStep, FrameStepPayload{.delta = -1});
    case HotkeyId::FrameStepForward:
        return dispatch_engine_command(CommandType::FrameStep, FrameStepPayload{.delta = 1});
    case HotkeyId::PlayPauseA:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "toggle_play_pause", .data = "A"});
    case HotkeyId::PlayPauseB:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "toggle_play_pause", .data = "B"});
    case HotkeyId::ToggleABLink:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "toggle_linked_mode", .data = {}});
    case HotkeyId::Speed25:
        return dispatch_engine_command(CommandType::SetSpeed, SetSpeedPayload{.speed = 0.25});
    case HotkeyId::Speed33:
        return dispatch_engine_command(CommandType::SetSpeed, SetSpeedPayload{.speed = 0.33});
    case HotkeyId::Speed50:
        return dispatch_engine_command(CommandType::SetSpeed, SetSpeedPayload{.speed = 0.50});
    case HotkeyId::Speed75:
        return dispatch_engine_command(CommandType::SetSpeed, SetSpeedPayload{.speed = 0.75});
    case HotkeyId::Speed100:
        return dispatch_engine_command(CommandType::SetSpeed, SetSpeedPayload{.speed = 1.00});
    case HotkeyId::SwitchAngleA1:
    case HotkeyId::SwitchAngleA2:
    case HotkeyId::SwitchAngleA3:
    case HotkeyId::SwitchAngleA4:
    case HotkeyId::SwitchAngleA5:
    case HotkeyId::SwitchAngleA6:
    case HotkeyId::SwitchAngleA7:
    case HotkeyId::SwitchAngleA8: {
        const uint32_t cam = static_cast<uint32_t>(id) - static_cast<uint32_t>(HotkeyId::SwitchAngleA1) + 1u;
        return dispatch_engine_command(
            CommandType::SwitchAngle,
            SwitchAnglePayload{.channel_index = 0, .camera_id = cam});
    }
    case HotkeyId::SwitchAngleB1:
    case HotkeyId::SwitchAngleB2:
    case HotkeyId::SwitchAngleB3:
    case HotkeyId::SwitchAngleB4:
    case HotkeyId::SwitchAngleB5:
    case HotkeyId::SwitchAngleB6:
    case HotkeyId::SwitchAngleB7:
    case HotkeyId::SwitchAngleB8: {
        const uint32_t cam = static_cast<uint32_t>(id) - static_cast<uint32_t>(HotkeyId::SwitchAngleB1) + 1u;
        return dispatch_engine_command(
            CommandType::SwitchAngle,
            SwitchAnglePayload{.channel_index = 1, .camera_id = cam});
    }
    case HotkeyId::PlayLastEvent:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "play_last_event", .data = "A"});
    case HotkeyId::PlaySelectedEvent:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "play_selected_event", .data = "A"});
    case HotkeyId::NextEvent:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "next_event", .data = {}});
    case HotkeyId::PrevEvent:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "prev_event", .data = {}});
    case HotkeyId::JumpToLive:
        return dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "jump_to_live", .data = "A"});
    }

    return CommandResult{.ok = false, .state = EngineState::Idle, .message = "Unknown hotkey"};
}

CommandResult ObsHotkeysAndVendor::trigger_hotkey_by_name(std::string_view name) {
    const auto id = hotkey_id_from_name(name);
    if (!id.has_value()) {
        return CommandResult{.ok = false, .state = EngineState::Idle, .message = "Unknown hotkey name"};
    }
    return trigger_hotkey(*id);
}

bool ObsHotkeysAndVendor::register_websocket_vendor(IObsWebsocketBridge *bridge) {
    unregister_websocket_vendor();
    if (bridge == nullptr || !bridge->is_available()) {
        return false;
    }

    if (!bridge->register_vendor(kObsWebsocketVendorName)) {
        return false;
    }

    bool all_ok = true;
    for (const auto &req_name : all_vendor_requests()) {
        const bool ok = bridge->register_request(
            req_name,
            [this, req_name](const nlohmann::json &request_data) {
                return handle_vendor_request(req_name, request_data);
            });
        all_ok = all_ok && ok;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ws_bridge_ = bridge;
        ws_vendor_registered_ = all_ok;
    }
    return all_ok;
}

void ObsHotkeysAndVendor::unregister_websocket_vendor() {
    IObsWebsocketBridge *bridge = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = ws_bridge_;
        ws_bridge_ = nullptr;
        ws_vendor_registered_ = false;
    }
    if (bridge != nullptr) {
        bridge->unregister_all();
    }
}

bool ObsHotkeysAndVendor::is_websocket_vendor_registered() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return ws_vendor_registered_;
}

void ObsHotkeysAndVendor::add_vendor_event_listener(VendorEventListener listener) {
    if (!listener) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    vendor_event_listeners_.push_back(std::move(listener));
}

bool ObsHotkeysAndVendor::emit_vendor_event(const std::string &event_type, const nlohmann::json &event_data) {
    IObsWebsocketBridge *bridge = nullptr;
    bool registered = false;
    std::vector<VendorEventListener> listeners;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = ws_bridge_;
        registered = ws_vendor_registered_;
        listeners = vendor_event_listeners_;
    }

    bool emitted = false;
    if (bridge != nullptr && registered && bridge->is_available()) {
        emitted = bridge->emit_event(event_type, event_data);
    }

    for (const auto &listener : listeners) {
        listener(event_type, event_data);
    }
    return emitted;
}

void ObsHotkeysAndVendor::notify_replay_started(
    const std::string &reason,
    ReplayChannel channel,
    const std::string &event_id) {
    nlohmann::json payload = {
        {"vendor", kObsWebsocketVendorName},
        {"reason", reason},
        {"channel", channel_letter(channel)},
        {"event_id", event_id},
        {"channel_state", build_channel_json(channel)},
    };
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (context_.engine != nullptr) {
            payload["engine_state"] = engine_state_name(context_.engine->state());
        }
    }
    (void)emit_vendor_event("ReplayStarted", payload);
}

void ObsHotkeysAndVendor::notify_event_created(const ReplayEventRecord &event) {
    const nlohmann::json payload = {
        {"vendor", kObsWebsocketVendorName},
        {"event", build_event_json(event)},
    };
    (void)emit_vendor_event("EventCreated", payload);

    std::function<void()> on_events;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        on_events = context_.on_events_changed;
    }
    if (on_events) {
        on_events();
    }
}

void ObsHotkeysAndVendor::notify_channel_state_changed(ReplayChannel channel, const std::string &action) {
    nlohmann::json payload = {
        {"vendor", kObsWebsocketVendorName},
        {"channel", channel_letter(channel)},
        {"action", action},
        {"channel_state", build_channel_json(channel)},
    };
    {
        std::lock_guard<std::mutex> lock(mutex_);
        payload["linked_mode"] = context_.dual_controller ? context_.dual_controller->is_linked_mode() : false;
    }
    (void)emit_vendor_event("ChannelStateChanged", payload);

    std::function<void()> on_state;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        on_state = context_.on_state_changed;
    }
    if (on_state) {
        on_state();
    }
}

void ObsHotkeysAndVendor::notify_angle_switched(ReplayChannel channel, uint32_t camera_id) {
    const nlohmann::json payload = {
        {"vendor", kObsWebsocketVendorName},
        {"channel", channel_letter(channel)},
        {"camera_id", camera_id},
        {"channel_state", build_channel_json(channel)},
    };
    (void)emit_vendor_event("AngleSwitched", payload);
    notify_channel_state_changed(channel, "switch_angle");
}

void ObsHotkeysAndVendor::notify_playback_ended(
    ReplayChannel channel,
    const std::string &reason,
    const std::string &event_id) {
    const nlohmann::json payload = {
        {"vendor", kObsWebsocketVendorName},
        {"channel", channel_letter(channel)},
        {"reason", reason},
        {"event_id", event_id},
        {"channel_state", build_channel_json(channel)},
    };
    (void)emit_vendor_event("PlaybackEnded", payload);
}

CommandResult ObsHotkeysAndVendor::execute_bus_command(const EngineCommand &cmd, EngineState current_state) {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }

    auto channel_player_for = [&](ReplayChannel ch) -> ChannelPlayer * {
        return ch == ReplayChannel::B ? ctx.player_b : ctx.player_a;
    };

    switch (cmd.type) {
    case CommandType::Rollback: {
        const auto *p = std::get_if<RollbackPayload>(&cmd.payload);
        const double sec = p ? p->seconds : 5.0;
        const ReplayChannel ch = p ? index_to_channel(p->channel_index) : ReplayChannel::A;
        const bool from_live = p ? p->from_live_edge : true;
        const bool auto_play = p ? p->auto_play : true;
        ChannelPlayer *player = channel_player_for(ch);
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const auto res = ctx.dual_controller ? ctx.dual_controller->rollback(ch, sec, from_live, auto_play)
                                             : player->rollback(sec, from_live, auto_play);
        notify_channel_state_changed(ch, "rollback");
        if (res.has_value() && auto_play) {
            notify_replay_started("rollback", ch);
        }
        return CommandResult{
            .ok = res.has_value(),
            .state = current_state,
            .message = res.has_value() ? "Rollback executed" : "Rollback found no indexed frame",
        };
    }
    case CommandType::FrameStep: {
        const auto *p = std::get_if<FrameStepPayload>(&cmd.payload);
        const int64_t delta = p ? p->delta : 1;
        const ReplayChannel ch = p ? index_to_channel(p->channel_index) : ReplayChannel::A;
        ChannelPlayer *player = channel_player_for(ch);
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const auto res = ctx.dual_controller ? ctx.dual_controller->step_frame(ch, delta)
                                             : player->step_frame(delta);
        notify_channel_state_changed(ch, "step");
        return CommandResult{
            .ok = res.has_value(),
            .state = current_state,
            .message = res.has_value() ? "FrameStep executed" : "FrameStep found no indexed frame",
        };
    }
    case CommandType::SetSpeed: {
        const auto *p = std::get_if<SetSpeedPayload>(&cmd.payload);
        const double speed = p ? p->speed : 1.0;
        const ReplayChannel ch = p ? index_to_channel(p->channel_index) : ReplayChannel::A;
        ChannelPlayer *player = channel_player_for(ch);
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const double applied = ctx.dual_controller ? ctx.dual_controller->set_speed(ch, speed)
                                                   : player->set_speed(speed);
        if (ch == ReplayChannel::A && ctx.audio_processor != nullptr && player != nullptr) {
            ctx.audio_processor->update_playback(player->active_camera_id(), applied);
        }
        notify_channel_state_changed(ch, "set_speed");
        return CommandResult{.ok = true, .state = current_state, .message = "SetSpeed executed"};
    }
    case CommandType::Play: {
        const auto *p = std::get_if<ChannelPayload>(&cmd.payload);
        const ReplayChannel ch = p ? index_to_channel(p->channel_index) : ReplayChannel::A;
        ChannelPlayer *player = channel_player_for(ch);
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const bool ok = ctx.dual_controller ? ctx.dual_controller->play(ch) : player->play();
        notify_channel_state_changed(ch, "play");
        if (ok) {
            notify_replay_started("channel_play", ch);
        }
        return CommandResult{.ok = ok, .state = current_state, .message = ok ? "Play executed" : "Play failed"};
    }
    case CommandType::Pause: {
        const auto *p = std::get_if<ChannelPayload>(&cmd.payload);
        const ReplayChannel ch = p ? index_to_channel(p->channel_index) : ReplayChannel::A;
        ChannelPlayer *player = channel_player_for(ch);
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        if (ctx.dual_controller) {
            ctx.dual_controller->pause(ch);
        } else {
            player->pause();
        }
        notify_channel_state_changed(ch, "pause");
        return CommandResult{.ok = true, .state = current_state, .message = "Pause executed"};
    }
    case CommandType::SwitchAngle: {
        const auto *p = std::get_if<SwitchAnglePayload>(&cmd.payload);
        if (p == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Missing SwitchAnglePayload"};
        }
        if (p->camera_id < kMinCameraCount || p->camera_id > kMaxCameraCount) {
            return CommandResult{.ok = false, .state = current_state, .message = "camera_id out of range"};
        }
        const ReplayChannel ch = index_to_channel(p->channel_index);
        ChannelPlayer *player = channel_player_for(ch);
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        if (ctx.dual_controller) {
            (void)ctx.dual_controller->switch_angle(ch, p->camera_id);
        } else {
            (void)player->switch_angle(p->camera_id);
        }
        if (ch == ReplayChannel::A && ctx.audio_processor != nullptr && player != nullptr) {
            ctx.audio_processor->update_playback(p->camera_id, player->speed());
        }
        notify_angle_switched(ch, p->camera_id);
        return CommandResult{
            .ok = true,
            .state = current_state,
            .message = std::format("Switched {} to CAM{}", replay_channel_name(ch), p->camera_id),
        };
    }
    case CommandType::SetLinkedMode: {
        const auto *p = std::get_if<SetLinkedModePayload>(&cmd.payload);
        const bool linked = (p != nullptr) && p->linked;
        if (ctx.dual_controller != nullptr) {
            ctx.dual_controller->set_linked_mode(linked);
        }
        notify_channel_state_changed(ReplayChannel::A, "set_linked_mode");
        return CommandResult{.ok = true, .state = current_state, .message = "SetLinkedMode executed"};
    }
    case CommandType::Custom: {
        const auto *p = std::get_if<CustomPayload>(&cmd.payload);
        if (p == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Missing CustomPayload"};
        }
        return execute_custom_command(*p, current_state);
    }
    default:
        return CommandResult{.ok = true, .state = current_state, .message = "Handled"};
    }
}

std::optional<ReplayEventRecord> ObsHotkeysAndVendor::resolve_event_for_selection(int step_delta) {
    SessionStore *store = nullptr;
    std::string session_id;
    std::string current_selected;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        store = context_.session_store;
        session_id = context_.session_id;
        current_selected = selected_event_id_;
    }

    if (store == nullptr || !store->is_open()) {
        return std::nullopt;
    }

    EventFilter filter{};
    if (!session_id.empty()) {
        filter.session_id = session_id;
    }
    const auto events = store->list_events(filter);
    if (events.empty()) {
        return std::nullopt;
    }

    if (step_delta == 0) {
        if (!current_selected.empty()) {
            for (const auto &ev : events) {
                if (ev.event_id == current_selected) {
                    return ev;
                }
            }
        }
        set_selected_event_id(events.back().event_id);
        return events.back();
    }

    size_t idx = events.size() - 1;
    bool found = false;
    if (!current_selected.empty()) {
        for (size_t i = 0; i < events.size(); ++i) {
            if (events[i].event_id == current_selected) {
                idx = i;
                found = true;
                break;
            }
        }
    }

    if (!found) {
        idx = (step_delta > 0) ? 0 : (events.size() - 1);
    } else if (step_delta > 0) {
        idx = (idx + 1) % events.size();
    } else {
        idx = (idx == 0) ? (events.size() - 1) : (idx - 1);
    }

    set_selected_event_id(events[idx].event_id);
    return events[idx];
}

CommandResult ObsHotkeysAndVendor::play_event_internal(
    const std::string &event_id,
    ReplayChannel ch,
    uint32_t camera_id,
    std::optional<double> speed,
    bool use_stinger,
    nlohmann::json *response_out) {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }

    const EngineState current_state = ctx.engine ? ctx.engine->state() : EngineState::Idle;
    if (ctx.session_store == nullptr || !ctx.session_store->is_open()) {
        return CommandResult{.ok = false, .state = current_state, .message = "SessionStore unavailable"};
    }

    const auto ev = ctx.session_store->get_event(event_id);
    if (!ev.has_value()) {
        return CommandResult{.ok = false, .state = current_state, .message = "Event not found"};
    }

    ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
    uint32_t target_cam = camera_id;
    if (target_cam < kMinCameraCount || target_cam > kMaxCameraCount) {
        const auto angles = angles_from_mask(ev->angles_mask);
        target_cam = angles.empty() ? 1u : angles.front();
    }

    const double req_speed = speed.value_or(player ? player->speed() : 1.0);
    if (ctx.dual_controller != nullptr) {
        (void)ctx.dual_controller->switch_angle(ch, target_cam);
        (void)ctx.dual_controller->set_speed(ch, req_speed);
        (void)ctx.dual_controller->seek_to_pts(ch, ev->in_pts_ns);
    } else if (player != nullptr) {
        (void)player->switch_angle(target_cam);
        (void)player->set_speed(req_speed);
        (void)player->seek_to_pts(ev->in_pts_ns);
    }

    if (use_stinger && ch == ReplayChannel::A && ctx.stinger_director != nullptr &&
        ctx.stinger_director->config().enabled) {
        (void)ctx.stinger_director->trigger_intro(ev->in_pts_ns, ev->out_pts_ns, req_speed);
    } else if (ctx.dual_controller != nullptr) {
        (void)ctx.dual_controller->play(ch);
    } else if (player != nullptr) {
        (void)player->play();
    }

    if (ctx.engine != nullptr) {
        ctx.engine->set_channel_active_event(ch, ev->event_id);
    }
    if (ch == ReplayChannel::A && ctx.audio_processor != nullptr) {
        ctx.audio_processor->update_playback(target_cam, req_speed);
    }
    ctx.session_store->set_event_played(ev->event_id, true);
    set_selected_event_id(ev->event_id);

    const auto updated = ctx.session_store->get_event(ev->event_id);
    notify_replay_started("play_event", ch, ev->event_id);
    notify_channel_state_changed(ch, "play_event");
    if (ctx.on_events_changed) {
        ctx.on_events_changed();
    }

    if (response_out != nullptr) {
        *response_out = nlohmann::json{
            {"ok", true},
            {"channel", channel_letter(ch)},
            {"camera_id", target_cam},
            {"event", updated.has_value() ? build_event_json(*updated) : build_event_json(*ev)},
        };
    }

    return CommandResult{
        .ok = true,
        .state = current_state,
        .message = std::format("Playing event '{}' on Channel {}", ev->event_id, channel_letter(ch)),
    };
}

CommandResult ObsHotkeysAndVendor::execute_custom_command(const CustomPayload &custom, EngineState current_state) {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }

    auto resolve_channel = [](const std::string &s) -> ReplayChannel {
        return (s == "B" || s == "b" || s == "1") ? ReplayChannel::B : ReplayChannel::A;
    };

    if (custom.action == "toggle_play_pause") {
        const ReplayChannel ch = resolve_channel(custom.data);
        ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const PlaybackState st = player ? player->state() : PlaybackState::Stopped;
        if (st == PlaybackState::Playing) {
            if (ctx.dual_controller) {
                ctx.dual_controller->pause(ch);
            } else {
                player->pause();
            }
            notify_channel_state_changed(ch, "pause");
            return CommandResult{.ok = true, .state = current_state, .message = "Paused"};
        }
        const bool ok = ctx.dual_controller ? ctx.dual_controller->play(ch) : player->play();
        notify_channel_state_changed(ch, "play");
        if (ok) {
            notify_replay_started("toggle_play_pause", ch);
        }
        return CommandResult{.ok = ok, .state = current_state, .message = ok ? "Playing" : "Play failed"};
    }

    if (custom.action == "toggle_linked_mode") {
        if (ctx.dual_controller == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "DualChannelController unavailable"};
        }
        const bool next = !ctx.dual_controller->is_linked_mode();
        ctx.dual_controller->set_linked_mode(next);
        notify_channel_state_changed(ReplayChannel::A, "toggle_linked_mode");
        return CommandResult{
            .ok = true,
            .state = current_state,
            .message = next ? "Linked mode enabled" : "Linked mode disabled",
        };
    }

    if (custom.action == "stop_channel") {
        const ReplayChannel ch = resolve_channel(custom.data);
        ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        std::string active_ev;
        if (ctx.engine != nullptr) {
            const auto tally = ctx.engine->tally_state();
            active_ev = (ch == ReplayChannel::B) ? tally.channel_b_event_id : tally.channel_a_event_id;
            ctx.engine->clear_channel_active_event(ch);
        }
        if (ctx.dual_controller) {
            ctx.dual_controller->stop(ch);
        } else {
            player->stop();
        }
        notify_channel_state_changed(ch, "stop");
        notify_playback_ended(ch, "stopped", active_ev);
        return CommandResult{.ok = true, .state = current_state, .message = "Channel stopped"};
    }

    if (custom.action == "seek_pts") {
        const auto j = nlohmann::json::parse(custom.data, nullptr, false);
        if (j.is_discarded() || !j.contains("pts_ns")) {
            return CommandResult{.ok = false, .state = current_state, .message = "Invalid seek_pts payload"};
        }
        const ReplayChannel ch = parse_channel(j);
        const int64_t pts = j["pts_ns"].get<int64_t>();
        ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const auto res = ctx.dual_controller ? ctx.dual_controller->seek_to_pts(ch, pts) : player->seek_to_pts(pts);
        notify_channel_state_changed(ch, "seek");
        return CommandResult{.ok = res.has_value(), .state = current_state, .message = "Seek executed"};
    }

    if (custom.action == "jump_to_live") {
        const ReplayChannel ch = resolve_channel(custom.data);
        ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }
        const auto res = ctx.dual_controller ? ctx.dual_controller->rollback(ch, 0.0, true, false)
                                             : player->rollback(0.0, true, false);
        notify_channel_state_changed(ch, "jump_to_live");
        return CommandResult{
            .ok = res.has_value(),
            .state = current_state,
            .message = res.has_value() ? "Jumped to live edge" : "Jump to live found no frame",
        };
    }

    if (custom.action == "next_event" || custom.action == "prev_event") {
        const int delta = (custom.action == "next_event") ? 1 : -1;
        const auto ev = resolve_event_for_selection(delta);
        if (!ev.has_value()) {
            return CommandResult{.ok = false, .state = current_state, .message = "No events available"};
        }
        if (ctx.on_state_changed) {
            ctx.on_state_changed();
        }
        return CommandResult{
            .ok = true,
            .state = current_state,
            .message = std::format("Selected event '{}'", ev->event_id),
        };
    }

    if (custom.action == "play_last_event") {
        if (ctx.session_store == nullptr || !ctx.session_store->is_open()) {
            return CommandResult{.ok = false, .state = current_state, .message = "SessionStore unavailable"};
        }
        EventFilter filter{};
        if (!ctx.session_id.empty()) {
            filter.session_id = ctx.session_id;
        }
        const auto events = ctx.session_store->list_events(filter);
        if (events.empty()) {
            return CommandResult{.ok = false, .state = current_state, .message = "No events to play"};
        }
        return play_event_internal(
            events.back().event_id,
            resolve_channel(custom.data),
            0u,
            std::nullopt,
            false);
    }

    if (custom.action == "play_selected_event") {
        const auto ev = resolve_event_for_selection(0);
        if (!ev.has_value()) {
            return CommandResult{.ok = false, .state = current_state, .message = "No selected event available"};
        }
        return play_event_internal(
            ev->event_id,
            resolve_channel(custom.data),
            0u,
            std::nullopt,
            false);
    }

    if (custom.action == "play_event") {
        const auto j = nlohmann::json::parse(custom.data, nullptr, false);
        if (j.is_discarded() || !j.contains("event_id") || !j["event_id"].is_string()) {
            return CommandResult{.ok = false, .state = current_state, .message = "Missing event_id"};
        }
        const ReplayChannel ch = parse_channel(j);
        const uint32_t cam = j.value("camera_id", 0u);
        std::optional<double> spd;
        if (j.contains("speed") && j["speed"].is_number()) {
            spd = j["speed"].get<double>();
        }
        const bool use_stinger = j.value("use_stinger", false);
        return play_event_internal(j["event_id"].get<std::string>(), ch, cam, spd, use_stinger);
    }

    if (custom.action == "shuttle") {
        const auto j = nlohmann::json::parse(custom.data, nullptr, false);
        if (j.is_discarded() || !j.contains("rate") || !j["rate"].is_number()) {
            return CommandResult{.ok = false, .state = current_state, .message = "Invalid shuttle payload"};
        }
        const ReplayChannel ch = parse_channel(j);
        const double rate = std::clamp(j["rate"].get<double>(), -4.0, 4.0);
        ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
        if (ctx.dual_controller == nullptr && player == nullptr) {
            return CommandResult{.ok = false, .state = current_state, .message = "Playback unavailable"};
        }

        if (std::abs(rate) < 0.05) {
            if (ctx.dual_controller) {
                ctx.dual_controller->pause(ch);
            } else {
                player->pause();
            }
            notify_channel_state_changed(ch, "shuttle_stop");
            return CommandResult{.ok = true, .state = current_state, .message = "Shuttle paused"};
        }

        if (rate > 0.0 && rate <= 1.0) {
            const double applied = ctx.dual_controller ? ctx.dual_controller->set_speed(ch, rate)
                                                       : player->set_speed(rate);
            const bool ok = ctx.dual_controller ? ctx.dual_controller->play(ch) : player->play();
            if (ch == ReplayChannel::A && ctx.audio_processor != nullptr && player != nullptr) {
                ctx.audio_processor->update_playback(player->active_camera_id(), applied);
            }
            notify_channel_state_changed(ch, "shuttle_forward");
            return CommandResult{.ok = ok, .state = current_state, .message = "Shuttle forward playback"};
        }

        // Fast-forward (>1.0x) or reverse (<0.0x) shuttle: step indexed frames proportionally to shuttle rate.
        const int64_t step_frames = static_cast<int64_t>(std::llround(rate * 2.0));
        const int64_t non_zero_step = (step_frames == 0) ? (rate > 0.0 ? 1LL : -1LL) : step_frames;
        const auto frame = ctx.dual_controller ? ctx.dual_controller->step_frame(ch, non_zero_step)
                                               : player->step_frame(non_zero_step);
        notify_channel_state_changed(ch, rate < 0.0 ? "shuttle_reverse" : "shuttle_fast_forward");
        return CommandResult{
            .ok = frame.has_value(),
            .state = current_state,
            .message = rate < 0.0 ? "Shuttle reverse step" : "Shuttle fast-forward step",
        };
    }

    return CommandResult{.ok = false, .state = current_state, .message = "Unknown custom action: " + custom.action};
}

nlohmann::json ObsHotkeysAndVendor::handle_vendor_request(
    const std::string &request_type,
    const nlohmann::json &request_data) {
    const nlohmann::json req = request_data.is_object() ? request_data : nlohmann::json::object();

    if (request_type == "GetState") {
        return handle_req_get_state();
    }
    if (request_type == "StartRecording") {
        return handle_req_start_recording();
    }
    if (request_type == "StopRecording") {
        return handle_req_stop_recording();
    }
    if (request_type == "MarkIn") {
        return handle_req_mark_in(req);
    }
    if (request_type == "MarkOut") {
        return handle_req_mark_out(req);
    }
    if (request_type == "QuickMark") {
        return handle_req_quick_mark(req);
    }
    if (request_type == "ChannelTransport") {
        return handle_req_channel_transport(req);
    }
    if (request_type == "SetSpeed") {
        return handle_req_set_speed(req);
    }
    if (request_type == "SwitchAngle") {
        return handle_req_switch_angle(req);
    }
    if (request_type == "PlayEvent") {
        return handle_req_play_event(req);
    }
    if (request_type == "GetEvents") {
        return handle_req_get_events(req);
    }
    if (request_type == "SetBank") {
        return handle_req_set_bank(req);
    }
    if (request_type == "DeleteEvent") {
        return handle_req_delete_event(req);
    }
    if (request_type == "PatchEvent") {
        return handle_req_patch_event(req);
    }
    if (request_type == "TriggerHotkey") {
        return handle_req_trigger_hotkey(req);
    }

    return nlohmann::json{
        {"ok", false},
        {"error", "unknown_vendor_request"},
        {"request_type", request_type},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_get_state() {
    nlohmann::json state = build_state_json();
    state["ok"] = true;
    return state;
}

nlohmann::json ObsHotkeysAndVendor::handle_req_start_recording() {
    ReplayEngine *engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        engine = context_.engine;
    }
    if (engine == nullptr) {
        return nlohmann::json{{"ok", false}, {"error", "engine_unavailable"}};
    }

    if (engine->state() == EngineState::Idle) {
        const auto armed = dispatch_engine_command(CommandType::Arm);
        if (!armed.ok) {
            return nlohmann::json{{"ok", false}, {"error", armed.message}};
        }
    }
    if (engine->state() == EngineState::Armed) {
        const auto started = dispatch_engine_command(CommandType::StartRecording);
        if (!started.ok) {
            return nlohmann::json{{"ok", false}, {"error", started.message}};
        }
    }
    return nlohmann::json{
        {"ok", true},
        {"engine_state", engine_state_name(engine->state())},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_stop_recording() {
    ReplayEngine *engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        engine = context_.engine;
    }
    if (engine == nullptr) {
        return nlohmann::json{{"ok", false}, {"error", "engine_unavailable"}};
    }

    const EngineState st = engine->state();
    if (st == EngineState::Recording) {
        (void)dispatch_engine_command(CommandType::StopRecording);
        (void)dispatch_engine_command(CommandType::CompleteDrain);
    } else if (st == EngineState::Armed) {
        (void)dispatch_engine_command(CommandType::Disarm);
    } else if (st == EngineState::Draining) {
        (void)dispatch_engine_command(CommandType::CompleteDrain);
    }
    return nlohmann::json{
        {"ok", true},
        {"engine_state", engine_state_name(engine->state())},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_mark_in(const nlohmann::json &req) {
    ReplayEngine *engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        engine = context_.engine;
    }
    if (engine == nullptr) {
        return nlohmann::json{{"ok", false}, {"error", "engine_unavailable"}};
    }

    MarkInPayload payload{};
    payload.source = parse_mark_source(req);
    if (req.contains("pts_ns") && req["pts_ns"].is_number_integer()) {
        payload.explicit_pts_ns = req["pts_ns"].get<int64_t>();
    }
    payload.bank_index = req.value("bank_index", 0u);
    payload.angles_mask = req.value("angles_mask", 0u);

    const auto res = dispatch_engine_command(CommandType::MarkIn, std::move(payload));
    if (!res.ok) {
        return nlohmann::json{{"ok", false}, {"error", res.message}};
    }

    const auto pending = engine->pending_mark();
    return nlohmann::json{
        {"ok", true},
        {"pending_mark",
         {
             {"active", pending.active},
             {"in_pts_ns", pending.in_pts_ns},
             {"in_timecode", pending.in_timecode},
             {"bank_index", pending.bank_index},
             {"angles_mask", pending.angles_mask},
         }},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_mark_out(const nlohmann::json &req) {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }
    if (ctx.engine == nullptr) {
        return nlohmann::json{{"ok", false}, {"error", "engine_unavailable"}};
    }

    MarkOutPayload payload{};
    payload.source = parse_mark_source(req);
    if (req.contains("pts_ns") && req["pts_ns"].is_number_integer()) {
        payload.explicit_pts_ns = req["pts_ns"].get<int64_t>();
    }
    payload.title = req.value("title", std::string{});
    payload.tags = parse_string_array(req, "tags");

    const auto res = dispatch_engine_command(CommandType::MarkOut, std::move(payload));
    if (!res.ok) {
        return nlohmann::json{{"ok", false}, {"error", res.message}};
    }

    nlohmann::json out = {{"ok", true}, {"message", res.message}};
    const std::string created_id = selected_event_id();
    if (ctx.session_store != nullptr && ctx.session_store->is_open() && !created_id.empty()) {
        if (const auto ev = ctx.session_store->get_event(created_id); ev.has_value()) {
            out["event"] = build_event_json(*ev);
        }
    }
    return out;
}

nlohmann::json ObsHotkeysAndVendor::handle_req_quick_mark(const nlohmann::json &req) {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }
    if (ctx.engine == nullptr) {
        return nlohmann::json{{"ok", false}, {"error", "engine_unavailable"}};
    }

    QuickMarkPayload payload{};
    payload.duration_sec = req.value("duration_sec", req.value("seconds", 10.0));
    payload.source = parse_mark_source(req);
    payload.bank_index = req.value("bank_index", 0u);
    payload.angles_mask = req.value("angles_mask", 0u);
    payload.title = req.value("title", std::string{});
    payload.tags = parse_string_array(req, "tags");

    const auto res = dispatch_engine_command(CommandType::QuickMark, std::move(payload));
    if (!res.ok) {
        return nlohmann::json{{"ok", false}, {"error", res.message}};
    }

    nlohmann::json out = {{"ok", true}, {"message", res.message}};
    const std::string created_id = selected_event_id();
    if (ctx.session_store != nullptr && ctx.session_store->is_open() && !created_id.empty()) {
        if (const auto ev = ctx.session_store->get_event(created_id); ev.has_value()) {
            out["event"] = build_event_json(*ev);
        }
    }
    return out;
}

nlohmann::json ObsHotkeysAndVendor::handle_req_channel_transport(const nlohmann::json &req) {
    const std::string action = req.value("action", std::string{});
    if (action.empty()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_action"}};
    }

    const ReplayChannel ch = parse_channel(req);
    const uint32_t ch_idx = channel_to_index(ch);
    CommandResult res{};

    if (action == "play") {
        res = dispatch_engine_command(CommandType::Play, ChannelPayload{.channel_index = ch_idx});
    } else if (action == "pause") {
        res = dispatch_engine_command(CommandType::Pause, ChannelPayload{.channel_index = ch_idx});
    } else if (action == "stop") {
        res = dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "stop_channel", .data = channel_letter(ch)});
    } else if (action == "toggle_play_pause") {
        res = dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "toggle_play_pause", .data = channel_letter(ch)});
    } else if (action == "rollback") {
        RollbackPayload p{};
        p.seconds = req.value("seconds", 5.0);
        p.channel_index = ch_idx;
        p.from_live_edge = req.value("from_live_edge", true);
        p.auto_play = req.value("auto_play", true);
        res = dispatch_engine_command(CommandType::Rollback, p);
    } else if (action == "step") {
        FrameStepPayload p{};
        p.delta = req.value("delta", 1LL);
        p.channel_index = ch_idx;
        res = dispatch_engine_command(CommandType::FrameStep, p);
    } else if (action == "seek") {
        if (!req.contains("pts_ns") || !req["pts_ns"].is_number_integer()) {
            return nlohmann::json{{"ok", false}, {"error", "missing_pts_ns"}};
        }
        const nlohmann::json seek_payload = {
            {"channel", channel_letter(ch)},
            {"pts_ns", req["pts_ns"].get<int64_t>()},
        };
        res = dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "seek_pts", .data = seek_payload.dump()});
    } else if (action == "linked") {
        res = dispatch_engine_command(
            CommandType::SetLinkedMode,
            SetLinkedModePayload{.linked = req.value("linked", false)});
    } else if (action == "goto_live") {
        res = dispatch_engine_command(
            CommandType::Custom,
            CustomPayload{.action = "jump_to_live", .data = channel_letter(ch)});
    } else {
        return nlohmann::json{{"ok", false}, {"error", "unknown_transport_action"}};
    }

    return nlohmann::json{
        {"ok", res.ok},
        {"message", res.message},
        {"channel", build_channel_json(ch)},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_set_speed(const nlohmann::json &req) {
    if (!req.contains("speed") || !req["speed"].is_number()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_speed"}};
    }
    const ReplayChannel ch = parse_channel(req);
    const double req_speed = req["speed"].get<double>();
    const auto res = dispatch_engine_command(
        CommandType::SetSpeed,
        SetSpeedPayload{.speed = req_speed, .channel_index = channel_to_index(ch)});

    const auto ch_json = build_channel_json(ch);
    return nlohmann::json{
        {"ok", res.ok},
        {"speed", ch_json.value("speed", req_speed)},
        {"channel", ch_json},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_switch_angle(const nlohmann::json &req) {
    if (!req.contains("camera_id") || !req["camera_id"].is_number_integer()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_camera_id"}};
    }
    const int64_t raw_cam = req["camera_id"].get<int64_t>();
    if (raw_cam < static_cast<int64_t>(kMinCameraCount) || raw_cam > static_cast<int64_t>(kMaxCameraCount)) {
        return nlohmann::json{{"ok", false}, {"error", "camera_id_out_of_range"}};
    }
    const uint32_t cam_id = static_cast<uint32_t>(raw_cam);
    const ReplayChannel ch = parse_channel(req);
    const auto res = dispatch_engine_command(
        CommandType::SwitchAngle,
        SwitchAnglePayload{.channel_index = channel_to_index(ch), .camera_id = cam_id});

    return nlohmann::json{
        {"ok", res.ok},
        {"camera_id", cam_id},
        {"channel", build_channel_json(ch)},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_play_event(const nlohmann::json &req) {
    std::string event_id = req.value("event_id", std::string{});
    if (event_id.empty()) {
        event_id = selected_event_id();
    }
    if (event_id.empty()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_event_id"}};
    }

    const ReplayChannel ch = parse_channel(req);
    const uint32_t cam_id = req.value("camera_id", 0u);
    std::optional<double> speed;
    if (req.contains("speed") && req["speed"].is_number()) {
        speed = req["speed"].get<double>();
    }
    const bool use_stinger = req.value("use_stinger", false);

    nlohmann::json payload = {
        {"event_id", event_id},
        {"channel", channel_letter(ch)},
        {"camera_id", cam_id},
        {"use_stinger", use_stinger},
    };
    if (speed.has_value()) {
        payload["speed"] = *speed;
    }

    const auto res = dispatch_engine_command(
        CommandType::Custom,
        CustomPayload{.action = "play_event", .data = payload.dump()});

    if (!res.ok) {
        return nlohmann::json{{"ok", false}, {"error", res.message}};
    }

    nlohmann::json response = {
        {"ok", true},
        {"channel", channel_letter(ch)},
        {"channel_state", build_channel_json(ch)},
    };
    SessionStore *store = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        store = context_.session_store;
    }
    if (store != nullptr && store->is_open()) {
        if (const auto ev = store->get_event(event_id); ev.has_value()) {
            response["event"] = build_event_json(*ev);
        }
    }
    return response;
}

nlohmann::json ObsHotkeysAndVendor::handle_req_get_events(const nlohmann::json &req) {
    SessionStore *store = nullptr;
    std::string default_session_id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        store = context_.session_store;
        default_session_id = context_.session_id;
    }
    if (store == nullptr || !store->is_open()) {
        return nlohmann::json{{"ok", true}, {"count", 0}, {"events", nlohmann::json::array()}};
    }

    EventFilter filter{};
    if (req.contains("session_id") && req["session_id"].is_string()) {
        filter.session_id = req["session_id"].get<std::string>();
    } else if (!default_session_id.empty()) {
        filter.session_id = default_session_id;
    }
    if (req.contains("bank") && req["bank"].is_number_integer()) {
        const int64_t raw_bank = req["bank"].get<int64_t>();
        if (raw_bank >= static_cast<int64_t>(kMinEventBank) && raw_bank <= static_cast<int64_t>(kMaxEventBank)) {
            filter.bank_index = static_cast<uint32_t>(raw_bank);
        }
    }
    if (req.contains("keyword") && req["keyword"].is_string()) {
        filter.keyword = req["keyword"].get<std::string>();
    }
    if (req.contains("tag") && req["tag"].is_string()) {
        filter.tag = req["tag"].get<std::string>();
    }
    if (req.contains("starred") && req["starred"].is_boolean()) {
        filter.starred_only = req["starred"].get<bool>();
    }
    if (req.contains("pinned") && req["pinned"].is_boolean()) {
        filter.pinned_only = req["pinned"].get<bool>();
    }
    if (req.contains("unplayed") && req["unplayed"].is_boolean()) {
        filter.unplayed_only = req["unplayed"].get<bool>();
    }

    const auto events = store->list_events(filter);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &ev : events) {
        arr.push_back(build_event_json(ev));
    }
    return nlohmann::json{{"ok", true}, {"count", arr.size()}, {"events", std::move(arr)}};
}

nlohmann::json ObsHotkeysAndVendor::handle_req_set_bank(const nlohmann::json &req) {
    ReplayEngine *engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        engine = context_.engine;
    }
    if (engine == nullptr) {
        return nlohmann::json{{"ok", false}, {"error", "engine_unavailable"}};
    }
    const uint32_t bank = req.value("bank_index", req.value("bank", 0u));
    const bool ok = engine->set_active_bank(bank);
    return nlohmann::json{{"ok", ok}, {"active_bank", engine->active_bank()}};
}

nlohmann::json ObsHotkeysAndVendor::handle_req_delete_event(const nlohmann::json &req) {
    const std::string event_id = req.value("event_id", std::string{});
    if (event_id.empty()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_event_id"}};
    }
    const auto res = dispatch_engine_command(
        CommandType::DeleteEvent,
        DeleteEventPayload{.event_id = event_id});
    return nlohmann::json{
        {"ok", res.ok},
        {"deleted_event_id", res.ok ? event_id : std::string{}},
        {"message", res.message},
    };
}

nlohmann::json ObsHotkeysAndVendor::handle_req_patch_event(const nlohmann::json &req) {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }
    if (ctx.session_store == nullptr || !ctx.session_store->is_open()) {
        return nlohmann::json{{"ok", false}, {"error", "session_store_unavailable"}};
    }
    const std::string event_id = req.value("event_id", std::string{});
    if (event_id.empty()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_event_id"}};
    }
    const auto existing = ctx.session_store->get_event(event_id);
    if (!existing.has_value()) {
        return nlohmann::json{{"ok", false}, {"error", "event_not_found"}};
    }

    if (req.contains("title") && req["title"].is_string()) {
        ctx.session_store->rename_event(event_id, req["title"].get<std::string>());
    }
    if (req.contains("tags") && req["tags"].is_array()) {
        ctx.session_store->set_event_tags(event_id, parse_string_array(req, "tags"));
    }
    if (req.contains("starred") && req["starred"].is_boolean()) {
        ctx.session_store->set_event_star(event_id, req["starred"].get<bool>());
    }
    if (req.contains("pinned") && req["pinned"].is_boolean()) {
        ctx.session_store->set_event_pinned(event_id, req["pinned"].get<bool>());
    }
    if (req.contains("played") && req["played"].is_boolean()) {
        ctx.session_store->set_event_played(event_id, req["played"].get<bool>());
    }

    const auto updated = ctx.session_store->get_event(event_id);
    if (!updated.has_value()) {
        return nlohmann::json{{"ok", false}, {"error", "reload_failed"}};
    }
    if (ctx.on_events_changed) {
        ctx.on_events_changed();
    }
    return nlohmann::json{{"ok", true}, {"event", build_event_json(*updated)}};
}

nlohmann::json ObsHotkeysAndVendor::handle_req_trigger_hotkey(const nlohmann::json &req) {
    const std::string name = req.value("name", req.value("hotkey", std::string{}));
    if (name.empty()) {
        return nlohmann::json{{"ok", false}, {"error", "missing_hotkey_name"}};
    }
    const auto res = trigger_hotkey_by_name(name);
    return nlohmann::json{{"ok", res.ok}, {"message", res.message}, {"hotkey", name}};
}

nlohmann::json ObsHotkeysAndVendor::build_event_json(const ReplayEventRecord &ev) const {
    ReplayEngine *engine = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        engine = context_.engine;
    }
    const bool on_air = (engine != nullptr) && engine->is_event_on_air(ev.event_id);
    const double duration_sec =
        ev.out_pts_ns > ev.in_pts_ns ? static_cast<double>(ev.out_pts_ns - ev.in_pts_ns) / 1'000'000'000.0 : 0.0;

    return nlohmann::json{
        {"event_id", ev.event_id},
        {"session_id", ev.session_id},
        {"bank_index", ev.bank_index},
        {"title", ev.title},
        {"in_pts_ns", ev.in_pts_ns},
        {"out_pts_ns", ev.out_pts_ns},
        {"duration_sec", duration_sec},
        {"in_timecode", ev.in_timecode},
        {"out_timecode", ev.out_timecode},
        {"angles_mask", ev.angles_mask},
        {"angles", angles_from_mask(ev.angles_mask)},
        {"tags", ev.tags},
        {"starred", ev.starred},
        {"played", ev.played},
        {"pinned", ev.pinned},
        {"on_air", on_air},
        {"thumbnail_path", ev.thumbnail_path},
        {"created_at_ms", ev.created_at_ms},
        {"updated_at_ms", ev.updated_at_ms},
    };
}

nlohmann::json ObsHotkeysAndVendor::build_channel_json(ReplayChannel ch) const {
    ControlContext ctx{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
    }

    const ChannelPlayer *player = (ch == ReplayChannel::B) ? ctx.player_b : ctx.player_a;
    std::string active_event_id;
    bool on_air = false;
    if (ctx.engine != nullptr) {
        const auto tally = ctx.engine->tally_state();
        on_air = (ch == ReplayChannel::B) ? tally.output_b_on_air : tally.output_a_on_air;
        active_event_id = (ch == ReplayChannel::B) ? tally.channel_b_event_id : tally.channel_a_event_id;
    }

    if (player == nullptr) {
        return nlohmann::json{
            {"channel", channel_letter(ch)},
            {"state", "STOPPED"},
            {"active_camera_id", ch == ReplayChannel::B ? 2u : 1u},
            {"speed", 1.0},
            {"has_frame", false},
            {"current_pts_ns", 0},
            {"current_timecode", "00:00:00:00"},
            {"on_air", on_air},
            {"active_event_id", active_event_id},
        };
    }

    const auto snap = player->snapshot();
    return nlohmann::json{
        {"channel", channel_letter(ch)},
        {"channel_name", snap.channel_name},
        {"state", playback_state_name(snap.state)},
        {"active_camera_id", snap.active_camera_id},
        {"speed", snap.speed},
        {"has_frame", snap.has_frame},
        {"current_pts_ns", snap.current_pts_ns},
        {"current_timecode", snap.current_timecode.to_string()},
        {"on_air", on_air},
        {"active_event_id", active_event_id},
    };
}

nlohmann::json ObsHotkeysAndVendor::build_state_json() const {
    ControlContext ctx{};
    std::string selected_id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ctx = context_;
        selected_id = selected_event_id_;
    }

    int64_t now_pts = 0;
    std::string master_tc = "00:00:00:00";
    double fps = 60.0;
    if (ctx.clock != nullptr) {
        now_pts = ctx.clock->now_ns();
        master_tc = ctx.clock->pts_to_timecode(now_pts).to_string();
        fps = ctx.clock->frame_rate().fps();
    }

    int64_t buf_earliest = 0;
    int64_t buf_latest = 0;
    bool buf_valid = false;
    for (const ChunkIndex *idx : ctx.camera_indices) {
        if (idx == nullptr || idx->empty()) {
            continue;
        }
        const auto e = idx->earliest_pts_ns();
        const auto l = idx->latest_pts_ns();
        if (e && l) {
            if (!buf_valid) {
                buf_valid = true;
                buf_earliest = *e;
                buf_latest = *l;
            } else {
                buf_earliest = std::min(buf_earliest, *e);
                buf_latest = std::max(buf_latest, *l);
            }
        }
    }

    OnAirTallyState tally{};
    EngineState eng_state = EngineState::Idle;
    uint32_t active_bank = kMinEventBank;
    PendingMark pending{};
    if (ctx.engine != nullptr) {
        tally = ctx.engine->tally_state();
        eng_state = ctx.engine->state();
        active_bank = ctx.engine->active_bank();
        pending = ctx.engine->pending_mark();
    }

    return nlohmann::json{
        {"vendor", kObsWebsocketVendorName},
        {"engine_state", engine_state_name(eng_state)},
        {"session_id", ctx.session_id},
        {"master_pts_ns", now_pts},
        {"master_timecode", master_tc},
        {"fps", fps},
        {"active_bank", active_bank},
        {"selected_event_id", selected_id},
        {"linked_mode", ctx.dual_controller ? ctx.dual_controller->is_linked_mode() : false},
        {"pending_mark",
         {
             {"active", pending.active},
             {"in_pts_ns", pending.in_pts_ns},
             {"in_timecode", pending.in_timecode},
         }},
        {"buffer",
         {
             {"valid", buf_valid},
             {"earliest_pts_ns", buf_earliest},
             {"latest_pts_ns", buf_latest},
             {"duration_sec", buf_valid ? static_cast<double>(buf_latest - buf_earliest) / 1'000'000'000.0 : 0.0},
         }},
        {"channel_a", build_channel_json(ReplayChannel::A)},
        {"channel_b", build_channel_json(ReplayChannel::B)},
        {"tally",
         {
             {"output_a_on_air", tally.output_a_on_air},
             {"output_b_on_air", tally.output_b_on_air},
             {"protection_enabled", tally.protection_enabled},
             {"program_scene_name", tally.program_scene_name},
             {"channel_a_event_id", tally.channel_a_event_id},
             {"channel_b_event_id", tally.channel_b_event_id},
         }},
    };
}

ReplayChannel ObsHotkeysAndVendor::parse_channel(const nlohmann::json &req, const char *key) {
    if (req.contains(key)) {
        if (req[key].is_string()) {
            const std::string s = req[key].get<std::string>();
            if (s == "B" || s == "b" || s == "1") {
                return ReplayChannel::B;
            }
        } else if (req[key].is_number_integer()) {
            if (req[key].get<int>() == 1) {
                return ReplayChannel::B;
            }
        }
    }
    return ReplayChannel::A;
}

MarkSource ObsHotkeysAndVendor::parse_mark_source(const nlohmann::json &req) {
    const std::string src = req.value("source", std::string{"live"});
    if (src == "playhead" || src == "position" || src == "position_bar") {
        return MarkSource::Playhead;
    }
    return MarkSource::Live;
}

std::vector<std::string> ObsHotkeysAndVendor::parse_string_array(const nlohmann::json &req, const char *key) {
    std::vector<std::string> out;
    if (req.contains(key) && req[key].is_array()) {
        for (const auto &item : req[key]) {
            if (item.is_string()) {
                out.push_back(item.get<std::string>());
            }
        }
    }
    return out;
}

} // namespace obs_pro_replay
