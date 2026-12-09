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

} // namespace
} // namespace obs_pro_replay
