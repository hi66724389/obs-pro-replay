#include "ingest/source-tap.hpp"

#include <format>

namespace obs_pro_replay {

const char *color_space_name(ColorSpace cs) noexcept {
    switch (cs) {
    case ColorSpace::Unknown:
        return "unknown";
    case ColorSpace::Bt601:
        return "bt601";
    case ColorSpace::Bt709:
        return "bt709";
    case ColorSpace::Bt2100Pq:
        return "bt2100_pq";
    case ColorSpace::Bt2100Hlg:
        return "bt2100_hlg";
    case ColorSpace::Srgb:
        return "srgb";
    }
    return "unknown";
}

const char *color_range_name(ColorRange cr) noexcept {
    switch (cr) {
    case ColorRange::Unknown:
        return "unknown";
    case ColorRange::Partial:
        return "partial";
    case ColorRange::Full:
        return "full";
    }
    return "unknown";
}

const char *pixel_format_name(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::Unknown:
        return "unknown";
    case PixelFormat::Nv12:
        return "nv12";
    case PixelFormat::I420:
        return "i420";
    case PixelFormat::I444:
        return "i444";
    case PixelFormat::Bgra:
        return "bgra";
    case PixelFormat::Rgba:
        return "rgba";
    case PixelFormat::P010:
        return "p010";
    }
    return "unknown";
}

SourceTap::SourceTap(std::string source_name, const MasterClock *clock)
    : source_name_(std::move(source_name))
    , clock_(clock) {}

void SourceTap::set_enabled(bool enabled) noexcept {
    enabled_.store(enabled, std::memory_order_release);
}

bool SourceTap::enabled() const noexcept {
    return enabled_.load(std::memory_order_acquire);
}

void SourceTap::set_video_sink(VideoSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    video_sink_ = std::move(sink);
}

void SourceTap::set_audio_sink(AudioSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    audio_sink_ = std::move(sink);
}

VideoColorMetadata SourceTap::normalize_color_metadata(
    uint32_t width,
    uint32_t height,
    PixelFormat pixel_format,
    ColorSpace source_space,
    ColorRange source_range) {
    VideoColorMetadata meta{};
    meta.width = width;
    meta.height = height;
    meta.pixel_format = pixel_format;

    // Infer unspecified source color space from resolution / pixel format.
    if (source_space == ColorSpace::Unknown) {
        if (pixel_format == PixelFormat::Bgra || pixel_format == PixelFormat::Rgba) {
            meta.source_color_space = ColorSpace::Srgb;
        } else if (height >= 720 || width >= 1280) {
            meta.source_color_space = ColorSpace::Bt709;
        } else {
            meta.source_color_space = ColorSpace::Bt601;
        }
    } else {
        meta.source_color_space = source_space;
    }

    if (source_range == ColorRange::Unknown) {
        meta.source_color_range =
            (meta.source_color_space == ColorSpace::Srgb) ? ColorRange::Full : ColorRange::Partial;
    } else {
        meta.source_color_range = source_range;
    }

    // Broadcast ingest standardization: preserve HDR (BT.2100 PQ/HLG), normalize SDR to BT.709 + Partial (TV) range.
    if (meta.source_color_space == ColorSpace::Bt2100Pq || meta.source_color_space == ColorSpace::Bt2100Hlg) {
        meta.normalized_color_space = meta.source_color_space;
    } else {
        meta.normalized_color_space = ColorSpace::Bt709;
    }
    meta.normalized_color_range = ColorRange::Partial;

    meta.requires_color_conversion = (meta.source_color_space != meta.normalized_color_space);
    meta.requires_range_conversion = (meta.source_color_range != meta.normalized_color_range);
    meta.matrix_tag = std::format(
        "{}-{}-{}",
        color_space_name(meta.normalized_color_space),
        color_range_name(meta.normalized_color_range),
        pixel_format_name(meta.pixel_format));
    return meta;
}

std::optional<TappedVideoFrame> SourceTap::ingest_video(const RawVideoFrame &raw) {
    if (!enabled_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    const int64_t pts_ns = clock_ ? clock_->now_ns() : raw.source_timestamp_ns;
    const SmpteTimecode tc = clock_ ? clock_->pts_to_timecode(pts_ns) : SmpteTimecode{};

    TappedVideoFrame frame{};
    frame.master_pts_ns = pts_ns;
    frame.source_timestamp_ns = raw.source_timestamp_ns;
    frame.timecode = tc;
    frame.color_metadata = normalize_color_metadata(
        raw.width,
        raw.height,
        raw.pixel_format,
        raw.color_space,
        raw.color_range);
    frame.payload.assign(raw.payload.begin(), raw.payload.end());

    VideoSink sink_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        frame.sequence = ++stats_.video_frames_captured;
        stats_.video_bytes_captured += frame.payload.size();
        stats_.last_video_metadata = frame.color_metadata;
        sink_copy = video_sink_;
    }

    if (sink_copy) {
        sink_copy(frame);
    }
    return frame;
}

std::optional<TappedAudioFrame> SourceTap::ingest_audio(const RawAudioFrame &raw) {
    if (!enabled_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    const int64_t pts_ns = clock_ ? clock_->now_ns() : raw.source_timestamp_ns;

    TappedAudioFrame frame{};
    frame.master_pts_ns = pts_ns;
    frame.source_timestamp_ns = raw.source_timestamp_ns;
    frame.sample_rate = raw.sample_rate;
    frame.channels = raw.channels;
    frame.frames = raw.frames;
    frame.payload.assign(raw.payload.begin(), raw.payload.end());

    AudioSink sink_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        frame.sequence = ++stats_.audio_frames_captured;
        stats_.audio_bytes_captured += frame.payload.size();
        sink_copy = audio_sink_;
    }

    if (sink_copy) {
        sink_copy(frame);
    }
    return frame;
}

SourceTapStats SourceTap::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void SourceTap::reset_stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_ = {};
}

} // namespace obs_pro_replay
