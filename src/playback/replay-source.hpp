#pragma once

#include "automation/stinger-director.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"
#include "playback/lazy-decoder.hpp"

#include <obs.h>

#include <array>

namespace obs_pro_replay {

inline constexpr const char *kReplayOutputASourceId = "obs_pro_replay_output_a";
inline constexpr const char *kReplayOutputADisplayName = "Replay Output A";

inline constexpr const char *kReplayOutputBSourceId = "obs_pro_replay_output_b";
inline constexpr const char *kReplayOutputBDisplayName = "Replay Output B";

/// Shared runtime services passed from plugin-main to Replay Output A & B source instances.
struct ReplayRuntimeContext {
    MasterClock *clock = nullptr;
    ReplayEngine *engine = nullptr;
    ChunkIndex *chunk_index = nullptr;
    std::array<ChunkIndex *, kMaxCameraCount> camera_indices{};
    ChannelPlayer *player_a = nullptr;
    ChannelPlayer *player_b = nullptr;
    DualChannelController *dual_controller = nullptr;
    LazyDecoderManager *decoder_manager = nullptr;
    SessionStore *session_store = nullptr;
    StingerDirector *stinger_director = nullptr;
    AudioProcessor *audio_processor = nullptr;
};

void set_replay_runtime_context(ReplayRuntimeContext ctx);

/// Register the "Replay Output A" OBS Input Source (OBS_SOURCE_TYPE_INPUT).
void register_replay_output_a_source();

/// Register the "Replay Output B" OBS Input Source (OBS_SOURCE_TYPE_INPUT).
void register_replay_output_b_source();

} // namespace obs_pro_replay
