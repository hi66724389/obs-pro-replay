#pragma once

#include "core/master-clock.hpp"
#include "core/session-store.hpp"
#include "ingest/source-tap.hpp"
#include "playback/channel-player.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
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

enum class MarkSource {
    Live,
    Playhead
};

enum class QuickMarkPreset : uint32_t {
    Sec5 = 5,
    Sec10 = 10,
    Sec15 = 15,
    Sec20 = 20
};

struct PendingMark {
    bool active = false;
    int64_t in_pts_ns = 0;
    std::string in_timecode;
    MarkSource source = MarkSource::Live;
    uint32_t bank_index = kMinEventBank;
    uint32_t angles_mask = 0x0Fu;
};

struct MarkResult {
    bool ok = false;
    bool truncated_to_buffer_start = false;
    std::optional<ReplayEventRecord> event;
    std::string message;
};

struct ThumbnailRequest {
    std::string event_id;
    uint32_t camera_id = 1;
    int64_t pts_ns = 0;
    std::filesystem::path output_path;
};

using ThumbnailCallback = std::function<void(std::optional<std::filesystem::path>)>;
using ThumbnailGenerator = std::function<void(const ThumbnailRequest &, ThumbnailCallback)>;

struct OnAirTallyState {
    bool output_a_on_air = false;
    bool output_b_on_air = false;
    bool protection_enabled = true;
    std::string program_scene_name;
    std::string channel_a_event_id;
    std::string channel_b_event_id;
};

enum class PlaylistEndBehavior {
    HoldLastFrame,
    Loop,
    ReturnToLive
};

struct PlaylistEntry {
    std::string event_id;
    /// Ordered camera IDs (1..8) to play sequentially for this event.
    /// If empty, defaults to angles decoded from the event's angles_mask.
    std::vector<uint32_t> angles_enabled;
    double speed = 1.0;
};

struct PlaylistConfig {
    std::vector<PlaylistEntry> entries;
    PlaylistEndBehavior end_behavior = PlaylistEndBehavior::HoldLastFrame;
    std::string return_live_scene;
    ReplayChannel channel = ReplayChannel::A;
};

struct PlaylistStatus {
    bool active = false;
    bool completed = false;
    size_t current_entry_index = 0;
    size_t current_angle_index = 0;
    std::string current_event_id;
    uint32_t current_camera_id = 1;
    int64_t current_in_pts_ns = 0;
    int64_t current_out_pts_ns = 0;
    uint32_t loop_count = 0;
    PlaylistEndBehavior end_behavior = PlaylistEndBehavior::HoldLastFrame;
    std::string return_live_scene;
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
    MarkIn,
    MarkOut,
    QuickMark,
    DeleteEvent,
    OverwriteEvent,
    SetOnAirTally,
    StartPlaylist,
    StopPlaylist,
    Custom
};

struct RollbackPayload {
    double seconds = 5.0;
    /// 0 = Channel A, 1 = Channel B
    uint32_t channel_index = 0;
    bool from_live_edge = true;
    bool auto_play = true;
};

struct FrameStepPayload {
    int64_t delta = 1;
    /// 0 = Channel A, 1 = Channel B
    uint32_t channel_index = 0;
};

struct SetSpeedPayload {
    double speed = 1.0;
    /// 0 = Channel A, 1 = Channel B
    uint32_t channel_index = 0;
};

struct ChannelPayload {
    /// 0 = Channel A, 1 = Channel B
    uint32_t channel_index = 0;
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

struct MarkInPayload {
    MarkSource source = MarkSource::Live;
    std::optional<int64_t> explicit_pts_ns;
    uint32_t bank_index = 0;
    uint32_t angles_mask = 0;
};

struct MarkOutPayload {
    MarkSource source = MarkSource::Live;
    std::optional<int64_t> explicit_pts_ns;
    std::string title;
    std::vector<std::string> tags;
};

struct QuickMarkPayload {
    double duration_sec = 10.0;
    MarkSource source = MarkSource::Live;
    uint32_t bank_index = 0;
    uint32_t angles_mask = 0;
    std::string title;
    std::vector<std::string> tags;
};

struct DeleteEventPayload {
    std::string event_id;
};

struct OverwriteEventPayload {
    ReplayEventRecord event;
};

struct SetOnAirTallyPayload {
    bool output_a_on_air = false;
    bool output_b_on_air = false;
    std::string program_scene_name;
};

struct StartPlaylistPayload {
    PlaylistConfig config;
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
    ChannelPayload,
    SwitchAnglePayload,
    SetLinkedModePayload,
    SetSyncOffsetPayload,
    ExportClipPayload,
    MarkInPayload,
    MarkOutPayload,
    QuickMarkPayload,
    DeleteEventPayload,
    OverwriteEventPayload,
    SetOnAirTallyPayload,
    StartPlaylistPayload,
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
/// 1-8 camera synchronous binding registry, Mark In/Out & Quick Mark, On-Air Tally Protection,
/// multi-angle Playlist playback, and thread-safe Command Bus for obs-pro-replay.
class ReplayEngine {
public:
    static constexpr int64_t kDefaultMinEventDurationNs = 500'000'000LL; // 0.5 seconds

    using StateListener = std::function<void(EngineState previous, EngineState current)>;
    using EventCreatedListener = std::function<void(const ReplayEventRecord &event)>;
    using CommandHandler = std::function<CommandResult(const EngineCommand &, EngineState current_state)>;
    using ReturnToLiveCallback = std::function<void(const std::string &target_live_scene)>;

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

    /// Attach Phase 3 runtime dependencies (all optional for unit testing).
    void attach_session_store(SessionStore *store, std::string session_id);
    void attach_master_clock(const MasterClock *clock);
    void attach_camera_index(uint32_t camera_id, const ChunkIndex *index);
    void attach_channel_player(ReplayChannel channel, ChannelPlayer *player);

    // -----------------------------------------------------------------------
    // Mark In / Mark Out / Quick Mark & Async Thumbnails
    // -----------------------------------------------------------------------

    void set_min_event_duration_ns(int64_t min_duration_ns);
    [[nodiscard]] int64_t min_event_duration_ns() const noexcept;

    bool set_active_bank(uint32_t bank_index);
    [[nodiscard]] uint32_t active_bank() const noexcept;

    void set_thumbnail_generator(ThumbnailGenerator generator);
    void set_thumbnail_directory(std::filesystem::path dir);

    MarkResult mark_in(
        MarkSource source = MarkSource::Live,
        std::optional<int64_t> explicit_pts_ns = std::nullopt,
        uint32_t bank_index = 0,
        uint32_t angles_mask = 0);

    MarkResult mark_out(
        MarkSource source = MarkSource::Live,
        std::optional<int64_t> explicit_pts_ns = std::nullopt,
        std::string title = {},
        std::vector<std::string> tags = {});

    void cancel_mark_in();
    [[nodiscard]] PendingMark pending_mark() const;

    /// Quick Mark (5 / 10 / 15 / 20s / custom). If accumulated buffer duration is shorter
    /// than `duration_sec`, truncates cleanly to the buffer start without failing.
    MarkResult quick_mark(
        double duration_sec,
        MarkSource source = MarkSource::Live,
        uint32_t bank_index = 0,
        uint32_t angles_mask = 0,
        std::string title = {},
        std::vector<std::string> tags = {});

    MarkResult quick_mark_preset(
        QuickMarkPreset preset,
        MarkSource source = MarkSource::Live,
        uint32_t bank_index = 0,
        uint32_t angles_mask = 0,
        std::string title = {},
        std::vector<std::string> tags = {});

    // -----------------------------------------------------------------------
    // On-Air Tally Protection & Guarded Event Operations
    // -----------------------------------------------------------------------

    void set_on_air_protection(bool enabled);
    [[nodiscard]] bool is_on_air_protection_enabled() const noexcept;

    void update_tally_state(
        bool output_a_on_air,
        bool output_b_on_air = false,
        std::string program_scene_name = {});

    void set_channel_active_event(ReplayChannel channel, std::string event_id);
    void clear_channel_active_event(ReplayChannel channel);

    [[nodiscard]] OnAirTallyState tally_state() const;
    [[nodiscard]] bool is_output_a_on_air() const noexcept;
    [[nodiscard]] bool is_output_b_on_air() const noexcept;
    [[nodiscard]] bool is_event_on_air(const std::string &event_id) const;

    /// Guarded event mutations (blocked if On-Air Tally Protection is enabled and event is ON-AIR).
    CommandResult delete_event(const std::string &event_id);
    CommandResult overwrite_event(const ReplayEventRecord &event);
    CommandResult trim_event(
        const std::string &event_id,
        int64_t new_in_pts_ns,
        int64_t new_out_pts_ns);

    // -----------------------------------------------------------------------
    // Multi-Angle Playlist Playback
    // -----------------------------------------------------------------------

    void set_return_to_live_callback(ReturnToLiveCallback callback);

    bool start_playlist(const PlaylistConfig &config);
    void stop_playlist();
    PlaylistStatus advance_playlist(int64_t wall_delta_ns);
    [[nodiscard]] PlaylistStatus playlist_status() const;

    // -----------------------------------------------------------------------
    // Command Bus
    // -----------------------------------------------------------------------

    /// Register a callback invoked after every valid state transition.
    void add_state_listener(StateListener listener);

    /// Register a callback invoked whenever Mark Out or Quick Mark creates a new event.
    void add_event_created_listener(EventCreatedListener listener);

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

    struct ResolvedPlaylistItem {
        ReplayEventRecord event;
        std::vector<uint32_t> angles;
        double speed = 1.0;
    };

    struct BufferBounds {
        bool valid = false;
        int64_t earliest_pts_ns = 0;
        int64_t latest_pts_ns = 0;
    };

    CommandResult execute_command(const EngineCommand &cmd);
    CommandResult try_transition(EngineState target, const char *action_name);
    void bus_loop();

    [[nodiscard]] uint32_t default_angles_mask_locked() const;
    [[nodiscard]] BufferBounds resolve_buffer_bounds_locked(uint32_t preferred_camera_id = 1) const;
    [[nodiscard]] std::optional<int64_t> resolve_mark_pts_locked(
        MarkSource source,
        std::optional<int64_t> explicit_pts_ns) const;
    [[nodiscard]] std::string format_timecode_locked(int64_t pts_ns) const;
    [[nodiscard]] bool is_event_on_air_locked(const std::string &event_id) const;
    [[nodiscard]] ChannelPlayer *channel_player_locked(ReplayChannel channel) const noexcept;
    void cue_current_playlist_segment_locked();
    void trigger_thumbnail_async(const ReplayEventRecord &event);
    void notify_event_created(const ReplayEventRecord &event);

    mutable std::mutex state_mutex_;
    EngineState state_ = EngineState::Idle;
    std::map<uint32_t, CameraBindingConfig> cameras_;
    std::vector<StateListener> listeners_;
    std::vector<EventCreatedListener> event_created_listeners_;
    CommandHandler command_handler_;

    SessionStore *session_store_ = nullptr;
    std::string session_id_;
    const MasterClock *master_clock_ = nullptr;
    std::map<uint32_t, const ChunkIndex *> camera_indices_;
    ChannelPlayer *player_a_ = nullptr;
    ChannelPlayer *player_b_ = nullptr;

    int64_t min_event_duration_ns_ = kDefaultMinEventDurationNs;
    uint32_t active_bank_ = kMinEventBank;
    PendingMark pending_mark_{};
    ThumbnailGenerator thumbnail_generator_;
    std::filesystem::path thumbnail_dir_;

    OnAirTallyState tally_state_{};

    // Playlist runtime state
    bool playlist_active_ = false;
    bool playlist_completed_ = false;
    ReplayChannel playlist_channel_ = ReplayChannel::A;
    PlaylistEndBehavior playlist_end_behavior_ = PlaylistEndBehavior::HoldLastFrame;
    std::string playlist_return_live_scene_;
    std::vector<ResolvedPlaylistItem> playlist_items_;
    size_t playlist_entry_index_ = 0;
    size_t playlist_angle_index_ = 0;
    uint32_t playlist_loop_count_ = 0;
    ReturnToLiveCallback return_to_live_callback_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::queue<QueuedCommand> queue_;

    std::atomic<uint64_t> next_seq_{1};
    std::atomic<uint64_t> processed_count_{0};
    std::atomic<bool> bus_running_{false};
    std::thread bus_thread_;
};

} // namespace obs_pro_replay
