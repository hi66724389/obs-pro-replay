#include "ingest/source-tap-obs.hpp"

#include <util/base.h>

#include <memory>
#include <string>

namespace obs_pro_replay {

namespace {

constexpr const char *kPropChannelTag = "channel_tag";
constexpr const char *kPropTapEnabled = "tap_enabled";

const MasterClock *g_tap_clock = nullptr;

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
    if (frame->format == VIDEO_FORMAT_P010) {
        return ColorSpace::Bt2100Pq;
    }
    if (frame->height >= 720 || frame->width >= 1280) {
        return ColorSpace::Bt709;
    }
    return ColorSpace::Bt601;
}

struct SourceTapFilterData {
    obs_source_t *source = nullptr;
    std::string channel_tag = "CAM1";
    std::unique_ptr<SourceTap> tap;
};

const char *source_tap_get_name(void * /*unused*/) {
    return kReplaySourceTapDisplayName;
}

void source_tap_get_defaults(obs_data_t *settings) {
    obs_data_set_default_string(settings, kPropChannelTag, "CAM1");
    obs_data_set_default_bool(settings, kPropTapEnabled, true);
}

obs_properties_t *source_tap_get_properties(void * /*data*/) {
    auto *props = obs_properties_create();
    obs_properties_add_text(props, kPropChannelTag, "Camera / Ingest Tag", OBS_TEXT_DEFAULT);
    obs_properties_add_bool(props, kPropTapEnabled, "Enable Replay Ingest Tap");
    return props;
}

void source_tap_update(void *data, obs_data_t *settings) {
    auto *ctx = static_cast<SourceTapFilterData *>(data);
    const char *tag = obs_data_get_string(settings, kPropChannelTag);
    ctx->channel_tag = (tag != nullptr && tag[0] != '\0') ? tag : "CAM1";
    const bool enabled = obs_data_get_bool(settings, kPropTapEnabled);
    if (!ctx->tap) {
        ctx->tap = std::make_unique<SourceTap>(ctx->channel_tag, g_tap_clock);
    }
    ctx->tap->set_enabled(enabled);
}

void *source_tap_create(obs_data_t *settings, obs_source_t *source) {
    auto *ctx = new SourceTapFilterData();
    ctx->source = source;
    source_tap_update(ctx, settings);
    blog(LOG_INFO, "[obs-pro-replay] Created '%s' filter (tag=%s)",
         kReplaySourceTapDisplayName, ctx->channel_tag.c_str());
    return ctx;
}

void source_tap_destroy(void *data) {
    auto *ctx = static_cast<SourceTapFilterData *>(data);
    blog(LOG_INFO, "[obs-pro-replay] Destroyed '%s' filter (tag=%s)",
         kReplaySourceTapDisplayName, ctx->channel_tag.c_str());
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
        // Zero-copy metadata pass in Phase 1 (encoded bitstream ingest wired in Phase 2).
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
