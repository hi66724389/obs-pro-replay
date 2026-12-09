#include "ingest/chunk-writer.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace obs_pro_replay {
namespace {

class TempDirGuard {
public:
    explicit TempDirGuard(std::string suffix) {
        path_ = std::filesystem::temp_directory_path() / ("obs_pro_replay_test_" + suffix);
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

TEST(ChunkWriterTest, FrameLevelIndexAndRingBufferBoundaryEviction) {
    TempDirGuard dir("chunk_ring");
    constexpr int64_t kFrameDurNs = 100'000'000LL; // 10 fps synthetic for clean 1s chunks

    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    ChunkWriterConfig cfg{};
    cfg.output_directory = dir.path();
    cfg.chunk_duration_sec = 1.0; // 10 frames per chunk
    cfg.max_ring_chunks = 3;      // retain latest 3 chunks only
    cfg.write_to_disk = true;

    ChunkWriter writer(cfg);
    const std::vector<uint8_t> kf_bytes(256, 0xAA);
    const std::vector<uint8_t> pf_bytes(128, 0x55);

    // Write 50 frames (5 seconds -> 5 chunks total; chunks 1 & 2 should be evicted)
    for (int i = 0; i < 50; ++i) {
        const int64_t pts = i * kFrameDurNs;
        const bool is_kf = (i % 5 == 0);
        writer.write_packet(EncodedPacket{
            .master_pts_ns = pts,
            .timecode = clock.pts_to_timecode(pts),
            .is_keyframe = is_kf,
            .data = is_kf ? std::span<const uint8_t>(kf_bytes) : std::span<const uint8_t>(pf_bytes),
        });
    }
    writer.flush();

    EXPECT_EQ(writer.current_chunk_id(), 5u);
    EXPECT_EQ(writer.evicted_chunk_count(), 2u);
    EXPECT_EQ(writer.index().active_chunk_count(), 3u);
    EXPECT_EQ(writer.index().total_frames(), 30u); // Chunks 3, 4, 5 -> 30 frames

    // Evicted chunk files must be deleted from disk; active chunks must exist
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "cam1_chunk_000001.ts"));
    EXPECT_FALSE(std::filesystem::exists(dir.path() / "cam1_chunk_000002.ts"));
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "cam1_chunk_000003.ts"));
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "cam1_chunk_000004.ts"));
    EXPECT_TRUE(std::filesystem::exists(dir.path() / "cam1_chunk_000005.ts"));

    // Ring buffer boundaries: earliest frame is i=20 (2.0s), latest is i=49 (4.9s)
    EXPECT_EQ(writer.index().earliest_pts_ns(), 20 * kFrameDurNs);
    EXPECT_EQ(writer.index().latest_pts_ns(), 49 * kFrameDurNs);

    // Bidirectional lookup: PTS -> Byte Offset -> Timecode -> PTS
    const int64_t target_pts = 33 * kFrameDurNs; // chunk 4, local frame 3 (non-keyframe; preceding kf is i=30)
    const auto by_pts = writer.index().find_by_pts(target_pts);
    ASSERT_TRUE(by_pts.has_value());
    EXPECT_EQ(by_pts->chunk_id, 4u);
    EXPECT_EQ(by_pts->master_pts_ns, target_pts);
    EXPECT_EQ(by_pts->timecode.to_string(), "00:00:03:03");
    EXPECT_FALSE(by_pts->is_keyframe);

    const auto by_offset = writer.index().find_by_byte_offset(by_pts->chunk_id, by_pts->byte_offset);
    ASSERT_TRUE(by_offset.has_value());
    EXPECT_EQ(by_offset->frame_seq, by_pts->frame_seq);

    const auto by_tc = writer.index().find_by_timecode(by_pts->timecode);
    ASSERT_TRUE(by_tc.has_value());
    EXPECT_EQ(by_tc->byte_offset, by_pts->byte_offset);

    const auto kf = writer.index().find_preceding_keyframe(target_pts);
    ASSERT_TRUE(kf.has_value());
    EXPECT_TRUE(kf->is_keyframe);
    EXPECT_EQ(kf->master_pts_ns, 30 * kFrameDurNs);

    // Frame stepping clamps cleanly at ring boundaries
    const auto first = writer.index().first_frame();
    const auto last = writer.index().last_frame();
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(writer.index().step_frame(first->frame_seq, -5)->frame_seq, first->frame_seq);
    EXPECT_EQ(writer.index().step_frame(last->frame_seq, +5)->frame_seq, last->frame_seq);
}

TEST(ChunkWriterTest, RealMpegTsAndFragmentedMp4WithPersistedKeyframeIndex) {
    TempDirGuard dir("chunk_real_containers");
    constexpr int64_t kFrameDurNs = 20'000'000LL; // 50 fps

    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate::fps_50(), .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    // 1. Real MPEG-TS chunk + persisted .idx.json
    ChunkWriterConfig ts_cfg{};
    ts_cfg.camera_id = 2;
    ts_cfg.output_directory = dir.path();
    ts_cfg.chunk_prefix = "cam2_ts_";
    ts_cfg.chunk_extension = ".ts";
    ts_cfg.container = ChunkContainerFormat::MpegTs;
    ts_cfg.chunk_duration_sec = 1.0;
    ts_cfg.max_ring_chunks = 4;
    ts_cfg.write_to_disk = true;
    ts_cfg.persist_index = true;

    ChunkWriter ts_writer(ts_cfg);
    const std::vector<uint8_t> nal_idr = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21};
    const std::vector<uint8_t> nal_p = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x12, 0x34};
    for (int i = 0; i < 15; ++i) {
        const int64_t pts = i * kFrameDurNs;
        const bool kf = (i % 5 == 0);
        ts_writer.write_packet(EncodedPacket{
            .master_pts_ns = pts,
            .timecode = clock.pts_to_timecode(pts),
            .is_keyframe = kf,
            .media_type = PacketMediaType::Video,
            .data = kf ? std::span<const uint8_t>(nal_idr) : std::span<const uint8_t>(nal_p),
        });
    }
    ts_writer.flush();

    const auto ts_path = dir.path() / "cam2_ts_000001.ts";
    const auto idx_path = dir.path() / "cam2_ts_000001.ts.idx.json";
    ASSERT_TRUE(std::filesystem::exists(ts_path));
    ASSERT_TRUE(std::filesystem::exists(idx_path));

    // Verify 188-byte alignment and 0x47 sync byte on every TS packet
    const auto file_size = std::filesystem::file_size(ts_path);
    EXPECT_GT(file_size, 0u);
    EXPECT_EQ(file_size % 188u, 0u);

    std::ifstream ts_in(ts_path, std::ios::binary);
    std::vector<uint8_t> ts_bytes(file_size);
    ts_in.read(reinterpret_cast<char *>(ts_bytes.data()), static_cast<std::streamsize>(file_size));
    for (size_t off = 0; off < ts_bytes.size(); off += 188u) {
        EXPECT_EQ(ts_bytes[off], 0x47u);
    }

    // Reload persisted .idx.json into a fresh ChunkIndex and verify Byte Offset <-> PTS <-> TC
    ChunkIndex reloaded;
    ASSERT_TRUE(reloaded.load_chunk_index_json(idx_path));
    EXPECT_EQ(reloaded.total_frames(), 15u);
    const auto kf10 = reloaded.find_preceding_keyframe(12 * kFrameDurNs);
    ASSERT_TRUE(kf10.has_value());
    EXPECT_TRUE(kf10->is_keyframe);
    EXPECT_EQ(kf10->master_pts_ns, 10 * kFrameDurNs);
    EXPECT_EQ(kf10->timecode.to_string(), "00:00:00:10");
    EXPECT_EQ(kf10->byte_offset % 188u, 0u);

    // 2. Real Fragmented MP4 chunk (.fmp4)
    ChunkWriterConfig mp4_cfg{};
    mp4_cfg.camera_id = 3;
    mp4_cfg.output_directory = dir.path();
    mp4_cfg.chunk_prefix = "cam3_frag_";
    mp4_cfg.chunk_extension = ".fmp4";
    mp4_cfg.container = ChunkContainerFormat::FragmentedMp4;
    mp4_cfg.chunk_duration_sec = 2.0;
    mp4_cfg.max_ring_chunks = 4;
    mp4_cfg.write_to_disk = true;
    mp4_cfg.persist_index = true;

    ChunkWriter mp4_writer(mp4_cfg);
    mp4_writer.write_packet(EncodedPacket{
        .master_pts_ns = 0,
        .timecode = clock.pts_to_timecode(0),
        .is_keyframe = true,
        .media_type = PacketMediaType::Video,
        .data = nal_idr,
    });
    mp4_writer.flush();

    const auto mp4_path = dir.path() / "cam3_frag_000001.fmp4";
    ASSERT_TRUE(std::filesystem::exists(mp4_path));
    std::ifstream mp4_in(mp4_path, std::ios::binary);
    std::string mp4_buf((std::istreambuf_iterator<char>(mp4_in)), std::istreambuf_iterator<char>());
    EXPECT_NE(mp4_buf.find("ftyp"), std::string::npos);
    EXPECT_NE(mp4_buf.find("moov"), std::string::npos);
    EXPECT_NE(mp4_buf.find("moof"), std::string::npos);
    EXPECT_NE(mp4_buf.find("mdat"), std::string::npos);
}

} // namespace
} // namespace obs_pro_replay
