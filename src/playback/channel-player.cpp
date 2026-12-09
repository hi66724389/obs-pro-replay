#include "playback/channel-player.hpp"

#include <algorithm>
#include <cmath>

namespace obs_pro_replay {

namespace {

constexpr double kNanosecondsPerSecond = 1'000'000'000.0;

} // namespace

const char *playback_state_name(PlaybackState state) noexcept {
    switch (state) {
    case PlaybackState::Stopped:
        return "STOPPED";
    case PlaybackState::Paused:
        return "PAUSED";
    case PlaybackState::Playing:
        return "PLAYING";
    }
    return "UNKNOWN";
}

ChannelPlayer::ChannelPlayer(
    std::string channel_name,
    const ChunkIndex *index,
    const MasterClock *clock)
    : channel_name_(std::move(channel_name))
    , index_(index)
    , clock_(clock) {}

void ChannelPlayer::attach_index(const ChunkIndex *index) {
    std::lock_guard<std::mutex> lock(mutex_);
    index_ = index;
}

void ChannelPlayer::attach_clock(const MasterClock *clock) {
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = clock;
}

PlaybackState ChannelPlayer::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

double ChannelPlayer::speed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return speed_;
}

double ChannelPlayer::set_speed(double speed) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!std::isfinite(speed)) {
        return speed_;
    }
    speed_ = std::clamp(speed, kMinSpeed, kMaxSpeed);
    return speed_;
}

bool ChannelPlayer::play() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!index_ || index_->empty()) {
        return false;
    }
    if (!current_frame_.has_value()) {
        const auto first = index_->first_frame();
        if (!first) {
            return false;
        }
        current_frame_ = first;
        virtual_pts_ns_ = static_cast<double>(first->master_pts_ns);
        decode_keyframe_ = index_->find_preceding_keyframe(first->master_pts_ns);
    }
    state_ = PlaybackState::Playing;
    return true;
}

void ChannelPlayer::pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == PlaybackState::Playing) {
        state_ = PlaybackState::Paused;
    }
}

void ChannelPlayer::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = PlaybackState::Stopped;
    current_frame_.reset();
    decode_keyframe_.reset();
    virtual_pts_ns_ = 0.0;
}

std::optional<FrameIndexEntry> ChannelPlayer::seek_locked(int64_t target_pts_ns) {
    if (!index_ || index_->empty()) {
        return std::nullopt;
    }

    const auto earliest = index_->earliest_pts_ns();
    const auto latest = index_->latest_pts_ns();
    if (!earliest || !latest) {
        return std::nullopt;
    }

    const int64_t clamped_pts = std::clamp(target_pts_ns, *earliest, *latest);
    const auto found = index_->find_by_pts(clamped_pts);
    if (!found) {
        return std::nullopt;
    }

    current_frame_ = found;
    virtual_pts_ns_ = static_cast<double>(found->master_pts_ns);
    decode_keyframe_ = index_->find_preceding_keyframe(found->master_pts_ns);
    return current_frame_;
}

std::optional<FrameIndexEntry> ChannelPlayer::rollback(
    double seconds,
    bool from_live_edge,
    bool auto_play) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!index_ || index_->empty()) {
        return std::nullopt;
    }

    const double clamped_sec = std::max(0.0, std::isfinite(seconds) ? seconds : 0.0);
    const int64_t rollback_ns = static_cast<int64_t>(std::llround(clamped_sec * kNanosecondsPerSecond));

    int64_t base_pts = 0;
    if (from_live_edge || !current_frame_.has_value()) {
        const auto latest = index_->latest_pts_ns();
        if (!latest) {
            return std::nullopt;
        }
        base_pts = *latest;
    } else {
        base_pts = current_frame_->master_pts_ns;
    }

    const auto target = seek_locked(base_pts - rollback_ns);
    if (target) {
        state_ = auto_play ? PlaybackState::Playing : PlaybackState::Paused;
    }
    return target;
}

std::optional<FrameIndexEntry> ChannelPlayer::seek_to_pts(int64_t target_pts_ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto target = seek_locked(target_pts_ns);
    if (target && state_ == PlaybackState::Stopped) {
        state_ = PlaybackState::Paused;
    }
    return target;
}

std::optional<FrameIndexEntry> ChannelPlayer::seek_to_timecode(const SmpteTimecode &tc) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!index_ || index_->empty()) {
        return std::nullopt;
    }

    if (const auto exact = index_->find_by_timecode(tc)) {
        current_frame_ = exact;
        virtual_pts_ns_ = static_cast<double>(exact->master_pts_ns);
        decode_keyframe_ = index_->find_preceding_keyframe(exact->master_pts_ns);
        if (state_ == PlaybackState::Stopped) {
            state_ = PlaybackState::Paused;
        }
        return current_frame_;
    }

    if (clock_) {
        if (const auto pts = clock_->timecode_to_pts(tc)) {
            const auto target = seek_locked(*pts);
            if (target && state_ == PlaybackState::Stopped) {
                state_ = PlaybackState::Paused;
            }
            return target;
        }
    }
    return std::nullopt;
}

std::optional<FrameIndexEntry> ChannelPlayer::step_frame(int64_t delta) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!index_ || index_->empty()) {
        return std::nullopt;
    }

    // Frame stepping always switches transport to Paused for deterministic jogging.
    state_ = PlaybackState::Paused;

    uint64_t anchor_seq = 0;
    if (current_frame_.has_value()) {
        anchor_seq = current_frame_->frame_seq;
    } else if (const auto latest = index_->last_frame()) {
        anchor_seq = latest->frame_seq;
    } else {
        return std::nullopt;
    }

    const auto stepped = index_->step_frame(anchor_seq, delta);
    if (!stepped) {
        return std::nullopt;
    }

    current_frame_ = stepped;
    virtual_pts_ns_ = static_cast<double>(stepped->master_pts_ns);
    decode_keyframe_ = index_->find_preceding_keyframe(stepped->master_pts_ns);
    return current_frame_;
}

std::optional<FrameIndexEntry> ChannelPlayer::advance(int64_t wall_delta_ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != PlaybackState::Playing || !index_ || index_->empty() || wall_delta_ns <= 0) {
        return current_frame_;
    }

    if (!current_frame_.has_value()) {
        const auto first = index_->first_frame();
        if (!first) {
            return std::nullopt;
        }
        current_frame_ = first;
        virtual_pts_ns_ = static_cast<double>(first->master_pts_ns);
        decode_keyframe_ = index_->find_preceding_keyframe(first->master_pts_ns);
    }

    const auto earliest = index_->earliest_pts_ns();
    const auto latest = index_->latest_pts_ns();
    if (!earliest || !latest) {
        return current_frame_;
    }

    // If the ring buffer evicted past our current playhead, catch up to earliest valid frame.
    if (virtual_pts_ns_ < static_cast<double>(*earliest)) {
        virtual_pts_ns_ = static_cast<double>(*earliest);
    }

    virtual_pts_ns_ += static_cast<double>(wall_delta_ns) * speed_;
    const double max_pts = static_cast<double>(*latest);
    if (virtual_pts_ns_ >= max_pts) {
        virtual_pts_ns_ = max_pts;
    }

    const int64_t target_pts = static_cast<int64_t>(std::llround(virtual_pts_ns_));
    const auto found = index_->find_by_pts(target_pts);
    if (found) {
        current_frame_ = found;
        decode_keyframe_ = index_->find_preceding_keyframe(found->master_pts_ns);
    }
    return current_frame_;
}

PlaybackSnapshot ChannelPlayer::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    PlaybackSnapshot snap{};
    snap.channel_name = channel_name_;
    snap.state = state_;
    snap.speed = speed_;

    if (current_frame_.has_value()) {
        snap.has_frame = true;
        snap.current_pts_ns = current_frame_->master_pts_ns;
        snap.current_timecode = current_frame_->timecode;
        snap.current_frame_seq = current_frame_->frame_seq;
        snap.current_chunk_id = current_frame_->chunk_id;
        snap.current_byte_offset = current_frame_->byte_offset;
        snap.current_byte_size = current_frame_->byte_size;
        snap.current_is_keyframe = current_frame_->is_keyframe;
        snap.decode_start_keyframe = decode_keyframe_;

        if (index_ && !index_->empty()) {
            const auto first = index_->first_frame();
            const auto last = index_->last_frame();
            snap.at_start_boundary = (first && current_frame_->frame_seq <= first->frame_seq);
            snap.at_end_boundary = (last && current_frame_->frame_seq >= last->frame_seq);
        }
    }
    return snap;
}

} // namespace obs_pro_replay
