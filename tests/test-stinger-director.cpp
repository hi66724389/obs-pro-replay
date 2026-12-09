#include "automation/stinger-director.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace obs_pro_replay {
namespace {

TEST(StingerDirectorTest, IntroCutPointTimingAndOutroLeadAutoReturnToLive) {
    constexpr int64_t kNsPerMs = 1'000'000LL;
    constexpr int64_t kFrameDurNs = 20'000'000LL; // 50 fps

    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });
    ChunkIndex index;
    ChunkWriter writer(
        ChunkWriterConfig{.chunk_duration_sec = 2.0, .max_ring_chunks = 10, .write_to_disk = false},
        &index);

    const std::vector<uint8_t> payload(32, 0x44);
    for (int i = 0; i < 200; ++i) { // 4.0 seconds of footage
        const int64_t pts = i * kFrameDurNs;
        writer.write_packet(EncodedPacket{
            .master_pts_ns = pts,
            .timecode = clock.pts_to_timecode(pts),
            .is_keyframe = (i % 10 == 0),
            .data = payload,
        });
    }

    ChannelPlayer player("Replay Output A", &index, &clock, 1);

    std::vector<std::pair<std::string, std::string>> obs_transitions;
    int park_calls = 0;
    int64_t parked_pts = -1;
    int play_start_calls = 0;
    int outro_complete_calls = 0;

    StingerConfig cfg{};
    cfg.intro_stinger_name = "Intro Wipe";
    cfg.outro_stinger_name = "Outro Wipe";
    cfg.replay_scene_name = "Scene Replay";
    cfg.target_live_scene_name = "Scene Live Main";
    cfg.cut_point_ms = 350;
    cfg.outro_lead_ms = 400;
    cfg.outro_duration_ms = 500;
    cfg.enabled = true;
    cfg.auto_return_to_live = true;

    StingerCallbacks cbs{};
    cbs.park_at_first_frame = [&](int64_t in_pts) {
        ++park_calls;
        parked_pts = in_pts;
    };
    cbs.trigger_obs_transition = [&](const std::string &tr, const std::string &scene) {
        obs_transitions.emplace_back(tr, scene);
    };
    cbs.start_playback = [&]() {
        ++play_start_calls;
    };
    cbs.on_outro_complete = [&]() {
        ++outro_complete_calls;
    };

    int64_t fake_now_ns = 10'000 * kNsPerMs;
    StingerDirector director(cfg, cbs, [&]() { return fake_now_ns; });
    director.attach_channel_player(&player);

    // Clip from 1.0s to 3.0s (2000ms duration)
    const int64_t in_pts = 1'000 * kNsPerMs;
    const int64_t out_pts = 3'000 * kNsPerMs;

    ASSERT_TRUE(director.trigger_intro(in_pts, out_pts, 1.0));
    EXPECT_EQ(director.state(), StingerState::IntroWaitingCutPoint);
    EXPECT_EQ(park_calls, 1);
    EXPECT_EQ(parked_pts, in_pts);
    EXPECT_EQ(player.state(), PlaybackState::Paused);
    EXPECT_EQ(player.snapshot().current_pts_ns, in_pts);
    EXPECT_EQ(play_start_calls, 0);
    ASSERT_EQ(obs_transitions.size(), 1u);
    EXPECT_EQ(obs_transitions[0], std::make_pair(std::string("Intro Wipe"), std::string("Scene Replay")));

    // 349ms elapsed (< cut_point_ms = 350ms): must stay parked!
    fake_now_ns += 349 * kNsPerMs;
    EXPECT_EQ(director.update(fake_now_ns, in_pts, 1.0), StingerState::IntroWaitingCutPoint);
    EXPECT_EQ(play_start_calls, 0);
    EXPECT_EQ(player.state(), PlaybackState::Paused);

    // +1ms -> exactly 350ms elapsed == cut_point_ms: motion starts!
    fake_now_ns += 1 * kNsPerMs;
    EXPECT_EQ(director.update(fake_now_ns, in_pts, 1.0), StingerState::Playing);
    EXPECT_EQ(play_start_calls, 1);
    EXPECT_EQ(player.state(), PlaybackState::Playing);
    EXPECT_EQ(obs_transitions.size(), 1u);

    // Playhead at 2590ms -> 410ms remaining (> outro_lead_ms = 400ms): outro must NOT fire yet.
    fake_now_ns += 1'590 * kNsPerMs;
    EXPECT_EQ(director.update(fake_now_ns, 2'590 * kNsPerMs, 1.0), StingerState::Playing);
    EXPECT_EQ(obs_transitions.size(), 1u);

    // Playhead at 2600ms -> exactly 400ms remaining (<= outro_lead_ms): Outro Stinger + Live switch fires!
    fake_now_ns += 10 * kNsPerMs;
    EXPECT_EQ(director.update(fake_now_ns, 2'600 * kNsPerMs, 1.0), StingerState::OutroTriggered);
    ASSERT_EQ(obs_transitions.size(), 2u);
    EXPECT_EQ(obs_transitions[1], std::make_pair(std::string("Outro Wipe"), std::string("Scene Live Main")));

    // Playhead reaches Out point -> Completed
    fake_now_ns += 400 * kNsPerMs;
    EXPECT_EQ(director.update(fake_now_ns, out_pts, 1.0), StingerState::Completed);
    EXPECT_EQ(outro_complete_calls, 1);

    const auto snap = director.snapshot();
    EXPECT_TRUE(snap.intro_triggered);
    EXPECT_TRUE(snap.playback_started);
    EXPECT_TRUE(snap.outro_triggered);
    EXPECT_EQ(snap.active_target_scene, "Scene Live Main");
}

TEST(StingerDirectorTest, OutroLeadAccountsForSlowMotionSpeedAndAbortResets) {
    constexpr int64_t kNsPerMs = 1'000'000LL;
    int outro_count = 0;

    StingerConfig cfg{};
    cfg.cut_point_ms = 0; // Immediate playback
    cfg.outro_lead_ms = 400;
    cfg.enabled = true;
    cfg.auto_return_to_live = true;

    StingerCallbacks cbs{};
    cbs.trigger_obs_transition = [&](const std::string &tr, const std::string &) {
        if (tr == cfg.outro_stinger_name) {
            ++outro_count;
        }
    };

    StingerDirector director(cfg, cbs, []() { return 0LL; });

    // Clip [0ms, 1000ms] played at 0.5x speed:
    // At playhead=750ms -> 250ms media remaining / 0.5x = 500ms wall remaining (> 400ms lead) -> no outro yet
    // At playhead=800ms -> 200ms media remaining / 0.5x = 400ms wall remaining (<= 400ms lead) -> outro triggers!
    ASSERT_TRUE(director.trigger_intro(0, 1'000 * kNsPerMs, 0.5, 0));
    EXPECT_EQ(director.state(), StingerState::Playing);

    EXPECT_EQ(director.tick(500 * kNsPerMs, 750 * kNsPerMs, 0.5), StingerState::Playing);
    EXPECT_EQ(outro_count, 0);

    EXPECT_EQ(director.tick(100 * kNsPerMs, 800 * kNsPerMs, 0.5), StingerState::OutroTriggered);
    EXPECT_EQ(outro_count, 1);

    director.abort();
    EXPECT_EQ(director.state(), StingerState::Idle);
}

} // namespace
} // namespace obs_pro_replay
