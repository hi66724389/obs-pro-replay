#pragma once

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace obs_pro_replay {

enum class EncoderProfileMode {
    /// Mode A (default): Inherit OBS Studio recording profile (Simple/Advanced + stream fallback).
    InheritObsRecording,
    /// Mode B: Custom hardware-accelerated encoder configuration for replay ingest.
    CustomHardware
};

enum class ObsOutputMode {
    Simple,
    Advanced
};

enum class HardwareEncoderBackend {
    Nvenc,
    Amf,
    Qsv,
    X264
};

enum class VideoCodec {
    H264,
    Hevc
};

enum class AudioCodecMode {
    Aac,
    Pcm
};

struct AudioEncoderConfig {
    AudioCodecMode codec = AudioCodecMode::Aac;
    uint32_t bitrate_kbps = 192;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    size_t mixer_idx = 0;

    [[nodiscard]] const char *obs_encoder_id() const noexcept {
        return codec == AudioCodecMode::Pcm ? "ffmpeg_pcm_s16le" : "ffmpeg_aac";
    }
};

enum class RateControlMode {
    Cqp,
    Icq,
    Cbr,
    Vbr
};

[[nodiscard]] const char *hardware_backend_name(HardwareEncoderBackend backend) noexcept;
[[nodiscard]] const char *rate_control_name(RateControlMode rc) noexcept;

/// Snapshot of an OBS Profile's basic.ini + optional recordEncoder.json / streamEncoder.json.
struct ObsProfileSnapshot {
    std::map<std::string, std::map<std::string, std::string>> ini_sections;
    nlohmann::json record_encoder_json = nlohmann::json::object();
    nlohmann::json stream_encoder_json = nlohmann::json::object();

    [[nodiscard]] static ObsProfileSnapshot parse_basic_ini(
        std::string_view ini_text,
        const nlohmann::json &record_encoder_json = nlohmann::json::object(),
        const nlohmann::json &stream_encoder_json = nlohmann::json::object());

    [[nodiscard]] std::optional<std::string> get_ini(
        std::string_view section,
        std::string_view key) const;
};

/// Mode A options.
struct InheritObsOptions {
    /// Smart Replay GOP Protection: preserves inherited encoder/rate control/bitrate,
    /// but overrides short GOP & Max B-Frames = 0 for fast frame-accurate scrubbing.
    /// When false, performs a 100% strict copy of OBS encoder settings.
    bool smart_gop_protection = true;
    uint32_t protected_gop_frames = 15;
    uint32_t target_fps = 60;
};

/// Mode B options.
struct CustomHardwareOptions {
    HardwareEncoderBackend backend = HardwareEncoderBackend::Nvenc;
    VideoCodec codec = VideoCodec::H264;
    /// Validated replay GOP presets: 1, 10, 15, or 30 frames.
    uint32_t gop_frames = 15;
    /// Replay ingest defaults to 0 B-frames for instant frame stepping.
    uint32_t max_b_frames = 0;
    RateControlMode rate_control = RateControlMode::Cqp;
    uint32_t bitrate_kbps = 16000;
    uint32_t max_bitrate_kbps = 24000;
    uint32_t qp_or_icq_level = 20;
    uint32_t gpu_index = 0;
    uint32_t override_width = 0;
    uint32_t override_height = 0;
    std::string preset = "p4";
};

struct EncoderProfileRequest {
    EncoderProfileMode mode = EncoderProfileMode::InheritObsRecording;
    InheritObsOptions inherit_options{};
    CustomHardwareOptions custom_options{};
};

/// Concrete resolved encoder configuration ready to pass to libobs.
struct ResolvedEncoderConfig {
    EncoderProfileMode mode = EncoderProfileMode::InheritObsRecording;
    ObsOutputMode obs_output_mode = ObsOutputMode::Simple;
    bool fell_back_to_stream_encoder = false;

    std::string obs_encoder_id;
    std::string rate_control;
    uint32_t bitrate_kbps = 0;
    uint32_t max_bitrate_kbps = 0;
    std::optional<uint32_t> qp_value;
    std::string preset;
    uint32_t gpu_index = 0;

    uint32_t keyint_frames = 0;
    uint32_t keyint_sec = 0;
    uint32_t max_b_frames = 0;

    bool smart_gop_protection_applied = false;
    std::optional<uint32_t> inherited_keyint_sec;
    std::optional<uint32_t> inherited_max_b_frames;

    uint32_t override_width = 0;
    uint32_t override_height = 0;

    /// Raw/merged encoder JSON suitable for obs_data_create_from_json().
    nlohmann::json obs_settings = nlohmann::json::object();
};

class EncoderProfileResolver {
public:
    [[nodiscard]] static bool is_supported_custom_gop(uint32_t gop_frames) noexcept;

    [[nodiscard]] static ResolvedEncoderConfig resolve(
        const EncoderProfileRequest &request,
        const ObsProfileSnapshot &obs_profile = {});

    [[nodiscard]] static ResolvedEncoderConfig resolve_mode_a(
        const ObsProfileSnapshot &obs_profile,
        const InheritObsOptions &options = {});

    [[nodiscard]] static ResolvedEncoderConfig resolve_mode_b(
        const CustomHardwareOptions &options);

private:
    static std::string map_simple_encoder_id(std::string_view simple_name);
    static std::string map_custom_encoder_id(HardwareEncoderBackend backend, VideoCodec codec);
};

} // namespace obs_pro_replay
