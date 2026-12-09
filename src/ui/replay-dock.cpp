#include "ui/replay-dock.hpp"

#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDialog>
#include <QFont>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QPainter>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <format>

namespace obs_pro_replay {

namespace {

/// Compact deterministic 25x25 QR-style matrix visual widget for local/LAN URL display.
/// Draws standard finder patterns in three corners and deterministic URL payload modules.
class UrlQrPreviewWidget : public QWidget {
public:
    explicit UrlQrPreviewWidget(const QString &url, QWidget *parent = nullptr)
        : QWidget(parent)
        , url_(url) {
        setFixedSize(180, 180);
    }

protected:
    void paintEvent(QPaintEvent * /*event*/) override {
        QPainter painter(this);
        painter.fillRect(rect(), Qt::white);

        constexpr int kSize = 25;
        const int margin = 15;
        const int cell = (std::min(width(), height()) - 2 * margin) / kSize;

        auto draw_finder = [&](int gx, int gy) {
            for (int y = 0; y < 7; ++y) {
                for (int x = 0; x < 7; ++x) {
                    const bool border = (x == 0 || x == 6 || y == 0 || y == 6);
                    const bool core = (x >= 2 && x <= 4 && y >= 2 && y <= 4);
                    if (border || core) {
                        painter.fillRect(margin + (gx + x) * cell, margin + (gy + y) * cell, cell, cell, Qt::black);
                    }
                }
            }
        };

        auto is_finder_area = [&](int x, int y) {
            const bool tl = (x < 8 && y < 8);
            const bool tr = (x >= kSize - 8 && y < 8);
            const bool bl = (x < 8 && y >= kSize - 8);
            return tl || tr || bl;
        };

        draw_finder(0, 0);
        draw_finder(kSize - 7, 0);
        draw_finder(0, kSize - 7);

        // Build deterministic hash stream from URL bytes
        QByteArray stream;
        QByteArray seed = url_.toUtf8();
        for (int round = 0; round < 3; ++round) {
            seed = QCryptographicHash::hash(seed + QByteArray::number(round), QCryptographicHash::Sha256);
            stream.append(seed);
        }

        int bit_idx = 0;
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                if (is_finder_area(x, y)) {
                    continue;
                }
                const int byte_i = (bit_idx / 8) % stream.size();
                const int bit_i = bit_idx % 8;
                ++bit_idx;
                if ((static_cast<uint8_t>(stream[byte_i]) >> bit_i) & 1u) {
                    painter.fillRect(margin + x * cell, margin + y * cell, cell, cell, Qt::black);
                }
            }
        }
    }

private:
    QString url_;
};

QString format_duration_sec(int64_t in_ns, int64_t out_ns) {
    if (out_ns <= in_ns) {
        return QStringLiteral("0.0s");
    }
    const double sec = static_cast<double>(out_ns - in_ns) / 1'000'000'000.0;
    return QString::number(sec, 'f', 1) + QStringLiteral("s");
}

QString format_angles_mask(uint32_t mask) {
    const auto angles = angles_from_mask(mask);
    if (angles.empty()) {
        return QStringLiteral("-");
    }
    QStringList parts;
    for (uint32_t c : angles) {
        parts.append(QString::number(c));
    }
    return QStringLiteral("C") + parts.join(',');
}

} // namespace

ReplayDock::ReplayDock(QWidget *parent)
    : QWidget(parent)
    , refresh_timer_(this) {
    setup_ui();
    connect(&refresh_timer_, &QTimer::timeout, this, &ReplayDock::on_refresh_timer);
    refresh_timer_.start(100); // 10 Hz responsive dock refresh
}

ReplayDock::~ReplayDock() {
    refresh_timer_.stop();
}

void ReplayDock::setup_ui() {
    setObjectName(QStringLiteral("obs_pro_replay_dock_widget"));
    setMinimumWidth(340);

    setStyleSheet(QStringLiteral(
        "QWidget#obs_pro_replay_dock_widget { background-color: #0f172a; color: #e2e8f0; }"
        "QFrame.card { background-color: #1e293b; border: 1px solid #334155; border-radius: 6px; }"
        "QPushButton { background-color: #334155; color: #f8fafc; border: 1px solid #475569; "
        "border-radius: 4px; padding: 5px 8px; font-weight: 600; }"
        "QPushButton:hover { background-color: #475569; }"
        "QPushButton:pressed { background-color: #1e293b; }"
        "QTableWidget { background-color: #0b1120; color: #e2e8f0; gridline-color: #1e293b; "
        "border: 1px solid #334155; border-radius: 4px; selection-background-color: #0284c7; }"
        "QHeaderView::section { background-color: #1e293b; color: #94a3b8; border: none; padding: 3px; }"));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    // -----------------------------------------------------------------------
    // 1. Top Status Bar: REC toggle, Large SMPTE TC, Disk, Drop Lamps, GPU
    // -----------------------------------------------------------------------
    auto *top_card = new QFrame(this);
    top_card->setProperty("class", "card");
    auto *top_layout = new QVBoxLayout(top_card);
    top_layout->setContentsMargins(8, 6, 8, 6);
    top_layout->setSpacing(5);

    auto *tc_row = new QHBoxLayout();
    rec_btn_ = new QPushButton(QStringLiteral("● REC"), top_card);
    rec_btn_->setCheckable(true);
    rec_btn_->setMinimumHeight(34);
    rec_btn_->setMinimumWidth(78);
    connect(rec_btn_, &QPushButton::clicked, this, &ReplayDock::on_recording_button_clicked);

    timecode_label_ = new QLabel(QStringLiteral("00:00:00:00"), top_card);
    QFont tc_font(QStringLiteral("Consolas"), 20, QFont::Bold);
    tc_font.setStyleHint(QFont::Monospace);
    timecode_label_->setFont(tc_font);
    timecode_label_->setAlignment(Qt::AlignCenter);
    timecode_label_->setStyleSheet(
        QStringLiteral("QLabel { color: #38bdf8; background-color: #020617; border: 1px solid #1e293b; "
                       "border-radius: 4px; padding: 2px 10px; }"));

    tc_row->addWidget(rec_btn_);
    tc_row->addWidget(timecode_label_, 1);
    top_layout->addLayout(tc_row);

    auto *disk_gpu_row = new QHBoxLayout();
    disk_label_ = new QLabel(QStringLiteral("Disk: -- GB (-- min)"), top_card);
    disk_label_->setStyleSheet(QStringLiteral("color: #cbd5e1; font-size: 11px;"));

    gpu_label_ = new QLabel(QStringLiteral("GPU 0%"), top_card);
    gpu_label_->setStyleSheet(QStringLiteral("color: #94a3b8; font-size: 11px;"));

    gpu_bar_ = new QProgressBar(top_card);
    gpu_bar_->setRange(0, 100);
    gpu_bar_->setValue(0);
    gpu_bar_->setTextVisible(false);
    gpu_bar_->setFixedWidth(68);
    gpu_bar_->setFixedHeight(10);
    gpu_bar_->setStyleSheet(
        QStringLiteral("QProgressBar { background-color: #020617; border: 1px solid #334155; border-radius: 3px; }"
                       "QProgressBar::chunk { background-color: #22c55e; border-radius: 2px; }"));

    disk_gpu_row->addWidget(disk_label_, 1);
    disk_gpu_row->addWidget(gpu_label_);
    disk_gpu_row->addWidget(gpu_bar_);
    top_layout->addLayout(disk_gpu_row);

    auto *lamps_row = new QHBoxLayout();
    lamps_row->setSpacing(3);
    for (uint32_t i = 0; i < kMaxCameraCount; ++i) {
        auto *lamp = new QLabel(QStringLiteral("C%1").arg(i + 1), top_card);
        lamp->setAlignment(Qt::AlignCenter);
        lamp->setFixedHeight(18);
        lamp->setStyleSheet(
            QStringLiteral("QLabel { background-color: #1e293b; color: #64748b; border: 1px solid #334155; "
                           "border-radius: 3px; font-size: 10px; font-weight: bold; }"));
        lamps_row->addWidget(lamp, 1);
        cam_drop_lamps_[i] = lamp;
    }
    top_layout->addLayout(lamps_row);
    root->addWidget(top_card);

    // -----------------------------------------------------------------------
    // 2. Middle Control Zone: A/B Channels + Tally, Quick Mark, Speed, Events
    // -----------------------------------------------------------------------
    auto *tally_row = new QHBoxLayout();
    tally_row->setSpacing(6);

    auto build_channel_card = [&](const QString &title, QLabel *&tally_out, QLabel *&info_out) {
        auto *card = new QFrame(this);
        card->setProperty("class", "card");
        auto *vbox = new QVBoxLayout(card);
        vbox->setContentsMargins(6, 5, 6, 5);
        vbox->setSpacing(3);

        auto *hdr = new QHBoxLayout();
        auto *lbl = new QLabel(title, card);
        lbl->setStyleSheet(QStringLiteral("font-weight: bold; color: #f1f5f9; font-size: 11px;"));
        tally_out = new QLabel(QStringLiteral("OFF-AIR"), card);
        tally_out->setAlignment(Qt::AlignCenter);
        tally_out->setFixedWidth(64);
        tally_out->setStyleSheet(
            QStringLiteral("QLabel { background-color: #1e293b; color: #64748b; border: 1px solid #475569; "
                           "border-radius: 3px; font-size: 10px; font-weight: bold; padding: 1px 4px; }"));
        hdr->addWidget(lbl);
        hdr->addStretch();
        hdr->addWidget(tally_out);
        vbox->addLayout(hdr);

        info_out = new QLabel(QStringLiteral("CAM1 | STOPPED | 1.00x"), card);
        info_out->setStyleSheet(QStringLiteral("color: #94a3b8; font-size: 11px; font-family: Consolas, monospace;"));
        vbox->addWidget(info_out);
        return card;
    };

    tally_row->addWidget(build_channel_card(QStringLiteral("OUT A"), ch_a_tally_, ch_a_info_), 1);
    tally_row->addWidget(build_channel_card(QStringLiteral("OUT B"), ch_b_tally_, ch_b_info_), 1);
    root->addLayout(tally_row);

    // Quick Mark + Play Last Event
    auto *mark_row = new QHBoxLayout();
    mark_row->setSpacing(4);
    qm5_btn_ = new QPushButton(QStringLiteral("Mark -5s"), this);
    qm10_btn_ = new QPushButton(QStringLiteral("Mark -10s"), this);
    qm15_btn_ = new QPushButton(QStringLiteral("Mark -15s"), this);
    play_last_btn_ = new QPushButton(QStringLiteral("▶ Play Last"), this);
    play_last_btn_->setStyleSheet(
        QStringLiteral("QPushButton { background-color: #0284c7; color: #ffffff; border: 1px solid #38bdf8; "
                       "border-radius: 4px; padding: 5px 8px; font-weight: bold; }"
                       "QPushButton:hover { background-color: #0369a1; }"));

    connect(qm5_btn_, &QPushButton::clicked, this, [this]() { click_quick_mark(5.0); });
    connect(qm10_btn_, &QPushButton::clicked, this, [this]() { click_quick_mark(10.0); });
    connect(qm15_btn_, &QPushButton::clicked, this, [this]() { click_quick_mark(15.0); });
    connect(play_last_btn_, &QPushButton::clicked, this, &ReplayDock::on_play_last_event_clicked);

    mark_row->addWidget(qm5_btn_);
    mark_row->addWidget(qm10_btn_);
    mark_row->addWidget(qm15_btn_);
    mark_row->addWidget(play_last_btn_, 1);
    root->addLayout(mark_row);

    // Speed presets + Play/Pause
    auto *speed_row = new QHBoxLayout();
    speed_row->setSpacing(4);
    play_pause_btn_ = new QPushButton(QStringLiteral("⏯"), this);
    play_pause_btn_->setFixedWidth(36);
    connect(play_pause_btn_, &QPushButton::clicked, this, &ReplayDock::on_play_pause_clicked);

    speed_025_btn_ = new QPushButton(QStringLiteral("0.25x"), this);
    speed_050_btn_ = new QPushButton(QStringLiteral("0.50x"), this);
    speed_075_btn_ = new QPushButton(QStringLiteral("0.75x"), this);
    speed_100_btn_ = new QPushButton(QStringLiteral("1.0x"), this);

    connect(speed_025_btn_, &QPushButton::clicked, this, [this]() { click_speed_preset(0.25); });
    connect(speed_050_btn_, &QPushButton::clicked, this, [this]() { click_speed_preset(0.50); });
    connect(speed_075_btn_, &QPushButton::clicked, this, [this]() { click_speed_preset(0.75); });
    connect(speed_100_btn_, &QPushButton::clicked, this, [this]() { click_speed_preset(1.00); });

    speed_row->addWidget(play_pause_btn_);
    speed_row->addWidget(speed_025_btn_, 1);
    speed_row->addWidget(speed_050_btn_, 1);
    speed_row->addWidget(speed_075_btn_, 1);
    speed_row->addWidget(speed_100_btn_, 1);
    root->addLayout(speed_row);

    // Compact Event List
    events_table_ = new QTableWidget(0, 4, this);
    events_table_->setHorizontalHeaderLabels(
        {QStringLiteral("TC In"), QStringLiteral("Title"), QStringLiteral("Dur"), QStringLiteral("Cam")});
    events_table_->horizontalHeader()->setStretchLastSection(false);
    events_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    events_table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    events_table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    events_table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    events_table_->verticalHeader()->setVisible(false);
    events_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    events_table_->setSelectionMode(QAbstractItemView::SingleSelection);
    events_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    events_table_->setMinimumHeight(130);
    connect(events_table_, &QTableWidget::cellDoubleClicked, this, &ReplayDock::on_event_table_double_clicked);
    root->addWidget(events_table_, 1);

    // -----------------------------------------------------------------------
    // 3. Crash Recovery Banner (visible when unclean shutdown detected)
    // -----------------------------------------------------------------------
    recovery_banner_ = new QFrame(this);
    recovery_banner_->setVisible(false);
    recovery_banner_->setStyleSheet(
        QStringLiteral("QFrame { background-color: #451a03; border: 1px solid #f59e0b; border-radius: 5px; }"));
    auto *rec_layout = new QHBoxLayout(recovery_banner_);
    rec_layout->setContentsMargins(8, 5, 8, 5);
    recovery_label_ = new QLabel(QStringLiteral("⚠ 偵測到未正常關閉場次"), recovery_banner_);
    recovery_label_->setStyleSheet(QStringLiteral("color: #fde68a; font-weight: bold; font-size: 11px;"));
    recovery_btn_ = new QPushButton(QStringLiteral("一鍵恢復上次重播場次"), recovery_banner_);
    recovery_btn_->setStyleSheet(
        QStringLiteral("QPushButton { background-color: #d97706; color: #ffffff; border: none; "
                       "border-radius: 4px; padding: 4px 8px; font-weight: bold; }"
                       "QPushButton:hover { background-color: #b45309; }"));
    connect(recovery_btn_, &QPushButton::clicked, this, &ReplayDock::on_crash_recovery_clicked);
    rec_layout->addWidget(recovery_label_, 1);
    rec_layout->addWidget(recovery_btn_);
    root->addWidget(recovery_banner_);

    // -----------------------------------------------------------------------
    // 4. Bottom Action Bar: Web UI / QR Code & Full Settings Dialog
    // -----------------------------------------------------------------------
    auto *bottom_row = new QHBoxLayout();
    bottom_row->setSpacing(6);
    web_ui_btn_ = new QPushButton(QStringLiteral("🌐 Web UI / QR Code"), this);
    settings_btn_ = new QPushButton(QStringLiteral("⚙ 完整設定"), this);
    connect(web_ui_btn_, &QPushButton::clicked, this, &ReplayDock::on_open_web_ui_clicked);
    connect(settings_btn_, &QPushButton::clicked, this, &ReplayDock::on_open_settings_clicked);

    bottom_row->addWidget(web_ui_btn_, 1);
    bottom_row->addWidget(settings_btn_, 1);
    root->addLayout(bottom_row);
}

void ReplayDock::set_context(ReplayDockContext context) {
    context_ = std::move(context);
    if (context_.api_server != nullptr) {
        if (context_.api_server->is_running()) {
            set_web_ui_url(context_.api_server->base_url(), context_.api_server->config().requires_auth());
        }
        connect(context_.api_server, &ApiServer::eventsChanged, this, &ReplayDock::refresh_events, Qt::UniqueConnection);
        connect(context_.api_server, &ApiServer::stateChanged, this, &ReplayDock::refresh_all, Qt::UniqueConnection);
    }
    refresh_all();
    refresh_events();
}

void ReplayDock::set_web_ui_url(const QString &url, bool pin_required) {
    if (!url.isEmpty()) {
        web_ui_url_ = url;
    }
    pin_required_ = pin_required;
}

void ReplayDock::set_dirty_session_available(bool available) {
    has_dirty_override_ = true;
    dirty_session_override_ = available;
    recovery_banner_->setVisible(available);
}

void ReplayDock::refresh_all() {
    update_status_bar();
    update_channels_and_tally();

    bool show_recovery = false;
    if (has_dirty_override_) {
        show_recovery = dirty_session_override_;
    } else if (context_.session_store != nullptr && context_.session_store->is_open()) {
        show_recovery = context_.session_store->has_unclean_shutdown();
    }
    recovery_banner_->setVisible(show_recovery);
}

void ReplayDock::refresh_events() {
    events_table_->setRowCount(0);
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return;
    }

    EventFilter filter{};
    if (!context_.session_id.empty()) {
        filter.session_id = context_.session_id;
    }
    const auto events = context_.session_store->list_events(filter);

    // Show newest events first (up to 50 in compact dock)
    const size_t limit = std::min<size_t>(events.size(), 50);
    events_table_->setRowCount(static_cast<int>(limit));

    for (size_t i = 0; i < limit; ++i) {
        const auto &ev = events[events.size() - 1 - i];
        const int row = static_cast<int>(i);

        auto *tc_item = new QTableWidgetItem(QString::fromStdString(ev.in_timecode));
        tc_item->setData(Qt::UserRole, QString::fromStdString(ev.event_id));
        auto *title_item = new QTableWidgetItem(
            (ev.starred ? QStringLiteral("★ ") : QString{}) + QString::fromStdString(ev.title));
        auto *dur_item = new QTableWidgetItem(format_duration_sec(ev.in_pts_ns, ev.out_pts_ns));
        auto *ang_item = new QTableWidgetItem(format_angles_mask(ev.angles_mask));

        events_table_->setItem(row, 0, tc_item);
        events_table_->setItem(row, 1, title_item);
        events_table_->setItem(row, 2, dur_item);
        events_table_->setItem(row, 3, ang_item);
    }
}

void ReplayDock::update_status_bar() {
    // Master SMPTE timecode
    if (context_.clock != nullptr) {
        const auto tc = context_.clock->pts_to_timecode(context_.clock->now_ns());
        timecode_label_->setText(QString::fromStdString(tc.to_string()));
    }

    // Recording button state
    const bool recording = (context_.engine != nullptr && context_.engine->state() == EngineState::Recording);
    rec_btn_->setChecked(recording);
    if (recording) {
        rec_btn_->setText(QStringLiteral("● REC"));
        rec_btn_->setStyleSheet(
            QStringLiteral("QPushButton { background-color: #dc2626; color: #ffffff; border: 1px solid #f87171; "
                           "border-radius: 4px; font-weight: bold; }"));
    } else {
        rec_btn_->setText(QStringLiteral("○ IDLE"));
        rec_btn_->setStyleSheet(
            QStringLiteral("QPushButton { background-color: #334155; color: #e2e8f0; border: 1px solid #475569; "
                           "border-radius: 4px; font-weight: bold; }"));
    }

    // Telemetry: Disk, GPU, per-camera drop indicators
    ApiTelemetrySnapshot tele{};
    if (context_.telemetry_provider) {
        tele = context_.telemetry_provider();
    }

    disk_label_->setText(QStringLiteral("Disk: %1 GB (~%2 min)")
                             .arg(tele.disk_free_gb, 0, 'f', 1)
                             .arg(static_cast<int>(std::round(tele.estimated_remaining_minutes))));
    disk_label_->setStyleSheet(
        tele.buffer_warning ? QStringLiteral("color: #f87171; font-weight: bold; font-size: 11px;")
                            : QStringLiteral("color: #cbd5e1; font-size: 11px;"));

    const int gpu_pct = std::clamp(static_cast<int>(std::round(tele.gpu_load_percent)), 0, 100);
    gpu_bar_->setValue(gpu_pct);
    gpu_label_->setText(QStringLiteral("GPU %1%").arg(gpu_pct));
    const QString bar_color = (gpu_pct >= 85) ? QStringLiteral("#ef4444")
                                              : (gpu_pct >= 65 ? QStringLiteral("#f59e0b") : QStringLiteral("#22c55e"));
    gpu_bar_->setStyleSheet(
        QStringLiteral("QProgressBar { background-color: #020617; border: 1px solid #334155; border-radius: 3px; }"
                       "QProgressBar::chunk { background-color: %1; border-radius: 2px; }")
            .arg(bar_color));

    update_camera_drop_lamps(tele);
}

void ReplayDock::update_camera_drop_lamps(const ApiTelemetrySnapshot &tele) {
    for (uint32_t i = 0; i < kMaxCameraCount; ++i) {
        const uint32_t cam_id = i + 1;
        bool enabled = false;
        if (context_.engine != nullptr) {
            const auto cam = context_.engine->get_camera(cam_id);
            enabled = cam.has_value() && cam->enabled;
        }

        CameraDropTelemetry cam_tele{};
        cam_tele.camera_id = cam_id;
        for (const auto &ct : tele.camera_telemetry) {
            if (ct.camera_id == cam_id) {
                cam_tele = ct;
                break;
            }
        }

        QString bg = QStringLiteral("#1e293b");
        QString fg = QStringLiteral("#64748b");
        if (enabled) {
            if (cam_tele.health == PacerHealth::Stalled || cam_tele.dropped_frames >= 10) {
                bg = QStringLiteral("#dc2626");
                fg = QStringLiteral("#ffffff");
            } else if (cam_tele.health == PacerHealth::Degraded || cam_tele.dropped_frames > 0) {
                bg = QStringLiteral("#d97706");
                fg = QStringLiteral("#ffffff");
            } else {
                bg = QStringLiteral("#15803d");
                fg = QStringLiteral("#dcfce7");
            }
        }

        cam_drop_lamps_[i]->setStyleSheet(
            QStringLiteral("QLabel { background-color: %1; color: %2; border: 1px solid #334155; "
                           "border-radius: 3px; font-size: 10px; font-weight: bold; }")
                .arg(bg, fg));
        cam_drop_lamps_[i]->setToolTip(QStringLiteral("CAM%1: dropped=%2, dup=%3")
                                           .arg(cam_id)
                                           .arg(cam_tele.dropped_frames)
                                           .arg(cam_tele.duplicated_frames));
    }
}

void ReplayDock::update_channels_and_tally() {
    bool a_on_air = false;
    bool b_on_air = false;
    if (context_.engine != nullptr) {
        const auto tally = context_.engine->tally_state();
        a_on_air = tally.output_a_on_air;
        b_on_air = tally.output_b_on_air;
    }

    auto apply_tally_style = [](QLabel *lbl, bool on_air) {
        if (on_air) {
            lbl->setText(QStringLiteral("● ON-AIR"));
            lbl->setStyleSheet(
                QStringLiteral("QLabel { background-color: #dc2626; color: #ffffff; border: 1px solid #fca5a5; "
                               "border-radius: 3px; font-size: 10px; font-weight: bold; padding: 1px 4px; }"));
        } else {
            lbl->setText(QStringLiteral("OFF-AIR"));
            lbl->setStyleSheet(
                QStringLiteral("QLabel { background-color: #1e293b; color: #64748b; border: 1px solid #475569; "
                               "border-radius: 3px; font-size: 10px; font-weight: bold; padding: 1px 4px; }"));
        }
    };

    apply_tally_style(ch_a_tally_, a_on_air);
    apply_tally_style(ch_b_tally_, b_on_air);

    if (context_.player_a != nullptr) {
        const auto s = context_.player_a->snapshot();
        ch_a_info_->setText(QStringLiteral("CAM%1 | %2 | %3x")
                                .arg(s.active_camera_id)
                                .arg(QString::fromLatin1(playback_state_name(s.state)))
                                .arg(s.speed, 0, 'f', 2));
    }
    if (context_.player_b != nullptr) {
        const auto s = context_.player_b->snapshot();
        ch_b_info_->setText(QStringLiteral("CAM%1 | %2 | %3x")
                                .arg(s.active_camera_id)
                                .arg(QString::fromLatin1(playback_state_name(s.state)))
                                .arg(s.speed, 0, 'f', 2));
    }
}

void ReplayDock::on_refresh_timer() {
    refresh_all();
}

void ReplayDock::on_recording_button_clicked() {
    if (context_.engine == nullptr) {
        emit recordingToggled(rec_btn_->isChecked());
        return;
    }

    const auto run_cmd = [&](CommandType type) {
        auto fut = context_.engine->dispatch(type);
        if (!context_.engine->is_bus_running()) {
            context_.engine->process_pending();
        }
        (void)fut.get();
    };

    const EngineState st = context_.engine->state();
    if (st == EngineState::Recording) {
        run_cmd(CommandType::StopRecording);
        run_cmd(CommandType::CompleteDrain);
    } else {
        if (st == EngineState::Idle) {
            run_cmd(CommandType::Arm);
        }
        if (context_.engine->state() == EngineState::Armed) {
            run_cmd(CommandType::StartRecording);
        }
    }

    refresh_all();
    emit recordingToggled(context_.engine->state() == EngineState::Recording);
}

void ReplayDock::click_recording_toggle() {
    on_recording_button_clicked();
}

void ReplayDock::click_quick_mark(double seconds) {
    if (context_.engine != nullptr) {
        const auto res = context_.engine->quick_mark(seconds, MarkSource::Live);
        if (res.ok && res.event.has_value()) {
            if (context_.api_server != nullptr) {
                context_.api_server->broadcast_event_added(*res.event);
            }
            refresh_events();
        }
    }
    emit quickMarkTriggered(seconds);
}

void ReplayDock::play_event_by_id(const std::string &event_id) {
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        return;
    }
    const auto ev = context_.session_store->get_event(event_id);
    if (!ev.has_value()) {
        return;
    }

    const auto angles = angles_from_mask(ev->angles_mask);
    const uint32_t cam_id = angles.empty() ? 1u : angles.front();

    if (context_.dual_controller != nullptr) {
        (void)context_.dual_controller->switch_angle(ReplayChannel::A, cam_id);
        (void)context_.dual_controller->seek_to_pts(ReplayChannel::A, ev->in_pts_ns);
        (void)context_.dual_controller->play(ReplayChannel::A);
    } else if (context_.player_a != nullptr) {
        (void)context_.player_a->switch_angle(cam_id);
        (void)context_.player_a->seek_to_pts(ev->in_pts_ns);
        (void)context_.player_a->play();
    }

    if (context_.engine != nullptr) {
        context_.engine->set_channel_active_event(ReplayChannel::A, ev->event_id);
    }
    context_.session_store->set_event_played(ev->event_id, true);
    refresh_all();
    refresh_events();
    emit playLastEventRequested(QString::fromStdString(ev->event_id));
}

void ReplayDock::on_play_last_event_clicked() {
    if (context_.session_store == nullptr || !context_.session_store->is_open()) {
        emit playLastEventRequested(QString{});
        return;
    }

    EventFilter filter{};
    if (!context_.session_id.empty()) {
        filter.session_id = context_.session_id;
    }
    const auto events = context_.session_store->list_events(filter);
    if (events.empty()) {
        emit playLastEventRequested(QString{});
        return;
    }
    play_event_by_id(events.back().event_id);
}

void ReplayDock::click_play_last_event() {
    on_play_last_event_clicked();
}

void ReplayDock::on_play_pause_clicked() {
    if (context_.player_a == nullptr) {
        return;
    }
    const bool is_playing = (context_.player_a->state() == PlaybackState::Playing);
    if (is_playing) {
        if (context_.dual_controller) {
            context_.dual_controller->pause(ReplayChannel::A);
        } else {
            context_.player_a->pause();
        }
    } else {
        if (context_.dual_controller) {
            (void)context_.dual_controller->play(ReplayChannel::A);
        } else {
            (void)context_.player_a->play();
        }
    }
    refresh_all();
}

void ReplayDock::click_speed_preset(double speed) {
    if (context_.dual_controller != nullptr) {
        const double applied = context_.dual_controller->set_speed(ReplayChannel::A, speed);
        if (context_.audio_processor != nullptr && context_.player_a != nullptr) {
            context_.audio_processor->update_playback(context_.player_a->active_camera_id(), applied);
        }
    } else if (context_.player_a != nullptr) {
        const double applied = context_.player_a->set_speed(speed);
        if (context_.audio_processor != nullptr) {
            context_.audio_processor->update_playback(context_.player_a->active_camera_id(), applied);
        }
    }
    refresh_all();
    emit speedSelected(speed);
}

void ReplayDock::on_event_table_double_clicked(int row, int /*column*/) {
    auto *item = events_table_->item(row, 0);
    if (item == nullptr) {
        return;
    }
    const QString eid = item->data(Qt::UserRole).toString();
    if (!eid.isEmpty()) {
        play_event_by_id(eid.toStdString());
    }
}

void ReplayDock::on_open_web_ui_clicked() {
    emit openWebUiRequested(web_ui_url_);
    show_web_ui_qr_dialog();
}

void ReplayDock::show_web_ui_qr_dialog() {
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("OBS Pro Replay — Web Control Console"));
    auto *layout = new QVBoxLayout(&dlg);
    layout->setAlignment(Qt::AlignCenter);

    auto *title = new QLabel(QStringLiteral("Web UI Control Console URL"), &dlg);
    title->setStyleSheet(QStringLiteral("font-weight: bold; font-size: 13px;"));
    title->setAlignment(Qt::AlignCenter);
    layout->addWidget(title);

    auto *qr = new UrlQrPreviewWidget(web_ui_url_, &dlg);
    layout->addWidget(qr, 0, Qt::AlignCenter);

    auto *url_lbl = new QLabel(web_ui_url_, &dlg);
    url_lbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
    url_lbl->setAlignment(Qt::AlignCenter);
    url_lbl->setStyleSheet(QStringLiteral("font-family: Consolas, monospace; font-size: 13px; color: #38bdf8;"));
    layout->addWidget(url_lbl);

    if (pin_required_) {
        auto *pin_lbl = new QLabel(QStringLiteral("🔒 LAN PIN authentication enabled"), &dlg);
        pin_lbl->setAlignment(Qt::AlignCenter);
        pin_lbl->setStyleSheet(QStringLiteral("color: #f59e0b;"));
        layout->addWidget(pin_lbl);
    }

    auto *btns = new QHBoxLayout();
    auto *copy_btn = new QPushButton(QStringLiteral("Copy URL"), &dlg);
    auto *open_btn = new QPushButton(QStringLiteral("Open Browser"), &dlg);
    auto *close_btn = new QPushButton(QStringLiteral("Close"), &dlg);

    connect(copy_btn, &QPushButton::clicked, &dlg, [this]() {
        if (auto *cb = QApplication::clipboard(); cb != nullptr) {
            cb->setText(web_ui_url_);
        }
    });
    connect(open_btn, &QPushButton::clicked, &dlg, [this]() {
        QDesktopServices::openUrl(QUrl(web_ui_url_));
    });
    connect(close_btn, &QPushButton::clicked, &dlg, &QDialog::accept);

    btns->addWidget(copy_btn);
    btns->addWidget(open_btn);
    btns->addWidget(close_btn);
    layout->addLayout(btns);
    dlg.exec();
}

void ReplayDock::on_open_settings_clicked() {
    emit openSettingsRequested();
}

void ReplayDock::click_open_settings() {
    on_open_settings_clicked();
}

void ReplayDock::on_crash_recovery_clicked() {
    CrashRecoveryResult res{};
    if (context_.recovery_handler) {
        res = context_.recovery_handler();
    } else if (context_.session_store != nullptr && context_.session_store->is_open()) {
        res = context_.session_store->recover_latest_dirty_session();
    }

    if (res.ok) {
        has_dirty_override_ = true;
        dirty_session_override_ = false;
        recovery_banner_->setVisible(false);
        refresh_events();
        refresh_all();
    }
    emit crashRecoveryCompleted(res.ok, static_cast<int>(res.events.size()));
}

void ReplayDock::click_crash_recovery() {
    on_crash_recovery_clicked();
}

QString ReplayDock::timecode_text() const {
    return timecode_label_ ? timecode_label_->text() : QString{};
}

QString ReplayDock::disk_status_text() const {
    return disk_label_ ? disk_label_->text() : QString{};
}

int ReplayDock::gpu_load_percent() const {
    return gpu_bar_ ? gpu_bar_->value() : 0;
}

bool ReplayDock::is_recording_checked() const {
    return rec_btn_ && rec_btn_->isChecked();
}

bool ReplayDock::is_channel_a_on_air() const {
    return ch_a_tally_ && ch_a_tally_->text().contains(QStringLiteral("ON-AIR"));
}

bool ReplayDock::is_channel_b_on_air() const {
    return ch_b_tally_ && ch_b_tally_->text().contains(QStringLiteral("ON-AIR"));
}

bool ReplayDock::is_recovery_banner_visible() const {
    return recovery_banner_ && !recovery_banner_->isHidden();
}

int ReplayDock::event_row_count() const {
    return events_table_ ? events_table_->rowCount() : 0;
}

} // namespace obs_pro_replay
