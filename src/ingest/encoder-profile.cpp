#include "ingest/encoder-profile.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace obs_pro_replay {

namespace {

std::string trim(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string to_lower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

std::optional<uint32_t> parse_uint(std::string_view sv) {
    const std::string s = trim(sv);
    if (s.empty()) {
        return std::nullopt;
    }
    try {
        size_t idx = 0;
        const unsigned long v = std::stoul(s, &idx);
        if (idx != s.size()) {
            return std::nullopt;
        }
        return static_cast<uint32_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

bool is_stream_fallback_token(std::string_view token) {
    const std::string low = to_lower(trim(token));
    return low.empty() || low == "none" || low == "stream" || low == "use stream encoder";
}

uint32_t json_uint(const nlohmann::json &obj, const char *key, uint32_t fallback = 0) {
    if (obj.is_object() && obj.contains(key) && obj[key].is_number()) {
        const auto val = obj[key].get<int64_t>();
        return val >= 0 ? static_cast<uint32_t>(val) : fallback;
    }
    return fallback;
}

std::optional<uint32_t> json_opt_uint(const nlohmann::json &obj, const char *key) {
    if (obj.is_object() && obj.contains(key) && obj[key].is_number()) {
        const auto val = obj[key].get<int64_t>();
        if (val >= 0) {
            return static_cast<uint32_t>(val);
        }
    }
    return std::nullopt;
}

std::string json_string(const nlohmann::json &obj, const char *key, std::string fallback = {}) {
    if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
        return obj[key].get<std::string>();
    }
    return fallback;
}

} // namespace

const char *hardware_backend_name(HardwareEncoderBackend backend) noexcept {
    switch (backend) {
    case HardwareEncoderBackend::Nvenc:
        return "NVENC";
    case HardwareEncoderBackend::Amf:
        return "AMF";
    case HardwareEncoderBackend::Qsv:
        return "QSV";
    case HardwareEncoderBackend::X264:
        return "x264";
    }
    return "unknown";
}

const char *rate_control_name(RateControlMode rc) noexcept {
    switch (rc) {
    case RateControlMode::Cqp:
        return "CQP";
    case RateControlMode::Icq:
        return "ICQ";
    case RateControlMode::Cbr:
        return "CBR";
    case RateControlMode::Vbr:
        return "VBR";
    }
    return "CBR";
}

ObsProfileSnapshot ObsProfileSnapshot::parse_basic_ini(
    std::string_view ini_text,
    const nlohmann::json &record_encoder_json,
    const nlohmann::json &stream_encoder_json) {
    ObsProfileSnapshot snap{};
    snap.record_encoder_json = record_encoder_json.is_object() ? record_encoder_json : nlohmann::json::object();
    snap.stream_encoder_json = stream_encoder_json.is_object() ? stream_encoder_json : nlohmann::json::object();

    std::istringstream iss{std::string(ini_text)};
    std::string line;
    std::string current_section;
    while (std::getline(iss, line)) {
        std::string cleaned = trim(line);
        if (cleaned.empty() || cleaned[0] == ';' || cleaned[0] == '#') {
            continue;
        }
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            current_section = trim(cleaned.substr(1, cleaned.size() - 2));
            continue;
        }
        const size_t eq = cleaned.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = trim(cleaned.substr(0, eq));
        const std::string val = trim(cleaned.substr(eq + 1));
        if (!current_section.empty() && !key.empty()) {
            snap.ini_sections[current_section][key] = val;
        }
    }
    return snap;
}

std::optional<std::string> ObsProfileSnapshot::get_ini(
    std::string_view section,
    std::string_view key) const {
    const auto sec_it = ini_sections.find(std::string(section));
    if (sec_it == ini_sections.end()) {
        return std::nullopt;
    }
    const auto key_it = sec_it->second.find(std::string(key));
    if (key_it == sec_it->second.end()) {
        return std::nullopt;
    }
    return key_it->second;
}

bool EncoderProfileResolver::is_supported_custom_gop(uint32_t gop_frames) noexcept {
    return gop_frames == 1 || gop_frames == 10 || gop_frames == 15 || gop_frames == 30;
}

std::string EncoderProfileResolver::map_simple_encoder_id(std::string_view simple_name) {
    const std::string low = to_lower(trim(simple_name));
    if (low == "nvenc" || low == "nvenc_h264" || low == "jim_nvenc" || low == "obs_nvenc_h264_tex") {
        return "obs_nvenc_h264_tex";
    }
    if (low == "nvenc_hevc" || low == "jim_hevc_nvenc" || low == "obs_nvenc_hevc_tex") {
        return "obs_nvenc_hevc_tex";
    }
    if (low == "amd" || low == "amd_h264" || low == "h264_texture_amf" || low == "amd_amf_h264") {
        return "h264_texture_amf";
    }
    if (low == "amd_hevc" || low == "h265_texture_amf") {
        return "h265_texture_amf";
    }
    if (low == "qsv" || low == "qsv_h264" || low == "obs_qsv11" || low == "obs_qsv11_v2") {
        return "obs_qsv11_v2";
    }
    if (low == "qsv_hevc" || low == "obs_qsv11_hevc") {
        return "obs_qsv11_hevc";
    }
    if (low == "x264" || low == "x264_lowcpu" || low == "obs_x264") {
        return "obs_x264";
    }
    if (!low.empty()) {
        return std::string(trim(simple_name));
    }
    return "obs_x264";
}

std::string EncoderProfileResolver::map_custom_encoder_id(HardwareEncoderBackend backend, VideoCodec codec) {
    switch (backend) {
    case HardwareEncoderBackend::Nvenc:
        return codec == VideoCodec::Hevc ? "obs_nvenc_hevc_tex" : "obs_nvenc_h264_tex";
    case HardwareEncoderBackend::Amf:
        return codec == VideoCodec::Hevc ? "h265_texture_amf" : "h264_texture_amf";
    case HardwareEncoderBackend::Qsv:
        return codec == VideoCodec::Hevc ? "obs_qsv11_hevc" : "obs_qsv11_v2";
    case HardwareEncoderBackend::X264:
        return "obs_x264";
    }
    return "obs_x264";
}

ResolvedEncoderConfig EncoderProfileResolver::resolve(
    const EncoderProfileRequest &request,
    const ObsProfileSnapshot &obs_profile) {
    if (request.mode == EncoderProfileMode::CustomHardware) {
        return resolve_mode_b(request.custom_options);
    }
    return resolve_mode_a(obs_profile, request.inherit_options);
}

ResolvedEncoderConfig EncoderProfileResolver::resolve_mode_a(
    const ObsProfileSnapshot &obs_profile,
    const InheritObsOptions &options) {
    ResolvedEncoderConfig cfg{};
    cfg.mode = EncoderProfileMode::InheritObsRecording;

    const std::string output_mode_str = to_lower(obs_profile.get_ini("Output", "Mode").value_or("Simple"));
    cfg.obs_output_mode = (output_mode_str == "advanced") ? ObsOutputMode::Advanced : ObsOutputMode::Simple;

    nlohmann::json base_settings = nlohmann::json::object();

    if (cfg.obs_output_mode == ObsOutputMode::Advanced) {
        const std::string rec_enc = obs_profile.get_ini("AdvOut", "RecEncoder").value_or("");
        const std::string stream_enc = obs_profile.get_ini("AdvOut", "Encoder").value_or("obs_x264");

        if (is_stream_fallback_token(rec_enc)) {
            cfg.fell_back_to_stream_encoder = true;
            cfg.obs_encoder_id = stream_enc.empty() ? "obs_x264" : stream_enc;
            base_settings = obs_profile.stream_encoder_json;
        } else {
            cfg.fell_back_to_stream_encoder = false;
            cfg.obs_encoder_id = rec_enc;
            base_settings = obs_profile.record_encoder_json;
        }

        // Preserve any optional rescaling configured in AdvOut.
        if (const auto rescale = obs_profile.get_ini("AdvOut", "RecRescale");
            rescale && to_lower(*rescale) == "true") {
            if (const auto res_str = obs_profile.get_ini("AdvOut", "RecRescaleRes")) {
                const size_t x_pos = res_str->find('x');
                if (x_pos != std::string::npos) {
                    const auto w = parse_uint(res_str->substr(0, x_pos));
                    const auto h = parse_uint(res_str->substr(x_pos + 1));
                    if (w && h) {
                        cfg.override_width = *w;
                        cfg.override_height = *h;
                    }
                }
            }
        }
    } else {
        // Simple output mode.
        const std::string rec_quality = to_lower(obs_profile.get_ini("SimpleOutput", "RecQuality").value_or("Stream"));
        const std::string rec_enc = obs_profile.get_ini("SimpleOutput", "RecEncoder").value_or("");
        const std::string stream_enc = obs_profile.get_ini("SimpleOutput", "StreamEncoder").value_or("x264");

        if (rec_quality == "stream" || is_stream_fallback_token(rec_enc)) {
            cfg.fell_back_to_stream_encoder = true;
            cfg.obs_encoder_id = map_simple_encoder_id(stream_enc);
            base_settings = obs_profile.stream_encoder_json;
            const uint32_t vbitrate = parse_uint(obs_profile.get_ini("SimpleOutput", "VBitrate").value_or("6000"))
                                          .value_or(6000);
            if (!base_settings.contains("rate_control")) {
                base_settings["rate_control"] = "CBR";
            }
            if (!base_settings.contains("bitrate")) {
                base_settings["bitrate"] = vbitrate;
            }
        } else {
            cfg.fell_back_to_stream_encoder = false;
            cfg.obs_encoder_id = map_simple_encoder_id(rec_enc);
            base_settings = obs_profile.record_encoder_json;
            if (!base_settings.contains("rate_control")) {
                base_settings["rate_control"] = "CQP";
            }
            if (!base_settings.contains("cqp") && !base_settings.contains("crf")) {
                const uint32_t default_qp = (rec_quality == "hq") ? 16 : 23;
                base_settings["cqp"] = default_qp;
            }
        }

        if (const auto preset = obs_profile.get_ini("SimpleOutput", "Preset"); preset && !base_settings.contains("preset")) {
            base_settings["preset"] = *preset;
        }
    }

    if (!base_settings.is_object()) {
        base_settings = nlohmann::json::object();
    }

    // Record inherited GOP & B-frame settings before any Smart Replay GOP protection override.
    const auto inherited_keyint_sec = json_opt_uint(base_settings, "keyint_sec");
    const auto inherited_bf = json_opt_uint(base_settings, "bf");
    const auto inherited_bframes = json_opt_uint(base_settings, "bframes");
    cfg.inherited_keyint_sec = inherited_keyint_sec;
    cfg.inherited_max_b_frames = inherited_bf.has_value() ? inherited_bf : inherited_bframes;

    cfg.rate_control = json_string(base_settings, "rate_control", "CBR");
    cfg.bitrate_kbps = json_uint(base_settings, "bitrate", 0);
    cfg.max_bitrate_kbps = json_uint(base_settings, "max_bitrate", cfg.bitrate_kbps);
    if (const auto cqp = json_opt_uint(base_settings, "cqp")) {
        cfg.qp_value = *cqp;
    } else if (const auto crf = json_opt_uint(base_settings, "crf")) {
        cfg.qp_value = *crf;
    } else if (const auto icq = json_opt_uint(base_settings, "icq_quality")) {
        cfg.qp_value = *icq;
    }
    cfg.preset = json_string(base_settings, "preset", "");
    cfg.gpu_index = json_uint(base_settings, "gpu", 0);

    const uint32_t fps = options.target_fps > 0 ? options.target_fps : 60;

    if (options.smart_gop_protection) {
        // Smart Replay GOP Protection ON:
        // Keep inherited encoder, rate control, bitrate/QP, preset, GPU,
        // but override short GOP & zero B-frames for instant frame-accurate replay scrubbing.
        const uint32_t gop = options.protected_gop_frames > 0 ? options.protected_gop_frames : 15;
        cfg.smart_gop_protection_applied = true;
        cfg.keyint_frames = gop;
        cfg.keyint_sec = std::max<uint32_t>(1, (gop + fps - 1) / fps);
        cfg.max_b_frames = 0;

        base_settings["keyint"] = gop;
        base_settings["keyint_sec"] = cfg.keyint_sec;
        base_settings["bf"] = 0;
        if (base_settings.contains("bframes")) {
            base_settings["bframes"] = 0;
        }
    } else {
        // Strict 100% copy mode: preserve original GOP & B-frames untouched.
        cfg.smart_gop_protection_applied = false;
        cfg.keyint_sec = inherited_keyint_sec.value_or(0);
        cfg.keyint_frames = json_opt_uint(base_settings, "keyint")
                                .value_or(cfg.keyint_sec > 0 ? cfg.keyint_sec * fps : 0);
        cfg.max_b_frames = cfg.inherited_max_b_frames.value_or(2);
    }

    cfg.obs_settings = std::move(base_settings);
    return cfg;
}

ResolvedEncoderConfig EncoderProfileResolver::resolve_mode_b(const CustomHardwareOptions &options) {
    if (!is_supported_custom_gop(options.gop_frames)) {
        throw std::invalid_argument("Mode B GOP length must be one of: 1, 10, 15, or 30 frames");
    }
    if (options.rate_control == RateControlMode::Icq && options.backend != HardwareEncoderBackend::Qsv) {
        throw std::invalid_argument("ICQ rate control is only supported with QSV backend");
    }

    ResolvedEncoderConfig cfg{};
    cfg.mode = EncoderProfileMode::CustomHardware;
    cfg.obs_output_mode = ObsOutputMode::Advanced;
    cfg.fell_back_to_stream_encoder = false;
    cfg.obs_encoder_id = map_custom_encoder_id(options.backend, options.codec);
    cfg.rate_control = rate_control_name(options.rate_control);
    cfg.preset = options.preset;
    cfg.gpu_index = options.gpu_index;
    cfg.keyint_frames = options.gop_frames;
    cfg.keyint_sec = 1;
    cfg.max_b_frames = options.max_b_frames;
    cfg.override_width = options.override_width;
    cfg.override_height = options.override_height;
    cfg.smart_gop_protection_applied = false;

    nlohmann::json settings = nlohmann::json::object();
    settings["rate_control"] = cfg.rate_control;
    settings["keyint"] = options.gop_frames;
    settings["keyint_sec"] = cfg.keyint_sec;
    settings["bf"] = options.max_b_frames;
    settings["gpu"] = options.gpu_index;
    if (!options.preset.empty()) {
        settings["preset"] = options.preset;
    }

    switch (options.rate_control) {
    case RateControlMode::Cqp:
        cfg.qp_value = options.qp_or_icq_level;
        settings["cqp"] = options.qp_or_icq_level;
        break;
    case RateControlMode::Icq:
        cfg.qp_value = options.qp_or_icq_level;
        settings["icq_quality"] = options.qp_or_icq_level;
        break;
    case RateControlMode::Cbr:
        cfg.bitrate_kbps = options.bitrate_kbps;
        cfg.max_bitrate_kbps = options.bitrate_kbps;
        settings["bitrate"] = options.bitrate_kbps;
        break;
    case RateControlMode::Vbr:
        cfg.bitrate_kbps = options.bitrate_kbps;
        cfg.max_bitrate_kbps = std::max(options.bitrate_kbps, options.max_bitrate_kbps);
        settings["bitrate"] = cfg.bitrate_kbps;
        settings["max_bitrate"] = cfg.max_bitrate_kbps;
        break;
    }

    if (options.override_width > 0 && options.override_height > 0) {
        settings["width"] = options.override_width;
        settings["height"] = options.override_height;
    }

    cfg.obs_settings = std::move(settings);
    return cfg;
}

} // namespace obs_pro_replay
