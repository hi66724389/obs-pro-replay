#pragma once

#include "automation/clip-exporter.hpp"
#include "automation/stinger-director.hpp"
#include "core/master-clock.hpp"
#include "core/plugin-settings.hpp"
#include "core/replay-engine.hpp"
#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"
#include "playback/audio-processor.hpp"
#include "playback/channel-player.hpp"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace obs_pro_replay {

struct CameraDropTelemetry {
    uint32_t camera_id = 1;
    uint64_t dropped_frames = 0;
    uint64_t duplicated_frames = 0;
    PacerHealth health = PacerHealth::Idle;
};

struct ApiTelemetrySnapshot {
    double disk_free_gb = 0.0;
    double disk_total_gb = 0.0;
    double estimated_remaining_minutes = 0.0;
    double gpu_load_percent = 0.0;
    bool buffer_warning = false;
    std::string buffer_warning_message;
    std::vector<CameraDropTelemetry> camera_telemetry;
};

struct ApiServerContext {
    MasterClock *clock = nullptr;
    ReplayEngine *engine = nullptr;
    SessionStore *session_store = nullptr;
    DualChannelController *dual_controller = nullptr;
    ChannelPlayer *player_a = nullptr;
    ChannelPlayer *player_b = nullptr;
    StingerDirector *stinger_director = nullptr;
    AudioProcessor *audio_processor = nullptr;
    ClipExporter *clip_exporter = nullptr;
    std::array<ChunkIndex *, kMaxCameraCount> camera_indices{};
    std::string session_id;

    std::function<ApiTelemetrySnapshot()> telemetry_provider;
    std::function<CrashRecoveryResult()> recovery_handler;
};

struct ApiServerConfig {
    QString bind_address = QStringLiteral("127.0.0.1");
    uint16_t port = 8990;
    bool allow_lan_access = false;
    QString pin_code;
    QString auth_token;
    uint32_t ws_tick_hz = 20;
    QString static_root;

    [[nodiscard]] bool requires_auth() const;
    [[nodiscard]] QString effective_bind_address() const;
    [[nodiscard]] static ApiServerConfig from_network_settings(const NetworkApiSettings &net);
};

/// Embedded HTTP/1.1 REST + RFC 6455 WebSocket server built directly on Qt6::Network (QTcpServer).
/// Zero external dependencies; serves REST control API, throttled 10-30Hz WS telemetry & Proxy Preview,
/// and embedded/static Web UI SPA assets.
class ApiServer : public QObject {
    Q_OBJECT

public:
    explicit ApiServer(QObject *parent = nullptr);
    ~ApiServer() override;

    void set_context(ApiServerContext context);
    [[nodiscard]] const ApiServerContext &context() const noexcept { return context_; }

    void set_static_root(const QString &path);
    [[nodiscard]] QString static_root() const { return config_.static_root; }

    /// Start listening with the supplied configuration.
    /// Rejects LAN bindings unless a valid 4-6 digit PIN code is provided.
    bool start(const ApiServerConfig &config, QString *error_out = nullptr);
    void stop();

    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] uint16_t bound_port() const noexcept;
    [[nodiscard]] QString bound_address() const;
    [[nodiscard]] QString base_url() const;
    [[nodiscard]] const ApiServerConfig &config() const noexcept { return config_; }
    [[nodiscard]] size_t websocket_client_count() const noexcept;

    /// Build the full JSON state snapshot returned by GET /api/v1/state.
    [[nodiscard]] nlohmann::json build_state_json() const;

    /// Immediate WebSocket broadcast helpers.
    void broadcast_event_added(const ReplayEventRecord &event);
    void broadcast_event_updated(const ReplayEventRecord &event);
    void broadcast_event_deleted(const std::string &event_id);
    void broadcast_tally_changed(const OnAirTallyState &tally);
    void broadcast_buffer_warning(
        const QString &level,
        const QString &message,
        double disk_free_gb);

    /// Push a low-latency Proxy Preview frame (e.g. JPEG/PNG/SVG) to subscribed WebSocket clients.
    void push_proxy_preview_frame(
        uint32_t camera_id,
        const QByteArray &frame_bytes,
        const QString &mime_type = QStringLiteral("image/jpeg"),
        const QString &timecode = {});

    /// Static RFC 6455 WebSocket accept-key computation helper (exposed for unit testing).
    [[nodiscard]] static QByteArray compute_websocket_accept(const QByteArray &client_key);

signals:
    void serverStarted(const QString &url);
    void serverStopped();
    void stateChanged();
    void eventsChanged();

private slots:
    void on_new_connection();
    void on_socket_ready_read();
    void on_socket_disconnected();
    void on_tick_timer();

private:
    struct HttpRequest {
        QString method;
        QString raw_target;
        QString path;
        QHash<QString, QString> query_params;
        QHash<QString, QString> headers; // lowercased header names
        QByteArray body;
    };

    struct HttpResponse {
        int status_code = 200;
        QByteArray reason = "OK";
        QByteArray content_type = "application/json; charset=utf-8";
        QByteArray body;
        std::vector<std::pair<QByteArray, QByteArray>> extra_headers;
    };

    struct ConnectionState {
        QByteArray buffer;
        bool is_websocket = false;
        bool preview_subscribed = true;
        uint32_t preview_camera_id = 1;
    };

    void process_http_buffer(QTcpSocket *socket, ConnectionState &conn);
    void process_websocket_buffer(QTcpSocket *socket, ConnectionState &conn);
    bool try_parse_http_request(QByteArray &buffer, HttpRequest &out_req, bool &malformed) const;
    void handle_http_request(QTcpSocket *socket, ConnectionState &conn, const HttpRequest &req);
    void handle_websocket_upgrade(QTcpSocket *socket, ConnectionState &conn, const HttpRequest &req);
    void handle_websocket_text_message(QTcpSocket *socket, ConnectionState &conn, const QByteArray &payload);

    [[nodiscard]] bool is_authorized(const HttpRequest &req) const;
    [[nodiscard]] HttpResponse route_api_request(const HttpRequest &req);
    [[nodiscard]] HttpResponse serve_static_asset(const QString &request_path) const;

    // REST route handlers
    HttpResponse handle_get_state();
    HttpResponse handle_recording_start();
    HttpResponse handle_recording_stop();
    HttpResponse handle_mark_in(const nlohmann::json &body);
    HttpResponse handle_mark_out(const nlohmann::json &body);
    HttpResponse handle_mark_quick(const nlohmann::json &body);
    HttpResponse handle_channel_transport(ReplayChannel ch, const nlohmann::json &body);
    HttpResponse handle_channel_speed(ReplayChannel ch, const nlohmann::json &body);
    HttpResponse handle_channel_angle(ReplayChannel ch, const nlohmann::json &body);
    HttpResponse handle_get_events(const QHash<QString, QString> &query);
    HttpResponse handle_play_event(const std::string &event_id, const nlohmann::json &body);
    HttpResponse handle_patch_event(const std::string &event_id, const nlohmann::json &body);
    HttpResponse handle_delete_event(const std::string &event_id);
    HttpResponse handle_export(const nlohmann::json &body);
    HttpResponse handle_set_bank(uint32_t bank_index);
    HttpResponse handle_crash_recovery();

    void send_http_response(QTcpSocket *socket, const HttpResponse &resp) const;
    void send_ws_frame(QTcpSocket *socket, uint8_t opcode, const QByteArray &payload) const;
    void broadcast_ws_json(const nlohmann::json &msg);
    [[nodiscard]] nlohmann::json build_event_json(const ReplayEventRecord &ev) const;
    [[nodiscard]] nlohmann::json build_channel_json(ReplayChannel ch) const;
    [[nodiscard]] nlohmann::json build_tick_json() const;
    [[nodiscard]] QByteArray build_synthetic_preview_svg(uint32_t camera_id) const;

    static HttpResponse json_response(int status, const nlohmann::json &payload);
    static QByteArray reason_phrase_for(int status);
    static QByteArray mime_type_for_path(const QString &path);
    static QString url_decode(const QString &in);

    QTcpServer server_;
    QTimer tick_timer_;
    ApiServerConfig config_{};
    ApiServerContext context_{};
    QHash<QTcpSocket *, ConnectionState> connections_;

    bool last_tally_a_ = false;
    bool last_tally_b_ = false;
    bool last_buffer_warning_ = false;
    uint64_t tick_counter_ = 0;

    // Latest cached proxy preview frame per camera (1..8)
    struct CachedPreviewFrame {
        QByteArray data;
        QString mime_type;
        QString timecode;
    };
    std::map<uint32_t, CachedPreviewFrame> latest_preview_frames_;
};

} // namespace obs_pro_replay
