#include "playback/replay-source.hpp"

#include "ingest/source-tap-obs.hpp"

#include <graphics/graphics.h>
#include <util/base.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>

namespace obs_pro_replay {

namespace {

constexpr const char *kPropWidth = "width";
constexpr const char *kPropHeight = "height";
constexpr const char *kPropCameraAngle = "camera_angle";
constexpr const char *kPropLinkedMode = "linked_mode";
constexpr const char *kPropFrameBlending = "enable_frame_blending";
constexpr const char *kPropSpeed = "playback_speed";
constexpr const char *kPropRollbackSec = "rollback_seconds";
constexpr const char *kPropBtnRollback = "btn_rollback";
constexpr const char *kPropBtnStepBack = "btn_step_back";
constexpr const char *kPropBtnStepFwd = "btn_step_fwd";
constexpr const char *kPropBtnPlayPause = "btn_play_pause";

// OBS HLSL effect shader for fractional slow-motion Frame Blending between adjacent decoded frames.
constexpr const char *kFrameBlendEffectSource = R"(
uniform float4x4 ViewProj;
uniform texture2d image_prev;
uniform texture2d image_next;
uniform float blend_weight;

sampler_state linear_clamp {
    Filter   = Linear;
    AddressU = Clamp;
    AddressV = Clamp;
};

struct VertData {
    float4 pos : POSITION;
    float2 uv  : TEXCOORD0;
};

VertData VSDefault(VertData v_in)
{
    VertData v_out;
    v_out.pos = mul(float4(v_in.pos.xyz, 1.0), ViewProj);
    v_out.uv  = v_in.uv;
    return v_out;
}

float4 PSFrameBlend(VertData v_in) : TARGET
{
    float4 c0 = image_prev.Sample(linear_clamp, v_in.uv);
    float4 c1 = image_next.Sample(linear_clamp, v_in.uv);
    return lerp(c0, c1, saturate(blend_weight));
}

technique Draw
{
    pass
    {
        vertex_shader = VSDefault(v_in);
        pixel_shader  = PSFrameBlend(v_in);
    }
}
)";

ReplayRuntimeContext g_runtime_ctx{};

struct ReplaySourceData {
    obs_source_t *source = nullptr;
    ReplayChannel channel = ReplayChannel::A;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t camera_angle = 1;
    bool linked_mode = false;
    bool enable_frame_blending = true;
    double playback_speed = 1.0;
    double rollback_seconds = 5.0;

    std::unique_ptr<ChannelPlayer> owned_player;
    ChannelPlayer *active_player = nullptr;

    // GPU textures & custom Frame Blending Shader (created/destroyed inside graphics context).
    gs_effect_t *blend_effect = nullptr;
    gs_eparam_t *param_prev = nullptr;
    gs_eparam_t *param_next = nullptr;
    gs_eparam_t *param_weight = nullptr;
    gs_texture_t *tex_prev = nullptr;
    gs_texture_t *tex_next = nullptr;
    uint32_t tex_width = 0;
    uint32_t tex_height = 0;
    uint64_t uploaded_prev_seq = 0;
    uint64_t uploaded_next_seq = 0;
    uint32_t uploaded_camera_id = 0;
};

ChannelPlayer *resolve_player(ReplaySourceData *ctx) {
    if (ctx->channel == ReplayChannel::B && g_runtime_ctx.player_b != nullptr) {
        return g_runtime_ctx.player_b;
    }
    if (ctx->channel == ReplayChannel::A && g_runtime_ctx.player_a != nullptr) {
        return g_runtime_ctx.player_a;
    }
    return ctx->owned_player.get();
}

const ChunkIndex *resolve_camera_index(uint32_t camera_id) {
    if (camera_id >= kMinCameraCount && camera_id <= kMaxCameraCount) {
        if (const ChunkIndex *idx = g_runtime_ctx.camera_indices[camera_id - 1]; idx != nullptr) {
            return idx;
        }
    }
    return g_runtime_ctx.chunk_index;
}

void ensure_blend_effect_loaded(ReplaySourceData *ctx) {
    if (ctx->blend_effect != nullptr) {
        return;
    }
    char *err = nullptr;
    ctx->blend_effect = gs_effect_create(kFrameBlendEffectSource, "obs_pro_replay_frame_blend.effect", &err);
    if (err != nullptr) {
        blog(LOG_WARNING, "[obs-pro-replay] Frame blend shader warning/error: %s", err);
        bfree(err);
    }
    if (ctx->blend_effect != nullptr) {
        ctx->param_prev = gs_effect_get_param_by_name(ctx->blend_effect, "image_prev");
        ctx->param_next = gs_effect_get_param_by_name(ctx->blend_effect, "image_next");
        ctx->param_weight = gs_effect_get_param_by_name(ctx->blend_effect, "blend_weight");
    }
}

void upload_texture_rgba(
    gs_texture_t **tex,
    uint32_t &cached_w,
    uint32_t &cached_h,
    const DecodedVideoFrame &frame) {
    if (frame.width == 0 || frame.height == 0 ||
        frame.rgba_pixels.size() < static_cast<size_t>(frame.width) * frame.height * 4u) {
        return;
    }

    if (*tex != nullptr && (cached_w != frame.width || cached_h != frame.height)) {
        gs_texture_destroy(*tex);
        *tex = nullptr;
    }

    if (*tex == nullptr) {
        const uint8_t *plane_ptr = frame.rgba_pixels.data();
        *tex = gs_texture_create(
            frame.width,
            frame.height,
            GS_RGBA,
            1,
            &plane_ptr,
            GS_DYNAMIC);
        cached_w = frame.width;
        cached_h = frame.height;
    } else {
        gs_texture_set_image(*tex, frame.rgba_pixels.data(), frame.width * 4u, false);
    }
}

const char *replay_source_a_get_name(void * /*unused*/) {
    return kReplayOutputADisplayName;
}

const char *replay_source_b_get_name(void * /*unused*/) {
    return kReplayOutputBDisplayName;
}

void replay_source_get_defaults_common(obs_data_t *settings, ReplayChannel channel) {
    obs_data_set_default_int(settings, kPropWidth, 1920);
    obs_data_set_default_int(settings, kPropHeight, 1080);
    obs_data_set_default_int(settings, kPropCameraAngle, channel == ReplayChannel::B ? 2 : 1);
    obs_data_set_default_bool(settings, kPropLinkedMode, false);
    obs_data_set_default_bool(settings, kPropFrameBlending, true);
    obs_data_set_default_double(settings, kPropSpeed, 1.0);
    obs_data_set_default_double(settings, kPropRollbackSec, 5.0);
}

void replay_source_a_get_defaults(obs_data_t *settings) {
    replay_source_get_defaults_common(settings, ReplayChannel::A);
}

void replay_source_b_get_defaults(obs_data_t *settings) {
    replay_source_get_defaults_common(settings, ReplayChannel::B);
}

void replay_source_update(void *data, obs_data_t *settings) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    ctx->width = static_cast<uint32_t>(std::max<long long>(16, obs_data_get_int(settings, kPropWidth)));
    ctx->height = static_cast<uint32_t>(std::max<long long>(16, obs_data_get_int(settings, kPropHeight)));
    const uint32_t new_angle = static_cast<uint32_t>(
        std::clamp<long long>(obs_data_get_int(settings, kPropCameraAngle), kMinCameraCount, kMaxCameraCount));
    ctx->linked_mode = obs_data_get_bool(settings, kPropLinkedMode);
    ctx->enable_frame_blending = obs_data_get_bool(settings, kPropFrameBlending);
    ctx->playback_speed = obs_data_get_double(settings, kPropSpeed);
    ctx->rollback_seconds = obs_data_get_double(settings, kPropRollbackSec);

    ctx->active_player = resolve_player(ctx);
    if (g_runtime_ctx.dual_controller != nullptr) {
        g_runtime_ctx.dual_controller->set_linked_mode(ctx->linked_mode);
        g_runtime_ctx.dual_controller->set_speed(ctx->channel, ctx->playback_speed);
        if (new_angle != ctx->camera_angle ||
            (ctx->active_player != nullptr && ctx->active_player->active_camera_id() != new_angle)) {
            g_runtime_ctx.dual_controller->switch_angle(ctx->channel, new_angle);
        }
    } else if (ctx->active_player != nullptr) {
        ctx->active_player->set_speed(ctx->playback_speed);
        if (new_angle != ctx->camera_angle) {
            ctx->active_player->switch_angle(new_angle);
        }
    }

    ctx->camera_angle = new_angle;
    if (ctx->active_player != nullptr) {
        ctx->active_player->set_frame_blending_enabled(ctx->enable_frame_blending);
    }
}

bool on_btn_rollback(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (g_runtime_ctx.dual_controller != nullptr) {
        g_runtime_ctx.dual_controller->rollback(ctx->channel, ctx->rollback_seconds, true, true);
    } else if (auto *player = resolve_player(ctx)) {
        player->rollback(ctx->rollback_seconds, true, true);
    }
    return false;
}

bool on_btn_step_back(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (g_runtime_ctx.dual_controller != nullptr) {
        g_runtime_ctx.dual_controller->step_frame(ctx->channel, -1);
    } else if (auto *player = resolve_player(ctx)) {
        player->step_frame(-1);
    }
    return false;
}

bool on_btn_step_fwd(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    if (g_runtime_ctx.dual_controller != nullptr) {
        g_runtime_ctx.dual_controller->step_frame(ctx->channel, +1);
    } else if (auto *player = resolve_player(ctx)) {
        player->step_frame(+1);
    }
    return false;
}

bool on_btn_play_pause(obs_properties_t * /*props*/, obs_property_t * /*prop*/, void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    auto *player = resolve_player(ctx);
    if (player == nullptr) {
        return false;
    }
    const bool playing = (player->state() == PlaybackState::Playing);
    if (g_runtime_ctx.dual_controller != nullptr) {
        if (playing) {
            g_runtime_ctx.dual_controller->pause(ctx->channel);
        } else {
            g_runtime_ctx.dual_controller->play(ctx->channel);
        }
    } else {
        if (playing) {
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

    auto *angle_list = obs_properties_add_list(
        props,
        kPropCameraAngle,
        "Camera Angle (1-8)",
        OBS_COMBO_TYPE_LIST,
        OBS_COMBO_FORMAT_INT);
    for (uint32_t cam = kMinCameraCount; cam <= kMaxCameraCount; ++cam) {
        const std::string label = std::format("CAM {}", cam);
        obs_property_list_add_int(angle_list, label.c_str(), static_cast<long long>(cam));
    }

    obs_properties_add_bool(props, kPropLinkedMode, "Link A|B Transport (Linked Mode)");
    obs_properties_add_bool(props, kPropFrameBlending, "Enable Slow-Mo Frame Blending Shader");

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

void *replay_source_create_common(obs_data_t *settings, obs_source_t *source, ReplayChannel channel) {
    auto *ctx = new ReplaySourceData();
    ctx->source = source;
    ctx->channel = channel;

    const bool has_shared =
        (channel == ReplayChannel::A && g_runtime_ctx.player_a != nullptr) ||
        (channel == ReplayChannel::B && g_runtime_ctx.player_b != nullptr);
    if (!has_shared) {
        ctx->owned_player = std::make_unique<ChannelPlayer>(
            replay_channel_name(channel),
            g_runtime_ctx.chunk_index,
            g_runtime_ctx.clock,
            channel == ReplayChannel::B ? 2u : 1u);
    }

    replay_source_update(ctx, settings);
    blog(LOG_INFO, "[obs-pro-replay] Created '%s' input source (%ux%u, cam=%u)",
         replay_channel_name(channel), ctx->width, ctx->height, ctx->camera_angle);
    return ctx;
}

void *replay_source_a_create(obs_data_t *settings, obs_source_t *source) {
    return replay_source_create_common(settings, source, ReplayChannel::A);
}

void *replay_source_b_create(obs_data_t *settings, obs_source_t *source) {
    return replay_source_create_common(settings, source, ReplayChannel::B);
}

void replay_source_destroy(void *data) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    obs_enter_graphics();
    if (ctx->tex_prev != nullptr) {
        gs_texture_destroy(ctx->tex_prev);
        ctx->tex_prev = nullptr;
    }
    if (ctx->tex_next != nullptr) {
        gs_texture_destroy(ctx->tex_next);
        ctx->tex_next = nullptr;
    }
    if (ctx->blend_effect != nullptr) {
        gs_effect_destroy(ctx->blend_effect);
        ctx->blend_effect = nullptr;
    }
    obs_leave_graphics();

    blog(LOG_INFO, "[obs-pro-replay] Destroyed '%s' input source", replay_channel_name(ctx->channel));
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
    const auto delta_ns = static_cast<int64_t>(std::llround(static_cast<double>(seconds) * 1'000'000'000.0));
    if (g_runtime_ctx.dual_controller != nullptr) {
        if (g_runtime_ctx.dual_controller->is_linked_mode()) {
            // In Linked Mode, Channel A drives the lockstep tick so both outputs don't double-advance.
            if (ctx->channel == ReplayChannel::A) {
                g_runtime_ctx.dual_controller->advance(ReplayChannel::A, delta_ns);
            }
        } else {
            g_runtime_ctx.dual_controller->advance(ctx->channel, delta_ns);
        }
    } else if (auto *player = resolve_player(ctx)) {
        player->advance(delta_ns);
    }
}

void render_fallback_slate(const ReplaySourceData *ctx, bool playing) {
    gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
    if (solid == nullptr) {
        return;
    }
    gs_eparam_t *color_param = gs_effect_get_param_by_name(solid, "color");
    gs_technique_t *tech = gs_effect_get_technique(solid, "Solid");
    if (color_param == nullptr || tech == nullptr) {
        return;
    }
    vec4 color{};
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

void replay_source_video_render(void *data, gs_effect_t * /*effect*/) {
    auto *ctx = static_cast<ReplaySourceData *>(data);
    const auto *player = resolve_player(ctx);
    if (player == nullptr) {
        render_fallback_slate(ctx, false);
        return;
    }

    const PlaybackSnapshot snap = player->snapshot();
    const bool playing = (snap.state == PlaybackState::Playing);

    // Lazy on-demand decode for the active channel's selected camera only.
    if (snap.has_frame && g_runtime_ctx.decoder_manager != nullptr) {
        const uint32_t cam_id = snap.active_camera_id;
        const ChunkIndex *cam_index = resolve_camera_index(cam_id);

        if (ctx->uploaded_camera_id != cam_id || ctx->uploaded_prev_seq != snap.current_frame_seq) {
            FrameIndexEntry cur_entry{};
            cur_entry.camera_id = cam_id;
            cur_entry.chunk_id = snap.current_chunk_id;
            cur_entry.frame_seq = snap.current_frame_seq;
            cur_entry.byte_offset = snap.current_byte_offset;
            cur_entry.byte_size = snap.current_byte_size;
            cur_entry.master_pts_ns = snap.current_pts_ns;
            cur_entry.timecode = snap.current_timecode;
            cur_entry.is_keyframe = snap.current_is_keyframe;

            const auto chunk_meta = cam_index ? cam_index->get_chunk(cur_entry.chunk_id) : std::nullopt;
            if (const auto decoded = g_runtime_ctx.decoder_manager->decode_frame(
                    cam_id, cur_entry, chunk_meta ? &(*chunk_meta) : nullptr)) {
                upload_texture_rgba(&ctx->tex_prev, ctx->tex_width, ctx->tex_height, *decoded);
                ctx->uploaded_prev_seq = snap.current_frame_seq;
                ctx->uploaded_camera_id = cam_id;
            }
        }

        if (snap.frame_blending_enabled && snap.next_frame.has_value() &&
            ctx->uploaded_next_seq != snap.next_frame->frame_seq) {
            const auto chunk_meta = cam_index ? cam_index->get_chunk(snap.next_frame->chunk_id) : std::nullopt;
            if (const auto decoded_next = g_runtime_ctx.decoder_manager->decode_frame(
                    cam_id, *snap.next_frame, chunk_meta ? &(*chunk_meta) : nullptr)) {
                uint32_t next_w = ctx->tex_width;
                uint32_t next_h = ctx->tex_height;
                upload_texture_rgba(&ctx->tex_next, next_w, next_h, *decoded_next);
                ctx->uploaded_next_seq = snap.next_frame->frame_seq;
            }
        }
    }

    if (ctx->tex_prev == nullptr) {
        render_fallback_slate(ctx, playing);
        return;
    }

    // Use custom Frame Blending Shader when enabled and a fractional slow-motion weight exists.
    if (snap.frame_blending_enabled && snap.blend_alpha > 0.001f && ctx->tex_next != nullptr) {
        ensure_blend_effect_loaded(ctx);
        if (ctx->blend_effect != nullptr && ctx->param_prev != nullptr &&
            ctx->param_next != nullptr && ctx->param_weight != nullptr) {
            gs_effect_set_texture(ctx->param_prev, ctx->tex_prev);
            gs_effect_set_texture(ctx->param_next, ctx->tex_next);
            gs_effect_set_float(ctx->param_weight, snap.blend_alpha);

            while (gs_effect_loop(ctx->blend_effect, "Draw")) {
                gs_draw_sprite(ctx->tex_prev, 0, ctx->width, ctx->height);
            }
            return;
        }
    }

    // Direct decoded frame draw via OBS default effect.
    gs_effect_t *def_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    if (def_effect == nullptr) {
        return;
    }
    gs_eparam_t *image_param = gs_effect_get_param_by_name(def_effect, "image");
    if (image_param != nullptr) {
        gs_effect_set_texture(image_param, ctx->tex_prev);
    }
    while (gs_effect_loop(def_effect, "Draw")) {
        gs_draw_sprite(ctx->tex_prev, 0, ctx->width, ctx->height);
    }
}

void register_replay_output_source_impl(
    const char *id,
    const char *(*get_name_fn)(void *),
    void *(*create_fn)(obs_data_t *, obs_source_t *),
    void (*get_defaults_fn)(obs_data_t *)) {
    obs_source_info info{};
    info.id = id;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
    info.get_name = get_name_fn;
    info.create = create_fn;
    info.destroy = replay_source_destroy;
    info.get_defaults = get_defaults_fn;
    info.get_properties = replay_source_get_properties;
    info.update = replay_source_update;
    info.get_width = replay_source_get_width;
    info.get_height = replay_source_get_height;
    info.video_tick = replay_source_video_tick;
    info.video_render = replay_source_video_render;

    obs_register_source(&info);
}

} // namespace

void set_replay_runtime_context(ReplayRuntimeContext ctx) {
    g_runtime_ctx = ctx;
}

void register_replay_output_a_source() {
    register_replay_output_source_impl(
        kReplayOutputASourceId,
        replay_source_a_get_name,
        replay_source_a_create,
        replay_source_a_get_defaults);
}

void register_replay_output_b_source() {
    register_replay_output_source_impl(
        kReplayOutputBSourceId,
        replay_source_b_get_name,
        replay_source_b_create,
        replay_source_b_get_defaults);
}

} // namespace obs_pro_replay
