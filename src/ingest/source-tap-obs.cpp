#include "ingest/source-tap-obs.hpp"

#include <media-io/video-io.h>
#include <util/base.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <memory>
#include <string>

namespace obs_pro_replay {

namespace {

constexpr const char *kPropCameraId = "camera_id";
constexpr const char *kPropChannelTag = "channel_tag";
constexpr const char *kPropSyncOffsetMs = "sync_offset_ms";
constexpr const char *kPropTargetFormat = "target_format";
constexpr const char *kPropCfrPacer = "cfr_pacer_enabled";
constexpr const char *kPropTapEnabled = "tap_enabled";

const MasterClock *g_tap_clock = nullptr;
ReplayEngine *g_tap_engine = nullptr;

PixelFormat map_obs_video_format(video_format fmt) noexcept {
    switch (fmt) {
    case VIDEO_FORMAT_NV12:
        return PixelFormat::Nv12;
    case VIDEO_FORMAT_I420:
        return PixelFormat::I420;
    case VIDEO_FORMAT_I444:
        return PixelFormat::I444;
    case VIDEO_FORMAT_BGRA:
    case VIDEO_FORMAT_BGRX:
        return PixelFormat::Bgra;
    case VIDEO_FORMAT_RGBA:
        return PixelFormat::Rgba;
    case VIDEO_FORMAT_P010:
        return PixelFormat::P010;
    default:
        return PixelFormat::Unknown;
    }
}

ColorSpace map_obs_color_space(const struct obs_source_frame *frame) noexcept {
    if (frame == nullptr) {
        return ColorSpace::Unknown;
    }
    std::array<float, 16> matrix{};
    std::memcpy(matrix.data(), frame->color_matrix, sizeof(frame->color_matrix));
    return SourceTap::detect_color_space_from_matrix(
        matrix,
        map_obs_video_format(frame->format),
        frame->width,
        frame->height);
}

enum video_colorspace to_obs_colorspace(ColorSpace cs) noexcept {
    switch (cs) {
    case ColorSpace::Bt601:
        return VIDEO_CS_601;
    case ColorSpace::Bt2100Pq:
        return VIDEO_CS_2100_PQ;
    case ColorSpace::Bt2100Hlg:
        return VIDEO_CS_2100_HLG;
    case ColorSpace::Srgb:
        return VIDEO_CS_SRGB;
    case ColorSpace::Bt709:
    case ColorSpace::Unknown:
    default:
        return VIDEO_CS_709;
    }
}

enum video_format to_obs_video_format(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::P010:
        return VIDEO_FORMAT_P010;
    case PixelFormat::I420:
        return VIDEO_FORMAT_I420;
    case PixelFormat::I444:
        return VIDEO_FORMAT_I444;
    case PixelFormat::Bgra:
        return VIDEO_FORMAT_BGRA;
    case PixelFormat::Rgba:
        return VIDEO_FORMAT_RGBA;
    case PixelFormat::Nv12:
    case PixelFormat::Unknown:
    default:
        return VIDEO_FORMAT_NV12;
    }
}

struct SourceTapFilterData {
    obs_source_t *source = nullptr;
    uint32_t camera_id = 1;
    std::string channel_tag = "CAM1";
    int32_t sync_offset_ms = 0;
    NormalizedTargetFormat target_format = NormalizedTargetFormat::Nv12Limited;
    bool cfr_pacer_enabled = true;
    std::unique_ptr<SourceTap> tap;
};

const char *source_tap_get_name(void * /*unused*/) {
    return kReplaySourceTapDisplayName;
}

void source_tap_get_defaults(obs_data_t *settings) {
    obs_data_set_default_int(settings, kPropCameraId, 1);
    obs_data_set_default_string(settings, kPropChannelTag, "CAM1");
    obs_data_set_default_int(settings, kPropSyncOffsetMs, 0);
    obs_data_set_default_int(settings, kPropTargetFormat, 0);
    obs_data_set_default_bool(settings, kPropCfrPacer, true);
    obs_data_set_default_bool(settings, kPropTapEnabled, true);
}

obs_properties_t *source_tap_get_properties(void * /*data*/) {
    auto *props = obs_properties_create();
    obs_properties_add_int(props, kPropCameraId, "Camera Slot (1-8)", kMinCameraCount, kMaxCameraCount, 1);
    obs_properties_add_text(props, kPropChannelTag, "Camera / Ingest Tag", OBS_TEXT_DEFAULT);
    obs_properties_add_int_slider(
        props,
        kPropSyncOffsetMs,
        "Sync Offset (ms)",
        kMinSyncOffsetMs,
        kMaxSyncOffsetMs,
        1);

    auto *fmt_list = obs_properties_add_list(
        props,
        kPropTargetFormat,
        "Normalized Color Format",
        OBS_COMBO_TYPE_LIST,
        OBS_COMBO_FORMAT_INT);
    obs_property_list_add_int(fmt_list, "Rec.709 NV12 Limited (8-bit SDR)", 0);
    obs_property_list_add_int(fmt_list, "10-bit P010 Limited (HDR / 10-bit)", 1);

    obs_properties_add_bool(props, kPropCfrPacer, "Enable Forced CFR Pacer");
    obs_properties_add_bool(props, kPropTapEnabled, "Enable Replay Ingest Tap");
    return props;
}

void source_tap_update(void *data, obs_data_t *settings) {
    auto *ctx = static_cast<SourceTapFilterData *>(data);
    ctx->camera_id = static_cast<uint32_t>(
        std::clamp<long long>(obs_data_get_int(settings, kPropCameraId), kMinCameraCount, kMaxCameraCount));
    const char *tag = obs_data_get_string(settings, kPropChannelTag);
    ctx->channel_tag = (tag != nullptr && tag[0] != '\0') ? tag : std::format("CAM{}", ctx->camera_id);
    ctx->sync_offset_ms = MasterClock::clamp_sync_offset_ms(
        static_cast<int32_t>(obs_data_get_int(settings, kPropSyncOffsetMs)));
    ctx->target_format = (obs_data_get_int(settings, kPropTargetFormat) == 1)
                             ? NormalizedTargetFormat::P010Limited
                             : NormalizedTargetFormat::Nv12Limited;
    ctx->cfr_pacer_enabled = obs_data_get_bool(settings, kPropCfrPacer);
    const bool enabled = obs_data_get_bool(settings, kPropTapEnabled);

    if (!ctx->tap) {
        ctx->tap = std::make_unique<SourceTap>(ctx->channel_tag, g_tap_clock, ctx->camera_id);
    }
    ctx->tap->set_camera_id(ctx->camera_id);
    ctx->tap->set_sync_offset_ms(ctx->sync_offset_ms);
    ctx->tap->set_target_format(ctx->target_format);
    ctx->tap->set_cfr_pacer_enabled(ctx->cfr_pacer_enabled);
    ctx->tap->set_enabled(enabled);

    if (g_tap_engine != nullptr) {
        g_tap_engine->bind_camera(CameraBindingConfig{
            .camera_id = ctx->camera_id,
            .camera_name = ctx->channel_tag,
            .obs_source_name = ctx->source ? (obs_source_get_name(ctx->source) ? obs_source_get_name(ctx->source) : "") : "",
            .sync_offset_ms = ctx->sync_offset_ms,
            .enabled = enabled,
            .cfr_pacer_enabled = ctx->cfr_pacer_enabled,
            .target_format = ctx->target_format,
        });
    }
}

void *source_tap_create(obs_data_t *settings, obs_source_t *source) {
    auto *ctx = new SourceTapFilterData();
    ctx->source = source;
    source_tap_update(ctx, settings);
    blog(LOG_INFO, "[obs-pro-replay] Created '%s' filter (cam=%u tag=%s offset=%dms fmt=%s)",
         kReplaySourceTapDisplayName,
         ctx->camera_id,
         ctx->channel_tag.c_str(),
         ctx->sync_offset_ms,
         normalized_target_format_name(ctx->target_format));
    return ctx;
}

void source_tap_destroy(void *data) {
    auto *ctx = static_cast<SourceTapFilterData *>(data);
    blog(LOG_INFO, "[obs-pro-replay] Destroyed '%s' filter (cam=%u tag=%s)",
         kReplaySourceTapDisplayName, ctx->camera_id, ctx->channel_tag.c_str());
    delete ctx;
}

struct obs_source_frame *source_tap_filter_video(void *data, struct obs_source_frame *frame) {
    auto *ctx = static_cast<SourceTapFilterData *>(data);
    if (frame != nullptr && ctx->tap != nullptr) {
        RawVideoFrame raw{};
        raw.width = frame->width;
        raw.height = frame->height;
        raw.pixel_format = map_obs_video_format(frame->format);
        raw.color_space = map_obs_color_space(frame);
        raw.color_range = frame->full_range ? ColorRange::Full : ColorRange::Partial;
        raw.source_timestamp_ns = static_cast<int64_t>(frame->timestamp);
        ctx->tap->ingest_video(raw);
    }
    return frame;
}

struct obs_audio_data *source_tap_filter_audio(void *data, struct obs_audio_data *audio) {
    auto *ctx = static_cast<SourceTapFilterData *>(data);
    if (audio != nullptr && ctx->tap != nullptr) {
        RawAudioFrame raw{};
        raw.sample_rate = 48000;
        raw.channels = 2;
        raw.frames = audio->frames;
        raw.source_timestamp_ns = static_cast<int64_t>(audio->timestamp);
        ctx->tap->ingest_audio(raw);
    }
    return audio;
}

} // namespace

void set_source_tap_clock(const MasterClock *clock) {
    g_tap_clock = clock;
}

void set_source_tap_engine(ReplayEngine *engine) {
    g_tap_engine = engine;
}

void apply_color_metadata_to_obs_frame(
    const VideoColorMetadata &meta,
    struct obs_source_frame *dst_frame) noexcept {
    if (dst_frame == nullptr) {
        return;
    }
    const enum video_colorspace obs_cs = to_obs_colorspace(meta.normalized_color_space);
    const enum video_range_type obs_range =
        (meta.normalized_color_range == ColorRange::Full) ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
    const enum video_format obs_fmt = to_obs_video_format(meta.normalized_pixel_format);

    dst_frame->format = obs_fmt;
    dst_frame->full_range = (obs_range == VIDEO_RANGE_FULL);

    if (!video_format_get_parameters_for_format(
            obs_cs,
            obs_range,
            obs_fmt,
            dst_frame->color_matrix,
            dst_frame->color_range_min,
            dst_frame->color_range_max)) {
        std::memcpy(dst_frame->color_matrix, meta.color_matrix.data(), sizeof(dst_frame->color_matrix));
        std::memcpy(dst_frame->color_range_min, meta.color_range_min.data(), sizeof(dst_frame->color_range_min));
        std::memcpy(dst_frame->color_range_max, meta.color_range_max.data(), sizeof(dst_frame->color_range_max));
    }
}

void register_replay_source_tap_filter() {
    obs_source_info info{};
    info.id = kReplaySourceTapFilterId;
    info.type = OBS_SOURCE_TYPE_FILTER;
    info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO;
    info.get_name = source_tap_get_name;
    info.create = source_tap_create;
    info.destroy = source_tap_destroy;
    info.get_defaults = source_tap_get_defaults;
    info.get_properties = source_tap_get_properties;
    info.update = source_tap_update;
    info.filter_video = source_tap_filter_video;
    info.filter_audio = source_tap_filter_audio;

    obs_register_source(&info);
}

} // namespace obs_pro_replay
