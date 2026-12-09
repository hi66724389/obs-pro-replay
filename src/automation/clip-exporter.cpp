#include "automation/clip-exporter.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#include <Windows.h>
#else
#include <cstdlib>
#endif

namespace obs_pro_replay {

namespace {

std::string quote_arg_windows(const std::string &arg) {
    if (arg.empty()) {
        return "\"\"";
    }
    const bool needs_quotes = arg.find_first_of(" \t\n\v\"") != std::string::npos;
    if (!needs_quotes) {
        return arg;
    }
    std::string out = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
        } else if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
            backslashes = 0;
        } else {
            out.append(backslashes, '\\');
            backslashes = 0;
            out.push_back(c);
        }
    }
    out.append(backslashes * 2, '\\');
    out.push_back('"');
    return out;
}

std::string escape_concat_path(const std::filesystem::path &p) {
    const std::string generic = p.generic_string();
    std::string escaped;
    escaped.reserve(generic.size() + 8);
    for (char c : generic) {
        if (c == '\'') {
            escaped += "'\\''";
        } else {
            escaped.push_back(c);
        }
    }
    return escaped;
}

} // namespace

const char *export_container_name(ExportContainer container) noexcept {
    switch (container) {
    case ExportContainer::Mov:
        return "mov";
    case ExportContainer::Mxf:
        return "mxf";
    case ExportContainer::Mp4:
        return "mp4";
    }
    return "mov";
}

const char *export_container_extension(ExportContainer container) noexcept {
    switch (container) {
    case ExportContainer::Mov:
        return ".mov";
    case ExportContainer::Mxf:
        return ".mxf";
    case ExportContainer::Mp4:
        return ".mp4";
    }
    return ".mov";
}

ClipExporter::ClipExporter(const MasterClock *clock, CommandExecutor executor)
    : clock_(clock)
    , executor_(executor ? std::move(executor) : &default_execute_process) {}

void ClipExporter::attach_clock(const MasterClock *clock) {
    clock_ = clock;
}

std::filesystem::path ClipExporter::default_sidecar_path(const std::filesystem::path &output_path) {
    if (output_path.empty()) {
        return {};
    }
    const std::string stem = output_path.stem().string();
    return output_path.parent_path() / (stem + ".tc.json");
}

ExportSegment ClipExporter::build_segment_from_index(
    uint32_t camera_id,
    const ChunkIndex &index,
    int64_t in_pts_ns,
    int64_t out_pts_ns,
    std::string label) {
    ExportSegment seg{};
    seg.camera_id = camera_id;
    seg.label = std::move(label);
    seg.in_pts_ns = std::min(in_pts_ns, out_pts_ns);
    seg.out_pts_ns = std::max(in_pts_ns, out_pts_ns);

    const auto chunks = index.chunks_in_range(seg.in_pts_ns, seg.out_pts_ns);
    for (const auto &c : chunks) {
        if (!c.file_path.empty()) {
            seg.input_files.push_back(c.file_path);
        }
    }

    if (!chunks.empty()) {
        const int64_t chunk_start = chunks.front().start_pts_ns;
        if (seg.in_pts_ns > chunk_start) {
            seg.trim_start_sec = static_cast<double>(seg.in_pts_ns - chunk_start) / 1'000'000'000.0;
        }
        if (seg.out_pts_ns > seg.in_pts_ns) {
            seg.trim_duration_sec = static_cast<double>(seg.out_pts_ns - seg.in_pts_ns) / 1'000'000'000.0;
        }
    }
    return seg;
}

SmpteTimecode ClipExporter::resolve_start_timecode(const ExportRequest &request) const {
    if (!request.segments.empty() && clock_ != nullptr) {
        return clock_->pts_to_timecode(request.segments.front().in_pts_ns);
    }
    if (clock_ != nullptr) {
        return clock_->pts_to_timecode(clock_->anchor_ns());
    }
    return SmpteTimecode{};
}

SmpteTimecode ClipExporter::resolve_end_timecode(const ExportRequest &request) const {
    if (!request.segments.empty() && clock_ != nullptr) {
        return clock_->pts_to_timecode(request.segments.back().out_pts_ns);
    }
    return resolve_start_timecode(request);
}

std::vector<std::string> ClipExporter::build_ffmpeg_args(
    const ExportRequest &request,
    const std::filesystem::path &concat_list_path) const {
    std::vector<std::string> args;
    args.push_back(request.ffmpeg_executable.empty() ? "ffmpeg" : request.ffmpeg_executable);
    args.push_back("-y");
    args.push_back("-hide_banner");
    args.push_back("-loglevel");
    args.push_back("error");

    // Determine whether we are exporting a single file or concatenating chunks / Highlight segments.
    std::vector<std::filesystem::path> all_inputs;
    for (const auto &seg : request.segments) {
        for (const auto &f : seg.input_files) {
            all_inputs.push_back(f);
        }
    }

    const bool use_concat = (all_inputs.size() > 1) || !concat_list_path.empty();
    if (use_concat) {
        args.push_back("-f");
        args.push_back("concat");
        args.push_back("-safe");
        args.push_back("0");
        args.push_back("-i");
        args.push_back(concat_list_path.empty() ? "concat_list.txt" : concat_list_path.generic_string());
    } else if (!all_inputs.empty()) {
        const auto &seg = request.segments.front();
        if (seg.trim_start_sec > 0.0) {
            args.push_back("-ss");
            args.push_back(std::format("{:.6f}", seg.trim_start_sec));
        }
        args.push_back("-i");
        args.push_back(all_inputs.front().generic_string());
        if (seg.trim_duration_sec > 0.0) {
            args.push_back("-t");
            args.push_back(std::format("{:.6f}", seg.trim_duration_sec));
        }
    }

    const SmpteTimecode start_tc = resolve_start_timecode(request);
    const std::string tc_str = start_tc.to_string();

    // Container-specific codec & SMPTE `tmcd` timecode track parameters.
    switch (request.container) {
    case ExportContainer::Mov:
        if (request.stream_copy) {
            args.push_back("-c");
            args.push_back("copy");
        } else {
            args.push_back("-c:v");
            args.push_back("libx264");
            args.push_back("-pix_fmt");
            args.push_back("yuv420p");
            args.push_back("-c:a");
            args.push_back("pcm_s16le");
        }
        args.push_back("-timecode");
        args.push_back(tc_str);
        args.push_back("-metadata");
        args.push_back("timecode=" + tc_str);
        args.push_back("-write_tmcd");
        args.push_back("on");
        args.push_back("-movflags");
        args.push_back("+faststart");
        args.push_back("-f");
        args.push_back("mov");
        break;

    case ExportContainer::Mxf:
        if (request.transcode_for_mxf || !request.stream_copy) {
            // MXF OP1a broadcast-compliant streams (MPEG-2 / AVC + 48kHz PCM).
            args.push_back("-c:v");
            args.push_back("mpeg2video");
            args.push_back("-pix_fmt");
            args.push_back("yuv422p");
            args.push_back("-b:v");
            args.push_back("50M");
            args.push_back("-c:a");
            args.push_back("pcm_s16le");
            args.push_back("-ar");
            args.push_back("48000");
        } else {
            args.push_back("-c:v");
            args.push_back("copy");
            args.push_back("-c:a");
            args.push_back("pcm_s16le");
            args.push_back("-ar");
            args.push_back("48000");
        }
        if (clock_ != nullptr && clock_->frame_rate().valid()) {
            const auto &fr = clock_->frame_rate();
            args.push_back("-r");
            args.push_back(std::format("{}/{}", fr.num, fr.den));
        }
        args.push_back("-timecode");
        args.push_back(tc_str);
        args.push_back("-metadata");
        args.push_back("timecode=" + tc_str);
        args.push_back("-f");
        args.push_back("mxf");
        break;

    case ExportContainer::Mp4:
        if (request.stream_copy) {
            args.push_back("-c");
            args.push_back("copy");
        } else {
            args.push_back("-c:v");
            args.push_back("libx264");
            args.push_back("-pix_fmt");
            args.push_back("yuv420p");
            args.push_back("-c:a");
            args.push_back("aac");
        }
        args.push_back("-timecode");
        args.push_back(tc_str);
        args.push_back("-metadata");
        args.push_back("timecode=" + tc_str);
        args.push_back("-movflags");
        args.push_back("+faststart");
        args.push_back("-f");
        args.push_back("mp4");
        break;
    }

    args.push_back(request.output_path.generic_string());
    return args;
}

nlohmann::json ClipExporter::build_sidecar_json(const ExportRequest &request) const {
    const FrameRate fr = clock_ ? clock_->frame_rate() : FrameRate::fps_60();
    const std::string session_id = !request.session_id.empty()
                                       ? request.session_id
                                       : (clock_ ? clock_->session_id() : "replay-session");
    const SmpteTimecode start_tc = resolve_start_timecode(request);
    const SmpteTimecode end_tc = resolve_end_timecode(request);

    const int64_t in_pts = request.segments.empty() ? 0LL : request.segments.front().in_pts_ns;
    const int64_t out_pts = request.segments.empty() ? 0LL : request.segments.back().out_pts_ns;

    nlohmann::json root;
    root["schema_version"] = 2;
    root["session_id"] = session_id;
    root["container"] = export_container_name(request.container);
    root["output_file"] = request.output_path.filename().generic_string();
    root["is_highlight_merge"] = (request.segments.size() > 1);
    root["tmcd_embedded"] = (request.container == ExportContainer::Mov || request.container == ExportContainer::Mxf);

    root["fps"] = {
        {"num", fr.num},
        {"den", fr.den},
        {"rate", fr.fps()},
    };
    root["drop_frame"] = fr.drop_frame;
    root["start_timecode"] = start_tc.to_string();
    root["end_timecode"] = end_tc.to_string();
    root["in_pts_ns"] = in_pts;
    root["out_pts_ns"] = out_pts;
    root["session_epoch_ms"] = clock_ ? clock_->session_epoch_ms() : 0LL;

    nlohmann::json cameras_arr = nlohmann::json::array();
    for (const auto &cam : request.cameras) {
        const SmpteTimecode cam_tc = cam.start_timecode.value_or(start_tc);
        cameras_arr.push_back({
            {"camera_id", cam.camera_id},
            {"camera_name", cam.camera_name},
            {"start_epoch_ms", cam.start_epoch_ms > 0 ? cam.start_epoch_ms : (clock_ ? clock_->session_epoch_ms() : 0LL)},
            {"sync_offset_ms", MasterClock::clamp_sync_offset_ms(cam.sync_offset_ms)},
            {"start_timecode", cam_tc.to_string()},
        });
    }
    root["cameras"] = std::move(cameras_arr);

    nlohmann::json segs_arr = nlohmann::json::array();
    for (const auto &seg : request.segments) {
        nlohmann::json files_arr = nlohmann::json::array();
        for (const auto &f : seg.input_files) {
            files_arr.push_back(f.generic_string());
        }
        const SmpteTimecode seg_in_tc = clock_ ? clock_->pts_to_timecode(seg.in_pts_ns) : SmpteTimecode{};
        const SmpteTimecode seg_out_tc = clock_ ? clock_->pts_to_timecode(seg.out_pts_ns) : SmpteTimecode{};
        segs_arr.push_back({
            {"camera_id", seg.camera_id},
            {"label", seg.label},
            {"in_pts_ns", seg.in_pts_ns},
            {"out_pts_ns", seg.out_pts_ns},
            {"start_timecode", seg_in_tc.to_string()},
            {"end_timecode", seg_out_tc.to_string()},
            {"input_files", std::move(files_arr)},
        });
    }
    root["segments"] = std::move(segs_arr);

    nlohmann::json events_arr = nlohmann::json::array();
    for (const auto &ev : request.events) {
        const SmpteTimecode ev_tc =
            ev.timecode.value_or(clock_ ? clock_->pts_to_timecode(ev.pts_ns) : SmpteTimecode{});
        events_arr.push_back({
            {"id", ev.id},
            {"label", ev.label},
            {"category", ev.category},
            {"pts_ns", ev.pts_ns},
            {"timecode", ev_tc.to_string()},
            {"camera_id", ev.camera_id},
            {"metadata", ev.metadata},
        });
    }
    root["events"] = std::move(events_arr);

    return root;
}

int ClipExporter::default_execute_process(const std::vector<std::string> &args, std::string &error_out) {
    if (args.empty()) {
        error_out = "Empty command arguments";
        return -1;
    }

#if defined(_WIN32)
    std::string cmdline;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) {
            cmdline.push_back(' ');
        }
        cmdline += quote_arg_windows(args[i]);
    }

    const int wide_len = MultiByteToWideChar(CP_UTF8, 0, cmdline.c_str(), -1, nullptr, 0);
    if (wide_len <= 0) {
        error_out = "UTF-8 to UTF-16 conversion failed for ffmpeg command";
        return -1;
    }
    std::wstring wide_cmd(static_cast<size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, cmdline.c_str(), -1, wide_cmd.data(), wide_len);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL ok = CreateProcessW(
        nullptr,
        wide_cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!ok) {
        error_out = std::format("CreateProcessW failed (Win32 error {})", GetLastError());
        return -1;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exit_code != 0) {
        error_out = std::format("ffmpeg exited with status {}", exit_code);
    }
    return static_cast<int>(exit_code);
#else
    std::ostringstream oss;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) {
            oss << ' ';
        }
        oss << '"' << args[i] << '"';
    }
    const int rc = std::system(oss.str().c_str());
    if (rc != 0) {
        error_out = std::format("ffmpeg exited with status {}", rc);
    }
    return rc;
#endif
}

ExportResult ClipExporter::export_clip(const ExportRequest &request) const {
    ExportResult result{};
    result.output_path = request.output_path;
    result.sidecar_path = request.sidecar_path.empty()
                              ? default_sidecar_path(request.output_path)
                              : request.sidecar_path;
    result.start_timecode = resolve_start_timecode(request);
    result.end_timecode = resolve_end_timecode(request);
    result.tmcd_embedded =
        (request.container == ExportContainer::Mov || request.container == ExportContainer::Mxf);

    if (request.output_path.empty()) {
        result.error_message = "ExportRequest output_path cannot be empty";
        return result;
    }
    if (request.segments.empty()) {
        result.error_message = "ExportRequest must include at least one ExportSegment";
        return result;
    }

    size_t total_input_files = 0;
    for (const auto &seg : request.segments) {
        total_input_files += seg.input_files.size();
    }
    if (total_input_files == 0) {
        result.error_message = "ExportRequest segments contain no input files";
        return result;
    }

    if (!request.output_path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(request.output_path.parent_path(), ec);
    }

    // Write temporary FFmpeg concat demuxer list if merging multiple chunks or Highlight segments.
    std::filesystem::path concat_list_path;
    if (total_input_files > 1) {
        concat_list_path = request.output_path.parent_path() /
                           (request.output_path.stem().string() + ".concat.txt");
        std::ofstream concat_ofs(concat_list_path, std::ios::binary | std::ios::trunc);
        if (!concat_ofs.is_open()) {
            result.error_message = "Failed to create concat list file: " + concat_list_path.string();
            return result;
        }
        for (const auto &seg : request.segments) {
            for (const auto &f : seg.input_files) {
                concat_ofs << "file '" << escape_concat_path(f) << "'\n";
                if (seg.trim_start_sec > 0.0) {
                    concat_ofs << std::format("inpoint {:.6f}\n", seg.trim_start_sec);
                }
                if (seg.trim_duration_sec > 0.0) {
                    concat_ofs << std::format("outpoint {:.6f}\n", seg.trim_start_sec + seg.trim_duration_sec);
                }
            }
        }
        concat_ofs.flush();
    }

    result.ffmpeg_args = build_ffmpeg_args(request, concat_list_path);
    std::string exec_err;
    result.exit_code = executor_(result.ffmpeg_args, exec_err);

    if (!concat_list_path.empty()) {
        std::error_code ec;
        std::filesystem::remove(concat_list_path, ec);
    }

    if (result.exit_code != 0) {
        result.ok = false;
        result.error_message = exec_err.empty() ? "ffmpeg export failed" : exec_err;
        return result;
    }

    if (request.write_sidecar && !result.sidecar_path.empty()) {
        const nlohmann::json sidecar = build_sidecar_json(request);
        if (!result.sidecar_path.parent_path().empty()) {
            std::error_code ec;
            std::filesystem::create_directories(result.sidecar_path.parent_path(), ec);
        }
        std::ofstream sidecar_ofs(result.sidecar_path, std::ios::binary | std::ios::trunc);
        if (!sidecar_ofs.is_open()) {
            result.ok = false;
            result.error_message = "Export media succeeded but failed to write .tc.json sidecar: " +
                                   result.sidecar_path.string();
            return result;
        }
        const std::string dump = sidecar.dump(2);
        sidecar_ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
        if (!sidecar_ofs.good()) {
            result.ok = false;
            result.error_message = "Failed flushing .tc.json sidecar file";
            return result;
        }
    }

    result.ok = true;
    return result;
}

} // namespace obs_pro_replay
