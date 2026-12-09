#include "playback/channel-player.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <vector>

namespace obs_pro_replay {
namespace {

class ChannelPlayerFixture : public ::testing::Test {
protected:
    static constexpr int64_t kFrameDurNs = 20'000'000LL; // 50 fps -> 20ms per frame

    ChannelPlayerFixture()
        : clock_(
              MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
              []() { return 0LL; })
        , writer_(
              ChunkWriterConfig{
                  .chunk_duration_sec = 2.0,
                  .max_ring_chunks = 10,
                  .write_to_disk = false,
              },
              &index_)
        , player_("Replay Output A", &index_, &clock_) {
        // Populate 5 seconds (250 frames) at 50 fps, keyframes every 15 frames
        const std::vector<uint8_t> payload(64, 0x11);
        for (int i = 0; i < 250; ++i) {
            const int64_t pts = i * kFrameDurNs;
            writer_.write_packet(EncodedPacket{
                .master_pts_ns = pts,
                .timecode = clock_.pts_to_timecode(pts),
                .is_keyframe = (i % 15 == 0),
                .data = payload,
            });
        }
    }

    MasterClock clock_;
    ChunkIndex index_;
    ChunkWriter writer_;
    ChannelPlayer player_;
};

TEST_F(ChannelPlayerFixture, RollbackAndBoundaryClamping) {
    // Live edge is frame 249 (4.98s). Rollback 2.0s -> 2.98s (frame 149)
    const auto rb = player_.rollback(2.0, /*from_live_edge=*/true, /*auto_play=*/true);
    ASSERT_TRUE(rb.has_value());
    EXPECT_EQ(player_.state(), PlaybackState::Playing);
    EXPECT_EQ(rb->master_pts_ns, 149 * kFrameDurNs);

    // Preceding keyframe for frame 149 (15-frame GOP) is frame 135
    const auto snap = player_.snapshot();
    ASSERT_TRUE(snap.decode_start_keyframe.has_value());
    EXPECT_EQ(snap.decode_start_keyframe->master_pts_ns, 135 * kFrameDurNs);

    // Rollback beyond buffer length (e.g. 30s) clamps cleanly to frame 0
    const auto clamped = player_.rollback(30.0, true, false);
    ASSERT_TRUE(clamped.has_value());
    EXPECT_EQ(player_.state(), PlaybackState::Paused);
    EXPECT_EQ(clamped->master_pts_ns, 0LL);
    EXPECT_TRUE(player_.snapshot().at_start_boundary);
}

TEST_F(ChannelPlayerFixture, FrameStepPlusMinusOneAndAutoPause) {
    ASSERT_TRUE(player_.rollback(1.0, true, /*auto_play=*/true).has_value());
    EXPECT_EQ(player_.state(), PlaybackState::Playing);

    const uint64_t start_seq = player_.snapshot().current_frame_seq;

    // Step +1 pauses playback and advances exactly 1 frame
    const auto fwd = player_.step_frame(+1);
    ASSERT_TRUE(fwd.has_value());
    EXPECT_EQ(player_.state(), PlaybackState::Paused);
    EXPECT_EQ(fwd->frame_seq, start_seq + 1);

    // Step -1 returns to start_seq
    const auto back = player_.step_frame(-1);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(back->frame_seq, start_seq);

    // Step at start boundary clamps
    ASSERT_TRUE(player_.seek_to_pts(0).has_value());
    const auto at_start = player_.step_frame(-1);
    ASSERT_TRUE(at_start.has_value());
    EXPECT_EQ(at_start->frame_seq, 1u);
    EXPECT_TRUE(player_.snapshot().at_start_boundary);
}

TEST_F(ChannelPlayerFixture, SlowMotionSpeedControlAndFractionalAdvancement) {
    // Speed clamping to [0.25, 1.0]
    EXPECT_DOUBLE_EQ(player_.set_speed(0.10), 0.25);
    EXPECT_DOUBLE_EQ(player_.set_speed(2.50), 1.0);
    EXPECT_DOUBLE_EQ(player_.set_speed(0.25), 0.25);

    // Start at frame 0 playing at 0.25x
    ASSERT_TRUE(player_.seek_to_pts(0).has_value());
    ASSERT_TRUE(player_.play());

    // Advance 4 wall frames (80ms) at 0.25x -> 20ms media time = exactly +1 media frame!
    for (int tick = 0; tick < 3; ++tick) {
        const auto cur = player_.advance(kFrameDurNs);
        ASSERT_TRUE(cur.has_value());
        EXPECT_EQ(cur->master_pts_ns, 0LL); // Still holding frame 0 while < 1 full media frame
    }
    const auto fourth = player_.advance(kFrameDurNs);
    ASSERT_TRUE(fourth.has_value());
    EXPECT_EQ(fourth->master_pts_ns, 1 * kFrameDurNs);

    // Switch to 0.5x and advance 1.0s wall time -> +0.5s media time (+25 frames -> frame 26)
    EXPECT_DOUBLE_EQ(player_.set_speed(0.5), 0.5);
    const auto after_half_x = player_.advance(1'000'000'000LL);
    ASSERT_TRUE(after_half_x.has_value());
    EXPECT_EQ(after_half_x->master_pts_ns, 26 * kFrameDurNs);

    // Pausing prevents further advancement
    player_.pause();
    EXPECT_EQ(player_.state(), PlaybackState::Paused);
    const auto paused_frame = player_.advance(500'000'000LL);
    ASSERT_TRUE(paused_frame.has_value());
    EXPECT_EQ(paused_frame->master_pts_ns, 26 * kFrameDurNs);

    // Playing at 1.0x past the end clamps cleanly to live edge (frame 249)
    EXPECT_DOUBLE_EQ(player_.set_speed(1.0), 1.0);
    ASSERT_TRUE(player_.play());
    const auto end_frame = player_.advance(10'000'000'000LL);
    ASSERT_TRUE(end_frame.has_value());
    EXPECT_EQ(end_frame->master_pts_ns, 249 * kFrameDurNs);
    EXPECT_TRUE(player_.snapshot().at_end_boundary);
}

TEST(DualChannelPlayerTest, IndependentVsLinkedModeAndSamePtsSwitchAngle) {
    constexpr int64_t kFrameDurNs = 20'000'000LL; // 50 fps -> 20ms/frame
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    // Create 4 synchronized camera indexes (CAM1..CAM4), with slight sub-frame phase jitter (+4ms on CAM3)
    std::array<ChunkIndex, 4> cam_indices;
    const std::vector<uint8_t> payload(32, 0x22);
    for (uint32_t cam = 1; cam <= 4; ++cam) {
        ChunkWriter writer(
            ChunkWriterConfig{
                .camera_id = cam,
                .chunk_duration_sec = 2.0,
                .max_ring_chunks = 10,
                .write_to_disk = false,
            },
            &cam_indices[cam - 1]);
        const int64_t jitter_ns = (cam == 3) ? 4'000'000LL : 0LL; // +4ms (< 0.5 frame)
        for (int i = 0; i < 150; ++i) {
            const int64_t pts = i * kFrameDurNs + jitter_ns;
            writer.write_packet(EncodedPacket{
                .master_pts_ns = pts,
                .timecode = clock.pts_to_timecode(pts),
                .is_keyframe = (i % 15 == 0),
                .data = payload,
            });
        }
    }

    LazyDecoderManager decoder(LazyDecoderConfig{
        .max_hw_sessions = 2,
        .prefer_hardware = true,
        .hw_init_probe = [](DecoderBackend b, uint32_t) { return b == DecoderBackend::D3D11VA; },
    });

    ChannelPlayer player_a("Replay Output A", &cam_indices[0], &clock, 1);
    ChannelPlayer player_b("Replay Output B", &cam_indices[1], &clock, 2);
    DualChannelController dual(&player_a, &player_b, &decoder);
    for (uint32_t cam = 1; cam <= 4; ++cam) {
        dual.attach_camera_index(cam, &cam_indices[cam - 1]);
    }

    // 1. Independent Mode: A and B run at different PTS, speeds, and states
    EXPECT_FALSE(dual.is_linked_mode());
    dual.set_speed(ReplayChannel::A, 0.5);
    dual.set_speed(ReplayChannel::B, 1.0);
    ASSERT_TRUE(dual.seek_to_pts(ReplayChannel::A, 50 * kFrameDurNs).has_value());
    ASSERT_TRUE(dual.seek_to_pts(ReplayChannel::B, 100 * kFrameDurNs).has_value());
    ASSERT_TRUE(dual.play(ReplayChannel::A));
    dual.pause(ReplayChannel::B);

    EXPECT_EQ(player_a.state(), PlaybackState::Playing);
    EXPECT_EQ(player_b.state(), PlaybackState::Paused);
    EXPECT_DOUBLE_EQ(player_a.speed(), 0.5);
    EXPECT_DOUBLE_EQ(player_b.speed(), 1.0);
    EXPECT_EQ(player_a.snapshot().current_pts_ns, 50 * kFrameDurNs);
    EXPECT_EQ(player_b.snapshot().current_pts_ns, 100 * kFrameDurNs);

    // 2. Switch Angle on Channel A from CAM1 -> CAM3 while playing at 0.5x
    const int64_t pts_before_switch = player_a.snapshot().current_pts_ns;
    const auto switched = dual.switch_angle(ReplayChannel::A, 3);
    ASSERT_TRUE(switched.has_value());
    EXPECT_EQ(player_a.active_camera_id(), 3u);
    EXPECT_EQ(player_a.state(), PlaybackState::Playing);
    EXPECT_DOUBLE_EQ(player_a.speed(), 0.5);
    // Error must be strictly < 1 frame duration (4ms < 20ms)
    EXPECT_LT(std::llabs(switched->master_pts_ns - pts_before_switch), kFrameDurNs);
    EXPECT_TRUE(player_a.snapshot().decode_start_keyframe.has_value());

    // Verify LazyDecoderManager released CAM1 and activated CAM3 (only CAM2 & CAM3 active)
    EXPECT_EQ(decoder.active_session_count(), 2u);
    EXPECT_EQ(decoder.session_info(1).state, DecoderSessionState::Inactive);
    EXPECT_EQ(decoder.session_info(2).state, DecoderSessionState::ActiveHardware);
    EXPECT_EQ(decoder.session_info(3).state, DecoderSessionState::ActiveHardware);
    EXPECT_EQ(decoder.session_info(4).state, DecoderSessionState::Inactive);

    // 3. Linked Mode (A|B synced): transport & PTS stay locked while angles remain independent (A=CAM3, B=CAM2)
    dual.set_linked_mode(true);
    EXPECT_TRUE(dual.is_linked_mode());
    EXPECT_EQ(player_b.state(), PlaybackState::Playing);
    EXPECT_DOUBLE_EQ(player_b.speed(), 0.5);
    EXPECT_LT(std::llabs(player_b.snapshot().current_pts_ns - player_a.snapshot().current_pts_ns), kFrameDurNs);

    // Advance in Linked Mode at 0.5x:
    // Channel A's precise virtual PTS was 1000ms (CAM3 frame 50 = 1004ms, frame 51 = 1024ms).
    // +10ms wall at 0.5x -> virtual PTS = 1005ms -> (1005 - 1004) / 20 = 0.05
    // +20ms wall at 0.5x -> virtual PTS = 1015ms -> (1015 - 1004) / 20 = 0.55
    player_a.set_frame_blending_enabled(true);
    dual.advance(ReplayChannel::A, 10'000'000LL);
    const auto snap_a1 = player_a.snapshot();
    EXPECT_TRUE(snap_a1.frame_blending_enabled);
    EXPECT_TRUE(snap_a1.next_frame.has_value());
    EXPECT_NEAR(snap_a1.blend_alpha, 0.05f, 0.01f);

    dual.advance(ReplayChannel::A, 20'000'000LL);
    const auto snap_a2 = player_a.snapshot();
    EXPECT_NEAR(snap_a2.blend_alpha, 0.55f, 0.01f);

    // Frame step +1 on A pauses and steps both A and B together
    dual.step_frame(ReplayChannel::A, +1);
    EXPECT_EQ(player_a.state(), PlaybackState::Paused);
    EXPECT_EQ(player_b.state(), PlaybackState::Paused);
    EXPECT_LT(std::llabs(player_a.snapshot().current_pts_ns - player_b.snapshot().current_pts_ns), kFrameDurNs);
}

TEST(LazyDecoderTest, HardwareSessionLimitAndSoftwareFallback) {
    // Allow only 1 HW decode session so the second camera automatically degrades to CPU software decode
    LazyDecoderManager decoder(LazyDecoderConfig{
        .max_hw_sessions = 1,
        .prefer_hardware = true,
        .hw_init_probe = [](DecoderBackend b, uint32_t cam) {
            // Simulate CAM1 succeeds on D3D11VA, CAM4 fails all HW backends
            return b == DecoderBackend::D3D11VA && cam != 4;
        },
    });

    const auto s1 = decoder.select_channel_camera(ReplayChannel::A, 1);
    EXPECT_EQ(s1.state, DecoderSessionState::ActiveHardware);
    EXPECT_EQ(s1.backend, DecoderBackend::D3D11VA);
    EXPECT_EQ(decoder.active_hw_session_count(), 1u);
    EXPECT_EQ(decoder.active_sw_session_count(), 0u);

    // Channel B selects CAM2 -> exceeds max_hw_sessions=1 -> auto CPU fallback
    const auto s2 = decoder.select_channel_camera(ReplayChannel::B, 2);
    EXPECT_EQ(s2.state, DecoderSessionState::ActiveSoftware);
    EXPECT_EQ(s2.backend, DecoderBackend::SoftwareCpu);
    EXPECT_FALSE(s2.fallback_reason.empty());
    EXPECT_EQ(decoder.active_session_count(), 2u);
    EXPECT_EQ(decoder.active_hw_session_count(), 1u);
    EXPECT_EQ(decoder.active_sw_session_count(), 1u);

    // Switching both A and B to the same camera shares 1 active session with active_readers == 2
    const auto shared = decoder.select_channel_camera(ReplayChannel::B, 1);
    EXPECT_EQ(shared.camera_id, 1u);
    EXPECT_EQ(shared.active_readers, 2u);
    EXPECT_EQ(decoder.active_session_count(), 1u);
    EXPECT_EQ(decoder.session_info(2).state, DecoderSessionState::Inactive);

    // Switching Channel A to CAM4 (where HW probe fails) falls back cleanly to SoftwareCpu
    decoder.release_channel(ReplayChannel::B);
    const auto s4 = decoder.select_channel_camera(ReplayChannel::A, 4);
    EXPECT_EQ(s4.state, DecoderSessionState::ActiveSoftware);
    EXPECT_EQ(s4.backend, DecoderBackend::SoftwareCpu);

    // Decoding works on active CAM4 and returns nullopt on inactive CAM1
    FrameIndexEntry entry{};
    entry.camera_id = 4;
    entry.frame_seq = 1;
    entry.master_pts_ns = 100'000'000LL;
    EXPECT_TRUE(decoder.decode_frame(4, entry).has_value());
    EXPECT_FALSE(decoder.decode_frame(1, entry).has_value());
}

} // namespace
} // namespace obs_pro_replay
