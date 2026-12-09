#include "automation/stinger-director.hpp"
#include "control/obs-hotkeys.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"

#include <gtest/gtest.h>

#include <array>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace obs_pro_replay {
namespace {

class MockHotkeyRegistrar final : public IObsHotkeyRegistrar {
public:
    struct Entry {
        uint64_t handle = 0;
        std::string name;
        std::string description;
        HotkeyTriggerCallback callback;
    };

    uint64_t register_hotkey(
        const std::string &name,
        const std::string &description,
        HotkeyTriggerCallback callback) override {
        const uint64_t handle = next_handle_++;
        entries_[handle] = Entry{
            .handle = handle,
            .name = name,
            .description = description,
            .callback = std::move(callback),
        };
        by_name_[name] = handle;
        return handle;
    }

    void unregister_hotkey(uint64_t handle) override {
        const auto it = entries_.find(handle);
        if (it != entries_.end()) {
            by_name_.erase(it->second.name);
            entries_.erase(it);
        }
    }

    bool press(const std::string &name) const {
        const auto it = by_name_.find(name);
        if (it == by_name_.end()) {
            return false;
        }
        const auto eit = entries_.find(it->second);
        if (eit == entries_.end() || !eit->second.callback) {
            return false;
        }
        eit->second.callback();
        return true;
    }

    [[nodiscard]] size_t count() const noexcept { return entries_.size(); }

private:
    uint64_t next_handle_ = 1;
    std::map<uint64_t, Entry> entries_;
    std::map<std::string, uint64_t> by_name_;
};

class MockWebsocketBridge final : public IObsWebsocketBridge {
public:
    explicit MockWebsocketBridge(bool available = true) : available_(available) {}

    bool is_available() const override { return available_; }

    bool register_vendor(const std::string &vendor_name) override {
        if (!available_) {
            return false;
        }
        registered_vendor_ = vendor_name;
        return true;
    }

    bool register_request(const std::string &request_type, VendorRequestHandler handler) override {
        if (!available_ || registered_vendor_.empty()) {
            return false;
        }
        handlers_[request_type] = std::move(handler);
        return true;
    }

    void unregister_all() override {
        handlers_.clear();
        registered_vendor_.clear();
    }

    bool emit_event(const std::string &event_type, const nlohmann::json &event_data) override {
        if (!available_ || registered_vendor_.empty()) {
            return false;
        }
        emitted_events_.push_back(VendorEventRecord{.event_type = event_type, .data = event_data});
        return true;
    }

    nlohmann::json invoke_request(const std::string &request_type, const nlohmann::json &req = nlohmann::json::object()) const {
        const auto it = handlers_.find(request_type);
        if (it == handlers_.end() || !it->second) {
            return nlohmann::json{{"ok", false}, {"error", "not_registered"}};
        }
        return it->second(req);
    }

    [[nodiscard]] const std::string &vendor_name() const noexcept { return registered_vendor_; }
    [[nodiscard]] size_t registered_request_count() const noexcept { return handlers_.size(); }
    [[nodiscard]] const std::vector<VendorEventRecord> &emitted_events() const noexcept { return emitted_events_; }

private:
    bool available_ = true;
    std::string registered_vendor_;
    std::map<std::string, VendorRequestHandler> handlers_;
    std::vector<VendorEventRecord> emitted_events_;
};

struct TestHarness {
    int64_t mock_now_ns = 30'000'000'000LL;
    MasterClock clock;
    SessionStore store;
    std::string session_id = "sess_phase5_hotkeys";
    std::array<ChunkIndex, kMaxCameraCount> indices;
    LazyDecoderManager decoder_manager;
    ChannelPlayer player_a;
    ChannelPlayer player_b;
    DualChannelController dual;
    StingerDirector stinger;
    AudioProcessor audio;
    ReplayEngine engine;
    ObsHotkeysAndVendor controller;

    TestHarness()
        : clock(
              MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
              [this]() { return mock_now_ns; })
        , decoder_manager(LazyDecoderConfig{.max_hw_sessions = 2, .prefer_hardware = true})
        , player_a("Replay Output A", &indices[0], &clock, 1)
        , player_b("Replay Output B", &indices[1], &clock, 2)
        , dual(&player_a, &player_b, &decoder_manager) {
        EXPECT_TRUE(store.open(":memory:"));
        EXPECT_TRUE(store.begin_session(session_id, "Phase 5 Hotkeys & Vendor Test"));

        const std::vector<uint8_t> payload(32, 0xAB);
        for (uint32_t cam = 1; cam <= kMaxCameraCount; ++cam) {
            ChunkWriter writer(
                ChunkWriterConfig{
                    .camera_id = cam,
                    .chunk_duration_sec = 2.0,
                    .max_ring_chunks = 20,
                    .write_to_disk = false,
                },
                &indices[cam - 1]);
            writer.attach_session_store(&store, session_id);
            for (int i = 0; i < 250; ++i) {
                const int64_t pts = 5'000'000'000LL + i * 100'000'000LL; // 5.0s .. 29.9s (10 fps)
                writer.write_packet(EncodedPacket{
                    .master_pts_ns = pts,
                    .timecode = clock.pts_to_timecode(pts),
                    .is_keyframe = (i % 5 == 0),
                    .data = payload,
                });
            }
            writer.flush();

            dual.attach_camera_index(cam, &indices[cam - 1]);
            engine.attach_camera_index(cam, &indices[cam - 1]);
            store.attach_chunk_index(cam, &indices[cam - 1]);
        }

        engine.bind_default_cameras(kMaxCameraCount);
        engine.attach_master_clock(&clock);
        engine.attach_session_store(&store, session_id);
        engine.attach_channel_player(ReplayChannel::A, &player_a);
        engine.attach_channel_player(ReplayChannel::B, &player_b);

        ControlContext ctx{};
        ctx.clock = &clock;
        ctx.engine = &engine;
        ctx.session_store = &store;
        ctx.dual_controller = &dual;
        ctx.player_a = &player_a;
        ctx.player_b = &player_b;
        ctx.stinger_director = &stinger;
        ctx.audio_processor = &audio;
        for (size_t i = 0; i < kMaxCameraCount; ++i) {
            ctx.camera_indices[i] = &indices[i];
        }
        ctx.session_id = session_id;
        controller.set_context(std::move(ctx), /*attach_engine_hooks=*/true);
    }
};

TEST(ObsHotkeysAndVendorTest, RegistersAllCanonicalHotkeysAndRoutesThroughCommandBus) {
    MockHotkeyRegistrar registrar;
    TestHarness h;

    const size_t registered = h.controller.register_hotkeys(&registrar);
    EXPECT_EQ(registered, ObsHotkeysAndVendor::all_hotkeys().size());
    EXPECT_EQ(registered, 41u);
    EXPECT_EQ(registrar.count(), 41u);

    const uint64_t initial_cmds = h.engine.processed_command_count();

    // Start/Stop Recording toggle
    ASSERT_TRUE(registrar.press("obs_pro_replay.toggle_recording"));
    EXPECT_EQ(h.engine.state(), EngineState::Recording);
    EXPECT_GT(h.engine.processed_command_count(), initial_cmds);

    // Quick Mark presets (5, 10, 15, 20s)
    ASSERT_TRUE(registrar.press("obs_pro_replay.quick_mark_5s"));
    ASSERT_TRUE(registrar.press("obs_pro_replay.quick_mark_10s"));
    ASSERT_TRUE(registrar.press("obs_pro_replay.quick_mark_15s"));
    ASSERT_TRUE(registrar.press("obs_pro_replay.quick_mark_20s"));
    EXPECT_EQ(h.store.list_events(EventFilter{.session_id = h.session_id}).size(), 4u);

    // Mark In & Mark Out (advance live ring buffer by 2s between Mark In and Mark Out)
    ASSERT_TRUE(registrar.press("obs_pro_replay.mark_in"));
    EXPECT_TRUE(h.engine.pending_mark().active);
    {
        ChunkWriter live_writer(
            ChunkWriterConfig{
                .camera_id = 1,
                .chunk_duration_sec = 2.0,
                .max_ring_chunks = 25,
                .write_to_disk = false,
            },
            &h.indices[0]);
        const std::vector<uint8_t> pkt(32, 0xCD);
        for (int i = 0; i < 20; ++i) {
            const int64_t pts = 30'000'000'000LL + i * 100'000'000LL;
            live_writer.write_packet(EncodedPacket{
                .master_pts_ns = pts,
                .timecode = h.clock.pts_to_timecode(pts),
                .is_keyframe = (i % 5 == 0),
                .data = pkt,
            });
        }
        live_writer.flush();
    }
    ASSERT_TRUE(registrar.press("obs_pro_replay.mark_out"));
    EXPECT_FALSE(h.engine.pending_mark().active);
    const auto events = h.store.list_events(EventFilter{.session_id = h.session_id});
    ASSERT_EQ(events.size(), 5u);

    // Rollback (-3/-5/-10s) and Frame +/-1
    ASSERT_TRUE(registrar.press("obs_pro_replay.rollback_5s"));
    EXPECT_EQ(h.player_a.state(), PlaybackState::Playing);
    const int64_t pts_after_rb = h.player_a.snapshot().current_pts_ns;

    ASSERT_TRUE(registrar.press("obs_pro_replay.frame_step_forward"));
    EXPECT_EQ(h.player_a.state(), PlaybackState::Paused);
    EXPECT_GT(h.player_a.snapshot().current_pts_ns, pts_after_rb);

    ASSERT_TRUE(registrar.press("obs_pro_replay.frame_step_back"));
    EXPECT_EQ(h.player_a.snapshot().current_pts_ns, pts_after_rb);

    ASSERT_TRUE(registrar.press("obs_pro_replay.rollback_3s"));
    ASSERT_TRUE(registrar.press("obs_pro_replay.rollback_10s"));

    // Play/Pause A & B + Toggle A/B Link
    ASSERT_TRUE(registrar.press("obs_pro_replay.play_pause_a"));
    EXPECT_EQ(h.player_a.state(), PlaybackState::Paused);
    ASSERT_TRUE(registrar.press("obs_pro_replay.play_pause_a"));
    EXPECT_EQ(h.player_a.state(), PlaybackState::Playing);

    ASSERT_TRUE(h.dual.rollback(ReplayChannel::B, 4.0, true, false).has_value());
    ASSERT_TRUE(registrar.press("obs_pro_replay.play_pause_b"));
    EXPECT_EQ(h.player_b.state(), PlaybackState::Playing);

    EXPECT_FALSE(h.dual.is_linked_mode());
    ASSERT_TRUE(registrar.press("obs_pro_replay.toggle_ab_link"));
    EXPECT_TRUE(h.dual.is_linked_mode());
    ASSERT_TRUE(registrar.press("obs_pro_replay.toggle_ab_link"));
    EXPECT_FALSE(h.dual.is_linked_mode());

    // Speed presets 25/33/50/75/100%
    ASSERT_TRUE(registrar.press("obs_pro_replay.speed_25"));
    EXPECT_NEAR(h.player_a.speed(), 0.25, 1e-6);
    ASSERT_TRUE(registrar.press("obs_pro_replay.speed_33"));
    EXPECT_NEAR(h.player_a.speed(), 0.33, 1e-6);
    ASSERT_TRUE(registrar.press("obs_pro_replay.speed_50"));
    EXPECT_NEAR(h.player_a.speed(), 0.50, 1e-6);
    ASSERT_TRUE(registrar.press("obs_pro_replay.speed_75"));
    EXPECT_NEAR(h.player_a.speed(), 0.75, 1e-6);
    ASSERT_TRUE(registrar.press("obs_pro_replay.speed_100"));
    EXPECT_NEAR(h.player_a.speed(), 1.00, 1e-6);

    // Switch Angle 1..8 on Channel A & Channel B
    for (uint32_t cam = 1; cam <= kMaxCameraCount; ++cam) {
        ASSERT_TRUE(registrar.press("obs_pro_replay.switch_angle_a_" + std::to_string(cam)));
        EXPECT_EQ(h.player_a.active_camera_id(), cam);
        ASSERT_TRUE(registrar.press("obs_pro_replay.switch_angle_b_" + std::to_string(cam)));
        EXPECT_EQ(h.player_b.active_camera_id(), cam);
    }

    // Next / Prev Event + Play Selected Event + Play Last Event + Jump to Live
    ASSERT_TRUE(registrar.press("obs_pro_replay.prev_event"));
    const std::string prev_id = h.controller.selected_event_id();
    EXPECT_FALSE(prev_id.empty());

    ASSERT_TRUE(registrar.press("obs_pro_replay.play_selected_event"));
    EXPECT_EQ(h.engine.tally_state().channel_a_event_id, prev_id);

    ASSERT_TRUE(registrar.press("obs_pro_replay.next_event"));
    EXPECT_NE(h.controller.selected_event_id(), prev_id);

    ASSERT_TRUE(registrar.press("obs_pro_replay.play_last_event"));
    EXPECT_EQ(h.engine.tally_state().channel_a_event_id, events.back().event_id);

    ASSERT_TRUE(registrar.press("obs_pro_replay.jump_to_live"));
    EXPECT_EQ(h.player_a.snapshot().current_pts_ns, h.indices[h.player_a.active_camera_id() - 1].latest_pts_ns());

    // Stop recording via toggle
    ASSERT_TRUE(registrar.press("obs_pro_replay.toggle_recording"));
    EXPECT_EQ(h.engine.state(), EngineState::Idle);

    // Clean unregister
    h.controller.unregister_hotkeys();
    EXPECT_EQ(registrar.count(), 0u);
    EXPECT_EQ(h.controller.registered_hotkey_count(), 0u);
}

TEST(ObsHotkeysAndVendorTest, ObsWebsocketVendorRequestsAndEventBroadcasts) {
    MockWebsocketBridge bridge(/*available=*/true);
    TestHarness h;

    ASSERT_TRUE(h.controller.register_websocket_vendor(&bridge));
    EXPECT_TRUE(h.controller.is_websocket_vendor_registered());
    EXPECT_EQ(bridge.vendor_name(), kObsWebsocketVendorName);
    EXPECT_EQ(bridge.registered_request_count(), ObsHotkeysAndVendor::all_vendor_requests().size());

    // 1. StartRecording -> emits ReplayStarted
    const auto start_resp = bridge.invoke_request("StartRecording");
    EXPECT_TRUE(start_resp.value("ok", false));
    EXPECT_EQ(start_resp.value("engine_state", ""), "RECORDING");

    // 2. GetState
    const auto state_resp = bridge.invoke_request("GetState");
    EXPECT_TRUE(state_resp.value("ok", false));
    EXPECT_EQ(state_resp.value("vendor", ""), kObsWebsocketVendorName);
    EXPECT_EQ(state_resp.value("engine_state", ""), "RECORDING");

    // 3. MarkIn & MarkOut + QuickMark -> emits EventCreated
    const auto mi_resp = bridge.invoke_request("MarkIn", {{"source", "live"}, {"pts_ns", 10'000'000'000LL}});
    EXPECT_TRUE(mi_resp.value("ok", false));
    const auto mo_resp = bridge.invoke_request(
        "MarkOut",
        {{"source", "live"}, {"pts_ns", 14'000'000'000LL}, {"title", "Vendor Mark Goal"}, {"tags", {"Goal"}}});
    EXPECT_TRUE(mo_resp.value("ok", false));
    ASSERT_TRUE(mo_resp.contains("event"));
    const std::string ev_id = mo_resp["event"].value("event_id", "");
    EXPECT_FALSE(ev_id.empty());

    const auto qm_resp = bridge.invoke_request("QuickMark", {{"duration_sec", 8.0}, {"title", "Vendor Quick 8s"}});
    EXPECT_TRUE(qm_resp.value("ok", false));

    // 4. SwitchAngle -> emits AngleSwitched + ChannelStateChanged
    const auto ang_resp = bridge.invoke_request("SwitchAngle", {{"channel", "A"}, {"camera_id", 4}});
    EXPECT_TRUE(ang_resp.value("ok", false));
    EXPECT_EQ(h.player_a.active_camera_id(), 4u);

    // 5. SetSpeed -> emits ChannelStateChanged
    const auto spd_resp = bridge.invoke_request("SetSpeed", {{"channel", "A"}, {"speed", 0.5}});
    EXPECT_TRUE(spd_resp.value("ok", false));
    EXPECT_NEAR(h.player_a.speed(), 0.5, 1e-6);

    // 6. PlayEvent -> emits ReplayStarted + ChannelStateChanged
    const auto play_resp = bridge.invoke_request(
        "PlayEvent",
        {{"event_id", ev_id}, {"channel", "A"}, {"camera_id", 2}, {"speed", 0.75}});
    EXPECT_TRUE(play_resp.value("ok", false));
    EXPECT_EQ(h.player_a.active_camera_id(), 2u);
    EXPECT_NEAR(h.player_a.speed(), 0.75, 1e-6);
    EXPECT_EQ(h.player_a.state(), PlaybackState::Playing);

    // 7. ChannelTransport stop -> emits PlaybackEnded + ChannelStateChanged
    const auto stop_ch_resp = bridge.invoke_request("ChannelTransport", {{"channel", "A"}, {"action", "stop"}});
    EXPECT_TRUE(stop_ch_resp.value("ok", false));
    EXPECT_EQ(h.player_a.state(), PlaybackState::Stopped);

    // 8. StopRecording
    const auto stop_rec_resp = bridge.invoke_request("StopRecording");
    EXPECT_TRUE(stop_rec_resp.value("ok", false));
    EXPECT_EQ(stop_rec_resp.value("engine_state", ""), "IDLE");

    // Verify all 5 required Vendor Events were actively broadcast
    auto count_events = [&](const std::string &type) {
        size_t n = 0;
        for (const auto &ev : bridge.emitted_events()) {
            if (ev.event_type == type) {
                ++n;
            }
        }
        return n;
    };

    EXPECT_GE(count_events("ReplayStarted"), 2u);
    EXPECT_EQ(count_events("EventCreated"), 2u);
    EXPECT_GE(count_events("ChannelStateChanged"), 3u);
    EXPECT_GE(count_events("AngleSwitched"), 1u);
    EXPECT_EQ(count_events("PlaybackEnded"), 1u);
}

TEST(ObsHotkeysAndVendorTest, UnavailableWebsocketBridgeDegradesSafely) {
    MockWebsocketBridge unavailable_bridge(/*available=*/false);
    TestHarness h;

    EXPECT_FALSE(h.controller.register_websocket_vendor(nullptr));
    EXPECT_FALSE(h.controller.register_websocket_vendor(&unavailable_bridge));
    EXPECT_FALSE(h.controller.is_websocket_vendor_registered());

    // Local listeners still receive events even when obs-websocket runtime is absent
    std::vector<std::string> observed;
    h.controller.add_vendor_event_listener(
        [&](const std::string &type, const nlohmann::json & /*data*/) { observed.push_back(type); });

    const auto res = h.controller.trigger_hotkey(HotkeyId::QuickMark10s);
    EXPECT_TRUE(res.ok);
    EXPECT_NE(std::find(observed.begin(), observed.end(), "EventCreated"), observed.end());
    EXPECT_TRUE(unavailable_bridge.emitted_events().empty());
}

} // namespace
} // namespace obs_pro_replay
