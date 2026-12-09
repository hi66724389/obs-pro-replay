#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "ingest/chunk-writer.hpp"
#include "ingest/encoder-profile.hpp"
#include "ingest/source-tap-obs.hpp"
#include "playback/channel-player.hpp"
#include "playback/replay-source.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/base.h>
#include <util/config-file.h>

#include <memory>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-pro-replay", "en-US")

namespace {

struct PluginState {
    obs_pro_replay::MasterClock master_clock;
    obs_pro_replay::ReplayEngine engine;
    obs_pro_replay::ChunkIndex chunk_index;
    obs_pro_replay::ChannelPlayer player_a;

    PluginState()
        : master_clock(obs_pro_replay::MasterClockConfig{
              .frame_rate = obs_pro_replay::FrameRate::fps_60(),
              .start_mode = obs_pro_replay::TimecodeStartMode::TimeOfDay,
          })
        , player_a(obs_pro_replay::kReplayOutputADisplayName, &chunk_index, &master_clock) {}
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

void on_frontend_event(enum obs_frontend_event event, void * /*private_data*/) {
    if (!g_plugin) {
        return;
    }
    if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING || event == OBS_FRONTEND_EVENT_PROFILE_CHANGED) {
        config_t *profile_cfg = obs_frontend_get_profile_config();
        const auto snap = snapshot_from_obs_profile(profile_cfg);
        const auto resolved = obs_pro_replay::EncoderProfileResolver::resolve_mode_a(snap);
        blog(LOG_INFO,
             "[obs-pro-replay] Resolved inherited OBS encoder profile: encoder=%s mode=%s rc=%s gop=%u bf=%u smart_gop=%s",
             resolved.obs_encoder_id.c_str(),
             resolved.obs_output_mode == obs_pro_replay::ObsOutputMode::Advanced ? "Advanced" : "Simple",
             resolved.rate_control.c_str(),
             resolved.keyint_frames,
             resolved.max_b_frames,
             resolved.smart_gop_protection_applied ? "ON" : "OFF");
    }
}

} // namespace

const char *obs_module_name(void) {
    return "OBS Pro Replay";
}

const char *obs_module_description(void) {
    return "Broadcast-grade multi-camera replay engine for OBS Studio (Phase 1 MVP)";
}

bool obs_module_load(void) {
    g_plugin = std::make_unique<PluginState>();
    g_plugin->engine.start_bus();

    obs_pro_replay::set_source_tap_clock(&g_plugin->master_clock);
    obs_pro_replay::set_replay_runtime_context(obs_pro_replay::ReplayRuntimeContext{
        .clock = &g_plugin->master_clock,
        .chunk_index = &g_plugin->chunk_index,
        .player_a = &g_plugin->player_a,
    });

    obs_pro_replay::register_replay_output_a_source();
    obs_pro_replay::register_replay_source_tap_filter();
    obs_frontend_add_event_callback(on_frontend_event, nullptr);

    blog(LOG_INFO, "[obs-pro-replay] Plugin loaded (registered '%s' input and '%s' filter)",
         obs_pro_replay::kReplayOutputADisplayName,
         obs_pro_replay::kReplaySourceTapDisplayName);
    return true;
}

void obs_module_unload(void) {
    obs_frontend_remove_event_callback(on_frontend_event, nullptr);
    obs_pro_replay::set_replay_runtime_context({});
    obs_pro_replay::set_source_tap_clock(nullptr);
    if (g_plugin) {
        g_plugin->engine.stop_bus();
        g_plugin.reset();
    }
    blog(LOG_INFO, "[obs-pro-replay] Plugin unloaded");
}
