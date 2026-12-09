#pragma once

#include "core/master-clock.hpp"
#include "ingest/source-tap.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace obs_pro_replay {

enum class EngineState {
    Idle,
    Armed,
    Recording,
    Draining
};

[[nodiscard]] const char *engine_state_name(EngineState state) noexcept;

/// Per-camera multi-cam ingest binding (camera_id in [1..8]).
struct CameraBindingConfig {
    uint32_t camera_id = 1;
    std::string camera_name = "CAM1";
    std::string obs_source_name;
    int32_t sync_offset_ms = 0;
    bool enabled = true;
    bool cfr_pacer_enabled = true;
    NormalizedTargetFormat target_format = NormalizedTargetFormat::Nv12Limited;
    uint32_t gpu_index = 0;
    uint32_t override_width = 0;
    uint32_t override_height = 0;
};

enum class CommandType {
    Arm,
    Disarm,
    StartRecording,
    StopRecording,
    CompleteDrain,
    Rollback,
    FrameStep,
    SetSpeed,
    Play,
    Pause,
    SwitchAngle,
    SetLinkedMode,
    SetSyncOffset,
    ExportClip,
    Custom
};

struct RollbackPayload {
    double seconds = 5.0;
};

struct FrameStepPayload {
    int64_t delta = 1;
};

struct SetSpeedPayload {
    double speed = 1.0;
};

struct SwitchAnglePayload {
    /// 0 = Channel A, 1 = Channel B
    uint32_t channel_index = 0;
    /// Target camera angle in [1..8]
    uint32_t camera_id = 1;
};

struct SetLinkedModePayload {
    bool linked = false;
};

struct SetSyncOffsetPayload {
    uint32_t camera_id = 1;
    int32_t sync_offset_ms = 0;
};

struct ExportClipPayload {
    std::string output_path;
    std::string container = "mov";
    int64_t in_pts_ns = 0;
    int64_t out_pts_ns = 0;
};

struct CustomPayload {
    std::string action;
    std::string data;
};

using CommandPayload = std::variant<
    std::monostate,
    RollbackPayload,
    FrameStepPayload,
    SetSpeedPayload,
    SwitchAnglePayload,
    SetLinkedModePayload,
    SetSyncOffsetPayload,
    ExportClipPayload,
    CustomPayload>;

struct CommandResult {
    bool ok = false;
    EngineState state = EngineState::Idle;
    std::string message;
};

struct EngineCommand {
    CommandType type = CommandType::Custom;
    CommandPayload payload{};
    uint64_t sequence_id = 0;
};

/// Lifecycle state machine (IDLE -> ARMED -> RECORDING -> DRAINING -> IDLE),
/// 1-8 camera synchronous binding registry, and thread-safe Command Bus for obs-pro-replay.
class ReplayEngine {
public:
    using StateListener = std::function<void(EngineState previous, EngineState current)>;
    using CommandHandler = std::function<CommandResult(const EngineCommand &, EngineState current_state)>;

    ReplayEngine();
    ~ReplayEngine();

    ReplayEngine(const ReplayEngine &) = delete;
    ReplayEngine &operator=(const ReplayEngine &) = delete;

    [[nodiscard]] EngineState state() const noexcept;
    [[nodiscard]] uint64_t processed_command_count() const noexcept;
    [[nodiscard]] size_t pending_command_count() const;

    /// Multi-camera binding management (1..8 cameras, default 4..8).
    bool bind_camera(CameraBindingConfig config);
    bool unbind_camera(uint32_t camera_id);
    size_t bind_default_cameras(uint32_t count = kDefaultCameraCount);
    bool set_camera_sync_offset_ms(uint32_t camera_id, int32_t offset_ms);
    [[nodiscard]] std::optional<CameraBindingConfig> get_camera(uint32_t camera_id) const;
    [[nodiscard]] std::vector<CameraBindingConfig> cameras() const;
    [[nodiscard]] size_t camera_count() const;

    /// Register a callback invoked after every valid state transition.
    void add_state_listener(StateListener listener);

    /// Register an optional handler for playback/custom commands (Rollback, FrameStep, SwitchAngle, etc.).
    void set_command_handler(CommandHandler handler);

    /// Enqueue command asynchronously (fire-and-forget); returns assigned sequence id.
    uint64_t enqueue(CommandType type, CommandPayload payload = {});

    /// Enqueue command and receive a future for its execution result.
    [[nodiscard]] std::future<CommandResult> dispatch(CommandType type, CommandPayload payload = {});

    /// Synchronously process all currently queued commands on the calling thread.
    size_t process_pending();

    /// Start / stop dedicated background Command Bus worker thread.
    void start_bus();
    void stop_bus();
    [[nodiscard]] bool is_bus_running() const noexcept;

    /// Static transition validation helper.
    [[nodiscard]] static bool is_valid_transition(EngineState from, EngineState to) noexcept;

private:
    struct QueuedCommand {
        EngineCommand command;
        std::optional<std::promise<CommandResult>> promise;
    };

    CommandResult execute_command(const EngineCommand &cmd);
    CommandResult try_transition(EngineState target, const char *action_name);
    void bus_loop();

    mutable std::mutex state_mutex_;
    EngineState state_ = EngineState::Idle;
    std::map<uint32_t, CameraBindingConfig> cameras_;
    std::vector<StateListener> listeners_;
    CommandHandler command_handler_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::queue<QueuedCommand> queue_;

    std::atomic<uint64_t> next_seq_{1};
    std::atomic<uint64_t> processed_count_{0};
    std::atomic<bool> bus_running_{false};
    std::thread bus_thread_;
};

} // namespace obs_pro_replay
