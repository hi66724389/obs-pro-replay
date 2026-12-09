#include "core/session-store.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <format>
#include <set>

namespace obs_pro_replay {

namespace {

class StmtGuard {
public:
    StmtGuard() = default;
    explicit StmtGuard(sqlite3_stmt *stmt) noexcept
        : stmt_(stmt) {}
    ~StmtGuard() {
        reset_handle();
    }

    StmtGuard(const StmtGuard &) = delete;
    StmtGuard &operator=(const StmtGuard &) = delete;

    [[nodiscard]] sqlite3_stmt *get() const noexcept { return stmt_; }
    [[nodiscard]] sqlite3_stmt **put() noexcept {
        reset_handle();
        return &stmt_;
    }

private:
    void reset_handle() noexcept {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
            stmt_ = nullptr;
        }
    }

    sqlite3_stmt *stmt_ = nullptr;
};

class TransactionGuard {
public:
    explicit TransactionGuard(sqlite3 *db) noexcept
        : db_(db) {
        if (db_ != nullptr) {
            active_ = (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK);
        }
    }

    ~TransactionGuard() {
        if (active_ && !committed_ && db_ != nullptr) {
            sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    }

    TransactionGuard(const TransactionGuard &) = delete;
    TransactionGuard &operator=(const TransactionGuard &) = delete;

    [[nodiscard]] bool is_active() const noexcept { return active_; }

    bool commit() noexcept {
        if (!active_ || db_ == nullptr) {
            return false;
        }
        const int rc = sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
        if (rc == SQLITE_OK) {
            committed_ = true;
            return true;
        }
        return false;
    }

private:
    sqlite3 *db_ = nullptr;
    bool active_ = false;
    bool committed_ = false;
};

std::string col_text(sqlite3_stmt *stmt, int col) {
    const unsigned char *ptr = sqlite3_column_text(stmt, col);
    if (ptr == nullptr) {
        return {};
    }
    const int bytes = sqlite3_column_bytes(stmt, col);
    return std::string(reinterpret_cast<const char *>(ptr), static_cast<size_t>(std::max(0, bytes)));
}

ChunkContainerFormat parse_container_str(std::string_view name) noexcept {
    if (name == "mpegts" || name == "ts") {
        return ChunkContainerFormat::MpegTs;
    }
    if (name == "fmp4") {
        return ChunkContainerFormat::FragmentedMp4;
    }
    return ChunkContainerFormat::Raw;
}

std::atomic<uint64_t> g_event_id_counter{1};

} // namespace

SessionStore::~SessionStore() {
    close();
}

int64_t SessionStore::current_epoch_ms() {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
}

std::string SessionStore::generate_event_id() {
    const uint64_t seq = g_event_id_counter.fetch_add(1, std::memory_order_relaxed);
    return std::format("evt_{}_{:06d}", current_epoch_ms(), seq);
}

std::string SessionStore::serialize_tags(const std::vector<std::string> &tags) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &t : tags) {
        if (!t.empty()) {
            arr.push_back(t);
        }
    }
    return arr.dump();
}

std::vector<std::string> SessionStore::deserialize_tags(const std::string &json_str) {
    std::vector<std::string> out;
    if (json_str.empty()) {
        return out;
    }
    try {
        const auto parsed = nlohmann::json::parse(json_str);
        if (parsed.is_array()) {
            for (const auto &item : parsed) {
                if (item.is_string()) {
                    out.push_back(item.get<std::string>());
                }
            }
        }
    } catch (...) {
        // Ignore malformed tag JSON and return what was parsed.
    }
    return out;
}

std::string SessionStore::to_lower_ascii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char ch : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

void SessionStore::set_error_locked(std::string err) const {
    last_error_ = std::move(err);
}

bool SessionStore::exec_sql_locked(const char *sql) {
    if (db_ == nullptr) {
        set_error_locked("SQLite database is not open");
        return false;
    }
    char *err_msg = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        if (err_msg != nullptr) {
            set_error_locked(err_msg);
            sqlite3_free(err_msg);
        } else {
            set_error_locked(sqlite3_errmsg(db_));
        }
        return false;
    }
    return true;
}

bool SessionStore::initialize_schema_locked() {
    static constexpr const char *kSchemaSql = R"SQL(
        CREATE TABLE IF NOT EXISTS sessions (
            session_id TEXT PRIMARY KEY,
            name TEXT NOT NULL DEFAULT '',
            started_at_ms INTEGER NOT NULL,
            ended_at_ms INTEGER NOT NULL DEFAULT 0,
            clean_shutdown INTEGER NOT NULL DEFAULT 0,
            active_bank INTEGER NOT NULL DEFAULT 1,
            metadata_json TEXT NOT NULL DEFAULT '{}'
        );

        CREATE TABLE IF NOT EXISTS chunks (
            session_id TEXT NOT NULL,
            camera_id INTEGER NOT NULL,
            chunk_id INTEGER NOT NULL,
            file_path TEXT NOT NULL DEFAULT '',
            index_file_path TEXT NOT NULL DEFAULT '',
            container TEXT NOT NULL DEFAULT 'raw',
            start_pts_ns INTEGER NOT NULL,
            end_pts_ns INTEGER NOT NULL,
            total_bytes INTEGER NOT NULL DEFAULT 0,
            first_frame_seq INTEGER NOT NULL DEFAULT 0,
            last_frame_seq INTEGER NOT NULL DEFAULT 0,
            frame_count INTEGER NOT NULL DEFAULT 0,
            keyframe_count INTEGER NOT NULL DEFAULT 0,
            ref_count INTEGER NOT NULL DEFAULT 0,
            pinned INTEGER NOT NULL DEFAULT 0,
            evicted INTEGER NOT NULL DEFAULT 0,
            PRIMARY KEY (session_id, camera_id, chunk_id),
            FOREIGN KEY (session_id) REFERENCES sessions(session_id) ON DELETE CASCADE
        );

        CREATE INDEX IF NOT EXISTS idx_chunks_session_pts
            ON chunks(session_id, camera_id, start_pts_ns, end_pts_ns);

        CREATE TABLE IF NOT EXISTS events (
            event_id TEXT PRIMARY KEY,
            session_id TEXT NOT NULL,
            bank_index INTEGER NOT NULL CHECK(bank_index BETWEEN 1 AND 20),
            title TEXT NOT NULL DEFAULT '',
            in_pts_ns INTEGER NOT NULL,
            out_pts_ns INTEGER NOT NULL,
            in_timecode TEXT NOT NULL DEFAULT '',
            out_timecode TEXT NOT NULL DEFAULT '',
            angles_mask INTEGER NOT NULL DEFAULT 15,
            tags_json TEXT NOT NULL DEFAULT '[]',
            starred INTEGER NOT NULL DEFAULT 0,
            played INTEGER NOT NULL DEFAULT 0,
            pinned INTEGER NOT NULL DEFAULT 1,
            thumbnail_path TEXT NOT NULL DEFAULT '',
            created_at_ms INTEGER NOT NULL DEFAULT 0,
            updated_at_ms INTEGER NOT NULL DEFAULT 0,
            FOREIGN KEY (session_id) REFERENCES sessions(session_id) ON DELETE CASCADE
        );

        CREATE INDEX IF NOT EXISTS idx_events_session_bank
            ON events(session_id, bank_index, created_at_ms);

        CREATE TABLE IF NOT EXISTS event_chunks (
            event_id TEXT NOT NULL,
            session_id TEXT NOT NULL,
            camera_id INTEGER NOT NULL,
            chunk_id INTEGER NOT NULL,
            PRIMARY KEY (event_id, session_id, camera_id, chunk_id),
            FOREIGN KEY (event_id) REFERENCES events(event_id) ON DELETE CASCADE,
            FOREIGN KEY (session_id, camera_id, chunk_id)
                REFERENCES chunks(session_id, camera_id, chunk_id) ON DELETE CASCADE
        );

        CREATE INDEX IF NOT EXISTS idx_event_chunks_chunk
            ON event_chunks(session_id, camera_id, chunk_id);
    )SQL";

    return exec_sql_locked(kSchemaSql);
}

bool SessionStore::open(const std::filesystem::path &db_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }

    db_path_ = db_path;
    if (!db_path.empty() && db_path != ":memory:") {
        const auto parent = db_path.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
        }
    }

    const std::string utf8_path = db_path.empty() ? std::string(":memory:") : db_path.generic_string();
    const int rc = sqlite3_open_v2(
        utf8_path.c_str(),
        &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK) {
        set_error_locked(db_ ? sqlite3_errmsg(db_) : "Failed to allocate SQLite handle");
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    }

    sqlite3_busy_timeout(db_, 5000);

    // Enable SQLite WAL mode for concurrent reads and crash-resilient writes.
    if (!exec_sql_locked("PRAGMA journal_mode=WAL;") ||
        !exec_sql_locked("PRAGMA synchronous=NORMAL;") ||
        !exec_sql_locked("PRAGMA foreign_keys=ON;")) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    if (!initialize_schema_locked()) {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }

    last_error_.clear();
    return true;
}

void SessionStore::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool SessionStore::is_open() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return db_ != nullptr;
}

std::filesystem::path SessionStore::db_path() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return db_path_;
}

std::string SessionStore::journal_mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return {};
    }
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, "PRAGMA journal_mode;", -1, stmt.put(), nullptr) != SQLITE_OK) {
        return {};
    }
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return col_text(stmt.get(), 0);
    }
    return {};
}

std::string SessionStore::last_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
}

void SessionStore::attach_chunk_index(uint32_t camera_id, ChunkIndex *index) {
    if (camera_id < kMinCameraCount || camera_id > kMaxCameraCount) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (index == nullptr) {
        attached_indices_.erase(camera_id);
    } else {
        attached_indices_[camera_id] = index;
    }
}

void SessionStore::detach_chunk_index(uint32_t camera_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    attached_indices_.erase(camera_id);
}

void SessionStore::mirror_ref_count_to_index_locked(
    uint32_t camera_id,
    uint64_t chunk_id,
    uint32_t ref_count) const {
    const auto it = attached_indices_.find(camera_id);
    if (it != attached_indices_.end() && it->second != nullptr) {
        it->second->set_chunk_ref_count(chunk_id, ref_count);
    }
}

bool SessionStore::begin_session(
    const std::string &session_id,
    const std::string &name,
    const std::string &metadata_json) {
    if (session_id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        set_error_locked("SQLite database is not open");
        return false;
    }

    static constexpr const char *kSql = R"SQL(
        INSERT INTO sessions (session_id, name, started_at_ms, ended_at_ms, clean_shutdown, active_bank, metadata_json)
        VALUES (?1, ?2, ?3, 0, 0, 1, ?4)
        ON CONFLICT(session_id) DO UPDATE SET
            name = CASE WHEN excluded.name != '' THEN excluded.name ELSE sessions.name END,
            clean_shutdown = 0,
            ended_at_ms = 0,
            metadata_json = CASE WHEN excluded.metadata_json != '{}' THEN excluded.metadata_json ELSE sessions.metadata_json END;
    )SQL";

    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    const int64_t now_ms = current_epoch_ms();
    sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 2, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 3, now_ms);
    sqlite3_bind_text(stmt.get(), 4, metadata_json.empty() ? "{}" : metadata_json.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return true;
}

bool SessionStore::mark_clean_shutdown(const std::string &session_id) {
    if (session_id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        set_error_locked("SQLite database is not open");
        return false;
    }

    static constexpr const char *kSql =
        "UPDATE sessions SET clean_shutdown = 1, ended_at_ms = ?1 WHERE session_id = ?2;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int64(stmt.get(), 1, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    const bool updated = sqlite3_changes(db_) > 0;
    // Best-effort WAL checkpoint on clean shutdown.
    sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
    return updated;
}

bool SessionStore::set_session_active_bank(const std::string &session_id, uint32_t bank_index) {
    if (session_id.empty() || bank_index < kMinEventBank || bank_index > kMaxEventBank) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }
    static constexpr const char *kSql = "UPDATE sessions SET active_bank = ?1 WHERE session_id = ?2;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int(stmt.get(), 1, static_cast<int>(bank_index));
    sqlite3_bind_text(stmt.get(), 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

std::optional<SessionRecord> SessionStore::get_session(const std::string &session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || session_id.empty()) {
        return std::nullopt;
    }
    static constexpr const char *kSql =
        "SELECT session_id, name, started_at_ms, ended_at_ms, clean_shutdown, active_bank, metadata_json "
        "FROM sessions WHERE session_id = ?1;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    SessionRecord rec{};
    rec.session_id = col_text(stmt.get(), 0);
    rec.name = col_text(stmt.get(), 1);
    rec.started_at_ms = sqlite3_column_int64(stmt.get(), 2);
    rec.ended_at_ms = sqlite3_column_int64(stmt.get(), 3);
    rec.clean_shutdown = sqlite3_column_int(stmt.get(), 4) != 0;
    rec.active_bank = static_cast<uint32_t>(std::clamp(sqlite3_column_int(stmt.get(), 5), 1, 20));
    rec.metadata_json = col_text(stmt.get(), 6);
    return rec;
}

std::vector<SessionRecord> SessionStore::list_sessions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SessionRecord> out;
    if (db_ == nullptr) {
        return out;
    }
    static constexpr const char *kSql =
        "SELECT session_id, name, started_at_ms, ended_at_ms, clean_shutdown, active_bank, metadata_json "
        "FROM sessions ORDER BY started_at_ms DESC, rowid DESC;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        return out;
    }
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        SessionRecord rec{};
        rec.session_id = col_text(stmt.get(), 0);
        rec.name = col_text(stmt.get(), 1);
        rec.started_at_ms = sqlite3_column_int64(stmt.get(), 2);
        rec.ended_at_ms = sqlite3_column_int64(stmt.get(), 3);
        rec.clean_shutdown = sqlite3_column_int(stmt.get(), 4) != 0;
        rec.active_bank = static_cast<uint32_t>(std::clamp(sqlite3_column_int(stmt.get(), 5), 1, 20));
        rec.metadata_json = col_text(stmt.get(), 6);
        out.push_back(std::move(rec));
    }
    return out;
}

std::vector<SessionRecord> SessionStore::find_dirty_sessions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SessionRecord> out;
    if (db_ == nullptr) {
        return out;
    }
    static constexpr const char *kSql =
        "SELECT session_id, name, started_at_ms, ended_at_ms, clean_shutdown, active_bank, metadata_json "
        "FROM sessions WHERE clean_shutdown = 0 ORDER BY started_at_ms DESC, rowid DESC;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        return out;
    }
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        SessionRecord rec{};
        rec.session_id = col_text(stmt.get(), 0);
        rec.name = col_text(stmt.get(), 1);
        rec.started_at_ms = sqlite3_column_int64(stmt.get(), 2);
        rec.ended_at_ms = sqlite3_column_int64(stmt.get(), 3);
        rec.clean_shutdown = false;
        rec.active_bank = static_cast<uint32_t>(std::clamp(sqlite3_column_int(stmt.get(), 5), 1, 20));
        rec.metadata_json = col_text(stmt.get(), 6);
        out.push_back(std::move(rec));
    }
    return out;
}

bool SessionStore::has_unclean_shutdown() const {
    return !find_dirty_sessions().empty();
}

bool SessionStore::refresh_chunk_ref_counts_locked(
    const std::string &session_id,
    const std::vector<ChunkKey> &keys) {
    if (db_ == nullptr || keys.empty()) {
        return true;
    }

    static constexpr const char *kCountSql =
        "SELECT COUNT(*) FROM event_chunks WHERE session_id = ?1 AND camera_id = ?2 AND chunk_id = ?3;";
    static constexpr const char *kUpdateSql =
        "UPDATE chunks SET ref_count = ?1, pinned = ?2 "
        "WHERE session_id = ?3 AND camera_id = ?4 AND chunk_id = ?5;";

    StmtGuard count_stmt;
    StmtGuard update_stmt;
    if (sqlite3_prepare_v2(db_, kCountSql, -1, count_stmt.put(), nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, kUpdateSql, -1, update_stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    for (const auto &key : keys) {
        sqlite3_reset(count_stmt.get());
        sqlite3_clear_bindings(count_stmt.get());
        sqlite3_bind_text(count_stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(count_stmt.get(), 2, static_cast<int>(key.camera_id));
        sqlite3_bind_int64(count_stmt.get(), 3, static_cast<sqlite3_int64>(key.chunk_id));

        uint32_t refs = 0;
        if (sqlite3_step(count_stmt.get()) == SQLITE_ROW) {
            refs = static_cast<uint32_t>(std::max(0, sqlite3_column_int(count_stmt.get(), 0)));
        }

        sqlite3_reset(update_stmt.get());
        sqlite3_clear_bindings(update_stmt.get());
        sqlite3_bind_int(update_stmt.get(), 1, static_cast<int>(refs));
        sqlite3_bind_int(update_stmt.get(), 2, refs > 0 ? 1 : 0);
        sqlite3_bind_text(update_stmt.get(), 3, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(update_stmt.get(), 4, static_cast<int>(key.camera_id));
        sqlite3_bind_int64(update_stmt.get(), 5, static_cast<sqlite3_int64>(key.chunk_id));
        if (sqlite3_step(update_stmt.get()) != SQLITE_DONE) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }

        mirror_ref_count_to_index_locked(key.camera_id, key.chunk_id, refs);
    }
    return true;
}

bool SessionStore::sync_event_chunk_links_locked(
    const std::string &event_id,
    const std::string &session_id,
    const ReplayEventRecord *event_if_active) {
    if (db_ == nullptr) {
        return false;
    }

    std::set<ChunkKey> affected;

    // 1. Collect previously linked chunks for this event.
    {
        static constexpr const char *kOldSql =
            "SELECT camera_id, chunk_id FROM event_chunks WHERE event_id = ?1;";
        StmtGuard stmt;
        if (sqlite3_prepare_v2(db_, kOldSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }
        sqlite3_bind_text(stmt.get(), 1, event_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            affected.insert(ChunkKey{
                .camera_id = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 0)),
                .chunk_id = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 1)),
            });
        }
    }

    // 2. Remove existing links for this event.
    {
        static constexpr const char *kDelSql = "DELETE FROM event_chunks WHERE event_id = ?1;";
        StmtGuard stmt;
        if (sqlite3_prepare_v2(db_, kDelSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }
        sqlite3_bind_text(stmt.get(), 1, event_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }
    }

    // 3. If event is active & pinned, link every non-evicted chunk overlapping [in_pts_ns, out_pts_ns]
    //    for all cameras enabled in angles_mask.
    if (event_if_active != nullptr && event_if_active->pinned) {
        static constexpr const char *kFindChunksSql =
            "SELECT camera_id, chunk_id FROM chunks "
            "WHERE session_id = ?1 AND evicted = 0 AND end_pts_ns >= ?2 AND start_pts_ns <= ?3;";
        static constexpr const char *kInsertLinkSql =
            "INSERT OR IGNORE INTO event_chunks (event_id, session_id, camera_id, chunk_id) "
            "VALUES (?1, ?2, ?3, ?4);";

        StmtGuard find_stmt;
        StmtGuard ins_stmt;
        if (sqlite3_prepare_v2(db_, kFindChunksSql, -1, find_stmt.put(), nullptr) != SQLITE_OK ||
            sqlite3_prepare_v2(db_, kInsertLinkSql, -1, ins_stmt.put(), nullptr) != SQLITE_OK) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }

        sqlite3_bind_text(find_stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(find_stmt.get(), 2, event_if_active->in_pts_ns);
        sqlite3_bind_int64(find_stmt.get(), 3, event_if_active->out_pts_ns);

        while (sqlite3_step(find_stmt.get()) == SQLITE_ROW) {
            const uint32_t cam_id = static_cast<uint32_t>(sqlite3_column_int(find_stmt.get(), 0));
            const uint64_t chunk_id = static_cast<uint64_t>(sqlite3_column_int64(find_stmt.get(), 1));
            if (!angles_mask_includes(event_if_active->angles_mask, cam_id)) {
                continue;
            }
            sqlite3_reset(ins_stmt.get());
            sqlite3_clear_bindings(ins_stmt.get());
            sqlite3_bind_text(ins_stmt.get(), 1, event_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins_stmt.get(), 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(ins_stmt.get(), 3, static_cast<int>(cam_id));
            sqlite3_bind_int64(ins_stmt.get(), 4, static_cast<sqlite3_int64>(chunk_id));
            if (sqlite3_step(ins_stmt.get()) != SQLITE_DONE) {
                set_error_locked(sqlite3_errmsg(db_));
                return false;
            }
            affected.insert(ChunkKey{.camera_id = cam_id, .chunk_id = chunk_id});
        }
    }

    // 4. Recompute ref_count and pinned for all affected chunks and mirror to live ChunkIndex.
    std::vector<ChunkKey> keys(affected.begin(), affected.end());
    return refresh_chunk_ref_counts_locked(session_id, keys);
}

bool SessionStore::upsert_chunk(const std::string &session_id, const ChunkMetadata &meta) {
    if (session_id.empty() || meta.chunk_id == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        set_error_locked("SQLite database is not open");
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    // Ensure session exists (auto-create dirty session if caller didn't explicitly call begin_session).
    {
        static constexpr const char *kEnsureSessionSql =
            "INSERT OR IGNORE INTO sessions (session_id, name, started_at_ms, ended_at_ms, clean_shutdown, active_bank, metadata_json) "
            "VALUES (?1, '', ?2, 0, 0, 1, '{}');";
        StmtGuard s;
        if (sqlite3_prepare_v2(db_, kEnsureSessionSql, -1, s.put(), nullptr) == SQLITE_OK) {
            sqlite3_bind_text(s.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(s.get(), 2, current_epoch_ms());
            sqlite3_step(s.get());
        }
    }

    static constexpr const char *kUpsertSql = R"SQL(
        INSERT INTO chunks (
            session_id, camera_id, chunk_id, file_path, index_file_path, container,
            start_pts_ns, end_pts_ns, total_bytes, first_frame_seq, last_frame_seq,
            frame_count, keyframe_count, ref_count, pinned, evicted
        ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, 0)
        ON CONFLICT(session_id, camera_id, chunk_id) DO UPDATE SET
            file_path = excluded.file_path,
            index_file_path = excluded.index_file_path,
            container = excluded.container,
            start_pts_ns = excluded.start_pts_ns,
            end_pts_ns = excluded.end_pts_ns,
            total_bytes = excluded.total_bytes,
            first_frame_seq = excluded.first_frame_seq,
            last_frame_seq = excluded.last_frame_seq,
            frame_count = excluded.frame_count,
            keyframe_count = excluded.keyframe_count,
            evicted = 0;
    )SQL";

    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kUpsertSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    const std::string fp = meta.file_path.generic_string();
    const std::string ip = meta.index_file_path.generic_string();
    const char *container_str = chunk_container_format_name(meta.container);

    sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 2, static_cast<int>(meta.camera_id));
    sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(meta.chunk_id));
    sqlite3_bind_text(stmt.get(), 4, fp.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 5, ip.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 6, container_str, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 7, meta.start_pts_ns);
    sqlite3_bind_int64(stmt.get(), 8, meta.end_pts_ns);
    sqlite3_bind_int64(stmt.get(), 9, static_cast<sqlite3_int64>(meta.total_bytes));
    sqlite3_bind_int64(stmt.get(), 10, static_cast<sqlite3_int64>(meta.first_frame_seq));
    sqlite3_bind_int64(stmt.get(), 11, static_cast<sqlite3_int64>(meta.last_frame_seq));
    sqlite3_bind_int(stmt.get(), 12, static_cast<int>(meta.frame_count));
    sqlite3_bind_int(stmt.get(), 13, static_cast<int>(meta.keyframe_count));
    sqlite3_bind_int(stmt.get(), 14, static_cast<int>(meta.ref_count));
    sqlite3_bind_int(stmt.get(), 15, (meta.pinned || meta.ref_count > 0) ? 1 : 0);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    // Link any already-existing pinned events that overlap this chunk's PTS range and include this camera.
    {
        static constexpr const char *kEventsSql =
            "SELECT event_id, angles_mask FROM events "
            "WHERE session_id = ?1 AND pinned = 1 AND out_pts_ns >= ?2 AND in_pts_ns <= ?3;";
        static constexpr const char *kInsLinkSql =
            "INSERT OR IGNORE INTO event_chunks (event_id, session_id, camera_id, chunk_id) "
            "VALUES (?1, ?2, ?3, ?4);";

        StmtGuard ev_stmt;
        StmtGuard ins_stmt;
        if (sqlite3_prepare_v2(db_, kEventsSql, -1, ev_stmt.put(), nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(db_, kInsLinkSql, -1, ins_stmt.put(), nullptr) == SQLITE_OK) {
            sqlite3_bind_text(ev_stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(ev_stmt.get(), 2, meta.start_pts_ns);
            sqlite3_bind_int64(ev_stmt.get(), 3, meta.end_pts_ns);

            bool linked_any = false;
            while (sqlite3_step(ev_stmt.get()) == SQLITE_ROW) {
                const std::string ev_id = col_text(ev_stmt.get(), 0);
                const uint32_t mask = static_cast<uint32_t>(sqlite3_column_int(ev_stmt.get(), 1));
                if (!angles_mask_includes(mask, meta.camera_id)) {
                    continue;
                }
                sqlite3_reset(ins_stmt.get());
                sqlite3_clear_bindings(ins_stmt.get());
                sqlite3_bind_text(ins_stmt.get(), 1, ev_id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(ins_stmt.get(), 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(ins_stmt.get(), 3, static_cast<int>(meta.camera_id));
                sqlite3_bind_int64(ins_stmt.get(), 4, static_cast<sqlite3_int64>(meta.chunk_id));
                sqlite3_step(ins_stmt.get());
                linked_any = true;
            }
            if (linked_any) {
                refresh_chunk_ref_counts_locked(
                    session_id,
                    {ChunkKey{.camera_id = meta.camera_id, .chunk_id = meta.chunk_id}});
            }
        }
    }

    return tx.commit();
}

bool SessionStore::mark_chunk_evicted(
    const std::string &session_id,
    uint32_t camera_id,
    uint64_t chunk_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || session_id.empty()) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE chunks SET evicted = 1 WHERE session_id = ?1 AND camera_id = ?2 AND chunk_id = ?3 AND pinned = 0;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 2, static_cast<int>(camera_id));
    sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(chunk_id));
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

std::optional<PersistedChunkRecord> SessionStore::get_chunk(
    const std::string &session_id,
    uint32_t camera_id,
    uint64_t chunk_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || session_id.empty()) {
        return std::nullopt;
    }
    static constexpr const char *kSql =
        "SELECT session_id, camera_id, chunk_id, file_path, index_file_path, container, "
        "start_pts_ns, end_pts_ns, total_bytes, first_frame_seq, last_frame_seq, "
        "frame_count, keyframe_count, ref_count, pinned, evicted "
        "FROM chunks WHERE session_id = ?1 AND camera_id = ?2 AND chunk_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 2, static_cast<int>(camera_id));
    sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(chunk_id));
    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }

    PersistedChunkRecord rec{};
    rec.session_id = col_text(stmt.get(), 0);
    rec.metadata.camera_id = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 1));
    rec.metadata.chunk_id = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 2));
    rec.metadata.file_path = col_text(stmt.get(), 3);
    rec.metadata.index_file_path = col_text(stmt.get(), 4);
    rec.metadata.container = parse_container_str(col_text(stmt.get(), 5));
    rec.metadata.start_pts_ns = sqlite3_column_int64(stmt.get(), 6);
    rec.metadata.end_pts_ns = sqlite3_column_int64(stmt.get(), 7);
    rec.metadata.total_bytes = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 8));
    rec.metadata.first_frame_seq = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 9));
    rec.metadata.last_frame_seq = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 10));
    rec.metadata.frame_count = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 11));
    rec.metadata.keyframe_count = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 12));
    rec.metadata.ref_count = static_cast<uint32_t>(std::max(0, sqlite3_column_int(stmt.get(), 13)));
    rec.metadata.pinned = sqlite3_column_int(stmt.get(), 14) != 0;
    rec.evicted = sqlite3_column_int(stmt.get(), 15) != 0;
    return rec;
}

std::vector<PersistedChunkRecord> SessionStore::list_chunks(
    const std::string &session_id,
    bool include_evicted) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PersistedChunkRecord> out;
    if (db_ == nullptr || session_id.empty()) {
        return out;
    }

    const char *sql =
        include_evicted
            ? "SELECT session_id, camera_id, chunk_id, file_path, index_file_path, container, "
              "start_pts_ns, end_pts_ns, total_bytes, first_frame_seq, last_frame_seq, "
              "frame_count, keyframe_count, ref_count, pinned, evicted "
              "FROM chunks WHERE session_id = ?1 ORDER BY camera_id ASC, chunk_id ASC;"
            : "SELECT session_id, camera_id, chunk_id, file_path, index_file_path, container, "
              "start_pts_ns, end_pts_ns, total_bytes, first_frame_seq, last_frame_seq, "
              "frame_count, keyframe_count, ref_count, pinned, evicted "
              "FROM chunks WHERE session_id = ?1 AND evicted = 0 ORDER BY camera_id ASC, chunk_id ASC;";

    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, sql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        return out;
    }
    sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        PersistedChunkRecord rec{};
        rec.session_id = col_text(stmt.get(), 0);
        rec.metadata.camera_id = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 1));
        rec.metadata.chunk_id = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 2));
        rec.metadata.file_path = col_text(stmt.get(), 3);
        rec.metadata.index_file_path = col_text(stmt.get(), 4);
        rec.metadata.container = parse_container_str(col_text(stmt.get(), 5));
        rec.metadata.start_pts_ns = sqlite3_column_int64(stmt.get(), 6);
        rec.metadata.end_pts_ns = sqlite3_column_int64(stmt.get(), 7);
        rec.metadata.total_bytes = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 8));
        rec.metadata.first_frame_seq = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 9));
        rec.metadata.last_frame_seq = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 10));
        rec.metadata.frame_count = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 11));
        rec.metadata.keyframe_count = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 12));
        rec.metadata.ref_count = static_cast<uint32_t>(std::max(0, sqlite3_column_int(stmt.get(), 13)));
        rec.metadata.pinned = sqlite3_column_int(stmt.get(), 14) != 0;
        rec.evicted = sqlite3_column_int(stmt.get(), 15) != 0;
        out.push_back(std::move(rec));
    }
    return out;
}

uint32_t SessionStore::chunk_ref_count(
    const std::string &session_id,
    uint32_t camera_id,
    uint64_t chunk_id) const {
    const auto rec = get_chunk(session_id, camera_id, chunk_id);
    return rec ? rec->metadata.ref_count : 0u;
}

bool SessionStore::is_chunk_pinned(
    const std::string &session_id,
    uint32_t camera_id,
    uint64_t chunk_id) const {
    const auto rec = get_chunk(session_id, camera_id, chunk_id);
    return rec && (rec->metadata.pinned || rec->metadata.ref_count > 0u);
}

std::optional<ReplayEventRecord> SessionStore::get_event_locked(const std::string &event_id) const {
    if (db_ == nullptr || event_id.empty()) {
        return std::nullopt;
    }
    static constexpr const char *kSql =
        "SELECT event_id, session_id, bank_index, title, in_pts_ns, out_pts_ns, "
        "in_timecode, out_timecode, angles_mask, tags_json, starred, played, pinned, "
        "thumbnail_path, created_at_ms, updated_at_ms "
        "FROM events WHERE event_id = ?1;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(stmt.get(), 1, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }

    ReplayEventRecord rec{};
    rec.event_id = col_text(stmt.get(), 0);
    rec.session_id = col_text(stmt.get(), 1);
    rec.bank_index = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 2));
    rec.title = col_text(stmt.get(), 3);
    rec.in_pts_ns = sqlite3_column_int64(stmt.get(), 4);
    rec.out_pts_ns = sqlite3_column_int64(stmt.get(), 5);
    rec.in_timecode = col_text(stmt.get(), 6);
    rec.out_timecode = col_text(stmt.get(), 7);
    rec.angles_mask = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 8));
    rec.tags = deserialize_tags(col_text(stmt.get(), 9));
    rec.starred = sqlite3_column_int(stmt.get(), 10) != 0;
    rec.played = sqlite3_column_int(stmt.get(), 11) != 0;
    rec.pinned = sqlite3_column_int(stmt.get(), 12) != 0;
    rec.thumbnail_path = col_text(stmt.get(), 13);
    rec.created_at_ms = sqlite3_column_int64(stmt.get(), 14);
    rec.updated_at_ms = sqlite3_column_int64(stmt.get(), 15);
    return rec;
}

std::optional<ReplayEventRecord> SessionStore::create_event(ReplayEventRecord event) {
    if (event.session_id.empty() ||
        event.bank_index < kMinEventBank ||
        event.bank_index > kMaxEventBank ||
        event.out_pts_ns <= event.in_pts_ns) {
        return std::nullopt;
    }
    if (event.event_id.empty()) {
        event.event_id = generate_event_id();
    }
    if (event.angles_mask == 0u) {
        event.angles_mask = camera_bit(1);
    }
    const int64_t now_ms = current_epoch_ms();
    if (event.created_at_ms == 0) {
        event.created_at_ms = now_ms;
    }
    event.updated_at_ms = now_ms;

    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        set_error_locked("SQLite database is not open");
        return std::nullopt;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return std::nullopt;
    }

    // Ensure parent session exists.
    {
        static constexpr const char *kEnsureSessionSql =
            "INSERT OR IGNORE INTO sessions (session_id, name, started_at_ms, ended_at_ms, clean_shutdown, active_bank, metadata_json) "
            "VALUES (?1, '', ?2, 0, 0, 1, '{}');";
        StmtGuard s;
        if (sqlite3_prepare_v2(db_, kEnsureSessionSql, -1, s.put(), nullptr) == SQLITE_OK) {
            sqlite3_bind_text(s.get(), 1, event.session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(s.get(), 2, now_ms);
            sqlite3_step(s.get());
        }
    }

    static constexpr const char *kSql = R"SQL(
        INSERT INTO events (
            event_id, session_id, bank_index, title, in_pts_ns, out_pts_ns,
            in_timecode, out_timecode, angles_mask, tags_json, starred, played, pinned,
            thumbnail_path, created_at_ms, updated_at_ms
        ) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16);
    )SQL";

    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return std::nullopt;
    }

    const std::string tags_json = serialize_tags(event.tags);
    sqlite3_bind_text(stmt.get(), 1, event.event_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 2, event.session_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 3, static_cast<int>(event.bank_index));
    sqlite3_bind_text(stmt.get(), 4, event.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 5, event.in_pts_ns);
    sqlite3_bind_int64(stmt.get(), 6, event.out_pts_ns);
    sqlite3_bind_text(stmt.get(), 7, event.in_timecode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 8, event.out_timecode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 9, static_cast<int>(event.angles_mask));
    sqlite3_bind_text(stmt.get(), 10, tags_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 11, event.starred ? 1 : 0);
    sqlite3_bind_int(stmt.get(), 12, event.played ? 1 : 0);
    sqlite3_bind_int(stmt.get(), 13, event.pinned ? 1 : 0);
    sqlite3_bind_text(stmt.get(), 14, event.thumbnail_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 15, event.created_at_ms);
    sqlite3_bind_int64(stmt.get(), 16, event.updated_at_ms);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return std::nullopt;
    }

    if (!sync_event_chunk_links_locked(event.event_id, event.session_id, &event)) {
        return std::nullopt;
    }

    if (!tx.commit()) {
        set_error_locked(sqlite3_errmsg(db_));
        return std::nullopt;
    }

    return event;
}

std::optional<ReplayEventRecord> SessionStore::get_event(const std::string &event_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return get_event_locked(event_id);
}

std::vector<ReplayEventRecord> SessionStore::list_events(const EventFilter &filter) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ReplayEventRecord> out;
    if (db_ == nullptr) {
        return out;
    }

    std::string sql =
        "SELECT event_id, session_id, bank_index, title, in_pts_ns, out_pts_ns, "
        "in_timecode, out_timecode, angles_mask, tags_json, starred, played, pinned, "
        "thumbnail_path, created_at_ms, updated_at_ms "
        "FROM events WHERE 1=1";

    if (filter.session_id.has_value() && !filter.session_id->empty()) {
        sql += " AND session_id = ?1";
    }
    if (filter.bank_index.has_value()) {
        sql += " AND bank_index = ?2";
    }
    if (filter.starred_only) {
        sql += " AND starred = 1";
    }
    if (filter.pinned_only) {
        sql += " AND pinned = 1";
    }
    if (filter.unplayed_only) {
        sql += " AND played = 0";
    }
    sql += " ORDER BY created_at_ms ASC, rowid ASC;";

    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, sql.c_str(), -1, stmt.put(), nullptr) != SQLITE_OK) {
        return out;
    }
    if (filter.session_id.has_value() && !filter.session_id->empty()) {
        sqlite3_bind_text(stmt.get(), 1, filter.session_id->c_str(), -1, SQLITE_TRANSIENT);
    }
    if (filter.bank_index.has_value()) {
        sqlite3_bind_int(stmt.get(), 2, static_cast<int>(*filter.bank_index));
    }

    const std::string kw_lower = to_lower_ascii(filter.keyword);
    const std::string tag_lower = to_lower_ascii(filter.tag);

    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        ReplayEventRecord rec{};
        rec.event_id = col_text(stmt.get(), 0);
        rec.session_id = col_text(stmt.get(), 1);
        rec.bank_index = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 2));
        rec.title = col_text(stmt.get(), 3);
        rec.in_pts_ns = sqlite3_column_int64(stmt.get(), 4);
        rec.out_pts_ns = sqlite3_column_int64(stmt.get(), 5);
        rec.in_timecode = col_text(stmt.get(), 6);
        rec.out_timecode = col_text(stmt.get(), 7);
        rec.angles_mask = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 8));
        rec.tags = deserialize_tags(col_text(stmt.get(), 9));
        rec.starred = sqlite3_column_int(stmt.get(), 10) != 0;
        rec.played = sqlite3_column_int(stmt.get(), 11) != 0;
        rec.pinned = sqlite3_column_int(stmt.get(), 12) != 0;
        rec.thumbnail_path = col_text(stmt.get(), 13);
        rec.created_at_ms = sqlite3_column_int64(stmt.get(), 14);
        rec.updated_at_ms = sqlite3_column_int64(stmt.get(), 15);

        if (!tag_lower.empty()) {
            bool tag_match = false;
            for (const auto &t : rec.tags) {
                if (to_lower_ascii(t) == tag_lower) {
                    tag_match = true;
                    break;
                }
            }
            if (!tag_match) {
                continue;
            }
        }

        if (!kw_lower.empty()) {
            bool kw_match = (to_lower_ascii(rec.title).find(kw_lower) != std::string::npos);
            if (!kw_match) {
                for (const auto &t : rec.tags) {
                    if (to_lower_ascii(t).find(kw_lower) != std::string::npos) {
                        kw_match = true;
                        break;
                    }
                }
            }
            if (!kw_match) {
                continue;
            }
        }

        out.push_back(std::move(rec));
    }
    return out;
}

std::vector<ReplayEventRecord> SessionStore::list_bank_events(
    uint32_t bank_index,
    const std::string &session_id) const {
    if (bank_index < kMinEventBank || bank_index > kMaxEventBank) {
        return {};
    }
    EventFilter filter{};
    filter.bank_index = bank_index;
    if (!session_id.empty()) {
        filter.session_id = session_id;
    }
    return list_events(filter);
}

size_t SessionStore::event_count(const EventFilter &filter) const {
    return list_events(filter).size();
}

bool SessionStore::rename_event(const std::string &event_id, const std::string &new_title) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || event_id.empty()) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE events SET title = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_text(stmt.get(), 1, new_title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 2, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionStore::set_event_tags(const std::string &event_id, const std::vector<std::string> &tags) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || event_id.empty()) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE events SET tags_json = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    const std::string tags_json = serialize_tags(tags);
    sqlite3_bind_text(stmt.get(), 1, tags_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 2, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionStore::add_event_tag(const std::string &event_id, const std::string &tag) {
    if (tag.empty()) {
        return false;
    }
    auto ev = get_event(event_id);
    if (!ev) {
        return false;
    }
    const std::string tag_lower = to_lower_ascii(tag);
    for (const auto &existing : ev->tags) {
        if (to_lower_ascii(existing) == tag_lower) {
            return true;
        }
    }
    ev->tags.push_back(tag);
    return set_event_tags(event_id, ev->tags);
}

bool SessionStore::remove_event_tag(const std::string &event_id, const std::string &tag) {
    auto ev = get_event(event_id);
    if (!ev) {
        return false;
    }
    const std::string tag_lower = to_lower_ascii(tag);
    std::erase_if(ev->tags, [&](const std::string &existing) {
        return to_lower_ascii(existing) == tag_lower;
    });
    return set_event_tags(event_id, ev->tags);
}

bool SessionStore::set_event_star(const std::string &event_id, bool starred) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || event_id.empty()) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE events SET starred = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int(stmt.get(), 1, starred ? 1 : 0);
    sqlite3_bind_int64(stmt.get(), 2, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionStore::trim_event(
    const std::string &event_id,
    int64_t new_in_pts_ns,
    int64_t new_out_pts_ns,
    const std::string &new_in_timecode,
    const std::string &new_out_timecode) {
    if (event_id.empty() || new_out_pts_ns <= new_in_pts_ns) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }

    auto ev = get_event_locked(event_id);
    if (!ev) {
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    ev->in_pts_ns = new_in_pts_ns;
    ev->out_pts_ns = new_out_pts_ns;
    if (!new_in_timecode.empty()) {
        ev->in_timecode = new_in_timecode;
    }
    if (!new_out_timecode.empty()) {
        ev->out_timecode = new_out_timecode;
    }
    ev->updated_at_ms = current_epoch_ms();

    static constexpr const char *kSql =
        "UPDATE events SET in_pts_ns = ?1, out_pts_ns = ?2, in_timecode = ?3, out_timecode = ?4, "
        "updated_at_ms = ?5 WHERE event_id = ?6;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int64(stmt.get(), 1, ev->in_pts_ns);
    sqlite3_bind_int64(stmt.get(), 2, ev->out_pts_ns);
    sqlite3_bind_text(stmt.get(), 3, ev->in_timecode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 4, ev->out_timecode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 5, ev->updated_at_ms);
    sqlite3_bind_text(stmt.get(), 6, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    if (!sync_event_chunk_links_locked(ev->event_id, ev->session_id, &(*ev))) {
        return false;
    }
    return tx.commit();
}

bool SessionStore::set_event_angles_mask(const std::string &event_id, uint32_t angles_mask) {
    if (event_id.empty() || angles_mask == 0u) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }
    auto ev = get_event_locked(event_id);
    if (!ev) {
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    ev->angles_mask = angles_mask & kAllCamerasMask;
    ev->updated_at_ms = current_epoch_ms();

    static constexpr const char *kSql =
        "UPDATE events SET angles_mask = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int(stmt.get(), 1, static_cast<int>(ev->angles_mask));
    sqlite3_bind_int64(stmt.get(), 2, ev->updated_at_ms);
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    if (!sync_event_chunk_links_locked(ev->event_id, ev->session_id, &(*ev))) {
        return false;
    }
    return tx.commit();
}

bool SessionStore::set_event_played(const std::string &event_id, bool played) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || event_id.empty()) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE events SET played = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int(stmt.get(), 1, played ? 1 : 0);
    sqlite3_bind_int64(stmt.get(), 2, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionStore::set_event_pinned(const std::string &event_id, bool pinned) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || event_id.empty()) {
        return false;
    }
    auto ev = get_event_locked(event_id);
    if (!ev) {
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    ev->pinned = pinned;
    ev->updated_at_ms = current_epoch_ms();

    static constexpr const char *kSql =
        "UPDATE events SET pinned = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int(stmt.get(), 1, pinned ? 1 : 0);
    sqlite3_bind_int64(stmt.get(), 2, ev->updated_at_ms);
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    if (!sync_event_chunk_links_locked(ev->event_id, ev->session_id, &(*ev))) {
        return false;
    }
    return tx.commit();
}

bool SessionStore::set_event_thumbnail(const std::string &event_id, const std::string &thumbnail_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr || event_id.empty()) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE events SET thumbnail_path = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_text(stmt.get(), 1, thumbnail_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 2, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionStore::move_event_to_bank(const std::string &event_id, uint32_t bank_index) {
    if (event_id.empty() || bank_index < kMinEventBank || bank_index > kMaxEventBank) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }
    static constexpr const char *kSql =
        "UPDATE events SET bank_index = ?1, updated_at_ms = ?2 WHERE event_id = ?3;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_int(stmt.get(), 1, static_cast<int>(bank_index));
    sqlite3_bind_int64(stmt.get(), 2, current_epoch_ms());
    sqlite3_bind_text(stmt.get(), 3, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    return sqlite3_changes(db_) > 0;
}

bool SessionStore::overwrite_event(const ReplayEventRecord &event) {
    if (event.event_id.empty() ||
        event.bank_index < kMinEventBank ||
        event.bank_index > kMaxEventBank ||
        event.out_pts_ns <= event.in_pts_ns) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }
    const auto existing = get_event_locked(event.event_id);
    if (!existing) {
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    ReplayEventRecord updated = event;
    updated.session_id = existing->session_id;
    if (updated.angles_mask == 0u) {
        updated.angles_mask = camera_bit(1);
    }
    updated.updated_at_ms = current_epoch_ms();

    static constexpr const char *kSql = R"SQL(
        UPDATE events SET
            bank_index = ?1, title = ?2, in_pts_ns = ?3, out_pts_ns = ?4,
            in_timecode = ?5, out_timecode = ?6, angles_mask = ?7, tags_json = ?8,
            starred = ?9, played = ?10, pinned = ?11, thumbnail_path = ?12, updated_at_ms = ?13
        WHERE event_id = ?14;
    )SQL";

    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    const std::string tags_json = serialize_tags(updated.tags);
    sqlite3_bind_int(stmt.get(), 1, static_cast<int>(updated.bank_index));
    sqlite3_bind_text(stmt.get(), 2, updated.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 3, updated.in_pts_ns);
    sqlite3_bind_int64(stmt.get(), 4, updated.out_pts_ns);
    sqlite3_bind_text(stmt.get(), 5, updated.in_timecode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 6, updated.out_timecode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 7, static_cast<int>(updated.angles_mask));
    sqlite3_bind_text(stmt.get(), 8, tags_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 9, updated.starred ? 1 : 0);
    sqlite3_bind_int(stmt.get(), 10, updated.played ? 1 : 0);
    sqlite3_bind_int(stmt.get(), 11, updated.pinned ? 1 : 0);
    sqlite3_bind_text(stmt.get(), 12, updated.thumbnail_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 13, updated.updated_at_ms);
    sqlite3_bind_text(stmt.get(), 14, updated.event_id.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    if (!sync_event_chunk_links_locked(updated.event_id, updated.session_id, &updated)) {
        return false;
    }
    return tx.commit();
}

bool SessionStore::delete_event(const std::string &event_id) {
    if (event_id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }

    const auto existing = get_event_locked(event_id);
    if (!existing) {
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    // First unlink chunks and decrement their ref_counts (mirroring into live ChunkIndex).
    if (!sync_event_chunk_links_locked(event_id, existing->session_id, nullptr)) {
        return false;
    }

    static constexpr const char *kDelSql = "DELETE FROM events WHERE event_id = ?1;";
    StmtGuard stmt;
    if (sqlite3_prepare_v2(db_, kDelSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }
    sqlite3_bind_text(stmt.get(), 1, event_id.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    return tx.commit();
}

bool SessionStore::reconcile_session_pins(const std::string &session_id) {
    if (session_id.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_ == nullptr) {
        return false;
    }

    TransactionGuard tx(db_);
    if (!tx.is_active()) {
        set_error_locked(sqlite3_errmsg(db_));
        return false;
    }

    // Collect all chunks in this session.
    std::vector<ChunkKey> all_chunks;
    {
        static constexpr const char *kChunksSql =
            "SELECT camera_id, chunk_id FROM chunks WHERE session_id = ?1;";
        StmtGuard stmt;
        if (sqlite3_prepare_v2(db_, kChunksSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }
        sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            all_chunks.push_back(ChunkKey{
                .camera_id = static_cast<uint32_t>(sqlite3_column_int(stmt.get(), 0)),
                .chunk_id = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 1)),
            });
        }
    }

    // Clear all event_chunks for this session and rebuild from active pinned events.
    {
        static constexpr const char *kClearSql = "DELETE FROM event_chunks WHERE session_id = ?1;";
        StmtGuard stmt;
        if (sqlite3_prepare_v2(db_, kClearSql, -1, stmt.put(), nullptr) != SQLITE_OK) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }
        sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
            set_error_locked(sqlite3_errmsg(db_));
            return false;
        }
    }

    std::vector<ReplayEventRecord> pinned_events;
    {
        static constexpr const char *kEventsSql =
            "SELECT event_id FROM events WHERE session_id = ?1 AND pinned = 1;";
        StmtGuard stmt;
        if (sqlite3_prepare_v2(db_, kEventsSql, -1, stmt.put(), nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt.get(), 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
            while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
                if (auto ev = get_event_locked(col_text(stmt.get(), 0))) {
                    pinned_events.push_back(std::move(*ev));
                }
            }
        }
    }

    for (const auto &ev : pinned_events) {
        if (!sync_event_chunk_links_locked(ev.event_id, session_id, &ev)) {
            return false;
        }
    }

    if (!refresh_chunk_ref_counts_locked(session_id, all_chunks)) {
        return false;
    }

    return tx.commit();
}

CrashRecoveryResult SessionStore::recover_session(
    const std::string &session_id,
    const std::map<uint32_t, ChunkIndex *> &target_indices) {
    CrashRecoveryResult result{};
    const auto session = get_session(session_id);
    if (!session) {
        result.ok = false;
        result.error_message = "Session not found: " + session_id;
        return result;
    }

    result.session = *session;
    result.was_dirty = !session->clean_shutdown;

    // Reconcile pinned chunk reference counts first.
    (void)reconcile_session_pins(session_id);

    result.chunks = list_chunks(session_id, /*include_evicted=*/false);
    EventFilter ev_filter{};
    ev_filter.session_id = session_id;
    result.events = list_events(ev_filter);

    auto resolve_index = [&](uint32_t cam_id) -> ChunkIndex * {
        if (const auto it = target_indices.find(cam_id); it != target_indices.end() && it->second != nullptr) {
            return it->second;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = attached_indices_.find(cam_id);
            it != attached_indices_.end() && it->second != nullptr) {
            return it->second;
        }
        return nullptr;
    };

    for (const auto &chunk_rec : result.chunks) {
        const auto &meta = chunk_rec.metadata;
        const bool has_disk_path = !meta.file_path.empty();
        if (has_disk_path && !std::filesystem::exists(meta.file_path)) {
            ++result.missing_chunk_files;
            continue;
        }

        ChunkIndex *idx = resolve_index(meta.camera_id);
        if (idx == nullptr) {
            continue;
        }

        // Skip if already present in the ChunkIndex.
        if (idx->get_chunk(meta.chunk_id).has_value()) {
            idx->set_chunk_ref_count(meta.chunk_id, meta.ref_count);
            continue;
        }

        const size_t before_frames = idx->total_frames();
        bool loaded_from_json = false;
        if (!meta.index_file_path.empty() && std::filesystem::exists(meta.index_file_path)) {
            loaded_from_json = idx->load_chunk_index_json(meta.index_file_path);
        }
        if (!loaded_from_json) {
            idx->register_chunk(meta);
        } else {
            const size_t after_frames = idx->total_frames();
            if (after_frames >= before_frames) {
                result.restored_frames += (after_frames - before_frames);
            }
        }
        idx->set_chunk_ref_count(meta.chunk_id, meta.ref_count);
    }

    result.ok = true;
    return result;
}

CrashRecoveryResult SessionStore::recover_latest_dirty_session(
    const std::map<uint32_t, ChunkIndex *> &target_indices) {
    const auto dirty = find_dirty_sessions();
    if (dirty.empty()) {
        CrashRecoveryResult res{};
        res.ok = false;
        res.was_dirty = false;
        res.error_message = "No dirty sessions found requiring crash recovery";
        return res;
    }
    return recover_session(dirty.front().session_id, target_indices);
}

} // namespace obs_pro_replay
