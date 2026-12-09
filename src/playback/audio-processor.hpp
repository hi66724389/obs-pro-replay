#pragma once

#include "core/master-clock.hpp"

#include <cstdint>
#include <map>
#include <mutex>
#include <span>

namespace obs_pro_replay {

enum class AudioMode {
    /// Audio source automatically follows the active video camera angle.
    FollowVideo,
    /// Audio Lock to Cam X: switching video camera angles keeps the locked main camera's
    /// audio track continuous without drop or interruption.
    LockedCam
};

[[nodiscard]] const char *audio_mode_name(AudioMode mode) noexcept;

struct AudioProcessorConfig {
    AudioMode mode = AudioMode::FollowVideo;
    /// Locked audio camera ID (1..8), active when mode == AudioMode::LockedCam.
    uint32_t locked_camera_id = 1;

    /// Automatically fade out and mute camera audio when speed < mute_speed_threshold or reverse (speed < 0).
    bool mute_below_speed = true;
    double mute_speed_threshold = 0.75;

    /// Enable replay-dedicated BGM track mixing/switching.
    bool bgm_toggle = false;
    float bgm_gain = 0.5f;
    float program_gain = 1.0f;
    /// If true, enabling bgm_toggle replaces camera audio with BGM; if false, mixes BGM with camera audio.
    bool bgm_replaces_cam_audio = false;

    /// Linear fade-in / fade-out ramp duration (ms) to prevent audible clicks.
    double fade_duration_ms = 25.0;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
};

struct AudioRoutingState {
    AudioMode mode = AudioMode::FollowVideo;
    uint32_t active_video_camera_id = 1;
    uint32_t active_audio_camera_id = 1;
    uint32_t locked_camera_id = 1;
    double playback_speed = 1.0;

    bool mute_below_speed = true;
    double mute_speed_threshold = 0.75;
    bool muted_by_speed = false;

    bool bgm_toggle = false;
    bool bgm_replaces_cam_audio = false;

    float target_cam_gain = 1.0f;
    float current_cam_gain = 1.0f;
    float target_bgm_gain = 0.0f;
    float current_bgm_gain = 0.0f;

    /// True if the most recent video angle update kept the same audio camera without interruption.
    bool audio_continuity_preserved = true;
    /// Total number of times the active audio source camera changed.
    uint64_t audio_camera_switch_count = 0;
};

struct AudioBlockStats {
    uint32_t active_audio_camera_id = 1;
    bool muted_by_speed = false;
    bool bgm_active = false;
    float start_cam_gain = 0.0f;
    float end_cam_gain = 0.0f;
    float start_bgm_gain = 0.0f;
    float end_bgm_gain = 0.0f;
    float peak_abs = 0.0f;
    float rms = 0.0f;
};

/// Broadcast replay audio router & DSP processor supporting:
/// - `follow_video` vs `locked_cam` (Audio Lock to Cam X without audio breaks on angle cuts)
/// - `mute_below_speed` (smooth fade-out mute below 0.75x or during reverse playback)
/// - `bgm_toggle` (smoothly faded replay BGM mixing or replacement)
class AudioProcessor {
public:
    explicit AudioProcessor(AudioProcessorConfig config = {});

    void set_config(AudioProcessorConfig config);
    [[nodiscard]] AudioProcessorConfig config() const;

    void set_mode(AudioMode mode);
    void lock_audio_to_camera(uint32_t camera_id);
    void unlock_follow_video();

    void set_mute_below_speed(bool enabled, double threshold = 0.75);
    void set_bgm_toggle(bool enabled);
    void set_bgm_gain(float gain);
    void set_bgm_replaces_cam_audio(bool replaces);
    void set_program_gain(float gain);

    /// Resolve which camera's audio track should be active for a given video camera ID.
    [[nodiscard]] uint32_t resolve_audio_camera(uint32_t active_video_camera_id) const;

    /// Check whether camera audio must be muted for the given playback speed (slow-mo < threshold or reverse).
    [[nodiscard]] bool should_mute_for_speed(double speed) const;

    /// Update current video camera angle and playback speed; updates target gains and continuity stats.
    AudioRoutingState update_playback(uint32_t active_video_camera_id, double speed);

    /// Process a block of interleaved float PCM samples (`num_frames * channels` samples).
    /// Applies smooth fade ramps for speed-mute and BGM toggle, selects the routed camera audio,
    /// mixes BGM when enabled, and soft-clamps output to [-1.0f, 1.0f].
    AudioBlockStats process_interleaved(
        const std::map<uint32_t, std::span<const float>> &camera_audio,
        std::span<const float> bgm_audio,
        std::span<float> output_interleaved,
        size_t num_frames);

    [[nodiscard]] AudioRoutingState state() const;

private:
    void recompute_targets_locked();
    [[nodiscard]] uint32_t resolve_audio_camera_locked(uint32_t video_cam) const noexcept;
    [[nodiscard]] bool should_mute_for_speed_locked(double speed) const noexcept;
    [[nodiscard]] float gain_step_per_frame_locked() const noexcept;

    mutable std::mutex mutex_;
    AudioProcessorConfig config_{};

    uint32_t active_video_camera_id_ = 1;
    uint32_t active_audio_camera_id_ = 1;
    double playback_speed_ = 1.0;

    bool muted_by_speed_ = false;
    float target_cam_gain_ = 1.0f;
    float current_cam_gain_ = 1.0f;
    float target_bgm_gain_ = 0.0f;
    float current_bgm_gain_ = 0.0f;

    bool audio_continuity_preserved_ = true;
    uint64_t audio_camera_switch_count_ = 0;
};

} // namespace obs_pro_replay
