#pragma once

#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "ingest/source-tap.hpp"

#include <obs.h>

namespace obs_pro_replay {

inline constexpr const char *kReplaySourceTapFilterId = "obs_pro_replay_source_tap";
inline constexpr const char *kReplaySourceTapDisplayName = "Replay Source Tap";

void set_source_tap_clock(const MasterClock *clock);
void set_source_tap_engine(ReplayEngine *engine);

/// Populate an OBS obs_source_frame's color_matrix, full_range, color_range_min/max
/// from standardized VideoColorMetadata (Rec.709 NV12 Limited or 10-bit P010 Limited).
void apply_color_metadata_to_obs_frame(
    const VideoColorMetadata &meta,
    struct obs_source_frame *dst_frame) noexcept;

/// Register the "Replay Source Tap" OBS Filter (OBS_SOURCE_TYPE_FILTER).
void register_replay_source_tap_filter();

} // namespace obs_pro_replay
