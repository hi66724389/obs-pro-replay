#pragma once

#include "core/master-clock.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace obs_pro_replay {

enum class ColorSpace {
    Unknown,
    Bt601,
    Bt709,
    Bt2100Pq,
    Bt2100Hlg,
    Srgb
};

enum class ColorRange {
    Unknown,
    Partial,
    Full
};

enum class PixelFormat {
    Unknown,
    Nv12,
    I420,
    I444,
    Bgra,
    Rgba,
    P010
};

/// Target broadcast ingest pixel format for color standardization.
enum class NormalizedTargetFormat {
    /// Rec.709 NV12 Limited (default 8-bit SDR broadcast ingest).
    Nv12Limited,
    /// Optional 10-bit P010 Limited (for 10-bit SDR or HDR BT.2100 workflows).
    P010Limited
};

enum class PacerHealth {
    Idle,
    Healthy,
    Degraded,
    Stalled
};

[[nodiscard]] const char *color_space_name(ColorSpace cs) noexcept;
[[nodiscard]] const char *color_range_name(ColorRange cr) noexcept;
[[nodiscard]] const char *pixel_format_name(PixelFormat fmt) noexcept;
[[nodiscard]] const char *normalized_target_format_name(NormalizedTargetFormat fmt) noexcept;
[[nodiscard]] const char *pacer_health_name(PacerHealth health) noexcept;

struct VideoColorMetadata {
    uint32_t width = 0;
    uint32_t height = 0;
    PixelFormat pixel_format = PixelFormat::Unknown;

    ColorSpace source_color_space = ColorSpace::Unknown;
    ColorRange source_color_range = ColorRange::Unknown;

    ColorSpace normalized_color_space = ColorSpace::Bt709;
    ColorRange normalized_color_range = ColorRange::Partial;
    PixelFormat normalized_pixel_format = PixelFormat::Nv12;

    bool requires_color_conversion = false;
    bool requires_range_conversion = false;
    bool requires_pixel_format_conversion = false;

    /// Standardized 4x4 YUV->RGB output color matrix & clamp ranges for OBS frame output.
    std::array<float, 16> color_matrix{};
    std::array<float, 3> color_range_min{};
    std::array<float, 3> color_range_max{};

    std::string matrix_tag;
    std::string normalized_format_tag;
};

struct RawVideoFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    PixelFormat pixel_format = PixelFormat::Nv12;
    ColorSpace color_space = ColorSpace::Unknown;
    ColorRange color_range = ColorRange::Unknown;
    int64_t source_timestamp_ns = 0;
    std::span<const uint8_t> payload{};
};

struct RawAudioFrame {
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint32_t frames = 0;
    int64_t source_timestamp_ns = 0;
    std::span<const uint8_t> payload{};
};

struct TappedVideoFrame {
    uint32_t camera_id = 1;
    uint64_t sequence = 0;
    int64_t master_pts_ns = 0;
    int64_t raw_master_pts_ns = 0;
    int32_t sync_offset_ms = 0;
    int64_t source_timestamp_ns = 0;
    int64_t cfr_beat_index = 0;
    bool is_duplicate = false;
    SmpteTimecode timecode{};
    VideoColorMetadata color_metadata{};
    std::vector<uint8_t> payload;
};

struct TappedAudioFrame {
    uint32_t camera_id = 1;
    uint64_t sequence = 0;
    int64_t master_pts_ns = 0;
    int64_t raw_master_pts_ns = 0;
    int32_t sync_offset_ms = 0;
    int64_t source_timestamp_ns = 0;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint32_t frames = 0;
    std::vector<uint8_t> payload;
};

struct CfrPacerConfig {
    /// Timeout threshold in nanoseconds (0 = 1x MasterClock frame duration).
    /// When no fresh frame arrives before a beat deadline, previous frame is duplicated.
    int64_t source_timeout_ns = 0;
    uint32_t degraded_consecutive_dups = 3;
    uint32_t stalled_consecutive_dups = 15;
};

struct CfrPacerStats {
    uint64_t paced_frames = 0;
    uint64_t fresh_frames = 0;
    uint64_t dropped_frames = 0;
    uint64_t duplicated_frames = 0;
    uint32_t consecutive_dups = 0;
    int64_t last_beat_index = -1;
    int64_t last_drift_ns = 0;
    PacerHealth health = PacerHealth::Idle;
};

/// Forced Constant Frame Rate (CFR) Pacer locked to MasterClock beats.
/// Drops excess frames arriving within a beat window and duplicates the last valid frame
/// on source timeout while tracking Drop/Dup counts and stream health.
class CfrPacer {
public:
    explicit CfrPacer(const MasterClock *clock = nullptr, CfrPacerConfig config = {});

    void attach_clock(const MasterClock *clock);
    void set_config(CfrPacerConfig config);
    [[nodiscard]] CfrPacerConfig config() const;

    /// Submit a newly captured frame for the upcoming CFR beat.
    /// If an unconsumed fresh frame is already queued, it is replaced and counted as dropped.
    void submit_frame(TappedVideoFrame frame);

    /// Sample one MasterClock CFR beat index. Emits either the pending fresh frame or,
    /// if the source missed the beat / timed out, a duplicate of the previous frame.
    std::optional<TappedVideoFrame> sample_beat(int64_t beat_index, int32_t sync_offset_ms = 0);

    /// Convenience helper: sample the CFR beat corresponding to `now_pts_ns`.
    std::optional<TappedVideoFrame> sample_at_pts(int64_t now_pts_ns, int32_t sync_offset_ms = 0);

    [[nodiscard]] CfrPacerStats stats() const;
    void reset();

private:
    void update_health_locked() noexcept;

    mutable std::mutex mutex_;
    const MasterClock *clock_ = nullptr;
    CfrPacerConfig config_{};
    CfrPacerStats stats_{};

    std::optional<TappedVideoFrame> pending_frame_;
    std::optional<TappedVideoFrame> last_emitted_frame_;
    int64_t last_fresh_arrival_pts_ns_ = 0;
    bool has_received_any_frame_ = false;
};

struct SourceTapStats {
    uint32_t camera_id = 1;
    int32_t sync_offset_ms = 0;
    uint64_t video_frames_captured = 0;
    uint64_t audio_frames_captured = 0;
    uint64_t video_bytes_captured = 0;
    uint64_t audio_bytes_captured = 0;
    uint64_t dropped_frames = 0;
    uint64_t duplicated_frames = 0;
    PacerHealth pacer_health = PacerHealth::Idle;
    std::optional<VideoColorMetadata> last_video_metadata;
};

/// Captures OBS source video/audio frames, applies per-camera sync_offset_ms (-500..+500 ms),
/// optionally paces to MasterClock CFR beats, and normalizes color space & range metadata.
class SourceTap {
public:
    using VideoSink = std::function<void(const TappedVideoFrame &)>;
    using AudioSink = std::function<void(const TappedAudioFrame &)>;

    explicit SourceTap(
        std::string source_name,
        const MasterClock *clock = nullptr,
        uint32_t camera_id = 1);

    [[nodiscard]] const std::string &source_name() const noexcept { return source_name_; }

    void set_camera_id(uint32_t camera_id) noexcept;
    [[nodiscard]] uint32_t camera_id() const noexcept;

    /// Set per-camera latency compensation in milliseconds, clamped to [-500, +500].
    int32_t set_sync_offset_ms(int32_t offset_ms) noexcept;
    [[nodiscard]] int32_t sync_offset_ms() const noexcept;

    void set_target_format(NormalizedTargetFormat format) noexcept;
    [[nodiscard]] NormalizedTargetFormat target_format() const noexcept;

    void set_cfr_pacer_enabled(bool enabled) noexcept;
    [[nodiscard]] bool cfr_pacer_enabled() const noexcept;
    [[nodiscard]] CfrPacer &pacer() noexcept { return pacer_; }
    [[nodiscard]] const CfrPacer &pacer() const noexcept { return pacer_; }

    void set_enabled(bool enabled) noexcept;
    [[nodiscard]] bool enabled() const noexcept;

    void set_video_sink(VideoSink sink);
    void set_audio_sink(AudioSink sink);

    /// Detect source color space from a 4x4 OBS YUV->RGB color matrix with resolution fallback.
    [[nodiscard]] static ColorSpace detect_color_space_from_matrix(
        const std::array<float, 16> &color_matrix,
        PixelFormat pixel_format,
        uint32_t width,
        uint32_t height) noexcept;

    /// Populate standard 4x4 YUV->RGB output color matrix and limited/full range vectors
    /// for writing decoded frames back into OBS (obs_source_frame / obs_source_frame2).
    static void build_output_color_matrix(
        ColorSpace color_space,
        ColorRange color_range,
        PixelFormat pixel_format,
        std::array<float, 16> &out_matrix,
        std::array<float, 3> &out_range_min,
        std::array<float, 3> &out_range_max) noexcept;

    /// Normalize raw color space & range into broadcast-safe ingest metadata
    /// (Rec.709 NV12 Limited by default, or optional 10-bit P010 Limited).
    [[nodiscard]] static VideoColorMetadata normalize_color_metadata(
        uint32_t width,
        uint32_t height,
        PixelFormat pixel_format,
        ColorSpace source_space,
        ColorRange source_range,
        NormalizedTargetFormat target_format = NormalizedTargetFormat::Nv12Limited);

    /// Ingest a raw video frame (called from OBS filter video callback or tests).
    /// Applies sync_offset_ms before emitting/buffering.
    std::optional<TappedVideoFrame> ingest_video(const RawVideoFrame &raw);

    /// Sample one MasterClock CFR beat when CFR pacing is enabled (or explicitly driven).
    std::optional<TappedVideoFrame> pace_beat(int64_t beat_index);

    /// Ingest a raw audio frame (called from OBS filter audio callback or tests).
    /// Applies sync_offset_ms before emitting/buffering.
    std::optional<TappedAudioFrame> ingest_audio(const RawAudioFrame &raw);

    [[nodiscard]] SourceTapStats stats() const;
    void reset_stats();

private:
    std::string source_name_;
    const MasterClock *clock_ = nullptr;
    std::atomic<uint32_t> camera_id_{1};
    std::atomic<int32_t> sync_offset_ms_{0};
    std::atomic<NormalizedTargetFormat> target_format_{NormalizedTargetFormat::Nv12Limited};
    std::atomic<bool> cfr_pacer_enabled_{false};
    std::atomic<bool> enabled_{true};

    CfrPacer pacer_;

    mutable std::mutex mutex_;
    VideoSink video_sink_;
    AudioSink audio_sink_;
    SourceTapStats stats_{};
};

} // namespace obs_pro_replay
