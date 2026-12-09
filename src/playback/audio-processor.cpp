#include "playback/audio-processor.hpp"

#include <algorithm>
#include <cmath>

namespace obs_pro_replay {

const char *audio_mode_name(AudioMode mode) noexcept {
    switch (mode) {
    case AudioMode::FollowVideo:
        return "follow_video";
    case AudioMode::LockedCam:
        return "locked_cam";
    }
    return "follow_video";
}

AudioProcessor::AudioProcessor(AudioProcessorConfig config)
    : config_(config) {
    config_.locked_camera_id = std::clamp(config_.locked_camera_id, kMinCameraCount, kMaxCameraCount);
    config_.bgm_gain = std::clamp(config_.bgm_gain, 0.0f, 1.0f);
    config_.program_gain = std::clamp(config_.program_gain, 0.0f, 1.0f);
    config_.fade_duration_ms = std::max(0.0, config_.fade_duration_ms);
    if (config_.sample_rate == 0) {
        config_.sample_rate = 48000;
    }
    if (config_.channels == 0) {
        config_.channels = 2;
    }

    active_audio_camera_id_ = resolve_audio_camera_locked(active_video_camera_id_);
    recompute_targets_locked();
    current_cam_gain_ = target_cam_gain_;
    current_bgm_gain_ = target_bgm_gain_;
}

void AudioProcessor::set_config(AudioProcessorConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config.locked_camera_id = std::clamp(config.locked_camera_id, kMinCameraCount, kMaxCameraCount);
    config.bgm_gain = std::clamp(config.bgm_gain, 0.0f, 1.0f);
    config.program_gain = std::clamp(config.program_gain, 0.0f, 1.0f);
    config.fade_duration_ms = std::max(0.0, config.fade_duration_ms);
    if (config.sample_rate == 0) {
        config.sample_rate = 48000;
    }
    if (config.channels == 0) {
        config.channels = 2;
    }
    config_ = config;
    const uint32_t new_audio_cam = resolve_audio_camera_locked(active_video_camera_id_);
    if (new_audio_cam != active_audio_camera_id_) {
        active_audio_camera_id_ = new_audio_cam;
        ++audio_camera_switch_count_;
        audio_continuity_preserved_ = false;
    }
    recompute_targets_locked();
}

AudioProcessorConfig AudioProcessor::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void AudioProcessor::set_mode(AudioMode mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.mode = mode;
    const uint32_t new_audio_cam = resolve_audio_camera_locked(active_video_camera_id_);
    if (new_audio_cam != active_audio_camera_id_) {
        active_audio_camera_id_ = new_audio_cam;
        ++audio_camera_switch_count_;
        audio_continuity_preserved_ = false;
    }
    recompute_targets_locked();
}

void AudioProcessor::lock_audio_to_camera(uint32_t camera_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.mode = AudioMode::LockedCam;
    config_.locked_camera_id = std::clamp(camera_id, kMinCameraCount, kMaxCameraCount);
    if (active_audio_camera_id_ != config_.locked_camera_id) {
        active_audio_camera_id_ = config_.locked_camera_id;
        ++audio_camera_switch_count_;
        audio_continuity_preserved_ = false;
    } else {
        audio_continuity_preserved_ = true;
    }
    recompute_targets_locked();
}

void AudioProcessor::unlock_follow_video() {
    set_mode(AudioMode::FollowVideo);
}

void AudioProcessor::set_mute_below_speed(bool enabled, double threshold) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.mute_below_speed = enabled;
    if (std::isfinite(threshold) && threshold >= 0.0) {
        config_.mute_speed_threshold = threshold;
    }
    recompute_targets_locked();
}

void AudioProcessor::set_bgm_toggle(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.bgm_toggle = enabled;
    recompute_targets_locked();
}

void AudioProcessor::set_bgm_gain(float gain) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::isfinite(gain)) {
        config_.bgm_gain = std::clamp(gain, 0.0f, 1.0f);
    }
    recompute_targets_locked();
}

void AudioProcessor::set_bgm_replaces_cam_audio(bool replaces) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.bgm_replaces_cam_audio = replaces;
    recompute_targets_locked();
}

void AudioProcessor::set_program_gain(float gain) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::isfinite(gain)) {
        config_.program_gain = std::clamp(gain, 0.0f, 1.0f);
    }
    recompute_targets_locked();
}

uint32_t AudioProcessor::resolve_audio_camera_locked(uint32_t video_cam) const noexcept {
    if (config_.mode == AudioMode::LockedCam) {
        return config_.locked_camera_id;
    }
    return std::clamp(video_cam, kMinCameraCount, kMaxCameraCount);
}

bool AudioProcessor::should_mute_for_speed_locked(double speed) const noexcept {
    if (!config_.mute_below_speed) {
        return false;
    }
    if (!std::isfinite(speed)) {
        return true;
    }
    // Mute on reverse playback (speed < 0.0) or slow-motion strictly below threshold (default 0.75x).
    return (speed < 0.0) || (speed < config_.mute_speed_threshold);
}

void AudioProcessor::recompute_targets_locked() {
    muted_by_speed_ = should_mute_for_speed_locked(playback_speed_);
    const bool cam_replaced_by_bgm = config_.bgm_toggle && config_.bgm_replaces_cam_audio;
    target_cam_gain_ = (muted_by_speed_ || cam_replaced_by_bgm) ? 0.0f : config_.program_gain;
    target_bgm_gain_ = config_.bgm_toggle ? config_.bgm_gain : 0.0f;
}

float AudioProcessor::gain_step_per_frame_locked() const noexcept {
    if (config_.fade_duration_ms <= 0.0) {
        return 1.0f;
    }
    const double fade_frames =
        (config_.fade_duration_ms / 1000.0) * static_cast<double>(config_.sample_rate);
    if (fade_frames < 1.0) {
        return 1.0f;
    }
    return static_cast<float>(1.0 / fade_frames);
}

uint32_t AudioProcessor::resolve_audio_camera(uint32_t active_video_camera_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resolve_audio_camera_locked(active_video_camera_id);
}

bool AudioProcessor::should_mute_for_speed(double speed) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return should_mute_for_speed_locked(speed);
}

AudioRoutingState AudioProcessor::update_playback(uint32_t active_video_camera_id, double speed) {
    std::lock_guard<std::mutex> lock(mutex_);
    active_video_camera_id_ = std::clamp(active_video_camera_id, kMinCameraCount, kMaxCameraCount);
    if (std::isfinite(speed)) {
        playback_speed_ = speed;
    }

    const uint32_t new_audio_cam = resolve_audio_camera_locked(active_video_camera_id_);
    if (new_audio_cam != active_audio_camera_id_) {
        active_audio_camera_id_ = new_audio_cam;
        ++audio_camera_switch_count_;
        audio_continuity_preserved_ = false;
    } else {
        audio_continuity_preserved_ = true;
    }

    recompute_targets_locked();

    AudioRoutingState s{};
    s.mode = config_.mode;
    s.active_video_camera_id = active_video_camera_id_;
    s.active_audio_camera_id = active_audio_camera_id_;
    s.locked_camera_id = config_.locked_camera_id;
    s.playback_speed = playback_speed_;
    s.mute_below_speed = config_.mute_below_speed;
    s.mute_speed_threshold = config_.mute_speed_threshold;
    s.muted_by_speed = muted_by_speed_;
    s.bgm_toggle = config_.bgm_toggle;
    s.bgm_replaces_cam_audio = config_.bgm_replaces_cam_audio;
    s.target_cam_gain = target_cam_gain_;
    s.current_cam_gain = current_cam_gain_;
    s.target_bgm_gain = target_bgm_gain_;
    s.current_bgm_gain = current_bgm_gain_;
    s.audio_continuity_preserved = audio_continuity_preserved_;
    s.audio_camera_switch_count = audio_camera_switch_count_;
    return s;
}

AudioBlockStats AudioProcessor::process_interleaved(
    const std::map<uint32_t, std::span<const float>> &camera_audio,
    std::span<const float> bgm_audio,
    std::span<float> output_interleaved,
    size_t num_frames) {
    std::lock_guard<std::mutex> lock(mutex_);

    const size_t ch = static_cast<size_t>(config_.channels);
    const size_t required_samples = num_frames * ch;
    const size_t safe_frames = (ch > 0 && output_interleaved.size() >= required_samples)
                                   ? num_frames
                                   : (ch > 0 ? output_interleaved.size() / ch : 0u);

    std::span<const float> cam_buf;
    if (const auto it = camera_audio.find(active_audio_camera_id_); it != camera_audio.end()) {
        cam_buf = it->second;
    }

    const float step = gain_step_per_frame_locked();

    AudioBlockStats stats{};
    stats.active_audio_camera_id = active_audio_camera_id_;
    stats.muted_by_speed = muted_by_speed_;
    stats.bgm_active = config_.bgm_toggle;
    stats.start_cam_gain = current_cam_gain_;
    stats.start_bgm_gain = current_bgm_gain_;

    double sum_sq = 0.0;
    float peak = 0.0f;

    auto ramp_toward = [step](float current, float target) noexcept -> float {
        if (current < target) {
            return std::min(target, current + step);
        }
        if (current > target) {
            return std::max(target, current - step);
        }
        return target;
    };

    for (size_t f = 0; f < safe_frames; ++f) {
        current_cam_gain_ = ramp_toward(current_cam_gain_, target_cam_gain_);
        current_bgm_gain_ = ramp_toward(current_bgm_gain_, target_bgm_gain_);

        for (size_t c = 0; c < ch; ++c) {
            const size_t idx = f * ch + c;
            const float cam_sample = (idx < cam_buf.size()) ? cam_buf[idx] : 0.0f;
            const float bgm_sample = (idx < bgm_audio.size()) ? bgm_audio[idx] : 0.0f;
            const float mixed = std::clamp(
                cam_sample * current_cam_gain_ + bgm_sample * current_bgm_gain_,
                -1.0f,
                1.0f);
            output_interleaved[idx] = mixed;

            const float abs_v = std::fabs(mixed);
            if (abs_v > peak) {
                peak = abs_v;
            }
            sum_sq += static_cast<double>(mixed) * static_cast<double>(mixed);
        }
    }

    stats.end_cam_gain = current_cam_gain_;
    stats.end_bgm_gain = current_bgm_gain_;
    stats.peak_abs = peak;
    const size_t total_samples = safe_frames * ch;
    stats.rms = total_samples > 0
                    ? static_cast<float>(std::sqrt(sum_sq / static_cast<double>(total_samples)))
                    : 0.0f;
    return stats;
}

AudioRoutingState AudioProcessor::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    AudioRoutingState s{};
    s.mode = config_.mode;
    s.active_video_camera_id = active_video_camera_id_;
    s.active_audio_camera_id = active_audio_camera_id_;
    s.locked_camera_id = config_.locked_camera_id;
    s.playback_speed = playback_speed_;
    s.mute_below_speed = config_.mute_below_speed;
    s.mute_speed_threshold = config_.mute_speed_threshold;
    s.muted_by_speed = muted_by_speed_;
    s.bgm_toggle = config_.bgm_toggle;
    s.bgm_replaces_cam_audio = config_.bgm_replaces_cam_audio;
    s.target_cam_gain = target_cam_gain_;
    s.current_cam_gain = current_cam_gain_;
    s.target_bgm_gain = target_bgm_gain_;
    s.current_bgm_gain = current_bgm_gain_;
    s.audio_continuity_preserved = audio_continuity_preserved_;
    s.audio_camera_switch_count = audio_camera_switch_count_;
    return s;
}

} // namespace obs_pro_replay
