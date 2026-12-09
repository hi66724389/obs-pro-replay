#include "playback/replay-source.hpp"

#include <graphics/graphics.h>
#include <util/base.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>

namespace obs_pro_replay {

namespace {

constexpr const char *kPropWidth = "width";
constexpr const char *kPropHeight = "height";
constexpr const char *kPropSpeed = "playback_speed";
constexpr const char *kPropRollbackSec = "rollback_seconds";
constexpr const char *kPropBtnRollback = "btn_rollback";
constexpr const char *kPropBtnStepBack = "btn_step_back";
constexpr const char *kPropBtnStepFwd = "btn_step_fwd";
constexpr const char *kPropBtnPlayPause = "btn_play_pause";

ReplayRuntimeContext g_runtime_ctx{};

struct ReplaySourceData {
    obs_source_t *source = nullptr;
    uint32_t width = 1920;
    uint32_t height = 1080;
    double playback_speed = 1.0;
    double rollback_seconds = 5.0;
    std::unique_ptr<ChannelPlayer> owned_player;
    ChannelPlayer *active_player = nullptr;
};

ChannelPlayer *resolve_player(ReplaySourceData *ctx) {
    if (g_runtime_ctx.player_a != nullptr) {
        return g_runtime_ctx.player_a;
    }
    return ctx->owned_player.get();
}

const char *replay_source_get_name(void * /*unused*/) {
    return kReplayOutputADisplayName;
}

void replay_source_get_defaults(obs_data_t *settings) {
    obs_data_set_default_int(settings, kPropWidth, 1920);
    obs_data_set_default_int(settings, kPropHeight, 1080);
    obs_data_set_default_double(settings, kPropSpeed, 1.0);
    obs_data_set_default_double(settings, kPropRollbackSec, 5.0);
}

void replay_source_update(void *data, obs_data_t *settings) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    ctx->width = static_cast<uint32_t>(std::max<long long>(16, obs_data_get_int(settings, kPropWidth)));
    ctx->height = static_cast<uint32_t>(std::max<long long>(16, obs_data_get_int(settings, kPropHeight)));
    ctx->playback_speed = obs_data_get_double(settings, kPropSpeed);
    ctx->rollback_seconds = obs_data_get_double(settings, kPropRollbackSec);

    ctx->active_player = resolve_player(ctx);
    if (ctx->active_player != nullptr) {
        ctx->active_player->set_speed(ctx->playback_speed);
    }
}

bool on_btn_rollback(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (auto *player = resolve_player(ctx)) {
        player->rollback(ctx->rollback_seconds, true, true);
    }
    return false;
}

bool on_btn_step_back(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (auto *player = resolve_player(ctx)) {
        player->step_frame(-1);
    }
    return false;
}

bool on_btn_step_fwd(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (auto *player = resolve_player(ctx)) {
        player->step_frame(+1);
    }
    return false;
}

bool on_btn_play_pause(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (auto *player = resolve_player(ctx)) {
        if (player->state() == PlaybackState::Playing) {
            player->pause();
        } else {
            player->play();
        }
    }
    return false;
}

obs_properties_t *replay_source_get_properties(void *data) {
    auto *props = obs_properties_create();
    obs_properties_add_int(props, kPropWidth, "Output Width", 16, 7680, 2);
    obs_properties_add_int(props, kPropHeight, "Output Height", 16, 4320, 2);
    obs_properties_add_float_slider(
        props,
        kPropSpeed,
        "Playback Speed (0.25x - 1.0x)",
        ChannelPlayer::kMinSpeed,
        ChannelPlayer::kMaxSpeed,
        0.05);
    obs_properties_add_float(props, kPropRollbackSec, "Rollback Duration (s)", 0.5, 300.0, 0.5);

    obs_properties_add_button2(props, kPropBtnRollback, "Rollback", on_btn_rollback, data);
    obs_properties_add_button2(props, kPropBtnPlayPause, "Play / Pause", on_btn_play_pause, data);
    obs_properties_add_button2(props, kPropBtnStepBack, "Frame Step -1", on_btn_step_back, data);
    obs_properties_add_button2(props, kPropBtnStepFwd, "Frame Step +1", on_btn_step_fwd, data);
    return props;
}

void *replay_source_create(obs_data_t *settings, obs_source_t *source) {
    auto *ctx = new ReplaySourceData();
    ctx->source = source;
    if (g_runtime_ctx.player_a == nullptr) {
        ctx->owned_player = std::make_unique<ChannelPlayer>(
            kReplayOutputADisplayName,
            g_runtime_ctx.chunk_index,
            g_runtime_ctx.clock);
    }
    replay_source_update(ctx, settings);
    blog(LOG_INFO, "[obs-pro-replay] Created '%s' input source (%ux%u)",
         kReplayOutputADisplayName, ctx->width, ctx->height);
    return ctx;
}

void replay_source_destroy(void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    blog(LOG_INFO, "[obs-pro-replay] Destroyed '%s' input source", kReplayOutputADisplayName);
    delete ctx;
}

uint32_t replay_source_get_width(void *data) {
    const auto *ctx = static_cast<const ReplaySourceData *>(data);
    return ctx->width;
}

uint32_t replay_source_get_height(void *data) {
    const auto *ctx = static_cast<const ReplaySourceData *>(data);
    return ctx->height;
}

void replay_source_video_tick(void *data, float seconds) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (seconds <= 0.0f) {
        return;
    }
    if (auto *player = resolve_player(ctx)) {
        const auto delta_ns = static_cast<int64_t>(std::llround(static_cast<double>(seconds) * 1'000'000'000.0));
        player->advance(delta_ns);
    }
}

void replay_source_video_render(void *data, gs_effect_t * /*effect*/) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
    if (solid == nullptr) {
        return;
    }

    gs_eparam_t *color_param = gs_effect_get_param_by_name(solid, "color");
    gs_technique_t *tech = gs_effect_get_technique(solid, "Solid");
    if (color_param == nullptr || tech == nullptr) {
        return;
    }

    // Phase 1 render skeleton: dark broadcast standby slate when stopped/paused,
    // subtle navy-blue live replay slate when playing (Phase 2 replaces with decoded NV12/D3D11 texture).
    vec4 color{};
    const auto *player = resolve_player(ctx);
    const bool playing = (player != nullptr && player->state() == PlaybackState::Playing);
    if (playing) {
        vec4_set(&color, 0.05f, 0.12f, 0.22f, 1.0f);
    } else {
        vec4_set(&color, 0.06f, 0.06f, 0.08f, 1.0f);
    }

    gs_effect_set_vec4(color_param, &color);
    gs_technique_begin(tech);
    gs_technique_begin_pass(tech, 0);
    gs_draw_sprite(nullptr, 0, ctx->width, ctx->height);
    gs_technique_end_pass(tech);
    gs_technique_end(tech);
}

} // namespace

void set_replay_runtime_context(ReplayRuntimeContext ctx) {
    g_runtime_ctx = ctx;
}

void register_replay_output_a_source() {
    obs_source_info info{};
    info.id = kReplayOutputASourceId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
    info.get_name = replay_source_get_name;
    info.create = replay_source_create;
    info.destroy = replay_source_destroy;
    info.get_defaults = replay_source_get_defaults;
    info.get_properties = replay_source_get_properties;
    info.update = replay_source_update;
    info.get_width = replay_source_get_width;
    info.get_height = replay_source_get_height;
    info.video_tick = replay_source_video_tick;
    info.video_render = replay_source_video_render;

    obs_register_source(&info);
}

} // namespace obs_pro_replay
