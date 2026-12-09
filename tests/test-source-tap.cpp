#include "ingest/source-tap.hpp"

#include <gtest/gtest.h>

#include <array>

namespace obs_pro_replay {
namespace {

TEST(SourceTapTest, NormalizesSdrAndPreservesHdrColorMetadata) {
    // Full-range sRGB BGRA capture -> normalized to BT.709 Partial, both conversions flagged
    const auto srgb_meta = SourceTap::normalize_color_metadata(
        1920, 1080, PixelFormat::Bgra, ColorSpace::Unknown, ColorRange::Unknown);
    EXPECT_EQ(srgb_meta.source_color_space, ColorSpace::Srgb);
    EXPECT_EQ(srgb_meta.source_color_range, ColorRange::Full);
    EXPECT_EQ(srgb_meta.normalized_color_space, ColorSpace::Bt709);
    EXPECT_EQ(srgb_meta.normalized_color_range, ColorRange::Partial);
    EXPECT_TRUE(srgb_meta.requires_color_conversion);
    EXPECT_TRUE(srgb_meta.requires_range_conversion);
    EXPECT_EQ(srgb_meta.matrix_tag, "bt709-partial-bgra");

    // Standard HD BT.709 Partial NV12 -> pass-through (no conversion)
    const auto hd_meta = SourceTap::normalize_color_metadata(
        1920, 1080, PixelFormat::Nv12, ColorSpace::Bt709, ColorRange::Partial);
    EXPECT_FALSE(hd_meta.requires_color_conversion);
    EXPECT_FALSE(hd_meta.requires_range_conversion);
    EXPECT_EQ(hd_meta.matrix_tag, "bt709-partial-nv12");

    // HDR BT.2100 PQ P010 -> preserves PQ color space
    const auto hdr_meta = SourceTap::normalize_color_metadata(
        3840, 2160, PixelFormat::P010, ColorSpace::Bt2100Pq, ColorRange::Partial);
    EXPECT_EQ(hdr_meta.normalized_color_space, ColorSpace::Bt2100Pq);
    EXPECT_FALSE(hdr_meta.requires_color_conversion);
}

TEST(SourceTapTest, CapturesVideoAndAudioWithMasterClockTimestamps) {
    int64_t fake_now = 1'000'000'000LL;
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_60(), .start_mode = TimecodeStartMode::ZeroStart},
        [&]() { return fake_now; });

    SourceTap tap("CAM1", &clock);
    int video_sink_hits = 0;
    int audio_sink_hits = 0;
    tap.set_video_sink([&](const TappedVideoFrame &) { ++video_sink_hits; });
    tap.set_audio_sink([&](const TappedAudioFrame &) { ++audio_sink_hits; });

    const std::array<uint8_t, 8> vbytes{1, 2, 3, 4, 5, 6, 7, 8};
    const std::array<uint8_t, 4> abytes{9, 10, 11, 12};

    fake_now = 2'000'000'000LL;
    const auto vframe = tap.ingest_video(RawVideoFrame{
        .width = 1920,
        .height = 1080,
        .pixel_format = PixelFormat::Nv12,
        .color_space = ColorSpace::Bt709,
        .color_range = ColorRange::Full,
        .source_timestamp_ns = 123456,
        .payload = vbytes,
    });
    ASSERT_TRUE(vframe.has_value());
    EXPECT_EQ(vframe->sequence, 1u);
    EXPECT_EQ(vframe->master_pts_ns, 2'000'000'000LL);
    EXPECT_EQ(vframe->timecode.to_string(), "00:00:01:00");
    EXPECT_TRUE(vframe->color_metadata.requires_range_conversion);

    const auto aframe = tap.ingest_audio(RawAudioFrame{
        .sample_rate = 48000,
        .channels = 2,
        .frames = 1024,
        .source_timestamp_ns = 123456,
        .payload = abytes,
    });
    ASSERT_TRUE(aframe.has_value());
    EXPECT_EQ(aframe->sequence, 1u);
    EXPECT_EQ(aframe->master_pts_ns, 2'000'000'000LL);

    // Disabled tap drops frames cleanly
    tap.set_enabled(false);
    EXPECT_FALSE(tap.ingest_video(RawVideoFrame{.width = 1920, .height = 1080}).has_value());

    const auto stats = tap.stats();
    EXPECT_EQ(stats.video_frames_captured, 1u);
    EXPECT_EQ(stats.audio_frames_captured, 1u);
    EXPECT_EQ(stats.video_bytes_captured, 8u);
    EXPECT_EQ(stats.audio_bytes_captured, 4u);
    EXPECT_EQ(video_sink_hits, 1);
    EXPECT_EQ(audio_sink_hits, 1);
}

TEST(SourceTapTest, MultiCamSyncOffsetClampingAndPtsCompensation) {
    int64_t fake_now = 10'000'000'000LL; // 10.0s
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        [&]() { return fake_now; });

    SourceTap cam1("CAM1", &clock, 1);
    SourceTap cam2("CAM2", &clock, 2);
    SourceTap cam3("CAM3", &clock, 3);

    // Clamping outside [-500, +500] ms
    EXPECT_EQ(cam1.set_sync_offset_ms(-900), -500);
    EXPECT_EQ(cam2.set_sync_offset_ms(120), 120);
    EXPECT_EQ(cam3.set_sync_offset_ms(750), 500);

    fake_now = 11'000'000'000LL; // +1.0s relative to anchor -> 00:00:01:00
    const auto f1 = cam1.ingest_video(RawVideoFrame{.width = 1920, .height = 1080});
    const auto f2 = cam2.ingest_video(RawVideoFrame{.width = 1920, .height = 1080});
    const auto f3 = cam3.ingest_video(RawVideoFrame{.width = 1920, .height = 1080});

    ASSERT_TRUE(f1.has_value());
    ASSERT_TRUE(f2.has_value());
    ASSERT_TRUE(f3.has_value());

    EXPECT_EQ(f1->camera_id, 1u);
    EXPECT_EQ(f1->sync_offset_ms, -500);
    EXPECT_EQ(f1->raw_master_pts_ns, 11'000'000'000LL);
    EXPECT_EQ(f1->master_pts_ns, 10'500'000'000LL);
    EXPECT_EQ(f1->timecode.to_string(), "00:00:00:25");

    EXPECT_EQ(f2->camera_id, 2u);
    EXPECT_EQ(f2->master_pts_ns, 11'120'000'000LL); // +120ms = +6 frames at 50fps
    EXPECT_EQ(f2->timecode.to_string(), "00:00:01:06");

    EXPECT_EQ(f3->camera_id, 3u);
    EXPECT_EQ(f3->master_pts_ns, 11'500'000'000LL);
    EXPECT_EQ(f3->timecode.to_string(), "00:00:01:25");

    // Audio frames also receive exact sync_offset_ms compensation
    const auto a2 = cam2.ingest_audio(RawAudioFrame{.sample_rate = 48000, .channels = 2, .frames = 960});
    ASSERT_TRUE(a2.has_value());
    EXPECT_EQ(a2->master_pts_ns, 11'120'000'000LL);
}

TEST(SourceTapTest, CfrPacerDropDupAndHealthTransitions) {
    constexpr int64_t kFrameDurNs = 20'000'000LL; // 50 fps
    int64_t fake_now = 0;
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        [&]() { return fake_now; });

    SourceTap tap("CAM4", &clock, 4);
    tap.set_cfr_pacer_enabled(true);
    tap.set_sync_offset_ms(40); // +2 frames at 50fps
    tap.pacer().set_config(CfrPacerConfig{
        .source_timeout_ns = kFrameDurNs,
        .degraded_consecutive_dups = 2,
        .stalled_consecutive_dups = 4,
    });

    std::vector<TappedVideoFrame> emitted;
    tap.set_video_sink([&](const TappedVideoFrame &f) { emitted.push_back(f); });

    // Before any frame arrives, pacer is Idle and emits nothing
    EXPECT_FALSE(tap.pace_beat(0).has_value());
    EXPECT_EQ(tap.pacer().stats().health, PacerHealth::Idle);

    // Two source frames arrive before beat 0 -> 1 dropped, latest kept
    const std::array<uint8_t, 2> p1{0x10, 0x11};
    const std::array<uint8_t, 2> p2{0x20, 0x21};
    fake_now = 5'000'000LL;
    ASSERT_TRUE(tap.ingest_video(RawVideoFrame{.width = 1920, .height = 1080, .payload = p1}).has_value());
    fake_now = 12'000'000LL;
    ASSERT_TRUE(tap.ingest_video(RawVideoFrame{.width = 1920, .height = 1080, .payload = p2}).has_value());

    const auto beat0 = tap.pace_beat(0);
    ASSERT_TRUE(beat0.has_value());
    EXPECT_FALSE(beat0->is_duplicate);
    EXPECT_EQ(beat0->payload[0], 0x20u);
    EXPECT_EQ(beat0->master_pts_ns, 40'000'000LL); // beat 0 (0ns) + 40ms offset
    EXPECT_EQ(tap.pacer().stats().dropped_frames, 1u);
    EXPECT_EQ(tap.pacer().stats().duplicated_frames, 0u);
    EXPECT_EQ(tap.pacer().stats().health, PacerHealth::Healthy);

    // Beats 1..4 arrive with NO fresh source frames -> duplicate previous frame & escalate health
    for (int64_t b = 1; b <= 4; ++b) {
        const auto dup = tap.pace_beat(b);
        ASSERT_TRUE(dup.has_value());
        EXPECT_TRUE(dup->is_duplicate);
        EXPECT_EQ(dup->payload[0], 0x20u);
        EXPECT_EQ(dup->master_pts_ns, b * kFrameDurNs + 40'000'000LL);
    }

    const auto stalled_stats = tap.pacer().stats();
    EXPECT_EQ(stalled_stats.duplicated_frames, 4u);
    EXPECT_EQ(stalled_stats.consecutive_dups, 4u);
    EXPECT_EQ(stalled_stats.health, PacerHealth::Stalled);

    // Fresh frame arrives on beat 5 -> recovers back to Healthy
    const std::array<uint8_t, 2> p3{0x30, 0x31};
    fake_now = 5 * kFrameDurNs;
    ASSERT_TRUE(tap.ingest_video(RawVideoFrame{.width = 1920, .height = 1080, .payload = p3}).has_value());
    const auto beat5 = tap.pace_beat(5);
    ASSERT_TRUE(beat5.has_value());
    EXPECT_FALSE(beat5->is_duplicate);
    EXPECT_EQ(beat5->payload[0], 0x30u);
    EXPECT_EQ(tap.pacer().stats().health, PacerHealth::Healthy);
    EXPECT_EQ(emitted.size(), 6u);
}

TEST(SourceTapTest, ColorMatrixDetectionAndOptionalP010TargetStandardization) {
    std::array<float, 16> mat709{};
    std::array<float, 3> rmin{};
    std::array<float, 3> rmax{};
    SourceTap::build_output_color_matrix(
        ColorSpace::Bt709, ColorRange::Partial, PixelFormat::Nv12, mat709, rmin, rmax);
    EXPECT_EQ(SourceTap::detect_color_space_from_matrix(mat709, PixelFormat::Nv12, 1920, 1080), ColorSpace::Bt709);

    std::array<float, 16> mat601{};
    SourceTap::build_output_color_matrix(
        ColorSpace::Bt601, ColorRange::Partial, PixelFormat::Nv12, mat601, rmin, rmax);
    EXPECT_EQ(SourceTap::detect_color_space_from_matrix(mat601, PixelFormat::Nv12, 1920, 1080), ColorSpace::Bt601);

    // Optional 10-bit P010 Limited normalization
    const auto p010_meta = SourceTap::normalize_color_metadata(
        1920, 1080, PixelFormat::Nv12, ColorSpace::Bt709, ColorRange::Full, NormalizedTargetFormat::P010Limited);
    EXPECT_EQ(p010_meta.normalized_pixel_format, PixelFormat::P010);
    EXPECT_EQ(p010_meta.normalized_color_range, ColorRange::Partial);
    EXPECT_TRUE(p010_meta.requires_pixel_format_conversion);
    EXPECT_TRUE(p010_meta.requires_range_conversion);
    EXPECT_EQ(p010_meta.normalized_format_tag, "bt709-partial-p010");
    EXPECT_NEAR(p010_meta.color_range_min[0], 64.0f / 1023.0f, 1e-4f);
    EXPECT_NEAR(p010_meta.color_range_max[0], 940.0f / 1023.0f, 1e-4f);
}

} // namespace
} // namespace obs_pro_replay
