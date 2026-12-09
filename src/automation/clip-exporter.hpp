#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace obs_pro_replay {

enum class ExportContainer {
    Mov,
    Mxf,
    Mp4
};

[[nodiscard]] const char *export_container_name(ExportContainer container) noexcept;
[[nodiscard]] const char *export_container_extension(ExportContainer container) noexcept;

struct CameraTimecodeInfo {
    uint32_t camera_id = 1;
    std::string camera_name = "CAM1";
    int64_t start_epoch_ms = 0;
    int32_t sync_offset_ms = 0;
    std::optional<SmpteTimecode> start_timecode;
};

struct EventMarker {
    std::string id;
    std::string label;
    std::string category = "highlight";
    int64_t pts_ns = 0;
    std::optional<SmpteTimecode> timecode;
    uint32_t camera_id = 1;
    nlohmann::json metadata = nlohmann::json::object();
};

struct ExportSegment {
    uint32_t camera_id = 1;
    std::string label;
    int64_t in_pts_ns = 0;
    int64_t out_pts_ns = 0;
    /// Input chunk/media files covering [in_pts_ns, out_pts_ns].
    std::vector<std::filesystem::path> input_files;
    /// Optional start offset (in seconds) within the first input file.
    double trim_start_sec = 0.0;
    /// Optional duration limit (in seconds, <= 0 means full input).
    double trim_duration_sec = 0.0;
};

struct ExportRequest {
    std::string session_id;
    ExportContainer container = ExportContainer::Mov;
    std::filesystem::path output_path;
    /// Optional override for the .tc.json sidecar path (defaults to <output_stem>.tc.json).
    std::filesystem::path sidecar_path;
    /// One segment = single clip export; multiple segments = merged Highlight reel.
    std::vector<ExportSegment> segments;
    std::vector<CameraTimecodeInfo> cameras;
    std::vector<EventMarker> events;

    /// If true, remuxes without re-encoding video/audio when container supports it.
    /// For MXF OP1a, audio is automatically converted to 48kHz PCM s16le if transcode_for_mxf is true.
    bool stream_copy = true;
    bool transcode_for_mxf = true;
    bool write_sidecar = true;
    std::string ffmpeg_executable = "ffmpeg";
};

struct ExportResult {
    bool ok = false;
    int exit_code = -1;
    std::filesystem::path output_path;
    std::filesystem::path sidecar_path;
    SmpteTimecode start_timecode{};
    SmpteTimecode end_timecode{};
    bool tmcd_embedded = false;
    std::vector<std::string> ffmpeg_args;
    std::string error_message;
};

/// Exports single replay clips or merged Highlight reels to MOV / MXF / MP4 with
/// standard SMPTE `tmcd` timecode tracks aligned to MasterClock and synchronized `.tc.json` sidecars.
class ClipExporter {
public:
    /// Injectable process executor for ffmpeg invocation (returns exit code; 0 == success).
    using CommandExecutor = std::function<int(const std::vector<std::string> &args, std::string &error_out)>;

    explicit ClipExporter(const MasterClock *clock = nullptr, CommandExecutor executor = {});

    void attach_clock(const MasterClock *clock);

    [[nodiscard]] static std::filesystem::path default_sidecar_path(const std::filesystem::path &output_path);

    /// Build a single ExportSegment from a ChunkIndex covering [in_pts_ns, out_pts_ns].
    [[nodiscard]] static ExportSegment build_segment_from_index(
        uint32_t camera_id,
        const ChunkIndex &index,
        int64_t in_pts_ns,
        int64_t out_pts_ns,
        std::string label = {});

    /// Build deterministic ffmpeg CLI arguments (including MOV/MXF SMPTE `tmcd` track flags).
    [[nodiscard]] std::vector<std::string> build_ffmpeg_args(
        const ExportRequest &request,
        const std::filesystem::path &concat_list_path = {}) const;

    /// Build the `.tc.json` sidecar JSON document aligned to MasterClock.
    [[nodiscard]] nlohmann::json build_sidecar_json(const ExportRequest &request) const;

    /// Execute export: invokes ffmpeg (for single clip or highlight concat), embeds SMPTE `tmcd`,
    /// and writes the `.tc.json` sidecar metadata file.
    ExportResult export_clip(const ExportRequest &request) const;

private:
    static int default_execute_process(const std::vector<std::string> &args, std::string &error_out);
    [[nodiscard]] SmpteTimecode resolve_start_timecode(const ExportRequest &request) const;
    [[nodiscard]] SmpteTimecode resolve_end_timecode(const ExportRequest &request) const;

    const MasterClock *clock_ = nullptr;
    CommandExecutor executor_;
};

} // namespace obs_pro_replay
