#include "control/api-server.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>

namespace obs_pro_replay {

namespace {

constexpr const char *kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

bool is_loopback_string(const QString &addr) {
    const QString trimmed = addr.trimmed().toLower();
    return trimmed.isEmpty() || trimmed == QStringLiteral("127.0.0.1") ||
           trimmed == QStringLiteral("localhost") || trimmed == QStringLiteral("::1");
}

nlohmann::json parse_json_body(const QByteArray &body) {
    if (body.trimmed().isEmpty()) {
        return nlohmann::json::object();
    }
    auto parsed = nlohmann::json::parse(body.constData(), body.constData() + body.size(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return nlohmann::json::object();
    }
    return parsed;
}

MarkSource parse_mark_source(const nlohmann::json &body) {
    const std::string src = body.value("source", std::string{"live"});
    if (src == "playhead" || src == "position" || src == "position_bar") {
        return MarkSource::Playhead;
    }
    return MarkSource::Live;
}

std::vector<std::string> parse_string_array(const nlohmann::json &j, const char *key) {
    std::vector<std::string> out;
    if (j.contains(key) && j[key].is_array()) {
        for (const auto &item : j[key]) {
            if (item.is_string()) {
                out.push_back(item.get<std::string>());
            }
        }
    }
    return out;
}

bool parse_bool_query(const QString &val) {
    const QString lower = val.trimmed().toLower();
    return lower == QStringLiteral("1") || lower == QStringLiteral("true") || lower == QStringLiteral("yes");
}

} // namespace

bool ApiServerConfig::requires_auth() const {
    return allow_lan_access || !is_loopback_string(bind_address);
}

QString ApiServerConfig::effective_bind_address() const {
    if (allow_lan_access) {
        if (is_loopback_string(bind_address)) {
            return QStringLiteral("0.0.0.0");
        }
        return bind_address.trimmed();
    }
    return QStringLiteral("127.0.0.1");
}

ApiServerConfig ApiServerConfig::from_network_settings(const NetworkApiSettings &net) {
    ApiServerConfig cfg{};
    cfg.bind_address = QString::fromStdString(net.listen_address);
    cfg.port = net.port;
    cfg.allow_lan_access = net.allow_lan_access;
    cfg.pin_code = QString::fromStdString(net.pin_code);
    cfg.auth_token = QString::fromStdString(net.auth_token);
    cfg.ws_tick_hz = std::clamp(net.ws_tick_hz, 10u, 30u);
    cfg.static_root = QString::fromStdString(net.web_ui_root);
    return cfg;
}

ApiServer::ApiServer(QObject *parent)
    : QObject(parent)
    , server_(this)
    , tick_timer_(this) {
    connect(&server_, &QTcpServer::newConnection, this, &ApiServer::on_new_connection);
    connect(&tick_timer_, &QTimer::timeout, this, &ApiServer::on_tick_timer);
}

ApiServer::~ApiServer() {
    stop();
}

void ApiServer::set_context(ApiServerContext context) {
    context_ = std::move(context);
    if (context_.engine != nullptr) {
        const auto tally = context_.engine->tally_state();
        last_tally_a_ = tally.output_a_on_air;
        last_tally_b_ = tally.output_b_on_air;
    }
}

void ApiServer::set_static_root(const QString &path) {
    config_.static_root = path;
}

bool ApiServer::start(const ApiServerConfig &config, QString *error_out) {
    stop();

    if (config.requires_auth()) {
        const std::string pin_std = config.pin_code.toStdString();
        if (!NetworkApiSettings::is_valid_pin(pin_std)) {
            if (error_out != nullptr) {
                *error_out = QStringLiteral("LAN access requires a 4 to 6 digit numeric PIN code.");
            }
            return false;
        }
    }

    const QString effective_addr = config.effective_bind_address();
    QHostAddress host_addr;
    if (effective_addr == QStringLiteral("0.0.0.0")) {
        host_addr = QHostAddress::AnyIPv4;
    } else if (effective_addr == QStringLiteral("127.0.0.1") || effective_addr == QStringLiteral("localhost")) {
        host_addr = QHostAddress::LocalHost;
    } else if (!host_addr.setAddress(effective_addr)) {
        if (error_out != nullptr) {
            *error_out = QStringLiteral("Invalid bind IP address: %1").arg(effective_addr);
        }
        return false;
    }

    if (!server_.listen(host_addr, config.port)) {
        if (error_out != nullptr) {
            *error_out = server_.errorString();
        }
        return false;
    }

    config_ = config;
    config_.ws_tick_hz = std::clamp(config_.ws_tick_hz, 10u, 30u);

    const int interval_ms = std::max(33, static_cast<int>(1000u / config_.ws_tick_hz));
    tick_timer_.start(interval_ms);

    emit serverStarted(base_url());
    return true;
}

void ApiServer::stop() {
    tick_timer_.stop();

    const auto sockets = connections_.keys();
    connections_.clear();
    for (QTcpSocket *sock : sockets) {
        if (sock != nullptr) {
            sock->disconnect(this);
            sock->close();
            sock->deleteLater();
        }
    }

    if (server_.isListening()) {
        server_.close();
        emit serverStopped();
    }
}

bool ApiServer::is_running() const noexcept {
    return server_.isListening();
}

uint16_t ApiServer::bound_port() const noexcept {
    return server_.isListening() ? server_.serverPort() : 0;
}

QString ApiServer::bound_address() const {
    if (!server_.isListening()) {
        return {};
    }
    return server_.serverAddress().toString();
}

QString ApiServer::base_url() const {
    if (!server_.isListening()) {
        return {};
    }
    QString host = server_.serverAddress().toString();
    if (host == QStringLiteral("0.0.0.0") || host == QStringLiteral("::")) {
        host = QStringLiteral("127.0.0.1");
        const auto all_addrs = QNetworkInterface::allAddresses();
        for (const QHostAddress &addr : all_addrs) {
            if (addr.protocol() == QAbstractSocket::IPv4Protocol && !addr.isLoopback()) {
                host = addr.toString();
                break;
            }
        }
    }
    return QStringLiteral("http://%1:%2").arg(host).arg(server_.serverPort());
}

size_t ApiServer::websocket_client_count() const noexcept {
    size_t count = 0;
    for (auto it = connections_.cbegin(); it != connections_.cend(); ++it) {
        if (it.value().is_websocket) {
            ++count;
        }
    }
    return count;
}

QByteArray ApiServer::compute_websocket_accept(const QByteArray &client_key) {
    QByteArray combined = client_key.trimmed();
    combined.append(kWsGuid);
    const QByteArray sha1 = QCryptographicHash::hash(combined, QCryptographicHash::Sha1);
    return sha1.toBase64();
}

void ApiServer::on_new_connection() {
    while (server_.hasPendingConnections()) {
        QTcpSocket *socket = server_.nextPendingConnection();
        if (socket == nullptr) {
            continue;
        }
        connections_.insert(socket, ConnectionState{});
        connect(socket, &QTcpSocket::readyRead, this, &ApiServer::on_socket_ready_read);
        connect(socket, &QTcpSocket::disconnected, this, &ApiServer::on_socket_disconnected);
    }
}

void ApiServer::on_socket_ready_read() {
    auto *socket = qobject_cast<QTcpSocket *>(sender());
    if (socket == nullptr || !connections_.contains(socket)) {
        return;
    }

    auto &conn = connections_[socket];
    conn.buffer.append(socket->readAll());

    if (conn.is_websocket) {
        process_websocket_buffer(socket, conn);
    } else {
        process_http_buffer(socket, conn);
    }
}

void ApiServer::on_socket_disconnected() {
    auto *socket = qobject_cast<QTcpSocket *>(sender());
    if (socket == nullptr) {
        return;
    }
    connections_.remove(socket);
    socket->deleteLater();
}

void ApiServer::process_http_buffer(QTcpSocket *socket, ConnectionState &conn) {
    HttpRequest req{};
    bool malformed = false;
    if (!try_parse_http_request(conn.buffer, req, malformed)) {
        if (malformed) {
            send_http_response(socket, json_response(400, {{"error", "bad_request"}}));
            socket->disconnectFromHost();
        }
        return;
    }

    handle_http_request(socket, conn, req);
}

bool ApiServer::try_parse_http_request(QByteArray &buffer, HttpRequest &out_req, bool &malformed) const {
    malformed = false;
    const qsizetype header_end = buffer.indexOf("\r\n\r\n");
    if (header_end < 0) {
        if (buffer.size() > 65536) {
            malformed = true;
        }
        return false;
    }

    const QByteArray header_block = buffer.left(header_end);
    const QList<QByteArray> lines = header_block.split('\n');
    if (lines.isEmpty()) {
        malformed = true;
        return false;
    }

    const QByteArray req_line = lines.first().trimmed();
    const QList<QByteArray> parts = req_line.split(' ');
    if (parts.size() < 2) {
        malformed = true;
        return false;
    }

    out_req = HttpRequest{};
    out_req.method = QString::fromLatin1(parts[0]).toUpper();
    out_req.raw_target = QString::fromUtf8(parts[1]);

    const qsizetype q_pos = out_req.raw_target.indexOf('?');
    if (q_pos >= 0) {
        out_req.path = url_decode(out_req.raw_target.left(q_pos));
        const QString query_str = out_req.raw_target.mid(q_pos + 1);
        const QStringList pairs = query_str.split('&', Qt::SkipEmptyParts);
        for (const QString &pair : pairs) {
            const qsizetype eq = pair.indexOf('=');
            if (eq >= 0) {
                out_req.query_params.insert(url_decode(pair.left(eq)), url_decode(pair.mid(eq + 1)));
            } else {
                out_req.query_params.insert(url_decode(pair), QString{});
            }
        }
    } else {
        out_req.path = url_decode(out_req.raw_target);
    }

    qsizetype content_length = 0;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines[i].trimmed();
        if (line.isEmpty()) {
            continue;
        }
        const qsizetype colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        const QString key = QString::fromLatin1(line.left(colon)).trimmed().toLower();
        const QString val = QString::fromUtf8(line.mid(colon + 1)).trimmed();
        out_req.headers.insert(key, val);
        if (key == QStringLiteral("content-length")) {
            bool ok = false;
            const qsizetype len = val.toLongLong(&ok);
            if (!ok || len < 0 || len > 16 * 1024 * 1024) {
                malformed = true;
                return false;
            }
            content_length = len;
        }
    }

    const qsizetype body_start = header_end + 4;
    if (buffer.size() < body_start + content_length) {
        return false;
    }

    out_req.body = buffer.mid(body_start, content_length);
    buffer.remove(0, body_start + content_length);
    return true;
}

bool ApiServer::is_authorized(const HttpRequest &req) const {
    if (!config_.requires_auth()) {
        return true;
    }

    auto matches_secret = [&](const QString &candidate) -> bool {
        if (candidate.isEmpty()) {
            return false;
        }
        if (!config_.pin_code.isEmpty() && candidate == config_.pin_code) {
            return true;
        }
        if (!config_.auth_token.isEmpty() && candidate == config_.auth_token) {
            return true;
        }
        return false;
    };

    if (matches_secret(req.headers.value(QStringLiteral("x-replay-pin")))) {
        return true;
    }
    if (matches_secret(req.headers.value(QStringLiteral("x-api-token")))) {
        return true;
    }

    const QString auth_hdr = req.headers.value(QStringLiteral("authorization"));
    if (auth_hdr.startsWith(QStringLiteral("Bearer "), Qt::CaseInsensitive)) {
        if (matches_secret(auth_hdr.mid(7).trimmed())) {
            return true;
        }
    }

    if (matches_secret(req.query_params.value(QStringLiteral("pin")))) {
        return true;
    }
    if (matches_secret(req.query_params.value(QStringLiteral("token")))) {
        return true;
    }

    return false;
}

void ApiServer::handle_http_request(QTcpSocket *socket, ConnectionState &conn, const HttpRequest &req) {
    // Handle CORS preflight cleanly
    if (req.method == QStringLiteral("OPTIONS")) {
        HttpResponse resp{};
        resp.status_code = 204;
        resp.reason = "No Content";
        resp.content_type = "text/plain";
        send_http_response(socket, resp);
        socket->disconnectFromHost();
        return;
    }

    // WebSocket upgrade on /ws
    if (req.path == QStringLiteral("/ws") &&
        req.headers.value(QStringLiteral("upgrade")).compare(QStringLiteral("websocket"), Qt::CaseInsensitive) == 0) {
        handle_websocket_upgrade(socket, conn, req);
        return;
    }

    // REST API under /api/v1/
    if (req.path.startsWith(QStringLiteral("/api/"))) {
        if (req.path == QStringLiteral("/api/v1/auth/status") && req.method == QStringLiteral("GET")) {
            const HttpResponse resp = json_response(
                200,
                {
                    {"auth_required", config_.requires_auth()},
                    {"authorized", is_authorized(req)},
                });
            send_http_response(socket, resp);
            socket->disconnectFromHost();
            return;
        }

        if (!is_authorized(req)) {
            const HttpResponse unauth = json_response(
                401,
                {
                    {"error", "unauthorized"},
                    {"message", "Valid 4-6 digit PIN or token required for LAN access"},
                    {"auth_required", true},
                });
            send_http_response(socket, unauth);
            socket->disconnectFromHost();
            return;
        }

        const HttpResponse resp = route_api_request(req);
        send_http_response(socket, resp);
        socket->disconnectFromHost();
        return;
    }

    // Static Web UI SPA hosting
    if (req.method == QStringLiteral("GET") || req.method == QStringLiteral("HEAD")) {
        HttpResponse resp = serve_static_asset(req.path);
        if (req.method == QStringLiteral("HEAD")) {
            resp.body.clear();
        }
        send_http_response(socket, resp);
        socket->disconnectFromHost();
        return;
    }

    send_http_response(socket, json_response(405, {{"error", "method_not_allowed"}}));
    socket->disconnectFromHost();
}

void ApiServer::handle_websocket_upgrade(QTcpSocket *socket, ConnectionState &conn, const HttpRequest &req) {
    if (!is_authorized(req)) {
        send_http_response(
            socket,
            json_response(
                401,
                {
                    {"error", "unauthorized"},
                    {"message", "PIN or token required for WebSocket connection"},
                    {"auth_required", true},
                }));
        socket->disconnectFromHost();
        return;
    }

    const QByteArray ws_key = req.headers.value(QStringLiteral("sec-websocket-key")).toLatin1();
    if (ws_key.isEmpty()) {
        send_http_response(socket, json_response(400, {{"error", "missing_websocket_key"}}));
        socket->disconnectFromHost();
        return;
    }

    const QByteArray accept = compute_websocket_accept(ws_key);
    QByteArray handshake;
    handshake.append("HTTP/1.1 101 Switching Protocols\r\n");
    handshake.append("Upgrade: websocket\r\n");
    handshake.append("Connection: Upgrade\r\n");
    handshake.append("Sec-WebSocket-Accept: ");
    handshake.append(accept);
    handshake.append("\r\n\r\n");

    socket->write(handshake);
    socket->flush();

    conn.is_websocket = true;
    conn.preview_subscribed = true;

    // Immediately push an initial timecode_tick snapshot on connect.
    const std::string initial_tick = build_tick_json().dump();
    send_ws_frame(socket, 0x1u, QByteArray(initial_tick.data(), static_cast<qsizetype>(initial_tick.size())));
}

void ApiServer::process_websocket_buffer(QTcpSocket *socket, ConnectionState &conn) {
    while (conn.buffer.size() >= 2) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(conn.buffer.constData());
        const uint8_t opcode = bytes[0] & 0x0Fu;
        const bool masked = (bytes[1] & 0x80u) != 0;
        uint64_t payload_len = bytes[1] & 0x7Fu;
        qsizetype offset = 2;

        if (payload_len == 126) {
            if (conn.buffer.size() < 4) {
                return;
            }
            payload_len = (static_cast<uint64_t>(bytes[2]) << 8) | static_cast<uint64_t>(bytes[3]);
            offset = 4;
        } else if (payload_len == 127) {
            if (conn.buffer.size() < 10) {
                return;
            }
            payload_len = 0;
            for (int i = 0; i < 8; ++i) {
                payload_len = (payload_len << 8) | static_cast<uint64_t>(bytes[2 + i]);
            }
            offset = 10;
        }

        if (payload_len > 4u * 1024u * 1024u) {
            socket->disconnectFromHost();
            return;
        }

        const qsizetype mask_bytes = masked ? 4 : 0;
        const qsizetype frame_total = offset + mask_bytes + static_cast<qsizetype>(payload_len);
        if (conn.buffer.size() < frame_total) {
            return;
        }

        QByteArray payload(static_cast<qsizetype>(payload_len), Qt::Uninitialized);
        if (masked) {
            const uint8_t mask[4] = {
                bytes[offset],
                bytes[offset + 1],
                bytes[offset + 2],
                bytes[offset + 3],
            };
            const uint8_t *src = bytes + offset + 4;
            for (qsizetype i = 0; i < static_cast<qsizetype>(payload_len); ++i) {
                payload[i] = static_cast<char>(src[i] ^ mask[i % 4]);
            }
        } else if (payload_len > 0) {
            std::memcpy(payload.data(), bytes + offset, static_cast<size_t>(payload_len));
        }

        conn.buffer.remove(0, frame_total);

        if (opcode == 0x8u) {
            // Close frame
            send_ws_frame(socket, 0x8u, {});
            socket->disconnectFromHost();
            return;
        }
        if (opcode == 0x9u) {
            // Ping -> Pong
            send_ws_frame(socket, 0xAu, payload);
        } else if (opcode == 0x1u) {
            // Text frame
            handle_websocket_text_message(socket, conn, payload);
        }
    }
}

void ApiServer::handle_websocket_text_message(
    QTcpSocket *socket,
    ConnectionState &conn,
    const QByteArray &payload) {
    const auto msg = parse_json_body(payload);
    const std::string type = msg.value("type", std::string{});
    if (type == "ping") {
        const std::string pong = nlohmann::json{{"type", "pong"}}.dump();
        send_ws_frame(socket, 0x1u, QByteArray(pong.data(), static_cast<qsizetype>(pong.size())));
    } else if (type == "subscribe_preview") {
        conn.preview_subscribed = msg.value("enabled", true);
        conn.preview_camera_id = std::clamp(msg.value("camera_id", 1u), kMinCameraCount, kMaxCameraCount);
    } else if (type == "request_state") {
        const std::string state_msg = nlohmann::json{
            {"type", "state_snapshot"},
            {"data", build_state_json()},
        }.dump();
        send_ws_frame(socket, 0x1u, QByteArray(state_msg.data(), static_cast<qsizetype>(state_msg.size())));
    }
}

ApiServer::HttpResponse ApiServer::route_api_request(const HttpRequest &req) {
    const QString &p = req.path;
    const QString &m = req.method;
    const nlohmann::json body = parse_json_body(req.body);

    if (m == QStringLiteral("GET") && p == QStringLiteral("/api/v1/state")) {
        return handle_get_state();
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/recording/start")) {
        return handle_recording_start();
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/recording/stop")) {
        return handle_recording_stop();
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/mark/in")) {
        return handle_mark_in(body);
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/mark/out")) {
        return handle_mark_out(body);
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/mark/quick")) {
        return handle_mark_quick(body);
    }
    if (m == QStringLiteral("GET") && p == QStringLiteral("/api/v1/events")) {
        return handle_get_events(req.query_params);
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/export")) {
        return handle_export(body);
    }
    if (m == QStringLiteral("POST") && p == QStringLiteral("/api/v1/recovery/restore")) {
        return handle_crash_recovery();
    }

    // /api/v1/banks/{bank}
    if (m == QStringLiteral("POST") && p.startsWith(QStringLiteral("/api/v1/banks/"))) {
        bool ok = false;
        const uint32_t bank = p.mid(QStringLiteral("/api/v1/banks/").size()).toUInt(&ok);
        if (!ok || bank < kMinEventBank || bank > kMaxEventBank) {
            return json_response(400, {{"error", "invalid_bank"}});
        }
        return handle_set_bank(bank);
    }

    // /api/v1/channel/{A|B}/{transport|speed|angle}
    if (m == QStringLiteral("POST") && p.startsWith(QStringLiteral("/api/v1/channel/"))) {
        const QString rest = p.mid(QStringLiteral("/api/v1/channel/").size());
        const QStringList segs = rest.split('/', Qt::SkipEmptyParts);
        if (segs.size() == 2) {
            const QString ch_str = segs[0].toUpper();
            if (ch_str != QStringLiteral("A") && ch_str != QStringLiteral("B")) {
                return json_response(400, {{"error", "invalid_channel"}});
            }
            const ReplayChannel ch = (ch_str == QStringLiteral("B")) ? ReplayChannel::B : ReplayChannel::A;
            if (segs[1] == QStringLiteral("transport")) {
                return handle_channel_transport(ch, body);
            }
            if (segs[1] == QStringLiteral("speed")) {
                return handle_channel_speed(ch, body);
            }
            if (segs[1] == QStringLiteral("angle")) {
                return handle_channel_angle(ch, body);
            }
        }
    }

    // /api/v1/events/{id} and /api/v1/events/{id}/play
    if (p.startsWith(QStringLiteral("/api/v1/events/"))) {
        const QString rest = p.mid(QStringLiteral("/api/v1/events/").size());
        const QStringList segs = rest.split('/', Qt::SkipEmptyParts);
        if (segs.size() == 2 && m == QStringLiteral("POST") && segs[1] == QStringLiteral("play")) {
            return handle_play_event(segs[0].toStdString(), body);
        }
        if (segs.size() == 1) {
            const std::string event_id = segs[0].toStdString();
            if (m == QStringLiteral("PATCH")) {
                return handle_patch_event(event_id, body);
            }
            if (m == QStringLiteral("DELETE")) {
                return handle_delete_event(event_id);
            }
        }
    }

    return json_response(404, {{"error", "not_found"}, {"path", p.toStdString()}});
}

ApiServer::HttpResponse ApiServer::handle_get_state() {
    return json_response(200, build_state_json());
}

ApiServer::HttpResponse ApiServer::handle_recording_start() {
    if (context_.engine == nullptr) {
        return json_response(503, {{"error", "engine_unavailable"}});
    }

    const auto run_cmd = [&](CommandType type) -> CommandResult {
        auto fut = context_.engine->dispatch(type);
        if (!context_.engine->is_bus_running()) {
            context_.engine->process_pending();
        }
        return fut.get();
    };

    const EngineState st = context_.engine->state();
    if (st == EngineState::Idle) {
        const auto arm_res = run_cmd(CommandType::Arm);
        if (!arm_res.ok) {
            return json_response(409, {{"ok", false}, {"error", arm_res.message}});
        }
    }
    if (context_.engine->state() == EngineState::Armed) {
        const auto rec_res = run_cmd(CommandType::StartRecording);
        if (!rec_res.ok) {
            return json_response(409, {{"ok", false}, {"error", rec_res.message}});
        }
    }

    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(
        200,
        {
            {"ok", true},
            {"engine_state", engine_state_name(context_.engine->state())},
        });
}

ApiServer::HttpResponse ApiServer::handle_recording_stop() {
    if (context_.engine == nullptr) {
        return json_response(503, {{"error", "engine_unavailable"}});
    }

    const auto run_cmd = [&](CommandType type) -> CommandResult {
        auto fut = context_.engine->dispatch(type);
        if (!context_.engine->is_bus_running()) {
            context_.engine->process_pending();
        }
        return fut.get();
    };

    const EngineState st = context_.engine->state();
    if (st == EngineState::Recording) {
        (void)run_cmd(CommandType::StopRecording);
        (void)run_cmd(CommandType::CompleteDrain);
    } else if (st == EngineState::Armed) {
        (void)run_cmd(CommandType::Disarm);
    } else if (st == EngineState::Draining) {
        (void)run_cmd(CommandType::CompleteDrain);
    }

    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(
        200,
        {
            {"ok", true},
            {"engine_state", engine_state_name(context_.engine->state())},
        });
}

ApiServer::HttpResponse ApiServer::handle_mark_in(const nlohmann::json &body) {
    if (context_.engine == nullptr) {
        return json_response(503, {{"error", "engine_unavailable"}});
    }

    const MarkSource src = parse_mark_source(body);
    std::optional<int64_t> explicit_pts;
    if (body.contains("pts_ns") && body["pts_ns"].is_number_integer()) {
        explicit_pts = body["pts_ns"].get<int64_t>();
    }
    const uint32_t bank = body.value("bank_index", 0u);
    const uint32_t mask = body.value("angles_mask", 0u);

    const MarkResult res = context_.engine->mark_in(src, explicit_pts, bank, mask);
    if (!res.ok) {
        return json_response(400, {{"ok", false}, {"error", res.message}});
    }

    const auto pending = context_.engine->pending_mark();
    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(
        200,
        {
            {"ok", true},
            {"pending_mark",
             {
                 {"active", pending.active},
                 {"in_pts_ns", pending.in_pts_ns},
                 {"in_timecode", pending.in_timecode},
                 {"bank_index", pending.bank_index},
                 {"angles_mask", pending.angles_mask},
             }},
        });
}

ApiServer::HttpResponse ApiServer::handle_mark_out(const nlohmann::json &body) {
    if (context_.engine == nullptr) {
        return json_response(503, {{"error", "engine_unavailable"}});
    }

    const MarkSource src = parse_mark_source(body);
    std::optional<int64_t> explicit_pts;
    if (body.contains("pts_ns") && body["pts_ns"].is_number_integer()) {
        explicit_pts = body["pts_ns"].get<int64_t>();
    }
    const std::string title = body.value("title", std::string{});
    const auto tags = parse_string_array(body, "tags");

    const MarkResult res = context_.engine->mark_out(src, explicit_pts, title, tags);
    if (!res.ok || !res.event.has_value()) {
        return json_response(400, {{"ok", false}, {"error", res.message}});
    }

    broadcast_event_added(*res.event);
    emit eventsChanged();
    return json_response(
        201,
        {
            {"ok", true},
            {"event", build_event_json(*res.event)},
        });
}

ApiServer::HttpResponse ApiServer::handle_mark_quick(const nlohmann::json &body) {
    if (context_.engine == nullptr) {
        return json_response(503, {{"error", "engine_unavailable"}});
    }

    const double duration_sec = body.value("duration_sec", 10.0);
    const MarkSource src = parse_mark_source(body);
    const uint32_t bank = body.value("bank_index", 0u);
    const uint32_t mask = body.value("angles_mask", 0u);
    const std::string title = body.value("title", std::string{});
    const auto tags = parse_string_array(body, "tags");

    const MarkResult res = context_.engine->quick_mark(duration_sec, src, bank, mask, title, tags);
    if (!res.ok || !res.event.has_value()) {
        return json_response(400, {{"ok", false}, {"error", res.message}});
    }

    broadcast_event_added(*res.event);
    emit eventsChanged();
    return json_response(
        201,
        {
            {"ok", true},
            {"truncated_to_buffer_start", res.truncated_to_buffer_start},
            {"event", build_event_json(*res.event)},
        });
}

ApiServer::HttpResponse ApiServer::handle_channel_transport(ReplayChannel ch, const nlohmann::json &body) {
    const std::string action = body.value("action", std::string{});
    if (action.empty()) {
        return json_response(400, {{"ok", false}, {"error", "missing_action"}});
    }

    ChannelPlayer *player = (ch == ReplayChannel::B) ? context_.player_b : context_.player_a;
    if (context_.dual_controller == nullptr && player == nullptr) {
        return json_response(503, {{"ok", false}, {"error", "playback_unavailable"}});
    }

    bool ok = true;
    if (action == "play") {
        ok = context_.dual_controller ? context_.dual_controller->play(ch) : player->play();
    } else if (action == "pause") {
        if (context_.dual_controller) {
            context_.dual_controller->pause(ch);
        } else {
            player->pause();
        }
    } else if (action == "stop") {
        if (context_.dual_controller) {
            context_.dual_controller->stop(ch);
        } else {
            player->stop();
        }
    } else if (action == "rollback") {
        const double seconds = body.value("seconds", 5.0);
        const bool from_live = body.value("from_live_edge", true);
        const bool auto_play = body.value("auto_play", true);
        const auto frame = context_.dual_controller
                               ? context_.dual_controller->rollback(ch, seconds, from_live, auto_play)
                               : player->rollback(seconds, from_live, auto_play);
        ok = frame.has_value();
    } else if (action == "step") {
        const int64_t delta = body.value("delta", 1LL);
        const auto frame = context_.dual_controller ? context_.dual_controller->step_frame(ch, delta)
                                                    : player->step_frame(delta);
        ok = frame.has_value();
    } else if (action == "seek") {
        if (!body.contains("pts_ns") || !body["pts_ns"].is_number_integer()) {
            return json_response(400, {{"ok", false}, {"error", "missing_pts_ns"}});
        }
        const int64_t pts = body["pts_ns"].get<int64_t>();
        const auto frame = context_.dual_controller ? context_.dual_controller->seek_to_pts(ch, pts)
                                                    : player->seek_to_pts(pts);
        ok = frame.has_value();
    } else if (action == "linked") {
        if (context_.dual_controller != nullptr) {
            context_.dual_controller->set_linked_mode(body.value("linked", false));
        }
    } else if (action == "goto_live") {
        const auto frame = context_.dual_controller ? context_.dual_controller->rollback(ch, 0.0, true, false)
                                                    : player->rollback(0.0, true, false);
        ok = frame.has_value();
    } else {
        return json_response(400, {{"ok", false}, {"error", "unknown_transport_action"}});
    }

    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(
        200,
        {
            {"ok", ok},
            {"channel", build_channel_json(ch)},
        });
}

ApiServer::HttpResponse ApiServer::handle_channel_speed(ReplayChannel ch, const nlohmann::json &body) {
    if (!body.contains("speed") || !body["speed"].is_number()) {
        return json_response(400, {{"ok", false}, {"error", "missing_speed"}});
    }
    const double req_speed = body["speed"].get<double>();

    ChannelPlayer *player = (ch == ReplayChannel::B) ? context_.player_b : context_.player_a;
    if (context_.dual_controller == nullptr && player == nullptr) {
        return json_response(503, {{"ok", false}, {"error", "playback_unavailable"}});
    }

    const double applied = context_.dual_controller ? context_.dual_controller->set_speed(ch, req_speed)
                                                    : player->set_speed(req_speed);
    if (ch == ReplayChannel::A && context_.audio_processor != nullptr && player != nullptr) {
        context_.audio_processor->update_playback(player->active_camera_id(), applied);
    }

    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(
        200,
        {
            {"ok", true},
            {"speed", applied},
            {"channel", build_channel_json(ch)},
        });
}

ApiServer::HttpResponse ApiServer::handle_channel_angle(ReplayChannel ch, const nlohmann::json &body) {
    if (!body.contains("camera_id") || !body["camera_id"].is_number_unsigned()) {
        return json_response(400, {{"ok", false}, {"error", "missing_camera_id"}});
    }
    const uint32_t cam_id = body["camera_id"].get<uint32_t>();
    if (cam_id < kMinCameraCount || cam_id > kMaxCameraCount) {
        return json_response(400, {{"ok", false}, {"error", "camera_id_out_of_range"}});
    }

    ChannelPlayer *player = (ch == ReplayChannel::B) ? context_.player_b : context_.player_a;
    if (context_.dual_controller == nullptr && player == nullptr) {
        return json_response(503, {{"ok", false}, {"error", "playback_unavailable"}});
    }

    if (context_.dual_controller != nullptr) {
        (void)context_.dual_controller->switch_angle(ch, cam_id);
    } else {
        (void)player->switch_angle(cam_id);
    }

    if (ch == ReplayChannel::A && context_.audio_processor != nullptr && player != nullptr) {
        context_.audio_processor->update_playback(cam_id, player->speed());
    }

    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(
        200,
        {
            {"ok", true},
            {"camera_id", cam_id},
            {"channel", build_channel_json(ch)},
        });
}

ApiServer::HttpResponse ApiServer::handle_get_events(const QHash<QString, QString> &query) {
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return json_response(200, {{"events", nlohmann::json::array()}});
    }

    EventFilter filter{};
    if (query.contains(QStringLiteral("session_id"))) {
        filter.session_id = query.value(QStringLiteral("session_id")).toStdString();
    } else if (!context_.session_id.empty()) {
        filter.session_id = context_.session_id;
    }

    if (query.contains(QStringLiteral("bank"))) {
        bool ok = false;
        const uint32_t bank = query.value(QStringLiteral("bank")).toUInt(&ok);
        if (ok && bank >= kMinEventBank && bank <= kMaxEventBank) {
            filter.bank_index = bank;
        }
    }
    if (query.contains(QStringLiteral("keyword"))) {
        filter.keyword = query.value(QStringLiteral("keyword")).toStdString();
    }
    if (query.contains(QStringLiteral("tag"))) {
        filter.tag = query.value(QStringLiteral("tag")).toStdString();
    }
    if (query.contains(QStringLiteral("starred"))) {
        filter.starred_only = parse_bool_query(query.value(QStringLiteral("starred")));
    }
    if (query.contains(QStringLiteral("pinned"))) {
        filter.pinned_only = parse_bool_query(query.value(QStringLiteral("pinned")));
    }
    if (query.contains(QStringLiteral("unplayed"))) {
        filter.unplayed_only = parse_bool_query(query.value(QStringLiteral("unplayed")));
    }

    const auto events = context_.session_store->list_events(filter);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &ev : events) {
        arr.push_back(build_event_json(ev));
    }

    return json_response(
        200,
        {
            {"count", arr.size()},
            {"events", std::move(arr)},
        });
}

ApiServer::HttpResponse ApiServer::handle_play_event(const std::string &event_id, const nlohmann::json &body) {
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return json_response(503, {{"ok", false}, {"error", "session_store_unavailable"}});
    }

    const auto ev = context_.session_store->get_event(event_id);
    if (!ev.has_value()) {
        return json_response(404, {{"ok", false}, {"error", "event_not_found"}});
    }

    const std::string ch_str = body.value("channel", std::string{"A"});
    const ReplayChannel ch = (ch_str == "B" || ch_str == "b") ? ReplayChannel::B : ReplayChannel::A;
    ChannelPlayer *player = (ch == ReplayChannel::B) ? context_.player_b : context_.player_a;

    uint32_t target_cam = body.value("camera_id", 0u);
    if (target_cam < kMinCameraCount || target_cam > kMaxCameraCount) {
        const auto angles = angles_from_mask(ev->angles_mask);
        target_cam = angles.empty() ? 1u : angles.front();
    }

    const double req_speed = body.value("speed", player ? player->speed() : 1.0);
    const bool use_stinger = body.value("use_stinger", false);

    if (context_.dual_controller != nullptr) {
        (void)context_.dual_controller->switch_angle(ch, target_cam);
        (void)context_.dual_controller->set_speed(ch, req_speed);
        (void)context_.dual_controller->seek_to_pts(ch, ev->in_pts_ns);
    } else if (player != nullptr) {
        (void)player->switch_angle(target_cam);
        (void)player->set_speed(req_speed);
        (void)player->seek_to_pts(ev->in_pts_ns);
    }

    if (use_stinger && ch == ReplayChannel::A && context_.stinger_director != nullptr &&
        context_.stinger_director->config().enabled) {
        (void)context_.stinger_director->trigger_intro(ev->in_pts_ns, ev->out_pts_ns, req_speed);
    } else if (context_.dual_controller != nullptr) {
        (void)context_.dual_controller->play(ch);
    } else if (player != nullptr) {
        (void)player->play();
    }

    if (context_.engine != nullptr) {
        context_.engine->set_channel_active_event(ch, ev->event_id);
    }
    if (ch == ReplayChannel::A && context_.audio_processor != nullptr) {
        context_.audio_processor->update_playback(target_cam, req_speed);
    }
    context_.session_store->set_event_played(ev->event_id, true);

    const auto updated = context_.session_store->get_event(ev->event_id);
    if (updated.has_value()) {
        broadcast_event_updated(*updated);
    }
    if (context_.engine != nullptr) {
        broadcast_tally_changed(context_.engine->tally_state());
    }
    emit eventsChanged();
    emit stateChanged();

    return json_response(
        200,
        {
            {"ok", true},
            {"channel", ch == ReplayChannel::B ? "B" : "A"},
            {"camera_id", target_cam},
            {"event", updated.has_value() ? build_event_json(*updated) : build_event_json(*ev)},
        });
}

ApiServer::HttpResponse ApiServer::handle_patch_event(const std::string &event_id, const nlohmann::json &body) {
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return json_response(503, {{"ok", false}, {"error", "session_store_unavailable"}});
    }

    const auto existing = context_.session_store->get_event(event_id);
    if (!existing.has_value()) {
        return json_response(404, {{"ok", false}, {"error", "event_not_found"}});
    }

    // Trim In/Out points respects On-Air Tally Protection -> 409 Conflict if ON-AIR.
    if (body.contains("in_pts_ns") || body.contains("out_pts_ns")) {
        const int64_t new_in = body.value("in_pts_ns", existing->in_pts_ns);
        const int64_t new_out = body.value("out_pts_ns", existing->out_pts_ns);
        if (context_.engine != nullptr) {
            if (context_.engine->is_on_air_protection_enabled() && context_.engine->is_event_on_air(event_id)) {
                return json_response(
                    409,
                    {
                        {"ok", false},
                        {"error", "event_on_air"},
                        {"message", "Cannot trim event while it is ON-AIR"},
                    });
            }
            const auto trim_res = context_.engine->trim_event(event_id, new_in, new_out);
            if (!trim_res.ok) {
                return json_response(400, {{"ok", false}, {"error", trim_res.message}});
            }
        } else {
            if (!context_.session_store->trim_event(event_id, new_in, new_out)) {
                return json_response(400, {{"ok", false}, {"error", "trim_failed"}});
            }
        }
    }

    if (body.contains("title") && body["title"].is_string()) {
        context_.session_store->rename_event(event_id, body["title"].get<std::string>());
    }
    if (body.contains("tags") && body["tags"].is_array()) {
        context_.session_store->set_event_tags(event_id, parse_string_array(body, "tags"));
    }
    if (body.contains("starred") && body["starred"].is_boolean()) {
        context_.session_store->set_event_star(event_id, body["starred"].get<bool>());
    }
    if (body.contains("pinned") && body["pinned"].is_boolean()) {
        context_.session_store->set_event_pinned(event_id, body["pinned"].get<bool>());
    }
    if (body.contains("played") && body["played"].is_boolean()) {
        context_.session_store->set_event_played(event_id, body["played"].get<bool>());
    }
    if (body.contains("angles_mask") && body["angles_mask"].is_number_unsigned()) {
        context_.session_store->set_event_angles_mask(event_id, body["angles_mask"].get<uint32_t>());
    }
    if (body.contains("bank_index") && body["bank_index"].is_number_unsigned()) {
        const uint32_t bank = body["bank_index"].get<uint32_t>();
        if (bank >= kMinEventBank && bank <= kMaxEventBank) {
            context_.session_store->move_event_to_bank(event_id, bank);
        }
    }

    const auto updated = context_.session_store->get_event(event_id);
    if (!updated.has_value()) {
        return json_response(500, {{"ok", false}, {"error", "reload_failed"}});
    }

    broadcast_event_updated(*updated);
    emit eventsChanged();
    return json_response(200, {{"ok", true}, {"event", build_event_json(*updated)}});
}

ApiServer::HttpResponse ApiServer::handle_delete_event(const std::string &event_id) {
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return json_response(503, {{"ok", false}, {"error", "session_store_unavailable"}});
    }

    const auto existing = context_.session_store->get_event(event_id);
    if (!existing.has_value()) {
        return json_response(404, {{"ok", false}, {"error", "event_not_found"}});
    }

    if (context_.engine != nullptr) {
        if (context_.engine->is_on_air_protection_enabled() && context_.engine->is_event_on_air(event_id)) {
            return json_response(
                409,
                {
                    {"ok", false},
                    {"error", "event_on_air"},
                    {"message", "Cannot delete event while it is ON-AIR"},
                });
        }
        const auto res = context_.engine->delete_event(event_id);
        if (!res.ok) {
            return json_response(409, {{"ok", false}, {"error", res.message}});
        }
    } else {
        if (!context_.session_store->delete_event(event_id)) {
            return json_response(500, {{"ok", false}, {"error", "delete_failed"}});
        }
    }

    broadcast_event_deleted(event_id);
    emit eventsChanged();
    return json_response(200, {{"ok", true}, {"deleted_event_id", event_id}});
}

ApiServer::HttpResponse ApiServer::handle_export(const nlohmann::json &body) {
    if (context_.clip_exporter == nullptr) {
        return json_response(503, {{"ok", false}, {"error", "clip_exporter_unavailable"}});
    }

    ExportRequest req{};
    req.session_id = context_.session_id;
    const std::string container = body.value("container", std::string{"mov"});
    if (container == "mxf") {
        req.container = ExportContainer::Mxf;
    } else if (container == "mp4") {
        req.container = ExportContainer::Mp4;
    } else {
        req.container = ExportContainer::Mov;
    }

    req.stream_copy = body.value("stream_copy", true);
    req.write_sidecar = body.value("write_sidecar", true);

    const std::string out_path_str = body.value("output_path", std::string{});
    if (!out_path_str.empty()) {
        req.output_path = std::filesystem::path(out_path_str);
    } else {
        const auto ts = QDateTime::currentSecsSinceEpoch();
        req.output_path = std::filesystem::temp_directory_path() /
                          std::format("obs_pro_replay_export_{}{}", ts, export_container_extension(req.container));
    }

    const uint32_t preferred_cam = std::clamp(body.value("camera_id", 1u), kMinCameraCount, kMaxCameraCount);

    std::vector<std::string> event_ids;
    if (body.contains("event_id") && body["event_id"].is_string()) {
        event_ids.push_back(body["event_id"].get<std::string>());
    }
    if (body.contains("event_ids") && body["event_ids"].is_array()) {
        for (const auto &id : body["event_ids"]) {
            if (id.is_string()) {
                event_ids.push_back(id.get<std::string>());
            }
        }
    }

    if (context_.session_store != nullptr && context_.session_store->is_open()) {
        for (const auto &eid : event_ids) {
            const auto ev = context_.session_store->get_event(eid);
            if (!ev.has_value()) {
                continue;
            }
            const ChunkIndex *idx = context_.camera_indices[preferred_cam - 1];
            if (idx != nullptr) {
                req.segments.push_back(ClipExporter::build_segment_from_index(
                    preferred_cam, *idx, ev->in_pts_ns, ev->out_pts_ns, ev->title));
            }
            EventMarker marker{};
            marker.id = ev->event_id;
            marker.label = ev->title;
            marker.pts_ns = ev->in_pts_ns;
            marker.camera_id = preferred_cam;
            req.events.push_back(std::move(marker));
        }
    }

    if (req.segments.empty()) {
        return json_response(400, {{"ok", false}, {"error", "no_exportable_segments"}});
    }

    const ExportResult res = context_.clip_exporter->export_clip(req);
    return json_response(
        res.ok ? 200 : 500,
        {
            {"ok", res.ok},
            {"exit_code", res.exit_code},
            {"output_path", res.output_path.string()},
            {"sidecar_path", res.sidecar_path.string()},
            {"start_timecode", res.start_timecode.to_string()},
            {"end_timecode", res.end_timecode.to_string()},
            {"tmcd_embedded", res.tmcd_embedded},
            {"error", res.error_message},
        });
}

ApiServer::HttpResponse ApiServer::handle_set_bank(uint32_t bank_index) {
    if (context_.engine == nullptr) {
        return json_response(503, {{"ok", false}, {"error", "engine_unavailable"}});
    }
    const bool ok = context_.engine->set_active_bank(bank_index);
    emit stateChanged();
    broadcast_ws_json(build_tick_json());
    return json_response(ok ? 200 : 400, {{"ok", ok}, {"active_bank", context_.engine->active_bank()}});
}

ApiServer::HttpResponse ApiServer::handle_crash_recovery() {
    if (context_.recovery_handler) {
        const CrashRecoveryResult res = context_.recovery_handler();
        emit eventsChanged();
        emit stateChanged();
        return json_response(
            res.ok ? 200 : 400,
            {
                {"ok", res.ok},
                {"session_id", res.session.session_id},
                {"restored_events", res.events.size()},
                {"restored_chunks", res.chunks.size()},
                {"missing_chunk_files", res.missing_chunk_files},
                {"error", res.error_message},
            });
    }

    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return json_response(503, {{"ok", false}, {"error", "session_store_unavailable"}});
    }

    const CrashRecoveryResult res = context_.session_store->recover_latest_dirty_session();
    emit eventsChanged();
    emit stateChanged();
    return json_response(
        res.ok ? 200 : 400,
        {
            {"ok", res.ok},
            {"session_id", res.session.session_id},
            {"restored_events", res.events.size()},
            {"restored_chunks", res.chunks.size()},
            {"missing_chunk_files", res.missing_chunk_files},
            {"error", res.error_message},
        });
}

ApiServer::HttpResponse ApiServer::serve_static_asset(const QString &request_path) const {
    QString rel = request_path;
    if (rel.isEmpty() || rel == QStringLiteral("/")) {
        rel = QStringLiteral("/index.html");
    }

    // Security: block path traversal
    if (rel.contains(QStringLiteral("..")) || rel.contains('\\')) {
        return json_response(403, {{"error", "forbidden"}});
    }

    auto try_read_file = [&](const QString &full_path, QByteArray &out_data) -> bool {
        QFile f(full_path);
        if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
            return false;
        }
        out_data = f.readAll();
        return true;
    };

    QString resolved_path = rel;
    QByteArray content;
    bool found = false;

    // 1. Try configured static_root directory on disk
    if (!config_.static_root.isEmpty()) {
        const QDir root(config_.static_root);
        const QString candidate = root.filePath(rel.startsWith('/') ? rel.mid(1) : rel);
        if (QFileInfo(candidate).isFile() && try_read_file(candidate, content)) {
            found = true;
        } else if (!rel.contains('.')) {
            // SPA client-side route fallback to index.html
            const QString index_candidate = root.filePath(QStringLiteral("index.html"));
            if (QFileInfo(index_candidate).isFile() && try_read_file(index_candidate, content)) {
                resolved_path = QStringLiteral("/index.html");
                found = true;
            }
        }
    }

    // 2. Fallback to Qt Resource bundle (:/web-ui/...)
    if (!found) {
        const QString qrc_path = QStringLiteral(":/web-ui") + (rel.startsWith('/') ? rel : QStringLiteral("/") + rel);
        if (try_read_file(qrc_path, content)) {
            found = true;
        } else if (!rel.contains('.')) {
            const QString qrc_index = QStringLiteral(":/web-ui/index.html");
            if (try_read_file(qrc_index, content)) {
                resolved_path = QStringLiteral("/index.html");
                found = true;
            }
        }
    }

    if (!found) {
        HttpResponse not_found{};
        not_found.status_code = 404;
        not_found.reason = "Not Found";
        not_found.content_type = "text/html; charset=utf-8";
        not_found.body = "<!doctype html><html><body><h1>OBS Pro Replay Web UI</h1>"
                         "<p>Web UI assets not found. Build web-ui/ with pnpm build.</p></body></html>";
        return not_found;
    }

    HttpResponse resp{};
    resp.status_code = 200;
    resp.reason = "OK";
    resp.content_type = mime_type_for_path(resolved_path);
    resp.body = std::move(content);
    return resp;
}

void ApiServer::send_http_response(QTcpSocket *socket, const HttpResponse &resp) const {
    if (socket == nullptr || socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }

    QByteArray out;
    out.reserve(256 + resp.body.size());
    out.append("HTTP/1.1 ");
    out.append(QByteArray::number(resp.status_code));
    out.append(' ');
    out.append(resp.reason.isEmpty() ? reason_phrase_for(resp.status_code) : resp.reason);
    out.append("\r\n");
    out.append("Content-Type: ");
    out.append(resp.content_type);
    out.append("\r\n");
    out.append("Content-Length: ");
    out.append(QByteArray::number(resp.body.size()));
    out.append("\r\n");
    out.append("Access-Control-Allow-Origin: *\r\n");
    out.append("Access-Control-Allow-Methods: GET, POST, PATCH, DELETE, OPTIONS\r\n");
    out.append("Access-Control-Allow-Headers: Content-Type, Authorization, X-Replay-Pin, X-Api-Token\r\n");
    out.append("Cache-Control: no-store\r\n");
    for (const auto &[k, v] : resp.extra_headers) {
        out.append(k);
        out.append(": ");
        out.append(v);
        out.append("\r\n");
    }
    out.append("Connection: close\r\n\r\n");
    out.append(resp.body);

    socket->write(out);
    socket->flush();
}

void ApiServer::send_ws_frame(QTcpSocket *socket, uint8_t opcode, const QByteArray &payload) const {
    if (socket == nullptr || socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }

    QByteArray frame;
    frame.reserve(payload.size() + 10);
    frame.append(static_cast<char>(0x80u | (opcode & 0x0Fu))); // FIN=1

    const uint64_t len = static_cast<uint64_t>(payload.size());
    if (len < 126u) {
        frame.append(static_cast<char>(len));
    } else if (len <= 0xFFFFu) {
        frame.append(static_cast<char>(126));
        frame.append(static_cast<char>((len >> 8) & 0xFFu));
        frame.append(static_cast<char>(len & 0xFFu));
    } else {
        frame.append(static_cast<char>(127));
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.append(static_cast<char>((len >> shift) & 0xFFu));
        }
    }
    frame.append(payload);

    socket->write(frame);
    socket->flush();
}

void ApiServer::broadcast_ws_json(const nlohmann::json &msg) {
    if (connections_.isEmpty()) {
        return;
    }
    const std::string dumped = msg.dump();
    const QByteArray payload(dumped.data(), static_cast<qsizetype>(dumped.size()));

    for (auto it = connections_.begin(); it != connections_.end(); ++it) {
        if (it.value().is_websocket && it.key() != nullptr) {
            send_ws_frame(it.key(), 0x1u, payload);
        }
    }
}

void ApiServer::broadcast_event_added(const ReplayEventRecord &event) {
    broadcast_ws_json({
        {"type", "event_added"},
        {"event", build_event_json(event)},
    });
}

void ApiServer::broadcast_event_updated(const ReplayEventRecord &event) {
    broadcast_ws_json({
        {"type", "event_updated"},
        {"event", build_event_json(event)},
    });
}

void ApiServer::broadcast_event_deleted(const std::string &event_id) {
    broadcast_ws_json({
        {"type", "event_deleted"},
        {"event_id", event_id},
    });
}

void ApiServer::broadcast_tally_changed(const OnAirTallyState &tally) {
    broadcast_ws_json({
        {"type", "tally_changed"},
        {"tally",
         {
             {"output_a_on_air", tally.output_a_on_air},
             {"output_b_on_air", tally.output_b_on_air},
             {"protection_enabled", tally.protection_enabled},
             {"program_scene_name", tally.program_scene_name},
             {"channel_a_event_id", tally.channel_a_event_id},
             {"channel_b_event_id", tally.channel_b_event_id},
         }},
    });
}

void ApiServer::broadcast_buffer_warning(
    const QString &level,
    const QString &message,
    double disk_free_gb) {
    broadcast_ws_json({
        {"type", "buffer_warning"},
        {"level", level.toStdString()},
        {"message", message.toStdString()},
        {"disk_free_gb", disk_free_gb},
    });
}

void ApiServer::push_proxy_preview_frame(
    uint32_t camera_id,
    const QByteArray &frame_bytes,
    const QString &mime_type,
    const QString &timecode) {
    const uint32_t clamped_cam = std::clamp(camera_id, kMinCameraCount, kMaxCameraCount);
    latest_preview_frames_[clamped_cam] = CachedPreviewFrame{
        .data = frame_bytes,
        .mime_type = mime_type,
        .timecode = timecode,
    };

    if (connections_.isEmpty()) {
        return;
    }

    const QByteArray b64 = frame_bytes.toBase64();
    const nlohmann::json msg{
        {"type", "proxy_preview"},
        {"camera_id", clamped_cam},
        {"mime_type", mime_type.toStdString()},
        {"timecode", timecode.toStdString()},
        {"data_base64", std::string(b64.constData(), static_cast<size_t>(b64.size()))},
    };
    const std::string dumped = msg.dump();
    const QByteArray payload(dumped.data(), static_cast<qsizetype>(dumped.size()));

    for (auto it = connections_.begin(); it != connections_.end(); ++it) {
        if (it.value().is_websocket && it.value().preview_subscribed &&
            (it.value().preview_camera_id == clamped_cam || it.value().preview_camera_id == 0)) {
            send_ws_frame(it.key(), 0x1u, payload);
        }
    }
}

void ApiServer::on_tick_timer() {
    ++tick_counter_;
    if (connections_.isEmpty()) {
        return;
    }

    // Detect tally transitions and emit immediate tally_changed
    if (context_.engine != nullptr) {
        const auto tally = context_.engine->tally_state();
        if (tally.output_a_on_air != last_tally_a_ || tally.output_b_on_air != last_tally_b_) {
            last_tally_a_ = tally.output_a_on_air;
            last_tally_b_ = tally.output_b_on_air;
            broadcast_tally_changed(tally);
        }
    }

    // Detect buffer warning transitions
    if (context_.telemetry_provider) {
        const auto tele = context_.telemetry_provider();
        if (tele.buffer_warning && !last_buffer_warning_) {
            broadcast_buffer_warning(
                QStringLiteral("warning"),
                QString::fromStdString(tele.buffer_warning_message.empty() ? "Low disk space for ring buffer"
                                                                           : tele.buffer_warning_message),
                tele.disk_free_gb);
        }
        last_buffer_warning_ = tele.buffer_warning;
    }

    // Throttled 10-30Hz timecode_tick
    broadcast_ws_json(build_tick_json());

    // Push low-latency proxy preview frames at ~5 Hz if clients are subscribed and no live encoder frame pushed
    if (tick_counter_ % 4 == 0) {
        for (auto it = connections_.begin(); it != connections_.end(); ++it) {
            if (!it.value().is_websocket || !it.value().preview_subscribed) {
                continue;
            }
            const uint32_t cam_id = std::clamp(it.value().preview_camera_id, kMinCameraCount, kMaxCameraCount);
            if (const auto cached = latest_preview_frames_.find(cam_id); cached != latest_preview_frames_.end()) {
                const QByteArray b64 = cached->second.data.toBase64();
                const std::string dumped = nlohmann::json{
                    {"type", "proxy_preview"},
                    {"camera_id", cam_id},
                    {"mime_type", cached->second.mime_type.toStdString()},
                    {"timecode", cached->second.timecode.toStdString()},
                    {"data_base64", std::string(b64.constData(), static_cast<size_t>(b64.size()))},
                }.dump();
                send_ws_frame(it.key(), 0x1u, QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size())));
            } else {
                const QByteArray svg = build_synthetic_preview_svg(cam_id);
                const QByteArray b64 = svg.toBase64();
                std::string tc = "00:00:00:00";
                if (context_.clock != nullptr) {
                    tc = context_.clock->pts_to_timecode(context_.clock->now_ns()).to_string();
                }
                const std::string dumped = nlohmann::json{
                    {"type", "proxy_preview"},
                    {"camera_id", cam_id},
                    {"mime_type", "image/svg+xml"},
                    {"timecode", tc},
                    {"data_base64", std::string(b64.constData(), static_cast<size_t>(b64.size()))},
                }.dump();
                send_ws_frame(it.key(), 0x1u, QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size())));
            }
        }
    }
}

nlohmann::json ApiServer::build_event_json(const ReplayEventRecord &ev) const {
    const bool on_air = (context_.engine != nullptr) && context_.engine->is_event_on_air(ev.event_id);
    const double duration_sec =
        ev.out_pts_ns > ev.in_pts_ns ? static_cast<double>(ev.out_pts_ns - ev.in_pts_ns) / 1'000'000'000.0 : 0.0;

    return nlohmann::json{
        {"event_id", ev.event_id},
        {"session_id", ev.session_id},
        {"bank_index", ev.bank_index},
        {"title", ev.title},
        {"in_pts_ns", ev.in_pts_ns},
        {"out_pts_ns", ev.out_pts_ns},
        {"duration_sec", duration_sec},
        {"in_timecode", ev.in_timecode},
        {"out_timecode", ev.out_timecode},
        {"angles_mask", ev.angles_mask},
        {"angles", angles_from_mask(ev.angles_mask)},
        {"tags", ev.tags},
        {"starred", ev.starred},
        {"played", ev.played},
        {"pinned", ev.pinned},
        {"on_air", on_air},
        {"thumbnail_path", ev.thumbnail_path},
        {"created_at_ms", ev.created_at_ms},
        {"updated_at_ms", ev.updated_at_ms},
    };
}

nlohmann::json ApiServer::build_channel_json(ReplayChannel ch) const {
    const ChannelPlayer *player = (ch == ReplayChannel::B) ? context_.player_b : context_.player_a;
    std::string active_event_id;
    bool on_air = false;
    if (context_.engine != nullptr) {
        const auto tally = context_.engine->tally_state();
        on_air = (ch == ReplayChannel::B) ? tally.output_b_on_air : tally.output_a_on_air;
        active_event_id = (ch == ReplayChannel::B) ? tally.channel_b_event_id : tally.channel_a_event_id;
    }

    if (player == nullptr) {
        return nlohmann::json{
            {"channel", ch == ReplayChannel::B ? "B" : "A"},
            {"state", "STOPPED"},
            {"active_camera_id", ch == ReplayChannel::B ? 2u : 1u},
            {"speed", 1.0},
            {"has_frame", false},
            {"current_pts_ns", 0},
            {"current_timecode", "00:00:00:00"},
            {"on_air", on_air},
            {"active_event_id", active_event_id},
        };
    }

    const auto snap = player->snapshot();
    return nlohmann::json{
        {"channel", ch == ReplayChannel::B ? "B" : "A"},
        {"channel_name", snap.channel_name},
        {"state", playback_state_name(snap.state)},
        {"active_camera_id", snap.active_camera_id},
        {"speed", snap.speed},
        {"has_frame", snap.has_frame},
        {"current_pts_ns", snap.current_pts_ns},
        {"current_timecode", snap.current_timecode.to_string()},
        {"on_air", on_air},
        {"active_event_id", active_event_id},
    };
}

nlohmann::json ApiServer::build_tick_json() const {
    int64_t now_pts = 0;
    std::string master_tc = "00:00:00:00";
    double fps = 60.0;
    if (context_.clock != nullptr) {
        now_pts = context_.clock->now_ns();
        master_tc = context_.clock->pts_to_timecode(now_pts).to_string();
        fps = context_.clock->frame_rate().fps();
    }

    int64_t buf_earliest = 0;
    int64_t buf_latest = 0;
    bool buf_valid = false;
    for (const ChunkIndex *idx : context_.camera_indices) {
        if (idx == nullptr || idx->empty()) {
            continue;
        }
        const auto e = idx->earliest_pts_ns();
        const auto l = idx->latest_pts_ns();
        if (e && l) {
            if (!buf_valid) {
                buf_valid = true;
                buf_earliest = *e;
                buf_latest = *l;
            } else {
                buf_earliest = std::min(buf_earliest, *e);
                buf_latest = std::max(buf_latest, *l);
            }
        }
    }

    ApiTelemetrySnapshot tele{};
    if (context_.telemetry_provider) {
        tele = context_.telemetry_provider();
    }

    OnAirTallyState tally{};
    EngineState eng_state = EngineState::Idle;
    uint32_t active_bank = kMinEventBank;
    PendingMark pending{};
    if (context_.engine != nullptr) {
        tally = context_.engine->tally_state();
        eng_state = context_.engine->state();
        active_bank = context_.engine->active_bank();
        pending = context_.engine->pending_mark();
    }

    return nlohmann::json{
        {"type", "timecode_tick"},
        {"engine_state", engine_state_name(eng_state)},
        {"master_pts_ns", now_pts},
        {"master_timecode", master_tc},
        {"fps", fps},
        {"active_bank", active_bank},
        {"linked_mode", context_.dual_controller ? context_.dual_controller->is_linked_mode() : false},
        {"pending_mark",
         {
             {"active", pending.active},
             {"in_pts_ns", pending.in_pts_ns},
             {"in_timecode", pending.in_timecode},
         }},
        {"buffer",
         {
             {"valid", buf_valid},
             {"earliest_pts_ns", buf_earliest},
             {"latest_pts_ns", buf_latest},
             {"duration_sec", buf_valid ? static_cast<double>(buf_latest - buf_earliest) / 1'000'000'000.0 : 0.0},
         }},
        {"channel_a", build_channel_json(ReplayChannel::A)},
        {"channel_b", build_channel_json(ReplayChannel::B)},
        {"tally",
         {
             {"output_a_on_air", tally.output_a_on_air},
             {"output_b_on_air", tally.output_b_on_air},
             {"protection_enabled", tally.protection_enabled},
             {"program_scene_name", tally.program_scene_name},
             {"channel_a_event_id", tally.channel_a_event_id},
             {"channel_b_event_id", tally.channel_b_event_id},
         }},
        {"telemetry",
         {
             {"disk_free_gb", tele.disk_free_gb},
             {"disk_total_gb", tele.disk_total_gb},
             {"estimated_remaining_minutes", tele.estimated_remaining_minutes},
             {"gpu_load_percent", tele.gpu_load_percent},
             {"buffer_warning", tele.buffer_warning},
         }},
    };
}

nlohmann::json ApiServer::build_state_json() const {
    nlohmann::json state = build_tick_json();
    state["type"] = "state";
    state["session_id"] = context_.session_id;
    state["auth_required"] = config_.requires_auth();
    state["dirty_session_available"] =
        (context_.session_store != nullptr && context_.session_store->is_open())
            ? context_.session_store->has_unclean_shutdown()
            : false;

    nlohmann::json cams = nlohmann::json::array();
    if (context_.engine != nullptr) {
        for (const auto &cam : context_.engine->cameras()) {
            cams.push_back({
                {"camera_id", cam.camera_id},
                {"camera_name", cam.camera_name},
                {"obs_source_name", cam.obs_source_name},
                {"sync_offset_ms", cam.sync_offset_ms},
                {"enabled", cam.enabled},
            });
        }
    }
    state["cameras"] = std::move(cams);

    if (context_.audio_processor != nullptr) {
        const auto a = context_.audio_processor->state();
        state["audio"] = {
            {"mode", audio_mode_name(a.mode)},
            {"locked_camera_id", a.locked_camera_id},
            {"active_audio_camera_id", a.active_audio_camera_id},
            {"muted_by_speed", a.muted_by_speed},
            {"mute_speed_threshold", a.mute_speed_threshold},
            {"bgm_toggle", a.bgm_toggle},
        };
    }

    if (context_.stinger_director != nullptr) {
        const auto sg = context_.stinger_director->snapshot();
        const auto sg_cfg = context_.stinger_director->config();
        state["stinger"] = {
            {"state", stinger_state_name(sg.state)},
            {"enabled", sg_cfg.enabled},
            {"intro_stinger_name", sg_cfg.intro_stinger_name},
            {"outro_stinger_name", sg_cfg.outro_stinger_name},
            {"cut_point_ms", sg_cfg.cut_point_ms},
            {"auto_return_to_live", sg_cfg.auto_return_to_live},
        };
    }

    return state;
}

QByteArray ApiServer::build_synthetic_preview_svg(uint32_t camera_id) const {
    std::string tc = "00:00:00:00";
    if (context_.clock != nullptr) {
        tc = context_.clock->pts_to_timecode(context_.clock->now_ns()).to_string();
    }
    const bool on_air = (context_.engine != nullptr) && context_.engine->is_output_a_on_air();
    const char *tally_color = on_air ? "#ef4444" : "#22c55e";
    const char *tally_label = on_air ? "ON-AIR" : "PREVIEW";
    const std::string svg = std::format(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 640 360'>"
        "<defs><linearGradient id='bg' x1='0' y1='0' x2='1' y2='1'>"
        "<stop offset='0%' stop-color='#0f172a'/><stop offset='100%' stop-color='#1e293b'/>"
        "</linearGradient></defs>"
        "<rect width='640' height='360' fill='url(#bg)'/>"
        "<rect x='16' y='16' width='120' height='32' rx='6' fill='#020617' opacity='0.85'/>"
        "<text x='32' y='38' fill='#e2e8f0' font-family='monospace' font-size='18' font-weight='bold'>CAM {}</text>"
        "<rect x='504' y='16' width='120' height='32' rx='6' fill='{}'/>"
        "<text x='564' y='38' text-anchor='middle' fill='#ffffff' font-family='sans-serif' font-size='15' font-weight='bold'>{}</text>"
        "<line x1='320' y1='130' x2='320' y2='230' stroke='#334155' stroke-width='1.5'/>"
        "<line x1='270' y1='180' x2='370' y2='180' stroke='#334155' stroke-width='1.5'/>"
        "<text x='320' y='175' text-anchor='middle' fill='#64748b' font-family='sans-serif' font-size='16'>PROXY PREVIEW FEED</text>"
        "<rect x='180' y='296' width='280' height='42' rx='8' fill='#020617' opacity='0.9'/>"
        "<text x='320' y='324' text-anchor='middle' fill='#38bdf8' font-family='monospace' font-size='22' font-weight='bold'>{}</text>"
        "</svg>",
        camera_id,
        tally_color,
        tally_label,
        tc);
    return QByteArray(svg.data(), static_cast<qsizetype>(svg.size()));
}

ApiServer::HttpResponse ApiServer::json_response(int status, const nlohmann::json &payload) {
    const std::string dumped = payload.dump();
    HttpResponse resp{};
    resp.status_code = status;
    resp.reason = reason_phrase_for(status);
    resp.content_type = "application/json; charset=utf-8";
    resp.body = QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size()));
    return resp;
}

QByteArray ApiServer::reason_phrase_for(int status) {
    switch (status) {
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 204:
        return "No Content";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 409:
        return "Conflict";
    case 500:
        return "Internal Server Error";
    case 503:
        return "Service Unavailable";
    default:
        return "OK";
    }
}

QByteArray ApiServer::mime_type_for_path(const QString &path) {
    const QString lower = path.toLower();
    if (lower.endsWith(QStringLiteral(".html")) || lower.endsWith(QStringLiteral(".htm"))) {
        return "text/html; charset=utf-8";
    }
    if (lower.endsWith(QStringLiteral(".js")) || lower.endsWith(QStringLiteral(".mjs"))) {
        return "application/javascript; charset=utf-8";
    }
    if (lower.endsWith(QStringLiteral(".css"))) {
        return "text/css; charset=utf-8";
    }
    if (lower.endsWith(QStringLiteral(".svg"))) {
        return "image/svg+xml";
    }
    if (lower.endsWith(QStringLiteral(".png"))) {
        return "image/png";
    }
    if (lower.endsWith(QStringLiteral(".jpg")) || lower.endsWith(QStringLiteral(".jpeg"))) {
        return "image/jpeg";
    }
    if (lower.endsWith(QStringLiteral(".json"))) {
        return "application/json; charset=utf-8";
    }
    if (lower.endsWith(QStringLiteral(".ico"))) {
        return "image/x-icon";
    }
    if (lower.endsWith(QStringLiteral(".woff2"))) {
        return "font/woff2";
    }
    return "application/octet-stream";
}

QString ApiServer::url_decode(const QString &in) {
    QByteArray raw = in.toUtf8();
    raw.replace('+', ' ');
    return QUrl::fromPercentEncoding(raw);
}

} // namespace obs_pro_replay
