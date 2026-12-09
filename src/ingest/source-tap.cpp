#include "ingest/source-tap.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace obs_pro_replay {

namespace {

// Standard OBS-compatible 4x4 YUV->RGB color conversion matrices (row-major).
// Rec.709 Limited (16-235 Y, 16-240 UV)
constexpr std::array<float, 16> kMatrixBt709Partial = {
    1.164384f,  0.000000f,  1.792741f, -0.972945f,
    1.164384f, -0.213249f, -0.532909f,  0.301483f,
    1.164384f,  2.112402f,  0.000000f, -1.133402f,
    0.000000f,  0.000000f,  0.000000f,  1.000000f,
};

// Rec.709 Full (0-255)
constexpr std::array<float, 16> kMatrixBt709Full = {
    1.000000f,  0.000000f,  1.574800f, -0.787400f,
    1.000000f, -0.187324f, -0.468124f,  0.327724f,
    1.000000f,  1.855600f,  0.000000f, -0.927800f,
    0.000000f,  0.000000f,  0.000000f,  1.000000f,
};

// Rec.601 Limited
constexpr std::array<float, 16> kMatrixBt601Partial = {
    1.164384f,  0.000000f,  1.596027f, -0.874202f,
    1.164384f, -0.391762f, -0.812968f,  0.531668f,
    1.164384f,  2.017232f,  0.000000f, -1.085631f,
    0.000000f,  0.000000f,  0.000000f,  1.000000f,
};

// Rec.2020 / BT.2100 Limited (PQ / HLG)
constexpr std::array<float, 16> kMatrixBt2100Partial = {
    1.164384f,  0.000000f,  1.678674f, -0.915688f,
    1.164384f, -0.187326f, -0.650424f,  0.347459f,
    1.164384f,  2.141772f,  0.000000f, -1.148145f,
    0.000000f,  0.000000f,  0.000000f,  1.000000f,
};

constexpr std::array<float, 16> kMatrixIdentity = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

constexpr std::array<float, 3> kRangePartial8BitMin = {16.0f / 255.0f, 16.0f / 255.0f, 16.0f / 255.0f};
constexpr std::array<float, 3> kRangePartial8BitMax = {235.0f / 255.0f, 240.0f / 255.0f, 240.0f / 255.0f};

constexpr std::array<float, 3> kRangePartial10BitMin = {64.0f / 1023.0f, 64.0f / 1023.0f, 64.0f / 1023.0f};
constexpr std::array<float, 3> kRangePartial10BitMax = {940.0f / 1023.0f, 960.0f / 1023.0f, 960.0f / 1023.0f};

constexpr std::array<float, 3> kRangeFullMin = {0.0f, 0.0f, 0.0f};
constexpr std::array<float, 3> kRangeFullMax = {1.0f, 1.0f, 1.0f};

bool is_matrix_nonzero(const std::array<float, 16> &m) noexcept {
    float sum = 0.0f;
    for (float v : m) {
        sum += std::fabs(v);
    }
    return sum > 0.01f;
}

} // namespace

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

const char *normalized_target_format_name(NormalizedTargetFormat fmt) noexcept {
    switch (fmt) {
    case NormalizedTargetFormat::Nv12Limited:
        return "nv12_limited";
    case NormalizedTargetFormat::P010Limited:
        return "p010_limited";
    }
    return "nv12_limited";
}

const char *pacer_health_name(PacerHealth health) noexcept {
    switch (health) {
    case PacerHealth::Idle:
        return "IDLE";
    case PacerHealth::Healthy:
        return "HEALTHY";
    case PacerHealth::Degraded:
        return "DEGRADED";
    case PacerHealth::Stalled:
        return "STALLED";
    }
    return "IDLE";
}

// ---------------------------------------------------------------------------
// CfrPacer
// ---------------------------------------------------------------------------

CfrPacer::CfrPacer(const MasterClock *clock, CfrPacerConfig config)
    : clock_(clock)
    , config_(config) {}

void CfrPacer::attach_clock(const MasterClock *clock) {
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = clock;
}

void CfrPacer::set_config(CfrPacerConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
}

CfrPacerConfig CfrPacer::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void CfrPacer::submit_frame(TappedVideoFrame frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pending_frame_.has_value()) {
        // Previous source frame was not consumed before a newer frame arrived -> Drop.
        ++stats_.dropped_frames;
    }
    last_fresh_arrival_pts_ns_ = frame.master_pts_ns;
    pending_frame_ = std::move(frame);
    has_received_any_frame_ = true;
}

void CfrPacer::update_health_locked() noexcept {
    if (!has_received_any_frame_) {
        stats_.health = PacerHealth::Idle;
        return;
    }
    if (stats_.consecutive_dups >= config_.stalled_consecutive_dups) {
        stats_.health = PacerHealth::Stalled;
    } else if (stats_.consecutive_dups >= config_.degraded_consecutive_dups) {
        stats_.health = PacerHealth::Degraded;
    } else {
        stats_.health = PacerHealth::Healthy;
    }
}

std::optional<TappedVideoFrame> CfrPacer::sample_beat(int64_t beat_index, int32_t sync_offset_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int64_t beat_pts_ns = clock_ ? clock_->pts_ns_for_frame(beat_index) : 0;
    const int64_t frame_dur_ns = clock_ ? clock_->frame_duration_ns() : 16'666'667LL;
    const int64_t timeout_ns = config_.source_timeout_ns > 0 ? config_.source_timeout_ns : frame_dur_ns;
    const int32_t clamped_offset_ms = MasterClock::clamp_sync_offset_ms(sync_offset_ms);
    const int64_t compensated_beat_pts_ns = MasterClock::apply_sync_offset_ns(beat_pts_ns, clamped_offset_ms);

    stats_.last_beat_index = beat_index;

    if (pending_frame_.has_value()) {
        TappedVideoFrame out = std::move(*pending_frame_);
        pending_frame_.reset();

        stats_.last_drift_ns = out.master_pts_ns - compensated_beat_pts_ns;
        out.raw_master_pts_ns = beat_pts_ns;
        out.sync_offset_ms = clamped_offset_ms;
        out.master_pts_ns = compensated_beat_pts_ns;
        out.cfr_beat_index = beat_index;
        out.is_duplicate = false;
        if (clock_) {
            out.timecode = clock_->pts_to_timecode(compensated_beat_pts_ns);
        }

        last_emitted_frame_ = out;
        ++stats_.paced_frames;
        ++stats_.fresh_frames;
        stats_.consecutive_dups = 0;
        update_health_locked();
        return out;
    }

    // No fresh frame arrived for this CFR beat -> duplicate last valid frame on timeout.
    if (last_emitted_frame_.has_value()) {
        const int64_t elapsed_since_fresh = compensated_beat_pts_ns - last_fresh_arrival_pts_ns_;
        (void)timeout_ns;
        stats_.last_drift_ns = elapsed_since_fresh;

        TappedVideoFrame dup = *last_emitted_frame_;
        dup.raw_master_pts_ns = beat_pts_ns;
        dup.sync_offset_ms = clamped_offset_ms;
        dup.master_pts_ns = compensated_beat_pts_ns;
        dup.cfr_beat_index = beat_index;
        dup.is_duplicate = true;
        if (clock_) {
            dup.timecode = clock_->pts_to_timecode(compensated_beat_pts_ns);
        }

        ++stats_.paced_frames;
        ++stats_.duplicated_frames;
        ++stats_.consecutive_dups;
        update_health_locked();
        return dup;
    }

    update_health_locked();
    return std::nullopt;
}

std::optional<TappedVideoFrame> CfrPacer::sample_at_pts(int64_t now_pts_ns, int32_t sync_offset_ms) {
    int64_t beat_index = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        beat_index = clock_ ? clock_->frame_index_for_pts_ns(now_pts_ns) : (stats_.last_beat_index + 1);
    }
    return sample_beat(beat_index, sync_offset_ms);
}

CfrPacerStats CfrPacer::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void CfrPacer::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_ = {};
    pending_frame_.reset();
    last_emitted_frame_.reset();
    last_fresh_arrival_pts_ns_ = 0;
    has_received_any_frame_ = false;
}

// ---------------------------------------------------------------------------
// SourceTap
// ---------------------------------------------------------------------------

SourceTap::SourceTap(std::string source_name, const MasterClock *clock, uint32_t camera_id)
    : source_name_(std::move(source_name))
    , clock_(clock)
    , camera_id_(std::clamp(camera_id, kMinCameraCount, kMaxCameraCount))
    , pacer_(clock) {
    stats_.camera_id = camera_id_.load(std::memory_order_relaxed);
}

void SourceTap::set_camera_id(uint32_t camera_id) noexcept {
    const uint32_t clamped = std::clamp(camera_id, kMinCameraCount, kMaxCameraCount);
    camera_id_.store(clamped, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.camera_id = clamped;
}

uint32_t SourceTap::camera_id() const noexcept {
    return camera_id_.load(std::memory_order_acquire);
}

int32_t SourceTap::set_sync_offset_ms(int32_t offset_ms) noexcept {
    const int32_t clamped = MasterClock::clamp_sync_offset_ms(offset_ms);
    sync_offset_ms_.store(clamped, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mutex_);
    stats_.sync_offset_ms = clamped;
    return clamped;
}

int32_t SourceTap::sync_offset_ms() const noexcept {
    return sync_offset_ms_.load(std::memory_order_acquire);
}

void SourceTap::set_target_format(NormalizedTargetFormat format) noexcept {
    target_format_.store(format, std::memory_order_release);
}

NormalizedTargetFormat SourceTap::target_format() const noexcept {
    return target_format_.load(std::memory_order_acquire);
}

void SourceTap::set_cfr_pacer_enabled(bool enabled) noexcept {
    cfr_pacer_enabled_.store(enabled, std::memory_order_release);
}

bool SourceTap::cfr_pacer_enabled() const noexcept {
    return cfr_pacer_enabled_.load(std::memory_order_acquire);
}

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

ColorSpace SourceTap::detect_color_space_from_matrix(
    const std::array<float, 16> &color_matrix,
    PixelFormat pixel_format,
    uint32_t width,
    uint32_t height) noexcept {
    if (pixel_format == PixelFormat::Bgra || pixel_format == PixelFormat::Rgba) {
        return ColorSpace::Srgb;
    }

    if (is_matrix_nonzero(color_matrix)) {
        // Compare Cr->R (element [2]) and Cb->G (element [5]) coefficients.
        // Normalized by Y gain (element [0]) so both partial (1.164) and full (1.0) match cleanly.
        const float y_gain = std::fabs(color_matrix[0]) > 0.01f ? color_matrix[0] : 1.0f;
        const float cr_to_r = color_matrix[2] / y_gain;
        const float cb_to_g = color_matrix[5] / y_gain;

        // Rec.709: cr_to_r ~= 1.54..1.575, cb_to_g ~= -0.183..-0.187
        // Rec.601: cr_to_r ~= 1.37..1.402, cb_to_g ~= -0.336..-0.344
        // Rec.2020/2100: cr_to_r ~= 1.44..1.475, cb_to_g ~= -0.161..-0.165
        if (cb_to_g < -0.26f) {
            return ColorSpace::Bt601;
        }
        if (cr_to_r < 1.50f && pixel_format == PixelFormat::P010) {
            return ColorSpace::Bt2100Pq;
        }
        if (cr_to_r >= 1.50f) {
            return ColorSpace::Bt709;
        }
        if (cr_to_r >= 1.42f && cr_to_r < 1.50f) {
            return ColorSpace::Bt2100Pq;
        }
    }

    if (pixel_format == PixelFormat::P010) {
        return ColorSpace::Bt2100Pq;
    }
    if (height >= 720 || width >= 1280) {
        return ColorSpace::Bt709;
    }
    return ColorSpace::Bt601;
}

void SourceTap::build_output_color_matrix(
    ColorSpace color_space,
    ColorRange color_range,
    PixelFormat pixel_format,
    std::array<float, 16> &out_matrix,
    std::array<float, 3> &out_range_min,
    std::array<float, 3> &out_range_max) noexcept {
    if (pixel_format == PixelFormat::Bgra || pixel_format == PixelFormat::Rgba) {
        out_matrix = kMatrixIdentity;
        out_range_min = kRangeFullMin;
        out_range_max = kRangeFullMax;
        return;
    }

    const bool full = (color_range == ColorRange::Full);
    if (color_space == ColorSpace::Bt2100Pq || color_space == ColorSpace::Bt2100Hlg) {
        out_matrix = kMatrixBt2100Partial;
    } else if (color_space == ColorSpace::Bt601) {
        out_matrix = kMatrixBt601Partial;
    } else {
        out_matrix = full ? kMatrixBt709Full : kMatrixBt709Partial;
    }

    if (full) {
        out_range_min = kRangeFullMin;
        out_range_max = kRangeFullMax;
    } else if (pixel_format == PixelFormat::P010) {
        out_range_min = kRangePartial10BitMin;
        out_range_max = kRangePartial10BitMax;
    } else {
        out_range_min = kRangePartial8BitMin;
        out_range_max = kRangePartial8BitMax;
    }
}

VideoColorMetadata SourceTap::normalize_color_metadata(
    uint32_t width,
    uint32_t height,
    PixelFormat pixel_format,
    ColorSpace source_space,
    ColorRange source_range,
    NormalizedTargetFormat target_format) {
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

    // Broadcast ingest standardization:
    // - Preserve HDR (BT.2100 PQ/HLG), normalize SDR to Rec.709 + Partial (Limited) range.
    // - Target pixel format: Rec.709 NV12 Limited by default, or optional 10-bit P010 Limited.
    if (meta.source_color_space == ColorSpace::Bt2100Pq || meta.source_color_space == ColorSpace::Bt2100Hlg) {
        meta.normalized_color_space = meta.source_color_space;
        meta.normalized_pixel_format = PixelFormat::P010;
    } else {
        meta.normalized_color_space = ColorSpace::Bt709;
        meta.normalized_pixel_format =
            (target_format == NormalizedTargetFormat::P010Limited) ? PixelFormat::P010 : PixelFormat::Nv12;
    }
    meta.normalized_color_range = ColorRange::Partial;

    meta.requires_color_conversion = (meta.source_color_space != meta.normalized_color_space);
    meta.requires_range_conversion = (meta.source_color_range != meta.normalized_color_range);
    meta.requires_pixel_format_conversion = (meta.pixel_format != meta.normalized_pixel_format);

    build_output_color_matrix(
        meta.normalized_color_space,
        meta.normalized_color_range,
        meta.normalized_pixel_format,
        meta.color_matrix,
        meta.color_range_min,
        meta.color_range_max);

    meta.matrix_tag = std::format(
        "{}-{}-{}",
        color_space_name(meta.normalized_color_space),
        color_range_name(meta.normalized_color_range),
        pixel_format_name(meta.pixel_format));
    meta.normalized_format_tag = std::format(
        "{}-{}-{}",
        color_space_name(meta.normalized_color_space),
        color_range_name(meta.normalized_color_range),
        pixel_format_name(meta.normalized_pixel_format));
    return meta;
}

std::optional<TappedVideoFrame> SourceTap::ingest_video(const RawVideoFrame &raw) {
    if (!enabled_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    const uint32_t cam_id = camera_id_.load(std::memory_order_acquire);
    const int32_t offset_ms = sync_offset_ms_.load(std::memory_order_acquire);
    const int64_t raw_pts_ns = clock_ ? clock_->now_ns() : raw.source_timestamp_ns;
    const int64_t compensated_pts_ns = MasterClock::apply_sync_offset_ns(raw_pts_ns, offset_ms);
    const SmpteTimecode tc = clock_ ? clock_->pts_to_timecode(compensated_pts_ns) : SmpteTimecode{};

    TappedVideoFrame frame{};
    frame.camera_id = cam_id;
    frame.raw_master_pts_ns = raw_pts_ns;
    frame.sync_offset_ms = offset_ms;
    frame.master_pts_ns = compensated_pts_ns;
    frame.source_timestamp_ns = raw.source_timestamp_ns;
    frame.cfr_beat_index = clock_ ? clock_->frame_index_for_pts_ns(compensated_pts_ns) : 0;
    frame.is_duplicate = false;
    frame.timecode = tc;
    frame.color_metadata = normalize_color_metadata(
        raw.width,
        raw.height,
        raw.pixel_format,
        raw.color_space,
        raw.color_range,
        target_format_.load(std::memory_order_acquire));
    frame.payload.assign(raw.payload.begin(), raw.payload.end());

    VideoSink sink_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        frame.sequence = ++stats_.video_frames_captured;
        stats_.video_bytes_captured += frame.payload.size();
        stats_.last_video_metadata = frame.color_metadata;
        stats_.camera_id = cam_id;
        stats_.sync_offset_ms = offset_ms;
        sink_copy = video_sink_;
    }

    if (cfr_pacer_enabled_.load(std::memory_order_acquire)) {
        pacer_.submit_frame(frame);
        const auto pstats = pacer_.stats();
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.dropped_frames = pstats.dropped_frames;
        stats_.duplicated_frames = pstats.duplicated_frames;
        stats_.pacer_health = pstats.health;
        return frame;
    }

    if (sink_copy) {
        sink_copy(frame);
    }
    return frame;
}

std::optional<TappedVideoFrame> SourceTap::pace_beat(int64_t beat_index) {
    if (!enabled_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    const int32_t offset_ms = sync_offset_ms_.load(std::memory_order_acquire);
    auto paced = pacer_.sample_beat(beat_index, offset_ms);
    const auto pstats = pacer_.stats();

    VideoSink sink_copy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.dropped_frames = pstats.dropped_frames;
        stats_.duplicated_frames = pstats.duplicated_frames;
        stats_.pacer_health = pstats.health;
        sink_copy = video_sink_;
    }

    if (paced.has_value() && sink_copy) {
        sink_copy(*paced);
    }
    return paced;
}

std::optional<TappedAudioFrame> SourceTap::ingest_audio(const RawAudioFrame &raw) {
    if (!enabled_.load(std::memory_order_acquire)) {
        return std::nullopt;
    }

    const uint32_t cam_id = camera_id_.load(std::memory_order_acquire);
    const int32_t offset_ms = sync_offset_ms_.load(std::memory_order_acquire);
    const int64_t raw_pts_ns = clock_ ? clock_->now_ns() : raw.source_timestamp_ns;
    const int64_t compensated_pts_ns = MasterClock::apply_sync_offset_ns(raw_pts_ns, offset_ms);

    TappedAudioFrame frame{};
    frame.camera_id = cam_id;
    frame.raw_master_pts_ns = raw_pts_ns;
    frame.sync_offset_ms = offset_ms;
    frame.master_pts_ns = compensated_pts_ns;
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
        stats_.camera_id = cam_id;
        stats_.sync_offset_ms = offset_ms;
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
    pacer_.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    const uint32_t cam_id = camera_id_.load(std::memory_order_acquire);
    const int32_t offset_ms = sync_offset_ms_.load(std::memory_order_acquire);
    stats_ = {};
    stats_.camera_id = cam_id;
    stats_.sync_offset_ms = offset_ms;
}

} // namespace obs_pro_replay
