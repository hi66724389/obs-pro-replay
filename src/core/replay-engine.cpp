#include "core/replay-engine.hpp"

#include <algorithm>
#include <format>

namespace obs_pro_replay {

const char *engine_state_name(EngineState state) noexcept {
    switch (state) {
    case EngineState::Idle:
        return "IDLE";
    case EngineState::Armed:
        return "ARMED";
    case EngineState::Recording:
        return "RECORDING";
    case EngineState::Draining:
        return "DRAINING";
    }
    return "UNKNOWN";
}

ReplayEngine::ReplayEngine() = default;

ReplayEngine::~ReplayEngine() {
    stop_bus();
}

EngineState ReplayEngine::state() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return state_;
}

uint64_t ReplayEngine::processed_command_count() const noexcept {
    return processed_count_.load(std::memory_order_acquire);
}

size_t ReplayEngine::pending_command_count() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return queue_.size();
}

bool ReplayEngine::bind_camera(CameraBindingConfig config) {
    if (config.camera_id < kMinCameraCount || config.camera_id > kMaxCameraCount) {
        return false;
    }
    config.sync_offset_ms = MasterClock::clamp_sync_offset_ms(config.sync_offset_ms);
    if (config.camera_name.empty()) {
        config.camera_name = std::format("CAM{}", config.camera_id);
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    cameras_[config.camera_id] = std::move(config);
    return true;
}

bool ReplayEngine::unbind_camera(uint32_t camera_id) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return cameras_.erase(camera_id) > 0;
}

size_t ReplayEngine::bind_default_cameras(uint32_t count) {
    const uint32_t clamped = std::clamp(count, kMinCameraCount, kMaxCameraCount);
    std::lock_guard<std::mutex> lock(state_mutex_);
    cameras_.clear();
    for (uint32_t id = 1; id <= clamped; ++id) {
        CameraBindingConfig cfg{};
        cfg.camera_id = id;
        cfg.camera_name = std::format("CAM{}", id);
        cfg.obs_source_name = cfg.camera_name;
        cfg.sync_offset_ms = 0;
        cfg.enabled = true;
        cfg.cfr_pacer_enabled = true;
        cfg.target_format = NormalizedTargetFormat::Nv12Limited;
        cameras_[id] = std::move(cfg);
    }
    return cameras_.size();
}

bool ReplayEngine::set_camera_sync_offset_ms(uint32_t camera_id, int32_t offset_ms) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = cameras_.find(camera_id);
    if (it == cameras_.end()) {
        return false;
    }
    it->second.sync_offset_ms = MasterClock::clamp_sync_offset_ms(offset_ms);
    return true;
}

std::optional<CameraBindingConfig> ReplayEngine::get_camera(uint32_t camera_id) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = cameras_.find(camera_id);
    if (it == cameras_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<CameraBindingConfig> ReplayEngine::cameras() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    std::vector<CameraBindingConfig> out;
    out.reserve(cameras_.size());
    for (const auto &[id, cfg] : cameras_) {
        (void)id;
        out.push_back(cfg);
    }
    return out;
}

size_t ReplayEngine::camera_count() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return cameras_.size();
}

void ReplayEngine::add_state_listener(StateListener listener) {
    if (!listener) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    listeners_.push_back(std::move(listener));
}

void ReplayEngine::set_command_handler(CommandHandler handler) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    command_handler_ = std::move(handler);
}

bool ReplayEngine::is_valid_transition(EngineState from, EngineState to) noexcept {
    switch (from) {
    case EngineState::Idle:
        return to == EngineState::Armed;
    case EngineState::Armed:
        return to == EngineState::Recording || to == EngineState::Idle;
    case EngineState::Recording:
        return to == EngineState::Draining;
    case EngineState::Draining:
        return to == EngineState::Idle;
    }
    return false;
}

uint64_t ReplayEngine::enqueue(CommandType type, CommandPayload payload) {
    const uint64_t seq = next_seq_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.push(QueuedCommand{
            .command = EngineCommand{.type = type, .payload = std::move(payload), .sequence_id = seq},
            .promise = std::nullopt,
        });
    }
    queue_cv_.notify_one();
    return seq;
}

std::future<CommandResult> ReplayEngine::dispatch(CommandType type, CommandPayload payload) {
    std::promise<CommandResult> promise;
    auto future = promise.get_future();
    const uint64_t seq = next_seq_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.push(QueuedCommand{
            .command = EngineCommand{.type = type, .payload = std::move(payload), .sequence_id = seq},
            .promise = std::move(promise),
        });
    }
    queue_cv_.notify_one();
    return future;
}

size_t ReplayEngine::process_pending() {
    size_t count = 0;
    while (true) {
        QueuedCommand item;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (queue_.empty()) {
                break;
            }
            item = std::move(queue_.front());
            queue_.pop();
        }
        CommandResult result = execute_command(item.command);
        processed_count_.fetch_add(1, std::memory_order_release);
        if (item.promise.has_value()) {
            item.promise->set_value(std::move(result));
        }
        ++count;
    }
    return count;
}

void ReplayEngine::start_bus() {
    bool expected = false;
    if (!bus_running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    bus_thread_ = std::thread(&ReplayEngine::bus_loop, this);
}

void ReplayEngine::stop_bus() {
    bool expected = true;
    if (!bus_running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        return;
    }
    queue_cv_.notify_all();
    if (bus_thread_.joinable()) {
        bus_thread_.join();
    }
}

bool ReplayEngine::is_bus_running() const noexcept {
    return bus_running_.load(std::memory_order_acquire);
}

void ReplayEngine::bus_loop() {
    while (true) {
        QueuedCommand item;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this]() {
                return !queue_.empty() || !bus_running_.load(std::memory_order_acquire);
            });
            if (queue_.empty() && !bus_running_.load(std::memory_order_acquire)) {
                break;
            }
            item = std::move(queue_.front());
            queue_.pop();
        }
        CommandResult result = execute_command(item.command);
        processed_count_.fetch_add(1, std::memory_order_release);
        if (item.promise.has_value()) {
            item.promise->set_value(std::move(result));
        }
    }
}

CommandResult ReplayEngine::try_transition(EngineState target, const char *action_name) {
    EngineState previous = EngineState::Idle;
    std::vector<StateListener> listeners_copy;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        previous = state_;
        if (!is_valid_transition(previous, target)) {
            return CommandResult{
                .ok = false,
                .state = previous,
                .message = std::format(
                    "Invalid transition for {}: {} -> {}",
                    action_name,
                    engine_state_name(previous),
                    engine_state_name(target)),
            };
        }
        state_ = target;
        listeners_copy = listeners_;
    }

    for (const auto &listener : listeners_copy) {
        listener(previous, target);
    }

    return CommandResult{
        .ok = true,
        .state = target,
        .message = std::format(
            "{}: {} -> {}",
            action_name,
            engine_state_name(previous),
            engine_state_name(target)),
    };
}

CommandResult ReplayEngine::execute_command(const EngineCommand &cmd) {
    switch (cmd.type) {
    case CommandType::Arm:
        return try_transition(EngineState::Armed, "Arm");
    case CommandType::Disarm:
        return try_transition(EngineState::Idle, "Disarm");
    case CommandType::StartRecording:
        return try_transition(EngineState::Recording, "StartRecording");
    case CommandType::StopRecording:
        return try_transition(EngineState::Draining, "StopRecording");
    case CommandType::CompleteDrain:
        return try_transition(EngineState::Idle, "CompleteDrain");
    case CommandType::SetSyncOffset: {
        const auto *payload = std::get_if<SetSyncOffsetPayload>(&cmd.payload);
        if (payload == nullptr) {
            return CommandResult{
                .ok = false,
                .state = state(),
                .message = "SetSyncOffset missing SetSyncOffsetPayload",
            };
        }
        const bool updated = set_camera_sync_offset_ms(payload->camera_id, payload->sync_offset_ms);
        CommandHandler handler_copy;
        EngineState current = EngineState::Idle;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            handler_copy = command_handler_;
            current = state_;
        }
        if (handler_copy) {
            return handler_copy(cmd, current);
        }
        return CommandResult{
            .ok = updated,
            .state = current,
            .message = updated
                           ? std::format(
                                 "SetSyncOffset CAM{} -> {} ms",
                                 payload->camera_id,
                                 MasterClock::clamp_sync_offset_ms(payload->sync_offset_ms))
                           : std::format("Camera {} is not bound", payload->camera_id),
        };
    }
    case CommandType::Rollback:
    case CommandType::FrameStep:
    case CommandType::SetSpeed:
    case CommandType::Play:
    case CommandType::Pause:
    case CommandType::SwitchAngle:
    case CommandType::SetLinkedMode:
    case CommandType::ExportClip:
    case CommandType::Custom: {
        CommandHandler handler_copy;
        EngineState current = EngineState::Idle;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            handler_copy = command_handler_;
            current = state_;
        }
        if (handler_copy) {
            return handler_copy(cmd, current);
        }
        return CommandResult{
            .ok = true,
            .state = current,
            .message = "Accepted (no external handler attached)",
        };
    }
    }
    return CommandResult{
        .ok = false,
        .state = state(),
        .message = "Unknown command type",
    };
}

} // namespace obs_pro_replay
