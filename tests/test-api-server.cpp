#include "automation/clip-exporter.hpp"
#include "automation/stinger-director.hpp"
#include "control/api-server.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTcpSocket>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace obs_pro_replay {
namespace {

struct RawHttpReply {
    int status_code = 0;
    std::map<std::string, std::string> headers;
    std::string body;
};

void pump_events_until(const std::function<bool()> &pred, int timeout_ms = 3000) {
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < timeout_ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
}

RawHttpReply send_http_request(
    uint16_t port,
    const std::string &method,
    const std::string &target,
    const std::string &body = {},
    const std::map<std::string, std::string> &extra_headers = {}) {
    QTcpSocket client;
    client.connectToHost(QStringLiteral("127.0.0.1"), port);
    pump_events_until([&]() { return client.state() == QAbstractSocket::ConnectedState; });
    EXPECT_EQ(client.state(), QAbstractSocket::ConnectedState);

    std::string raw = method + " " + target + " HTTP/1.1\r\n";
    raw += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    raw += "Content-Type: application/json\r\n";
    raw += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    for (const auto &[k, v] : extra_headers) {
        raw += k + ": " + v + "\r\n";
    }
    raw += "Connection: close\r\n\r\n";
    raw += body;

    client.write(raw.data(), static_cast<qint64>(raw.size()));
    client.flush();

    QByteArray response_buf;
    pump_events_until([&]() {
        response_buf.append(client.readAll());
        return client.state() == QAbstractSocket::UnconnectedState && client.bytesAvailable() == 0;
    });
    response_buf.append(client.readAll());

    RawHttpReply reply{};
    const qsizetype hdr_end = response_buf.indexOf("\r\n\r\n");
    if (hdr_end < 0) {
        return reply;
    }

    const QByteArray hdr_part = response_buf.left(hdr_end);
    const QList<QByteArray> lines = hdr_part.split('\n');
    if (!lines.isEmpty()) {
        const QList<QByteArray> status_parts = lines.first().trimmed().split(' ');
        if (status_parts.size() >= 2) {
            reply.status_code = status_parts[1].toInt();
        }
    }
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines[i].trimmed();
        const qsizetype colon = line.indexOf(':');
        if (colon > 0) {
            const std::string k = QString::fromLatin1(line.left(colon)).trimmed().toLower().toStdString();
            const std::string v = QString::fromUtf8(line.mid(colon + 1)).trimmed().toStdString();
            reply.headers[k] = v;
        }
    }

    const QByteArray body_part = response_buf.mid(hdr_end + 4);
    reply.body.assign(body_part.constData(), static_cast<size_t>(body_part.size()));
    return reply;
}

std::vector<std::string> decode_ws_text_frames(QByteArray &buf) {
    std::vector<std::string> frames;
    while (buf.size() >= 2) {
        const auto *b = reinterpret_cast<const uint8_t *>(buf.constData());
        const uint8_t opcode = b[0] & 0x0Fu;
        uint64_t len = b[1] & 0x7Fu;
        qsizetype offset = 2;
        if (len == 126) {
            if (buf.size() < 4) break;
            len = (static_cast<uint64_t>(b[2]) << 8) | static_cast<uint64_t>(b[3]);
            offset = 4;
        } else if (len == 127) {
            if (buf.size() < 10) break;
            len = 0;
            for (int i = 0; i < 8; ++i) {
                len = (len << 8) | static_cast<uint64_t>(b[2 + i]);
            }
            offset = 10;
        }
        const qsizetype total = offset + static_cast<qsizetype>(len);
        if (buf.size() < total) break;
        if (opcode == 0x1u) {
            frames.emplace_back(buf.constData() + offset, static_cast<size_t>(len));
        }
        buf.remove(0, total);
    }
    return frames;
}

struct TestRuntimeFixture {
    int64_t mock_now_ns = 0;
    MasterClock clock;
    SessionStore store;
    ReplayEngine engine;
    std::array<ChunkIndex, kMaxCameraCount> indices;
    ChannelPlayer player_a;
    ChannelPlayer player_b;
    DualChannelController dual;
    StingerDirector stinger;
    AudioProcessor audio;
    ClipExporter exporter;
    std::filesystem::path chunk_dir;
    std::string sid = "sess_api_test";

    TestRuntimeFixture()
        : clock(MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
                [this]() { return mock_now_ns; })
        , player_a("Replay Output A", &indices[0], &clock, 1)
        , player_b("Replay Output B", &indices[1], &clock, 2)
        , dual(&player_a, &player_b)
        , exporter(&clock, [](const std::vector<std::string> & /*args*/, std::string & /*err*/) { return 0; })
        , chunk_dir(std::filesystem::temp_directory_path() / "obs_pro_replay_api_test_chunks") {
        std::filesystem::create_directories(chunk_dir);
        mock_now_ns = 5'000'000'000LL;
        EXPECT_TRUE(store.open(":memory:"));
        EXPECT_TRUE(store.begin_session(sid, "API Test Session"));

        engine.bind_default_cameras(4);
        engine.attach_master_clock(&clock);
        engine.attach_session_store(&store, sid);
        engine.attach_channel_player(ReplayChannel::A, &player_a);
        engine.attach_channel_player(ReplayChannel::B, &player_b);

        const std::vector<uint8_t> payload(64, 0x42);
        for (uint32_t cam = 1; cam <= 4; ++cam) {
            ChunkWriter writer(
                ChunkWriterConfig{
                    .camera_id = cam,
                    .output_directory = chunk_dir,
                    .chunk_prefix = "cam" + std::to_string(cam) + "_chunk_",
                    .chunk_duration_sec = 2.0,
                    .max_ring_chunks = 10,
                    .write_to_disk = (cam == 1),
                },
                &indices[cam - 1]);
            writer.attach_session_store(&store, sid);
            for (int i = 0; i < 50; ++i) {
                const int64_t pts = i * 100'000'000LL;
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
    }

    ~TestRuntimeFixture() {
        std::error_code ec;
        std::filesystem::remove_all(chunk_dir, ec);
    }

    ApiServerContext make_api_context() {
        ApiServerContext ctx{};
        ctx.clock = &clock;
        ctx.engine = &engine;
        ctx.session_store = &store;
        ctx.dual_controller = &dual;
        ctx.player_a = &player_a;
        ctx.player_b = &player_b;
        ctx.stinger_director = &stinger;
        ctx.audio_processor = &audio;
        ctx.clip_exporter = &exporter;
        for (size_t i = 0; i < kMaxCameraCount; ++i) {
            ctx.camera_indices[i] = &indices[i];
        }
        ctx.session_id = sid;
        ctx.telemetry_provider = []() {
            ApiTelemetrySnapshot tele{};
            tele.disk_free_gb = 128.0;
            tele.disk_total_gb = 512.0;
            tele.estimated_remaining_minutes = 300.0;
            tele.gpu_load_percent = 28.0;
            return tele;
        };
        return ctx;
    }
};

TEST(ApiServerTest, RestStateMarkPlaybackExportAndOnAir409Conflict) {
    TestRuntimeFixture fx;
    ApiServer server;
    server.set_context(fx.make_api_context());

    ApiServerConfig cfg{};
    cfg.bind_address = QStringLiteral("127.0.0.1");
    cfg.port = 0;
    cfg.allow_lan_access = false;
    QString err;
    ASSERT_TRUE(server.start(cfg, &err)) << err.toStdString();
    const uint16_t port = server.bound_port();
    ASSERT_GT(port, 0u);

    // 1. GET /api/v1/state
    const auto state_resp = send_http_request(port, "GET", "/api/v1/state");
    ASSERT_EQ(state_resp.status_code, 200);
    const auto state_json = nlohmann::json::parse(state_resp.body);
    EXPECT_EQ(state_json["engine_state"], "IDLE");
    EXPECT_EQ(state_json["master_timecode"], "00:00:05:00");
    EXPECT_EQ(state_json["cameras"].size(), 4u);

    // 2. POST /api/v1/recording/start
    const auto rec_start = send_http_request(port, "POST", "/api/v1/recording/start", "{}");
    ASSERT_EQ(rec_start.status_code, 200);
    EXPECT_EQ(nlohmann::json::parse(rec_start.body)["engine_state"], "RECORDING");

    // 3. POST /api/v1/mark/quick
    const auto qm = send_http_request(
        port, "POST", "/api/v1/mark/quick",
        R"({"duration_sec":3.0,"source":"live","bank_index":2,"title":"Breakaway Goal","tags":["goal","clutch"]})");
    ASSERT_EQ(qm.status_code, 201);
    const auto qm_json = nlohmann::json::parse(qm.body);
    const std::string event_id = qm_json["event"]["event_id"].get<std::string>();
    ASSERT_FALSE(event_id.empty());
    EXPECT_EQ(qm_json["event"]["bank_index"], 2u);

    // 4. GET /api/v1/events?bank=2&keyword=breakaway
    const auto list_resp = send_http_request(port, "GET", "/api/v1/events?bank=2&keyword=breakaway");
    ASSERT_EQ(list_resp.status_code, 200);
    const auto list_json = nlohmann::json::parse(list_resp.body);
    ASSERT_EQ(list_json["events"].size(), 1u);
    EXPECT_EQ(list_json["events"][0]["event_id"], event_id);

    // 5. PATCH /api/v1/events/{id}
    const auto patch_resp = send_http_request(
        port, "PATCH", "/api/v1/events/" + event_id, R"({"title":"Updated Goal","starred":true})");
    ASSERT_EQ(patch_resp.status_code, 200);
    const auto patch_json = nlohmann::json::parse(patch_resp.body);
    EXPECT_EQ(patch_json["event"]["title"], "Updated Goal");
    EXPECT_TRUE(patch_json["event"]["starred"].get<bool>());

    // 6. POST /api/v1/events/{id}/play + mark Output A ON-AIR
    const auto play_resp = send_http_request(
        port, "POST", "/api/v1/events/" + event_id + "/play", R"({"channel":"A","speed":0.5})");
    ASSERT_EQ(play_resp.status_code, 200);
    EXPECT_DOUBLE_EQ(fx.player_a.speed(), 0.5);

    fx.engine.update_tally_state(true, false, "Replay Program");
    ASSERT_TRUE(fx.engine.is_event_on_air(event_id));

    // 7. DELETE /api/v1/events/{id} MUST return 409 Conflict while ON-AIR!
    const auto del_blocked = send_http_request(port, "DELETE", "/api/v1/events/" + event_id);
    EXPECT_EQ(del_blocked.status_code, 409);
    EXPECT_TRUE(fx.store.get_event(event_id).has_value());

    // Trim while ON-AIR MUST also return 409 Conflict!
    const auto trim_blocked = send_http_request(
        port, "PATCH", "/api/v1/events/" + event_id, R"({"in_pts_ns":2000000000,"out_pts_ns":4000000000})");
    EXPECT_EQ(trim_blocked.status_code, 409);

    // 8. Channel A angle & speed endpoints
    const auto ang_resp = send_http_request(port, "POST", "/api/v1/channel/A/angle", R"({"camera_id":3})");
    ASSERT_EQ(ang_resp.status_code, 200);
    EXPECT_EQ(fx.player_a.active_camera_id(), 3u);

    const auto sp_resp = send_http_request(port, "POST", "/api/v1/channel/A/speed", R"({"speed":0.25})");
    ASSERT_EQ(sp_resp.status_code, 200);
    EXPECT_DOUBLE_EQ(fx.player_a.speed(), 0.25);

    const auto pause_resp = send_http_request(port, "POST", "/api/v1/channel/A/transport", R"({"action":"pause"})");
    ASSERT_EQ(pause_resp.status_code, 200);
    EXPECT_EQ(fx.player_a.state(), PlaybackState::Paused);

    // 9. POST /api/v1/export
    const auto exp_path = std::filesystem::temp_directory_path() / "obs_pro_replay_api_export_test.mov";
    std::filesystem::remove(exp_path);
    std::filesystem::remove(ClipExporter::default_sidecar_path(exp_path));
    const nlohmann::json exp_body{
        {"event_id", event_id},
        {"container", "mov"},
        {"camera_id", 1},
        {"output_path", exp_path.string()},
    };
    const auto exp_resp = send_http_request(port, "POST", "/api/v1/export", exp_body.dump());
    ASSERT_EQ(exp_resp.status_code, 200);
    EXPECT_TRUE(nlohmann::json::parse(exp_resp.body)["ok"].get<bool>());
    EXPECT_TRUE(nlohmann::json::parse(exp_resp.body)["tmcd_embedded"].get<bool>());
    std::filesystem::remove(ClipExporter::default_sidecar_path(exp_path));

    // 10. Take Output A OFF-AIR -> DELETE now succeeds with 200 OK
    fx.engine.update_tally_state(false, false, "Live Program");
    const auto del_ok = send_http_request(port, "DELETE", "/api/v1/events/" + event_id);
    EXPECT_EQ(del_ok.status_code, 200);
    EXPECT_FALSE(fx.store.get_event(event_id).has_value());

    // 11. Stop recording
    const auto rec_stop = send_http_request(port, "POST", "/api/v1/recording/stop", "{}");
    ASSERT_EQ(rec_stop.status_code, 200);
    EXPECT_EQ(nlohmann::json::parse(rec_stop.body)["engine_state"], "IDLE");

    server.stop();
}

TEST(ApiServerTest, LanPinAuthenticationEnforces401AndAllows200) {
    TestRuntimeFixture fx;
    ApiServer server;
    server.set_context(fx.make_api_context());

    // LAN enabled with missing/invalid PIN MUST fail to start
    ApiServerConfig bad_cfg{};
    bad_cfg.allow_lan_access = true;
    bad_cfg.port = 0;
    bad_cfg.pin_code = QStringLiteral("123"); // too short
    QString err;
    EXPECT_FALSE(server.start(bad_cfg, &err));
    EXPECT_FALSE(server.is_running());

    // LAN enabled with valid 4-digit PIN starts cleanly
    ApiServerConfig lan_cfg{};
    lan_cfg.allow_lan_access = true;
    lan_cfg.port = 0;
    lan_cfg.pin_code = QStringLiteral("4829");
    ASSERT_TRUE(server.start(lan_cfg, &err)) << err.toStdString();
    const uint16_t port = server.bound_port();

    // No PIN -> 401 Unauthorized
    const auto no_pin = send_http_request(port, "GET", "/api/v1/state");
    EXPECT_EQ(no_pin.status_code, 401);

    // Wrong PIN -> 401 Unauthorized
    const auto wrong_pin = send_http_request(port, "GET", "/api/v1/state", {}, {{"X-Replay-Pin", "0000"}});
    EXPECT_EQ(wrong_pin.status_code, 401);

    // Valid PIN via X-Replay-Pin header -> 200 OK
    const auto ok_pin = send_http_request(port, "GET", "/api/v1/state", {}, {{"X-Replay-Pin", "4829"}});
    EXPECT_EQ(ok_pin.status_code, 200);

    // Valid PIN via Authorization: Bearer -> 200 OK
    const auto ok_bearer = send_http_request(port, "GET", "/api/v1/state", {}, {{"Authorization", "Bearer 4829"}});
    EXPECT_EQ(ok_bearer.status_code, 200);

    // WebSocket upgrade without PIN -> 401 Unauthorized
    const auto ws_unauth = send_http_request(
        port,
        "GET",
        "/ws",
        {},
        {
            {"Upgrade", "websocket"},
            {"Connection", "Upgrade"},
            {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="},
            {"Sec-WebSocket-Version", "13"},
        });
    EXPECT_EQ(ws_unauth.status_code, 401);

    server.stop();
}

TEST(ApiServerTest, WebSocketHandshakeAndRealtimeBroadcasts) {
    // Verify RFC 6455 known test vector for Sec-WebSocket-Accept
    EXPECT_EQ(
        ApiServer::compute_websocket_accept("dGhlIHNhbXBsZSBub25jZQ=="),
        QByteArray("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));

    TestRuntimeFixture fx;
    ApiServer server;
    server.set_context(fx.make_api_context());

    ApiServerConfig cfg{};
    cfg.bind_address = QStringLiteral("127.0.0.1");
    cfg.port = 0;
    cfg.ws_tick_hz = 20;
    QString err;
    ASSERT_TRUE(server.start(cfg, &err)) << err.toStdString();
    const uint16_t port = server.bound_port();

    QTcpSocket ws;
    ws.connectToHost(QStringLiteral("127.0.0.1"), port);
    pump_events_until([&]() { return ws.state() == QAbstractSocket::ConnectedState; });
    ASSERT_EQ(ws.state(), QAbstractSocket::ConnectedState);

    const QByteArray upgrade_req =
        "GET /ws HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    ws.write(upgrade_req);
    ws.flush();

    QByteArray raw_buf;
    pump_events_until([&]() {
        raw_buf.append(ws.readAll());
        return raw_buf.contains("\r\n\r\n");
    });

    const qsizetype hdr_end = raw_buf.indexOf("\r\n\r\n");
    ASSERT_GT(hdr_end, 0);
    const QByteArray handshake_hdr = raw_buf.left(hdr_end);
    EXPECT_TRUE(handshake_hdr.contains("101 Switching Protocols"));
    EXPECT_TRUE(handshake_hdr.contains("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
    raw_buf.remove(0, hdr_end + 4);

    // Wait for initial timecode_tick frame
    std::vector<std::string> messages;
    pump_events_until([&]() {
        raw_buf.append(ws.readAll());
        auto decoded = decode_ws_text_frames(raw_buf);
        messages.insert(messages.end(), decoded.begin(), decoded.end());
        return !messages.empty();
    });

    ASSERT_FALSE(messages.empty());
    EXPECT_EQ(nlohmann::json::parse(messages.front())["type"], "timecode_tick");

    // Trigger immediate broadcasts: event_added, tally_changed, buffer_warning, proxy_preview
    ReplayEventRecord ev{};
    ev.event_id = "ws-ev-1";
    ev.title = "WS Broadcast Event";
    ev.in_pts_ns = 1'000'000'000LL;
    ev.out_pts_ns = 3'000'000'000LL;
    server.broadcast_event_added(ev);

    OnAirTallyState tally{};
    tally.output_a_on_air = true;
    tally.program_scene_name = "Replay Scene";
    server.broadcast_tally_changed(tally);

    server.broadcast_buffer_warning(QStringLiteral("warning"), QStringLiteral("Low disk space"), 4.2);
    server.push_proxy_preview_frame(1, QByteArray("FAKEJPEG"), QStringLiteral("image/jpeg"), QStringLiteral("00:00:05:00"));

    bool saw_event = false;
    bool saw_tally = false;
    bool saw_warning = false;
    bool saw_preview = false;

    pump_events_until([&]() {
        raw_buf.append(ws.readAll());
        auto decoded = decode_ws_text_frames(raw_buf);
        for (const auto &m : decoded) {
            const auto j = nlohmann::json::parse(m, nullptr, false);
            if (!j.is_object()) continue;
            const std::string t = j.value("type", std::string{});
            if (t == "event_added" && j["event"]["event_id"] == "ws-ev-1") saw_event = true;
            if (t == "tally_changed" && j["tally"]["output_a_on_air"] == true) saw_tally = true;
            if (t == "buffer_warning") saw_warning = true;
            if (t == "proxy_preview" && j["camera_id"] == 1) saw_preview = true;
        }
        return saw_event && saw_tally && saw_warning && saw_preview;
    });

    EXPECT_TRUE(saw_event);
    EXPECT_TRUE(saw_tally);
    EXPECT_TRUE(saw_warning);
    EXPECT_TRUE(saw_preview);

    ws.close();
    server.stop();
}

TEST(ApiServerTest, StaticSpaHostingAndTraversalProtection) {
    const auto temp_dir = std::filesystem::temp_directory_path() / "obs_pro_replay_spa_test";
    std::filesystem::create_directories(temp_dir);
    {
        std::ofstream ofs(temp_dir / "index.html", std::ios::binary | std::ios::trunc);
        ofs << "<!doctype html><html><body>OBS Pro Replay SPA</body></html>";
    }

    ApiServer server;
    ApiServerConfig cfg{};
    cfg.bind_address = QStringLiteral("127.0.0.1");
    cfg.port = 0;
    cfg.static_root = QString::fromStdString(temp_dir.string());
    ASSERT_TRUE(server.start(cfg));
    const uint16_t port = server.bound_port();

    const auto root_resp = send_http_request(port, "GET", "/");
    EXPECT_EQ(root_resp.status_code, 200);
    EXPECT_NE(root_resp.body.find("OBS Pro Replay SPA"), std::string::npos);

    const auto spa_route = send_http_request(port, "GET", "/operator");
    EXPECT_EQ(spa_route.status_code, 200);
    EXPECT_NE(spa_route.body.find("OBS Pro Replay SPA"), std::string::npos);

    const auto traversal = send_http_request(port, "GET", "/../../etc/passwd");
    EXPECT_EQ(traversal.status_code, 403);

    server.stop();
    std::filesystem::remove_all(temp_dir);

    // Also verify embedded Qt resource fallback (:/web-ui/index.html) when static_root is empty
    ApiServerConfig embedded_cfg{};
    embedded_cfg.bind_address = QStringLiteral("127.0.0.1");
    embedded_cfg.port = 0;
    ASSERT_TRUE(server.start(embedded_cfg));
    const auto embedded_resp = send_http_request(server.bound_port(), "GET", "/");
    EXPECT_EQ(embedded_resp.status_code, 200);
    EXPECT_NE(embedded_resp.body.find("OBS Pro Replay"), std::string::npos);
    server.stop();
}

} // namespace
} // namespace obs_pro_replay
