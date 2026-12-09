#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;

namespace obs_pro_replay {

inline constexpr uint32_t kMinEventBank = 1;
inline constexpr uint32_t kMaxEventBank = 20;
inline constexpr uint32_t kAllCamerasMask = 0xFFu;

[[nodiscard]] inline constexpr uint32_t camera_bit(uint32_t camera_id) noexcept {
    return (camera_id >= kMinCameraCount && camera_id <= kMaxCameraCount)
               ? (1u << (camera_id - 1u))
               : 0u;
}

[[nodiscard]] inline constexpr bool angles_mask_includes(uint32_t mask, uint32_t camera_id) noexcept {
    return (mask & camera_bit(camera_id)) != 0u;
}

[[nodiscard]] inline std::vector<uint32_t> angles_from_mask(uint32_t mask) {
    std::vector<uint32_t> angles;
    for (uint32_t cam = kMinCameraCount; cam <= kMaxCameraCount; ++cam) {
        if (angles_mask_includes(mask, cam)) {
            angles.push_back(cam);
        }
    }
    return angles;
}

[[nodiscard]] inline uint32_t mask_from_angles(const std::vector<uint32_t> &angles) noexcept {
    uint32_t mask = 0u;
    for (uint32_t cam : angles) {
        mask |= camera_bit(cam);
    }
    return mask;
}

struct SessionRecord {
    std::string session_id;
    std::string name;
    int64_t started_at_ms = 0;
    int64_t ended_at_ms = 0;
    bool clean_shutdown = false;
    uint32_t active_bank = kMinEventBank;
    std::string metadata_json = "{}";
};

struct PersistedChunkRecord {
    std::string session_id;
    ChunkMetadata metadata{};
    bool evicted = false;
};

struct ReplayEventRecord {
    std::string event_id;
    std::string session_id;
    uint32_t bank_index = kMinEventBank; // 1..20
    std::string title;
    int64_t in_pts_ns = 0;
    int64_t out_pts_ns = 0;
    std::string in_timecode;
    std::string out_timecode;
    uint32_t angles_mask = 0x0Fu; // bit0=CAM1 .. bit7=CAM8
    std::vector<std::string> tags;
    bool starred = false;
    bool played = false;
    bool pinned = true;
    std::string thumbnail_path;
    int64_t created_at_ms = 0;
    int64_t updated_at_ms = 0;
};

struct EventFilter {
    std::optional<std::string> session_id;
    std::optional<uint32_t> bank_index; // 1..20
    std::string keyword;                // case-insensitive match against title or tags
    std::string tag;                    // case-insensitive exact match against a tag
    bool starred_only = false;
    bool pinned_only = false;
    bool unplayed_only = false;
};

struct CrashRecoveryResult {
    bool ok = false;
    bool was_dirty = false;
    SessionRecord session{};
    std::vector<PersistedChunkRecord> chunks;
    std::vector<ReplayEventRecord> events;
    size_t missing_chunk_files = 0;
    size_t restored_frames = 0;
    std::string error_message;
};

/// SQLite WAL-backed persistence layer for sessions, ring-buffer chunks (with pinned ref_count),
/// 20 Event Banks (1..20), full Event CRUD & filtering, and one-click Crash Recovery.
class SessionStore {
public:
    SessionStore() = default;
    ~SessionStore();

    SessionStore(const SessionStore &) = delete;
    SessionStore &operator=(const SessionStore &) = delete;

    /// Open (or create) SQLite database in WAL mode and initialize schema.
    bool open(const std::filesystem::path &db_path);
    void close();

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] std::filesystem::path db_path() const;
    [[nodiscard]] std::string journal_mode() const;
    [[nodiscard]] std::string last_error() const;

    /// Attach live ChunkIndex instances so chunk pin/ref_count changes mirror immediately into memory.
    void attach_chunk_index(uint32_t camera_id, ChunkIndex *index);
    void detach_chunk_index(uint32_t camera_id);

    // -----------------------------------------------------------------------
    // Sessions & Crash Recovery
    // -----------------------------------------------------------------------

    /// Start (or resume) a session and mark it dirty (clean_shutdown = 0) until mark_clean_shutdown().
    bool begin_session(
        const std::string &session_id,
        const std::string &name = "",
        const std::string &metadata_json = "{}");

    /// Record clean shutdown flag and checkpoint WAL.
    bool mark_clean_shutdown(const std::string &session_id);

    bool set_session_active_bank(const std::string &session_id, uint32_t bank_index);

    [[nodiscard]] std::optional<SessionRecord> get_session(const std::string &session_id) const;
    [[nodiscard]] std::vector<SessionRecord> list_sessions() const;
    [[nodiscard]] std::vector<SessionRecord> find_dirty_sessions() const;
    [[nodiscard]] bool has_unclean_shutdown() const;

    /// One-click crash recovery: restores persisted chunks (loading .idx.json when present)
    /// into target_indices (or attached indices), restores all events, and reconciles chunk ref_counts.
    CrashRecoveryResult recover_session(
        const std::string &session_id,
        const std::map<uint32_t, ChunkIndex *> &target_indices = {});

    /// Convenience helper: recovers the most recent session missing a clean shutdown marker.
    CrashRecoveryResult recover_latest_dirty_session(
        const std::map<uint32_t, ChunkIndex *> &target_indices = {});

    // -----------------------------------------------------------------------
    // Chunks & Pinned Reference Counting
    // -----------------------------------------------------------------------

    /// Insert or update a chunk row (preserving existing ref_count/pinned and linking any overlapping pinned events).
    bool upsert_chunk(const std::string &session_id, const ChunkMetadata &meta);
    bool mark_chunk_evicted(const std::string &session_id, uint32_t camera_id, uint64_t chunk_id);

    [[nodiscard]] std::optional<PersistedChunkRecord> get_chunk(
        const std::string &session_id,
        uint32_t camera_id,
        uint64_t chunk_id) const;

    [[nodiscard]] std::vector<PersistedChunkRecord> list_chunks(
        const std::string &session_id,
        bool include_evicted = false) const;

    [[nodiscard]] uint32_t chunk_ref_count(
        const std::string &session_id,
        uint32_t camera_id,
        uint64_t chunk_id) const;

    [[nodiscard]] bool is_chunk_pinned(
        const std::string &session_id,
        uint32_t camera_id,
        uint64_t chunk_id) const;

    // -----------------------------------------------------------------------
    // 20 Event Banks (1..20) & Event CRUD
    // -----------------------------------------------------------------------

    std::optional<ReplayEventRecord> create_event(ReplayEventRecord event);
    [[nodiscard]] std::optional<ReplayEventRecord> get_event(const std::string &event_id) const;
    [[nodiscard]] std::vector<ReplayEventRecord> list_events(const EventFilter &filter = {}) const;
    [[nodiscard]] std::vector<ReplayEventRecord> list_bank_events(
        uint32_t bank_index,
        const std::string &session_id = "") const;
    [[nodiscard]] size_t event_count(const EventFilter &filter = {}) const;

    bool rename_event(const std::string &event_id, const std::string &new_title);
    bool set_event_tags(const std::string &event_id, const std::vector<std::string> &tags);
    bool add_event_tag(const std::string &event_id, const std::string &tag);
    bool remove_event_tag(const std::string &event_id, const std::string &tag);
    bool set_event_star(const std::string &event_id, bool starred);
    bool trim_event(
        const std::string &event_id,
        int64_t new_in_pts_ns,
        int64_t new_out_pts_ns,
        const std::string &new_in_timecode = "",
        const std::string &new_out_timecode = "");
    bool set_event_angles_mask(const std::string &event_id, uint32_t angles_mask);
    bool set_event_played(const std::string &event_id, bool played);
    bool set_event_pinned(const std::string &event_id, bool pinned);
    bool set_event_thumbnail(const std::string &event_id, const std::string &thumbnail_path);
    bool move_event_to_bank(const std::string &event_id, uint32_t bank_index);
    bool overwrite_event(const ReplayEventRecord &event);
    bool delete_event(const std::string &event_id);

    /// Recompute ref_count and pinned flags for all chunks in a session and mirror to attached ChunkIndices.
    bool reconcile_session_pins(const std::string &session_id);

private:
    struct ChunkKey {
        uint32_t camera_id = 0;
        uint64_t chunk_id = 0;
        bool operator<(const ChunkKey &other) const noexcept {
            if (camera_id != other.camera_id) {
                return camera_id < other.camera_id;
            }
            return chunk_id < other.chunk_id;
        }
    };

    bool exec_sql_locked(const char *sql);
    bool initialize_schema_locked();
    void set_error_locked(std::string err) const;

    [[nodiscard]] std::optional<ReplayEventRecord> get_event_locked(const std::string &event_id) const;
    bool sync_event_chunk_links_locked(
        const std::string &event_id,
        const std::string &session_id,
        const ReplayEventRecord *event_if_active);
    bool refresh_chunk_ref_counts_locked(
        const std::string &session_id,
        const std::vector<ChunkKey> &keys);
    void mirror_ref_count_to_index_locked(uint32_t camera_id, uint64_t chunk_id, uint32_t ref_count) const;

    static int64_t current_epoch_ms();
    static std::string generate_event_id();
    static std::string serialize_tags(const std::vector<std::string> &tags);
    static std::vector<std::string> deserialize_tags(const std::string &json_str);
    static std::string to_lower_ascii(std::string_view input);

    mutable std::mutex mutex_;
    sqlite3 *db_ = nullptr;
    std::filesystem::path db_path_;
    mutable std::string last_error_;
    std::map<uint32_t, ChunkIndex *> attached_indices_;
};

} // namespace obs_pro_replay
