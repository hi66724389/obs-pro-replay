#include "automation/clip-exporter.hpp"
#include "automation/stinger-director.hpp"
#include "control/api-server.hpp"
#include "core/master-clock.hpp"
#include "core/plugin-settings.hpp"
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
#include "ui/replay-dock.hpp"
#include "ui/settings-dialog.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/base.h>
#include <util/config-file.h>

#include <QPointer>
#include <QString>
#include <QWidget>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-pro-replay", "en-US")

namespace {

constexpr const char *kDockId = "obs_pro_replay_dock";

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

obs_pro_replay::SettingsDialogOptions collect_obs_dialog_options() {
    obs_pro_replay::SettingsDialogOptions opts{};

    struct SourceCollector {
        QStringList *video = nullptr;
        QStringList *audio = nullptr;
    } collector{&opts.available_video_sources, &opts.available_audio_sources};

    obs_enum_sources(
        [](void *param, obs_source_t *src) -> bool {
            auto *col = static_cast<SourceCollector *>(param);
            if (col == nullptr || src == nullptr) {
                return true;
            }
            const char *name = obs_source_get_name(src);
            if (name == nullptr || name[0] == '\0') {
                return true;
            }
            const uint32_t flags = obs_source_get_output_flags(src);
            const QString qname = QString::fromUtf8(name);
            if ((flags & OBS_SOURCE_VIDEO) != 0u) {
                col->video->append(qname);
            }
            if ((flags & OBS_SOURCE_AUDIO) != 0u) {
                col->audio->append(qname);
            }
            return true;
        },
        &collector);

    obs_frontend_source_list scenes{};
    obs_frontend_get_scenes(&scenes);
    for (size_t i = 0; i < scenes.sources.num; ++i) {
        if (obs_source_t *sc = scenes.sources.array[i]; sc != nullptr) {
            if (const char *name = obs_source_get_name(sc); name != nullptr) {
                opts.available_scenes.append(QString::fromUtf8(name));
            }
        }
    }
    obs_frontend_source_list_free(&scenes);

    obs_frontend_source_list transitions{};
    obs_frontend_get_transitions(&transitions);
    for (size_t i = 0; i < transitions.sources.num; ++i) {
        if (obs_source_t *tr = transitions.sources.array[i]; tr != nullptr) {
            if (const char *name = obs_source_get_name(tr); name != nullptr) {
                opts.available_transitions.append(QString::fromUtf8(name));
            }
        }
    }
    obs_frontend_source_list_free(&transitions);

    return opts;
}

struct PluginState {
    obs_pro_replay::PluginSettings settings = obs_pro_replay::PluginSettings::make_default();
    std::filesystem::path settings_path;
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
    obs_pro_replay::ClipExporter clip_exporter;
    obs_pro_replay::ApiServer api_server;
    QPointer<obs_pro_replay::ReplayDock> dock;
    bool dock_registered = false;
    bool had_unclean_shutdown = false;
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
        , clip_exporter(&master_clock)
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

    obs_pro_replay::ApiTelemetrySnapshot collect_telemetry() const {
        obs_pro_replay::ApiTelemetrySnapshot tele{};
        std::filesystem::path probe_path = settings.storage.buffer_directory.empty()
                                               ? std::filesystem::temp_directory_path()
                                               : std::filesystem::path(settings.storage.buffer_directory);
        std::error_code ec;
        const auto sp = std::filesystem::space(probe_path, ec);
        if (!ec && sp.capacity > 0) {
            constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
            tele.disk_free_gb = static_cast<double>(sp.available) / kGiB;
            tele.disk_total_gb = static_cast<double>(sp.capacity) / kGiB;
            const double bytes_per_sec =
                std::max(1.0, static_cast<double>(settings.storage.estimated_total_bitrate_mbps) * 125000.0);
            tele.estimated_remaining_minutes = (static_cast<double>(sp.available) / bytes_per_sec) / 60.0;
            if (tele.disk_free_gb < settings.storage.disk_reserve_threshold_gb) {
                tele.buffer_warning = true;
                tele.buffer_warning_message = std::format(
                    "Free disk space ({:.1f} GB) below threshold ({:.1f} GB)",
                    tele.disk_free_gb,
                    settings.storage.disk_reserve_threshold_gb);
            }
        }

        const double avg_frame_ms = static_cast<double>(obs_get_average_frame_time_ns()) / 1'000'000.0;
        const double budget_ms = 1000.0 / std::max(1.0, master_clock.frame_rate().fps());
        tele.gpu_load_percent = std::clamp((avg_frame_ms / budget_ms) * 100.0, 0.0, 100.0);

        for (const auto &cam : engine.cameras()) {
            obs_pro_replay::CameraDropTelemetry ct{};
            ct.camera_id = cam.camera_id;
            ct.health = cam.enabled ? obs_pro_replay::PacerHealth::Healthy : obs_pro_replay::PacerHealth::Idle;
            tele.camera_telemetry.push_back(ct);
        }
        return tele;
    }

    obs_pro_replay::CrashRecoveryResult run_crash_recovery() {
        auto res = session_store.recover_latest_dirty_session();
        if (res.ok && !res.session.session_id.empty()) {
            active_session_id = res.session.session_id;
            engine.attach_session_store(&session_store, active_session_id);
            auto ctx = api_server.context();
            ctx.session_id = active_session_id;
            api_server.set_context(std::move(ctx));
            had_unclean_shutdown = false;
            blog(LOG_INFO,
                 "[obs-pro-replay] Recovered session '%s' (%zu events, %zu chunks)",
                 res.session.session_id.c_str(),
                 res.events.size(),
                 res.chunks.size());
        }
        return res;
    }

    void apply_settings(const obs_pro_replay::PluginSettings &next, bool restart_api_server) {
        settings = next;
        for (const auto &cam : settings.cameras) {
            engine.bind_camera(cam);
        }
        stinger_director.set_config(settings.stinger);
        audio_processor.set_config(settings.audio);

        if (!settings_path.empty()) {
            std::string save_err;
            if (!settings.save_to_file(settings_path, &save_err)) {
                blog(LOG_WARNING, "[obs-pro-replay] Failed to save settings: %s", save_err.c_str());
            }
        }

        if (restart_api_server) {
            auto api_cfg = obs_pro_replay::ApiServerConfig::from_network_settings(settings.network);
            if (api_cfg.static_root.isEmpty()) {
                if (char *web_dir = obs_module_file("web-ui"); web_dir != nullptr) {
                    api_cfg.static_root = QString::fromUtf8(web_dir);
                    bfree(web_dir);
                }
            }
            QString err;
            if (api_server.start(api_cfg, &err)) {
                blog(LOG_INFO,
                     "[obs-pro-replay] Embedded API/Web server listening at %s (auth=%s)",
                     api_server.base_url().toUtf8().constData(),
                     api_cfg.requires_auth() ? "PIN" : "localhost");
                if (dock) {
                    dock->set_web_ui_url(api_server.base_url(), api_cfg.requires_auth());
                }
            } else {
                blog(LOG_WARNING, "[obs-pro-replay] Failed to start API server: %s", err.toUtf8().constData());
            }
        }
    }
};

std::unique_ptr<PluginState> g_plugin;

void open_settings_dialog() {
    if (!g_plugin) {
        return;
    }
    auto *parent = static_cast<QWidget *>(obs_frontend_get_main_window());
    const auto opts = collect_obs_dialog_options();
    obs_pro_replay::SettingsDialog dlg(g_plugin->settings, opts, parent);
    QObject::connect(
        &dlg,
        &obs_pro_replay::SettingsDialog::settingsApplied,
        [&](const obs_pro_replay::PluginSettings &updated) {
            if (g_plugin) {
                g_plugin->apply_settings(updated, /*restart_api_server=*/true);
            }
        });
    dlg.exec();
}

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

    g_plugin->api_server.broadcast_tally_changed(g_plugin->engine.tally_state());
}

void cleanup_frontend_ui() {
    if (!g_plugin) {
        return;
    }
    if (g_plugin->dock_registered) {
        obs_frontend_remove_dock(kDockId);
        g_plugin->dock_registered = false;
        g_plugin->dock.clear();
    }
    g_plugin->api_server.stop();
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
    } else if (event == OBS_FRONTEND_EVENT_EXIT) {
        cleanup_frontend_ui();
    }
}

} // namespace

const char *obs_module_name(void) {
    return "OBS Pro Replay";
}

const char *obs_module_description(void) {
    return "Broadcast-grade multi-camera replay engine for OBS Studio (Phase 4 Qt6 Dock, Settings, Embedded HTTP/WS API & Web UI)";
}

bool obs_module_load(void) {
    g_plugin = std::make_unique<PluginState>();

    // Load persisted plugin settings JSON
    if (char *settings_file = obs_module_config_path("settings.json"); settings_file != nullptr) {
        g_plugin->settings_path = std::filesystem::path(settings_file);
        g_plugin->settings = obs_pro_replay::PluginSettings::load_from_file(g_plugin->settings_path);
        bfree(settings_file);
    }

    // Open persistent SQLite WAL session store in OBS module config directory when available.
    if (char *cfg_path = obs_module_config_path("sessions.sqlite3"); cfg_path != nullptr) {
        if (g_plugin->session_store.open(cfg_path)) {
            g_plugin->had_unclean_shutdown = g_plugin->session_store.has_unclean_shutdown();
            if (g_plugin->had_unclean_shutdown) {
                blog(LOG_WARNING,
                     "[obs-pro-replay] Detected unclean shutdown from previous session; one-click crash recovery is available");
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

    // Wire embedded HTTP REST + WebSocket API server
    obs_pro_replay::ApiServerContext api_ctx{};
    api_ctx.clock = &g_plugin->master_clock;
    api_ctx.engine = &g_plugin->engine;
    api_ctx.session_store = &g_plugin->session_store;
    api_ctx.dual_controller = &g_plugin->dual_controller;
    api_ctx.player_a = &g_plugin->player_a;
    api_ctx.player_b = &g_plugin->player_b;
    api_ctx.stinger_director = &g_plugin->stinger_director;
    api_ctx.audio_processor = &g_plugin->audio_processor;
    api_ctx.clip_exporter = &g_plugin->clip_exporter;
    for (size_t i = 0; i < obs_pro_replay::kMaxCameraCount; ++i) {
        api_ctx.camera_indices[i] = &g_plugin->camera_indices[i];
    }
    api_ctx.session_id = g_plugin->active_session_id;
    api_ctx.telemetry_provider = []() {
        return g_plugin ? g_plugin->collect_telemetry() : obs_pro_replay::ApiTelemetrySnapshot{};
    };
    api_ctx.recovery_handler = []() {
        return g_plugin ? g_plugin->run_crash_recovery() : obs_pro_replay::CrashRecoveryResult{};
    };
    g_plugin->api_server.set_context(std::move(api_ctx));
    g_plugin->apply_settings(g_plugin->settings, /*restart_api_server=*/true);

    // Register OBS sources/filters/outputs
    obs_pro_replay::register_replay_chunk_output();
    obs_pro_replay::register_replay_output_a_source();
    obs_pro_replay::register_replay_output_b_source();
    obs_pro_replay::register_replay_source_tap_filter();

    // Register native Qt6 Dock widget via obs-frontend-api
    auto *dock_widget = new obs_pro_replay::ReplayDock();
    obs_pro_replay::ReplayDockContext dock_ctx{};
    dock_ctx.clock = &g_plugin->master_clock;
    dock_ctx.engine = &g_plugin->engine;
    dock_ctx.session_store = &g_plugin->session_store;
    dock_ctx.dual_controller = &g_plugin->dual_controller;
    dock_ctx.player_a = &g_plugin->player_a;
    dock_ctx.player_b = &g_plugin->player_b;
    dock_ctx.stinger_director = &g_plugin->stinger_director;
    dock_ctx.audio_processor = &g_plugin->audio_processor;
    dock_ctx.api_server = &g_plugin->api_server;
    dock_ctx.session_id = g_plugin->active_session_id;
    dock_ctx.telemetry_provider = []() {
        return g_plugin ? g_plugin->collect_telemetry() : obs_pro_replay::ApiTelemetrySnapshot{};
    };
    dock_ctx.recovery_handler = []() {
        return g_plugin ? g_plugin->run_crash_recovery() : obs_pro_replay::CrashRecoveryResult{};
    };
    dock_widget->set_context(std::move(dock_ctx));
    dock_widget->set_dirty_session_available(g_plugin->had_unclean_shutdown);
    if (g_plugin->api_server.is_running()) {
        dock_widget->set_web_ui_url(
            g_plugin->api_server.base_url(), g_plugin->api_server.config().requires_auth());
    }

    QObject::connect(dock_widget, &obs_pro_replay::ReplayDock::openSettingsRequested, []() {
        open_settings_dialog();
    });

    if (obs_frontend_add_dock_by_id(kDockId, "OBS Pro Replay", dock_widget)) {
        g_plugin->dock = dock_widget;
        g_plugin->dock_registered = true;
    } else {
        delete dock_widget;
        blog(LOG_WARNING, "[obs-pro-replay] obs_frontend_add_dock_by_id returned false");
    }

    obs_frontend_add_tools_menu_item(
        "OBS Pro Replay Settings...",
        [](void * /*private_data*/) { open_settings_dialog(); },
        nullptr);

    obs_frontend_add_event_callback(on_frontend_event, nullptr);

    blog(LOG_INFO,
         "[obs-pro-replay] Plugin loaded (registered '%s', '%s', '%s' filter, '%s' output, Qt6 Dock & API Server)",
         obs_pro_replay::kReplayOutputADisplayName,
         obs_pro_replay::kReplayOutputBDisplayName,
         obs_pro_replay::kReplaySourceTapDisplayName,
         obs_pro_replay::kReplayChunkOutputDisplayName);
    return true;
}

void obs_module_unload(void) {
    obs_frontend_remove_event_callback(on_frontend_event, nullptr);
    cleanup_frontend_ui();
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
