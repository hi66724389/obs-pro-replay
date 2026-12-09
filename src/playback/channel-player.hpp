#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/lazy-decoder.hpp"

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace obs_pro_replay {

enum class PlaybackState {
    Stopped,
    Paused,
    Playing
};

[[nodiscard]] const char *playback_state_name(PlaybackState state) noexcept;

struct PlaybackSnapshot {
    std::string channel_name;
    uint32_t active_camera_id = 1;
    PlaybackState state = PlaybackState::Stopped;
    double speed = 1.0;

    bool has_frame = false;
    int64_t current_pts_ns = 0;
    int64_t precise_pts_ns = 0;
    SmpteTimecode current_timecode{};
    uint64_t current_frame_seq = 0;
    uint64_t current_chunk_id = 0;
    uint64_t current_byte_offset = 0;
    uint32_t current_byte_size = 0;
    bool current_is_keyframe = false;

    std::optional<FrameIndexEntry> decode_start_keyframe;
    std::optional<FrameIndexEntry> next_frame;
    bool frame_blending_enabled = false;
    float blend_alpha = 0.0f;

    bool at_start_boundary = false;
    bool at_end_boundary = false;
};

/// Single-channel replay playback controller ("Replay Output A" or "Replay Output B").
/// Supports 1-8 camera angle switching at matching Master PTS (<1 frame error),
/// Rollback, Frame Step +/-1, 0.25x-1.0x slow-motion speed, fractional blend weight, and Play/Pause.
class ChannelPlayer {
public:
    static constexpr double kMinSpeed = 0.25;
    static constexpr double kMaxSpeed = 1.0;

    explicit ChannelPlayer(
        std::string channel_name = "Replay Output A",
        const ChunkIndex *index = nullptr,
        const MasterClock *clock = nullptr,
        uint32_t initial_camera_id = 1);

    /// Phase 1 compatibility helper: binds `index` to camera 1 and selects camera 1.
    void attach_index(const ChunkIndex *index);

    /// Multi-camera index binding for cameras 1..8.
    void attach_camera_index(uint32_t camera_id, const ChunkIndex *index);
    void detach_camera_index(uint32_t camera_id);
    [[nodiscard]] const ChunkIndex *camera_index(uint32_t camera_id) const;
    [[nodiscard]] uint32_t active_camera_id() const;
    [[nodiscard]] std::vector<uint32_t> bound_camera_ids() const;

    void attach_clock(const MasterClock *clock);

    void set_frame_blending_enabled(bool enabled);
    [[nodiscard]] bool frame_blending_enabled() const;

    [[nodiscard]] PlaybackState state() const;
    [[nodiscard]] double speed() const;

    /// Set playback speed clamped to [0.25, 1.0]. Returns the applied speed.
    double set_speed(double speed);

    /// Play / Pause / Stop transport controls.
    bool play();
    void pause();
    void stop();

    /// Switch active camera angle (1..8) while staying on the exact current Master PTS
    /// (< 1 frame error), preserving current playback speed and Playing/Paused/Stopped state.
    std::optional<FrameIndexEntry> switch_angle(uint32_t target_camera_id);

    /// Rollback `seconds` from the live edge (or from current head when from_live_edge is false).
    /// Clamps cleanly to the indexed ring-buffer bounds and locates the preceding keyframe.
    std::optional<FrameIndexEntry> rollback(double seconds, bool from_live_edge = true, bool auto_play = true);

    /// Seek to an explicit Master PTS (ns) or SMPTE timecode.
    std::optional<FrameIndexEntry> seek_to_pts(int64_t target_pts_ns);
    std::optional<FrameIndexEntry> seek_to_timecode(const SmpteTimecode &tc);

    /// Step +/-1 (or arbitrary delta) indexed frames. Automatically pauses playback.
    std::optional<FrameIndexEntry> step_frame(int64_t delta);

    /// Advance playback by wall_delta_ns scaled by current speed (0.25x - 1.0x).
    /// Returns the active FrameIndexEntry after advancement (if any).
    std::optional<FrameIndexEntry> advance(int64_t wall_delta_ns);

    [[nodiscard]] PlaybackSnapshot snapshot() const;

private:
    [[nodiscard]] const ChunkIndex *active_index_locked() const noexcept;
    [[nodiscard]] std::optional<FrameIndexEntry> find_closest_frame_locked(
        const ChunkIndex *idx,
        int64_t target_pts_ns) const;
    void update_blend_state_locked(const ChunkIndex *idx);
    std::optional<FrameIndexEntry> seek_locked(int64_t target_pts_ns, bool preserve_precise_pts = false);

    std::string channel_name_;
    mutable std::mutex mutex_;
    std::map<uint32_t, const ChunkIndex *> camera_indices_;
    uint32_t active_camera_id_ = 1;
    const MasterClock *clock_ = nullptr;

    PlaybackState state_ = PlaybackState::Stopped;
    double speed_ = 1.0;
    double virtual_pts_ns_ = 0.0;
    bool has_virtual_pts_ = false;
    bool frame_blending_enabled_ = false;
    float blend_alpha_ = 0.0f;

    std::optional<FrameIndexEntry> current_frame_;
    std::optional<FrameIndexEntry> next_frame_;
    std::optional<FrameIndexEntry> decode_keyframe_;
};

/// Coordinates dual replay channels (Channel A & Channel B) with independent or Linked (A|B)
/// transport control and on-demand (Lazy) hardware decoding via LazyDecoderManager.
class DualChannelController {
public:
    DualChannelController(
        ChannelPlayer *player_a,
        ChannelPlayer *player_b,
        LazyDecoderManager *decoder_manager = nullptr);

    void set_linked_mode(bool linked);
    [[nodiscard]] bool is_linked_mode() const;

    [[nodiscard]] ChannelPlayer *player(ReplayChannel channel) const noexcept;
    [[nodiscard]] LazyDecoderManager *decoder_manager() const noexcept { return decoder_manager_; }

    /// Attach a camera's ChunkIndex (1..8) to both Channel A and Channel B simultaneously.
    void attach_camera_index(uint32_t camera_id, const ChunkIndex *index);

    /// Switch angle on the specified channel (keeps Master PTS, speed, and play state;
    /// immediately updates LazyDecoderManager so only active A/B cameras hold decoders).
    std::optional<FrameIndexEntry> switch_angle(ReplayChannel channel, uint32_t target_camera_id);

    double set_speed(ReplayChannel channel, double speed);
    bool play(ReplayChannel channel);
    void pause(ReplayChannel channel);
    void stop(ReplayChannel channel);
    std::optional<FrameIndexEntry> rollback(
        ReplayChannel channel,
        double seconds,
        bool from_live_edge = true,
        bool auto_play = true);
    std::optional<FrameIndexEntry> seek_to_pts(ReplayChannel channel, int64_t target_pts_ns);
    std::optional<FrameIndexEntry> seek_to_timecode(ReplayChannel channel, const SmpteTimecode &tc);
    std::optional<FrameIndexEntry> step_frame(ReplayChannel channel, int64_t delta);

    /// Advance a single channel; in Linked Mode keeps the partner channel locked to the same PTS.
    std::optional<FrameIndexEntry> advance(ReplayChannel channel, int64_t wall_delta_ns);

    /// Advance both channels in one tick (lockstep when Linked, independent otherwise).
    void advance_both(int64_t wall_delta_ns);

    /// Sync active decoder sessions for Channel A and Channel B.
    void sync_decoder_sessions();

private:
    static ReplayChannel partner_of(ReplayChannel channel) noexcept {
        return channel == ReplayChannel::A ? ReplayChannel::B : ReplayChannel::A;
    }

    ChannelPlayer *player_a_ = nullptr;
    ChannelPlayer *player_b_ = nullptr;
    LazyDecoderManager *decoder_manager_ = nullptr;

    mutable std::mutex mutex_;
    bool linked_mode_ = false;
};

} // namespace obs_pro_replay
