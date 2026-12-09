#pragma once

#include "core/master-clock.hpp"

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

[[nodiscard]] const char *color_space_name(ColorSpace cs) noexcept;
[[nodiscard]] const char *color_range_name(ColorRange cr) noexcept;
[[nodiscard]] const char *pixel_format_name(PixelFormat fmt) noexcept;

struct VideoColorMetadata {
    uint32_t width = 0;
    uint32_t height = 0;
    PixelFormat pixel_format = PixelFormat::Unknown;

    ColorSpace source_color_space = ColorSpace::Unknown;
    ColorRange source_color_range = ColorRange::Unknown;

    ColorSpace normalized_color_space = ColorSpace::Bt709;
    ColorRange normalized_color_range = ColorRange::Partial;
    bool requires_color_conversion = false;
    bool requires_range_conversion = false;
    std::string matrix_tag;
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
    uint64_t sequence = 0;
    int64_t master_pts_ns = 0;
    int64_t source_timestamp_ns = 0;
    SmpteTimecode timecode{};
    VideoColorMetadata color_metadata{};
    std::vector<uint8_t> payload;
};

struct TappedAudioFrame {
    uint64_t sequence = 0;
    int64_t master_pts_ns = 0;
    int64_t source_timestamp_ns = 0;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint32_t frames = 0;
    std::vector<uint8_t> payload;
};

struct SourceTapStats {
    uint64_t video_frames_captured = 0;
    uint64_t audio_frames_captured = 0;
    uint64_t video_bytes_captured = 0;
    uint64_t audio_bytes_captured = 0;
    std::optional<VideoColorMetadata> last_video_metadata;
};

/// Captures OBS source video/audio frames, stamps them with MasterClock PTS/TC,
/// and normalizes color space & range metadata for broadcast replay ingest.
class SourceTap {
public:
    using VideoSink = std::function<void(const TappedVideoFrame &)>;
    using AudioSink = std::function<void(const TappedAudioFrame &)>;

    explicit SourceTap(
        std::string source_name,
        const MasterClock *clock = nullptr);

    [[nodiscard]] const std::string &source_name() const noexcept { return source_name_; }

    void set_enabled(bool enabled) noexcept;
    [[nodiscard]] bool enabled() const noexcept;

    void set_video_sink(VideoSink sink);
    void set_audio_sink(AudioSink sink);

    /// Normalize raw color space & range into broadcast-safe ingest metadata.
    [[nodiscard]] static VideoColorMetadata normalize_color_metadata(
        uint32_t width,
        uint32_t height,
        PixelFormat pixel_format,
        ColorSpace source_space,
        ColorRange source_range);

    /// Ingest a raw video frame (called from OBS filter video callback or tests).
    std::optional<TappedVideoFrame> ingest_video(const RawVideoFrame &raw);

    /// Ingest a raw audio frame (called from OBS filter audio callback or tests).
    std::optional<TappedAudioFrame> ingest_audio(const RawAudioFrame &raw);

    [[nodiscard]] SourceTapStats stats() const;
    void reset_stats();

private:
    std::string source_name_;
    const MasterClock *clock_ = nullptr;
    std::atomic<bool> enabled_{true};

    mutable std::mutex mutex_;
    VideoSink video_sink_;
    AudioSink audio_sink_;
    SourceTapStats stats_{};
};

} // namespace obs_pro_replay
