#pragma once

#include "playback/channel-player.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace obs_pro_replay {

enum class StingerState {
    Idle,
    IntroWaitingCutPoint,
    Playing,
    OutroTriggered,
    Completed
};

[[nodiscard]] const char *stinger_state_name(StingerState state) noexcept;

struct StingerConfig {
    std::string intro_stinger_name = "Replay Intro Stinger";
    std::string outro_stinger_name = "Replay Outro Stinger";
    std::string replay_scene_name = "Replay";
    std::string target_live_scene_name = "Live";

    /// Milliseconds to hold channel parked on frame 1 after triggering Intro Stinger
    /// before starting motion playback.
    int64_t cut_point_ms = 350;

    /// Milliseconds before Out point at which Outro Stinger + switch to target_live_scene triggers.
    int64_t outro_lead_ms = 400;

    /// Duration after outro trigger before transitioning to Completed.
    int64_t outro_duration_ms = 500;

    bool enabled = true;
    bool auto_return_to_live = true;
};

struct StingerCallbacks {
    /// Park the replay channel (seek & pause) at the clip's first frame (in_pts_ns).
    std::function<void(int64_t in_pts_ns)> park_at_first_frame;

    /// Notify OBS frontend to activate `transition_name` and switch Program to `target_scene`.
    std::function<void(const std::string &transition_name, const std::string &target_scene)>
        trigger_obs_transition;

    /// Release channel playback motion once `cut_point_ms` has elapsed.
    std::function<void()> start_playback;

    /// Optional callback invoked when the outro transition completes.
    std::function<void()> on_outro_complete;
};

struct StingerSnapshot {
    StingerState state = StingerState::Idle;
    int64_t in_pts_ns = 0;
    int64_t out_pts_ns = 0;
    int64_t elapsed_intro_ms = 0;
    int64_t remaining_to_out_ms = 0;
    bool intro_triggered = false;
    bool playback_started = false;
    bool outro_triggered = false;
    std::string active_transition;
    std::string active_target_scene;
};

/// Broadcast Stinger transition & scene-switch automation state machine:
/// 1. Parks replay channel at Frame 1 (in_pts_ns) and triggers Intro Stinger -> Replay scene.
/// 2. Waits precisely `cut_point_ms` before starting video motion.
/// 3. Monitors remaining time to Out point; at `outro_lead_ms` before Out, triggers
///    Outro Stinger and switches back to the configured target Live scene.
class StingerDirector {
public:
    using MonotonicNowFn = std::function<int64_t()>;

    explicit StingerDirector(
        StingerConfig config = {},
        StingerCallbacks callbacks = {},
        MonotonicNowFn now_fn = {});

    void set_config(StingerConfig config);
    [[nodiscard]] StingerConfig config() const;

    void set_callbacks(StingerCallbacks callbacks);

    /// Optional convenience binding: automatically parks/plays the attached ChannelPlayer.
    void attach_channel_player(ChannelPlayer *player);

    /// Start an Intro Stinger -> Cut Point -> Play -> Outro Lead sequence for [in_pts_ns, out_pts_ns].
    bool trigger_intro(
        int64_t in_pts_ns,
        int64_t out_pts_ns,
        double playback_speed = 1.0,
        std::optional<int64_t> explicit_now_ns = std::nullopt);

    /// Advance state machine using an explicit monotonic timestamp (ns) and current playhead PTS (ns).
    StingerState update(
        int64_t now_ns,
        int64_t current_playhead_pts_ns,
        double current_speed = 1.0);

    /// Advance state machine by wall-clock delta (ns) relative to internal virtual clock.
    StingerState tick(
        int64_t wall_delta_ns,
        int64_t current_playhead_pts_ns,
        double current_speed = 1.0);

    /// Cancel any in-flight stinger sequence and return to Idle.
    void abort();

    [[nodiscard]] StingerState state() const noexcept;
    [[nodiscard]] StingerSnapshot snapshot() const;

private:
    static int64_t default_now_ns();
    [[nodiscard]] int64_t current_now_ns_locked() const;

    mutable std::mutex mutex_;
    StingerConfig config_{};
    StingerCallbacks callbacks_{};
    MonotonicNowFn now_fn_;
    ChannelPlayer *player_ = nullptr;

    StingerState state_ = StingerState::Idle;
    int64_t in_pts_ns_ = 0;
    int64_t out_pts_ns_ = 0;
    int64_t intro_started_ns_ = 0;
    int64_t outro_started_ns_ = 0;
    int64_t last_now_ns_ = 0;
    int64_t last_remaining_ms_ = 0;
    bool intro_triggered_ = false;
    bool playback_started_ = false;
    bool outro_triggered_ = false;
    std::string active_transition_;
    std::string active_target_scene_;
};

} // namespace obs_pro_replay
