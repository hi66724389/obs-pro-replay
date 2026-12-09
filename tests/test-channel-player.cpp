#include "playback/channel-player.hpp"

#include <gtest/gtest.h>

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

} // namespace
} // namespace obs_pro_replay
