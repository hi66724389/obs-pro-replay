#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"
#include "ingest/source-tap.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace obs_pro_replay {

enum class ReplayChannel : uint32_t {
    A = 0,
    B = 1
};

[[nodiscard]] const char *replay_channel_name(ReplayChannel channel) noexcept;

enum class DecoderBackend {
    None,
    D3D11VA,
    Nvdec,
    Qsv,
    Amf,
    SoftwareCpu
};

enum class DecoderSessionState {
    Inactive,
    ActiveHardware,
    ActiveSoftware
};

[[nodiscard]] const char *decoder_backend_name(DecoderBackend backend) noexcept;
[[nodiscard]] const char *decoder_session_state_name(DecoderSessionState state) noexcept;

struct DecodedVideoFrame {
    uint32_t camera_id = 1;
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t master_pts_ns = 0;
    SmpteTimecode timecode{};
    DecoderBackend backend_used = DecoderBackend::None;
    VideoColorMetadata color_metadata{};
    /// Tightly packed RGBA8 pixel buffer (width * height * 4) ready for GPU texture upload.
    std::vector<uint8_t> rgba_pixels;
};

struct DecoderSessionInfo {
    uint32_t camera_id = 1;
    DecoderBackend backend = DecoderBackend::None;
    DecoderSessionState state = DecoderSessionState::Inactive;
    uint32_t active_readers = 0;
    uint64_t decoded_frames = 0;
    int64_t last_decoded_pts_ns = 0;
    std::string fallback_reason;
};

struct LazyDecoderConfig {
    /// Maximum concurrent hardware decode sessions before auto-falling back to CPU software decode.
    uint32_t max_hw_sessions = 2;
    bool prefer_hardware = true;
    std::vector<DecoderBackend> hw_preference_order = {
        DecoderBackend::D3D11VA,
        DecoderBackend::Nvdec,
        DecoderBackend::Qsv,
        DecoderBackend::Amf,
    };
    /// Optional probe callback determining whether a hardware backend can be initialized
    /// for a given camera (defaults to true for D3D11VA on Windows, injectable for tests).
    std::function<bool(DecoderBackend, uint32_t)> hw_init_probe;
    /// Optional custom decode callback (e.g. FFmpeg/D3D11VA frame decoder).
    std::function<std::optional<DecodedVideoFrame>(
        uint32_t camera_id,
        DecoderBackend backend,
        const FrameIndexEntry &entry,
        const ChunkMetadata *chunk)>
        decode_callback;
};

/// On-demand (Lazy) Multi-Camera Hardware Decoder Manager.
/// Keeps decoder sessions active ONLY for cameras currently selected by Channel A and/or Channel B.
/// Automatically prefers hardware decode (D3D11VA/NVDEC/QSV/AMF) and falls back to CPU software
/// decode if hardware session quota is exceeded or hardware initialization fails.
class LazyDecoderManager {
public:
    explicit LazyDecoderManager(LazyDecoderConfig config = {});

    void set_config(LazyDecoderConfig config);
    [[nodiscard]] LazyDecoderConfig config() const;

    /// Assign a channel (A or B) to a camera (1..8). Immediately releases any previously
    /// selected camera no longer referenced by either channel and activates the new one on demand.
    DecoderSessionInfo select_channel_camera(ReplayChannel channel, uint32_t camera_id);

    /// Release a channel's hold on its currently selected camera.
    void release_channel(ReplayChannel channel);

    /// Decode a frame for `camera_id` if its decoder session is active.
    std::optional<DecodedVideoFrame> decode_frame(
        uint32_t camera_id,
        const FrameIndexEntry &entry,
        const ChunkMetadata *chunk = nullptr);

    [[nodiscard]] std::optional<uint32_t> channel_camera(ReplayChannel channel) const;
    [[nodiscard]] DecoderSessionInfo session_info(uint32_t camera_id) const;
    [[nodiscard]] std::vector<DecoderSessionInfo> active_sessions() const;
    [[nodiscard]] size_t active_session_count() const;
    [[nodiscard]] size_t active_hw_session_count() const;
    [[nodiscard]] size_t active_sw_session_count() const;

private:
    static bool default_hw_probe(DecoderBackend backend, uint32_t camera_id) noexcept;
    static DecodedVideoFrame synthesize_decoded_frame(
        uint32_t camera_id,
        DecoderBackend backend,
        const FrameIndexEntry &entry);

    void reconcile_sessions_locked();
    DecoderSessionInfo activate_session_locked(uint32_t camera_id, uint32_t readers);

    mutable std::mutex mutex_;
    LazyDecoderConfig config_{};
    std::map<ReplayChannel, uint32_t> channel_selections_;
    std::map<uint32_t, DecoderSessionInfo> sessions_;
};

} // namespace obs_pro_replay
