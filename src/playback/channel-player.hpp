#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace obs_pro_replay {

enum class PlaybackState {
    Stopped,
    Paused,
    Playing
};

[[nodiscard]] const char *playback_state_name(PlaybackState state) noexcept;

struct PlaybackSnapshot {
    std::string channel_name;
    PlaybackState state = PlaybackState::Stopped;
    double speed = 1.0;

    bool has_frame = false;
    int64_t current_pts_ns = 0;
    SmpteTimecode current_timecode{};
    uint64_t current_frame_seq = 0;
    uint64_t current_chunk_id = 0;
    uint64_t current_byte_offset = 0;
    uint32_t current_byte_size = 0;
    bool current_is_keyframe = false;

    std::optional<FrameIndexEntry> decode_start_keyframe;
    bool at_start_boundary = false;
    bool at_end_boundary = false;
};

/// Single-channel replay playback controller ("Replay Output A").
/// Supports Rollback, Frame Step +/-1, 0.25x-1.0x slow-motion speed, and Play/Pause.
class ChannelPlayer {
public:
    static constexpr double kMinSpeed = 0.25;
    static constexpr double kMaxSpeed = 1.0;

    explicit ChannelPlayer(
        std::string channel_name = "Replay Output A",
        const ChunkIndex *index = nullptr,
        const MasterClock *clock = nullptr);

    void attach_index(const ChunkIndex *index);
    void attach_clock(const MasterClock *clock);

    [[nodiscard]] PlaybackState state() const;
    [[nodiscard]] double speed() const;

    /// Set playback speed clamped to [0.25, 1.0]. Returns the applied speed.
    double set_speed(double speed);

    /// Play / Pause / Stop transport controls.
    bool play();
    void pause();
    void stop();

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
    std::optional<FrameIndexEntry> seek_locked(int64_t target_pts_ns);

    std::string channel_name_;
    mutable std::mutex mutex_;
    const ChunkIndex *index_ = nullptr;
    const MasterClock *clock_ = nullptr;

    PlaybackState state_ = PlaybackState::Stopped;
    double speed_ = 1.0;
    double virtual_pts_ns_ = 0.0;
    std::optional<FrameIndexEntry> current_frame_;
    std::optional<FrameIndexEntry> decode_keyframe_;
};

} // namespace obs_pro_replay
