#pragma once

#include "core/master-clock.hpp"
#include "ingest/chunk-writer.hpp"
#include "ingest/encoder-profile.hpp"

#include <obs.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace obs_pro_replay {

inline constexpr const char *kReplayChunkOutputId = "obs_pro_replay_chunk_output";
inline constexpr const char *kReplayChunkOutputDisplayName = "Replay Chunk Output";

/// Registers the internal OBS encoded output that receives video/audio packets from libobs encoders
/// and writes them into ChunkWriter.
void register_replay_chunk_output();

struct ObsEncoderPipelineConfig {
    uint32_t camera_id = 1;
    std::string camera_name = "CAM1";
    int32_t sync_offset_ms = 0;
    ResolvedEncoderConfig video_config{};
    AudioEncoderConfig audio_config{};
    ChunkWriterConfig chunk_writer_config{};
};

/// Wires a ResolvedEncoderConfig (Mode A or Mode B) to libobs video/audio encoders
/// (obs_video_encoder_create / obs_audio_encoder_create) and a ChunkWriter via a custom
/// encoded obs_output_t, including independent rescale resolution and GPU index routing.
class ObsEncoderPipeline {
public:
    ObsEncoderPipeline(const MasterClock *clock, ChunkIndex *shared_index);
    ~ObsEncoderPipeline();

    ObsEncoderPipeline(const ObsEncoderPipeline &) = delete;
    ObsEncoderPipeline &operator=(const ObsEncoderPipeline &) = delete;

    /// Build OBS encoders from ResolvedEncoderConfig::obs_settings + AudioEncoderConfig
    /// and begin writing real segmented chunks (.ts / .fmp4) & frame-level keyframe indexes.
    bool start(const ObsEncoderPipelineConfig &config);

    /// Gracefully stop OBS output, release encoders, and flush ChunkWriter.
    void stop();

    void set_sync_offset_ms(int32_t offset_ms) noexcept;
    [[nodiscard]] int32_t sync_offset_ms() const noexcept;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] uint64_t video_packets_written() const noexcept;
    [[nodiscard]] uint64_t audio_packets_written() const noexcept;
    [[nodiscard]] uint64_t total_bytes_written() const noexcept;

    /// Internal callback invoked by obs_output_info::encoded_packet.
    void handle_encoded_packet(const struct encoder_packet *packet);

private:
    const MasterClock *clock_ = nullptr;
    ChunkIndex *shared_index_ = nullptr;

    mutable std::mutex mutex_;
    ObsEncoderPipelineConfig config_{};
    std::unique_ptr<ChunkWriter> writer_;

    obs_encoder_t *video_encoder_ = nullptr;
    obs_encoder_t *audio_encoder_ = nullptr;
    obs_output_t *output_ = nullptr;

    std::atomic<int32_t> sync_offset_ms_{0};
    std::atomic<bool> active_{false};
    std::atomic<uint64_t> video_packets_{0};
    std::atomic<uint64_t> audio_packets_{0};
    std::atomic<uint64_t> total_bytes_{0};
};

} // namespace obs_pro_replay
