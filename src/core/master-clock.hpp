#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace obs_pro_replay {

inline constexpr uint32_t kMinCameraCount = 1;
inline constexpr uint32_t kMaxCameraCount = 8;
inline constexpr uint32_t kDefaultCameraCount = 4;
inline constexpr int32_t kMinSyncOffsetMs = -500;
inline constexpr int32_t kMaxSyncOffsetMs = 500;

struct FrameRate {
    uint32_t num = 60;
    uint32_t den = 1;
    bool drop_frame = false;

    [[nodiscard]] constexpr double fps() const noexcept {
        return den == 0 ? 0.0 : static_cast<double>(num) / static_cast<double>(den);
    }

    [[nodiscard]] constexpr uint32_t nominal_fps() const noexcept {
        if (den == 0) {
            return 0;
        }
        return (num + den / 2) / den;
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return num > 0 && den > 0;
    }

    static constexpr FrameRate fps_25() noexcept { return {25, 1, false}; }
    static constexpr FrameRate fps_30() noexcept { return {30, 1, false}; }
    static constexpr FrameRate fps_50() noexcept { return {50, 1, false}; }
    static constexpr FrameRate fps_60() noexcept { return {60, 1, false}; }
    static constexpr FrameRate fps_29_97_df() noexcept { return {30000, 1001, true}; }
    static constexpr FrameRate fps_59_94_df() noexcept { return {60000, 1001, true}; }
};

enum class TimecodeStartMode {
    ZeroStart,
    TimeOfDay,
    Custom
};

struct SmpteTimecode {
    uint8_t hours = 0;
    uint8_t minutes = 0;
    uint8_t seconds = 0;
    uint8_t frames = 0;
    bool drop_frame = false;

    [[nodiscard]] bool operator==(const SmpteTimecode &other) const noexcept = default;
    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] static std::optional<SmpteTimecode> parse(std::string_view text);
};

struct CfrBeat {
    int64_t frame_index = 0;
    int64_t beat_pts_ns = 0;
    int64_t drift_ns = 0;
};

struct MasterClockConfig {
    FrameRate frame_rate = FrameRate::fps_60();
    TimecodeStartMode start_mode = TimecodeStartMode::ZeroStart;
    SmpteTimecode custom_start_tc{};
    std::string session_id;
};

/// High-precision monotonic reference clock with SMPTE ST 12M NDF/DF timecode
/// bidirectional conversion, CFR beat scheduling, and multi-camera sync offset helpers.
class MasterClock {
public:
    using MonotonicNowFn = std::function<int64_t()>;
    using WallClockSecondsFn = std::function<double()>;

    explicit MasterClock(
        MasterClockConfig config = {},
        MonotonicNowFn monotonic_now_fn = {},
        WallClockSecondsFn wall_clock_seconds_fn = {});

    [[nodiscard]] int64_t now_ns() const;
    [[nodiscard]] int64_t anchor_ns() const noexcept { return anchor_ns_; }
    [[nodiscard]] int64_t session_epoch_ms() const noexcept { return session_epoch_ms_; }
    [[nodiscard]] const std::string &session_id() const noexcept { return session_id_; }
    [[nodiscard]] const MasterClockConfig &config() const noexcept { return config_; }
    [[nodiscard]] const FrameRate &frame_rate() const noexcept { return config_.frame_rate; }
    [[nodiscard]] int64_t start_frame_offset() const noexcept { return start_frame_offset_; }

    /// Re-anchor clock using current monotonic time (and wall clock if TimeOfDay).
    void reset(const MasterClockConfig &config);

    /// Clamp camera sync offset into [-500 ms, +500 ms] and apply it to a Master PTS (ns).
    [[nodiscard]] static int32_t clamp_sync_offset_ms(int32_t offset_ms) noexcept;
    [[nodiscard]] static int64_t apply_sync_offset_ns(int64_t pts_ns, int32_t offset_ms) noexcept;

    /// Exact CFR frame duration in nanoseconds (rounded to nearest ns).
    [[nodiscard]] int64_t frame_duration_ns() const noexcept;

    /// Convert frame index (relative to anchor) <-> monotonic PTS in nanoseconds.
    [[nodiscard]] int64_t pts_ns_for_frame(int64_t frame_index) const noexcept;
    [[nodiscard]] int64_t frame_index_for_pts_ns(int64_t pts_ns) const noexcept;

    /// Compute the nearest or next CFR cadence beat for a given monotonic PTS.
    [[nodiscard]] CfrBeat nearest_cfr_beat(int64_t pts_ns) const noexcept;
    [[nodiscard]] CfrBeat next_cfr_beat(int64_t pts_ns) const noexcept;

    /// Bidirectional conversion between monotonic PTS (ns) and SMPTE timecode.
    [[nodiscard]] SmpteTimecode pts_to_timecode(int64_t pts_ns) const noexcept;
    [[nodiscard]] std::optional<int64_t> timecode_to_pts(const SmpteTimecode &tc) const noexcept;

    /// Static SMPTE ST 12M bidirectional frame number <-> timecode helpers.
    [[nodiscard]] static bool is_valid_timecode(const SmpteTimecode &tc, const FrameRate &rate) noexcept;
    [[nodiscard]] static int64_t frames_per_day(const FrameRate &rate) noexcept;
    [[nodiscard]] static std::optional<int64_t> timecode_to_frame_number(
        const SmpteTimecode &tc,
        const FrameRate &rate) noexcept;
    [[nodiscard]] static SmpteTimecode frame_number_to_timecode(
        int64_t frame_number,
        const FrameRate &rate) noexcept;

private:
    static int64_t default_monotonic_now_ns();
    static double default_wall_clock_seconds_since_midnight();
    static uint32_t drop_frame_count(const FrameRate &rate) noexcept;
    static int64_t mul_div_round(int64_t value, int64_t num, int64_t den) noexcept;

    MasterClockConfig config_{};
    MonotonicNowFn monotonic_now_fn_;
    WallClockSecondsFn wall_clock_seconds_fn_;
    int64_t anchor_ns_ = 0;
    int64_t start_frame_offset_ = 0;
    int64_t session_epoch_ms_ = 0;
    std::string session_id_;
};

} // namespace obs_pro_replay
