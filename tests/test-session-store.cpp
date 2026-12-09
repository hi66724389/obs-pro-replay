#include "core/session-store.hpp"
#include "ingest/chunk-writer.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

namespace obs_pro_replay {
namespace {

class TempDirGuard {
public:
    explicit TempDirGuard(std::string suffix) {
        path_ = std::filesystem::temp_directory_path() / ("obs_pro_replay_p3_" + suffix);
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

TEST(SessionStoreTest, WalModeTwentyEventBanksCrudAndFiltering) {
    TempDirGuard dir("wal_banks_crud");
    const auto db_path = dir.path() / "replay.sqlite3";

    SessionStore store;
    ASSERT_TRUE(store.open(db_path));
    EXPECT_TRUE(store.is_open());
    EXPECT_EQ(store.journal_mode(), "wal");

    const std::string sid = "sess_wal_01";
    ASSERT_TRUE(store.begin_session(sid, "Grand Finals"));

    // Create events across all 20 Event Banks (1..20)
    for (uint32_t bank = kMinEventBank; bank <= kMaxEventBank; ++bank) {
        ReplayEventRecord ev{};
        ev.session_id = sid;
        ev.bank_index = bank;
        ev.title = "Bank " + std::to_string(bank) + " Highlight";
        ev.in_pts_ns = static_cast<int64_t>(bank) * 1'000'000'000LL;
        ev.out_pts_ns = ev.in_pts_ns + 2'000'000'000LL;
        ev.angles_mask = camera_bit(1) | camera_bit(2);
        ev.tags = (bank % 2 == 0) ? std::vector<std::string>{"goal", "even"}
                                  : std::vector<std::string>{"save", "odd"};
        ev.starred = (bank == 1 || bank == 20);

        const auto created = store.create_event(ev);
        ASSERT_TRUE(created.has_value());
        EXPECT_EQ(created->bank_index, bank);
    }

    // Out-of-range bank indices (0 and 21) must be rejected
    ReplayEventRecord invalid_low{};
    invalid_low.session_id = sid;
    invalid_low.bank_index = 0;
    invalid_low.in_pts_ns = 0;
    invalid_low.out_pts_ns = 1'000'000'000LL;
    EXPECT_FALSE(store.create_event(invalid_low).has_value());

    ReplayEventRecord invalid_high = invalid_low;
    invalid_high.bank_index = 21;
    EXPECT_FALSE(store.create_event(invalid_high).has_value());

    EXPECT_EQ(store.event_count(EventFilter{.session_id = sid}), 20u);
    EXPECT_EQ(store.list_bank_events(20, sid).size(), 1u);

    // Exercise full Event CRUD on bank 1's event
    const auto bank1 = store.list_bank_events(1, sid);
    ASSERT_EQ(bank1.size(), 1u);
    const std::string eid = bank1[0].event_id;

    EXPECT_TRUE(store.rename_event(eid, "Clutch Ace Final Round"));
    EXPECT_TRUE(store.add_event_tag(eid, "Clutch"));
    EXPECT_TRUE(store.remove_event_tag(eid, "odd"));
    EXPECT_TRUE(store.set_event_star(eid, true));
    EXPECT_TRUE(store.set_event_played(eid, true));
    EXPECT_TRUE(store.set_event_angles_mask(eid, camera_bit(1) | camera_bit(3) | camera_bit(4)));
    EXPECT_TRUE(store.trim_event(eid, 1'200'000'000LL, 2'800'000'000LL, "00:00:01:12", "00:00:02:48"));
    EXPECT_TRUE(store.set_event_pinned(eid, false));
    EXPECT_TRUE(store.move_event_to_bank(eid, 5));

    const auto updated = store.get_event(eid);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(updated->title, "Clutch Ace Final Round");
    EXPECT_EQ(updated->bank_index, 5u);
    EXPECT_EQ(updated->in_pts_ns, 1'200'000'000LL);
    EXPECT_EQ(updated->out_pts_ns, 2'800'000'000LL);
    EXPECT_EQ(updated->in_timecode, "00:00:01:12");
    EXPECT_EQ(updated->out_timecode, "00:00:02:48");
    EXPECT_EQ(updated->angles_mask, camera_bit(1) | camera_bit(3) | camera_bit(4));
    EXPECT_TRUE(updated->starred);
    EXPECT_TRUE(updated->played);
    EXPECT_FALSE(updated->pinned);

    // Keyword and tag filtering (case-insensitive)
    EventFilter kw_filter{};
    kw_filter.session_id = sid;
    kw_filter.keyword = "clutch";
    const auto kw_matches = store.list_events(kw_filter);
    ASSERT_EQ(kw_matches.size(), 1u);
    EXPECT_EQ(kw_matches[0].event_id, eid);

    EventFilter tag_filter{};
    tag_filter.session_id = sid;
    tag_filter.tag = "GOAL";
    EXPECT_EQ(store.list_events(tag_filter).size(), 10u);

    EventFilter star_filter{};
    star_filter.session_id = sid;
    star_filter.starred_only = true;
    EXPECT_EQ(store.list_events(star_filter).size(), 2u);

    // Delete event and verify removal
    EXPECT_TRUE(store.delete_event(eid));
    EXPECT_FALSE(store.get_event(eid).has_value());
    EXPECT_EQ(store.event_count(EventFilter{.session_id = sid}), 19u);
}

TEST(SessionStoreTest, CrashRecoveryRestoresChunksFramesAndEventsAfterForcedClose) {
    TempDirGuard dir("crash_recovery");
    const auto db_path = dir.path() / "crash_test.sqlite3";
    const auto chunk_dir = dir.path() / "chunks";
    constexpr int64_t kFrameDurNs = 100'000'000LL; // 10 fps
    const std::string sid = "sess_crash_01";

    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    // Phase A: Live recording writes chunks + .idx.json + Replay Events, then crashes (no mark_clean_shutdown).
    {
        SessionStore store;
        ASSERT_TRUE(store.open(db_path));
        ASSERT_TRUE(store.begin_session(sid, "Tournament Match 3"));

        ChunkWriterConfig cfg{};
        cfg.camera_id = 1;
        cfg.output_directory = chunk_dir;
        cfg.chunk_prefix = "cam1_";
        cfg.chunk_extension = ".ts";
        cfg.container = ChunkContainerFormat::MpegTs;
        cfg.chunk_duration_sec = 1.0;
        cfg.max_ring_chunks = 10;
        cfg.write_to_disk = true;
        cfg.persist_index = true;

        ChunkWriter writer(cfg);
        writer.attach_session_store(&store, sid);

        const std::vector<uint8_t> nal = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21};
        for (int i = 0; i < 30; ++i) {
            const int64_t pts = i * kFrameDurNs;
            writer.write_packet(EncodedPacket{
                .master_pts_ns = pts,
                .timecode = clock.pts_to_timecode(pts),
                .is_keyframe = (i % 5 == 0),
                .data = nal,
            });
        }
        writer.flush();

        ReplayEventRecord ev{};
        ev.session_id = sid;
        ev.bank_index = 3;
        ev.title = "Boss Fight Replay";
        ev.in_pts_ns = 1'000'000'000LL;
        ev.out_pts_ns = 2'500'000'000LL;
        ev.angles_mask = camera_bit(1);
        ev.tags = {"boss", "replay"};
        ASSERT_TRUE(store.create_event(ev).has_value());

        // Simulate abrupt crash / process termination: close without mark_clean_shutdown().
        store.close();
    }

    // Phase B: Restart with fresh SessionStore & empty ChunkIndex, detect dirty session, and recover!
    {
        SessionStore reopened;
        ASSERT_TRUE(reopened.open(db_path));
        EXPECT_TRUE(reopened.has_unclean_shutdown());

        const auto dirty = reopened.find_dirty_sessions();
        ASSERT_EQ(dirty.size(), 1u);
        EXPECT_EQ(dirty[0].session_id, sid);
        EXPECT_FALSE(dirty[0].clean_shutdown);

        ChunkIndex recovered_cam1_index;
        const auto rec = reopened.recover_latest_dirty_session({{1u, &recovered_cam1_index}});
        ASSERT_TRUE(rec.ok);
        EXPECT_TRUE(rec.was_dirty);
        EXPECT_EQ(rec.session.session_id, sid);
        EXPECT_EQ(rec.missing_chunk_files, 0u);
        EXPECT_EQ(rec.chunks.size(), 3u);
        EXPECT_EQ(rec.events.size(), 1u);
        EXPECT_EQ(rec.events[0].title, "Boss Fight Replay");
        EXPECT_EQ(rec.events[0].bank_index, 3u);

        // Verify ChunkIndex frames and pinned ref_counts were restored intact
        EXPECT_EQ(recovered_cam1_index.active_chunk_count(), 3u);
        EXPECT_EQ(recovered_cam1_index.total_frames(), 30u);
        EXPECT_FALSE(recovered_cam1_index.is_chunk_pinned(1));
        EXPECT_TRUE(recovered_cam1_index.is_chunk_pinned(2));
        EXPECT_TRUE(recovered_cam1_index.is_chunk_pinned(3));
        EXPECT_EQ(recovered_cam1_index.chunk_ref_count(2), 1u);
        EXPECT_EQ(recovered_cam1_index.chunk_ref_count(3), 1u);

        // Clean shutdown clears dirty detection
        EXPECT_TRUE(reopened.mark_clean_shutdown(sid));
        EXPECT_FALSE(reopened.has_unclean_shutdown());
    }
}

TEST(SessionStoreTest, PinnedChunkReferenceCountingProtectsFromRingEvictionUntilReleased) {
    TempDirGuard dir("pinned_refcount");
    const auto db_path = dir.path() / "pin_test.sqlite3";
    const auto chunk_dir = dir.path() / "chunks";
    constexpr int64_t kFrameDurNs = 100'000'000LL; // 10 fps -> 10 frames per 1s chunk
    const std::string sid = "sess_pin_01";

    MasterClock clock(
        MasterClockConfig{.frame_rate = FrameRate{10, 1, false}, .start_mode = TimecodeStartMode::ZeroStart},
        []() { return 0LL; });

    SessionStore store;
    ASSERT_TRUE(store.open(db_path));
    ASSERT_TRUE(store.begin_session(sid, "Pinned RefCount Test"));

    ChunkWriterConfig cfg{};
    cfg.camera_id = 1;
    cfg.output_directory = chunk_dir;
    cfg.chunk_prefix = "cam1_chunk_";
    cfg.chunk_extension = ".ts";
    cfg.chunk_duration_sec = 1.0;
    cfg.max_ring_chunks = 3; // Ring normally keeps only 3 newest chunks
    cfg.write_to_disk = true;

    ChunkWriter writer(cfg);
    writer.attach_session_store(&store, sid);

    const std::vector<uint8_t> payload(128, 0x33);
    auto write_frames = [&](int start_frame, int count) {
        for (int i = start_frame; i < start_frame + count; ++i) {
            const int64_t pts = i * kFrameDurNs;
            writer.write_packet(EncodedPacket{
                .master_pts_ns = pts,
                .timecode = clock.pts_to_timecode(pts),
                .is_keyframe = (i % 5 == 0),
                .data = payload,
            });
        }
    };

    // Write chunks 1 (0..0.9s), 2 (1.0..1.9s), 3 (2.0..2.9s)
    write_frames(0, 30);
    writer.flush();

    ASSERT_EQ(writer.index().active_chunk_count(), 3u);

    // Event A covers chunk 2 (1.2s..1.8s) -> chunk 2 ref_count = 1
    ReplayEventRecord ev_a{};
    ev_a.session_id = sid;
    ev_a.bank_index = 1;
    ev_a.title = "Event A";
    ev_a.in_pts_ns = 1'200'000'000LL;
    ev_a.out_pts_ns = 1'800'000'000LL;
    ev_a.angles_mask = camera_bit(1);
    const auto created_a = store.create_event(ev_a);
    ASSERT_TRUE(created_a.has_value());

    // Event B overlaps chunk 2 & chunk 3 (1.5s..2.5s) -> chunk 2 ref_count = 2, chunk 3 ref_count = 1
    ReplayEventRecord ev_b{};
    ev_b.session_id = sid;
    ev_b.bank_index = 2;
    ev_b.title = "Event B";
    ev_b.in_pts_ns = 1'500'000'000LL;
    ev_b.out_pts_ns = 2'500'000'000LL;
    ev_b.angles_mask = camera_bit(1);
    const auto created_b = store.create_event(ev_b);
    ASSERT_TRUE(created_b.has_value());

    EXPECT_EQ(store.chunk_ref_count(sid, 1, 1), 0u);
    EXPECT_EQ(store.chunk_ref_count(sid, 1, 2), 2u);
    EXPECT_EQ(store.chunk_ref_count(sid, 1, 3), 1u);
    EXPECT_TRUE(writer.index().is_chunk_pinned(2));
    EXPECT_TRUE(writer.index().is_chunk_pinned(3));

    // Write chunks 4 (3.0..3.9s), 5 (4.0..4.9s), 6 (5.0..5.9s) -> well past max_ring_chunks=3!
    // Unpinned chunks (1, 4) should be evicted, while PINNED chunks 2 & 3 MUST remain on disk and in index!
    write_frames(30, 30);
    writer.flush();

    EXPECT_FALSE(std::filesystem::exists(chunk_dir / "cam1_chunk_000001.ts"));
    EXPECT_TRUE(std::filesystem::exists(chunk_dir / "cam1_chunk_000002.ts"));
    EXPECT_TRUE(std::filesystem::exists(chunk_dir / "cam1_chunk_000003.ts"));
    EXPECT_TRUE(writer.index().get_chunk(2).has_value());
    EXPECT_TRUE(writer.index().get_chunk(3).has_value());

    // Delete Event A -> chunk 2 ref_count drops from 2 -> 1 (still PINNED by Event B!)
    ASSERT_TRUE(store.delete_event(created_a->event_id));
    EXPECT_EQ(store.chunk_ref_count(sid, 1, 2), 1u);
    EXPECT_TRUE(store.is_chunk_pinned(sid, 1, 2));
    EXPECT_TRUE(writer.index().is_chunk_pinned(2));

    // Reclaim must NOT delete chunk 2 or chunk 3 yet
    writer.reclaim_unpinned_chunks();
    EXPECT_TRUE(std::filesystem::exists(chunk_dir / "cam1_chunk_000002.ts"));
    EXPECT_TRUE(std::filesystem::exists(chunk_dir / "cam1_chunk_000003.ts"));

    // Delete Event B -> both chunk 2 and chunk 3 drop to ref_count == 0 and are released!
    ASSERT_TRUE(store.delete_event(created_b->event_id));
    EXPECT_EQ(store.chunk_ref_count(sid, 1, 2), 0u);
    EXPECT_EQ(store.chunk_ref_count(sid, 1, 3), 0u);
    EXPECT_FALSE(store.is_chunk_pinned(sid, 1, 2));
    EXPECT_FALSE(store.is_chunk_pinned(sid, 1, 3));

    // Reclaim immediately evicts newly unpinned old chunks 2 & 3 while preserving the 3 newest chunks (4, 5, 6)
    const size_t reclaimed = writer.reclaim_unpinned_chunks();
    EXPECT_EQ(reclaimed, 2u);
    EXPECT_FALSE(std::filesystem::exists(chunk_dir / "cam1_chunk_000002.ts"));
    EXPECT_FALSE(std::filesystem::exists(chunk_dir / "cam1_chunk_000003.ts"));
    EXPECT_FALSE(writer.index().get_chunk(2).has_value());
    EXPECT_FALSE(writer.index().get_chunk(3).has_value());
    EXPECT_EQ(writer.index().active_chunk_count(), 3u);
}

} // namespace
} // namespace obs_pro_replay
