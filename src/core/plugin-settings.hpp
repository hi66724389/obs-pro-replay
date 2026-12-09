#pragma once

#include "automation/stinger-director.hpp"
#include "core/master-clock.hpp"
#include "core/replay-engine.hpp"
#include "ingest/chunk-writer.hpp"
#include "ingest/encoder-profile.hpp"
#include "playback/audio-processor.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace obs_pro_replay {

struct NetworkApiSettings {
    std::string listen_address = "127.0.0.1";
    uint16_t port = 8990;
    bool allow_lan_access = false;
    /// Mandatory 4-6 digit numeric PIN when allow_lan_access is enabled.
    std::string pin_code;
    /// Optional API bearer token (in addition to PIN).
    std::string auth_token;
    uint32_t ws_tick_hz = 20;
    std::string web_ui_root;

    [[nodiscard]] std::string effective_bind_address() const {
        if (allow_lan_access) {
            if (listen_address.empty() || listen_address == "127.0.0.1" || listen_address == "localhost") {
                return "0.0.0.0";
            }
            return listen_address;
        }
        return "127.0.0.1";
    }

    [[nodiscard]] bool requires_auth() const noexcept {
        return allow_lan_access || (listen_address != "127.0.0.1" && listen_address != "localhost" && !listen_address.empty());
    }

    [[nodiscard]] static bool is_valid_pin(std::string_view pin) noexcept {
        if (pin.size() < 4 || pin.size() > 6) {
            return false;
        }
        for (char c : pin) {
            if (c < '0' || c > '9') {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool validate(std::string *error_out = nullptr) const {
        if (port < 1024) {
            if (error_out) {
                *error_out = "Port must be between 1024 and 65535";
            }
            return false;
        }
        if (requires_auth() && !is_valid_pin(pin_code)) {
            if (error_out) {
                *error_out = "LAN access requires a 4 to 6 digit numeric PIN code";
            }
            return false;
        }
        return true;
    }
};

struct StorageRingSettings {
    std::string buffer_directory;
    ChunkContainerFormat container = ChunkContainerFormat::MpegTs;
    double chunk_duration_sec = 2.0;
    uint32_t max_ring_minutes = 10;
    double disk_reserve_threshold_gb = 10.0;
    uint32_t estimated_total_bitrate_mbps = 64;
};

struct OscHidSettings {
    bool osc_enabled = true;
    std::string osc_listen_address = "0.0.0.0";
    uint16_t osc_port = 18422;
    uint32_t coalesce_interval_ms = 20;
    bool hid_shuttle_enabled = true;

    [[nodiscard]] bool validate(std::string *error_out = nullptr) const {
        if (osc_enabled && osc_port < 1024) {
            if (error_out) {
                *error_out = "OSC UDP port must be between 1024 and 65535";
            }
            return false;
        }
        return true;
    }
};

struct PluginSettings {
    std::vector<CameraBindingConfig> cameras;
    std::string audio_source_name;
    AudioProcessorConfig audio{};
    EncoderProfileRequest encoder{};
    StorageRingSettings storage{};
    StingerConfig stinger{};
    NetworkApiSettings network{};
    OscHidSettings osc_hid{};

    [[nodiscard]] static PluginSettings make_default();
    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] static PluginSettings from_json(const nlohmann::json &j);

    bool save_to_file(const std::filesystem::path &path, std::string *error_out = nullptr) const;
    [[nodiscard]] static PluginSettings load_from_file(const std::filesystem::path &path);
};

} // namespace obs_pro_replay
