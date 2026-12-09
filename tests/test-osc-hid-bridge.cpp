#include "control/obs-hotkeys.hpp"
#include "control/osc-hid-bridge.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/channel-player.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QUdpSocket>

#include <gtest/gtest.h>

#include <array>
#include <functional>
#include <vector>

namespace obs_pro_replay {
namespace {

void pump_events_until(const std::function<bool()> &pred, int timeout_ms = 2000) {
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < timeout_ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
}

struct OscHidHarness {
    int64_t mock_now_ns = 30'000'000'000LL;
    MasterClock clock;
    SessionStore store;
    std::string session_id = "sess_phase5_osc_hid";
    std::array<ChunkIndex, kMaxCameraCount> indices;
    ChannelPlayer player_a;
    ChannelPlayer player_b;
    DualChannelController dual;
    ReplayEngine engine;
    ObsHotkeysAndVendor controller;
    OscHidBridge bridge;

    OscHidHarness()
        : clock(
              MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
              [this]() { return mock_now_ns; })
        , player_a("Replay Output A", &indices[0], &clock, 1)
        , player_b("Replay Output B", &indices[1], &clock, 2)
        , dual(&player_a, &player_b) {
        EXPECT_TRUE(store.open(":memory:"));
        EXPECT_TRUE(store.begin_session(session_id, "Phase 5 OSC/HID Test"));

        const std::vector<uint8_t> payload(32, 0x33);
        for (uint32_t cam = 1; cam <= 4; ++cam) {
            ChunkWriter writer(
                ChunkWriterConfig{
                    .camera_id = cam,
                    .chunk_duration_sec = 2.0,
                    .max_ring_chunks = 20,
                    .write_to_disk = false,
                },
                &indices[cam - 1]);
            writer.attach_session_store(&store, session_id);
            for (int i = 0; i < 200; ++i) {
                const int64_t pts = 10'000'000'000LL + i * 100'000'000LL; // 10.0s .. 29.9s (10 fps -> 100ms/frame)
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

        engine.bind_default_cameras(4);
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
        for (size_t i = 0; i < 4; ++i) {
            ctx.camera_indices[i] = &indices[i];
        }
        ctx.session_id = session_id;
        controller.set_context(std::move(ctx), /*attach_engine_hooks=*/true);

        bridge.set_engine(&engine);
        bridge.set_hotkey_controller(&controller);

        // Position both players near middle of buffer (20.0s)
        EXPECT_TRUE(dual.seek_to_pts(ReplayChannel::A, 20'000'000'000LL).has_value());
        EXPECT_TRUE(dual.seek_to_pts(ReplayChannel::B, 20'000'000'000LL).has_value());
    }
};

TEST(OscHidBridgeTest, ParsesSingleOscMessagesAndBundlesAndRejectsMalformedPackets) {
    const QByteArray msg_speed = OscHidBridge::encode_osc_message("/replay/A/speed", {0.5f});
    const QByteArray msg_jog = OscHidBridge::encode_osc_message("/replay/B/jog", {int32_t{-1}});
    const QByteArray msg_quick = OscHidBridge::encode_osc_message("/replay/mark/quick", {int32_t{15}});

    std::vector<OscMessage> parsed;
    ASSERT_TRUE(OscHidBridge::parse_osc_packet(msg_speed, parsed));
    ASSERT_EQ(parsed.size(), 1u);
    EXPECT_EQ(parsed[0].address, "/replay/A/speed");
    ASSERT_EQ(parsed[0].args.size(), 1u);
    EXPECT_FLOAT_EQ(std::get<float>(parsed[0].args[0]), 0.5f);

    const QByteArray bundle = OscHidBridge::encode_osc_bundle({msg_speed, msg_jog, msg_quick});
    std::vector<OscMessage> bundle_msgs;
    ASSERT_TRUE(OscHidBridge::parse_osc_packet(bundle, bundle_msgs));
    ASSERT_EQ(bundle_msgs.size(), 3u);
    EXPECT_EQ(bundle_msgs[0].address, "/replay/A/speed");
    EXPECT_EQ(bundle_msgs[1].address, "/replay/B/jog");
    EXPECT_EQ(std::get<int32_t>(bundle_msgs[1].args[0]), -1);
    EXPECT_EQ(bundle_msgs[2].address, "/replay/mark/quick");
    EXPECT_EQ(std::get<int32_t>(bundle_msgs[2].args[0]), 15);

    // Malformed packets must fail safely
    std::vector<OscMessage> bad;
    EXPECT_FALSE(OscHidBridge::parse_osc_packet(QByteArray(), bad));
    EXPECT_FALSE(OscHidBridge::parse_osc_packet(QByteArray("not_an_osc_path"), bad));
    EXPECT_FALSE(OscHidBridge::parse_osc_packet(QByteArray("/replay/A/speed\0,f\0\0\x01", 21), bad));
}

TEST(OscHidBridgeTest, UdpOscListenerReceivesRealDatagramsAndRoutesCommands) {
    OscHidHarness h;

    OscHidSettings cfg{};
    cfg.osc_enabled = true;
    cfg.osc_listen_address = "127.0.0.1";
    cfg.osc_port = 0; // Let OS assign a free ephemeral UDP port for collision-free testing
    cfg.coalesce_interval_ms = 25;

    QString err;
    ASSERT_TRUE(h.bridge.start(cfg, &err)) << err.toStdString();
    ASSERT_TRUE(h.bridge.is_osc_listening());
    const uint16_t port = h.bridge.bound_osc_port();
    ASSERT_GT(port, 0u);

    QUdpSocket sender;
    const auto send_osc = [&](const std::string &addr, const std::vector<OscArg> &args) {
        const QByteArray pkt = OscHidBridge::encode_osc_message(addr, args);
        ASSERT_EQ(sender.writeDatagram(pkt, QHostAddress::LocalHost, port), pkt.size());
    };

    const int64_t pts_a_before = h.player_a.snapshot().current_pts_ns;

    send_osc("/replay/A/speed", {0.5f});
    send_osc("/replay/B/speed", {0.75f});
    send_osc("/replay/A/jog", {int32_t{1}});
    send_osc("/replay/A/jog", {int32_t{1}});
    send_osc("/replay/mark/quick", {int32_t{10}});

    pump_events_until([&]() {
        return h.bridge.stats().osc_messages_parsed >= 5 &&
               h.bridge.stats().jog_commands_dispatched >= 1 &&
               h.bridge.stats().speed_commands_dispatched >= 2;
    });

    EXPECT_NEAR(h.player_a.speed(), 0.5, 1e-4);
    EXPECT_NEAR(h.player_b.speed(), 0.75, 1e-4);
    // 2 frames forward at 10 fps = +200ms
    EXPECT_EQ(h.player_a.snapshot().current_pts_ns, pts_a_before + 200'000'000LL);
    EXPECT_EQ(h.store.list_events(EventFilter{.session_id = h.session_id}).size(), 1u);

    // Test /replay/A/shuttle [-2.0] via UDP
    const int64_t pts_before_shuttle = h.player_a.snapshot().current_pts_ns;
    send_osc("/replay/A/shuttle", {-2.0f});
    pump_events_until([&]() { return h.bridge.stats().shuttle_commands_dispatched >= 1; });
    EXPECT_LT(h.player_a.snapshot().current_pts_ns, pts_before_shuttle);

    h.bridge.stop();
    EXPECT_FALSE(h.bridge.is_osc_listening());
}

TEST(OscHidBridgeTest, CoalescesHighFrequencyJogPulsesAndTBarSpeedUpdates) {
    OscHidHarness h;
    // Do NOT start timer so we test exact single-window coalescing deterministically via flush_coalesced()
    const int64_t start_pts = h.player_a.snapshot().current_pts_ns;
    const uint64_t cmds_before = h.engine.processed_command_count();

    // 15 forward (+1) + 5 backward (-1) jog pulses within one coalesce cycle -> net +10 frames (1 single command!)
    for (int i = 0; i < 15; ++i) {
        ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/jog", {int32_t{1}})));
    }
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/jog", {int32_t{-1}})));
    }

    // 30 rapid T-Bar speed updates ending at 0.33f -> 1 single SetSpeed command with 0.33f!
    for (int i = 0; i < 29; ++i) {
        const float sample = 0.25f + static_cast<float>(i) * 0.02f;
        ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/speed", {sample})));
    }
    ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/speed", {0.33f})));

    // Before flush: zero commands dispatched to Command Bus
    EXPECT_EQ(h.engine.processed_command_count(), cmds_before);

    const size_t dispatched = h.bridge.flush_coalesced();
    EXPECT_EQ(dispatched, 2u); // Exactly 1 coalesced FrameStep + 1 coalesced SetSpeed!
    EXPECT_EQ(h.bridge.stats().jog_inputs_received, 20u);
    EXPECT_EQ(h.bridge.stats().jog_commands_dispatched, 1u);
    EXPECT_EQ(h.bridge.stats().speed_inputs_received, 30u);
    EXPECT_EQ(h.bridge.stats().speed_commands_dispatched, 1u);

    // +10 frames at 10 fps = +1.0s
    EXPECT_EQ(h.player_a.snapshot().current_pts_ns, start_pts + 1'000'000'000LL);
    EXPECT_NEAR(h.player_a.speed(), 0.33, 1e-4);

    // Equal opposite jog pulses (+1 and -1) cancel out to 0 -> 0 commands dispatched
    ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/jog", {int32_t{1}})));
    ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/jog", {int32_t{-1}})));
    EXPECT_EQ(h.bridge.flush_coalesced(), 0u);

    // T-Bar at 0.0 pauses playback
    ASSERT_TRUE(h.dual.play(ReplayChannel::A));
    EXPECT_EQ(h.player_a.state(), PlaybackState::Playing);
    ASSERT_TRUE(h.bridge.process_osc_datagram(OscHidBridge::encode_osc_message("/replay/A/speed", {0.0f})));
    EXPECT_EQ(h.bridge.flush_coalesced(), 1u);
    EXPECT_EQ(h.player_a.state(), PlaybackState::Paused);
}

TEST(OscHidBridgeTest, HidShuttleProMappingWraparoundJogDetentsAndButtonDebounce) {
    OscHidHarness h;

    // Raw 5-byte ShuttlePRO v2 report parsing checks
    const uint8_t invalid_short[3] = {0, 0, 0};
    EXPECT_FALSE(OscHidBridge::parse_shuttle_pro_v2_report(invalid_short, sizeof(invalid_short)).has_value());
    const uint8_t invalid_detent[5] = {static_cast<uint8_t>(12), 0, 0, 0, 0};
    EXPECT_FALSE(OscHidBridge::parse_shuttle_pro_v2_report(invalid_detent, sizeof(invalid_detent)).has_value());

    // Wrapping 8-bit jog counter arithmetic
    EXPECT_EQ(OscHidBridge::compute_wrapping_jog_delta(255, 0), 1);
    EXPECT_EQ(OscHidBridge::compute_wrapping_jog_delta(0, 255), -1);
    EXPECT_EQ(OscHidBridge::compute_wrapping_jog_delta(250, 5), 11);
    EXPECT_EQ(OscHidBridge::compute_wrapping_jog_delta(5, 250), -11);

    // Initialize baseline HID report at jog_counter = 254
    const int64_t pts_start = h.player_a.snapshot().current_pts_ns;
    const uint8_t init_pkt[5] = {0, 254, 0, 0x00, 0x00};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(init_pkt, sizeof(init_pkt), 1000));

    // Rotate jog across uint8 wraparound: 254 -> 255 -> 0 -> 1 (+3 net frames coalesced!)
    const uint8_t jog1[5] = {0, 255, 0, 0x00, 0x00};
    const uint8_t jog2[5] = {0, 0, 0, 0x00, 0x00};
    const uint8_t jog3[5] = {0, 1, 0, 0x00, 0x00};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(jog1, sizeof(jog1), 1005));
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(jog2, sizeof(jog2), 1010));
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(jog3, sizeof(jog3), 1015));

    EXPECT_EQ(h.bridge.flush_coalesced(), 1u);
    EXPECT_EQ(h.player_a.snapshot().current_pts_ns, pts_start + 300'000'000LL);

    // Shuttle ring detent +2 (maps to +0.50x forward playback in default ShuttlePRO v2 profile)
    const uint8_t shuttle_fwd[5] = {2, 1, 0, 0x00, 0x00};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(shuttle_fwd, sizeof(shuttle_fwd), 1020));
    EXPECT_EQ(h.bridge.flush_coalesced(), 1u);
    EXPECT_EQ(h.player_a.state(), PlaybackState::Playing);
    EXPECT_NEAR(h.player_a.speed(), 0.50, 1e-4);

    // Return shuttle ring to center detent 0 -> pauses playback
    const uint8_t shuttle_zero[5] = {0, 1, 0, 0x00, 0x00};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(shuttle_zero, sizeof(shuttle_zero), 1040));
    EXPECT_EQ(h.bridge.flush_coalesced(), 1u);
    EXPECT_EQ(h.player_a.state(), PlaybackState::Paused);

    // Programmable button 2 (bit 2 = 0x04 -> QuickMark5s) & button 10 (bit 10 -> SwitchAngleA2)
    // Press btn 2 at t=2000ms -> triggers QuickMark5s
    const uint8_t btn2_down[5] = {0, 1, 0, 0x04, 0x00};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn2_down, sizeof(btn2_down), 2000));
    EXPECT_EQ(h.store.list_events(EventFilter{.session_id = h.session_id}).size(), 1u);

    // Holding btn 2 down at t=2050ms does NOT re-trigger
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn2_down, sizeof(btn2_down), 2050));
    EXPECT_EQ(h.store.list_events(EventFilter{.session_id = h.session_id}).size(), 1u);

    // Release and bounce within 35ms debounce window (2010ms) -> ignored
    const uint8_t btn_up[5] = {0, 1, 0, 0x00, 0x00};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn_up, sizeof(btn_up), 2005));
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn2_down, sizeof(btn2_down), 2015));
    EXPECT_EQ(h.store.list_events(EventFilter{.session_id = h.session_id}).size(), 1u);

    // Release and press again after debounce window (2100ms) -> triggers second QuickMark5s
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn_up, sizeof(btn_up), 2060));
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn2_down, sizeof(btn2_down), 2100));
    EXPECT_EQ(h.store.list_events(EventFilter{.session_id = h.session_id}).size(), 2u);

    // Press button 10 (bit 10 = byte4 bit 2 = 0x04 -> SwitchAngleA2)
    const uint8_t btn10_down[5] = {0, 1, 0, 0x00, 0x04};
    ASSERT_TRUE(h.bridge.feed_raw_shuttle_pro_report(btn10_down, sizeof(btn10_down), 2200));
    EXPECT_EQ(h.player_a.active_camera_id(), 2u);
}

} // namespace
} // namespace obs_pro_replay
