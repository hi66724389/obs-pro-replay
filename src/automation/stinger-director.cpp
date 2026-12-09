#include "automation/stinger-director.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace obs_pro_replay {

namespace {

constexpr int64_t kNsPerMs = 1'000'000LL;

} // namespace

const char *stinger_state_name(StingerState state) noexcept {
    switch (state) {
    case StingerState::Idle:
        return "IDLE";
    case StingerState::IntroWaitingCutPoint:
        return "INTRO_WAITING_CUT_POINT";
    case StingerState::Playing:
        return "PLAYING";
    case StingerState::OutroTriggered:
        return "OUTRO_TRIGGERED";
    case StingerState::Completed:
        return "COMPLETED";
    }
    return "UNKNOWN";
}

int64_t StingerDirector::default_now_ns() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

StingerDirector::StingerDirector(
    StingerConfig config,
    StingerCallbacks callbacks,
    MonotonicNowFn now_fn)
    : config_(std::move(config))
    , callbacks_(std::move(callbacks))
    , now_fn_(std::move(now_fn)) {
    if (!now_fn_) {
        now_fn_ = &StingerDirector::default_now_ns;
    }
}

void StingerDirector::set_config(StingerConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config.cut_point_ms = std::max<int64_t>(0, config.cut_point_ms);
    config.outro_lead_ms = std::max<int64_t>(0, config.outro_lead_ms);
    config.outro_duration_ms = std::max<int64_t>(0, config.outro_duration_ms);
    config_ = std::move(config);
}

StingerConfig StingerDirector::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void StingerDirector::set_callbacks(StingerCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(mutex_);
    callbacks_ = std::move(callbacks);
}

void StingerDirector::attach_channel_player(ChannelPlayer *player) {
    std::lock_guard<std::mutex> lock(mutex_);
    player_ = player;
}

int64_t StingerDirector::current_now_ns_locked() const {
    return now_fn_ ? now_fn_() : default_now_ns();
}

bool StingerDirector::trigger_intro(
    int64_t in_pts_ns,
    int64_t out_pts_ns,
    double playback_speed,
    std::optional<int64_t> explicit_now_ns) {
    if (out_pts_ns <= in_pts_ns) {
        return false;
    }

    StingerCallbacks cb_copy;
    StingerConfig cfg_copy;
    ChannelPlayer *player_copy = nullptr;
    bool start_immediately = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int64_t now_ns = explicit_now_ns.value_or(current_now_ns_locked());

        in_pts_ns_ = in_pts_ns;
        out_pts_ns_ = out_pts_ns;
        intro_started_ns_ = now_ns;
        outro_started_ns_ = 0;
        last_now_ns_ = now_ns;

        const double eff_speed = (std::isfinite(playback_speed) && playback_speed > 0.01) ? playback_speed : 1.0;
        last_remaining_ms_ = static_cast<int64_t>(
            std::llround(static_cast<double>(out_pts_ns - in_pts_ns) / (static_cast<double>(kNsPerMs) * eff_speed)));

        intro_triggered_ = config_.enabled;
        outro_triggered_ = false;
        cb_copy = callbacks_;
        cfg_copy = config_;
        player_copy = player_;

        if (config_.enabled && config_.cut_point_ms > 0) {
            state_ = StingerState::IntroWaitingCutPoint;
            playback_started_ = false;
            active_transition_ = config_.intro_stinger_name;
            active_target_scene_ = config_.replay_scene_name;
            start_immediately = false;
        } else {
            state_ = StingerState::Playing;
            playback_started_ = true;
            active_transition_ = config_.enabled ? config_.intro_stinger_name : std::string{};
            active_target_scene_ = config_.enabled ? config_.replay_scene_name : std::string{};
            start_immediately = true;
        }
    }

    // Step 1: Park channel cleanly at Frame 1 (in_pts_ns).
    if (player_copy != nullptr) {
        player_copy->seek_to_pts(in_pts_ns);
        player_copy->pause();
    }
    if (cb_copy.park_at_first_frame) {
        cb_copy.park_at_first_frame(in_pts_ns);
    }

    // Step 2: Notify OBS to trigger Intro Stinger transition to Replay scene.
    if (cfg_copy.enabled && cb_copy.trigger_obs_transition) {
        cb_copy.trigger_obs_transition(cfg_copy.intro_stinger_name, cfg_copy.replay_scene_name);
    }

    // Step 3: If cut_point_ms == 0 or stinger disabled, begin playback immediately.
    if (start_immediately) {
        if (player_copy != nullptr) {
            player_copy->play();
        }
        if (cb_copy.start_playback) {
            cb_copy.start_playback();
        }
    }

    return true;
}

StingerState StingerDirector::update(
    int64_t now_ns,
    int64_t current_playhead_pts_ns,
    double current_speed) {
    bool should_start_playback = false;
    bool should_trigger_outro = false;
    bool should_complete_outro = false;

    StingerCallbacks cb_copy;
    StingerConfig cfg_copy;
    ChannelPlayer *player_copy = nullptr;
    StingerState resulting_state = StingerState::Idle;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_now_ns_ = std::max(last_now_ns_, now_ns);
        cb_copy = callbacks_;
        cfg_copy = config_;
        player_copy = player_;

        const int64_t rem_pts_ns = std::max<int64_t>(0, out_pts_ns_ - current_playhead_pts_ns);
        const double eff_speed = (std::isfinite(current_speed) && current_speed > 0.01) ? current_speed : 1.0;
        const int64_t remaining_wall_ns = static_cast<int64_t>(
            std::llround(static_cast<double>(rem_pts_ns) / eff_speed));
        last_remaining_ms_ = remaining_wall_ns / kNsPerMs;

        if (state_ == StingerState::IntroWaitingCutPoint) {
            const int64_t elapsed_intro_ns = now_ns - intro_started_ns_;
            if (elapsed_intro_ns >= config_.cut_point_ms * kNsPerMs) {
                state_ = StingerState::Playing;
                playback_started_ = true;
                should_start_playback = true;
            }
        }

        if (state_ == StingerState::Playing && config_.auto_return_to_live && !outro_triggered_) {
            const int64_t lead_ns = config_.outro_lead_ms * kNsPerMs;
            if (remaining_wall_ns <= lead_ns) {
                state_ = StingerState::OutroTriggered;
                outro_triggered_ = true;
                outro_started_ns_ = now_ns;
                active_transition_ = config_.outro_stinger_name;
                active_target_scene_ = config_.target_live_scene_name;
                should_trigger_outro = true;
            }
        } else if (state_ == StingerState::OutroTriggered) {
            const int64_t elapsed_outro_ns = now_ns - outro_started_ns_;
            if (current_playhead_pts_ns >= out_pts_ns_ ||
                (config_.outro_duration_ms > 0 && elapsed_outro_ns >= config_.outro_duration_ms * kNsPerMs)) {
                state_ = StingerState::Completed;
                should_complete_outro = true;
            }
        }

        resulting_state = state_;
    }

    if (should_start_playback) {
        if (player_copy != nullptr) {
            player_copy->play();
        }
        if (cb_copy.start_playback) {
            cb_copy.start_playback();
        }
    }

    if (should_trigger_outro) {
        if (cfg_copy.enabled && cb_copy.trigger_obs_transition) {
            cb_copy.trigger_obs_transition(cfg_copy.outro_stinger_name, cfg_copy.target_live_scene_name);
        }
    }

    if (should_complete_outro && cb_copy.on_outro_complete) {
        cb_copy.on_outro_complete();
    }

    return resulting_state;
}

StingerState StingerDirector::tick(
    int64_t wall_delta_ns,
    int64_t current_playhead_pts_ns,
    double current_speed) {
    int64_t target_now_ns = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_now_ns = last_now_ns_ + std::max<int64_t>(0, wall_delta_ns);
    }
    return update(target_now_ns, current_playhead_pts_ns, current_speed);
}

void StingerDirector::abort() {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = StingerState::Idle;
    intro_triggered_ = false;
    playback_started_ = false;
    outro_triggered_ = false;
    active_transition_.clear();
    active_target_scene_.clear();
}

StingerState StingerDirector::state() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

StingerSnapshot StingerDirector::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    StingerSnapshot snap{};
    snap.state = state_;
    snap.in_pts_ns = in_pts_ns_;
    snap.out_pts_ns = out_pts_ns_;
    snap.elapsed_intro_ms = (intro_started_ns_ > 0 && last_now_ns_ >= intro_started_ns_)
                                ? ((last_now_ns_ - intro_started_ns_) / kNsPerMs)
                                : 0;
    snap.remaining_to_out_ms = last_remaining_ms_;
    snap.intro_triggered = intro_triggered_;
    snap.playback_started = playback_started_;
    snap.outro_triggered = outro_triggered_;
    snap.active_transition = active_transition_;
    snap.active_target_scene = active_target_scene_;
    return snap;
}

} // namespace obs_pro_replay
