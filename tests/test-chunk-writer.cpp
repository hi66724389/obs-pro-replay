#include "ingest/chunk-writer.hpp"

#include <gtest/gtest.h>

#include <filesystem>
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

} // namespace
} // namespace obs_pro_replay
