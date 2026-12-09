#pragma once

#include "core/master-clock.hpp"

#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <vector>

namespace obs_pro_replay {

struct FrameIndexEntry {
    uint64_t chunk_id = 0;
    uint64_t frame_seq = 0;
    uint64_t byte_offset = 0;
    uint32_t byte_size = 0;
    int64_t master_pts_ns = 0;
    SmpteTimecode timecode{};
    bool is_keyframe = false;
};

struct ChunkMetadata {
    uint64_t chunk_id = 0;
    std::filesystem::path file_path;
    int64_t start_pts_ns = 0;
    int64_t end_pts_ns = 0;
    uint64_t total_bytes = 0;
    uint64_t first_frame_seq = 0;
    uint64_t last_frame_seq = 0;
    uint32_t frame_count = 0;
};

struct EncodedPacket {
    int64_t master_pts_ns = 0;
    SmpteTimecode timecode{};
    bool is_keyframe = false;
    std::span<const uint8_t> data{};
};

/// Thread-safe in-memory frame-level index mapping:
///   Byte Offset <-> Master PTS <-> SMPTE Timecode
class ChunkIndex {
public:
    void append_entry(const FrameIndexEntry &entry);
    void register_chunk(const ChunkMetadata &meta);
    void update_chunk_tail(uint64_t chunk_id, int64_t end_pts_ns, uint64_t total_bytes, uint64_t last_frame_seq, uint32_t frame_count);

    /// Remove a chunk and all of its FrameIndexEntry records (used on ring-buffer eviction).
    /// Returns the evicted ChunkMetadata if found.
    std::optional<ChunkMetadata> evict_oldest_chunk();

    void clear();

    [[nodiscard]] size_t total_frames() const;
    [[nodiscard]] size_t active_chunk_count() const;
    [[nodiscard]] bool empty() const;

    [[nodiscard]] std::optional<int64_t> earliest_pts_ns() const;
    [[nodiscard]] std::optional<int64_t> latest_pts_ns() const;
    [[nodiscard]] std::optional<FrameIndexEntry> first_frame() const;
    [[nodiscard]] std::optional<FrameIndexEntry> last_frame() const;

    /// Lookup by Master PTS (returns frame with largest PTS <= target, or earliest frame if target < earliest).
    [[nodiscard]] std::optional<FrameIndexEntry> find_by_pts(int64_t pts_ns) const;

    /// Lookup by exact SMPTE timecode.
    [[nodiscard]] std::optional<FrameIndexEntry> find_by_timecode(const SmpteTimecode &tc) const;

    /// Lookup by chunk_id and byte_offset (matches frame covering [byte_offset, byte_offset + byte_size)).
    [[nodiscard]] std::optional<FrameIndexEntry> find_by_byte_offset(
        uint64_t chunk_id,
        uint64_t byte_offset) const;

    /// Find the nearest keyframe at or before target PTS (required to start decoding for GOP seek).
    [[nodiscard]] std::optional<FrameIndexEntry> find_preceding_keyframe(int64_t pts_ns) const;

    /// Lookup by frame sequence number.
    [[nodiscard]] std::optional<FrameIndexEntry> find_by_frame_seq(uint64_t frame_seq) const;

    /// Step +/- delta frames relative to current_frame_seq, clamped to ring-buffer bounds.
    [[nodiscard]] std::optional<FrameIndexEntry> step_frame(
        uint64_t current_frame_seq,
        int64_t delta) const;

    [[nodiscard]] std::optional<ChunkMetadata> get_chunk(uint64_t chunk_id) const;
    [[nodiscard]] std::vector<ChunkMetadata> chunks_snapshot() const;

private:
    mutable std::shared_mutex mutex_;
    std::deque<FrameIndexEntry> entries_;
    std::deque<ChunkMetadata> chunks_;
};

struct ChunkWriterConfig {
    std::filesystem::path output_directory;
    std::string chunk_prefix = "cam1_chunk_";
    std::string chunk_extension = ".ts";
    double chunk_duration_sec = 2.0;
    size_t max_ring_chunks = 60;
    bool write_to_disk = true;
};

/// Fixed-duration segmented chunk writer with ring-buffer eviction and frame-level ChunkIndex.
class ChunkWriter {
public:
    ChunkWriter(ChunkWriterConfig config, ChunkIndex *shared_index = nullptr);
    ~ChunkWriter();

    ChunkWriter(const ChunkWriter &) = delete;
    ChunkWriter &operator=(const ChunkWriter &) = delete;

    [[nodiscard]] const ChunkWriterConfig &config() const noexcept { return config_; }
    [[nodiscard]] ChunkIndex &index() noexcept { return *index_; }
    [[nodiscard]] const ChunkIndex &index() const noexcept { return *index_; }

    /// Append an encoded packet. Automatically opens/rotates fixed-duration chunks
    /// and evicts oldest chunks beyond max_ring_chunks.
    FrameIndexEntry write_packet(const EncodedPacket &packet);

    /// Flush & close current chunk file cleanly.
    void flush();

    [[nodiscard]] uint64_t current_chunk_id() const noexcept { return current_chunk_id_; }
    [[nodiscard]] uint64_t evicted_chunk_count() const noexcept { return evicted_chunk_count_; }

private:
    void open_new_chunk(int64_t start_pts_ns);
    void close_current_file();
    void enforce_ring_bounds();

    ChunkWriterConfig config_;
    ChunkIndex owned_index_;
    ChunkIndex *index_ = nullptr;

    std::ofstream current_stream_;
    uint64_t current_chunk_id_ = 0;
    int64_t current_chunk_start_pts_ns_ = 0;
    uint64_t current_chunk_bytes_ = 0;
    uint32_t current_chunk_frames_ = 0;
    bool has_open_chunk_ = false;

    uint64_t next_frame_seq_ = 1;
    uint64_t evicted_chunk_count_ = 0;
};

} // namespace obs_pro_replay
