#include "automation/stinger-director.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "ingest/encoder-profile.hpp"
#include "ingest/obs-encoder-pipeline.hpp"
#include "ingest/source-tap-obs.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"
#include "playback/lazy-decoder.hpp"
#include "playback/replay-source.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/base.h>
#include <util/config-file.h>

#include <array>
#include <cstring>
#include <format>
#include <memory>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-pro-replay", "en-US")

namespace {

struct TallyScanState {
    bool output_a_visible = false;
    bool output_b_visible = false;
    int depth = 0;
};

void scan_scene_for_replay_outputs(obs_scene_t *scene, TallyScanState &tally);

bool enum_scene_item_for_tally(obs_scene_t * /*scene*/, obs_sceneitem_t *item, void *param) {
    auto *tally = static_cast<TallyScanState *>(param);
    if (tally == nullptr || item == nullptr || !obs_sceneitem_visible(item)) {
        return true;
    }

    obs_source_t *src = obs_sceneitem_get_source(item);
    if (src == nullptr) {
        return true;
    }

    const char *id = obs_source_get_id(src);
    if (id != nullptr) {
        if (std::strcmp(id, obs_pro_replay::kReplayOutputASourceId) == 0) {
            tally->output_a_visible = true;
        } else if (std::strcmp(id, obs_pro_replay::kReplayOutputBSourceId) == 0) {
            tally->output_b_visible = true;
        }
    }

    if (tally->depth < 8) {
        if (obs_sceneitem_is_group(item)) {
            ++tally->depth;
            obs_sceneitem_group_enum_items(item, enum_scene_item_for_tally, tally);
            --tally->depth;
        } else if (obs_scene_t *nested = obs_scene_from_source(src); nested != nullptr) {
            ++tally->depth;
            scan_scene_for_replay_outputs(nested, *tally);
            --tally->depth;
        }
    }

    return !(tally->output_a_visible && tally->output_b_visible);
}

void scan_scene_for_replay_outputs(obs_scene_t *scene, TallyScanState &tally) {
    if (scene == nullptr) {
        return;
    }
    obs_scene_enum_items(scene, enum_scene_item_for_tally, &tally);
}

void trigger_obs_scene_and_transition(
    const std::string &transition_name,
    const std::string &target_scene_name) {
    if (!transition_name.empty()) {
        obs_frontend_source_list transitions{};
        obs_frontend_get_transitions(&transitions);
        for (size_t i = 0; i < transitions.sources.num; ++i) {
            obs_source_t *tr = transitions.sources.array[i];
            const char *name = tr ? obs_source_get_name(tr) : nullptr;
            if (name != nullptr && transition_name == name) {
                obs_frontend_set_current_transition(tr);
                break;
            }
        }
        obs_frontend_source_list_free(&transitions);
    }

    if (!target_scene_name.empty()) {
        obs_frontend_source_list scenes{};
        obs_frontend_get_scenes(&scenes);
        for (size_t i = 0; i < scenes.sources.num; ++i) {
            obs_source_t *sc = scenes.sources.array[i];
            const char *name = sc ? obs_source_get_name(sc) : nullptr;
            if (name != nullptr && target_scene_name == name) {
                obs_frontend_set_current_scene(sc);
                break;
            }
        }
        obs_frontend_source_list_free(&scenes);
    }
}

struct PluginState {
    obs_pro_replay::MasterClock master_clock;
    obs_pro_replay::SessionStore session_store;
    obs_pro_replay::ReplayEngine engine;
    std::array<obs_pro_replay::ChunkIndex, obs_pro_replay::kMaxCameraCount> camera_indices;
    obs_pro_replay::LazyDecoderManager decoder_manager;
    obs_pro_replay::ChannelPlayer player_a;
    obs_pro_replay::ChannelPlayer player_b;
    obs_pro_replay::DualChannelController dual_controller;
    obs_pro_replay::StingerDirector stinger_director;
    obs_pro_replay::AudioProcessor audio_processor;
    std::string active_session_id;

    PluginState()
        : master_clock(obs_pro_replay::MasterClockConfig{
              .frame_rate = obs_pro_replay::FrameRate::fps_60(),
              .start_mode = obs_pro_replay::TimecodeStartMode::TimeOfDay,
          })
        , decoder_manager(obs_pro_replay::LazyDecoderConfig{.max_hw_sessions = 2, .prefer_hardware = true})
        , player_a(obs_pro_replay::kReplayOutputADisplayName, &camera_indices[0], &master_clock, 1)
        , player_b(obs_pro_replay::kReplayOutputBDisplayName, &camera_indices[1], &master_clock, 2)
        , dual_controller(&player_a, &player_b, &decoder_manager)
        , active_session_id(master_clock.session_id()) {
        engine.bind_default_cameras(obs_pro_replay::kDefaultCameraCount);
        engine.attach_master_clock(&master_clock);
        engine.attach_channel_player(obs_pro_replay::ReplayChannel::A, &player_a);
        engine.attach_channel_player(obs_pro_replay::ReplayChannel::B, &player_b);

        for (uint32_t cam = 1; cam <= obs_pro_replay::kMaxCameraCount; ++cam) {
            dual_controller.attach_camera_index(cam, &camera_indices[cam - 1]);
            engine.attach_camera_index(cam, &camera_indices[cam - 1]);
            session_store.attach_chunk_index(cam, &camera_indices[cam - 1]);
        }
        dual_controller.sync_decoder_sessions();

        stinger_director.attach_channel_player(&player_a);
        obs_pro_replay::StingerCallbacks stinger_cbs{};
        stinger_cbs.trigger_obs_transition =
            [](const std::string &transition_name, const std::string &target_scene) {
                trigger_obs_scene_and_transition(transition_name, target_scene);
            };
        stinger_director.set_callbacks(std::move(stinger_cbs));

        engine.set_return_to_live_callback([](const std::string &target_live_scene) {
            trigger_obs_scene_and_transition({}, target_live_scene);
        });

        engine.set_command_handler(
            [this](const obs_pro_replay::EngineCommand &cmd, obs_pro_replay::EngineState current) {
                using namespace obs_pro_replay;
                switch (cmd.type) {
                case CommandType::Rollback: {
                    const auto *p = std::get_if<RollbackPayload>(&cmd.payload);
                    const double sec = p ? p->seconds : 5.0;
                    const auto res = dual_controller.rollback(ReplayChannel::A, sec, true, true);
                    return CommandResult{.ok = res.has_value(), .state = current, .message = "Rollback executed"};
                }
                case CommandType::FrameStep: {
                    const auto *p = std::get_if<FrameStepPayload>(&cmd.payload);
                    const int64_t delta = p ? p->delta : 1;
                    const auto res = dual_controller.step_frame(ReplayChannel::A, delta);
                    return CommandResult{.ok = res.has_value(), .state = current, .message = "FrameStep executed"};
                }
                case CommandType::SetSpeed: {
                    const auto *p = std::get_if<SetSpeedPayload>(&cmd.payload);
                    const double speed = p ? p->speed : 1.0;
                    const double applied = dual_controller.set_speed(ReplayChannel::A, speed);
                    audio_processor.update_playback(player_a.active_camera_id(), applied);
                    return CommandResult{.ok = true, .state = current, .message = "SetSpeed executed"};
                }
                case CommandType::Play: {
                    const bool ok = dual_controller.play(ReplayChannel::A);
                    return CommandResult{.ok = ok, .state = current, .message = "Play executed"};
                }
                case CommandType::Pause: {
                    dual_controller.pause(ReplayChannel::A);
                    return CommandResult{.ok = true, .state = current, .message = "Pause executed"};
                }
                case CommandType::SwitchAngle: {
                    const auto *p = std::get_if<SwitchAnglePayload>(&cmd.payload);
                    if (p == nullptr) {
                        return CommandResult{.ok = false, .state = current, .message = "Missing SwitchAnglePayload"};
                    }
                    const ReplayChannel ch = (p->channel_index == 1) ? ReplayChannel::B : ReplayChannel::A;
                    dual_controller.switch_angle(ch, p->camera_id);
                    if (ch == ReplayChannel::A) {
                        audio_processor.update_playback(p->camera_id, player_a.speed());
                    }
                    return CommandResult{
                        .ok = true,
                        .state = current,
                        .message = std::format("Switched {} to CAM{}", replay_channel_name(ch), p->camera_id),
                    };
                }
                case CommandType::SetLinkedMode: {
                    const auto *p = std::get_if<SetLinkedModePayload>(&cmd.payload);
                    dual_controller.set_linked_mode(p && p->linked);
                    return CommandResult{.ok = true, .state = current, .message = "SetLinkedMode executed"};
                }
                default:
                    return CommandResult{.ok = true, .state = current, .message = "Handled"};
                }
            });
    }
};

std::unique_ptr<PluginState> g_plugin;

obs_pro_replay::ObsProfileSnapshot snapshot_from_obs_profile(config_t *profile_cfg) {
    obs_pro_replay::ObsProfileSnapshot snap{};
    if (profile_cfg == nullptr) {
        return snap;
    }

    auto read_key = [&](const char *section, const char *key) {
        if (const char *val = config_get_string(profile_cfg, section, key); val != nullptr) {
            snap.ini_sections[section][key] = val;
        }
    };

    read_key("Output", "Mode");
    read_key("SimpleOutput", "RecQuality");
    read_key("SimpleOutput", "RecEncoder");
    read_key("SimpleOutput", "StreamEncoder");
    read_key("SimpleOutput", "VBitrate");
    read_key("SimpleOutput", "Preset");
    read_key("AdvOut", "RecEncoder");
    read_key("AdvOut", "Encoder");
    read_key("AdvOut", "RecRescale");
    read_key("AdvOut", "RecRescaleRes");
    return snap;
}

void refresh_program_tally() {
    if (!g_plugin) {
        return;
    }
    obs_source_t *program_src = obs_frontend_get_current_scene();
    if (program_src == nullptr) {
        g_plugin->engine.update_tally_state(false, false);
        return;
    }

    const char *scene_name = obs_source_get_name(program_src);
    TallyScanState tally{};
    if (obs_scene_t *scene = obs_scene_from_source(program_src); scene != nullptr) {
        scan_scene_for_replay_outputs(scene, tally);
    }

    g_plugin->engine.update_tally_state(
        tally.output_a_visible,
        tally.output_b_visible,
        scene_name ? std::string(scene_name) : std::string{});
    obs_source_release(program_src);
}

void on_frontend_event(enum obs_frontend_event event, void * /*private_data*/) {
    if (!g_plugin) {
        return;
    }
    if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING || event == OBS_FRONTEND_EVENT_PROFILE_CHANGED) {
        config_t *profile_cfg = obs_frontend_get_profile_config();
        const auto snap = snapshot_from_obs_profile(profile_cfg);
        const auto resolved = obs_pro_replay::EncoderProfileResolver::resolve_mode_a(snap);
        blog(LOG_INFO,
             "[obs-pro-replay] Resolved inherited OBS encoder profile: encoder=%s mode=%s rc=%s gop=%u bf=%u gpu=%u rescale=%ux%u smart_gop=%s",
             resolved.obs_encoder_id.c_str(),
             resolved.obs_output_mode == obs_pro_replay::ObsOutputMode::Advanced ? "Advanced" : "Simple",
             resolved.rate_control.c_str(),
             resolved.keyint_frames,
             resolved.max_b_frames,
             resolved.gpu_index,
             resolved.override_width,
             resolved.override_height,
             resolved.smart_gop_protection_applied ? "ON" : "OFF");
        refresh_program_tally();
    } else if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED ||
               event == OBS_FRONTEND_EVENT_TRANSITION_STOPPED ||
               event == OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED ||
               event == OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED) {
        refresh_program_tally();
    }
}

} // namespace

const char *obs_module_name(void) {
    return "OBS Pro Replay";
}

const char *obs_module_description(void) {
    return "Broadcast-grade multi-camera replay engine for OBS Studio (Phase 3 SQLite WAL, 20 Banks, Stinger & Audio Lock)";
}

bool obs_module_load(void) {
    g_plugin = std::make_unique<PluginState>();

    // Open persistent SQLite WAL session store in OBS module config directory when available.
    if (char *cfg_path = obs_module_config_path("sessions.sqlite3"); cfg_path != nullptr) {
        if (g_plugin->session_store.open(cfg_path)) {
            if (g_plugin->session_store.has_unclean_shutdown()) {
                blog(LOG_WARNING,
                     "[obs-pro-replay] Detected unclean shutdown from previous session; crash recovery is available");
            }
            g_plugin->session_store.begin_session(g_plugin->active_session_id, "OBS Live Session");
            g_plugin->engine.attach_session_store(&g_plugin->session_store, g_plugin->active_session_id);
        }
        bfree(cfg_path);
    }

    g_plugin->engine.start_bus();

    obs_pro_replay::set_source_tap_clock(&g_plugin->master_clock);
    obs_pro_replay::set_source_tap_engine(&g_plugin->engine);

    obs_pro_replay::ReplayRuntimeContext runtime_ctx{};
    runtime_ctx.clock = &g_plugin->master_clock;
    runtime_ctx.engine = &g_plugin->engine;
    runtime_ctx.chunk_index = &g_plugin->camera_indices[0];
    for (size_t i = 0; i < obs_pro_replay::kMaxCameraCount; ++i) {
        runtime_ctx.camera_indices[i] = &g_plugin->camera_indices[i];
    }
    runtime_ctx.player_a = &g_plugin->player_a;
    runtime_ctx.player_b = &g_plugin->player_b;
    runtime_ctx.dual_controller = &g_plugin->dual_controller;
    runtime_ctx.decoder_manager = &g_plugin->decoder_manager;
    runtime_ctx.session_store = &g_plugin->session_store;
    runtime_ctx.stinger_director = &g_plugin->stinger_director;
    runtime_ctx.audio_processor = &g_plugin->audio_processor;
    obs_pro_replay::set_replay_runtime_context(runtime_ctx);

    obs_pro_replay::register_replay_chunk_output();
    obs_pro_replay::register_replay_output_a_source();
    obs_pro_replay::register_replay_output_b_source();
    obs_pro_replay::register_replay_source_tap_filter();
    obs_frontend_add_event_callback(on_frontend_event, nullptr);

    blog(LOG_INFO, "[obs-pro-replay] Plugin loaded (registered '%s', '%s', '%s' filter, and '%s' output)",
         obs_pro_replay::kReplayOutputADisplayName,
         obs_pro_replay::kReplayOutputBDisplayName,
         obs_pro_replay::kReplaySourceTapDisplayName,
         obs_pro_replay::kReplayChunkOutputDisplayName);
    return true;
}

void obs_module_unload(void) {
    obs_frontend_remove_event_callback(on_frontend_event, nullptr);
    obs_pro_replay::set_replay_runtime_context({});
    obs_pro_replay::set_source_tap_engine(nullptr);
    obs_pro_replay::set_source_tap_clock(nullptr);
    if (g_plugin) {
        g_plugin->engine.stop_bus();
        if (g_plugin->session_store.is_open() && !g_plugin->active_session_id.empty()) {
            g_plugin->session_store.mark_clean_shutdown(g_plugin->active_session_id);
            g_plugin->session_store.close();
        }
        g_plugin.reset();
    }
    blog(LOG_INFO, "[obs-pro-replay] Plugin unloaded");
}
