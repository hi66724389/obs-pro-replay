#include "core/replay-engine.hpp"

#include <gtest/gtest.h>

#include <atomic>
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

} // namespace
} // namespace obs_pro_replay
