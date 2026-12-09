#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/channel-player.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <thread>
#include <utility>
#include <vector>

namespace obs_pro_replay {
namespace {

TEST(ReplayEngineTest, LifecycleStateTransitionsAndValidation) {
    ReplayEngine engine;
    std::vector<std::pair<EngineState, EngineState>> transitions;
    engine.add_state_listener([&](EngineState prev, EngineState next) {
        transitions.emplace_back(prev, next);
    });

    EXPECT_EQ(engine.state(), EngineState::Idle);

    // Invalid: cannot start recording directly from IDLE
    auto bad_start = engine.dispatch(CommandType::StartRecording);
    engine.process_pending();
    const auto bad_res = bad_start.get();
    EXPECT_FALSE(bad_res.ok);
    EXPECT_EQ(bad_res.state, EngineState::Idle);

    // Valid full cycle: IDLE -> ARMED -> RECORDING -> DRAINING -> IDLE
    auto f1 = engine.dispatch(CommandType::Arm);
    auto f2 = engine.dispatch(CommandType::StartRecording);
    auto f3 = engine.dispatch(CommandType::StopRecording);
    auto f4 = engine.dispatch(CommandType::CompleteDrain);
    EXPECT_EQ(engine.process_pending(), 4u);

    EXPECT_TRUE(f1.get().ok);
    EXPECT_TRUE(f2.get().ok);
    EXPECT_TRUE(f3.get().ok);
    EXPECT_TRUE(f4.get().ok);
    EXPECT_EQ(engine.state(), EngineState::Idle);

    ASSERT_EQ(transitions.size(), 4u);
    EXPECT_EQ(transitions[0], std::make_pair(EngineState::Idle, EngineState::Armed));
    EXPECT_EQ(transitions[1], std::make_pair(EngineState::Armed, EngineState::Recording));
    EXPECT_EQ(transitions[2], std::make_pair(EngineState::Recording, EngineState::Draining));
    EXPECT_EQ(transitions[3], std::make_pair(EngineState::Draining, EngineState::Idle));

    // Valid disarm path: IDLE -> ARMED -> IDLE
    auto arm_again = engine.dispatch(CommandType::Arm);
    auto disarm = engine.dispatch(CommandType::Disarm);
    engine.process_pending();
    EXPECT_TRUE(arm_again.get().ok);
    EXPECT_TRUE(disarm.get().ok);
    EXPECT_EQ(engine.state(), EngineState::Idle);
}

TEST(ReplayEngineTest, ThreadSafeCommandBusConcurrentProducers) {
    ReplayEngine engine;
    std::atomic<int> custom_handled{0};

    engine.set_command_handler([&](const EngineCommand &cmd, EngineState state) {
        if (cmd.type == CommandType::Rollback || cmd.type == CommandType::FrameStep) {
            custom_handled.fetch_add(1, std::memory_order_relaxed);
        }
        return CommandResult{.ok = true, .state = state, .message = "ok"};
    });

    engine.start_bus();
    ASSERT_TRUE(engine.is_bus_running());

    EXPECT_TRUE(engine.dispatch(CommandType::Arm).get().ok);
    EXPECT_TRUE(engine.dispatch(CommandType::StartRecording).get().ok);

    constexpr int kThreads = 4;
    constexpr int kCmdsPerThread = 50;
    std::vector<std::thread> producers;
    for (int t = 0; t < kThreads; ++t) {
        producers.emplace_back([&engine, t]() {
            std::vector<std::future<CommandResult>> futures;
            futures.reserve(kCmdsPerThread);
            for (int i = 0; i < kCmdsPerThread; ++i) {
                if ((i + t) % 2 == 0) {
                    futures.push_back(engine.dispatch(CommandType::Rollback, RollbackPayload{5.0}));
                } else {
                    futures.push_back(engine.dispatch(CommandType::FrameStep, FrameStepPayload{1}));
                }
            }
            for (auto &f : futures) {
                EXPECT_TRUE(f.get().ok);
            }
        });
    }
    for (auto &th : producers) {
        th.join();
    }

    EXPECT_EQ(custom_handled.load(), kThreads * kCmdsPerThread);
    EXPECT_TRUE(engine.dispatch(CommandType::StopRecording).get().ok);
    EXPECT_TRUE(engine.dispatch(CommandType::CompleteDrain).get().ok);
    EXPECT_EQ(engine.state(), EngineState::Idle);

    engine.stop_bus();
    EXPECT_FALSE(engine.is_bus_running());
    EXPECT_EQ(engine.processed_command_count(), static_cast<uint64_t>(kThreads * kCmdsPerThread + 4));
}

TEST(ReplayEngineTest, MultiCameraBindingOneToEightAndSyncOffsetCommand) {
    ReplayEngine engine;

    // Default 4 cameras, then expand to 8 cameras
    EXPECT_EQ(engine.bind_default_cameras(4), 4u);
    EXPECT_EQ(engine.camera_count(), 4u);
    EXPECT_EQ(engine.bind_default_cameras(8), 8u);
    EXPECT_EQ(engine.camera_count(), 8u);

    // Out-of-range camera IDs rejected
    EXPECT_FALSE(engine.bind_camera(CameraBindingConfig{.camera_id = 0}));
    EXPECT_FALSE(engine.bind_camera(CameraBindingConfig{.camera_id = 9}));

    // Command Bus SetSyncOffset clamps into [-500, +500] ms
    auto f1 = engine.dispatch(CommandType::SetSyncOffset, SetSyncOffsetPayload{.camera_id = 3, .sync_offset_ms = -750});
    auto f2 = engine.dispatch(CommandType::SetSyncOffset, SetSyncOffsetPayload{.camera_id = 7, .sync_offset_ms = 240});
    EXPECT_EQ(engine.process_pending(), 2u);
    EXPECT_TRUE(f1.get().ok);
    EXPECT_TRUE(f2.get().ok);

    const auto cam3 = engine.get_camera(3);
    const auto cam7 = engine.get_camera(7);
    ASSERT_TRUE(cam3.has_value());
    ASSERT_TRUE(cam7.has_value());
    EXPECT_EQ(cam3->sync_offset_ms, -500);
    EXPECT_EQ(cam7->sync_offset_ms, 240);

    EXPECT_TRUE(engine.unbind_camera(8));
    EXPECT_EQ(engine.camera_count(), 7u);
}

TEST(ReplayEngineTest, MarkInOutMinDurationGuardAsyncThumbnailAndQuickMarkTruncation) {
    constexpr int64_t kFrameDurNs = 100'000'000LL; // 10 fps
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    SessionStore store;
    ASSERT_TRUE(store.open(":memory:"));
    const std::string sid = "sess_mark_01";
    ASSERT_TRUE(store.begin_session(sid, "Mark Test"));

    ChunkIndex cam1_index;
    ChunkWriter writer(
        ChunkWriterConfig{
            .camera_id = 1,
            .chunk_duration_sec = 2.0,
            .max_ring_chunks = 10,
            .write_to_disk = false,
        },
        &cam1_index);
    writer.attach_session_store(&store, sid);

    // Populate 3.0s of buffer: PTS from 1.0s (frame 0) to 3.9s (frame 29) -> 2.9s accumulated
    const std::vector<uint8_t> payload(64, 0x77);
    for (int i = 0; i < 30; ++i) {
        const int64_t pts = 1'000'000'000LL + i * kFrameDurNs;
        writer.write_packet(EncodedPacket{
            .master_pts_ns = pts,
            .timecode = clock.pts_to_timecode(pts),
            .is_keyframe = (i % 5 == 0),
            .data = payload,
        });
    }
    writer.flush();

    ChannelPlayer player_a("Replay Output A", &cam1_index, &clock, 1);
    ASSERT_TRUE(player_a.seek_to_pts(1'500'000'000LL).has_value());

    ReplayEngine engine;
    engine.bind_default_cameras(4);
    engine.attach_session_store(&store, sid);
    engine.attach_master_clock(&clock);
    engine.attach_camera_index(1, &cam1_index);
    engine.attach_channel_player(ReplayChannel::A, &player_a);
    engine.set_thumbnail_directory("thumbs");

    std::atomic<int> thumb_requests{0};
    engine.set_thumbnail_generator([&](const ThumbnailRequest &req, ThumbnailCallback cb) {
        thumb_requests.fetch_add(1, std::memory_order_relaxed);
        cb(req.output_path);
    });

    // 1. Mark In/Out from Playhead: duration < 0.5s guard must REJECT
    EXPECT_TRUE(engine.mark_in(MarkSource::Playhead).ok);
    ASSERT_TRUE(player_a.seek_to_pts(1'800'000'000LL).has_value()); // +0.3s (< 0.5s)
    const auto too_short = engine.mark_out(MarkSource::Playhead, std::nullopt, "Too Short");
    EXPECT_FALSE(too_short.ok);
    EXPECT_TRUE(engine.pending_mark().active); // Mark In remains active so operator can retry

    // 2. Advance Playhead to +1.2s (>= 0.5s) -> succeeds & triggers async thumbnail callback
    ASSERT_TRUE(player_a.seek_to_pts(2'700'000'000LL).has_value());
    const auto valid_mark = engine.mark_out(MarkSource::Playhead, std::nullopt, "Valid Playhead Event", {"goal"});
    ASSERT_TRUE(valid_mark.ok);
    ASSERT_TRUE(valid_mark.event.has_value());
    EXPECT_EQ(valid_mark.event->in_pts_ns, 1'500'000'000LL);
    EXPECT_EQ(valid_mark.event->out_pts_ns, 2'700'000'000LL);
    EXPECT_FALSE(engine.pending_mark().active);
    EXPECT_EQ(thumb_requests.load(), 1);

    const auto persisted = store.get_event(valid_mark.event->event_id);
    ASSERT_TRUE(persisted.has_value());
    EXPECT_FALSE(persisted->thumbnail_path.empty());

    // 3. Quick Mark 10s when buffer only holds [1.0s .. 3.9s] (2.9s accumulated):
    //    Must automatically truncate to buffer start (1.0s) WITHOUT error!
    const auto qm10 = engine.quick_mark_preset(QuickMarkPreset::Sec10, MarkSource::Live, 2);
    ASSERT_TRUE(qm10.ok);
    EXPECT_TRUE(qm10.truncated_to_buffer_start);
    ASSERT_TRUE(qm10.event.has_value());
    EXPECT_EQ(qm10.event->bank_index, 2u);
    EXPECT_EQ(qm10.event->in_pts_ns, 1'000'000'000LL);
    EXPECT_EQ(qm10.event->out_pts_ns, 3'900'000'000LL);

    // 4. Quick Mark custom 1.5s within buffer bounds -> exact 1.5s without truncation
    const auto qm_custom = engine.quick_mark(1.5, MarkSource::Live, 3);
    ASSERT_TRUE(qm_custom.ok);
    EXPECT_FALSE(qm_custom.truncated_to_buffer_start);
    ASSERT_TRUE(qm_custom.event.has_value());
    EXPECT_EQ(qm_custom.event->in_pts_ns, 2'400'000'000LL);
    EXPECT_EQ(qm_custom.event->out_pts_ns, 3'900'000'000LL);
}

TEST(ReplayEngineTest, OnAirTallyProtectionBlocksDeleteAndOverwriteOfLiveEvent) {
    SessionStore store;
    ASSERT_TRUE(store.open(":memory:"));
    const std::string sid = "sess_tally_01";
    ASSERT_TRUE(store.begin_session(sid, "Tally Test"));

    ReplayEngine engine;
    engine.attach_session_store(&store, sid);
    engine.set_on_air_protection(true);

    ReplayEventRecord ev1{};
    ev1.session_id = sid;
    ev1.bank_index = 1;
    ev1.title = "Air Event 1";
    ev1.in_pts_ns = 0;
    ev1.out_pts_ns = 2'000'000'000LL;
    const auto created1 = store.create_event(ev1);
    ASSERT_TRUE(created1.has_value());

    ReplayEventRecord ev2 = ev1;
    ev2.title = "Off-Air Event 2";
    const auto created2 = store.create_event(ev2);
    ASSERT_TRUE(created2.has_value());

    // Mark Replay Output A ON-AIR playing ev1
    engine.set_channel_active_event(ReplayChannel::A, created1->event_id);
    engine.update_tally_state(/*output_a_on_air=*/true, /*output_b_on_air=*/false, "Replay Program");

    EXPECT_TRUE(engine.is_output_a_on_air());
    EXPECT_TRUE(engine.is_event_on_air(created1->event_id));
    EXPECT_FALSE(engine.is_event_on_air(created2->event_id));

    // Attempting to delete, overwrite, or trim ON-AIR event MUST BE BLOCKED
    EXPECT_FALSE(engine.delete_event(created1->event_id).ok);
    EXPECT_TRUE(store.get_event(created1->event_id).has_value());

    ReplayEventRecord modified = *created1;
    modified.title = "Illegal Overwrite";
    EXPECT_FALSE(engine.overwrite_event(modified).ok);
    EXPECT_EQ(store.get_event(created1->event_id)->title, "Air Event 1");

    EXPECT_FALSE(engine.trim_event(created1->event_id, 500'000'000LL, 1'500'000'000LL).ok);

    // Command Bus DeleteEvent on ON-AIR event must also be blocked
    auto bus_del = engine.dispatch(CommandType::DeleteEvent, DeleteEventPayload{created1->event_id});
    engine.process_pending();
    EXPECT_FALSE(bus_del.get().ok);

    // Off-air event CAN be deleted even while Output A is on-air with ev1
    EXPECT_TRUE(engine.delete_event(created2->event_id).ok);
    EXPECT_FALSE(store.get_event(created2->event_id).has_value());

    // Once Output A leaves Program (OFF-AIR), ev1 can be deleted safely
    engine.update_tally_state(false, false, "Live Program");
    EXPECT_FALSE(engine.is_event_on_air(created1->event_id));
    EXPECT_TRUE(engine.delete_event(created1->event_id).ok);
    EXPECT_FALSE(store.get_event(created1->event_id).has_value());
}

TEST(ReplayEngineTest, MultiAnglePlaylistHoldLoopAndReturnToLive) {
    constexpr int64_t kFrameDurNs = 100'000'000LL; // 10 fps
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    SessionStore store;
    ASSERT_TRUE(store.open(":memory:"));
    const std::string sid = "sess_playlist_01";
    ASSERT_TRUE(store.begin_session(sid, "Playlist Test"));

    std::array<ChunkIndex, 4> cam_indices;
    const std::vector<uint8_t> payload(32, 0x55);
    for (uint32_t cam = 1; cam <= 4; ++cam) {
        ChunkWriter writer(
            ChunkWriterConfig{
                .camera_id = cam,
                .chunk_duration_sec = 2.0,
                .max_ring_chunks = 10,
                .write_to_disk = false,
            },
            &cam_indices[cam - 1]);
        for (int i = 0; i < 60; ++i) {
            const int64_t pts = i * kFrameDurNs;
            writer.write_packet(EncodedPacket{
                .master_pts_ns = pts,
                .timecode = clock.pts_to_timecode(pts),
                .is_keyframe = (i % 5 == 0),
                .data = payload,
            });
        }
    }

    ChannelPlayer player_a("Replay Output A", &cam_indices[0], &clock, 1);
    ReplayEngine engine;
    engine.bind_default_cameras(4);
    engine.attach_session_store(&store, sid);
    engine.attach_master_clock(&clock);
    engine.attach_channel_player(ReplayChannel::A, &player_a);
    for (uint32_t cam = 1; cam <= 4; ++cam) {
        player_a.attach_camera_index(cam, &cam_indices[cam - 1]);
        engine.attach_camera_index(cam, &cam_indices[cam - 1]);
    }

    ReplayEventRecord e1{};
    e1.session_id = sid;
    e1.bank_index = 1;
    e1.title = "Event 1";
    e1.in_pts_ns = 1'000'000'000LL;
    e1.out_pts_ns = 2'000'000'000LL;
    e1.angles_mask = camera_bit(1) | camera_bit(3);
    const auto ev1 = store.create_event(e1);
    ASSERT_TRUE(ev1.has_value());

    ReplayEventRecord e2{};
    e2.session_id = sid;
    e2.bank_index = 1;
    e2.title = "Event 2";
    e2.in_pts_ns = 3'000'000'000LL;
    e2.out_pts_ns = 4'000'000'000LL;
    e2.angles_mask = camera_bit(2);
    const auto ev2 = store.create_event(e2);
    ASSERT_TRUE(ev2.has_value());

    // 1. HoldLastFrame across Event 1 (CAM1 -> CAM3) and Event 2 (CAM2)
    PlaylistConfig cfg{};
    cfg.entries = {
        PlaylistEntry{.event_id = ev1->event_id, .angles_enabled = {1, 3}, .speed = 1.0},
        PlaylistEntry{.event_id = ev2->event_id, .angles_enabled = {2}, .speed = 1.0},
    };
    cfg.end_behavior = PlaylistEndBehavior::HoldLastFrame;
    ASSERT_TRUE(engine.start_playlist(cfg));

    auto st = engine.playlist_status();
    EXPECT_TRUE(st.active);
    EXPECT_EQ(st.current_event_id, ev1->event_id);
    EXPECT_EQ(st.current_camera_id, 1u);
    EXPECT_EQ(player_a.active_camera_id(), 1u);

    // Finish Event 1 CAM1 (1.0s) -> automatically switches to Event 1 CAM3
    st = engine.advance_playlist(1'000'000'000LL);
    EXPECT_TRUE(st.active);
    EXPECT_EQ(st.current_event_id, ev1->event_id);
    EXPECT_EQ(st.current_camera_id, 3u);
    EXPECT_EQ(player_a.active_camera_id(), 3u);

    // Finish Event 1 CAM3 -> automatically switches to Event 2 CAM2
    st = engine.advance_playlist(1'000'000'000LL);
    EXPECT_TRUE(st.active);
    EXPECT_EQ(st.current_event_id, ev2->event_id);
    EXPECT_EQ(st.current_camera_id, 2u);
    EXPECT_EQ(player_a.active_camera_id(), 2u);

    // Finish Event 2 CAM2 -> HoldLastFrame pauses at out point and marks completed
    st = engine.advance_playlist(1'000'000'000LL);
    EXPECT_FALSE(st.active);
    EXPECT_TRUE(st.completed);
    EXPECT_EQ(player_a.state(), PlaybackState::Paused);
    EXPECT_TRUE(store.get_event(ev1->event_id)->played);
    EXPECT_TRUE(store.get_event(ev2->event_id)->played);

    // 2. Loop mode wraps back to entry 0, angle 0 with loop_count == 1
    cfg.entries = {PlaylistEntry{.event_id = ev2->event_id, .angles_enabled = {2}, .speed = 1.0}};
    cfg.end_behavior = PlaylistEndBehavior::Loop;
    ASSERT_TRUE(engine.start_playlist(cfg));
    st = engine.advance_playlist(1'000'000'000LL);
    EXPECT_TRUE(st.active);
    EXPECT_EQ(st.loop_count, 1u);
    EXPECT_EQ(st.current_event_id, ev2->event_id);

    // 3. ReturnToLive invokes callback with configured target live scene
    std::string returned_scene;
    engine.set_return_to_live_callback([&](const std::string &scene) {
        returned_scene = scene;
    });
    cfg.end_behavior = PlaylistEndBehavior::ReturnToLive;
    cfg.return_live_scene = "Main Live Scene";
    ASSERT_TRUE(engine.start_playlist(cfg));
    st = engine.advance_playlist(1'000'000'000LL);
    EXPECT_FALSE(st.active);
    EXPECT_TRUE(st.completed);
    EXPECT_EQ(returned_scene, "Main Live Scene");
}

} // namespace
} // namespace obs_pro_replay
