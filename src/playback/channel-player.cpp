#include "playback/channel-player.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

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

// ---------------------------------------------------------------------------
// ChannelPlayer
// ---------------------------------------------------------------------------

ChannelPlayer::ChannelPlayer(
    std::string channel_name,
    const ChunkIndex *index,
    const MasterClock *clock,
    uint32_t initial_camera_id)
    : channel_name_(std::move(channel_name))
    , active_camera_id_(std::clamp(initial_camera_id, kMinCameraCount, kMaxCameraCount))
    , clock_(clock) {
    if (index != nullptr) {
        camera_indices_[active_camera_id_] = index;
    }
}

void ChannelPlayer::attach_index(const ChunkIndex *index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index == nullptr) {
        camera_indices_.erase(1);
    } else {
        camera_indices_[1] = index;
    }
    active_camera_id_ = 1;
}

void ChannelPlayer::attach_camera_index(uint32_t camera_id, const ChunkIndex *index) {
    if (camera_id < kMinCameraCount || camera_id > kMaxCameraCount) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (index == nullptr) {
        camera_indices_.erase(camera_id);
    } else {
        camera_indices_[camera_id] = index;
    }
}

void ChannelPlayer::detach_camera_index(uint32_t camera_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    camera_indices_.erase(camera_id);
}

const ChunkIndex *ChannelPlayer::camera_index(uint32_t camera_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = camera_indices_.find(camera_id);
    return it != camera_indices_.end() ? it->second : nullptr;
}

uint32_t ChannelPlayer::active_camera_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_camera_id_;
}

std::vector<uint32_t> ChannelPlayer::bound_camera_ids() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint32_t> ids;
    ids.reserve(camera_indices_.size());
    for (const auto &[id, ptr] : camera_indices_) {
        if (ptr != nullptr) {
            ids.push_back(id);
        }
    }
    return ids;
}

void ChannelPlayer::attach_clock(const MasterClock *clock) {
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = clock;
}

void ChannelPlayer::set_frame_blending_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    frame_blending_enabled_ = enabled;
}

bool ChannelPlayer::frame_blending_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return frame_blending_enabled_;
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

const ChunkIndex *ChannelPlayer::active_index_locked() const noexcept {
    const auto it = camera_indices_.find(active_camera_id_);
    if (it != camera_indices_.end()) {
        return it->second;
    }
    return nullptr;
}

std::optional<FrameIndexEntry> ChannelPlayer::find_closest_frame_locked(
    const ChunkIndex *idx,
    int64_t target_pts_ns) const {
    if (idx == nullptr || idx->empty()) {
        return std::nullopt;
    }
    const auto prev = idx->find_by_pts(target_pts_ns);
    if (!prev) {
        return std::nullopt;
    }
    const auto next = idx->step_frame(prev->frame_seq, +1);
    if (next && next->frame_seq != prev->frame_seq) {
        const int64_t diff_prev = std::llabs(target_pts_ns - prev->master_pts_ns);
        const int64_t diff_next = std::llabs(next->master_pts_ns - target_pts_ns);
        if (diff_next < diff_prev) {
            return next;
        }
    }
    return prev;
}

void ChannelPlayer::update_blend_state_locked(const ChunkIndex *idx) {
    next_frame_.reset();
    blend_alpha_ = 0.0f;

    if (!idx || !current_frame_.has_value()) {
        return;
    }

    const auto nxt = idx->step_frame(current_frame_->frame_seq, +1);
    if (!nxt || nxt->frame_seq == current_frame_->frame_seq) {
        return;
    }
    next_frame_ = nxt;

    const int64_t cur_pts = current_frame_->master_pts_ns;
    const int64_t nxt_pts = nxt->master_pts_ns;
    if (nxt_pts > cur_pts && has_virtual_pts_) {
        const double frac = (virtual_pts_ns_ - static_cast<double>(cur_pts)) /
                            static_cast<double>(nxt_pts - cur_pts);
        blend_alpha_ = static_cast<float>(std::clamp(frac, 0.0, 1.0));
    }
}

bool ChannelPlayer::play() {
    std::lock_guard<std::mutex> lock(mutex_);
    const ChunkIndex *idx = active_index_locked();
    if (!idx || idx->empty()) {
        return false;
    }
    if (!current_frame_.has_value()) {
        const auto first = idx->first_frame();
        if (!first) {
            return false;
        }
        current_frame_ = first;
        virtual_pts_ns_ = static_cast<double>(first->master_pts_ns);
        has_virtual_pts_ = true;
        decode_keyframe_ = idx->find_preceding_keyframe(first->master_pts_ns);
        update_blend_state_locked(idx);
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
    next_frame_.reset();
    decode_keyframe_.reset();
    virtual_pts_ns_ = 0.0;
    has_virtual_pts_ = false;
    blend_alpha_ = 0.0f;
}

std::optional<FrameIndexEntry> ChannelPlayer::seek_locked(int64_t target_pts_ns, bool preserve_precise_pts) {
    const ChunkIndex *idx = active_index_locked();
    if (!idx || idx->empty()) {
        return std::nullopt;
    }

    const auto earliest = idx->earliest_pts_ns();
    const auto latest = idx->latest_pts_ns();
    if (!earliest || !latest) {
        return std::nullopt;
    }

    const int64_t clamped_pts = std::clamp(target_pts_ns, *earliest, *latest);
    const auto found = preserve_precise_pts
                           ? find_closest_frame_locked(idx, clamped_pts)
                           : idx->find_by_pts(clamped_pts);
    if (!found) {
        return std::nullopt;
    }

    current_frame_ = found;
    virtual_pts_ns_ = preserve_precise_pts
                          ? static_cast<double>(clamped_pts)
                          : static_cast<double>(found->master_pts_ns);
    has_virtual_pts_ = true;
    decode_keyframe_ = idx->find_preceding_keyframe(found->master_pts_ns);
    update_blend_state_locked(idx);
    return current_frame_;
}

std::optional<FrameIndexEntry> ChannelPlayer::switch_angle(uint32_t target_camera_id) {
    if (target_camera_id < kMinCameraCount || target_camera_id > kMaxCameraCount) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = camera_indices_.find(target_camera_id);
    if (it == camera_indices_.end() || it->second == nullptr) {
        return std::nullopt;
    }

    // Preserve exact Master PTS, playback speed, and transport state across camera switch.
    const bool had_pts = has_virtual_pts_ || current_frame_.has_value();
    const int64_t reference_pts_ns =
        has_virtual_pts_
            ? static_cast<int64_t>(std::llround(virtual_pts_ns_))
            : (current_frame_.has_value() ? current_frame_->master_pts_ns : 0LL);

    active_camera_id_ = target_camera_id;
    const ChunkIndex *target_idx = it->second;
    if (target_idx->empty()) {
        current_frame_.reset();
        next_frame_.reset();
        decode_keyframe_.reset();
        blend_alpha_ = 0.0f;
        return std::nullopt;
    }

    if (!had_pts) {
        const auto latest = target_idx->last_frame();
        if (!latest) {
            return std::nullopt;
        }
        current_frame_ = latest;
        virtual_pts_ns_ = static_cast<double>(latest->master_pts_ns);
        has_virtual_pts_ = true;
        decode_keyframe_ = target_idx->find_preceding_keyframe(latest->master_pts_ns);
        update_blend_state_locked(target_idx);
        return current_frame_;
    }

    return seek_locked(reference_pts_ns, /*preserve_precise_pts=*/true);
}

std::optional<FrameIndexEntry> ChannelPlayer::rollback(
    double seconds,
    bool from_live_edge,
    bool auto_play) {
    std::lock_guard<std::mutex> lock(mutex_);
    const ChunkIndex *idx = active_index_locked();
    if (!idx || idx->empty()) {
        return std::nullopt;
    }

    const double clamped_sec = std::max(0.0, std::isfinite(seconds) ? seconds : 0.0);
    const int64_t rollback_ns = static_cast<int64_t>(std::llround(clamped_sec * kNanosecondsPerSecond));

    int64_t base_pts = 0;
    if (from_live_edge || !current_frame_.has_value()) {
        const auto latest = idx->latest_pts_ns();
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
    const ChunkIndex *idx = active_index_locked();
    if (!idx || idx->empty()) {
        return std::nullopt;
    }

    if (const auto exact = idx->find_by_timecode(tc)) {
        current_frame_ = exact;
        virtual_pts_ns_ = static_cast<double>(exact->master_pts_ns);
        has_virtual_pts_ = true;
        decode_keyframe_ = idx->find_preceding_keyframe(exact->master_pts_ns);
        update_blend_state_locked(idx);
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
    const ChunkIndex *idx = active_index_locked();
    if (!idx || idx->empty()) {
        return std::nullopt;
    }

    // Frame stepping always switches transport to Paused for deterministic jogging.
    state_ = PlaybackState::Paused;

    uint64_t anchor_seq = 0;
    if (current_frame_.has_value()) {
        anchor_seq = current_frame_->frame_seq;
    } else if (const auto latest = idx->last_frame()) {
        anchor_seq = latest->frame_seq;
    } else {
        return std::nullopt;
    }

    const auto stepped = idx->step_frame(anchor_seq, delta);
    if (!stepped) {
        return std::nullopt;
    }

    current_frame_ = stepped;
    virtual_pts_ns_ = static_cast<double>(stepped->master_pts_ns);
    has_virtual_pts_ = true;
    decode_keyframe_ = idx->find_preceding_keyframe(stepped->master_pts_ns);
    update_blend_state_locked(idx);
    return current_frame_;
}

std::optional<FrameIndexEntry> ChannelPlayer::advance(int64_t wall_delta_ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    const ChunkIndex *idx = active_index_locked();
    if (state_ != PlaybackState::Playing || !idx || idx->empty() || wall_delta_ns <= 0) {
        return current_frame_;
    }

    if (!current_frame_.has_value()) {
        const auto first = idx->first_frame();
        if (!first) {
            return std::nullopt;
        }
        current_frame_ = first;
        virtual_pts_ns_ = static_cast<double>(first->master_pts_ns);
        has_virtual_pts_ = true;
        decode_keyframe_ = idx->find_preceding_keyframe(first->master_pts_ns);
    }

    const auto earliest = idx->earliest_pts_ns();
    const auto latest = idx->latest_pts_ns();
    if (!earliest || !latest) {
        return current_frame_;
    }

    // If the ring buffer evicted past our current playhead, catch up to earliest valid frame.
    if (virtual_pts_ns_ < static_cast<double>(*earliest)) {
        virtual_pts_ns_ = static_cast<double>(*earliest);
    }

    virtual_pts_ns_ += static_cast<double>(wall_delta_ns) * speed_;
    has_virtual_pts_ = true;
    const double max_pts = static_cast<double>(*latest);
    if (virtual_pts_ns_ >= max_pts) {
        virtual_pts_ns_ = max_pts;
    }

    const int64_t target_pts = static_cast<int64_t>(std::llround(virtual_pts_ns_));
    const auto found = idx->find_by_pts(target_pts);
    if (found) {
        current_frame_ = found;
        decode_keyframe_ = idx->find_preceding_keyframe(found->master_pts_ns);
        update_blend_state_locked(idx);
    }
    return current_frame_;
}

PlaybackSnapshot ChannelPlayer::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    PlaybackSnapshot snap{};
    snap.channel_name = channel_name_;
    snap.active_camera_id = active_camera_id_;
    snap.state = state_;
    snap.speed = speed_;
    snap.frame_blending_enabled = frame_blending_enabled_;
    snap.blend_alpha = blend_alpha_;
    snap.next_frame = next_frame_;

    if (current_frame_.has_value()) {
        snap.has_frame = true;
        snap.current_pts_ns = current_frame_->master_pts_ns;
        snap.precise_pts_ns = has_virtual_pts_
                                  ? static_cast<int64_t>(std::llround(virtual_pts_ns_))
                                  : current_frame_->master_pts_ns;
        snap.current_timecode = current_frame_->timecode;
        snap.current_frame_seq = current_frame_->frame_seq;
        snap.current_chunk_id = current_frame_->chunk_id;
        snap.current_byte_offset = current_frame_->byte_offset;
        snap.current_byte_size = current_frame_->byte_size;
        snap.current_is_keyframe = current_frame_->is_keyframe;
        snap.decode_start_keyframe = decode_keyframe_;

        const ChunkIndex *idx = active_index_locked();
        if (idx && !idx->empty()) {
            const auto first = idx->first_frame();
            const auto last = idx->last_frame();
            snap.at_start_boundary = (first && current_frame_->frame_seq <= first->frame_seq);
            snap.at_end_boundary = (last && current_frame_->frame_seq >= last->frame_seq);
        }
    }
    return snap;
}

// ---------------------------------------------------------------------------
// DualChannelController
// ---------------------------------------------------------------------------

DualChannelController::DualChannelController(
    ChannelPlayer *player_a,
    ChannelPlayer *player_b,
    LazyDecoderManager *decoder_manager)
    : player_a_(player_a)
    , player_b_(player_b)
    , decoder_manager_(decoder_manager) {
    sync_decoder_sessions();
}

ChannelPlayer *DualChannelController::player(ReplayChannel channel) const noexcept {
    return channel == ReplayChannel::A ? player_a_ : player_b_;
}

void DualChannelController::sync_decoder_sessions() {
    if (!decoder_manager_) {
        return;
    }
    if (player_a_) {
        decoder_manager_->select_channel_camera(ReplayChannel::A, player_a_->active_camera_id());
    }
    if (player_b_) {
        decoder_manager_->select_channel_camera(ReplayChannel::B, player_b_->active_camera_id());
    }
}

void DualChannelController::attach_camera_index(uint32_t camera_id, const ChunkIndex *index) {
    if (player_a_) {
        player_a_->attach_camera_index(camera_id, index);
    }
    if (player_b_) {
        player_b_->attach_camera_index(camera_id, index);
    }
}

void DualChannelController::set_linked_mode(bool linked) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        linked_mode_ = linked;
    }

    if (linked && player_a_ && player_b_) {
        // Align Channel B's playhead, speed, and transport state to Channel A while keeping B's camera angle.
        const auto snap_a = player_a_->snapshot();
        player_b_->set_speed(snap_a.speed);
        if (snap_a.has_frame) {
            player_b_->seek_to_pts(snap_a.precise_pts_ns);
        }
        if (snap_a.state == PlaybackState::Playing) {
            player_b_->play();
        } else if (snap_a.state == PlaybackState::Paused) {
            player_b_->pause();
        } else {
            player_b_->stop();
        }
    }
}

bool DualChannelController::is_linked_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return linked_mode_;
}

std::optional<FrameIndexEntry> DualChannelController::switch_angle(
    ReplayChannel channel,
    uint32_t target_camera_id) {
    ChannelPlayer *target = player(channel);
    if (!target) {
        return std::nullopt;
    }
    const auto res = target->switch_angle(target_camera_id);
    if (decoder_manager_ && target->active_camera_id() == target_camera_id) {
        decoder_manager_->select_channel_camera(channel, target_camera_id);
    }
    return res;
}

double DualChannelController::set_speed(ReplayChannel channel, double speed) {
    ChannelPlayer *primary = player(channel);
    const double applied = primary ? primary->set_speed(speed) : speed;
    if (is_linked_mode()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            partner->set_speed(applied);
        }
    }
    return applied;
}

bool DualChannelController::play(ReplayChannel channel) {
    ChannelPlayer *primary = player(channel);
    const bool ok = primary ? primary->play() : false;
    if (is_linked_mode()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            if (primary) {
                const auto snap = primary->snapshot();
                if (snap.has_frame) {
                    partner->seek_to_pts(snap.precise_pts_ns);
                }
            }
            partner->play();
        }
    }
    return ok;
}

void DualChannelController::pause(ReplayChannel channel) {
    if (ChannelPlayer *primary = player(channel)) {
        primary->pause();
    }
    if (is_linked_mode()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            partner->pause();
        }
    }
}

void DualChannelController::stop(ReplayChannel channel) {
    if (ChannelPlayer *primary = player(channel)) {
        primary->stop();
    }
    if (is_linked_mode()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            partner->stop();
        }
    }
}

std::optional<FrameIndexEntry> DualChannelController::rollback(
    ReplayChannel channel,
    double seconds,
    bool from_live_edge,
    bool auto_play) {
    ChannelPlayer *primary = player(channel);
    if (!primary) {
        return std::nullopt;
    }
    const auto res = primary->rollback(seconds, from_live_edge, auto_play);
    if (is_linked_mode() && res.has_value()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            partner->seek_to_pts(res->master_pts_ns);
            if (auto_play) {
                partner->play();
            } else {
                partner->pause();
            }
        }
    }
    return res;
}

std::optional<FrameIndexEntry> DualChannelController::seek_to_pts(
    ReplayChannel channel,
    int64_t target_pts_ns) {
    ChannelPlayer *primary = player(channel);
    const auto res = primary ? primary->seek_to_pts(target_pts_ns) : std::nullopt;
    if (is_linked_mode()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            partner->seek_to_pts(target_pts_ns);
        }
    }
    return res;
}

std::optional<FrameIndexEntry> DualChannelController::seek_to_timecode(
    ReplayChannel channel,
    const SmpteTimecode &tc) {
    ChannelPlayer *primary = player(channel);
    const auto res = primary ? primary->seek_to_timecode(tc) : std::nullopt;
    if (is_linked_mode()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            if (res.has_value()) {
                partner->seek_to_pts(res->master_pts_ns);
            } else {
                partner->seek_to_timecode(tc);
            }
        }
    }
    return res;
}

std::optional<FrameIndexEntry> DualChannelController::step_frame(
    ReplayChannel channel,
    int64_t delta) {
    ChannelPlayer *primary = player(channel);
    const auto res = primary ? primary->step_frame(delta) : std::nullopt;
    if (is_linked_mode() && res.has_value()) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            partner->seek_to_pts(res->master_pts_ns);
            partner->pause();
        }
    }
    return res;
}

std::optional<FrameIndexEntry> DualChannelController::advance(
    ReplayChannel channel,
    int64_t wall_delta_ns) {
    ChannelPlayer *primary = player(channel);
    const auto res = primary ? primary->advance(wall_delta_ns) : std::nullopt;
    if (is_linked_mode() && primary) {
        if (ChannelPlayer *partner = player(partner_of(channel))) {
            const auto snap = primary->snapshot();
            if (snap.has_frame) {
                partner->seek_to_pts(snap.precise_pts_ns);
                if (snap.state == PlaybackState::Playing) {
                    partner->play();
                } else if (snap.state == PlaybackState::Paused) {
                    partner->pause();
                }
            }
        }
    }
    return res;
}

void DualChannelController::advance_both(int64_t wall_delta_ns) {
    if (is_linked_mode()) {
        (void)advance(ReplayChannel::A, wall_delta_ns);
        return;
    }
    if (player_a_) {
        (void)player_a_->advance(wall_delta_ns);
    }
    if (player_b_) {
        (void)player_b_->advance(wall_delta_ns);
    }
}

} // namespace obs_pro_replay
