#include "ui/settings-dialog.hpp"

#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QVBoxLayout>

#include <algorithm>
#include <format>

namespace obs_pro_replay {

namespace {

void populate_editable_combo(QComboBox *combo, const QStringList &items, const QString &current_text) {
    if (combo == nullptr) {
        return;
    }
    const QString keep = current_text.isEmpty() ? combo->currentText() : current_text;
    combo->clear();
    combo->addItems(items);
    if (!keep.isEmpty()) {
        const int idx = combo->findText(keep);
        if (idx >= 0) {
            combo->setCurrentIndex(idx);
        } else {
            combo->setEditText(keep);
        }
    }
}

void select_gop_combo(QComboBox *combo, uint32_t gop) {
    const int idx = combo->findData(static_cast<int>(gop));
    if (idx >= 0) {
        combo->setCurrentIndex(idx);
    } else {
        combo->setCurrentIndex(2); // 15 frames default
    }
}

} // namespace

SettingsDialog::SettingsDialog(
    const PluginSettings &initial_settings,
    const SettingsDialogOptions &options,
    QWidget *parent)
    : QDialog(parent)
    , options_(options) {
    setWindowTitle(QStringLiteral("OBS Pro Replay — Settings"));
    setMinimumSize(720, 560);

    auto *root = new QVBoxLayout(this);
    root->setSpacing(10);

    tabs_ = new QTabWidget(this);
    tabs_->addTab(build_cameras_tab(), QStringLiteral("1. Camera Bindings"));
    tabs_->addTab(build_encoding_storage_tab(), QStringLiteral("2. Encoding & Storage"));
    tabs_->addTab(build_transitions_audio_tab(), QStringLiteral("3. Transitions & Audio"));
    tabs_->addTab(build_network_api_tab(), QStringLiteral("4. Network & API"));
    root->addWidget(tabs_, 1);

    validation_banner_ = new QLabel(this);
    validation_banner_->setWordWrap(true);
    validation_banner_->setVisible(false);
    validation_banner_->setStyleSheet(
        QStringLiteral("QLabel { background-color: #450a0a; color: #fecaca; border: 1px solid #ef4444; "
                       "border-radius: 4px; padding: 6px 10px; font-weight: bold; }"));
    root->addWidget(validation_banner_);

    auto *btn_row = new QHBoxLayout();
    btn_row->addStretch();
    apply_btn_ = new QPushButton(QStringLiteral("Apply"), this);
    ok_btn_ = new QPushButton(QStringLiteral("Save & Close"), this);
    cancel_btn_ = new QPushButton(QStringLiteral("Cancel"), this);
    ok_btn_->setDefault(true);

    connect(apply_btn_, &QPushButton::clicked, this, &SettingsDialog::on_apply_clicked);
    connect(ok_btn_, &QPushButton::clicked, this, &SettingsDialog::on_ok_clicked);
    connect(cancel_btn_, &QPushButton::clicked, this, &QDialog::reject);

    btn_row->addWidget(apply_btn_);
    btn_row->addWidget(ok_btn_);
    btn_row->addWidget(cancel_btn_);
    root->addLayout(btn_row);

    set_available_options(options_);
    load_settings(initial_settings);
}

QWidget *SettingsDialog::build_cameras_tab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *cam_group = new QGroupBox(QStringLiteral("Multi-Camera Sources (1-8) & Sync Offset"), page);
    auto *grid = new QGridLayout(cam_group);
    grid->addWidget(new QLabel(QStringLiteral("Active"), cam_group), 0, 0);
    grid->addWidget(new QLabel(QStringLiteral("Camera"), cam_group), 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("OBS Source"), cam_group), 0, 2);
    grid->addWidget(new QLabel(QStringLiteral("Sync Offset (ms)"), cam_group), 0, 3);

    for (uint32_t i = 0; i < kMaxCameraCount; ++i) {
        const uint32_t cam_id = i + 1;
        const int row = static_cast<int>(i) + 1;

        auto *chk = new QCheckBox(cam_group);
        auto *lbl = new QLabel(QStringLiteral("CAM %1").arg(cam_id), cam_group);
        auto *combo = new QComboBox(cam_group);
        combo->setEditable(true);
        combo->setMinimumWidth(240);

        auto *spin = new QSpinBox(cam_group);
        spin->setRange(kMinSyncOffsetMs, kMaxSyncOffsetMs);
        spin->setSuffix(QStringLiteral(" ms"));
        spin->setSingleStep(5);

        grid->addWidget(chk, row, 0, Qt::AlignCenter);
        grid->addWidget(lbl, row, 1);
        grid->addWidget(combo, row, 2);
        grid->addWidget(spin, row, 3);

        camera_rows_[i] = CameraRowWidgets{
            .enabled_check = chk,
            .source_combo = combo,
            .sync_offset_spin = spin,
        };
    }
    grid->setColumnStretch(2, 1);
    layout->addWidget(cam_group);

    auto *audio_group = new QGroupBox(QStringLiteral("Audio Source & Audio Lock"), page);
    auto *audio_form = new QFormLayout(audio_group);

    audio_source_combo_ = new QComboBox(audio_group);
    audio_source_combo_->setEditable(true);
    audio_form->addRow(QStringLiteral("Master Audio Source:"), audio_source_combo_);

    audio_mode_combo_ = new QComboBox(audio_group);
    audio_mode_combo_->addItem(QStringLiteral("Follow Active Video Camera"), static_cast<int>(AudioMode::FollowVideo));
    audio_mode_combo_->addItem(QStringLiteral("Audio Lock to Fixed Camera"), static_cast<int>(AudioMode::LockedCam));
    audio_form->addRow(QStringLiteral("Audio Routing Mode:"), audio_mode_combo_);

    audio_lock_cam_combo_ = new QComboBox(audio_group);
    for (uint32_t cam = kMinCameraCount; cam <= kMaxCameraCount; ++cam) {
        audio_lock_cam_combo_->addItem(QStringLiteral("CAM %1").arg(cam), static_cast<int>(cam));
    }
    audio_form->addRow(QStringLiteral("Audio Lock Camera:"), audio_lock_cam_combo_);

    layout->addWidget(audio_group);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::build_encoding_storage_tab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *mode_row = new QHBoxLayout();
    mode_a_radio_ = new QRadioButton(QStringLiteral("Mode A: Inherit OBS Recording Profile"), page);
    mode_b_radio_ = new QRadioButton(QStringLiteral("Mode B: Custom Hardware Acceleration"), page);
    connect(mode_a_radio_, &QRadioButton::toggled, this, &SettingsDialog::on_encoder_mode_changed);
    connect(mode_b_radio_, &QRadioButton::toggled, this, &SettingsDialog::on_encoder_mode_changed);
    mode_row->addWidget(mode_a_radio_);
    mode_row->addWidget(mode_b_radio_);
    mode_row->addStretch();
    layout->addLayout(mode_row);

    // Mode A Group
    mode_a_group_ = new QGroupBox(QStringLiteral("Mode A — OBS Profile Inheritance"), page);
    auto *mode_a_form = new QFormLayout(mode_a_group_);
    smart_gop_check_ = new QCheckBox(
        QStringLiteral("Enable Smart Short-GOP Protection (forces short GOP & 0 B-Frames for fast scrubbing)"),
        mode_a_group_);
    protected_gop_combo_ = new QComboBox(mode_a_group_);
    for (int gop : {1, 10, 15, 30}) {
        protected_gop_combo_->addItem(QStringLiteral("%1 frames").arg(gop), gop);
    }
    mode_a_form->addRow(smart_gop_check_);
    mode_a_form->addRow(QStringLiteral("Protected GOP Interval:"), protected_gop_combo_);
    layout->addWidget(mode_a_group_);

    // Mode B Group
    mode_b_group_ = new QGroupBox(QStringLiteral("Mode B — Custom Hardware Encoder"), page);
    auto *mode_b_grid = new QGridLayout(mode_b_group_);

    backend_combo_ = new QComboBox(mode_b_group_);
    backend_combo_->addItem(QStringLiteral("NVIDIA NVENC"), static_cast<int>(HardwareEncoderBackend::Nvenc));
    backend_combo_->addItem(QStringLiteral("AMD AMF"), static_cast<int>(HardwareEncoderBackend::Amf));
    backend_combo_->addItem(QStringLiteral("Intel QuickSync (QSV)"), static_cast<int>(HardwareEncoderBackend::Qsv));
    backend_combo_->addItem(QStringLiteral("CPU x264"), static_cast<int>(HardwareEncoderBackend::X264));

    codec_combo_ = new QComboBox(mode_b_group_);
    codec_combo_->addItem(QStringLiteral("H.264 / AVC"), static_cast<int>(VideoCodec::H264));
    codec_combo_->addItem(QStringLiteral("H.265 / HEVC"), static_cast<int>(VideoCodec::Hevc));

    custom_gop_combo_ = new QComboBox(mode_b_group_);
    for (int gop : {1, 10, 15, 30}) {
        custom_gop_combo_->addItem(QStringLiteral("%1 frames").arg(gop), gop);
    }

    max_b_frames_spin_ = new QSpinBox(mode_b_group_);
    max_b_frames_spin_->setRange(0, 4);

    rate_control_combo_ = new QComboBox(mode_b_group_);
    rate_control_combo_->addItem(QStringLiteral("CQP"), static_cast<int>(RateControlMode::Cqp));
    rate_control_combo_->addItem(QStringLiteral("ICQ"), static_cast<int>(RateControlMode::Icq));
    rate_control_combo_->addItem(QStringLiteral("CBR"), static_cast<int>(RateControlMode::Cbr));
    rate_control_combo_->addItem(QStringLiteral("VBR"), static_cast<int>(RateControlMode::Vbr));

    bitrate_kbps_spin_ = new QSpinBox(mode_b_group_);
    bitrate_kbps_spin_->setRange(2000, 150000);
    bitrate_kbps_spin_->setSingleStep(1000);
    bitrate_kbps_spin_->setSuffix(QStringLiteral(" kbps"));

    qp_level_spin_ = new QSpinBox(mode_b_group_);
    qp_level_spin_->setRange(10, 40);

    gpu_index_spin_ = new QSpinBox(mode_b_group_);
    gpu_index_spin_->setRange(0, 7);

    override_width_spin_ = new QSpinBox(mode_b_group_);
    override_width_spin_->setRange(0, 7680);
    override_width_spin_->setSpecialValueText(QStringLiteral("Native"));

    override_height_spin_ = new QSpinBox(mode_b_group_);
    override_height_spin_->setRange(0, 4320);
    override_height_spin_->setSpecialValueText(QStringLiteral("Native"));

    mode_b_grid->addWidget(new QLabel(QStringLiteral("Encoder Backend:"), mode_b_group_), 0, 0);
    mode_b_grid->addWidget(backend_combo_, 0, 1);
    mode_b_grid->addWidget(new QLabel(QStringLiteral("Video Codec:"), mode_b_group_), 0, 2);
    mode_b_grid->addWidget(codec_combo_, 0, 3);

    mode_b_grid->addWidget(new QLabel(QStringLiteral("GOP Length:"), mode_b_group_), 1, 0);
    mode_b_grid->addWidget(custom_gop_combo_, 1, 1);
    mode_b_grid->addWidget(new QLabel(QStringLiteral("Max B-Frames:"), mode_b_group_), 1, 2);
    mode_b_grid->addWidget(max_b_frames_spin_, 1, 3);

    mode_b_grid->addWidget(new QLabel(QStringLiteral("Rate Control:"), mode_b_group_), 2, 0);
    mode_b_grid->addWidget(rate_control_combo_, 2, 1);
    mode_b_grid->addWidget(new QLabel(QStringLiteral("Bitrate / QP:"), mode_b_group_), 2, 2);
    auto *br_row = new QHBoxLayout();
    br_row->addWidget(bitrate_kbps_spin_);
    br_row->addWidget(qp_level_spin_);
    mode_b_grid->addLayout(br_row, 2, 3);

    mode_b_grid->addWidget(new QLabel(QStringLiteral("GPU Index:"), mode_b_group_), 3, 0);
    mode_b_grid->addWidget(gpu_index_spin_, 3, 1);
    mode_b_grid->addWidget(new QLabel(QStringLiteral("Downscale (WxH):"), mode_b_group_), 3, 2);
    auto *res_row = new QHBoxLayout();
    res_row->addWidget(override_width_spin_);
    res_row->addWidget(new QLabel(QStringLiteral("x"), mode_b_group_));
    res_row->addWidget(override_height_spin_);
    mode_b_grid->addLayout(res_row, 3, 3);

    layout->addWidget(mode_b_group_);

    // Storage & Ring Buffer Group
    auto *storage_group = new QGroupBox(QStringLiteral("Ring Buffer & Disk Storage"), page);
    auto *storage_form = new QFormLayout(storage_group);

    auto *dir_row = new QHBoxLayout();
    buffer_dir_edit_ = new QLineEdit(storage_group);
    buffer_dir_edit_->setPlaceholderText(QStringLiteral("Default OBS module buffer directory"));
    auto *browse_btn = new QPushButton(QStringLiteral("Browse..."), storage_group);
    connect(browse_btn, &QPushButton::clicked, this, &SettingsDialog::on_browse_buffer_dir);
    dir_row->addWidget(buffer_dir_edit_, 1);
    dir_row->addWidget(browse_btn);
    storage_form->addRow(QStringLiteral("Buffer Directory:"), dir_row);

    container_combo_ = new QComboBox(storage_group);
    container_combo_->addItem(QStringLiteral("MPEG-TS (.ts)"), static_cast<int>(ChunkContainerFormat::MpegTs));
    container_combo_->addItem(QStringLiteral("Fragmented MP4 (.fmp4)"), static_cast<int>(ChunkContainerFormat::FragmentedMp4));
    container_combo_->addItem(QStringLiteral("Raw Elementary (.raw)"), static_cast<int>(ChunkContainerFormat::Raw));
    storage_form->addRow(QStringLiteral("Chunk Container:"), container_combo_);

    ring_minutes_spin_ = new QSpinBox(storage_group);
    ring_minutes_spin_->setRange(1, 240);
    ring_minutes_spin_->setSuffix(QStringLiteral(" min"));
    storage_form->addRow(QStringLiteral("Ring Buffer Limit:"), ring_minutes_spin_);

    disk_reserve_spin_ = new QDoubleSpinBox(storage_group);
    disk_reserve_spin_->setRange(1.0, 500.0);
    disk_reserve_spin_->setDecimals(1);
    disk_reserve_spin_->setSuffix(QStringLiteral(" GB"));
    storage_form->addRow(QStringLiteral("Disk Reserve Threshold:"), disk_reserve_spin_);

    layout->addWidget(storage_group);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::build_transitions_audio_tab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *stinger_group = new QGroupBox(QStringLiteral("Stinger Transitions & Return to Live"), page);
    auto *stinger_form = new QFormLayout(stinger_group);

    stinger_enabled_check_ = new QCheckBox(QStringLiteral("Enable Automated Stinger Director"), stinger_group);
    stinger_form->addRow(stinger_enabled_check_);

    intro_stinger_combo_ = new QComboBox(stinger_group);
    intro_stinger_combo_->setEditable(true);
    stinger_form->addRow(QStringLiteral("Intro Stinger Transition:"), intro_stinger_combo_);

    replay_scene_combo_ = new QComboBox(stinger_group);
    replay_scene_combo_->setEditable(true);
    stinger_form->addRow(QStringLiteral("Replay Target Scene:"), replay_scene_combo_);

    cut_point_spin_ = new QSpinBox(stinger_group);
    cut_point_spin_->setRange(0, 5000);
    cut_point_spin_->setSingleStep(25);
    cut_point_spin_->setSuffix(QStringLiteral(" ms"));
    stinger_form->addRow(QStringLiteral("Intro Cut Point Delay:"), cut_point_spin_);

    outro_stinger_combo_ = new QComboBox(stinger_group);
    outro_stinger_combo_->setEditable(true);
    stinger_form->addRow(QStringLiteral("Outro Stinger Transition:"), outro_stinger_combo_);

    outro_lead_spin_ = new QSpinBox(stinger_group);
    outro_lead_spin_->setRange(0, 5000);
    outro_lead_spin_->setSingleStep(25);
    outro_lead_spin_->setSuffix(QStringLiteral(" ms"));
    stinger_form->addRow(QStringLiteral("Outro Lead Time Before Out:"), outro_lead_spin_);

    auto_return_live_check_ = new QCheckBox(QStringLiteral("Auto Return to Live Scene after Replay Ends"), stinger_group);
    stinger_form->addRow(auto_return_live_check_);

    live_scene_combo_ = new QComboBox(stinger_group);
    live_scene_combo_->setEditable(true);
    stinger_form->addRow(QStringLiteral("Target Live Scene:"), live_scene_combo_);

    layout->addWidget(stinger_group);

    auto *audio_group = new QGroupBox(QStringLiteral("Slow-Motion Audio & Replay BGM"), page);
    auto *audio_form = new QFormLayout(audio_group);

    mute_slowmo_check_ = new QCheckBox(QStringLiteral("Auto-mute camera audio during slow-motion / reverse"), audio_group);
    audio_form->addRow(mute_slowmo_check_);

    mute_threshold_spin_ = new QDoubleSpinBox(audio_group);
    mute_threshold_spin_->setRange(0.10, 1.00);
    mute_threshold_spin_->setSingleStep(0.05);
    mute_threshold_spin_->setDecimals(2);
    mute_threshold_spin_->setSuffix(QStringLiteral(" x"));
    audio_form->addRow(QStringLiteral("Slow-Motion Mute Threshold (<):"), mute_threshold_spin_);

    bgm_toggle_check_ = new QCheckBox(QStringLiteral("Enable Replay BGM Track"), audio_group);
    audio_form->addRow(bgm_toggle_check_);

    bgm_gain_spin_ = new QDoubleSpinBox(audio_group);
    bgm_gain_spin_->setRange(0.0, 1.5);
    bgm_gain_spin_->setSingleStep(0.05);
    bgm_gain_spin_->setDecimals(2);
    audio_form->addRow(QStringLiteral("BGM Gain:"), bgm_gain_spin_);

    bgm_replaces_check_ = new QCheckBox(QStringLiteral("BGM replaces camera audio (uncheck to mix)"), audio_group);
    audio_form->addRow(bgm_replaces_check_);

    fade_ms_spin_ = new QDoubleSpinBox(audio_group);
    fade_ms_spin_->setRange(0.0, 500.0);
    fade_ms_spin_->setSingleStep(5.0);
    fade_ms_spin_->setSuffix(QStringLiteral(" ms"));
    audio_form->addRow(QStringLiteral("Audio Crossfade Ramp:"), fade_ms_spin_);

    layout->addWidget(audio_group);
    layout->addStretch();
    return page;
}

QWidget *SettingsDialog::build_network_api_tab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);

    auto *net_group = new QGroupBox(QStringLiteral("Embedded HTTP REST & WebSocket Control Server"), page);
    auto *form = new QFormLayout(net_group);

    listen_ip_edit_ = new QLineEdit(net_group);
    listen_ip_edit_->setPlaceholderText(QStringLiteral("127.0.0.1"));
    connect(listen_ip_edit_, &QLineEdit::textChanged, this, &SettingsDialog::on_network_field_changed);
    form->addRow(QStringLiteral("Listen IP Address:"), listen_ip_edit_);

    port_spin_ = new QSpinBox(net_group);
    port_spin_->setRange(1024, 65535);
    port_spin_->setValue(8990);
    form->addRow(QStringLiteral("HTTP / WS Port:"), port_spin_);

    lan_access_check_ = new QCheckBox(
        QStringLiteral("Allow LAN Access (bind 0.0.0.0 for tablets / remote operators — requires 4-6 digit PIN)"),
        net_group);
    connect(lan_access_check_, &QCheckBox::toggled, this, &SettingsDialog::on_lan_access_toggled);
    form->addRow(lan_access_check_);

    pin_code_edit_ = new QLineEdit(net_group);
    pin_code_edit_->setPlaceholderText(QStringLiteral("4 to 6 numeric digits (e.g. 2468)"));
    pin_code_edit_->setMaxLength(6);
    pin_code_edit_->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("^[0-9]{0,6}$")), pin_code_edit_));
    connect(pin_code_edit_, &QLineEdit::textChanged, this, &SettingsDialog::on_network_field_changed);
    form->addRow(QStringLiteral("Access PIN Code (4-6 digits):"), pin_code_edit_);

    pin_hint_label_ = new QLabel(net_group);
    pin_hint_label_->setWordWrap(true);
    form->addRow(QString{}, pin_hint_label_);

    auth_token_edit_ = new QLineEdit(net_group);
    auth_token_edit_->setPlaceholderText(QStringLiteral("Optional API Bearer Token"));
    form->addRow(QStringLiteral("Optional API Token:"), auth_token_edit_);

    ws_tick_hz_spin_ = new QSpinBox(net_group);
    ws_tick_hz_spin_->setRange(10, 30);
    ws_tick_hz_spin_->setValue(20);
    ws_tick_hz_spin_->setSuffix(QStringLiteral(" Hz"));
    form->addRow(QStringLiteral("WebSocket Telemetry Rate:"), ws_tick_hz_spin_);

    layout->addWidget(net_group);

    auto *osc_group = new QGroupBox(QStringLiteral("OSC & USB HID Shuttle Control"), page);
    auto *osc_form = new QFormLayout(osc_group);

    osc_enabled_check_ = new QCheckBox(
        QStringLiteral("Enable UDP OSC Listener (/replay/{A|B}/speed, jog, shuttle, /replay/mark/quick)"),
        osc_group);
    osc_form->addRow(osc_enabled_check_);

    osc_port_spin_ = new QSpinBox(osc_group);
    osc_port_spin_->setRange(1024, 65535);
    osc_port_spin_->setValue(18422);
    osc_form->addRow(QStringLiteral("OSC UDP Port:"), osc_port_spin_);

    coalesce_interval_spin_ = new QSpinBox(osc_group);
    coalesce_interval_spin_->setRange(5, 250);
    coalesce_interval_spin_->setValue(20);
    coalesce_interval_spin_->setSuffix(QStringLiteral(" ms"));
    osc_form->addRow(QStringLiteral("Jog / T-Bar Coalesce Window:"), coalesce_interval_spin_);

    hid_shuttle_check_ = new QCheckBox(
        QStringLiteral("Enable USB HID ShuttlePRO Bridge (Jog / Shuttle / Programmable Buttons)"),
        osc_group);
    osc_form->addRow(hid_shuttle_check_);

    layout->addWidget(osc_group);
    layout->addStretch();
    return page;
}

void SettingsDialog::set_available_options(const SettingsDialogOptions &options) {
    options_ = options;
    for (auto &row : camera_rows_) {
        populate_editable_combo(row.source_combo, options_.available_video_sources, row.source_combo->currentText());
    }
    populate_editable_combo(audio_source_combo_, options_.available_audio_sources, audio_source_combo_->currentText());
    populate_editable_combo(intro_stinger_combo_, options_.available_transitions, intro_stinger_combo_->currentText());
    populate_editable_combo(outro_stinger_combo_, options_.available_transitions, outro_stinger_combo_->currentText());
    populate_editable_combo(replay_scene_combo_, options_.available_scenes, replay_scene_combo_->currentText());
    populate_editable_combo(live_scene_combo_, options_.available_scenes, live_scene_combo_->currentText());
}

void SettingsDialog::load_settings(const PluginSettings &settings) {
    // Tab 1: Cameras & Audio Lock
    for (uint32_t i = 0; i < kMaxCameraCount; ++i) {
        const uint32_t cam_id = i + 1;
        CameraBindingConfig cfg{};
        cfg.camera_id = cam_id;
        cfg.enabled = false;
        for (const auto &c : settings.cameras) {
            if (c.camera_id == cam_id) {
                cfg = c;
                break;
            }
        }
        camera_rows_[i].enabled_check->setChecked(cfg.enabled);
        camera_rows_[i].source_combo->setEditText(QString::fromStdString(cfg.obs_source_name));
        camera_rows_[i].sync_offset_spin->setValue(MasterClock::clamp_sync_offset_ms(cfg.sync_offset_ms));
    }

    audio_source_combo_->setEditText(QString::fromStdString(settings.audio_source_name));
    audio_mode_combo_->setCurrentIndex(settings.audio.mode == AudioMode::LockedCam ? 1 : 0);
    const int lock_idx = audio_lock_cam_combo_->findData(static_cast<int>(settings.audio.locked_camera_id));
    audio_lock_cam_combo_->setCurrentIndex(lock_idx >= 0 ? lock_idx : 0);

    // Tab 2: Encoding & Storage
    const bool is_custom = (settings.encoder.mode == EncoderProfileMode::CustomHardware);
    mode_a_radio_->setChecked(!is_custom);
    mode_b_radio_->setChecked(is_custom);

    smart_gop_check_->setChecked(settings.encoder.inherit_options.smart_gop_protection);
    select_gop_combo(protected_gop_combo_, settings.encoder.inherit_options.protected_gop_frames);

    const auto &co = settings.encoder.custom_options;
    const int backend_idx = backend_combo_->findData(static_cast<int>(co.backend));
    backend_combo_->setCurrentIndex(backend_idx >= 0 ? backend_idx : 0);
    codec_combo_->setCurrentIndex(co.codec == VideoCodec::Hevc ? 1 : 0);
    select_gop_combo(custom_gop_combo_, co.gop_frames);
    max_b_frames_spin_->setValue(static_cast<int>(co.max_b_frames));
    const int rc_idx = rate_control_combo_->findData(static_cast<int>(co.rate_control));
    rate_control_combo_->setCurrentIndex(rc_idx >= 0 ? rc_idx : 0);
    bitrate_kbps_spin_->setValue(static_cast<int>(co.bitrate_kbps));
    qp_level_spin_->setValue(static_cast<int>(co.qp_or_icq_level));
    gpu_index_spin_->setValue(static_cast<int>(co.gpu_index));
    override_width_spin_->setValue(static_cast<int>(co.override_width));
    override_height_spin_->setValue(static_cast<int>(co.override_height));

    buffer_dir_edit_->setText(QString::fromStdString(settings.storage.buffer_directory));
    const int cont_idx = container_combo_->findData(static_cast<int>(settings.storage.container));
    container_combo_->setCurrentIndex(cont_idx >= 0 ? cont_idx : 0);
    ring_minutes_spin_->setValue(static_cast<int>(settings.storage.max_ring_minutes));
    disk_reserve_spin_->setValue(settings.storage.disk_reserve_threshold_gb);

    // Tab 3: Transitions & Audio
    stinger_enabled_check_->setChecked(settings.stinger.enabled);
    intro_stinger_combo_->setEditText(QString::fromStdString(settings.stinger.intro_stinger_name));
    replay_scene_combo_->setEditText(QString::fromStdString(settings.stinger.replay_scene_name));
    cut_point_spin_->setValue(static_cast<int>(settings.stinger.cut_point_ms));
    outro_stinger_combo_->setEditText(QString::fromStdString(settings.stinger.outro_stinger_name));
    outro_lead_spin_->setValue(static_cast<int>(settings.stinger.outro_lead_ms));
    auto_return_live_check_->setChecked(settings.stinger.auto_return_to_live);
    live_scene_combo_->setEditText(QString::fromStdString(settings.stinger.target_live_scene_name));

    mute_slowmo_check_->setChecked(settings.audio.mute_below_speed);
    mute_threshold_spin_->setValue(settings.audio.mute_speed_threshold);
    bgm_toggle_check_->setChecked(settings.audio.bgm_toggle);
    bgm_gain_spin_->setValue(static_cast<double>(settings.audio.bgm_gain));
    bgm_replaces_check_->setChecked(settings.audio.bgm_replaces_cam_audio);
    fade_ms_spin_->setValue(settings.audio.fade_duration_ms);

    // Tab 4: Network & API + OSC/HID
    listen_ip_edit_->setText(QString::fromStdString(settings.network.listen_address));
    port_spin_->setValue(static_cast<int>(settings.network.port));
    lan_access_check_->setChecked(settings.network.allow_lan_access);
    pin_code_edit_->setText(QString::fromStdString(settings.network.pin_code));
    auth_token_edit_->setText(QString::fromStdString(settings.network.auth_token));
    ws_tick_hz_spin_->setValue(static_cast<int>(std::clamp(settings.network.ws_tick_hz, 10u, 30u)));

    osc_enabled_check_->setChecked(settings.osc_hid.osc_enabled);
    osc_port_spin_->setValue(static_cast<int>(std::clamp<uint16_t>(settings.osc_hid.osc_port, 1024u, 65535u)));
    coalesce_interval_spin_->setValue(static_cast<int>(std::clamp(settings.osc_hid.coalesce_interval_ms, 5u, 250u)));
    hid_shuttle_check_->setChecked(settings.osc_hid.hid_shuttle_enabled);

    on_encoder_mode_changed();
    update_network_validation_banner();
}

PluginSettings SettingsDialog::collect_settings() const {
    PluginSettings s = PluginSettings::make_default();
    s.cameras.clear();

    for (uint32_t i = 0; i < kMaxCameraCount; ++i) {
        CameraBindingConfig cam{};
        cam.camera_id = i + 1;
        cam.camera_name = std::format("CAM{}", cam.camera_id);
        cam.enabled = camera_rows_[i].enabled_check->isChecked();
        cam.obs_source_name = camera_rows_[i].source_combo->currentText().trimmed().toStdString();
        cam.sync_offset_ms = MasterClock::clamp_sync_offset_ms(camera_rows_[i].sync_offset_spin->value());
        cam.cfr_pacer_enabled = true;
        cam.gpu_index = static_cast<uint32_t>(gpu_index_spin_->value());
        cam.override_width = static_cast<uint32_t>(override_width_spin_->value());
        cam.override_height = static_cast<uint32_t>(override_height_spin_->value());
        s.cameras.push_back(std::move(cam));
    }

    s.audio_source_name = audio_source_combo_->currentText().trimmed().toStdString();
    s.audio.mode = static_cast<AudioMode>(audio_mode_combo_->currentData().toInt());
    s.audio.locked_camera_id = static_cast<uint32_t>(audio_lock_cam_combo_->currentData().toInt());
    s.audio.mute_below_speed = mute_slowmo_check_->isChecked();
    s.audio.mute_speed_threshold = mute_threshold_spin_->value();
    s.audio.bgm_toggle = bgm_toggle_check_->isChecked();
    s.audio.bgm_gain = static_cast<float>(bgm_gain_spin_->value());
    s.audio.bgm_replaces_cam_audio = bgm_replaces_check_->isChecked();
    s.audio.fade_duration_ms = fade_ms_spin_->value();

    s.encoder.mode = mode_b_radio_->isChecked() ? EncoderProfileMode::CustomHardware
                                                : EncoderProfileMode::InheritObsRecording;
    s.encoder.inherit_options.smart_gop_protection = smart_gop_check_->isChecked();
    s.encoder.inherit_options.protected_gop_frames = static_cast<uint32_t>(protected_gop_combo_->currentData().toInt());

    s.encoder.custom_options.backend = static_cast<HardwareEncoderBackend>(backend_combo_->currentData().toInt());
    s.encoder.custom_options.codec = static_cast<VideoCodec>(codec_combo_->currentData().toInt());
    s.encoder.custom_options.gop_frames = static_cast<uint32_t>(custom_gop_combo_->currentData().toInt());
    s.encoder.custom_options.max_b_frames = static_cast<uint32_t>(max_b_frames_spin_->value());
    s.encoder.custom_options.rate_control = static_cast<RateControlMode>(rate_control_combo_->currentData().toInt());
    s.encoder.custom_options.bitrate_kbps = static_cast<uint32_t>(bitrate_kbps_spin_->value());
    s.encoder.custom_options.qp_or_icq_level = static_cast<uint32_t>(qp_level_spin_->value());
    s.encoder.custom_options.gpu_index = static_cast<uint32_t>(gpu_index_spin_->value());
    s.encoder.custom_options.override_width = static_cast<uint32_t>(override_width_spin_->value());
    s.encoder.custom_options.override_height = static_cast<uint32_t>(override_height_spin_->value());

    s.storage.buffer_directory = buffer_dir_edit_->text().trimmed().toStdString();
    s.storage.container = static_cast<ChunkContainerFormat>(container_combo_->currentData().toInt());
    s.storage.max_ring_minutes = static_cast<uint32_t>(ring_minutes_spin_->value());
    s.storage.disk_reserve_threshold_gb = disk_reserve_spin_->value();

    s.stinger.enabled = stinger_enabled_check_->isChecked();
    s.stinger.intro_stinger_name = intro_stinger_combo_->currentText().trimmed().toStdString();
    s.stinger.replay_scene_name = replay_scene_combo_->currentText().trimmed().toStdString();
    s.stinger.cut_point_ms = cut_point_spin_->value();
    s.stinger.outro_stinger_name = outro_stinger_combo_->currentText().trimmed().toStdString();
    s.stinger.outro_lead_ms = outro_lead_spin_->value();
    s.stinger.auto_return_to_live = auto_return_live_check_->isChecked();
    s.stinger.target_live_scene_name = live_scene_combo_->currentText().trimmed().toStdString();

    s.network.listen_address = listen_ip_edit_->text().trimmed().toStdString();
    if (s.network.listen_address.empty()) {
        s.network.listen_address = "127.0.0.1";
    }
    s.network.port = static_cast<uint16_t>(port_spin_->value());
    s.network.allow_lan_access = lan_access_check_->isChecked();
    s.network.pin_code = pin_code_edit_->text().trimmed().toStdString();
    s.network.auth_token = auth_token_edit_->text().trimmed().toStdString();
    s.network.ws_tick_hz = static_cast<uint32_t>(ws_tick_hz_spin_->value());

    s.osc_hid.osc_enabled = osc_enabled_check_->isChecked();
    s.osc_hid.osc_port = static_cast<uint16_t>(osc_port_spin_->value());
    s.osc_hid.coalesce_interval_ms = static_cast<uint32_t>(coalesce_interval_spin_->value());
    s.osc_hid.hid_shuttle_enabled = hid_shuttle_check_->isChecked();

    return s;
}

bool SettingsDialog::validate_settings(QString *error_out) const {
    const PluginSettings s = collect_settings();
    std::string err;
    if (!s.network.validate(&err)) {
        if (error_out != nullptr) {
            *error_out = QString::fromStdString(err);
        }
        return false;
    }
    if (!s.osc_hid.validate(&err)) {
        if (error_out != nullptr) {
            *error_out = QString::fromStdString(err);
        }
        return false;
    }
    return true;
}

bool SettingsDialog::apply_settings() {
    QString err;
    if (!validate_settings(&err)) {
        validation_banner_->setText(err);
        validation_banner_->setVisible(true);
        tabs_->setCurrentIndex(3); // Switch to Network & API tab where PIN is needed
        return false;
    }
    validation_banner_->clear();
    validation_banner_->setVisible(false);
    emit settingsApplied(collect_settings());
    return true;
}

int SettingsDialog::tab_count() const {
    return tabs_ ? tabs_->count() : 0;
}

QString SettingsDialog::validation_error_text() const {
    return validation_banner_ ? validation_banner_->text() : QString{};
}

void SettingsDialog::set_lan_access_enabled(bool enabled) {
    lan_access_check_->setChecked(enabled);
}

void SettingsDialog::set_pin_code(const QString &pin) {
    pin_code_edit_->setText(pin);
}

void SettingsDialog::set_listen_port(uint16_t port) {
    port_spin_->setValue(static_cast<int>(port));
}

void SettingsDialog::set_osc_enabled(bool enabled) {
    osc_enabled_check_->setChecked(enabled);
}

void SettingsDialog::set_osc_port(uint16_t port) {
    osc_port_spin_->setValue(static_cast<int>(port));
}

void SettingsDialog::set_camera_sync_offset(uint32_t camera_id, int32_t offset_ms) {
    if (camera_id >= kMinCameraCount && camera_id <= kMaxCameraCount) {
        camera_rows_[camera_id - 1].sync_offset_spin->setValue(MasterClock::clamp_sync_offset_ms(offset_ms));
    }
}

void SettingsDialog::set_encoder_mode(EncoderProfileMode mode) {
    if (mode == EncoderProfileMode::CustomHardware) {
        mode_b_radio_->setChecked(true);
    } else {
        mode_a_radio_->setChecked(true);
    }
}

void SettingsDialog::on_encoder_mode_changed() {
    const bool is_custom = mode_b_radio_->isChecked();
    mode_a_group_->setEnabled(!is_custom);
    mode_b_group_->setEnabled(is_custom);
}

void SettingsDialog::on_lan_access_toggled(bool checked) {
    if (checked && (listen_ip_edit_->text().trimmed().isEmpty() ||
                    listen_ip_edit_->text().trimmed() == QStringLiteral("127.0.0.1"))) {
        listen_ip_edit_->setText(QStringLiteral("0.0.0.0"));
    } else if (!checked && listen_ip_edit_->text().trimmed() == QStringLiteral("0.0.0.0")) {
        listen_ip_edit_->setText(QStringLiteral("127.0.0.1"));
    }
    update_network_validation_banner();
}

void SettingsDialog::on_network_field_changed() {
    update_network_validation_banner();
}

void SettingsDialog::update_network_validation_banner() {
    const PluginSettings s = collect_settings();
    if (s.network.requires_auth()) {
        if (NetworkApiSettings::is_valid_pin(s.network.pin_code)) {
            pin_hint_label_->setText(QStringLiteral("PIN OK — LAN clients must authenticate with this PIN."));
            pin_hint_label_->setStyleSheet(QStringLiteral("color: #4ade80;"));
            validation_banner_->clear();
            validation_banner_->setVisible(false);
        } else {
            pin_hint_label_->setText(
                QStringLiteral("Required: enter a 4 to 6 digit numeric PIN before enabling LAN access."));
            pin_hint_label_->setStyleSheet(QStringLiteral("color: #f87171; font-weight: bold;"));
        }
    } else {
        pin_hint_label_->setText(QStringLiteral("Localhost only (127.0.0.1) — PIN optional."));
        pin_hint_label_->setStyleSheet(QStringLiteral("color: #94a3b8;"));
        validation_banner_->clear();
        validation_banner_->setVisible(false);
    }
}

void SettingsDialog::on_browse_buffer_dir() {
    const QString chosen = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Select Replay Ring Buffer Directory"), buffer_dir_edit_->text());
    if (!chosen.isEmpty()) {
        buffer_dir_edit_->setText(chosen);
    }
}

void SettingsDialog::on_apply_clicked() {
    (void)apply_settings();
}

void SettingsDialog::on_ok_clicked() {
    if (apply_settings()) {
        accept();
    }
}

} // namespace obs_pro_replay
