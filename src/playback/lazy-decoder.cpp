#include "playback/lazy-decoder.hpp"

#include <algorithm>
#include <format>

namespace obs_pro_replay {

const char *replay_channel_name(ReplayChannel channel) noexcept {
    switch (channel) {
    case ReplayChannel::A:
        return "Replay Output A";
    case ReplayChannel::B:
        return "Replay Output B";
    }
    return "Replay Output A";
}

const char *decoder_backend_name(DecoderBackend backend) noexcept {
    switch (backend) {
    case DecoderBackend::None:
        return "none";
    case DecoderBackend::D3D11VA:
        return "d3d11va";
    case DecoderBackend::Nvdec:
        return "nvdec";
    case DecoderBackend::Qsv:
        return "qsv";
    case DecoderBackend::Amf:
        return "amf";
    case DecoderBackend::SoftwareCpu:
        return "software_cpu";
    }
    return "none";
}

const char *decoder_session_state_name(DecoderSessionState state) noexcept {
    switch (state) {
    case DecoderSessionState::Inactive:
        return "INACTIVE";
    case DecoderSessionState::ActiveHardware:
        return "ACTIVE_HW";
    case DecoderSessionState::ActiveSoftware:
        return "ACTIVE_SW";
    }
    return "INACTIVE";
}

LazyDecoderManager::LazyDecoderManager(LazyDecoderConfig config)
    : config_(std::move(config)) {}

void LazyDecoderManager::set_config(LazyDecoderConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = std::move(config);
}

LazyDecoderConfig LazyDecoderManager::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

bool LazyDecoderManager::default_hw_probe(DecoderBackend backend, uint32_t /*camera_id*/) noexcept {
#if defined(_WIN32)
    return backend == DecoderBackend::D3D11VA;
#else
    (void)backend;
    return false;
#endif
}

DecodedVideoFrame LazyDecoderManager::synthesize_decoded_frame(
    uint32_t camera_id,
    DecoderBackend backend,
    const FrameIndexEntry &entry) {
    // Lightweight deterministic broadcast test pattern (64x36 RGBA) carrying camera & PTS metadata
    // when no external FFmpeg/D3D11VA frame callback is attached.
    constexpr uint32_t kW = 64;
    constexpr uint32_t kH = 36;
    DecodedVideoFrame frame{};
    frame.camera_id = camera_id;
    frame.width = kW;
    frame.height = kH;
    frame.master_pts_ns = entry.master_pts_ns;
    frame.timecode = entry.timecode;
    frame.backend_used = backend;
    frame.color_metadata = SourceTap::normalize_color_metadata(
        kW,
        kH,
        PixelFormat::Nv12,
        ColorSpace::Bt709,
        ColorRange::Partial,
        NormalizedTargetFormat::Nv12Limited);
    frame.rgba_pixels.resize(static_cast<size_t>(kW) * static_cast<size_t>(kH) * 4u);

    const uint8_t cam_r = static_cast<uint8_t>(40u + ((camera_id * 29u) % 180u));
    const uint8_t cam_g = static_cast<uint8_t>(60u + ((camera_id * 53u) % 160u));
    const uint8_t cam_b = static_cast<uint8_t>(90u + ((camera_id * 71u) % 150u));
    const uint32_t bar_x = static_cast<uint32_t>((entry.frame_seq * 3u) % kW);

    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool marker = (x >= bar_x && x < bar_x + 4u);
            frame.rgba_pixels[idx + 0] = marker ? 240u : cam_r;
            frame.rgba_pixels[idx + 1] = marker ? 240u : cam_g;
            frame.rgba_pixels[idx + 2] = marker ? 240u : cam_b;
            frame.rgba_pixels[idx + 3] = 255u;
        }
    }
    return frame;
}

DecoderSessionInfo LazyDecoderManager::activate_session_locked(uint32_t camera_id, uint32_t readers) {
    DecoderSessionInfo info{};
    info.camera_id = camera_id;
    info.active_readers = readers;

    size_t current_hw = 0;
    for (const auto &[id, sess] : sessions_) {
        if (id != camera_id && sess.state == DecoderSessionState::ActiveHardware) {
            ++current_hw;
        }
    }

    if (!config_.prefer_hardware) {
        info.backend = DecoderBackend::SoftwareCpu;
        info.state = DecoderSessionState::ActiveSoftware;
        info.fallback_reason = "Hardware decoding disabled by configuration";
        return info;
    }

    if (current_hw >= config_.max_hw_sessions) {
        info.backend = DecoderBackend::SoftwareCpu;
        info.state = DecoderSessionState::ActiveSoftware;
        info.fallback_reason = std::format(
            "Hardware decoder session limit reached ({}/{})",
            current_hw,
            config_.max_hw_sessions);
        return info;
    }

    const auto probe = config_.hw_init_probe
                           ? config_.hw_init_probe
                           : [](DecoderBackend b, uint32_t cam) { return default_hw_probe(b, cam); };

    for (DecoderBackend candidate : config_.hw_preference_order) {
        if (candidate == DecoderBackend::None || candidate == DecoderBackend::SoftwareCpu) {
            continue;
        }
        if (probe(candidate, camera_id)) {
            info.backend = candidate;
            info.state = DecoderSessionState::ActiveHardware;
            return info;
        }
    }

    info.backend = DecoderBackend::SoftwareCpu;
    info.state = DecoderSessionState::ActiveSoftware;
    info.fallback_reason = "No hardware decoder backend initialized; fell back to CPU software decode";
    return info;
}

void LazyDecoderManager::reconcile_sessions_locked() {
    std::map<uint32_t, uint32_t> reader_counts;
    for (const auto &[ch, cam_id] : channel_selections_) {
        (void)ch;
        ++reader_counts[cam_id];
    }

    // 1. Immediately release sessions for cameras not selected by Channel A or B.
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        const auto rc_it = reader_counts.find(it->first);
        if (rc_it == reader_counts.end() || rc_it->second == 0) {
            it = sessions_.erase(it);
        } else {
            it->second.active_readers = rc_it->second;
            ++it;
        }
    }

    // 2. Activate sessions on demand for newly selected cameras.
    for (const auto &[cam_id, readers] : reader_counts) {
        if (sessions_.find(cam_id) == sessions_.end()) {
            sessions_[cam_id] = activate_session_locked(cam_id, readers);
        }
    }
}

DecoderSessionInfo LazyDecoderManager::select_channel_camera(ReplayChannel channel, uint32_t camera_id) {
    const uint32_t clamped = std::clamp(camera_id, kMinCameraCount, kMaxCameraCount);
    std::lock_guard<std::mutex> lock(mutex_);
    channel_selections_[channel] = clamped;
    reconcile_sessions_locked();
    return sessions_[clamped];
}

void LazyDecoderManager::release_channel(ReplayChannel channel) {
    std::lock_guard<std::mutex> lock(mutex_);
    channel_selections_.erase(channel);
    reconcile_sessions_locked();
}

std::optional<DecodedVideoFrame> LazyDecoderManager::decode_frame(
    uint32_t camera_id,
    const FrameIndexEntry &entry,
    const ChunkMetadata *chunk) {
    DecoderBackend backend = DecoderBackend::None;
    std::function<std::optional<DecodedVideoFrame>(
        uint32_t, DecoderBackend, const FrameIndexEntry &, const ChunkMetadata *)>
        cb_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(camera_id);
        if (it == sessions_.end() || it->second.state == DecoderSessionState::Inactive) {
            return std::nullopt;
        }
        backend = it->second.backend;
        cb_copy = config_.decode_callback;
    }

    std::optional<DecodedVideoFrame> decoded;
    if (cb_copy) {
        decoded = cb_copy(camera_id, backend, entry, chunk);
    } else {
        decoded = synthesize_decoded_frame(camera_id, backend, entry);
    }

    if (decoded.has_value()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = sessions_.find(camera_id); it != sessions_.end()) {
            ++it->second.decoded_frames;
            it->second.last_decoded_pts_ns = entry.master_pts_ns;
        }
    }
    return decoded;
}

std::optional<uint32_t> LazyDecoderManager::channel_camera(ReplayChannel channel) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = channel_selections_.find(channel);
    if (it == channel_selections_.end()) {
        return std::nullopt;
    }
    return it->second;
}

DecoderSessionInfo LazyDecoderManager::session_info(uint32_t camera_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(camera_id);
    if (it != sessions_.end()) {
        return it->second;
    }
    DecoderSessionInfo inactive{};
    inactive.camera_id = camera_id;
    inactive.backend = DecoderBackend::None;
    inactive.state = DecoderSessionState::Inactive;
    return inactive;
}

std::vector<DecoderSessionInfo> LazyDecoderManager::active_sessions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DecoderSessionInfo> out;
    out.reserve(sessions_.size());
    for (const auto &[id, info] : sessions_) {
        (void)id;
        if (info.state != DecoderSessionState::Inactive) {
            out.push_back(info);
        }
    }
    return out;
}

size_t LazyDecoderManager::active_session_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

size_t LazyDecoderManager::active_hw_session_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (const auto &[id, info] : sessions_) {
        (void)id;
        if (info.state == DecoderSessionState::ActiveHardware) {
            ++count;
        }
    }
    return count;
}

size_t LazyDecoderManager::active_sw_session_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (const auto &[id, info] : sessions_) {
        (void)id;
        if (info.state == DecoderSessionState::ActiveSoftware) {
            ++count;
        }
    }
    return count;
}

} // namespace obs_pro_replay
