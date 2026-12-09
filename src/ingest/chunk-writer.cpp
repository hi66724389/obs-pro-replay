#include "ingest/chunk-writer.hpp"

#include "core/session-store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <fstream>
#include <stdexcept>

namespace obs_pro_replay {

namespace {

constexpr int64_t kNanosecondsPerSecond = 1'000'000'000LL;
constexpr size_t kTsPacketSize = 188;
constexpr uint16_t kTsPidPat = 0x0000;
constexpr uint16_t kTsPidPmt = 0x1000;
constexpr uint16_t kTsPidVideo = 0x0100;
constexpr uint16_t kTsPidAudio = 0x0101;

uint32_t mpeg2_crc32(const uint8_t *data, size_t len) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 0x80000000u) != 0u) {
                crc = (crc << 1) ^ 0x04C11DB7u;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

uint64_t ns_to_90khz(int64_t pts_ns) noexcept {
    const int64_t clamped = pts_ns < 0 ? 0 : pts_ns;
    // Split to avoid overflow: (sec * 90000) + ((rem_ns * 90000) / 1e9)
    const uint64_t sec = static_cast<uint64_t>(clamped / kNanosecondsPerSecond);
    const uint64_t rem = static_cast<uint64_t>(clamped % kNanosecondsPerSecond);
    const uint64_t ticks = sec * 90'000ULL + (rem * 90'000ULL) / static_cast<uint64_t>(kNanosecondsPerSecond);
    return ticks & ((1ULL << 33) - 1ULL);
}

void write_pes_pts_5bytes(uint8_t *dst, uint8_t prefix_nibble, uint64_t pts_90khz) noexcept {
    dst[0] = static_cast<uint8_t>(((prefix_nibble & 0x0Fu) << 4) | (((pts_90khz >> 30) & 0x07u) << 1) | 0x01u);
    dst[1] = static_cast<uint8_t>((pts_90khz >> 22) & 0xFFu);
    dst[2] = static_cast<uint8_t>((((pts_90khz >> 15) & 0x7Fu) << 1) | 0x01u);
    dst[3] = static_cast<uint8_t>((pts_90khz >> 7) & 0xFFu);
    dst[4] = static_cast<uint8_t>((((pts_90khz) & 0x7Fu) << 1) | 0x01u);
}

void append_be16(std::vector<uint8_t> &buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void append_be32(std::vector<uint8_t> &buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void append_be64(std::vector<uint8_t> &buf, uint64_t v) {
    append_be32(buf, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
    append_be32(buf, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

void append_fourcc(std::vector<uint8_t> &buf, const char fourcc[4]) {
    buf.push_back(static_cast<uint8_t>(fourcc[0]));
    buf.push_back(static_cast<uint8_t>(fourcc[1]));
    buf.push_back(static_cast<uint8_t>(fourcc[2]));
    buf.push_back(static_cast<uint8_t>(fourcc[3]));
}

std::vector<uint8_t> wrap_mp4_box(const char fourcc[4], const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> box;
    box.reserve(8 + payload.size());
    append_be32(box, static_cast<uint32_t>(8 + payload.size()));
    append_fourcc(box, fourcc);
    box.insert(box.end(), payload.begin(), payload.end());
    return box;
}

std::vector<uint8_t> wrap_mp4_full_box(
    const char fourcc[4],
    uint8_t version,
    uint32_t flags,
    const std::vector<uint8_t> &payload) {
    std::vector<uint8_t> full;
    full.reserve(4 + payload.size());
    full.push_back(version);
    full.push_back(static_cast<uint8_t>((flags >> 16) & 0xFFu));
    full.push_back(static_cast<uint8_t>((flags >> 8) & 0xFFu));
    full.push_back(static_cast<uint8_t>(flags & 0xFFu));
    full.insert(full.end(), payload.begin(), payload.end());
    return wrap_mp4_box(fourcc, full);
}

ChunkContainerFormat parse_container_format(std::string_view name) noexcept {
    if (name == "mpegts" || name == "ts") {
        return ChunkContainerFormat::MpegTs;
    }
    if (name == "fmp4") {
        return ChunkContainerFormat::FragmentedMp4;
    }
    return ChunkContainerFormat::Raw;
}

} // namespace

const char *chunk_container_format_name(ChunkContainerFormat fmt) noexcept {
    switch (fmt) {
    case ChunkContainerFormat::Raw:
        return "raw";
    case ChunkContainerFormat::MpegTs:
        return "mpegts";
    case ChunkContainerFormat::FragmentedMp4:
        return "fmp4";
    }
    return "raw";
}

// ---------------------------------------------------------------------------
// ChunkIndex
// ---------------------------------------------------------------------------

void ChunkIndex::append_entry(const FrameIndexEntry &entry) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    entries_.push_back(entry);
}

void ChunkIndex::register_chunk(const ChunkMetadata &meta) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    chunks_.push_back(meta);
}

void ChunkIndex::update_chunk_tail(
    uint64_t chunk_id,
    int64_t end_pts_ns,
    uint64_t total_bytes,
    uint64_t last_frame_seq,
    uint32_t frame_count,
    uint32_t keyframe_count) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto it = chunks_.rbegin(); it != chunks_.rend(); ++it) {
        if (it->chunk_id == chunk_id) {
            it->end_pts_ns = end_pts_ns;
            it->total_bytes = total_bytes;
            it->last_frame_seq = last_frame_seq;
            it->frame_count = frame_count;
            it->keyframe_count = keyframe_count;
            break;
        }
    }
}

std::optional<ChunkMetadata> ChunkIndex::evict_oldest_chunk() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (chunks_.empty()) {
        return std::nullopt;
    }
    const ChunkMetadata evicted = chunks_.front();
    chunks_.pop_front();

    std::erase_if(entries_, [&](const FrameIndexEntry &e) {
        return e.chunk_id == evicted.chunk_id;
    });
    return evicted;
}

std::optional<ChunkMetadata> ChunkIndex::evict_oldest_unpinned_chunk(uint64_t exclude_chunk_id) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto it = chunks_.begin(); it != chunks_.end(); ++it) {
        if (exclude_chunk_id != 0 && it->chunk_id == exclude_chunk_id) {
            continue;
        }
        if (it->pinned || it->ref_count > 0) {
            continue;
        }
        const ChunkMetadata evicted = *it;
        chunks_.erase(it);
        std::erase_if(entries_, [&](const FrameIndexEntry &e) {
            return e.chunk_id == evicted.chunk_id;
        });
        return evicted;
    }
    return std::nullopt;
}

bool ChunkIndex::set_chunk_ref_count(uint64_t chunk_id, uint32_t ref_count) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto &chunk : chunks_) {
        if (chunk.chunk_id == chunk_id) {
            chunk.ref_count = ref_count;
            chunk.pinned = (ref_count > 0);
            return true;
        }
    }
    return false;
}

bool ChunkIndex::pin_chunk(uint64_t chunk_id) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto &chunk : chunks_) {
        if (chunk.chunk_id == chunk_id) {
            ++chunk.ref_count;
            chunk.pinned = true;
            return true;
        }
    }
    return false;
}

bool ChunkIndex::unpin_chunk(uint64_t chunk_id) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto &chunk : chunks_) {
        if (chunk.chunk_id == chunk_id) {
            if (chunk.ref_count > 0) {
                --chunk.ref_count;
            }
            chunk.pinned = (chunk.ref_count > 0);
            return true;
        }
    }
    return false;
}

bool ChunkIndex::is_chunk_pinned(uint64_t chunk_id) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto &chunk : chunks_) {
        if (chunk.chunk_id == chunk_id) {
            return chunk.pinned || chunk.ref_count > 0;
        }
    }
    return false;
}

uint32_t ChunkIndex::chunk_ref_count(uint64_t chunk_id) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto &chunk : chunks_) {
        if (chunk.chunk_id == chunk_id) {
            return chunk.ref_count;
        }
    }
    return 0;
}

size_t ChunkIndex::pinned_chunk_count() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    size_t count = 0;
    for (const auto &chunk : chunks_) {
        if (chunk.pinned || chunk.ref_count > 0) {
            ++count;
        }
    }
    return count;
}

size_t ChunkIndex::unpinned_chunk_count() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    size_t count = 0;
    for (const auto &chunk : chunks_) {
        if (!chunk.pinned && chunk.ref_count == 0) {
            ++count;
        }
    }
    return count;
}

void ChunkIndex::clear() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    entries_.clear();
    chunks_.clear();
}

size_t ChunkIndex::total_frames() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return entries_.size();
}

size_t ChunkIndex::active_chunk_count() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return chunks_.size();
}

bool ChunkIndex::empty() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return entries_.empty();
}

std::optional<int64_t> ChunkIndex::earliest_pts_ns() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }
    return entries_.front().master_pts_ns;
}

std::optional<int64_t> ChunkIndex::latest_pts_ns() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }
    return entries_.back().master_pts_ns;
}

std::optional<FrameIndexEntry> ChunkIndex::first_frame() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }
    return entries_.front();
}

std::optional<FrameIndexEntry> ChunkIndex::last_frame() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }
    return entries_.back();
}

std::optional<FrameIndexEntry> ChunkIndex::find_by_pts(int64_t pts_ns) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }

    auto it = std::upper_bound(
        entries_.begin(),
        entries_.end(),
        pts_ns,
        [](int64_t value, const FrameIndexEntry &entry) { return value < entry.master_pts_ns; });

    if (it == entries_.begin()) {
        return entries_.front();
    }
    return *std::prev(it);
}

std::optional<FrameIndexEntry> ChunkIndex::find_by_timecode(const SmpteTimecode &tc) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto &entry : entries_) {
        if (entry.timecode == tc) {
            return entry;
        }
    }
    return std::nullopt;
}

std::optional<FrameIndexEntry> ChunkIndex::find_by_byte_offset(
    uint64_t chunk_id,
    uint64_t byte_offset) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto &entry : entries_) {
        if (entry.chunk_id != chunk_id) {
            continue;
        }
        if (byte_offset >= entry.byte_offset && byte_offset < entry.byte_offset + entry.byte_size) {
            return entry;
        }
    }
    return std::nullopt;
}

std::optional<FrameIndexEntry> ChunkIndex::find_preceding_keyframe(int64_t pts_ns) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }

    auto it = std::upper_bound(
        entries_.begin(),
        entries_.end(),
        pts_ns,
        [](int64_t value, const FrameIndexEntry &entry) { return value < entry.master_pts_ns; });

    if (it == entries_.begin()) {
        for (const auto &e : entries_) {
            if (e.is_keyframe) {
                return e;
            }
        }
        return std::nullopt;
    }

    while (it != entries_.begin()) {
        --it;
        if (it->is_keyframe) {
            return *it;
        }
    }
    return std::nullopt;
}

std::optional<FrameIndexEntry> ChunkIndex::find_by_frame_seq(uint64_t frame_seq) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }

    auto it = std::lower_bound(
        entries_.begin(),
        entries_.end(),
        frame_seq,
        [](const FrameIndexEntry &entry, uint64_t seq) { return entry.frame_seq < seq; });

    if (it != entries_.end() && it->frame_seq == frame_seq) {
        return *it;
    }
    return std::nullopt;
}

std::optional<FrameIndexEntry> ChunkIndex::step_frame(uint64_t current_frame_seq, int64_t delta) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (entries_.empty()) {
        return std::nullopt;
    }

    auto it = std::lower_bound(
        entries_.begin(),
        entries_.end(),
        current_frame_seq,
        [](const FrameIndexEntry &entry, uint64_t seq) { return entry.frame_seq < seq; });

    int64_t idx = 0;
    if (it == entries_.end()) {
        idx = static_cast<int64_t>(entries_.size()) - 1;
    } else {
        idx = static_cast<int64_t>(std::distance(entries_.begin(), it));
    }

    const int64_t target_idx = std::clamp<int64_t>(
        idx + delta,
        0,
        static_cast<int64_t>(entries_.size()) - 1);
    return entries_[static_cast<size_t>(target_idx)];
}

std::vector<FrameIndexEntry> ChunkIndex::entries_in_range(
    int64_t start_pts_ns,
    int64_t end_pts_ns) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<FrameIndexEntry> out;
    for (const auto &e : entries_) {
        if (e.master_pts_ns >= start_pts_ns && e.master_pts_ns <= end_pts_ns) {
            out.push_back(e);
        }
    }
    return out;
}

std::vector<FrameIndexEntry> ChunkIndex::entries_for_chunk(uint64_t chunk_id) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<FrameIndexEntry> out;
    for (const auto &e : entries_) {
        if (e.chunk_id == chunk_id) {
            out.push_back(e);
        }
    }
    return out;
}

std::vector<ChunkMetadata> ChunkIndex::chunks_in_range(
    int64_t start_pts_ns,
    int64_t end_pts_ns) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<ChunkMetadata> out;
    for (const auto &chunk : chunks_) {
        if (chunk.end_pts_ns >= start_pts_ns && chunk.start_pts_ns <= end_pts_ns) {
            out.push_back(chunk);
        }
    }
    return out;
}

std::optional<ChunkMetadata> ChunkIndex::get_chunk(uint64_t chunk_id) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto &chunk : chunks_) {
        if (chunk.chunk_id == chunk_id) {
            return chunk;
        }
    }
    return std::nullopt;
}

std::vector<ChunkMetadata> ChunkIndex::chunks_snapshot() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return std::vector<ChunkMetadata>(chunks_.begin(), chunks_.end());
}

bool ChunkIndex::save_chunk_index_json(uint64_t chunk_id, const std::filesystem::path &path) const {
    ChunkMetadata meta{};
    std::vector<FrameIndexEntry> chunk_entries;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        bool found = false;
        for (const auto &c : chunks_) {
            if (c.chunk_id == chunk_id) {
                meta = c;
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
        for (const auto &e : entries_) {
            if (e.chunk_id == chunk_id) {
                chunk_entries.push_back(e);
            }
        }
    }

    nlohmann::json root;
    root["schema_version"] = 2;
    root["camera_id"] = meta.camera_id;
    root["chunk_id"] = meta.chunk_id;
    root["container"] = chunk_container_format_name(meta.container);
    root["file_path"] = meta.file_path.generic_string();
    root["start_pts_ns"] = meta.start_pts_ns;
    root["end_pts_ns"] = meta.end_pts_ns;
    root["total_bytes"] = meta.total_bytes;
    root["first_frame_seq"] = meta.first_frame_seq;
    root["last_frame_seq"] = meta.last_frame_seq;
    root["frame_count"] = meta.frame_count;
    root["keyframe_count"] = meta.keyframe_count;

    nlohmann::json frames_arr = nlohmann::json::array();
    nlohmann::json keyframes_arr = nlohmann::json::array();
    for (const auto &e : chunk_entries) {
        nlohmann::json item = {
            {"frame_seq", e.frame_seq},
            {"byte_offset", e.byte_offset},
            {"byte_size", e.byte_size},
            {"master_pts_ns", e.master_pts_ns},
            {"timecode", e.timecode.to_string()},
            {"is_keyframe", e.is_keyframe},
            {"media_type", e.media_type == PacketMediaType::Audio ? "audio" : "video"},
        };
        frames_arr.push_back(item);
        if (e.is_keyframe) {
            keyframes_arr.push_back(item);
        }
    }
    root["keyframes"] = std::move(keyframes_arr);
    root["frames"] = std::move(frames_arr);

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    const std::string text = root.dump(2);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    return ofs.good();
}

bool ChunkIndex::load_chunk_index_json(const std::filesystem::path &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    nlohmann::json root;
    try {
        ifs >> root;
    } catch (...) {
        return false;
    }
    if (!root.is_object() || !root.contains("chunk_id") || !root.contains("frames")) {
        return false;
    }

    ChunkMetadata meta{};
    meta.camera_id = root.value("camera_id", 1u);
    meta.chunk_id = root.value("chunk_id", 0ULL);
    meta.container = parse_container_format(root.value("container", std::string("raw")));
    meta.file_path = root.value("file_path", std::string{});
    meta.index_file_path = path;
    meta.start_pts_ns = root.value("start_pts_ns", 0LL);
    meta.end_pts_ns = root.value("end_pts_ns", 0LL);
    meta.total_bytes = root.value("total_bytes", 0ULL);
    meta.first_frame_seq = root.value("first_frame_seq", 0ULL);
    meta.last_frame_seq = root.value("last_frame_seq", 0ULL);
    meta.frame_count = root.value("frame_count", 0u);
    meta.keyframe_count = root.value("keyframe_count", 0u);

    std::unique_lock<std::shared_mutex> lock(mutex_);
    chunks_.push_back(meta);
    for (const auto &item : root["frames"]) {
        FrameIndexEntry e{};
        e.camera_id = meta.camera_id;
        e.chunk_id = meta.chunk_id;
        e.frame_seq = item.value("frame_seq", 0ULL);
        e.byte_offset = item.value("byte_offset", 0ULL);
        e.byte_size = item.value("byte_size", 0u);
        e.master_pts_ns = item.value("master_pts_ns", 0LL);
        e.is_keyframe = item.value("is_keyframe", false);
        e.media_type = (item.value("media_type", std::string("video")) == "audio")
                           ? PacketMediaType::Audio
                           : PacketMediaType::Video;
        if (const auto tc_str = item.value("timecode", std::string{}); !tc_str.empty()) {
            if (const auto parsed = SmpteTimecode::parse(tc_str)) {
                e.timecode = *parsed;
            }
        }
        entries_.push_back(e);
    }
    return true;
}

// ---------------------------------------------------------------------------
// ChunkWriter
// ---------------------------------------------------------------------------

ChunkWriter::ChunkWriter(ChunkWriterConfig config, ChunkIndex *shared_index)
    : config_(std::move(config))
    , index_(shared_index ? shared_index : &owned_index_) {
    if (config_.chunk_duration_sec <= 0.0) {
        throw std::invalid_argument("ChunkWriter chunk_duration_sec must be positive");
    }
    if (config_.max_ring_chunks == 0) {
        throw std::invalid_argument("ChunkWriter max_ring_chunks must be at least 1");
    }
    if (config_.write_to_disk && !config_.output_directory.empty()) {
        std::filesystem::create_directories(config_.output_directory);
    }
}

ChunkWriter::~ChunkWriter() {
    flush();
}

void ChunkWriter::write_raw_bytes(std::span<const uint8_t> bytes) {
    if (bytes.empty()) {
        return;
    }
    if (config_.write_to_disk && current_stream_.is_open()) {
        current_stream_.write(
            reinterpret_cast<const char *>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    }
    current_chunk_bytes_ += bytes.size();
}

void ChunkWriter::write_mpegts_pat_pmt() {
    // 1. PAT (PID 0x0000) mapping Program 1 -> PMT PID 0x1000
    std::array<uint8_t, kTsPacketSize> pat_pkt{};
    pat_pkt.fill(0xFF);
    pat_pkt[0] = 0x47;
    pat_pkt[1] = 0x40 | static_cast<uint8_t>((kTsPidPat >> 8) & 0x1Fu);
    pat_pkt[2] = static_cast<uint8_t>(kTsPidPat & 0xFFu);
    pat_pkt[3] = static_cast<uint8_t>(0x10u | (ts_cc_pat_++ & 0x0Fu));
    pat_pkt[4] = 0x00; // pointer field

    uint8_t *pat_sec = &pat_pkt[5];
    pat_sec[0] = 0x00; // table_id = PAT
    pat_sec[1] = 0xB0; // section_syntax_indicator=1, length high
    pat_sec[2] = 0x0D; // section_length = 13 bytes (5 header + 4 program + 4 CRC)
    pat_sec[3] = 0x00; // transport_stream_id high
    pat_sec[4] = 0x01; // transport_stream_id low
    pat_sec[5] = 0xC1; // version=0, current_next=1
    pat_sec[6] = 0x00; // section_number
    pat_sec[7] = 0x00; // last_section_number
    pat_sec[8] = 0x00; // program_number high (1)
    pat_sec[9] = 0x01; // program_number low
    pat_sec[10] = static_cast<uint8_t>(0xE0u | ((kTsPidPmt >> 8) & 0x1Fu));
    pat_sec[11] = static_cast<uint8_t>(kTsPidPmt & 0xFFu);
    const uint32_t pat_crc = mpeg2_crc32(pat_sec, 12);
    pat_sec[12] = static_cast<uint8_t>((pat_crc >> 24) & 0xFFu);
    pat_sec[13] = static_cast<uint8_t>((pat_crc >> 16) & 0xFFu);
    pat_sec[14] = static_cast<uint8_t>((pat_crc >> 8) & 0xFFu);
    pat_sec[15] = static_cast<uint8_t>(pat_crc & 0xFFu);
    write_raw_bytes(pat_pkt);

    // 2. PMT (PID 0x1000) declaring Video (H.264=0x1B or HEVC=0x24) + Audio (AAC=0x0F or PCM=0x80)
    std::array<uint8_t, kTsPacketSize> pmt_pkt{};
    pmt_pkt.fill(0xFF);
    pmt_pkt[0] = 0x47;
    pmt_pkt[1] = 0x40 | static_cast<uint8_t>((kTsPidPmt >> 8) & 0x1Fu);
    pmt_pkt[2] = static_cast<uint8_t>(kTsPidPmt & 0xFFu);
    pmt_pkt[3] = static_cast<uint8_t>(0x10u | (ts_cc_pmt_++ & 0x0Fu));
    pmt_pkt[4] = 0x00; // pointer field

    uint8_t *pmt_sec = &pmt_pkt[5];
    pmt_sec[0] = 0x02; // table_id = PMT
    pmt_sec[1] = 0xB0;
    pmt_sec[2] = 0x17; // section_length = 23 bytes (9 header + 5 video + 5 audio + 4 CRC)
    pmt_sec[3] = 0x00; // program_number high
    pmt_sec[4] = 0x01; // program_number low
    pmt_sec[5] = 0xC1; // version=0, current_next=1
    pmt_sec[6] = 0x00; // section_number
    pmt_sec[7] = 0x00; // last_section_number
    pmt_sec[8] = static_cast<uint8_t>(0xE0u | ((kTsPidVideo >> 8) & 0x1Fu)); // PCR PID
    pmt_sec[9] = static_cast<uint8_t>(kTsPidVideo & 0xFFu);
    pmt_sec[10] = 0xF0; // program_info_length = 0
    pmt_sec[11] = 0x00;

    // Video elementary stream entry
    pmt_sec[12] = (config_.video_codec == VideoCodec::Hevc) ? 0x24 : 0x1B;
    pmt_sec[13] = static_cast<uint8_t>(0xE0u | ((kTsPidVideo >> 8) & 0x1Fu));
    pmt_sec[14] = static_cast<uint8_t>(kTsPidVideo & 0xFFu);
    pmt_sec[15] = 0xF0;
    pmt_sec[16] = 0x00;

    // Audio elementary stream entry
    pmt_sec[17] = (config_.audio_codec == AudioCodecMode::Pcm) ? 0x80 : 0x0F;
    pmt_sec[18] = static_cast<uint8_t>(0xE0u | ((kTsPidAudio >> 8) & 0x1Fu));
    pmt_sec[19] = static_cast<uint8_t>(kTsPidAudio & 0xFFu);
    pmt_sec[20] = 0xF0;
    pmt_sec[21] = 0x00;

    const uint32_t pmt_crc = mpeg2_crc32(pmt_sec, 22);
    pmt_sec[22] = static_cast<uint8_t>((pmt_crc >> 24) & 0xFFu);
    pmt_sec[23] = static_cast<uint8_t>((pmt_crc >> 16) & 0xFFu);
    pmt_sec[24] = static_cast<uint8_t>((pmt_crc >> 8) & 0xFFu);
    pmt_sec[25] = static_cast<uint8_t>(pmt_crc & 0xFFu);
    write_raw_bytes(pmt_pkt);
}

void ChunkWriter::write_mpegts_pes_packet(const EncodedPacket &packet) {
    const bool is_video = (packet.media_type == PacketMediaType::Video);
    const uint16_t pid = is_video ? kTsPidVideo : kTsPidAudio;
    uint8_t &cc = is_video ? ts_cc_video_ : ts_cc_audio_;
    const uint64_t pts90 = ns_to_90khz(packet.master_pts_ns);

    // Build PES header + payload
    std::vector<uint8_t> pes;
    pes.reserve(14 + packet.data.size());
    pes.push_back(0x00);
    pes.push_back(0x00);
    pes.push_back(0x01);
    pes.push_back(is_video ? 0xE0 : 0xC0); // stream_id

    const size_t pes_payload_len = 8 + packet.data.size();
    const uint16_t pes_len_field = (is_video || pes_payload_len > 0xFFFFu)
                                       ? 0u
                                       : static_cast<uint16_t>(pes_payload_len);
    append_be16(pes, pes_len_field);
    pes.push_back(0x80); // marker bits '10'
    pes.push_back(0x80); // PTS_DTS_flags = '10' (PTS only)
    pes.push_back(0x05); // PES_header_data_length = 5 bytes
    uint8_t pts_bytes[5]{};
    write_pes_pts_5bytes(pts_bytes, 0x02u, pts90);
    pes.insert(pes.end(), pts_bytes, pts_bytes + 5);
    pes.insert(pes.end(), packet.data.begin(), packet.data.end());

    size_t offset = 0;
    bool first_packet = true;
    while (offset < pes.size() || first_packet) {
        std::array<uint8_t, kTsPacketSize> ts{};
        ts[0] = 0x47;
        ts[1] = static_cast<uint8_t>((first_packet ? 0x40u : 0x00u) | ((pid >> 8) & 0x1Fu));
        ts[2] = static_cast<uint8_t>(pid & 0xFFu);

        const size_t remaining = pes.size() - offset;
        const bool need_rai = first_packet && packet.is_keyframe;
        const size_t max_payload_no_af = kTsPacketSize - 4;
        const bool need_af = need_rai || (remaining < max_payload_no_af);

        if (!need_af) {
            ts[3] = static_cast<uint8_t>(0x10u | (cc++ & 0x0Fu));
            std::memcpy(&ts[4], &pes[offset], max_payload_no_af);
            offset += max_payload_no_af;
        } else {
            ts[3] = static_cast<uint8_t>(0x30u | (cc++ & 0x0Fu)); // adaptation + payload
            const size_t min_af_bytes = need_rai ? 2 : 1; // af_len byte + flags byte (if RAI)
            const size_t max_payload = kTsPacketSize - 4 - min_af_bytes;
            const size_t chunk_len = std::min(remaining, max_payload);
            const size_t af_total = kTsPacketSize - 4 - chunk_len; // includes af_len byte
            const uint8_t af_len = static_cast<uint8_t>(af_total - 1);
            ts[4] = af_len;
            if (af_len > 0) {
                ts[5] = need_rai ? 0x40u : 0x00u; // random_access_indicator
                if (af_len > 1) {
                    std::memset(&ts[6], 0xFF, static_cast<size_t>(af_len - 1));
                }
            }
            if (chunk_len > 0) {
                std::memcpy(&ts[4 + af_total], &pes[offset], chunk_len);
                offset += chunk_len;
            }
        }

        write_raw_bytes(ts);
        first_packet = false;
    }
}

void ChunkWriter::write_fmp4_init_segment() {
    // 1. ftyp box (isom / iso5 / avc1 / mp41)
    std::vector<uint8_t> ftyp_body;
    append_fourcc(ftyp_body, "iso5");
    append_be32(ftyp_body, 512);
    append_fourcc(ftyp_body, "iso5");
    append_fourcc(ftyp_body, "iso6");
    append_fourcc(ftyp_body, "mp41");
    append_fourcc(ftyp_body, config_.video_codec == VideoCodec::Hevc ? "hvc1" : "avc1");
    const auto ftyp = wrap_mp4_box("ftyp", ftyp_body);
    write_raw_bytes(ftyp);

    // 2. moov box (minimal valid fragmented MP4 movie header + video trak + mvex/trex)
    std::vector<uint8_t> mvhd_body;
    append_be32(mvhd_body, 0);        // creation_time
    append_be32(mvhd_body, 0);        // modification_time
    append_be32(mvhd_body, 90000);    // timescale (90 kHz)
    append_be32(mvhd_body, 0);        // duration (0 for fragmented)
    append_be32(mvhd_body, 0x00010000u); // rate 1.0
    append_be16(mvhd_body, 0x0100u);     // volume 1.0
    mvhd_body.resize(mvhd_body.size() + 10, 0);
    // unity matrix (9 x uint32)
    append_be32(mvhd_body, 0x00010000u);
    append_be32(mvhd_body, 0);
    append_be32(mvhd_body, 0);
    append_be32(mvhd_body, 0);
    append_be32(mvhd_body, 0x00010000u);
    append_be32(mvhd_body, 0);
    append_be32(mvhd_body, 0);
    append_be32(mvhd_body, 0);
    append_be32(mvhd_body, 0x40000000u);
    mvhd_body.resize(mvhd_body.size() + 24, 0); // pre_defined
    append_be32(mvhd_body, 2);                  // next_track_ID
    const auto mvhd = wrap_mp4_full_box("mvhd", 0, 0, mvhd_body);

    // tkhd
    std::vector<uint8_t> tkhd_body;
    append_be32(tkhd_body, 0); // creation
    append_be32(tkhd_body, 0); // modification
    append_be32(tkhd_body, 1); // track_ID = 1
    append_be32(tkhd_body, 0); // reserved
    append_be32(tkhd_body, 0); // duration
    tkhd_body.resize(tkhd_body.size() + 16, 0);
    append_be32(tkhd_body, 0x00010000u);
    append_be32(tkhd_body, 0);
    append_be32(tkhd_body, 0);
    append_be32(tkhd_body, 0);
    append_be32(tkhd_body, 0x00010000u);
    append_be32(tkhd_body, 0);
    append_be32(tkhd_body, 0);
    append_be32(tkhd_body, 0);
    append_be32(tkhd_body, 0x40000000u);
    append_be32(tkhd_body, config_.video_width << 16);
    append_be32(tkhd_body, config_.video_height << 16);
    const auto tkhd = wrap_mp4_full_box("tkhd", 0, 0x000003u, tkhd_body);

    // mdhd + hdlr
    std::vector<uint8_t> mdhd_body;
    append_be32(mdhd_body, 0);
    append_be32(mdhd_body, 0);
    append_be32(mdhd_body, 90000);
    append_be32(mdhd_body, 0);
    append_be16(mdhd_body, 0x55C4u); // 'und'
    append_be16(mdhd_body, 0);
    const auto mdhd = wrap_mp4_full_box("mdhd", 0, 0, mdhd_body);

    std::vector<uint8_t> hdlr_body;
    append_be32(hdlr_body, 0);
    append_fourcc(hdlr_body, "vide");
    hdlr_body.resize(hdlr_body.size() + 12, 0);
    const char *handler_name = "VideoHandler";
    hdlr_body.insert(hdlr_body.end(), handler_name, handler_name + std::strlen(handler_name) + 1);
    const auto hdlr = wrap_mp4_full_box("hdlr", 0, 0, hdlr_body);

    std::vector<uint8_t> mdia_body;
    mdia_body.insert(mdia_body.end(), mdhd.begin(), mdhd.end());
    mdia_body.insert(mdia_body.end(), hdlr.begin(), hdlr.end());
    const auto mdia = wrap_mp4_box("mdia", mdia_body);

    std::vector<uint8_t> trak_body;
    trak_body.insert(trak_body.end(), tkhd.begin(), tkhd.end());
    trak_body.insert(trak_body.end(), mdia.begin(), mdia.end());
    const auto trak = wrap_mp4_box("trak", trak_body);

    // mvex -> trex
    std::vector<uint8_t> trex_body;
    append_be32(trex_body, 1); // track_ID
    append_be32(trex_body, 1); // default_sample_description_index
    const uint32_t default_dur = config_.fps_num > 0 ? (90000u * config_.fps_den) / config_.fps_num : 1500u;
    append_be32(trex_body, default_dur);
    append_be32(trex_body, 0);
    append_be32(trex_body, 0);
    const auto trex = wrap_mp4_full_box("trex", 0, 0, trex_body);
    const auto mvex = wrap_mp4_box("mvex", trex);

    std::vector<uint8_t> moov_body;
    moov_body.insert(moov_body.end(), mvhd.begin(), mvhd.end());
    moov_body.insert(moov_body.end(), trak.begin(), trak.end());
    moov_body.insert(moov_body.end(), mvex.begin(), mvex.end());
    const auto moov = wrap_mp4_box("moov", moov_body);
    write_raw_bytes(moov);
}

void ChunkWriter::write_fmp4_media_fragment(const EncodedPacket &packet) {
    ++fmp4_moof_seq_;
    const uint32_t track_id = (packet.media_type == PacketMediaType::Audio) ? 2u : 1u;
    const uint64_t decode_time = ns_to_90khz(packet.master_pts_ns);
    const uint32_t sample_dur = config_.fps_num > 0 ? (90000u * config_.fps_den) / config_.fps_num : 1500u;
    const uint32_t sample_flags = packet.is_keyframe ? 0x02000000u : 0x01010000u;

    // mfhd
    std::vector<uint8_t> mfhd_body;
    append_be32(mfhd_body, fmp4_moof_seq_);
    const auto mfhd = wrap_mp4_full_box("mfhd", 0, 0, mfhd_body);

    // tfhd (default-base-is-moof = 0x020000)
    std::vector<uint8_t> tfhd_body;
    append_be32(tfhd_body, track_id);
    const auto tfhd = wrap_mp4_full_box("tfhd", 0, 0x020000u, tfhd_body);

    // tfdt (version 1 = 64-bit baseMediaDecodeTime)
    std::vector<uint8_t> tfdt_body;
    append_be64(tfdt_body, decode_time);
    const auto tfdt = wrap_mp4_full_box("tfdt", 1, 0, tfdt_body);

    // trun (flags: data-offset-present 0x001 | sample-duration 0x100 | sample-size 0x200 | sample-flags 0x400)
    std::vector<uint8_t> trun_body;
    append_be32(trun_body, 1); // sample_count = 1
    const size_t data_offset_pos = trun_body.size();
    append_be32(trun_body, 0); // placeholder for data_offset
    append_be32(trun_body, sample_dur);
    append_be32(trun_body, static_cast<uint32_t>(packet.data.size()));
    append_be32(trun_body, sample_flags);
    auto trun = wrap_mp4_full_box("trun", 0, 0x000701u, trun_body);

    std::vector<uint8_t> traf_body;
    traf_body.insert(traf_body.end(), tfhd.begin(), tfhd.end());
    traf_body.insert(traf_body.end(), tfdt.begin(), tfdt.end());
    const size_t trun_in_traf = traf_body.size();
    traf_body.insert(traf_body.end(), trun.begin(), trun.end());
    auto traf = wrap_mp4_box("traf", traf_body);

    std::vector<uint8_t> moof_body;
    moof_body.insert(moof_body.end(), mfhd.begin(), mfhd.end());
    const size_t traf_in_moof = moof_body.size();
    moof_body.insert(moof_body.end(), traf.begin(), traf.end());
    auto moof = wrap_mp4_box("moof", moof_body);

    // Patch trun data_offset = moof.size() + 8 (mdat header size)
    const uint32_t data_offset = static_cast<uint32_t>(moof.size() + 8);
    const size_t patch_idx = 8 + traf_in_moof + 8 + trun_in_traf + 12 + data_offset_pos;
    if (patch_idx + 4 <= moof.size()) {
        moof[patch_idx + 0] = static_cast<uint8_t>((data_offset >> 24) & 0xFFu);
        moof[patch_idx + 1] = static_cast<uint8_t>((data_offset >> 16) & 0xFFu);
        moof[patch_idx + 2] = static_cast<uint8_t>((data_offset >> 8) & 0xFFu);
        moof[patch_idx + 3] = static_cast<uint8_t>(data_offset & 0xFFu);
    }

    std::vector<uint8_t> mdat;
    mdat.reserve(8 + packet.data.size());
    append_be32(mdat, static_cast<uint32_t>(8 + packet.data.size()));
    append_fourcc(mdat, "mdat");
    mdat.insert(mdat.end(), packet.data.begin(), packet.data.end());

    write_raw_bytes(moof);
    write_raw_bytes(mdat);
}

void ChunkWriter::open_new_chunk(int64_t start_pts_ns) {
    close_current_file();

    ++current_chunk_id_;
    current_chunk_start_pts_ns_ = start_pts_ns;
    current_chunk_bytes_ = 0;
    current_chunk_frames_ = 0;
    current_chunk_keyframes_ = 0;
    has_open_chunk_ = true;
    ts_cc_pat_ = 0;
    ts_cc_pmt_ = 0;
    ts_cc_video_ = 0;
    ts_cc_audio_ = 0;
    fmp4_moof_seq_ = 0;

    std::filesystem::path file_path;
    std::filesystem::path index_path;
    if (!config_.output_directory.empty()) {
        const std::string filename = std::format(
            "{}{:06d}{}",
            config_.chunk_prefix,
            current_chunk_id_,
            config_.chunk_extension);
        file_path = config_.output_directory / filename;
        if (config_.persist_index) {
            index_path = config_.output_directory / (filename + ".idx.json");
        }
    }
    current_index_path_ = index_path;

    if (config_.write_to_disk && !file_path.empty()) {
        current_stream_.open(file_path, std::ios::binary | std::ios::trunc);
        if (!current_stream_.is_open()) {
            throw std::runtime_error("ChunkWriter failed to open chunk file: " + file_path.string());
        }
    }

    if (config_.container == ChunkContainerFormat::MpegTs) {
        write_mpegts_pat_pmt();
    } else if (config_.container == ChunkContainerFormat::FragmentedMp4) {
        write_fmp4_init_segment();
    }

    ChunkMetadata meta{};
    meta.camera_id = config_.camera_id;
    meta.chunk_id = current_chunk_id_;
    meta.file_path = file_path;
    meta.index_file_path = index_path;
    meta.container = config_.container;
    meta.start_pts_ns = start_pts_ns;
    meta.end_pts_ns = start_pts_ns;
    meta.total_bytes = current_chunk_bytes_;
    meta.first_frame_seq = next_frame_seq_;
    meta.last_frame_seq = next_frame_seq_;
    index_->register_chunk(meta);
    sync_chunk_to_store(current_chunk_id_);

    enforce_ring_bounds();
}

void ChunkWriter::close_current_file() {
    if (has_open_chunk_) {
        if (config_.persist_index && !current_index_path_.empty()) {
            index_->save_chunk_index_json(current_chunk_id_, current_index_path_);
        }
        sync_chunk_to_store(current_chunk_id_);
    }
    if (current_stream_.is_open()) {
        current_stream_.flush();
        current_stream_.close();
    }
}

void ChunkWriter::sync_chunk_to_store(uint64_t chunk_id) {
    if (session_store_ == nullptr || !session_store_->is_open() || session_id_.empty() || chunk_id == 0) {
        return;
    }
    if (const auto meta = index_->get_chunk(chunk_id)) {
        session_store_->upsert_chunk(session_id_, *meta);
    }
}

void ChunkWriter::attach_session_store(SessionStore *store, std::string session_id) {
    session_store_ = store;
    session_id_ = std::move(session_id);
    if (session_store_ != nullptr && session_store_->is_open() && !session_id_.empty()) {
        session_store_->attach_chunk_index(config_.camera_id, index_);
        for (const auto &meta : index_->chunks_snapshot()) {
            session_store_->upsert_chunk(session_id_, meta);
        }
    }
}

size_t ChunkWriter::reclaim_unpinned_chunks() {
    return enforce_ring_bounds();
}

size_t ChunkWriter::enforce_ring_bounds() {
    size_t evicted_now = 0;

    // Refresh pin flags from SessionStore (if attached) before deciding eviction eligibility.
    if (session_store_ != nullptr && session_store_->is_open() && !session_id_.empty()) {
        for (const auto &meta : index_->chunks_snapshot()) {
            const uint32_t refs = session_store_->chunk_ref_count(session_id_, meta.camera_id, meta.chunk_id);
            if (refs != meta.ref_count) {
                index_->set_chunk_ref_count(meta.chunk_id, refs);
            }
        }
    }

    while (index_->unpinned_chunk_count() > config_.max_ring_chunks) {
        const auto evicted = index_->evict_oldest_unpinned_chunk(
            has_open_chunk_ ? current_chunk_id_ : 0ULL);
        if (!evicted) {
            break;
        }
        ++evicted_chunk_count_;
        ++evicted_now;
        if (session_store_ != nullptr && session_store_->is_open() && !session_id_.empty()) {
            session_store_->mark_chunk_evicted(session_id_, evicted->camera_id, evicted->chunk_id);
        }
        if (config_.write_to_disk && !evicted->file_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(evicted->file_path, ec);
        }
        if (config_.persist_index && !evicted->index_file_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(evicted->index_file_path, ec);
        }
    }
    return evicted_now;
}

FrameIndexEntry ChunkWriter::write_packet(const EncodedPacket &packet) {
    const int64_t chunk_duration_ns = static_cast<int64_t>(
        config_.chunk_duration_sec * static_cast<double>(kNanosecondsPerSecond));

    bool should_rotate = !has_open_chunk_;
    if (has_open_chunk_ && packet.media_type == PacketMediaType::Video) {
        const int64_t elapsed_ns = packet.master_pts_ns - current_chunk_start_pts_ns_;
        // Prefer rotating on a keyframe at >= chunk_duration_ns, or hard-rotate at >= 2x duration.
        if (elapsed_ns >= chunk_duration_ns && (packet.is_keyframe || elapsed_ns >= 2 * chunk_duration_ns)) {
            should_rotate = true;
        }
    }

    if (should_rotate) {
        open_new_chunk(packet.master_pts_ns);
    }

    const uint64_t byte_offset = current_chunk_bytes_;

    switch (config_.container) {
    case ChunkContainerFormat::Raw:
        write_raw_bytes(packet.data);
        break;
    case ChunkContainerFormat::MpegTs:
        if (packet.is_keyframe && current_chunk_frames_ > 0) {
            // Re-emit PAT/PMT before intra keyframes for clean random-access seek points.
            write_mpegts_pat_pmt();
        }
        write_mpegts_pes_packet(packet);
        break;
    case ChunkContainerFormat::FragmentedMp4:
        write_fmp4_media_fragment(packet);
        break;
    }

    const uint32_t written_size = static_cast<uint32_t>(current_chunk_bytes_ - byte_offset);
    ++current_chunk_frames_;
    if (packet.is_keyframe) {
        ++current_chunk_keyframes_;
    }

    FrameIndexEntry entry{};
    entry.camera_id = config_.camera_id;
    entry.chunk_id = current_chunk_id_;
    entry.frame_seq = next_frame_seq_++;
    entry.byte_offset = byte_offset;
    entry.byte_size = written_size;
    entry.master_pts_ns = packet.master_pts_ns;
    entry.timecode = packet.timecode;
    entry.is_keyframe = packet.is_keyframe;
    entry.media_type = packet.media_type;

    index_->append_entry(entry);
    index_->update_chunk_tail(
        current_chunk_id_,
        packet.master_pts_ns,
        current_chunk_bytes_,
        entry.frame_seq,
        current_chunk_frames_,
        current_chunk_keyframes_);

    if (packet.is_keyframe || current_chunk_frames_ == 1) {
        sync_chunk_to_store(current_chunk_id_);
    }

    return entry;
}

void ChunkWriter::flush() {
    close_current_file();
}

} // namespace obs_pro_replay
