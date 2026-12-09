#pragma once

#include "core/master-clock.hpp"
#include "ingest/encoder-profile.hpp"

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

class SessionStore;

enum class ChunkContainerFormat {
    /// Raw elementary payload write (Phase 1 compatibility default).
    Raw,
    /// Real 188-byte MPEG-TS container with PAT/PMT + PES + 90kHz PTS + RAI keyframes.
    MpegTs,
    /// Real ISO BMFF Fragmented MP4 (ftyp + moov + per-packet moof/mdat).
    FragmentedMp4
};

enum class PacketMediaType {
    Video,
    Audio
};

[[nodiscard]] const char *chunk_container_format_name(ChunkContainerFormat fmt) noexcept;

struct FrameIndexEntry {
    uint32_t camera_id = 1;
    uint64_t chunk_id = 0;
    uint64_t frame_seq = 0;
    uint64_t byte_offset = 0;
    uint32_t byte_size = 0;
    int64_t master_pts_ns = 0;
    SmpteTimecode timecode{};
    bool is_keyframe = false;
    PacketMediaType media_type = PacketMediaType::Video;
};

struct ChunkMetadata {
    uint32_t camera_id = 1;
    uint64_t chunk_id = 0;
    std::filesystem::path file_path;
    std::filesystem::path index_file_path;
    ChunkContainerFormat container = ChunkContainerFormat::Raw;
    int64_t start_pts_ns = 0;
    int64_t end_pts_ns = 0;
    uint64_t total_bytes = 0;
    uint64_t first_frame_seq = 0;
    uint64_t last_frame_seq = 0;
    uint32_t frame_count = 0;
    uint32_t keyframe_count = 0;
    uint32_t ref_count = 0;
    bool pinned = false;
};

struct EncodedPacket {
    int64_t master_pts_ns = 0;
    int64_t dts_ns = 0;
    SmpteTimecode timecode{};
    bool is_keyframe = false;
    PacketMediaType media_type = PacketMediaType::Video;
    std::span<const uint8_t> data{};
};

/// Thread-safe in-memory & disk-persistable frame-level index mapping:
///   Byte Offset <-> Master PTS <-> SMPTE Timecode
class ChunkIndex {
public:
    void append_entry(const FrameIndexEntry &entry);
    void register_chunk(const ChunkMetadata &meta);
    void update_chunk_tail(
        uint64_t chunk_id,
        int64_t end_pts_ns,
        uint64_t total_bytes,
        uint64_t last_frame_seq,
        uint32_t frame_count,
        uint32_t keyframe_count = 0);

    /// Remove a chunk and all of its FrameIndexEntry records (used on ring-buffer eviction).
    /// Returns the evicted ChunkMetadata if found.
    std::optional<ChunkMetadata> evict_oldest_chunk();

    /// Remove the oldest unpinned chunk (ref_count == 0 && !pinned), skipping exclude_chunk_id.
    /// Pinned chunks are immune to ring-buffer eviction until their ref_count returns to 0.
    std::optional<ChunkMetadata> evict_oldest_unpinned_chunk(uint64_t exclude_chunk_id = 0);

    /// Pinned chunk reference counting helpers.
    bool set_chunk_ref_count(uint64_t chunk_id, uint32_t ref_count);
    bool pin_chunk(uint64_t chunk_id);
    bool unpin_chunk(uint64_t chunk_id);
    [[nodiscard]] bool is_chunk_pinned(uint64_t chunk_id) const;
    [[nodiscard]] uint32_t chunk_ref_count(uint64_t chunk_id) const;
    [[nodiscard]] size_t pinned_chunk_count() const;
    [[nodiscard]] size_t unpinned_chunk_count() const;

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

    /// Return all entries overlapping [start_pts_ns, end_pts_ns].
    [[nodiscard]] std::vector<FrameIndexEntry> entries_in_range(
        int64_t start_pts_ns,
        int64_t end_pts_ns) const;

    /// Return all entries belonging to a specific chunk.
    [[nodiscard]] std::vector<FrameIndexEntry> entries_for_chunk(uint64_t chunk_id) const;

    /// Return all chunks overlapping [start_pts_ns, end_pts_ns].
    [[nodiscard]] std::vector<ChunkMetadata> chunks_in_range(
        int64_t start_pts_ns,
        int64_t end_pts_ns) const;

    [[nodiscard]] std::optional<ChunkMetadata> get_chunk(uint64_t chunk_id) const;
    [[nodiscard]] std::vector<ChunkMetadata> chunks_snapshot() const;

    /// Persist a chunk's frame/keyframe index (Byte Offset <-> Master PTS <-> SMPTE TC) to JSON on disk.
    bool save_chunk_index_json(uint64_t chunk_id, const std::filesystem::path &path) const;

    /// Load a persisted chunk index JSON file back into this ChunkIndex.
    bool load_chunk_index_json(const std::filesystem::path &path);

private:
    mutable std::shared_mutex mutex_;
    std::deque<FrameIndexEntry> entries_;
    std::deque<ChunkMetadata> chunks_;
};

struct ChunkWriterConfig {
    uint32_t camera_id = 1;
    std::filesystem::path output_directory;
    std::string chunk_prefix = "cam1_chunk_";
    std::string chunk_extension = ".ts";
    ChunkContainerFormat container = ChunkContainerFormat::Raw;
    VideoCodec video_codec = VideoCodec::H264;
    AudioCodecMode audio_codec = AudioCodecMode::Aac;
    uint32_t video_width = 1920;
    uint32_t video_height = 1080;
    uint32_t fps_num = 60;
    uint32_t fps_den = 1;
    double chunk_duration_sec = 2.0;
    size_t max_ring_chunks = 60;
    bool write_to_disk = true;
    bool persist_index = false;
};

/// Fixed-duration segmented chunk writer supporting Raw, MPEG-TS (.ts), and Fragmented MP4 (.fmp4)
/// with ring-buffer eviction and frame-level Keyframe ChunkIndex persistence.
class ChunkWriter {
public:
    ChunkWriter(ChunkWriterConfig config, ChunkIndex *shared_index = nullptr);
    ~ChunkWriter();

    ChunkWriter(const ChunkWriter &) = delete;
    ChunkWriter &operator=(const ChunkWriter &) = delete;

    [[nodiscard]] const ChunkWriterConfig &config() const noexcept { return config_; }
    [[nodiscard]] ChunkIndex &index() noexcept { return *index_; }
    [[nodiscard]] const ChunkIndex &index() const noexcept { return *index_; }

    /// Append an encoded video or audio packet. Automatically opens/rotates fixed-duration chunks,
    /// muxes container headers/packets when configured, and evicts oldest chunks beyond max_ring_chunks.
    FrameIndexEntry write_packet(const EncodedPacket &packet);

    /// Flush & close current chunk file cleanly (and persist .idx.json if enabled).
    void flush();

    /// Attach a SessionStore for SQLite WAL chunk persistence and pinned chunk ref-count protection.
    void attach_session_store(SessionStore *store, std::string session_id);

    /// Re-run ring-buffer eviction (e.g. after an Event is deleted or unpinned, freeing ref_count == 0 chunks).
    size_t reclaim_unpinned_chunks();

    [[nodiscard]] uint64_t current_chunk_id() const noexcept { return current_chunk_id_; }
    [[nodiscard]] uint64_t evicted_chunk_count() const noexcept { return evicted_chunk_count_; }

private:
    void open_new_chunk(int64_t start_pts_ns);
    void close_current_file();
    size_t enforce_ring_bounds();
    void sync_chunk_to_store(uint64_t chunk_id);

    void write_raw_bytes(std::span<const uint8_t> bytes);
    void write_mpegts_pat_pmt();
    void write_mpegts_pes_packet(const EncodedPacket &packet);
    void write_fmp4_init_segment();
    void write_fmp4_media_fragment(const EncodedPacket &packet);

    ChunkWriterConfig config_;
    ChunkIndex owned_index_;
    ChunkIndex *index_ = nullptr;

    std::ofstream current_stream_;
    uint64_t current_chunk_id_ = 0;
    int64_t current_chunk_start_pts_ns_ = 0;
    uint64_t current_chunk_bytes_ = 0;
    uint32_t current_chunk_frames_ = 0;
    uint32_t current_chunk_keyframes_ = 0;
    bool has_open_chunk_ = false;
    std::filesystem::path current_index_path_;

    uint8_t ts_cc_pat_ = 0;
    uint8_t ts_cc_pmt_ = 0;
    uint8_t ts_cc_video_ = 0;
    uint8_t ts_cc_audio_ = 0;
    uint32_t fmp4_moof_seq_ = 0;

    uint64_t next_frame_seq_ = 1;
    uint64_t evicted_chunk_count_ = 0;

    SessionStore *session_store_ = nullptr;
    std::string session_id_;
};

} // namespace obs_pro_replay
