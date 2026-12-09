#include "core/master-clock.hpp"
#include "core/plugin-settings.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"
#include "ui/replay-dock.hpp"
#include "ui/settings-dialog.hpp"

#include <QCoreApplication>

#include <gtest/gtest.h>

#include <array>
#include <vector>

namespace obs_pro_replay {
namespace {

TEST(QtUiHeadlessTest, ReplayDockInstantiationSignalsTallyAndCrashRecovery) {
    int64_t mock_now_ns = 0;
    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
        [&]() { return mock_now_ns; });
    mock_now_ns = 12'000'000'000LL;

    SessionStore store;
    ASSERT_TRUE(store.open(":memory:"));

    // Seed a dirty (uncleanly shut down) session with 1 persisted event so recovery banner shows up
    ASSERT_TRUE(store.begin_session("dirty_sess_prev", "Previous Crashed Match"));
    ReplayEventRecord prev_ev{};
    prev_ev.session_id = "dirty_sess_prev";
    prev_ev.bank_index = 1;
    prev_ev.title = "Recovered Clutch";
    prev_ev.in_pts_ns = 1'000'000'000LL;
    prev_ev.out_pts_ns = 3'000'000'000LL;
    prev_ev.in_timecode = "00:00:01:00";
    prev_ev.out_timecode = "00:00:03:00";
    ASSERT_TRUE(store.create_event(prev_ev).has_value());
    ASSERT_TRUE(store.has_unclean_shutdown());

    const std::string active_sid = "live_sess_dock";
    ASSERT_TRUE(store.begin_session(active_sid, "Current Match"));

    ChunkIndex cam1_idx;
    ChunkWriter writer(
        ChunkWriterConfig{
            .camera_id = 1,
            .chunk_duration_sec = 2.0,
            .max_ring_chunks = 10,
            .write_to_disk = false,
        },
        &cam1_idx);
    writer.attach_session_store(&store, active_sid);

    const std::vector<uint8_t> payload(32, 0x11);
    for (int i = 0; i < 60; ++i) {
        const int64_t pts = 6'000'000'000LL + i * 100'000'000LL;
        writer.write_packet(EncodedPacket{
            .master_pts_ns = pts,
            .timecode = clock.pts_to_timecode(pts),
            .is_keyframe = (i % 5 == 0),
            .data = payload,
        });
    }
    writer.flush();

    ChannelPlayer player_a("Replay Output A", &cam1_idx, &clock, 1);
    ChannelPlayer player_b("Replay Output B", &cam1_idx, &clock, 2);
    DualChannelController dual(&player_a, &player_b);
    AudioProcessor audio;

    ReplayEngine engine;
    engine.bind_default_cameras(4);
    engine.attach_master_clock(&clock);
    engine.attach_session_store(&store, active_sid);
    engine.attach_camera_index(1, &cam1_idx);
    engine.attach_channel_player(ReplayChannel::A, &player_a);

    ReplayDock dock;
    ReplayDockContext ctx{};
    ctx.clock = &clock;
    ctx.engine = &engine;
    ctx.session_store = &store;
    ctx.dual_controller = &dual;
    ctx.player_a = &player_a;
    ctx.player_b = &player_b;
    ctx.audio_processor = &audio;
    ctx.session_id = active_sid;
    ctx.telemetry_provider = []() {
        ApiTelemetrySnapshot t{};
        t.disk_free_gb = 215.4;
        t.estimated_remaining_minutes = 410.0;
        t.gpu_load_percent = 47.0;
        t.camera_telemetry = {
            CameraDropTelemetry{.camera_id = 1, .dropped_frames = 0, .health = PacerHealth::Healthy},
            CameraDropTelemetry{.camera_id = 2, .dropped_frames = 2, .health = PacerHealth::Degraded},
        };
        return t;
    };
    ctx.recovery_handler = [&]() {
        return store.recover_session("dirty_sess_prev");
    };
    dock.set_context(std::move(ctx));
    dock.set_dirty_session_available(true);
    dock.refresh_all();

    EXPECT_EQ(dock.timecode_text(), QStringLiteral("00:00:12:00"));
    EXPECT_EQ(dock.gpu_load_percent(), 47);
    EXPECT_TRUE(dock.disk_status_text().contains(QStringLiteral("215.4 GB")));
    EXPECT_TRUE(dock.is_recovery_banner_visible());
    EXPECT_FALSE(dock.is_channel_a_on_air());

    // Capture dock signals
    bool rec_signal_val = false;
    int rec_signal_count = 0;
    double qm_duration = 0.0;
    double selected_speed = 0.0;
    int settings_clicked = 0;
    bool recovery_ok = false;
    int recovered_count = 0;

    QObject::connect(&dock, &ReplayDock::recordingToggled, [&](bool rec) {
        rec_signal_val = rec;
        ++rec_signal_count;
    });
    QObject::connect(&dock, &ReplayDock::quickMarkTriggered, [&](double sec) { qm_duration = sec; });
    QObject::connect(&dock, &ReplayDock::speedSelected, [&](double sp) { selected_speed = sp; });
    QObject::connect(&dock, &ReplayDock::openSettingsRequested, [&]() { ++settings_clicked; });
    QObject::connect(&dock, &ReplayDock::crashRecoveryCompleted, [&](bool ok, int count) {
        recovery_ok = ok;
        recovered_count = count;
    });

    // Recording toggle
    dock.click_recording_toggle();
    EXPECT_EQ(engine.state(), EngineState::Recording);
    EXPECT_EQ(rec_signal_count, 1);
    EXPECT_TRUE(rec_signal_val);
    EXPECT_TRUE(dock.is_recording_checked());

    // Quick Mark -5s -> creates event and populates compact table
    dock.click_quick_mark(5.0);
    EXPECT_DOUBLE_EQ(qm_duration, 5.0);
    EXPECT_EQ(dock.event_row_count(), 1);

    // Speed preset 0.50x
    dock.click_speed_preset(0.50);
    EXPECT_DOUBLE_EQ(selected_speed, 0.50);
    EXPECT_DOUBLE_EQ(player_a.speed(), 0.50);

    // On-Air Tally reflection
    engine.update_tally_state(true, false, "Replay Scene");
    dock.refresh_all();
    EXPECT_TRUE(dock.is_channel_a_on_air());
    EXPECT_FALSE(dock.is_channel_b_on_air());

    // Open Settings signal
    dock.click_open_settings();
    EXPECT_EQ(settings_clicked, 1);

    // One-click Crash Recovery
    dock.click_crash_recovery();
    EXPECT_TRUE(recovery_ok);
    EXPECT_EQ(recovered_count, 1);
    EXPECT_FALSE(dock.is_recovery_banner_visible());
}

TEST(QtUiHeadlessTest, SettingsDialogTabsLanPinValidationAndApplySignal) {
    PluginSettings initial = PluginSettings::make_default();
    SettingsDialogOptions opts{};
    opts.available_video_sources = {QStringLiteral("Cam 1 SDI"), QStringLiteral("Cam 2 NDI")};
    opts.available_audio_sources = {QStringLiteral("Mixer Main")};
    opts.available_scenes = {QStringLiteral("Live"), QStringLiteral("Replay")};
    opts.available_transitions = {QStringLiteral("Replay Intro Stinger"), QStringLiteral("Replay Outro Stinger")};

    SettingsDialog dlg(initial, opts);
    EXPECT_EQ(dlg.tab_count(), 4);

    int applied_count = 0;
    PluginSettings applied_settings{};
    QObject::connect(&dlg, &SettingsDialog::settingsApplied, [&](const PluginSettings &s) {
        ++applied_count;
        applied_settings = s;
    });

    // Default localhost config is valid
    QString err;
    EXPECT_TRUE(dlg.validate_settings(&err));

    // Enabling LAN without a 4-6 digit PIN MUST fail validation and NOT emit settingsApplied
    dlg.set_lan_access_enabled(true);
    dlg.set_pin_code(QStringLiteral(""));
    EXPECT_FALSE(dlg.validate_settings(&err));
    EXPECT_FALSE(dlg.apply_settings());
    EXPECT_EQ(applied_count, 0);
    EXPECT_FALSE(dlg.validation_error_text().isEmpty());

    // 3-digit PIN is still rejected
    dlg.set_pin_code(QStringLiteral("123"));
    EXPECT_FALSE(dlg.apply_settings());
    EXPECT_EQ(applied_count, 0);

    // Valid 4-digit PIN + camera sync offset + Mode B custom hardware + OSC settings succeeds and emits settingsApplied
    dlg.set_pin_code(QStringLiteral("2468"));
    dlg.set_listen_port(9123);
    dlg.set_osc_enabled(true);
    dlg.set_osc_port(18422);
    dlg.set_camera_sync_offset(2, -120);
    dlg.set_encoder_mode(EncoderProfileMode::CustomHardware);

    EXPECT_TRUE(dlg.validate_settings(&err));
    EXPECT_TRUE(dlg.apply_settings());
    EXPECT_EQ(applied_count, 1);
    EXPECT_TRUE(applied_settings.network.allow_lan_access);
    EXPECT_EQ(applied_settings.network.pin_code, "2468");
    EXPECT_EQ(applied_settings.network.port, 9123u);
    EXPECT_TRUE(applied_settings.osc_hid.osc_enabled);
    EXPECT_EQ(applied_settings.osc_hid.osc_port, 18422u);
    EXPECT_EQ(applied_settings.encoder.mode, EncoderProfileMode::CustomHardware);
    ASSERT_GE(applied_settings.cameras.size(), 2u);
    EXPECT_EQ(applied_settings.cameras[1].sync_offset_ms, -120);
}

} // namespace
} // namespace obs_pro_replay
