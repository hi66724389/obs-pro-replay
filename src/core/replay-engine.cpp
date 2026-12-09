#include "core/replay-engine.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace obs_pro_replay {

namespace {

constexpr double kNanosecondsPerSecond = 1'000'000'000.0;

} // namespace

const char *engine_state_name(EngineState state) noexcept {
    switch (state) {
    case EngineState::Idle:
        return "IDLE";
    case EngineState::Armed:
        return "ARMED";
    case EngineState::Recording:
        return "RECORDING";
    case EngineState::Draining:
        return "DRAINING";
    }
    return "UNKNOWN";
}

ReplayEngine::ReplayEngine() = default;

ReplayEngine::~ReplayEngine() {
    stop_bus();
}

EngineState ReplayEngine::state() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return state_;
}

uint64_t ReplayEngine::processed_command_count() const noexcept {
    return processed_count_.load(std::memory_order_acquire);
}

size_t ReplayEngine::pending_command_count() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return queue_.size();
}

bool ReplayEngine::bind_camera(CameraBindingConfig config) {
    if (config.camera_id < kMinCameraCount || config.camera_id > kMaxCameraCount) {
        return false;
    }
    config.sync_offset_ms = MasterClock::clamp_sync_offset_ms(config.sync_offset_ms);
    if (config.camera_name.empty()) {
        config.camera_name = std::format("CAM{}", config.camera_id);
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    cameras_[config.camera_id] = std::move(config);
    return true;
}

bool ReplayEngine::unbind_camera(uint32_t camera_id) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return cameras_.erase(camera_id) > 0;
}

size_t ReplayEngine::bind_default_cameras(uint32_t count) {
    const uint32_t clamped = std::clamp(count, kMinCameraCount, kMaxCameraCount);
    std::lock_guard<std::mutex> lock(state_mutex_);
    cameras_.clear();
    for (uint32_t id = 1; id <= clamped; ++id) {
        CameraBindingConfig cfg{};
        cfg.camera_id = id;
        cfg.camera_name = std::format("CAM{}", id);
        cfg.obs_source_name = cfg.camera_name;
        cfg.sync_offset_ms = 0;
        cfg.enabled = true;
        cfg.cfr_pacer_enabled = true;
        cfg.target_format = NormalizedTargetFormat::Nv12Limited;
        cameras_[id] = std::move(cfg);
    }
    return cameras_.size();
}

bool ReplayEngine::set_camera_sync_offset_ms(uint32_t camera_id, int32_t offset_ms) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = cameras_.find(camera_id);
    if (it == cameras_.end()) {
        return false;
    }
    it->second.sync_offset_ms = MasterClock::clamp_sync_offset_ms(offset_ms);
    return true;
}

std::optional<CameraBindingConfig> ReplayEngine::get_camera(uint32_t camera_id) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto it = cameras_.find(camera_id);
    if (it == cameras_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<CameraBindingConfig> ReplayEngine::cameras() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    std::vector<CameraBindingConfig> out;
    out.reserve(cameras_.size());
    for (const auto &[id, cfg] : cameras_) {
        (void)id;
        out.push_back(cfg);
    }
    return out;
}

size_t ReplayEngine::camera_count() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return cameras_.size();
}

void ReplayEngine::attach_session_store(SessionStore *store, std::string session_id) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    session_store_ = store;
    session_id_ = std::move(session_id);
}

void ReplayEngine::attach_master_clock(const MasterClock *clock) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    master_clock_ = clock;
}

void ReplayEngine::attach_camera_index(uint32_t camera_id, const ChunkIndex *index) {
    if (camera_id < kMinCameraCount || camera_id > kMaxCameraCount) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (index == nullptr) {
        camera_indices_.erase(camera_id);
    } else {
        camera_indices_[camera_id] = index;
    }
}

void ReplayEngine::attach_channel_player(ReplayChannel channel, ChannelPlayer *player) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (channel == ReplayChannel::B) {
        player_b_ = player;
    } else {
        player_a_ = player;
    }
}

void ReplayEngine::set_min_event_duration_ns(int64_t min_duration_ns) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    min_event_duration_ns_ = std::max<int64_t>(0, min_duration_ns);
}

int64_t ReplayEngine::min_event_duration_ns() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return min_event_duration_ns_;
}

bool ReplayEngine::set_active_bank(uint32_t bank_index) {
    if (bank_index < kMinEventBank || bank_index > kMaxEventBank) {
        return false;
    }
    SessionStore *store = nullptr;
    std::string sid;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        active_bank_ = bank_index;
        store = session_store_;
        sid = session_id_;
    }
    if (store != nullptr && store->is_open() && !sid.empty()) {
        store->set_session_active_bank(sid, bank_index);
    }
    return true;
}

uint32_t ReplayEngine::active_bank() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_bank_;
}

void ReplayEngine::set_thumbnail_generator(ThumbnailGenerator generator) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    thumbnail_generator_ = std::move(generator);
}

void ReplayEngine::set_thumbnail_directory(std::filesystem::path dir) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    thumbnail_dir_ = std::move(dir);
}

uint32_t ReplayEngine::default_angles_mask_locked() const {
    uint32_t mask = 0u;
    for (const auto &[id, cfg] : cameras_) {
        if (cfg.enabled) {
            mask |= camera_bit(id);
        }
    }
    if (mask == 0u) {
        for (const auto &[id, idx] : camera_indices_) {
            if (idx != nullptr) {
                mask |= camera_bit(id);
            }
        }
    }
    if (mask == 0u) {
        mask = camera_bit(1);
    }
    return mask;
}

ReplayEngine::BufferBounds ReplayEngine::resolve_buffer_bounds_locked(uint32_t preferred_camera_id) const {
    BufferBounds bounds{};

    auto inspect = [&](const ChunkIndex *idx) {
        if (idx == nullptr || idx->empty()) {
            return;
        }
        const auto earliest = idx->earliest_pts_ns();
        const auto latest = idx->latest_pts_ns();
        if (!earliest || !latest) {
            return;
        }
        if (!bounds.valid) {
            bounds.valid = true;
            bounds.earliest_pts_ns = *earliest;
            bounds.latest_pts_ns = *latest;
        } else {
            bounds.earliest_pts_ns = std::min(bounds.earliest_pts_ns, *earliest);
            bounds.latest_pts_ns = std::max(bounds.latest_pts_ns, *latest);
        }
    };

    if (const auto it = camera_indices_.find(preferred_camera_id); it != camera_indices_.end()) {
        inspect(it->second);
        if (bounds.valid) {
            return bounds;
        }
    }

    for (const auto &[cam_id, idx] : camera_indices_) {
        (void)cam_id;
        inspect(idx);
    }
    return bounds;
}

std::optional<int64_t> ReplayEngine::resolve_mark_pts_locked(
    MarkSource source,
    std::optional<int64_t> explicit_pts_ns) const {
    if (explicit_pts_ns.has_value()) {
        return explicit_pts_ns;
    }

    if (source == MarkSource::Playhead) {
        if (player_a_ != nullptr) {
            const auto snap = player_a_->snapshot();
            if (snap.has_frame) {
                return snap.current_pts_ns;
            }
        }
        if (player_b_ != nullptr) {
            const auto snap = player_b_->snapshot();
            if (snap.has_frame) {
                return snap.current_pts_ns;
            }
        }
    }

    const uint32_t pref_cam = player_a_ ? player_a_->active_camera_id() : 1u;
    const BufferBounds bounds = resolve_buffer_bounds_locked(pref_cam);
    if (bounds.valid) {
        return bounds.latest_pts_ns;
    }

    if (master_clock_ != nullptr) {
        return master_clock_->now_ns();
    }
    return std::nullopt;
}

std::string ReplayEngine::format_timecode_locked(int64_t pts_ns) const {
    if (master_clock_ != nullptr) {
        return master_clock_->pts_to_timecode(pts_ns).to_string();
    }
    return {};
}

void ReplayEngine::trigger_thumbnail_async(const ReplayEventRecord &event) {
    ThumbnailGenerator gen;
    std::filesystem::path dir;
    SessionStore *store = nullptr;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        gen = thumbnail_generator_;
        dir = thumbnail_dir_;
        store = session_store_;
    }
    if (!gen) {
        return;
    }

    const auto angles = angles_from_mask(event.angles_mask);
    ThumbnailRequest req{};
    req.event_id = event.event_id;
    req.camera_id = angles.empty() ? 1u : angles.front();
    req.pts_ns = event.in_pts_ns;
    if (!dir.empty()) {
        req.output_path = dir / (event.event_id + ".png");
    }

    const std::string event_id = event.event_id;
    gen(req, [store, event_id](std::optional<std::filesystem::path> generated_path) {
        if (store != nullptr && store->is_open() && generated_path.has_value()) {
            store->set_event_thumbnail(event_id, generated_path->generic_string());
        }
    });
}

MarkResult ReplayEngine::mark_in(
    MarkSource source,
    std::optional<int64_t> explicit_pts_ns,
    uint32_t bank_index,
    uint32_t angles_mask) {
    std::lock_guard<std::mutex> lock(state_mutex_);

    const uint32_t resolved_bank = (bank_index == 0) ? active_bank_ : bank_index;
    if (resolved_bank < kMinEventBank || resolved_bank > kMaxEventBank) {
        return MarkResult{
            .ok = false,
            .message = std::format("Invalid bank_index {} (must be 1..20)", resolved_bank),
        };
    }

    const auto pts = resolve_mark_pts_locked(source, explicit_pts_ns);
    if (!pts.has_value()) {
        return MarkResult{
            .ok = false,
            .message = "Unable to resolve Mark In PTS (no active buffer, playhead, or clock)",
        };
    }

    pending_mark_.active = true;
    pending_mark_.in_pts_ns = *pts;
    pending_mark_.in_timecode = format_timecode_locked(*pts);
    pending_mark_.source = source;
    pending_mark_.bank_index = resolved_bank;
    pending_mark_.angles_mask = (angles_mask != 0u) ? (angles_mask & kAllCamerasMask) : default_angles_mask_locked();

    return MarkResult{
        .ok = true,
        .message = std::format("Mark In set at {} ns (bank {})", pending_mark_.in_pts_ns, pending_mark_.bank_index),
    };
}

MarkResult ReplayEngine::mark_out(
    MarkSource source,
    std::optional<int64_t> explicit_pts_ns,
    std::string title,
    std::vector<std::string> tags) {
    ReplayEventRecord candidate{};
    SessionStore *store = nullptr;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!pending_mark_.active) {
            return MarkResult{
                .ok = false,
                .message = "Cannot Mark Out without an active Mark In",
            };
        }

        const auto out_pts = resolve_mark_pts_locked(source, explicit_pts_ns);
        if (!out_pts.has_value()) {
            return MarkResult{
                .ok = false,
                .message = "Unable to resolve Mark Out PTS",
            };
        }

        const int64_t duration_ns = *out_pts - pending_mark_.in_pts_ns;
        if (duration_ns <= 0) {
            return MarkResult{
                .ok = false,
                .message = "Mark Out PTS must be strictly greater than Mark In PTS",
            };
        }
        if (duration_ns < min_event_duration_ns_) {
            const double dur_sec = static_cast<double>(duration_ns) / kNanosecondsPerSecond;
            const double min_sec = static_cast<double>(min_event_duration_ns_) / kNanosecondsPerSecond;
            return MarkResult{
                .ok = false,
                .message = std::format(
                    "Event duration {:.3f}s is shorter than minimum guard {:.3f}s",
                    dur_sec,
                    min_sec),
            };
        }

        candidate.session_id = session_id_.empty() ? std::string("default") : session_id_;
        candidate.bank_index = pending_mark_.bank_index;
        candidate.title = title.empty() ? std::format("Replay Event (Bank {})", candidate.bank_index) : std::move(title);
        candidate.in_pts_ns = pending_mark_.in_pts_ns;
        candidate.out_pts_ns = *out_pts;
        candidate.in_timecode = pending_mark_.in_timecode;
        candidate.out_timecode = format_timecode_locked(*out_pts);
        candidate.angles_mask = pending_mark_.angles_mask;
        candidate.tags = std::move(tags);
        candidate.pinned = true;

        store = session_store_;
        pending_mark_ = PendingMark{};
    }

    ReplayEventRecord created = candidate;
    if (store != nullptr && store->is_open()) {
        auto persisted = store->create_event(std::move(candidate));
        if (!persisted) {
            return MarkResult{
                .ok = false,
                .message = "Failed to persist event in SessionStore: " + store->last_error(),
            };
        }
        created = std::move(*persisted);
    }

    trigger_thumbnail_async(created);
    notify_event_created(created);

    return MarkResult{
        .ok = true,
        .truncated_to_buffer_start = false,
        .event = created,
        .message = "Event created via Mark In/Out",
    };
}

void ReplayEngine::cancel_mark_in() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    pending_mark_ = PendingMark{};
}

PendingMark ReplayEngine::pending_mark() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return pending_mark_;
}

MarkResult ReplayEngine::quick_mark(
    double duration_sec,
    MarkSource source,
    uint32_t bank_index,
    uint32_t angles_mask,
    std::string title,
    std::vector<std::string> tags) {
    if (!std::isfinite(duration_sec) || duration_sec <= 0.0) {
        return MarkResult{
            .ok = false,
            .message = "Quick Mark duration must be a positive finite number",
        };
    }

    ReplayEventRecord candidate{};
    SessionStore *store = nullptr;
    bool truncated = false;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const uint32_t resolved_bank = (bank_index == 0) ? active_bank_ : bank_index;
        if (resolved_bank < kMinEventBank || resolved_bank > kMaxEventBank) {
            return MarkResult{
                .ok = false,
                .message = std::format("Invalid bank_index {} (must be 1..20)", resolved_bank),
            };
        }

        const auto out_pts = resolve_mark_pts_locked(source, std::nullopt);
        if (!out_pts.has_value()) {
            return MarkResult{
                .ok = false,
                .message = "Quick Mark failed: no active buffer, playhead, or clock",
            };
        }

        const int64_t duration_ns = static_cast<int64_t>(std::llround(duration_sec * kNanosecondsPerSecond));
        int64_t in_pts = *out_pts - duration_ns;

        const uint32_t pref_cam = player_a_ ? player_a_->active_camera_id() : 1u;
        const BufferBounds bounds = resolve_buffer_bounds_locked(pref_cam);
        if (bounds.valid && in_pts < bounds.earliest_pts_ns) {
            // Buffer accumulated less than requested duration: automatically truncate to buffer start without error.
            in_pts = bounds.earliest_pts_ns;
            truncated = true;
        } else if (!bounds.valid && in_pts < 0) {
            in_pts = 0;
            truncated = true;
        }

        if (*out_pts <= in_pts) {
            return MarkResult{
                .ok = false,
                .message = "Quick Mark failed: zero available media duration in buffer",
            };
        }

        candidate.session_id = session_id_.empty() ? std::string("default") : session_id_;
        candidate.bank_index = resolved_bank;
        candidate.title = title.empty()
                              ? std::format("Quick Mark {:.0f}s", duration_sec)
                              : std::move(title);
        candidate.in_pts_ns = in_pts;
        candidate.out_pts_ns = *out_pts;
        candidate.in_timecode = format_timecode_locked(in_pts);
        candidate.out_timecode = format_timecode_locked(*out_pts);
        candidate.angles_mask = (angles_mask != 0u) ? (angles_mask & kAllCamerasMask) : default_angles_mask_locked();
        candidate.tags = std::move(tags);
        candidate.pinned = true;

        store = session_store_;
    }

    ReplayEventRecord created = candidate;
    if (store != nullptr && store->is_open()) {
        auto persisted = store->create_event(std::move(candidate));
        if (!persisted) {
            return MarkResult{
                .ok = false,
                .message = "Failed to persist Quick Mark event: " + store->last_error(),
            };
        }
        created = std::move(*persisted);
    }

    trigger_thumbnail_async(created);
    notify_event_created(created);

    return MarkResult{
        .ok = true,
        .truncated_to_buffer_start = truncated,
        .event = created,
        .message = truncated ? "Quick Mark created (truncated to buffer start)" : "Quick Mark created",
    };
}

MarkResult ReplayEngine::quick_mark_preset(
    QuickMarkPreset preset,
    MarkSource source,
    uint32_t bank_index,
    uint32_t angles_mask,
    std::string title,
    std::vector<std::string> tags) {
    return quick_mark(
        static_cast<double>(static_cast<uint32_t>(preset)),
        source,
        bank_index,
        angles_mask,
        std::move(title),
        std::move(tags));
}

// ---------------------------------------------------------------------------
// On-Air Tally Protection
// ---------------------------------------------------------------------------

void ReplayEngine::set_on_air_protection(bool enabled) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    tally_state_.protection_enabled = enabled;
}

bool ReplayEngine::is_on_air_protection_enabled() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return tally_state_.protection_enabled;
}

void ReplayEngine::update_tally_state(
    bool output_a_on_air,
    bool output_b_on_air,
    std::string program_scene_name) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    tally_state_.output_a_on_air = output_a_on_air;
    tally_state_.output_b_on_air = output_b_on_air;
    if (!program_scene_name.empty()) {
        tally_state_.program_scene_name = std::move(program_scene_name);
    }
}

void ReplayEngine::set_channel_active_event(ReplayChannel channel, std::string event_id) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (channel == ReplayChannel::B) {
        tally_state_.channel_b_event_id = std::move(event_id);
    } else {
        tally_state_.channel_a_event_id = std::move(event_id);
    }
}

void ReplayEngine::clear_channel_active_event(ReplayChannel channel) {
    set_channel_active_event(channel, {});
}

OnAirTallyState ReplayEngine::tally_state() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return tally_state_;
}

bool ReplayEngine::is_output_a_on_air() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return tally_state_.output_a_on_air;
}

bool ReplayEngine::is_output_b_on_air() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return tally_state_.output_b_on_air;
}

bool ReplayEngine::is_event_on_air_locked(const std::string &event_id) const {
    if (event_id.empty()) {
        return false;
    }
    if (tally_state_.output_a_on_air && tally_state_.channel_a_event_id == event_id) {
        return true;
    }
    if (tally_state_.output_b_on_air && tally_state_.channel_b_event_id == event_id) {
        return true;
    }
    return false;
}

bool ReplayEngine::is_event_on_air(const std::string &event_id) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return is_event_on_air_locked(event_id);
}

CommandResult ReplayEngine::delete_event(const std::string &event_id) {
    SessionStore *store = nullptr;
    EngineState current = EngineState::Idle;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        current = state_;
        if (tally_state_.protection_enabled && is_event_on_air_locked(event_id)) {
            return CommandResult{
                .ok = false,
                .state = current,
                .message = std::format(
                    "On-Air Tally Protection: cannot delete ON-AIR event '{}'",
                    event_id),
            };
        }
        store = session_store_;
    }

    if (store == nullptr || !store->is_open()) {
        return CommandResult{
            .ok = false,
            .state = current,
            .message = "SessionStore is not attached or open",
        };
    }

    const bool deleted = store->delete_event(event_id);
    if (deleted) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (tally_state_.channel_a_event_id == event_id) {
            tally_state_.channel_a_event_id.clear();
        }
        if (tally_state_.channel_b_event_id == event_id) {
            tally_state_.channel_b_event_id.clear();
        }
    }
    return CommandResult{
        .ok = deleted,
        .state = current,
        .message = deleted ? "Event deleted" : "Event not found or delete failed",
    };
}

CommandResult ReplayEngine::overwrite_event(const ReplayEventRecord &event) {
    SessionStore *store = nullptr;
    EngineState current = EngineState::Idle;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        current = state_;
        if (tally_state_.protection_enabled && is_event_on_air_locked(event.event_id)) {
            return CommandResult{
                .ok = false,
                .state = current,
                .message = std::format(
                    "On-Air Tally Protection: cannot overwrite ON-AIR event '{}'",
                    event.event_id),
            };
        }
        store = session_store_;
    }

    if (store == nullptr || !store->is_open()) {
        return CommandResult{
            .ok = false,
            .state = current,
            .message = "SessionStore is not attached or open",
        };
    }

    const bool updated = store->overwrite_event(event);
    return CommandResult{
        .ok = updated,
        .state = current,
        .message = updated ? "Event overwritten" : "Event not found or overwrite failed",
    };
}

CommandResult ReplayEngine::trim_event(
    const std::string &event_id,
    int64_t new_in_pts_ns,
    int64_t new_out_pts_ns) {
    SessionStore *store = nullptr;
    EngineState current = EngineState::Idle;
    std::string in_tc;
    std::string out_tc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        current = state_;
        if (tally_state_.protection_enabled && is_event_on_air_locked(event_id)) {
            return CommandResult{
                .ok = false,
                .state = current,
                .message = std::format(
                    "On-Air Tally Protection: cannot trim ON-AIR event '{}'",
                    event_id),
            };
        }
        if (new_out_pts_ns - new_in_pts_ns < min_event_duration_ns_) {
            return CommandResult{
                .ok = false,
                .state = current,
                .message = "Trimmed duration is below minimum event duration guard",
            };
        }
        in_tc = format_timecode_locked(new_in_pts_ns);
        out_tc = format_timecode_locked(new_out_pts_ns);
        store = session_store_;
    }

    if (store == nullptr || !store->is_open()) {
        return CommandResult{
            .ok = false,
            .state = current,
            .message = "SessionStore is not attached or open",
        };
    }

    const bool ok = store->trim_event(event_id, new_in_pts_ns, new_out_pts_ns, in_tc, out_tc);
    return CommandResult{
        .ok = ok,
        .state = current,
        .message = ok ? "Event trimmed" : "Event not found or trim failed",
    };
}

// ---------------------------------------------------------------------------
// Multi-Angle Playlist Playback
// ---------------------------------------------------------------------------

void ReplayEngine::set_return_to_live_callback(ReturnToLiveCallback callback) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return_to_live_callback_ = std::move(callback);
}

ChannelPlayer *ReplayEngine::channel_player_locked(ReplayChannel channel) const noexcept {
    return (channel == ReplayChannel::B) ? player_b_ : player_a_;
}

void ReplayEngine::cue_current_playlist_segment_locked() {
    if (playlist_entry_index_ >= playlist_items_.size()) {
        return;
    }
    const auto &item = playlist_items_[playlist_entry_index_];
    if (playlist_angle_index_ >= item.angles.size()) {
        return;
    }
    const uint32_t cam_id = item.angles[playlist_angle_index_];

    if (playlist_channel_ == ReplayChannel::B) {
        tally_state_.channel_b_event_id = item.event.event_id;
    } else {
        tally_state_.channel_a_event_id = item.event.event_id;
    }

    if (ChannelPlayer *player = channel_player_locked(playlist_channel_)) {
        player->switch_angle(cam_id);
        player->set_speed(item.speed);
        player->seek_to_pts(item.event.in_pts_ns);
        player->play();
    }
}

bool ReplayEngine::start_playlist(const PlaylistConfig &config) {
    if (config.entries.empty()) {
        return false;
    }

    SessionStore *store = nullptr;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        store = session_store_;
    }
    if (store == nullptr || !store->is_open()) {
        return false;
    }

    std::vector<ResolvedPlaylistItem> resolved;
    resolved.reserve(config.entries.size());
    for (const auto &entry : config.entries) {
        const auto ev = store->get_event(entry.event_id);
        if (!ev) {
            continue;
        }
        std::vector<uint32_t> angles = entry.angles_enabled;
        if (angles.empty()) {
            angles = angles_from_mask(ev->angles_mask);
        }
        std::erase_if(angles, [](uint32_t cam) {
            return cam < kMinCameraCount || cam > kMaxCameraCount;
        });
        if (angles.empty()) {
            angles.push_back(1u);
        }
        resolved.push_back(ResolvedPlaylistItem{
            .event = *ev,
            .angles = std::move(angles),
            .speed = entry.speed,
        });
    }

    if (resolved.empty()) {
        return false;
    }

    const std::string first_event_id = resolved.front().event.event_id;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        playlist_items_ = std::move(resolved);
        playlist_channel_ = config.channel;
        playlist_end_behavior_ = config.end_behavior;
        playlist_return_live_scene_ = config.return_live_scene;
        playlist_entry_index_ = 0;
        playlist_angle_index_ = 0;
        playlist_loop_count_ = 0;
        playlist_active_ = true;
        playlist_completed_ = false;
        cue_current_playlist_segment_locked();
    }

    store->set_event_played(first_event_id, true);
    return true;
}

void ReplayEngine::stop_playlist() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (playlist_active_) {
        if (ChannelPlayer *player = channel_player_locked(playlist_channel_)) {
            player->pause();
        }
    }
    playlist_active_ = false;
}

PlaylistStatus ReplayEngine::advance_playlist(int64_t wall_delta_ns) {
    ReturnToLiveCallback rtl_cb;
    std::string rtl_scene;
    std::string newly_played_event_id;
    SessionStore *store = nullptr;
    PlaylistStatus status{};

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        store = session_store_;

        if (playlist_active_ && !playlist_items_.empty()) {
            ChannelPlayer *player = channel_player_locked(playlist_channel_);
            if (player != nullptr && wall_delta_ns > 0) {
                player->advance(wall_delta_ns);
            }

            const auto &cur_item = playlist_items_[playlist_entry_index_];
            const PlaybackSnapshot snap = player ? player->snapshot() : PlaybackSnapshot{};
            const bool reached_out =
                (player == nullptr) ||
                (snap.has_frame && (snap.precise_pts_ns >= cur_item.event.out_pts_ns || snap.at_end_boundary));

            if (reached_out) {
                if (playlist_angle_index_ + 1 < cur_item.angles.size()) {
                    ++playlist_angle_index_;
                    cue_current_playlist_segment_locked();
                } else if (playlist_entry_index_ + 1 < playlist_items_.size()) {
                    ++playlist_entry_index_;
                    playlist_angle_index_ = 0;
                    newly_played_event_id = playlist_items_[playlist_entry_index_].event.event_id;
                    cue_current_playlist_segment_locked();
                } else {
                    // End of playlist reached: apply configured end behavior.
                    switch (playlist_end_behavior_) {
                    case PlaylistEndBehavior::HoldLastFrame:
                        if (player != nullptr) {
                            player->seek_to_pts(cur_item.event.out_pts_ns);
                            player->pause();
                        }
                        playlist_active_ = false;
                        playlist_completed_ = true;
                        break;
                    case PlaylistEndBehavior::Loop:
                        ++playlist_loop_count_;
                        playlist_entry_index_ = 0;
                        playlist_angle_index_ = 0;
                        newly_played_event_id = playlist_items_[0].event.event_id;
                        cue_current_playlist_segment_locked();
                        break;
                    case PlaylistEndBehavior::ReturnToLive:
                        if (player != nullptr) {
                            player->pause();
                        }
                        playlist_active_ = false;
                        playlist_completed_ = true;
                        rtl_cb = return_to_live_callback_;
                        rtl_scene = playlist_return_live_scene_;
                        break;
                    }
                }
            }
        }

        // Snapshot status under lock.
        status.active = playlist_active_;
        status.completed = playlist_completed_;
        status.current_entry_index = playlist_entry_index_;
        status.current_angle_index = playlist_angle_index_;
        status.loop_count = playlist_loop_count_;
        status.end_behavior = playlist_end_behavior_;
        status.return_live_scene = playlist_return_live_scene_;
        if (playlist_entry_index_ < playlist_items_.size()) {
            const auto &item = playlist_items_[playlist_entry_index_];
            status.current_event_id = item.event.event_id;
            status.current_in_pts_ns = item.event.in_pts_ns;
            status.current_out_pts_ns = item.event.out_pts_ns;
            if (playlist_angle_index_ < item.angles.size()) {
                status.current_camera_id = item.angles[playlist_angle_index_];
            }
        }
    }

    if (store != nullptr && store->is_open() && !newly_played_event_id.empty()) {
        store->set_event_played(newly_played_event_id, true);
    }
    if (rtl_cb) {
        rtl_cb(rtl_scene);
    }
    return status;
}

PlaylistStatus ReplayEngine::playlist_status() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    PlaylistStatus status{};
    status.active = playlist_active_;
    status.completed = playlist_completed_;
    status.current_entry_index = playlist_entry_index_;
    status.current_angle_index = playlist_angle_index_;
    status.loop_count = playlist_loop_count_;
    status.end_behavior = playlist_end_behavior_;
    status.return_live_scene = playlist_return_live_scene_;
    if (playlist_entry_index_ < playlist_items_.size()) {
        const auto &item = playlist_items_[playlist_entry_index_];
        status.current_event_id = item.event.event_id;
        status.current_in_pts_ns = item.event.in_pts_ns;
        status.current_out_pts_ns = item.event.out_pts_ns;
        if (playlist_angle_index_ < item.angles.size()) {
            status.current_camera_id = item.angles[playlist_angle_index_];
        }
    }
    return status;
}

// ---------------------------------------------------------------------------
// Command Bus & State Machine
// ---------------------------------------------------------------------------

void ReplayEngine::add_state_listener(StateListener listener) {
    if (!listener) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    listeners_.push_back(std::move(listener));
}

void ReplayEngine::add_event_created_listener(EventCreatedListener listener) {
    if (!listener) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_mutex_);
    event_created_listeners_.push_back(std::move(listener));
}

void ReplayEngine::notify_event_created(const ReplayEventRecord &event) {
    std::vector<EventCreatedListener> listeners_copy;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        listeners_copy = event_created_listeners_;
    }
    for (const auto &listener : listeners_copy) {
        listener(event);
    }
}

void ReplayEngine::set_command_handler(CommandHandler handler) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    command_handler_ = std::move(handler);
}

bool ReplayEngine::is_valid_transition(EngineState from, EngineState to) noexcept {
    switch (from) {
    case EngineState::Idle:
        return to == EngineState::Armed;
    case EngineState::Armed:
        return to == EngineState::Recording || to == EngineState::Idle;
    case EngineState::Recording:
        return to == EngineState::Draining;
    case EngineState::Draining:
        return to == EngineState::Idle;
    }
    return false;
}

uint64_t ReplayEngine::enqueue(CommandType type, CommandPayload payload) {
    const uint64_t seq = next_seq_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.push(QueuedCommand{
            .command = EngineCommand{.type = type, .payload = std::move(payload), .sequence_id = seq},
            .promise = std::nullopt,
        });
    }
    queue_cv_.notify_one();
    return seq;
}

std::future<CommandResult> ReplayEngine::dispatch(CommandType type, CommandPayload payload) {
    std::promise<CommandResult> promise;
    auto future = promise.get_future();
    const uint64_t seq = next_seq_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.push(QueuedCommand{
            .command = EngineCommand{.type = type, .payload = std::move(payload), .sequence_id = seq},
            .promise = std::move(promise),
        });
    }
    queue_cv_.notify_one();
    return future;
}

size_t ReplayEngine::process_pending() {
    size_t count = 0;
    while (true) {
        QueuedCommand item;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (queue_.empty()) {
                break;
            }
            item = std::move(queue_.front());
            queue_.pop();
        }
        CommandResult result = execute_command(item.command);
        processed_count_.fetch_add(1, std::memory_order_release);
        if (item.promise.has_value()) {
            item.promise->set_value(std::move(result));
        }
        ++count;
    }
    return count;
}

void ReplayEngine::start_bus() {
    bool expected = false;
    if (!bus_running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    bus_thread_ = std::thread(&ReplayEngine::bus_loop, this);
}

void ReplayEngine::stop_bus() {
    bool expected = true;
    if (!bus_running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        return;
    }
    queue_cv_.notify_all();
    if (bus_thread_.joinable()) {
        bus_thread_.join();
    }
}

bool ReplayEngine::is_bus_running() const noexcept {
    return bus_running_.load(std::memory_order_acquire);
}

void ReplayEngine::bus_loop() {
    while (true) {
        QueuedCommand item;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this]() {
                return !queue_.empty() || !bus_running_.load(std::memory_order_acquire);
            });
            if (queue_.empty() && !bus_running_.load(std::memory_order_acquire)) {
                break;
            }
            item = std::move(queue_.front());
            queue_.pop();
        }
        CommandResult result = execute_command(item.command);
        processed_count_.fetch_add(1, std::memory_order_release);
        if (item.promise.has_value()) {
            item.promise->set_value(std::move(result));
        }
    }
}

CommandResult ReplayEngine::try_transition(EngineState target, const char *action_name) {
    EngineState previous = EngineState::Idle;
    std::vector<StateListener> listeners_copy;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        previous = state_;
        if (!is_valid_transition(previous, target)) {
            return CommandResult{
                .ok = false,
                .state = previous,
                .message = std::format(
                    "Invalid transition for {}: {} -> {}",
                    action_name,
                    engine_state_name(previous),
                    engine_state_name(target)),
            };
        }
        state_ = target;
        listeners_copy = listeners_;
    }

    for (const auto &listener : listeners_copy) {
        listener(previous, target);
    }

    return CommandResult{
        .ok = true,
        .state = target,
        .message = std::format(
            "{}: {} -> {}",
            action_name,
            engine_state_name(previous),
            engine_state_name(target)),
    };
}

CommandResult ReplayEngine::execute_command(const EngineCommand &cmd) {
    switch (cmd.type) {
    case CommandType::Arm:
        return try_transition(EngineState::Armed, "Arm");
    case CommandType::Disarm:
        return try_transition(EngineState::Idle, "Disarm");
    case CommandType::StartRecording:
        return try_transition(EngineState::Recording, "StartRecording");
    case CommandType::StopRecording:
        return try_transition(EngineState::Draining, "StopRecording");
    case CommandType::CompleteDrain:
        return try_transition(EngineState::Idle, "CompleteDrain");
    case CommandType::SetSyncOffset: {
        const auto *payload = std::get_if<SetSyncOffsetPayload>(&cmd.payload);
        if (payload == nullptr) {
            return CommandResult{
                .ok = false,
                .state = state(),
                .message = "SetSyncOffset missing SetSyncOffsetPayload",
            };
        }
        const bool updated = set_camera_sync_offset_ms(payload->camera_id, payload->sync_offset_ms);
        CommandHandler handler_copy;
        EngineState current = EngineState::Idle;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            handler_copy = command_handler_;
            current = state_;
        }
        if (handler_copy) {
            return handler_copy(cmd, current);
        }
        return CommandResult{
            .ok = updated,
            .state = current,
            .message = updated
                           ? std::format(
                                 "SetSyncOffset CAM{} -> {} ms",
                                 payload->camera_id,
                                 MasterClock::clamp_sync_offset_ms(payload->sync_offset_ms))
                           : std::format("Camera {} is not bound", payload->camera_id),
        };
    }
    case CommandType::MarkIn: {
        const auto *p = std::get_if<MarkInPayload>(&cmd.payload);
        const auto res = p ? mark_in(p->source, p->explicit_pts_ns, p->bank_index, p->angles_mask)
                           : mark_in();
        return CommandResult{.ok = res.ok, .state = state(), .message = res.message};
    }
    case CommandType::MarkOut: {
        const auto *p = std::get_if<MarkOutPayload>(&cmd.payload);
        const auto res = p ? mark_out(p->source, p->explicit_pts_ns, p->title, p->tags)
                           : mark_out();
        return CommandResult{.ok = res.ok, .state = state(), .message = res.message};
    }
    case CommandType::QuickMark: {
        const auto *p = std::get_if<QuickMarkPayload>(&cmd.payload);
        const auto res = p ? quick_mark(p->duration_sec, p->source, p->bank_index, p->angles_mask, p->title, p->tags)
                           : quick_mark(10.0);
        return CommandResult{.ok = res.ok, .state = state(), .message = res.message};
    }
    case CommandType::DeleteEvent: {
        const auto *p = std::get_if<DeleteEventPayload>(&cmd.payload);
        if (p == nullptr) {
            return CommandResult{.ok = false, .state = state(), .message = "DeleteEvent missing payload"};
        }
        return delete_event(p->event_id);
    }
    case CommandType::OverwriteEvent: {
        const auto *p = std::get_if<OverwriteEventPayload>(&cmd.payload);
        if (p == nullptr) {
            return CommandResult{.ok = false, .state = state(), .message = "OverwriteEvent missing payload"};
        }
        return overwrite_event(p->event);
    }
    case CommandType::SetOnAirTally: {
        const auto *p = std::get_if<SetOnAirTallyPayload>(&cmd.payload);
        if (p == nullptr) {
            return CommandResult{.ok = false, .state = state(), .message = "SetOnAirTally missing payload"};
        }
        update_tally_state(p->output_a_on_air, p->output_b_on_air, p->program_scene_name);
        return CommandResult{.ok = true, .state = state(), .message = "On-Air tally updated"};
    }
    case CommandType::StartPlaylist: {
        const auto *p = std::get_if<StartPlaylistPayload>(&cmd.payload);
        if (p == nullptr) {
            return CommandResult{.ok = false, .state = state(), .message = "StartPlaylist missing payload"};
        }
        const bool ok = start_playlist(p->config);
        return CommandResult{.ok = ok, .state = state(), .message = ok ? "Playlist started" : "Playlist failed to start"};
    }
    case CommandType::StopPlaylist:
        stop_playlist();
        return CommandResult{.ok = true, .state = state(), .message = "Playlist stopped"};
    case CommandType::Rollback:
    case CommandType::FrameStep:
    case CommandType::SetSpeed:
    case CommandType::Play:
    case CommandType::Pause:
    case CommandType::SwitchAngle:
    case CommandType::SetLinkedMode:
    case CommandType::ExportClip:
    case CommandType::Custom: {
        CommandHandler handler_copy;
        EngineState current = EngineState::Idle;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            handler_copy = command_handler_;
            current = state_;
        }
        if (handler_copy) {
            return handler_copy(cmd, current);
        }
        return CommandResult{
            .ok = true,
            .state = current,
            .message = "Accepted (no external handler attached)",
        };
    }
    }
    return CommandResult{
        .ok = false,
        .state = state(),
        .message = "Unknown command type",
    };
}

} // namespace obs_pro_replay
