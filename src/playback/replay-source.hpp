#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/channel-player.hpp"

#include <obs.h>

namespace obs_pro_replay {

inline constexpr const char *kReplayOutputASourceId = "obs_pro_replay_output_a";
inline constexpr const char *kReplayOutputADisplayName = "Replay Output A";

/// Shared runtime services passed from plugin-main to Replay Output A source instances.
struct ReplayRuntimeContext {
    MasterClock *clock = nullptr;
    ChunkIndex *chunk_index = nullptr;
    ChannelPlayer *player_a = nullptr;
};

void set_replay_runtime_context(ReplayRuntimeContext ctx);

/// Register the "Replay Output A" OBS Input Source (OBS_SOURCE_TYPE_INPUT).
void register_replay_output_a_source();

} // namespace obs_pro_replay
