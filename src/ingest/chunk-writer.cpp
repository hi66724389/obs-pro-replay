#include "ingest/chunk-writer.hpp"

#include <algorithm>
#include <format>
#include <stdexcept>

namespace obs_pro_replay {

namespace {

constexpr int64_t kNanosecondsPerSecond = 1'000'000'000LL;

} // namespace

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
    uint32_t frame_count) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto it = chunks_.rbegin(); it != chunks_.rend(); ++it) {
        if (it->chunk_id == chunk_id) {
            it->end_pts_ns = end_pts_ns;
            it->total_bytes = total_bytes;
            it->last_frame_seq = last_frame_seq;
            it->frame_count = frame_count;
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

    while (!entries_.empty() && entries_.front().chunk_id == evicted.chunk_id) {
        entries_.pop_front();
    }
    return evicted;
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
        // Target is before earliest frame: return earliest keyframe if present.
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

void ChunkWriter::open_new_chunk(int64_t start_pts_ns) {
    close_current_file();

    ++current_chunk_id_;
    current_chunk_start_pts_ns_ = start_pts_ns;
    current_chunk_bytes_ = 0;
    current_chunk_frames_ = 0;
    has_open_chunk_ = true;

    std::filesystem::path file_path;
    if (!config_.output_directory.empty()) {
        const std::string filename = std::format(
            "{}{:06d}{}",
            config_.chunk_prefix,
            current_chunk_id_,
            config_.chunk_extension);
        file_path = config_.output_directory / filename;
    }

    if (config_.write_to_disk && !file_path.empty()) {
        current_stream_.open(file_path, std::ios::binary | std::ios::trunc);
        if (!current_stream_.is_open()) {
            throw std::runtime_error("ChunkWriter failed to open chunk file: " + file_path.string());
        }
    }

    ChunkMetadata meta{};
    meta.chunk_id = current_chunk_id_;
    meta.file_path = file_path;
    meta.start_pts_ns = start_pts_ns;
    meta.end_pts_ns = start_pts_ns;
    meta.first_frame_seq = next_frame_seq_;
    meta.last_frame_seq = next_frame_seq_;
    index_->register_chunk(meta);

    enforce_ring_bounds();
}

void ChunkWriter::close_current_file() {
    if (current_stream_.is_open()) {
        current_stream_.flush();
        current_stream_.close();
    }
}

void ChunkWriter::enforce_ring_bounds() {
    while (index_->active_chunk_count() > config_.max_ring_chunks) {
        const auto evicted = index_->evict_oldest_chunk();
        if (!evicted) {
            break;
        }
        ++evicted_chunk_count_;
        if (config_.write_to_disk && !evicted->file_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(evicted->file_path, ec);
        }
    }
}

FrameIndexEntry ChunkWriter::write_packet(const EncodedPacket &packet) {
    const int64_t chunk_duration_ns = static_cast<int64_t>(
        config_.chunk_duration_sec * static_cast<double>(kNanosecondsPerSecond));

    bool should_rotate = !has_open_chunk_;
    if (has_open_chunk_) {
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
    const uint32_t byte_size = static_cast<uint32_t>(packet.data.size());

    if (config_.write_to_disk && current_stream_.is_open() && byte_size > 0) {
        current_stream_.write(
            reinterpret_cast<const char *>(packet.data.data()),
            static_cast<std::streamsize>(byte_size));
    }

    current_chunk_bytes_ += byte_size;
    ++current_chunk_frames_;

    FrameIndexEntry entry{};
    entry.chunk_id = current_chunk_id_;
    entry.frame_seq = next_frame_seq_++;
    entry.byte_offset = byte_offset;
    entry.byte_size = byte_size;
    entry.master_pts_ns = packet.master_pts_ns;
    entry.timecode = packet.timecode;
    entry.is_keyframe = packet.is_keyframe;

    index_->append_entry(entry);
    index_->update_chunk_tail(
        current_chunk_id_,
        packet.master_pts_ns,
        current_chunk_bytes_,
        entry.frame_seq,
        current_chunk_frames_);

    return entry;
}

void ChunkWriter::flush() {
    close_current_file();
}

} // namespace obs_pro_replay
