#include "playback/audio-processor.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <map>
#include <span>
#include <vector>

namespace obs_pro_replay {
namespace {

TEST(AudioProcessorTest, AudioLockToCamKeepsMainTrackContinuousAcrossAngleSwitches) {
    AudioProcessorConfig cfg{};
    cfg.mode = AudioMode::LockedCam;
    cfg.locked_camera_id = 1; // Audio Lock to CAM1 (main arena audio)
    cfg.mute_below_speed = true;
    cfg.mute_speed_threshold = 0.75;
    cfg.sample_rate = 48000;
    cfg.channels = 2;

    AudioProcessor proc(cfg);

    // Distinct constant DC amplitudes per camera so we can verify exact source routing in PCM output
    constexpr size_t kFrames = 256;
    const std::vector<float> cam1_pcm(kFrames * 2, 0.25f);
    const std::vector<float> cam2_pcm(kFrames * 2, 0.60f);
    const std::vector<float> cam3_pcm(kFrames * 2, -0.50f);
    const std::map<uint32_t, std::span<const float>> cams = {
        {1u, cam1_pcm},
        {2u, cam2_pcm},
        {3u, cam3_pcm},
    };
    std::vector<float> out(kFrames * 2, 0.0f);

    // Start on video CAM1, then switch video to CAM2, then CAM3 while locked to CAM1
    for (uint32_t video_cam : {1u, 2u, 3u}) {
        const auto routing = proc.update_playback(video_cam, 1.0);
        EXPECT_EQ(routing.mode, AudioMode::LockedCam);
        EXPECT_EQ(routing.active_video_camera_id, video_cam);
        EXPECT_EQ(routing.active_audio_camera_id, 1u);
        EXPECT_TRUE(routing.audio_continuity_preserved);
        EXPECT_EQ(routing.audio_camera_switch_count, 0u);

        const auto stats = proc.process_interleaved(cams, {}, out, kFrames);
        EXPECT_EQ(stats.active_audio_camera_id, 1u);
        EXPECT_FALSE(stats.muted_by_speed);
        // Every sample must continuously carry CAM1's 0.25f without drop or interruption
        for (float s : out) {
            EXPECT_NEAR(s, 0.25f, 1e-5f);
        }
    }

    // Unlock to FollowVideo -> switching video to CAM3 now routes CAM3 audio (-0.50f)
    proc.unlock_follow_video();
    const auto follow = proc.update_playback(3u, 1.0);
    EXPECT_EQ(follow.mode, AudioMode::FollowVideo);
    EXPECT_EQ(follow.active_audio_camera_id, 3u);
    EXPECT_EQ(follow.audio_camera_switch_count, 1u);

    const auto stats3 = proc.process_interleaved(cams, {}, out, kFrames);
    EXPECT_EQ(stats3.active_audio_camera_id, 3u);
    EXPECT_NEAR(out.back(), -0.50f, 1e-5f);
}

TEST(AudioProcessorTest, MuteBelowSpeedAndReverseSmoothFadeOutAndFadeIn) {
    AudioProcessorConfig cfg{};
    cfg.mode = AudioMode::FollowVideo;
    cfg.mute_below_speed = true;
    cfg.mute_speed_threshold = 0.75;
    cfg.fade_duration_ms = 10.0; // 480 frames @ 48 kHz
    cfg.sample_rate = 48000;
    cfg.channels = 2;

    AudioProcessor proc(cfg);

    // At 1.0x and exact 0.75x: NOT muted
    EXPECT_FALSE(proc.should_mute_for_speed(1.0));
    EXPECT_FALSE(proc.should_mute_for_speed(0.75));
    // Below 0.75x or reverse (< 0): MUTED
    EXPECT_TRUE(proc.should_mute_for_speed(0.74));
    EXPECT_TRUE(proc.should_mute_for_speed(0.50));
    EXPECT_TRUE(proc.should_mute_for_speed(0.25));
    EXPECT_TRUE(proc.should_mute_for_speed(-0.50));
    EXPECT_TRUE(proc.should_mute_for_speed(-1.0));

    constexpr size_t kHalfFadeFrames = 240; // 5ms = half of 10ms fade
    const std::vector<float> cam1_pcm(kHalfFadeFrames * 2, 0.8f);
    const std::map<uint32_t, std::span<const float>> cams = {{1u, cam1_pcm}};
    std::vector<float> out(kHalfFadeFrames * 2, 0.0f);

    // Drop speed to 0.5x (< 0.75x) -> triggers smooth fade-out
    const auto s_slow = proc.update_playback(1u, 0.5);
    EXPECT_TRUE(s_slow.muted_by_speed);
    EXPECT_FLOAT_EQ(s_slow.target_cam_gain, 0.0f);

    // First half of fade (5ms): gain smoothly decreases from 1.0 -> ~0.5 (monotonic, no hard pop)
    const auto block1 = proc.process_interleaved(cams, {}, out, kHalfFadeFrames);
    EXPECT_NEAR(block1.start_cam_gain, 1.0f, 1e-4f);
    EXPECT_NEAR(block1.end_cam_gain, 0.5f, 0.02f);
    EXPECT_GT(out.front(), out.back());

    // Second half of fade (5ms): reaches exact 0.0f silence
    const auto block2 = proc.process_interleaved(cams, {}, out, kHalfFadeFrames);
    EXPECT_FLOAT_EQ(block2.end_cam_gain, 0.0f);
    EXPECT_FLOAT_EQ(out.back(), 0.0f);

    // Subsequent block at reverse speed (-1.0x) stays completely silent
    proc.update_playback(1u, -1.0);
    const auto block_rev = proc.process_interleaved(cams, {}, out, kHalfFadeFrames);
    EXPECT_TRUE(block_rev.muted_by_speed);
    EXPECT_FLOAT_EQ(block_rev.peak_abs, 0.0f);

    // Return to 1.0x -> smoothly fades back in over 10ms (480 frames)
    proc.update_playback(1u, 1.0);
    std::vector<float> full_in(480 * 2, 0.8f);
    std::vector<float> full_out(480 * 2, 0.0f);
    const auto block_in = proc.process_interleaved({{1u, full_in}}, {}, full_out, 480);
    EXPECT_FALSE(block_in.muted_by_speed);
    EXPECT_NEAR(block_in.end_cam_gain, 1.0f, 1e-4f);
    EXPECT_NEAR(full_out.back(), 0.8f, 1e-4f);
}

TEST(AudioProcessorTest, BgmToggleMixesAndReplacesCleanlyEvenDuringSlowMoMute) {
    AudioProcessorConfig cfg{};
    cfg.mode = AudioMode::FollowVideo;
    cfg.mute_below_speed = true;
    cfg.mute_speed_threshold = 0.75;
    cfg.bgm_toggle = true;
    cfg.bgm_gain = 0.4f;
    cfg.program_gain = 1.0f;
    cfg.bgm_replaces_cam_audio = false;
    cfg.fade_duration_ms = 0.0; // instant step for deterministic mix math verification
    cfg.sample_rate = 48000;
    cfg.channels = 2;

    AudioProcessor proc(cfg);

    constexpr size_t kFrames = 64;
    const std::vector<float> cam1_pcm(kFrames * 2, 0.5f);
    const std::vector<float> bgm_pcm(kFrames * 2, 0.5f);
    std::vector<float> out(kFrames * 2, 0.0f);

    // At 1.0x with BGM mix: 0.5 * 1.0 + 0.5 * 0.4 = 0.70
    proc.update_playback(1u, 1.0);
    const auto mixed = proc.process_interleaved({{1u, cam1_pcm}}, bgm_pcm, out, kFrames);
    EXPECT_TRUE(mixed.bgm_active);
    EXPECT_NEAR(out.back(), 0.70f, 1e-5f);

    // At 0.5x slow-motion: cam audio mutes (0.0), BGM stays active (0.5 * 0.4 = 0.20)
    proc.update_playback(1u, 0.5);
    const auto slow_bgm = proc.process_interleaved({{1u, cam1_pcm}}, bgm_pcm, out, kFrames);
    EXPECT_TRUE(slow_bgm.muted_by_speed);
    EXPECT_TRUE(slow_bgm.bgm_active);
    EXPECT_NEAR(out.back(), 0.20f, 1e-5f);

    // At 1.0x with bgm_replaces_cam_audio = true: only BGM plays (0.20)
    proc.set_bgm_replaces_cam_audio(true);
    proc.update_playback(1u, 1.0);
    proc.process_interleaved({{1u, cam1_pcm}}, bgm_pcm, out, kFrames);
    EXPECT_NEAR(out.back(), 0.20f, 1e-5f);
}

} // namespace
} // namespace obs_pro_replay
