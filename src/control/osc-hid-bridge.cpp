#include "control/osc-hid-bridge.hpp"

#include <QHostAddress>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>

namespace obs_pro_replay {

namespace {

size_t pad4(size_t n) noexcept {
    return (n + 3u) & ~size_t{3u};
}

uint32_t read_be32(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t read_be64(const uint8_t *p) noexcept {
    return (static_cast<uint64_t>(read_be32(p)) << 32) |
           static_cast<uint64_t>(read_be32(p + 4));
}

void append_be32(QByteArray &out, uint32_t v) {
    out.append(static_cast<char>((v >> 24) & 0xFFu));
    out.append(static_cast<char>((v >> 16) & 0xFFu));
    out.append(static_cast<char>((v >> 8) & 0xFFu));
    out.append(static_cast<char>(v & 0xFFu));
}

void append_be64(QByteArray &out, uint64_t v) {
    append_be32(out, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
    append_be32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

void append_osc_string(QByteArray &out, const std::string &s) {
    out.append(s.data(), static_cast<qsizetype>(s.size()));
    out.append('\0');
    while ((out.size() % 4) != 0) {
        out.append('\0');
    }
}

bool read_osc_string(const char *data, size_t size, size_t &offset, std::string &out_str) {
    if (offset >= size) {
        return false;
    }
    const void *nul_ptr = std::memchr(data + offset, '\0', size - offset);
    if (nul_ptr == nullptr) {
        return false;
    }
    const size_t nul_pos = static_cast<size_t>(static_cast<const char *>(nul_ptr) - data);
    out_str.assign(data + offset, nul_pos - offset);
    const size_t next_offset = pad4(nul_pos + 1u);
    if (next_offset > size) {
        return false;
    }
    offset = next_offset;
    return true;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out(sv);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

uint32_t channel_index(ReplayChannel ch) noexcept {
    return ch == ReplayChannel::B ? 1u : 0u;
}

const char *channel_letter(ReplayChannel ch) noexcept {
    return ch == ReplayChannel::B ? "B" : "A";
}

} // namespace

HidShuttleProfile HidShuttleProfile::make_shuttle_pro_v2_default() {
    HidShuttleProfile p{};
    p.button_bindings = {
        {0, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::MarkIn}},
        {1, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::MarkOut}},
        {2, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::QuickMark5s}},
        {3, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::QuickMark10s}},
        {4, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::Rollback5s}},
        {5, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::PlayPauseA}},
        {6, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::ToggleABLink}},
        {7, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::Speed50}},
        {8, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::Speed100}},
        {9, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::SwitchAngleA1}},
        {10, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::SwitchAngleA2}},
        {11, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::SwitchAngleA3}},
        {12, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::SwitchAngleA4}},
        {13, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::PlayLastEvent}},
        {14, HidButtonBinding{.kind = HidButtonActionKind::TriggerHotkey, .hotkey = HotkeyId::JumpToLive}},
    };
    return p;
}

double HidShuttleProfile::rate_for_detent(int8_t detent) const noexcept {
    const int clamped = std::clamp<int>(static_cast<int>(detent), -7, 7);
    return detent_rates[static_cast<size_t>(clamped + 7)];
}

OscHidBridge::OscHidBridge(QObject *parent)
    : QObject(parent)
    , udp_socket_(this)
    , coalesce_timer_(this) {
    hid_last_button_press_ms_.fill(-1'000'000LL);
    connect(&udp_socket_, &QUdpSocket::readyRead, this, &OscHidBridge::on_udp_ready_read);
    connect(&coalesce_timer_, &QTimer::timeout, this, &OscHidBridge::on_coalesce_timer);
}

OscHidBridge::~OscHidBridge() {
    stop();
}

void OscHidBridge::set_engine(ReplayEngine *engine) {
    engine_ = engine;
}

void OscHidBridge::set_hotkey_controller(ObsHotkeysAndVendor *controller) {
    hotkey_controller_ = controller;
}

void OscHidBridge::set_hid_profile(HidShuttleProfile profile) {
    hid_profile_ = std::move(profile);
}

void OscHidBridge::set_hid_active_channel(ReplayChannel channel) {
    hid_active_channel_ = channel;
}

bool OscHidBridge::start(const OscHidSettings &settings, QString *error_out) {
    stop();

    settings_ = settings;
    settings_.coalesce_interval_ms = std::clamp(settings_.coalesce_interval_ms, 5u, 250u);

    if (settings_.osc_enabled) {
        QHostAddress bind_addr = QHostAddress::AnyIPv4;
        const QString addr_str = QString::fromStdString(settings_.osc_listen_address).trimmed();
        if (!addr_str.isEmpty() && addr_str != QStringLiteral("0.0.0.0")) {
            if (addr_str == QStringLiteral("127.0.0.1") || addr_str == QStringLiteral("localhost")) {
                bind_addr = QHostAddress::LocalHost;
            } else if (!bind_addr.setAddress(addr_str)) {
                if (error_out != nullptr) {
                    *error_out = QStringLiteral("Invalid OSC listen address: %1").arg(addr_str);
                }
                return false;
            }
        }

        if (!udp_socket_.bind(bind_addr, settings_.osc_port, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
            if (error_out != nullptr) {
                *error_out = udp_socket_.errorString();
            }
            return false;
        }
    }

    coalesce_timer_.start(static_cast<int>(settings_.coalesce_interval_ms));
    return true;
}

void OscHidBridge::stop() {
    coalesce_timer_.stop();
    if (udp_socket_.state() != QAbstractSocket::UnconnectedState) {
        udp_socket_.close();
    }
}

bool OscHidBridge::is_osc_listening() const noexcept {
    return udp_socket_.state() == QAbstractSocket::BoundState;
}

uint16_t OscHidBridge::bound_osc_port() const noexcept {
    return is_osc_listening() ? udp_socket_.localPort() : 0;
}

void OscHidBridge::on_udp_ready_read() {
    while (udp_socket_.hasPendingDatagrams()) {
        const qint64 sz = udp_socket_.pendingDatagramSize();
        if (sz <= 0) {
            QByteArray discard;
            udp_socket_.readDatagram(discard.data(), 0);
            continue;
        }
        QByteArray datagram(static_cast<qsizetype>(sz), Qt::Uninitialized);
        const qint64 read_len = udp_socket_.readDatagram(datagram.data(), datagram.size());
        if (read_len > 0) {
            datagram.resize(static_cast<qsizetype>(read_len));
            (void)process_osc_datagram(datagram);
        }
    }
}

void OscHidBridge::on_coalesce_timer() {
    (void)flush_coalesced();
}

bool OscHidBridge::process_osc_datagram(const QByteArray &datagram) {
    ++stats_.osc_packets_received;
    std::vector<OscMessage> messages;
    if (!parse_osc_packet(datagram, messages) || messages.empty()) {
        ++stats_.osc_parse_errors;
        return false;
    }

    bool any_handled = false;
    for (const auto &msg : messages) {
        ++stats_.osc_messages_parsed;
        if (handle_osc_message(msg)) {
            any_handled = true;
        }
    }
    return any_handled;
}

bool OscHidBridge::handle_osc_message(const OscMessage &msg) {
    const std::string addr = to_lower_ascii(msg.address);
    emit oscMessageReceived(QString::fromStdString(msg.address));

    // /replay/mark/quick [int seconds]
    if (addr == "/replay/mark/quick") {
        double seconds = 10.0;
        if (!msg.args.empty()) {
            if (const auto d = osc_arg_as_double(msg.args[0]); d.has_value() && *d > 0.0) {
                seconds = *d;
            }
        }
        dispatch_to_engine(CommandType::QuickMark, QuickMarkPayload{.duration_sec = seconds});
        ++stats_.immediate_commands_dispatched;
        return true;
    }

    if (addr == "/replay/mark/in") {
        dispatch_to_engine(CommandType::MarkIn, MarkInPayload{});
        ++stats_.immediate_commands_dispatched;
        return true;
    }

    if (addr == "/replay/mark/out") {
        dispatch_to_engine(CommandType::MarkOut, MarkOutPayload{});
        ++stats_.immediate_commands_dispatched;
        return true;
    }

    // Channel-scoped routes: /replay/{a|b}/{speed|jog|shuttle|angle|play|pause}
    constexpr std::string_view kPrefix = "/replay/";
    if (addr.rfind(kPrefix, 0) != 0) {
        return false;
    }

    const std::string_view rest = std::string_view(addr).substr(kPrefix.size());
    const size_t slash = rest.find('/');
    if (slash == std::string_view::npos) {
        return false;
    }

    const std::string_view ch_part = rest.substr(0, slash);
    const std::string_view action_part = rest.substr(slash + 1);
    if (ch_part != "a" && ch_part != "b") {
        return false;
    }
    const ReplayChannel ch = (ch_part == "b") ? ReplayChannel::B : ReplayChannel::A;

    if (action_part == "speed") {
        if (msg.args.empty()) {
            return false;
        }
        const auto val = osc_arg_as_double(msg.args[0]);
        if (!val.has_value() || !std::isfinite(*val)) {
            return false;
        }
        enqueue_speed(ch, std::clamp(*val, 0.0, 1.0));
        return true;
    }

    if (action_part == "jog") {
        int64_t delta = 1;
        if (!msg.args.empty()) {
            const auto iv = osc_arg_as_int(msg.args[0]);
            if (!iv.has_value()) {
                return false;
            }
            delta = *iv;
        }
        enqueue_jog(ch, delta);
        return true;
    }

    if (action_part == "shuttle") {
        if (msg.args.empty()) {
            return false;
        }
        const auto val = osc_arg_as_double(msg.args[0]);
        if (!val.has_value() || !std::isfinite(*val)) {
            return false;
        }
        enqueue_shuttle(ch, std::clamp(*val, -4.0, 4.0));
        return true;
    }

    if (action_part == "angle") {
        if (msg.args.empty()) {
            return false;
        }
        const auto iv = osc_arg_as_int(msg.args[0]);
        if (!iv.has_value() || *iv < static_cast<int64_t>(kMinCameraCount) ||
            *iv > static_cast<int64_t>(kMaxCameraCount)) {
            return false;
        }
        dispatch_to_engine(
            CommandType::SwitchAngle,
            SwitchAnglePayload{
                .channel_index = channel_index(ch),
                .camera_id = static_cast<uint32_t>(*iv),
            });
        ++stats_.immediate_commands_dispatched;
        return true;
    }

    if (action_part == "play") {
        dispatch_to_engine(CommandType::Play, ChannelPayload{.channel_index = channel_index(ch)});
        ++stats_.immediate_commands_dispatched;
        return true;
    }

    if (action_part == "pause") {
        dispatch_to_engine(CommandType::Pause, ChannelPayload{.channel_index = channel_index(ch)});
        ++stats_.immediate_commands_dispatched;
        return true;
    }

    return false;
}

void OscHidBridge::enqueue_jog(ReplayChannel ch, int64_t delta) {
    ++stats_.jog_inputs_received;
    auto &slot = pending_[channel_index(ch)];
    slot.jog_delta += delta;
    slot.has_jog = true;
}

void OscHidBridge::enqueue_speed(ReplayChannel ch, double speed) {
    ++stats_.speed_inputs_received;
    pending_[channel_index(ch)].speed = std::clamp(speed, 0.0, 1.0);
}

void OscHidBridge::enqueue_shuttle(ReplayChannel ch, double rate) {
    ++stats_.shuttle_inputs_received;
    pending_[channel_index(ch)].shuttle_rate = std::clamp(rate, -4.0, 4.0);
}

size_t OscHidBridge::flush_coalesced() {
    size_t dispatched = 0;

    for (size_t idx = 0; idx < pending_.size(); ++idx) {
        const ReplayChannel ch = (idx == 1) ? ReplayChannel::B : ReplayChannel::A;
        PendingChannelCoalesce slot = pending_[idx];
        pending_[idx] = PendingChannelCoalesce{};

        // 1. Coalesced Jog wheel net frame delta (skip if pulses cancelled to 0).
        if (slot.has_jog && slot.jog_delta != 0) {
            dispatch_to_engine(
                CommandType::FrameStep,
                FrameStepPayload{
                    .delta = slot.jog_delta,
                    .channel_index = static_cast<uint32_t>(idx),
                });
            ++stats_.jog_commands_dispatched;
            ++dispatched;
        }

        // 2. Coalesced T-Bar / Speed axis (latest value wins).
        if (slot.speed.has_value()) {
            const double sp = *slot.speed;
            if (sp <= 0.001) {
                dispatch_to_engine(
                    CommandType::Pause,
                    ChannelPayload{.channel_index = static_cast<uint32_t>(idx)});
            } else {
                dispatch_to_engine(
                    CommandType::SetSpeed,
                    SetSpeedPayload{
                        .speed = sp,
                        .channel_index = static_cast<uint32_t>(idx),
                    });
            }
            ++stats_.speed_commands_dispatched;
            ++dispatched;
        }

        // 3. Coalesced Shuttle ring axis (latest rate wins).
        if (slot.shuttle_rate.has_value()) {
            const nlohmann::json j = {
                {"channel", channel_letter(ch)},
                {"rate", *slot.shuttle_rate},
            };
            dispatch_to_engine(
                CommandType::Custom,
                CustomPayload{.action = "shuttle", .data = j.dump()});
            ++stats_.shuttle_commands_dispatched;
            ++dispatched;
        }
    }

    if (dispatched > 0) {
        emit coalescedFlushCompleted(static_cast<int>(dispatched));
    }
    return dispatched;
}

void OscHidBridge::dispatch_to_engine(CommandType type, CommandPayload payload) {
    if (engine_ == nullptr) {
        return;
    }
    if (engine_->is_bus_running()) {
        (void)engine_->enqueue(type, std::move(payload));
    } else {
        auto fut = engine_->dispatch(type, std::move(payload));
        engine_->process_pending();
        (void)fut.get();
    }
}

bool OscHidBridge::feed_raw_shuttle_pro_report(
    const uint8_t *data,
    size_t size,
    std::optional<int64_t> now_ms) {
    const auto parsed = parse_shuttle_pro_v2_report(data, size);
    if (!parsed.has_value()) {
        return false;
    }
    return feed_hid_report(*parsed, now_ms);
}

bool OscHidBridge::feed_hid_report(const HidShuttleReport &report, std::optional<int64_t> now_ms) {
    if (!settings_.hid_shuttle_enabled) {
        return false;
    }

    ++stats_.hid_reports_processed;
    const int64_t ts_ms = now_ms.value_or(current_steady_ms());

    if (!hid_initialized_) {
        hid_initialized_ = true;
        hid_last_jog_counter_ = report.jog_counter;
        hid_last_shuttle_detent_ = report.shuttle_detent;
        hid_last_buttons_mask_ = report.buttons_mask;
        // If initial report already has a non-zero shuttle detent, apply it.
        if (report.shuttle_detent != 0) {
            enqueue_shuttle(hid_active_channel_, hid_profile_.rate_for_detent(report.shuttle_detent));
        }
        return true;
    }

    // 1. Wrapping 8-bit Jog wheel encoder delta -> coalescer
    const int32_t jog_delta = compute_wrapping_jog_delta(hid_last_jog_counter_, report.jog_counter);
    hid_last_jog_counter_ = report.jog_counter;
    if (jog_delta != 0) {
        enqueue_jog(hid_active_channel_, static_cast<int64_t>(jog_delta));
    }

    // 2. Shuttle ring detent change -> coalescer
    if (report.shuttle_detent != hid_last_shuttle_detent_) {
        hid_last_shuttle_detent_ = report.shuttle_detent;
        const double mapped_rate = hid_profile_.rate_for_detent(report.shuttle_detent);
        enqueue_shuttle(hid_active_channel_, mapped_rate);
    }

    // 3. Rising-edge debounced programmable button triggers
    const uint16_t newly_pressed = static_cast<uint16_t>(report.buttons_mask & static_cast<uint16_t>(~hid_last_buttons_mask_));
    hid_last_buttons_mask_ = report.buttons_mask;

    for (uint8_t btn = 0; btn < 16; ++btn) {
        if ((newly_pressed & static_cast<uint16_t>(1u << btn)) == 0u) {
            continue;
        }
        if ((ts_ms - hid_last_button_press_ms_[btn]) < hid_profile_.button_debounce_ms) {
            continue;
        }
        hid_last_button_press_ms_[btn] = ts_ms;

        const auto it = hid_profile_.button_bindings.find(btn);
        if (it == hid_profile_.button_bindings.end()) {
            continue;
        }
        const HidButtonBinding &binding = it->second;
        if (binding.kind == HidButtonActionKind::ToggleActiveChannel) {
            hid_active_channel_ = (hid_active_channel_ == ReplayChannel::A) ? ReplayChannel::B : ReplayChannel::A;
            ++stats_.hid_button_triggers;
        } else if (binding.kind == HidButtonActionKind::TriggerHotkey) {
            if (hotkey_controller_ != nullptr) {
                (void)hotkey_controller_->trigger_hotkey(binding.hotkey);
            }
            ++stats_.hid_button_triggers;
            ++stats_.immediate_commands_dispatched;
        }
    }

    return true;
}

std::optional<HidShuttleReport> OscHidBridge::parse_shuttle_pro_v2_report(const uint8_t *data, size_t size) {
    if (data == nullptr || size < 5) {
        return std::nullopt;
    }
    const int8_t detent = static_cast<int8_t>(data[0]);
    if (detent < -7 || detent > 7) {
        return std::nullopt;
    }
    HidShuttleReport r{};
    r.shuttle_detent = detent;
    r.jog_counter = data[1];
    r.buttons_mask = static_cast<uint16_t>(static_cast<uint16_t>(data[3]) | (static_cast<uint16_t>(data[4]) << 8));
    return r;
}

int32_t OscHidBridge::compute_wrapping_jog_delta(uint8_t previous_counter, uint8_t current_counter) noexcept {
    // Unsigned 8-bit subtraction converted to signed int8_t handles wraparound seamlessly:
    // 0 - 255 = 1 -> +1; 255 - 0 = 255 -> -1.
    const uint8_t diff = static_cast<uint8_t>(current_counter - previous_counter);
    return static_cast<int32_t>(static_cast<int8_t>(diff));
}

bool OscHidBridge::parse_osc_packet(const QByteArray &packet, std::vector<OscMessage> &out_messages) {
    if (packet.isEmpty()) {
        return false;
    }

    const char *data = packet.constData();
    const size_t size = static_cast<size_t>(packet.size());

    // Handle OSC Bundle ("#bundle\0" + 8-byte timetag + repeated [4-byte size + element])
    if (size >= 16 && std::memcmp(data, "#bundle\0", 8) == 0) {
        size_t offset = 16; // skip "#bundle\0" (8) + timetag (8)
        bool any_ok = false;
        while (offset + 4 <= size) {
            const uint32_t elem_size = read_be32(reinterpret_cast<const uint8_t *>(data + offset));
            offset += 4;
            if (elem_size == 0 || offset + elem_size > size) {
                return false;
            }
            const QByteArray sub(data + offset, static_cast<qsizetype>(elem_size));
            if (!parse_osc_packet(sub, out_messages)) {
                return false;
            }
            any_ok = true;
            offset += elem_size;
        }
        return any_ok;
    }

    OscMessage msg{};
    if (!parse_osc_message_bytes(data, size, msg)) {
        return false;
    }
    out_messages.push_back(std::move(msg));
    return true;
}

bool OscHidBridge::parse_osc_message_bytes(const char *data, size_t size, OscMessage &out_msg) {
    if (data == nullptr || size < 4 || data[0] != '/') {
        return false;
    }

    size_t offset = 0;
    if (!read_osc_string(data, size, offset, out_msg.address)) {
        return false;
    }
    if (out_msg.address.empty() || out_msg.address[0] != '/') {
        return false;
    }

    // Type tag string is optional in OSC 1.0 when there are no arguments, but if present starts with ','.
    if (offset >= size) {
        return true;
    }

    std::string type_tags;
    if (!read_osc_string(data, size, offset, type_tags)) {
        return false;
    }
    if (type_tags.empty() || type_tags[0] != ',') {
        return false;
    }

    const auto *ubytes = reinterpret_cast<const uint8_t *>(data);
    for (size_t i = 1; i < type_tags.size(); ++i) {
        const char tag = type_tags[i];
        switch (tag) {
        case 'i': {
            if (offset + 4 > size) {
                return false;
            }
            const uint32_t raw = read_be32(ubytes + offset);
            offset += 4;
            out_msg.args.emplace_back(std::bit_cast<int32_t>(raw));
            break;
        }
        case 'f': {
            if (offset + 4 > size) {
                return false;
            }
            const uint32_t raw = read_be32(ubytes + offset);
            offset += 4;
            out_msg.args.emplace_back(std::bit_cast<float>(raw));
            break;
        }
        case 'd': {
            if (offset + 8 > size) {
                return false;
            }
            const uint64_t raw = read_be64(ubytes + offset);
            offset += 8;
            out_msg.args.emplace_back(std::bit_cast<double>(raw));
            break;
        }
        case 's': {
            std::string s;
            if (!read_osc_string(data, size, offset, s)) {
                return false;
            }
            out_msg.args.emplace_back(std::move(s));
            break;
        }
        case 'T':
            out_msg.args.emplace_back(true);
            break;
        case 'F':
            out_msg.args.emplace_back(false);
            break;
        default:
            return false;
        }
    }

    return true;
}

QByteArray OscHidBridge::encode_osc_message(const std::string &address, const std::vector<OscArg> &args) {
    QByteArray out;
    append_osc_string(out, address);

    std::string tags = ",";
    for (const auto &arg : args) {
        if (std::holds_alternative<int32_t>(arg)) {
            tags.push_back('i');
        } else if (std::holds_alternative<float>(arg)) {
            tags.push_back('f');
        } else if (std::holds_alternative<double>(arg)) {
            tags.push_back('d');
        } else if (std::holds_alternative<std::string>(arg)) {
            tags.push_back('s');
        } else if (std::holds_alternative<bool>(arg)) {
            tags.push_back(std::get<bool>(arg) ? 'T' : 'F');
        }
    }
    append_osc_string(out, tags);

    for (const auto &arg : args) {
        if (const auto *iv = std::get_if<int32_t>(&arg)) {
            append_be32(out, std::bit_cast<uint32_t>(*iv));
        } else if (const auto *fv = std::get_if<float>(&arg)) {
            append_be32(out, std::bit_cast<uint32_t>(*fv));
        } else if (const auto *dv = std::get_if<double>(&arg)) {
            append_be64(out, std::bit_cast<uint64_t>(*dv));
        } else if (const auto *sv = std::get_if<std::string>(&arg)) {
            append_osc_string(out, *sv);
        }
    }
    return out;
}

QByteArray OscHidBridge::encode_osc_bundle(const std::vector<QByteArray> &elements, uint64_t timetag) {
    QByteArray out;
    out.append("#bundle\0", 8);
    append_be64(out, timetag);
    for (const auto &elem : elements) {
        append_be32(out, static_cast<uint32_t>(elem.size()));
        out.append(elem);
    }
    return out;
}

std::optional<double> OscHidBridge::osc_arg_as_double(const OscArg &arg) {
    if (const auto *fv = std::get_if<float>(&arg)) {
        return static_cast<double>(*fv);
    }
    if (const auto *dv = std::get_if<double>(&arg)) {
        return *dv;
    }
    if (const auto *iv = std::get_if<int32_t>(&arg)) {
        return static_cast<double>(*iv);
    }
    return std::nullopt;
}

std::optional<int64_t> OscHidBridge::osc_arg_as_int(const OscArg &arg) {
    if (const auto *iv = std::get_if<int32_t>(&arg)) {
        return static_cast<int64_t>(*iv);
    }
    if (const auto *fv = std::get_if<float>(&arg)) {
        return static_cast<int64_t>(std::llround(*fv));
    }
    if (const auto *dv = std::get_if<double>(&arg)) {
        return static_cast<int64_t>(std::llround(*dv));
    }
    return std::nullopt;
}

int64_t OscHidBridge::current_steady_ms() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

} // namespace obs_pro_replay
