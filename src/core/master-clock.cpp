#include "core/master-clock.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <format>
#include <stdexcept>

namespace obs_pro_replay {

namespace {

constexpr int64_t kNanosecondsPerSecond = 1'000'000'000LL;

int64_t floor_mod(int64_t a, int64_t b) noexcept {
    const int64_t r = a % b;
    return r < 0 ? r + b : r;
}

} // namespace

std::string SmpteTimecode::to_string() const {
    const char sep = drop_frame ? ';' : ':';
    return std::format("{:02d}:{:02d}:{:02d}{}{:02d}", hours, minutes, seconds, sep, frames);
}

std::optional<SmpteTimecode> SmpteTimecode::parse(std::string_view text) {
    if (text.size() != 11) {
        return std::nullopt;
    }
    if (text[2] != ':' || text[5] != ':' || (text[8] != ':' && text[8] != ';')) {
        return std::nullopt;
    }

    auto parse_two = [](std::string_view s) -> std::optional<uint8_t> {
        if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9') {
            return std::nullopt;
        }
        return static_cast<uint8_t>((s[0] - '0') * 10 + (s[1] - '0'));
    };

    const auto hh = parse_two(text.substr(0, 2));
    const auto mm = parse_two(text.substr(3, 2));
    const auto ss = parse_two(text.substr(6, 2));
    const auto ff = parse_two(text.substr(9, 2));
    if (!hh || !mm || !ss || !ff) {
        return std::nullopt;
    }

    SmpteTimecode tc{};
    tc.hours = *hh;
    tc.minutes = *mm;
    tc.seconds = *ss;
    tc.frames = *ff;
    tc.drop_frame = (text[8] == ';');
    return tc;
}

MasterClock::MasterClock(
    MasterClockConfig config,
    MonotonicNowFn monotonic_now_fn,
    WallClockSecondsFn wall_clock_seconds_fn)
    : monotonic_now_fn_(monotonic_now_fn ? std::move(monotonic_now_fn) : &default_monotonic_now_ns)
    , wall_clock_seconds_fn_(
          wall_clock_seconds_fn ? std::move(wall_clock_seconds_fn) : &default_wall_clock_seconds_since_midnight) {
    reset(config);
}

int64_t MasterClock::default_monotonic_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

double MasterClock::default_wall_clock_seconds_since_midnight() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t now_t = std::chrono::system_clock::to_time_t(now);
    std::tm local_tm{};
#if defined(_WIN32)
    localtime_s(&local_tm, &now_t);
#else
    localtime_r(&now_t, &local_tm);
#endif
    const auto secs_tp = std::chrono::system_clock::from_time_t(now_t);
    const auto subsec = std::chrono::duration<double>(now - secs_tp).count();
    return static_cast<double>(local_tm.tm_hour * 3600 + local_tm.tm_min * 60 + local_tm.tm_sec) + subsec;
}

uint32_t MasterClock::drop_frame_count(const FrameRate &rate) noexcept {
    if (!rate.drop_frame) {
        return 0;
    }
    const uint32_t nominal = rate.nominal_fps();
    if (nominal == 30) {
        return 2;
    }
    if (nominal == 60) {
        return 4;
    }
    return 0;
}

int64_t MasterClock::mul_div_round(int64_t value, int64_t num, int64_t den) noexcept {
    if (den == 0) {
        return 0;
    }
    const bool negative = (value < 0) ^ (num < 0) ^ (den < 0);
    const uint64_t uv = static_cast<uint64_t>(value < 0 ? -value : value);
    const uint64_t un = static_cast<uint64_t>(num < 0 ? -num : num);
    const uint64_t ud = static_cast<uint64_t>(den < 0 ? -den : den);

    // Split multiplication to prevent 64-bit overflow across long uptimes.
    const uint64_t q = uv / ud;
    const uint64_t r = uv % ud;

    const long double prod = static_cast<long double>(r) * static_cast<long double>(un);
    const uint64_t rem_div = static_cast<uint64_t>(std::llround(prod / static_cast<long double>(ud)));
    const uint64_t total = q * un + rem_div;

    return negative ? -static_cast<int64_t>(total) : static_cast<int64_t>(total);
}

void MasterClock::reset(const MasterClockConfig &config) {
    if (!config.frame_rate.valid()) {
        throw std::invalid_argument("MasterClock requires a valid positive FrameRate");
    }
    config_ = config;
    anchor_ns_ = monotonic_now_fn_();
    session_epoch_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    session_id_ = config_.session_id.empty()
                      ? std::format("replay-session-{}", session_epoch_ms_)
                      : config_.session_id;

    switch (config_.start_mode) {
    case TimecodeStartMode::ZeroStart:
        start_frame_offset_ = 0;
        break;
    case TimecodeStartMode::TimeOfDay: {
        const double tod_seconds = wall_clock_seconds_fn_();
        const int64_t raw_frames = static_cast<int64_t>(
            std::llround(tod_seconds * static_cast<double>(config_.frame_rate.num) /
                         static_cast<double>(config_.frame_rate.den)));
        const int64_t day_frames = frames_per_day(config_.frame_rate);
        start_frame_offset_ = day_frames > 0 ? floor_mod(raw_frames, day_frames) : raw_frames;
        break;
    }
    case TimecodeStartMode::Custom: {
        SmpteTimecode custom = config_.custom_start_tc;
        custom.drop_frame = config_.frame_rate.drop_frame;
        const auto maybe_frame = timecode_to_frame_number(custom, config_.frame_rate);
        if (!maybe_frame) {
            throw std::invalid_argument("Invalid custom start SMPTE timecode for configured frame rate");
        }
        start_frame_offset_ = *maybe_frame;
        break;
    }
    }
}

int64_t MasterClock::now_ns() const {
    return monotonic_now_fn_();
}

int32_t MasterClock::clamp_sync_offset_ms(int32_t offset_ms) noexcept {
    return std::clamp(offset_ms, kMinSyncOffsetMs, kMaxSyncOffsetMs);
}

int64_t MasterClock::apply_sync_offset_ns(int64_t pts_ns, int32_t offset_ms) noexcept {
    const int64_t clamped_ms = static_cast<int64_t>(clamp_sync_offset_ms(offset_ms));
    return pts_ns + clamped_ms * 1'000'000LL;
}

int64_t MasterClock::frame_duration_ns() const noexcept {
    return mul_div_round(
        static_cast<int64_t>(config_.frame_rate.den),
        kNanosecondsPerSecond,
        static_cast<int64_t>(config_.frame_rate.num));
}

int64_t MasterClock::pts_ns_for_frame(int64_t frame_index) const noexcept {
    const int64_t offset_ns = mul_div_round(
        frame_index,
        static_cast<int64_t>(config_.frame_rate.den) * kNanosecondsPerSecond,
        static_cast<int64_t>(config_.frame_rate.num));
    return anchor_ns_ + offset_ns;
}

int64_t MasterClock::frame_index_for_pts_ns(int64_t pts_ns) const noexcept {
    const int64_t delta_ns = pts_ns - anchor_ns_;
    return mul_div_round(
        delta_ns,
        static_cast<int64_t>(config_.frame_rate.num),
        static_cast<int64_t>(config_.frame_rate.den) * kNanosecondsPerSecond);
}

CfrBeat MasterClock::nearest_cfr_beat(int64_t pts_ns) const noexcept {
    const int64_t idx = frame_index_for_pts_ns(pts_ns);
    const int64_t beat_ns = pts_ns_for_frame(idx);
    return CfrBeat{
        .frame_index = idx,
        .beat_pts_ns = beat_ns,
        .drift_ns = pts_ns - beat_ns,
    };
}

CfrBeat MasterClock::next_cfr_beat(int64_t pts_ns) const noexcept {
    int64_t idx = frame_index_for_pts_ns(pts_ns);
    int64_t beat_ns = pts_ns_for_frame(idx);
    if (beat_ns <= pts_ns) {
        ++idx;
        beat_ns = pts_ns_for_frame(idx);
    }
    return CfrBeat{
        .frame_index = idx,
        .beat_pts_ns = beat_ns,
        .drift_ns = beat_ns - pts_ns,
    };
}

bool MasterClock::is_valid_timecode(const SmpteTimecode &tc, const FrameRate &rate) noexcept {
    if (!rate.valid()) {
        return false;
    }
    const uint32_t nominal = rate.nominal_fps();
    if (nominal == 0 || tc.hours >= 24 || tc.minutes >= 60 || tc.seconds >= 60 || tc.frames >= nominal) {
        return false;
    }
    const uint32_t drops = drop_frame_count(rate);
    if (drops > 0 && tc.drop_frame) {
        if ((tc.minutes % 10 != 0) && tc.seconds == 0 && tc.frames < drops) {
            return false;
        }
    }
    return true;
}

int64_t MasterClock::frames_per_day(const FrameRate &rate) noexcept {
    if (!rate.valid()) {
        return 0;
    }
    const int64_t nominal = static_cast<int64_t>(rate.nominal_fps());
    const int64_t drops = static_cast<int64_t>(drop_frame_count(rate));
    if (drops == 0) {
        return 24LL * 3600LL * nominal;
    }
    const int64_t frames_per_10min = 10LL * 60LL * nominal - 9LL * drops;
    return 24LL * 6LL * frames_per_10min;
}

std::optional<int64_t> MasterClock::timecode_to_frame_number(
    const SmpteTimecode &tc,
    const FrameRate &rate) noexcept {
    if (!is_valid_timecode(tc, rate)) {
        return std::nullopt;
    }

    const int64_t nominal = static_cast<int64_t>(rate.nominal_fps());
    const int64_t total_seconds =
        static_cast<int64_t>(tc.hours) * 3600LL +
        static_cast<int64_t>(tc.minutes) * 60LL +
        static_cast<int64_t>(tc.seconds);
    const int64_t raw_frames = total_seconds * nominal + static_cast<int64_t>(tc.frames);

    const int64_t drops = static_cast<int64_t>(drop_frame_count(rate));
    if (drops == 0) {
        return raw_frames;
    }

    const int64_t total_minutes = static_cast<int64_t>(tc.hours) * 60LL + static_cast<int64_t>(tc.minutes);
    const int64_t dropped = drops * (total_minutes - total_minutes / 10LL);
    return raw_frames - dropped;
}

SmpteTimecode MasterClock::frame_number_to_timecode(
    int64_t frame_number,
    const FrameRate &rate) noexcept {
    SmpteTimecode tc{};
    if (!rate.valid()) {
        return tc;
    }

    const int64_t nominal = static_cast<int64_t>(rate.nominal_fps());
    const int64_t day_frames = frames_per_day(rate);
    int64_t f = day_frames > 0 ? floor_mod(frame_number, day_frames) : frame_number;

    const int64_t drops = static_cast<int64_t>(drop_frame_count(rate));
    tc.drop_frame = (drops > 0);

    int64_t adjusted = f;
    if (drops > 0) {
        const int64_t frames_per_10min = 10LL * 60LL * nominal - 9LL * drops;
        const int64_t frames_per_min = 60LL * nominal - drops;
        const int64_t d = f / frames_per_10min;
        const int64_t m = f % frames_per_10min;
        int64_t added = 9LL * drops * d;
        if (m >= drops) {
            added += drops * ((m - drops) / frames_per_min);
        }
        adjusted = f + added;
    }

    tc.frames = static_cast<uint8_t>(adjusted % nominal);
    const int64_t total_seconds = adjusted / nominal;
    tc.seconds = static_cast<uint8_t>(total_seconds % 60LL);
    const int64_t total_minutes = total_seconds / 60LL;
    tc.minutes = static_cast<uint8_t>(total_minutes % 60LL);
    tc.hours = static_cast<uint8_t>((total_minutes / 60LL) % 24LL);
    return tc;
}

SmpteTimecode MasterClock::pts_to_timecode(int64_t pts_ns) const noexcept {
    const int64_t rel_frame = frame_index_for_pts_ns(pts_ns);
    return frame_number_to_timecode(start_frame_offset_ + rel_frame, config_.frame_rate);
}

std::optional<int64_t> MasterClock::timecode_to_pts(const SmpteTimecode &tc) const noexcept {
    SmpteTimecode normalized = tc;
    normalized.drop_frame = config_.frame_rate.drop_frame;
    const auto abs_frame = timecode_to_frame_number(normalized, config_.frame_rate);
    if (!abs_frame) {
        return std::nullopt;
    }
    const int64_t rel_frame = *abs_frame - start_frame_offset_;
    return pts_ns_for_frame(rel_frame);
}

} // namespace obs_pro_replay
