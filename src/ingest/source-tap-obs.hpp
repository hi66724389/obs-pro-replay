#pragma once

#include "core/master-clock.hpp"
#include "ingest/source-tap.hpp"

#include <obs.h>

namespace obs_pro_replay {

inline constexpr const char *kReplaySourceTapFilterId = "obs_pro_replay_source_tap";
inline constexpr const char *kReplaySourceTapDisplayName = "Replay Source Tap";

void set_source_tap_clock(const MasterClock *clock);

/// Register the "Replay Source Tap" OBS Filter (OBS_SOURCE_TYPE_FILTER).
void register_replay_source_tap_filter();

} // namespace obs_pro_replay
