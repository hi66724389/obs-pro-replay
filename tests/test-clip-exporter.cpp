#include "automation/clip-exporter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace obs_pro_replay {
namespace {

class ExporterTempDir {
public:
    explicit ExporterTempDir(const std::string &suffix) {
        path_ = std::filesystem::temp_directory_path() / ("obs_pro_replay_export_test_" + suffix);
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }
    ~ExporterTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

bool has_arg_pair(const std::vector<std::string> &args, const std::string &flag, const std::string &value) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == flag && args[i + 1] == value) {
            return true;
        }
    }
    return false;
}

TEST(ClipExporterTest, MovAndMxfTmcdArgumentsAndSidecarJsonSchema) {
    ExporterTempDir dir("args_and_sidecar");

    const auto start_tc = SmpteTimecode::parse("10:00:00;00");
    ASSERT_TRUE(start_tc.has_value());
    MasterClock clock(
        MasterClockConfig{
            .frame_rate = FrameRate::fps_59_94_df(),
            .start_mode = TimecodeStartMode::Custom,
            .custom_start_tc = *start_tc,
            .session_id = "match-finals-01",
        },
        []() { return 0LL; });

    std::vector<std::string> captured_args;
    ClipExporter exporter(&clock, [&](const std::vector<std::string> &args, std::string &) {
        captured_args = args;
        return 0;
    });

    const int64_t in_pts = clock.pts_ns_for_frame(120);  // +2s -> 10:00:02;00
    const int64_t out_pts = clock.pts_ns_for_frame(420); // +7s -> 10:00:07;00

    ExportRequest mov_req{};
    mov_req.container = ExportContainer::Mov;
    mov_req.output_path = dir.path() / "goal_cam1.mov";
    mov_req.segments = {
        ExportSegment{
            .camera_id = 1,
            .label = "Goal Wide",
            .in_pts_ns = in_pts,
            .out_pts_ns = out_pts,
            .input_files = {dir.path() / "cam1_chunk_000001.ts"},
        },
    };
    mov_req.cameras = {
        CameraTimecodeInfo{.camera_id = 1, .camera_name = "CAM1", .start_epoch_ms = 1765249200000LL, .sync_offset_ms = 0},
        CameraTimecodeInfo{.camera_id = 2, .camera_name = "CAM2", .start_epoch_ms = 1765249200000LL, .sync_offset_ms = -35},
    };
    mov_req.events = {
        EventMarker{
            .id = "evt-1",
            .label = "First Blood",
            .category = "kill",
            .pts_ns = clock.pts_ns_for_frame(240),
            .camera_id = 1,
            .metadata = {{"player", "P1"}},
        },
    };

    const ExportResult mov_res = exporter.export_clip(mov_req);
    ASSERT_TRUE(mov_res.ok) << mov_res.error_message;
    EXPECT_TRUE(mov_res.tmcd_embedded);
    EXPECT_EQ(mov_res.start_timecode.to_string(), "10:00:02;00");
    EXPECT_TRUE(has_arg_pair(captured_args, "-timecode", "10:00:02;00"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-metadata", "timecode=10:00:02;00"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-write_tmcd", "on"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-f", "mov"));

    // Verify .tc.json sidecar exists and contains all required metadata fields
    ASSERT_TRUE(std::filesystem::exists(mov_res.sidecar_path));
    EXPECT_EQ(mov_res.sidecar_path.filename().string(), "goal_cam1.tc.json");
    std::ifstream ifs(mov_res.sidecar_path);
    nlohmann::json sidecar;
    ifs >> sidecar;

    EXPECT_EQ(sidecar["session_id"], "match-finals-01");
    EXPECT_EQ(sidecar["container"], "mov");
    EXPECT_TRUE(sidecar["tmcd_embedded"].get<bool>());
    EXPECT_TRUE(sidecar["drop_frame"].get<bool>());
    EXPECT_EQ(sidecar["fps"]["num"], 60000);
    EXPECT_EQ(sidecar["fps"]["den"], 1001);
    EXPECT_EQ(sidecar["start_timecode"], "10:00:02;00");
    ASSERT_EQ(sidecar["cameras"].size(), 2u);
    EXPECT_EQ(sidecar["cameras"][0]["start_epoch_ms"], 1765249200000LL);
    EXPECT_EQ(sidecar["cameras"][1]["sync_offset_ms"], -35);
    ASSERT_EQ(sidecar["events"].size(), 1u);
    EXPECT_EQ(sidecar["events"][0]["label"], "First Blood");
    EXPECT_EQ(sidecar["events"][0]["timecode"], "10:00:04;00");

    // Verify MXF Highlight merge (multiple segments -> concat demuxer + MXF OP1a + tmcd)
    ExportRequest mxf_req = mov_req;
    mxf_req.container = ExportContainer::Mxf;
    mxf_req.output_path = dir.path() / "highlight_reel.mxf";
    mxf_req.segments.push_back(ExportSegment{
        .camera_id = 2,
        .label = "Goal Tight",
        .in_pts_ns = out_pts,
        .out_pts_ns = clock.pts_ns_for_frame(600),
        .input_files = {dir.path() / "cam2_chunk_000002.ts"},
    });

    const ExportResult mxf_res = exporter.export_clip(mxf_req);
    ASSERT_TRUE(mxf_res.ok) << mxf_res.error_message;
    EXPECT_TRUE(mxf_res.tmcd_embedded);
    EXPECT_TRUE(has_arg_pair(captured_args, "-f", "concat"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-f", "mxf"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-timecode", "10:00:02;00"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-c:a", "pcm_s16le"));
    EXPECT_TRUE(has_arg_pair(captured_args, "-ar", "48000"));

    std::ifstream mxf_sidecar_in(mxf_res.sidecar_path);
    nlohmann::json mxf_sidecar;
    mxf_sidecar_in >> mxf_sidecar;
    EXPECT_TRUE(mxf_sidecar["is_highlight_merge"].get<bool>());
    EXPECT_EQ(mxf_sidecar["segments"].size(), 2u);
}

TEST(ClipExporterTest, RealFfmpegMovAndMxfTmcdEndToEnd) {
    // Check if local ffmpeg & ffprobe are available on PATH
    if (std::system("ffmpeg -version >nul 2>&1") != 0 || std::system("ffprobe -version >nul 2>&1") != 0) {
        GTEST_SKIP() << "Local ffmpeg/ffprobe not installed on PATH";
    }

    ExporterTempDir dir("real_ffmpeg_tmcd");
    const auto input_ts = dir.path() / "synthetic_input.ts";

    // Generate a tiny 0.5-second 30fps H.264 + AAC test clip
    const std::string gen_cmd =
        "ffmpeg -y -hide_banner -loglevel error "
        "-f lavfi -i color=c=blue:s=320x180:r=30:d=0.5 "
        "-f lavfi -i anullsrc=r=48000:cl=stereo -t 0.5 "
        "-c:v libx264 -pix_fmt yuv420p -c:a aac -f mpegts \"" +
        input_ts.string() + "\"";
    ASSERT_EQ(std::system(gen_cmd.c_str()), 0);
    ASSERT_TRUE(std::filesystem::exists(input_ts));

    const auto custom_tc = SmpteTimecode::parse("01:23:45:00");
    ASSERT_TRUE(custom_tc.has_value());
    MasterClock clock(
        MasterClockConfig{
            .frame_rate = FrameRate::fps_30(),
            .start_mode = TimecodeStartMode::Custom,
            .custom_start_tc = *custom_tc,
            .session_id = "e2e-tmcd-session",
        },
        []() { return 0LL; });

    ClipExporter exporter(&clock);

    // 1. Export real MOV with embedded QuickTime tmcd track
    ExportRequest mov_req{};
    mov_req.container = ExportContainer::Mov;
    mov_req.output_path = dir.path() / "e2e_clip.mov";
    mov_req.segments = {
        ExportSegment{
            .camera_id = 1,
            .label = "E2E MOV",
            .in_pts_ns = 0,
            .out_pts_ns = 500'000'000LL,
            .input_files = {input_ts},
        },
    };
    const auto mov_res = exporter.export_clip(mov_req);
    ASSERT_TRUE(mov_res.ok) << mov_res.error_message;
    ASSERT_TRUE(std::filesystem::exists(mov_res.output_path));
    ASSERT_TRUE(std::filesystem::exists(mov_res.sidecar_path));

    const auto mov_probe_out = dir.path() / "mov_probe.txt";
    const std::string mov_probe_cmd =
        "ffprobe -v error -show_streams -show_format \"" + mov_res.output_path.string() + "\" > \"" +
        mov_probe_out.string() + "\"";
    ASSERT_EQ(std::system(mov_probe_cmd.c_str()), 0);
    std::ifstream mov_probe_in(mov_probe_out);
    const std::string mov_probe_txt((std::istreambuf_iterator<char>(mov_probe_in)), std::istreambuf_iterator<char>());
    EXPECT_NE(mov_probe_txt.find("tmcd"), std::string::npos);
    EXPECT_NE(mov_probe_txt.find("01:23:45:00"), std::string::npos);

    // 2. Export real MXF with embedded SMPTE timecode metadata
    ExportRequest mxf_req = mov_req;
    mxf_req.container = ExportContainer::Mxf;
    mxf_req.output_path = dir.path() / "e2e_clip.mxf";
    const auto mxf_res = exporter.export_clip(mxf_req);
    ASSERT_TRUE(mxf_res.ok) << mxf_res.error_message;
    ASSERT_TRUE(std::filesystem::exists(mxf_res.output_path));
    ASSERT_TRUE(std::filesystem::exists(mxf_res.sidecar_path));

    const auto mxf_probe_out = dir.path() / "mxf_probe.txt";
    const std::string mxf_probe_cmd =
        "ffprobe -v error -show_streams -show_format \"" + mxf_res.output_path.string() + "\" > \"" +
        mxf_probe_out.string() + "\"";
    ASSERT_EQ(std::system(mxf_probe_cmd.c_str()), 0);
    std::ifstream mxf_probe_in(mxf_probe_out);
    const std::string mxf_probe_txt((std::istreambuf_iterator<char>(mxf_probe_in)), std::istreambuf_iterator<char>());
    EXPECT_NE(mxf_probe_txt.find("01:23:45:00"), std::string::npos);
}

} // namespace
} // namespace obs_pro_replay
