#include "core/master-clock.hpp"

#include <gtest/gtest.h>

namespace obs_pro_replay {
namespace {

TEST(MasterClockTest, NonDropFrameRoundTripAllBroadcastRates) {
    const FrameRate rates[] = {
        FrameRate::fps_25(),
        FrameRate::fps_30(),
        FrameRate::fps_50(),
        FrameRate::fps_60(),
    };

    for (const auto &rate : rates) {
        const int64_t samples[] = {0, 1, rate.nominal_fps() - 1, rate.nominal_fps(), 3600LL * rate.nominal_fps() + 17};
        for (int64_t f : samples) {
            const SmpteTimecode tc = MasterClock::frame_number_to_timecode(f, rate);
            EXPECT_FALSE(tc.drop_frame);
            const auto parsed = SmpteTimecode::parse(tc.to_string());
            ASSERT_TRUE(parsed.has_value());
            EXPECT_EQ(*parsed, tc);

            const auto back = MasterClock::timecode_to_frame_number(tc, rate);
            ASSERT_TRUE(back.has_value());
            EXPECT_EQ(*back, f);
        }
    }
}

TEST(MasterClockTest, DropFrame2997SkipsFrames0And1OnNonTenthMinutes) {
    const FrameRate rate = FrameRate::fps_29_97_df();

    // Last frame of minute 0 -> 00:00:59;29
    const auto f1799 = MasterClock::frame_number_to_timecode(1799, rate);
    EXPECT_EQ(f1799.to_string(), "00:00:59;29");

    // Next frame skips ;00 and ;01 -> 00:01:00;02
    const auto f1800 = MasterClock::frame_number_to_timecode(1800, rate);
    EXPECT_EQ(f1800.to_string(), "00:01:00;02");

    // Last frame of minute 9 -> 00:09:59;29
    const auto f17981 = MasterClock::frame_number_to_timecode(17981, rate);
    EXPECT_EQ(f17981.to_string(), "00:09:59;29");

    // Tenth minute does NOT drop frames -> 00:10:00;00
    const auto f17982 = MasterClock::frame_number_to_timecode(17982, rate);
    EXPECT_EQ(f17982.to_string(), "00:10:00;00");

    // Roundtrip check
    for (int64_t f : {0LL, 1799LL, 1800LL, 17981LL, 17982LL, 107892LL}) {
        const auto tc = MasterClock::frame_number_to_timecode(f, rate);
        const auto back = MasterClock::timecode_to_frame_number(tc, rate);
        ASSERT_TRUE(back.has_value());
        EXPECT_EQ(*back, f);
    }

    // Invalid dropped labels must be rejected
    const auto invalid0 = SmpteTimecode::parse("00:01:00;00");
    const auto invalid1 = SmpteTimecode::parse("00:01:00;01");
    ASSERT_TRUE(invalid0.has_value());
    ASSERT_TRUE(invalid1.has_value());
    EXPECT_FALSE(MasterClock::is_valid_timecode(*invalid0, rate));
    EXPECT_FALSE(MasterClock::is_valid_timecode(*invalid1, rate));
    EXPECT_FALSE(MasterClock::timecode_to_frame_number(*invalid0, rate).has_value());
}

TEST(MasterClockTest, DropFrame5994SkipsFrames0To3OnNonTenthMinutes) {
    const FrameRate rate = FrameRate::fps_59_94_df();

    EXPECT_EQ(MasterClock::frame_number_to_timecode(3599, rate).to_string(), "00:00:59;59");
    EXPECT_EQ(MasterClock::frame_number_to_timecode(3600, rate).to_string(), "00:01:00;04");
    EXPECT_EQ(MasterClock::frame_number_to_timecode(35963, rate).to_string(), "00:09:59;59");
    EXPECT_EQ(MasterClock::frame_number_to_timecode(35964, rate).to_string(), "00:10:00;00");

    for (int64_t f : {0LL, 3599LL, 3600LL, 35963LL, 35964LL, 215784LL}) {
        const auto tc = MasterClock::frame_number_to_timecode(f, rate);
        const auto back = MasterClock::timecode_to_frame_number(tc, rate);
        ASSERT_TRUE(back.has_value());
        EXPECT_EQ(*back, f);
    }

    const auto invalid3 = SmpteTimecode::parse("00:01:00;03");
    ASSERT_TRUE(invalid3.has_value());
    EXPECT_FALSE(MasterClock::is_valid_timecode(*invalid3, rate));
}

TEST(MasterClockTest, StartModesZeroTimeOfDayAndCustom) {
    int64_t fake_now = 10'000'000'000LL; // 10s monotonic base
    auto mono_fn = [&]() { return fake_now; };

    // 1. ZeroStart at 50fps
    MasterClock zero_clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        mono_fn);
    EXPECT_EQ(zero_clock.pts_to_timecode(fake_now).to_string(), "00:00:00:00");
    EXPECT_EQ(zero_clock.pts_to_timecode(fake_now + 1'000'000'000LL).to_string(), "00:00:01:00");

    // 2. TimeOfDay at 30fps (12:34:56.000)
    auto wall_fn = []() { return static_cast<double>(12 * 3600 + 34 * 60 + 56); };
    MasterClock tod_clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_30(), .start_mode = TimecodeStartMode::TimeOfDay},
        mono_fn,
        wall_fn);
    EXPECT_EQ(tod_clock.pts_to_timecode(fake_now).to_string(), "12:34:56:00");
    EXPECT_EQ(tod_clock.pts_to_timecode(fake_now + 2'000'000'000LL).to_string(), "12:34:58:00");

    // 3. Custom start timecode at 60fps
    const auto custom_tc = SmpteTimecode::parse("01:00:00:00");
    ASSERT_TRUE(custom_tc.has_value());
    MasterClock custom_clock(
        MasterClockConfig{
            .frame_rate = FrameRate::fps_60(),
            .start_mode = TimecodeStartMode::Custom,
            .custom_start_tc = *custom_tc,
        },
        mono_fn);
    EXPECT_EQ(custom_clock.pts_to_timecode(fake_now).to_string(), "01:00:00:00");

    const auto target_tc = SmpteTimecode::parse("01:00:02:30");
    ASSERT_TRUE(target_tc.has_value());
    const auto pts = custom_clock.timecode_to_pts(*target_tc);
    ASSERT_TRUE(pts.has_value());
    EXPECT_EQ(*pts, fake_now + 2'500'000'000LL);
}

TEST(MasterClockTest, CfrCadenceAndNextBeatCalculation) {
    constexpr int64_t anchor = 5'000'000'000LL;
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        [anchor]() { return anchor; });

    EXPECT_EQ(clock.frame_duration_ns(), 20'000'000LL); // 20ms at 50fps
    EXPECT_EQ(clock.pts_ns_for_frame(10), anchor + 200'000'000LL);

    // 3ms past frame 10 -> nearest beat is frame 10 with +3ms drift; next beat is frame 11 (+17ms ahead)
    const int64_t sample_pts = anchor + 203'000'000LL;
    const CfrBeat nearest = clock.nearest_cfr_beat(sample_pts);
    EXPECT_EQ(nearest.frame_index, 10);
    EXPECT_EQ(nearest.beat_pts_ns, anchor + 200'000'000LL);
    EXPECT_EQ(nearest.drift_ns, 3'000'000LL);

    const CfrBeat next = clock.next_cfr_beat(sample_pts);
    EXPECT_EQ(next.frame_index, 11);
    EXPECT_EQ(next.beat_pts_ns, anchor + 220'000'000LL);
    EXPECT_EQ(next.drift_ns, 17'000'000LL);
}

} // namespace
} // namespace obs_pro_replay
