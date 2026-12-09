#include "core/plugin-settings.hpp"

#include <algorithm>
#include <format>
#include <fstream>

namespace obs_pro_replay {

namespace {

std::string backend_to_str(HardwareEncoderBackend b) {
    switch (b) {
    case HardwareEncoderBackend::Nvenc:
        return "nvenc";
    case HardwareEncoderBackend::Amf:
        return "amf";
    case HardwareEncoderBackend::Qsv:
        return "qsv";
    case HardwareEncoderBackend::X264:
        return "x264";
    }
    return "nvenc";
}

HardwareEncoderBackend backend_from_str(std::string_view s) {
    if (s == "amf") {
        return HardwareEncoderBackend::Amf;
    }
    if (s == "qsv") {
        return HardwareEncoderBackend::Qsv;
    }
    if (s == "x264") {
        return HardwareEncoderBackend::X264;
    }
    return HardwareEncoderBackend::Nvenc;
}

std::string rc_to_str(RateControlMode rc) {
    switch (rc) {
    case RateControlMode::Cqp:
        return "cqp";
    case RateControlMode::Icq:
        return "icq";
    case RateControlMode::Cbr:
        return "cbr";
    case RateControlMode::Vbr:
        return "vbr";
    }
    return "cqp";
}

RateControlMode rc_from_str(std::string_view s) {
    if (s == "icq") {
        return RateControlMode::Icq;
    }
    if (s == "cbr") {
        return RateControlMode::Cbr;
    }
    if (s == "vbr") {
        return RateControlMode::Vbr;
    }
    return RateControlMode::Cqp;
}

} // namespace

PluginSettings PluginSettings::make_default() {
    PluginSettings s{};
    s.cameras.reserve(kMaxCameraCount);
    for (uint32_t id = kMinCameraCount; id <= kMaxCameraCount; ++id) {
        CameraBindingConfig cam{};
        cam.camera_id = id;
        cam.camera_name = std::format("CAM{}", id);
        cam.obs_source_name = (id <= kDefaultCameraCount) ? cam.camera_name : "";
        cam.sync_offset_ms = 0;
        cam.enabled = (id <= kDefaultCameraCount);
        cam.cfr_pacer_enabled = true;
        cam.target_format = NormalizedTargetFormat::Nv12Limited;
        s.cameras.push_back(std::move(cam));
    }
    return s;
}

nlohmann::json PluginSettings::to_json() const {
    nlohmann::json cams = nlohmann::json::array();
    for (const auto &cam : cameras) {
        cams.push_back({
            {"camera_id", cam.camera_id},
            {"camera_name", cam.camera_name},
            {"obs_source_name", cam.obs_source_name},
            {"sync_offset_ms", cam.sync_offset_ms},
            {"enabled", cam.enabled},
            {"cfr_pacer_enabled", cam.cfr_pacer_enabled},
            {"gpu_index", cam.gpu_index},
            {"override_width", cam.override_width},
            {"override_height", cam.override_height},
        });
    }

    return nlohmann::json{
        {"cameras", std::move(cams)},
        {"audio_source_name", audio_source_name},
        {"audio",
         {
             {"mode", audio.mode == AudioMode::LockedCam ? "locked_cam" : "follow_video"},
             {"locked_camera_id", audio.locked_camera_id},
             {"mute_below_speed", audio.mute_below_speed},
             {"mute_speed_threshold", audio.mute_speed_threshold},
             {"bgm_toggle", audio.bgm_toggle},
             {"bgm_gain", audio.bgm_gain},
             {"program_gain", audio.program_gain},
             {"bgm_replaces_cam_audio", audio.bgm_replaces_cam_audio},
             {"fade_duration_ms", audio.fade_duration_ms},
         }},
        {"encoder",
         {
             {"mode", encoder.mode == EncoderProfileMode::CustomHardware ? "custom" : "inherit"},
             {"smart_gop_protection", encoder.inherit_options.smart_gop_protection},
             {"protected_gop_frames", encoder.inherit_options.protected_gop_frames},
             {"backend", backend_to_str(encoder.custom_options.backend)},
             {"codec", encoder.custom_options.codec == VideoCodec::Hevc ? "hevc" : "h264"},
             {"gop_frames", encoder.custom_options.gop_frames},
             {"max_b_frames", encoder.custom_options.max_b_frames},
             {"rate_control", rc_to_str(encoder.custom_options.rate_control)},
             {"bitrate_kbps", encoder.custom_options.bitrate_kbps},
             {"max_bitrate_kbps", encoder.custom_options.max_bitrate_kbps},
             {"qp_or_icq_level", encoder.custom_options.qp_or_icq_level},
             {"gpu_index", encoder.custom_options.gpu_index},
             {"override_width", encoder.custom_options.override_width},
             {"override_height", encoder.custom_options.override_height},
             {"preset", encoder.custom_options.preset},
         }},
        {"storage",
         {
             {"buffer_directory", storage.buffer_directory},
             {"container",
              storage.container == ChunkContainerFormat::FragmentedMp4
                  ? "fmp4"
                  : (storage.container == ChunkContainerFormat::Raw ? "raw" : "mpegts")},
             {"chunk_duration_sec", storage.chunk_duration_sec},
             {"max_ring_minutes", storage.max_ring_minutes},
             {"disk_reserve_threshold_gb", storage.disk_reserve_threshold_gb},
             {"estimated_total_bitrate_mbps", storage.estimated_total_bitrate_mbps},
         }},
        {"stinger",
         {
             {"enabled", stinger.enabled},
             {"intro_stinger_name", stinger.intro_stinger_name},
             {"outro_stinger_name", stinger.outro_stinger_name},
             {"replay_scene_name", stinger.replay_scene_name},
             {"target_live_scene_name", stinger.target_live_scene_name},
             {"cut_point_ms", stinger.cut_point_ms},
             {"outro_lead_ms", stinger.outro_lead_ms},
             {"outro_duration_ms", stinger.outro_duration_ms},
             {"auto_return_to_live", stinger.auto_return_to_live},
         }},
        {"network",
         {
             {"listen_address", network.listen_address},
             {"port", network.port},
             {"allow_lan_access", network.allow_lan_access},
             {"pin_code", network.pin_code},
             {"auth_token", network.auth_token},
             {"ws_tick_hz", network.ws_tick_hz},
             {"web_ui_root", network.web_ui_root},
         }},
        {"osc_hid",
         {
             {"osc_enabled", osc_hid.osc_enabled},
             {"osc_listen_address", osc_hid.osc_listen_address},
             {"osc_port", osc_hid.osc_port},
             {"coalesce_interval_ms", osc_hid.coalesce_interval_ms},
             {"hid_shuttle_enabled", osc_hid.hid_shuttle_enabled},
         }},
    };
}

PluginSettings PluginSettings::from_json(const nlohmann::json &j) {
    PluginSettings s = make_default();
    if (!j.is_object()) {
        return s;
    }

    if (j.contains("cameras") && j["cameras"].is_array() && !j["cameras"].empty()) {
        std::vector<CameraBindingConfig> parsed;
        for (const auto &item : j["cameras"]) {
            if (!item.is_object()) {
                continue;
            }
            CameraBindingConfig cam{};
            cam.camera_id = item.value("camera_id", 1u);
            if (cam.camera_id < kMinCameraCount || cam.camera_id > kMaxCameraCount) {
                continue;
            }
            cam.camera_name = item.value("camera_name", std::format("CAM{}", cam.camera_id));
            cam.obs_source_name = item.value("obs_source_name", std::string{});
            cam.sync_offset_ms = MasterClock::clamp_sync_offset_ms(item.value("sync_offset_ms", 0));
            cam.enabled = item.value("enabled", true);
            cam.cfr_pacer_enabled = item.value("cfr_pacer_enabled", true);
            cam.gpu_index = item.value("gpu_index", 0u);
            cam.override_width = item.value("override_width", 0u);
            cam.override_height = item.value("override_height", 0u);
            parsed.push_back(std::move(cam));
        }
        if (!parsed.empty()) {
            s.cameras = std::move(parsed);
        }
    }

    s.audio_source_name = j.value("audio_source_name", std::string{});

    if (j.contains("audio") && j["audio"].is_object()) {
        const auto &a = j["audio"];
        const std::string mode = a.value("mode", std::string{"follow_video"});
        s.audio.mode = (mode == "locked_cam") ? AudioMode::LockedCam : AudioMode::FollowVideo;
        s.audio.locked_camera_id = std::clamp(a.value("locked_camera_id", 1u), kMinCameraCount, kMaxCameraCount);
        s.audio.mute_below_speed = a.value("mute_below_speed", true);
        s.audio.mute_speed_threshold = std::clamp(a.value("mute_speed_threshold", 0.75), 0.1, 1.0);
        s.audio.bgm_toggle = a.value("bgm_toggle", false);
        s.audio.bgm_gain = std::clamp(a.value("bgm_gain", 0.5f), 0.0f, 1.5f);
        s.audio.program_gain = std::clamp(a.value("program_gain", 1.0f), 0.0f, 1.5f);
        s.audio.bgm_replaces_cam_audio = a.value("bgm_replaces_cam_audio", false);
        s.audio.fade_duration_ms = std::clamp(a.value("fade_duration_ms", 25.0), 0.0, 500.0);
    }

    if (j.contains("encoder") && j["encoder"].is_object()) {
        const auto &e = j["encoder"];
        const std::string mode = e.value("mode", std::string{"inherit"});
        s.encoder.mode = (mode == "custom")
                             ? EncoderProfileMode::CustomHardware
                             : EncoderProfileMode::InheritObsRecording;
        s.encoder.inherit_options.smart_gop_protection = e.value("smart_gop_protection", true);
        s.encoder.inherit_options.protected_gop_frames = e.value("protected_gop_frames", 15u);
        s.encoder.custom_options.backend = backend_from_str(e.value("backend", std::string{"nvenc"}));
        s.encoder.custom_options.codec =
            (e.value("codec", std::string{"h264"}) == "hevc") ? VideoCodec::Hevc : VideoCodec::H264;
        s.encoder.custom_options.gop_frames = e.value("gop_frames", 15u);
        s.encoder.custom_options.max_b_frames = e.value("max_b_frames", 0u);
        s.encoder.custom_options.rate_control = rc_from_str(e.value("rate_control", std::string{"cqp"}));
        s.encoder.custom_options.bitrate_kbps = e.value("bitrate_kbps", 16000u);
        s.encoder.custom_options.max_bitrate_kbps = e.value("max_bitrate_kbps", 24000u);
        s.encoder.custom_options.qp_or_icq_level = e.value("qp_or_icq_level", 20u);
        s.encoder.custom_options.gpu_index = e.value("gpu_index", 0u);
        s.encoder.custom_options.override_width = e.value("override_width", 0u);
        s.encoder.custom_options.override_height = e.value("override_height", 0u);
        s.encoder.custom_options.preset = e.value("preset", std::string{"p4"});
    }

    if (j.contains("storage") && j["storage"].is_object()) {
        const auto &st = j["storage"];
        s.storage.buffer_directory = st.value("buffer_directory", std::string{});
        const std::string container = st.value("container", std::string{"mpegts"});
        if (container == "fmp4") {
            s.storage.container = ChunkContainerFormat::FragmentedMp4;
        } else if (container == "raw") {
            s.storage.container = ChunkContainerFormat::Raw;
        } else {
            s.storage.container = ChunkContainerFormat::MpegTs;
        }
        s.storage.chunk_duration_sec = std::clamp(st.value("chunk_duration_sec", 2.0), 0.5, 10.0);
        s.storage.max_ring_minutes = std::clamp(st.value("max_ring_minutes", 10u), 1u, 240u);
        s.storage.disk_reserve_threshold_gb = std::clamp(st.value("disk_reserve_threshold_gb", 10.0), 1.0, 500.0);
        s.storage.estimated_total_bitrate_mbps = std::clamp(st.value("estimated_total_bitrate_mbps", 64u), 4u, 2000u);
    }

    if (j.contains("stinger") && j["stinger"].is_object()) {
        const auto &sg = j["stinger"];
        s.stinger.enabled = sg.value("enabled", true);
        s.stinger.intro_stinger_name = sg.value("intro_stinger_name", std::string{"Replay Intro Stinger"});
        s.stinger.outro_stinger_name = sg.value("outro_stinger_name", std::string{"Replay Outro Stinger"});
        s.stinger.replay_scene_name = sg.value("replay_scene_name", std::string{"Replay"});
        s.stinger.target_live_scene_name = sg.value("target_live_scene_name", std::string{"Live"});
        s.stinger.cut_point_ms = std::clamp<int64_t>(sg.value("cut_point_ms", 350LL), 0LL, 5000LL);
        s.stinger.outro_lead_ms = std::clamp<int64_t>(sg.value("outro_lead_ms", 400LL), 0LL, 5000LL);
        s.stinger.outro_duration_ms = std::clamp<int64_t>(sg.value("outro_duration_ms", 500LL), 0LL, 5000LL);
        s.stinger.auto_return_to_live = sg.value("auto_return_to_live", true);
    }

    if (j.contains("network") && j["network"].is_object()) {
        const auto &n = j["network"];
        s.network.listen_address = n.value("listen_address", std::string{"127.0.0.1"});
        s.network.port = static_cast<uint16_t>(std::clamp(n.value("port", 8990), 1024, 65535));
        s.network.allow_lan_access = n.value("allow_lan_access", false);
        s.network.pin_code = n.value("pin_code", std::string{});
        s.network.auth_token = n.value("auth_token", std::string{});
        s.network.ws_tick_hz = std::clamp(n.value("ws_tick_hz", 20u), 10u, 30u);
        s.network.web_ui_root = n.value("web_ui_root", std::string{});
    }

    if (j.contains("osc_hid") && j["osc_hid"].is_object()) {
        const auto &oh = j["osc_hid"];
        s.osc_hid.osc_enabled = oh.value("osc_enabled", true);
        s.osc_hid.osc_listen_address = oh.value("osc_listen_address", std::string{"0.0.0.0"});
        s.osc_hid.osc_port = static_cast<uint16_t>(std::clamp(oh.value("osc_port", 18422), 1024, 65535));
        s.osc_hid.coalesce_interval_ms = std::clamp(oh.value("coalesce_interval_ms", 20u), 5u, 250u);
        s.osc_hid.hid_shuttle_enabled = oh.value("hid_shuttle_enabled", true);
    }

    return s;
}

bool PluginSettings::save_to_file(const std::filesystem::path &path, std::string *error_out) const {
    try {
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path());
        }
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (error_out) {
                *error_out = "Unable to open settings file for writing";
            }
            return false;
        }
        const std::string dumped = to_json().dump(2);
        ofs.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        return ofs.good();
    } catch (const std::exception &ex) {
        if (error_out) {
            *error_out = ex.what();
        }
        return false;
    }
}

PluginSettings PluginSettings::load_from_file(const std::filesystem::path &path) {
    try {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) {
            return make_default();
        }
        const auto parsed = nlohmann::json::parse(ifs, nullptr, false);
        if (parsed.is_discarded()) {
            return make_default();
        }
        return from_json(parsed);
    } catch (...) {
        return make_default();
    }
}

} // namespace obs_pro_replay
