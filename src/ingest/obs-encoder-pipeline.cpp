#include "ingest/obs-encoder-pipeline.hpp"

#include <util/base.h>

#include <format>
#include <span>

namespace obs_pro_replay {

namespace {

constexpr const char *kSettingPipelinePtr = "pipeline_ptr";

struct ChunkOutputData {
    obs_output_t *output = nullptr;
    ObsEncoderPipeline *pipeline = nullptr;
    std::atomic<bool> capturing{false};
};

const char *chunk_output_get_name(void * /*unused*/) {
    return kReplayChunkOutputDisplayName;
}

void *chunk_output_create(obs_data_t *settings, obs_output_t *output) {
    auto *ctx = new ChunkOutputData();
    ctx->output = output;
    if (settings != nullptr) {
        const auto ptr_val = static_cast<uintptr_t>(obs_data_get_int(settings, kSettingPipelinePtr));
        ctx->pipeline = reinterpret_cast<ObsEncoderPipeline *>(ptr_val);
    }
    return ctx;
}

void chunk_output_destroy(void *data) {
    auto *ctx = static_cast<ChunkOutputData *>(data);
    delete ctx;
}

bool chunk_output_start(void *data) {
    auto *ctx = static_cast<ChunkOutputData *>(data);
    if (ctx == nullptr || ctx->output == nullptr) {
        return false;
    }
    if (!obs_output_can_begin_data_capture(ctx->output, 0)) {
        return false;
    }
    if (!obs_output_initialize_encoders(ctx->output, 0)) {
        return false;
    }
    ctx->capturing.store(true, std::memory_order_release);
    obs_output_begin_data_capture(ctx->output, 0);
    return true;
}

void chunk_output_stop(void *data, uint64_t /*ts*/) {
    auto *ctx = static_cast<ChunkOutputData *>(data);
    if (ctx == nullptr || ctx->output == nullptr) {
        return;
    }
    ctx->capturing.store(false, std::memory_order_release);
    obs_output_end_data_capture(ctx->output);
}

void chunk_output_encoded_packet(void *data, struct encoder_packet *packet) {
    auto *ctx = static_cast<ChunkOutputData *>(data);
    if (ctx == nullptr || !ctx->capturing.load(std::memory_order_acquire) || ctx->pipeline == nullptr) {
        return;
    }
    ctx->pipeline->handle_encoded_packet(packet);
}

uint64_t chunk_output_get_total_bytes(void *data) {
    auto *ctx = static_cast<ChunkOutputData *>(data);
    if (ctx == nullptr || ctx->pipeline == nullptr) {
        return 0;
    }
    return ctx->pipeline->total_bytes_written();
}

int64_t packet_pts_to_ns(const struct encoder_packet *packet, const MasterClock *clock) noexcept {
    if (clock != nullptr) {
        return clock->now_ns();
    }
    if (packet != nullptr && packet->timebase_den > 0 && packet->timebase_num > 0) {
        const long double sec =
            static_cast<long double>(packet->pts) *
            static_cast<long double>(packet->timebase_num) /
            static_cast<long double>(packet->timebase_den);
        return static_cast<int64_t>(sec * 1'000'000'000.0L);
    }
    return packet ? packet->dts_usec * 1000LL : 0LL;
}

} // namespace

void register_replay_chunk_output() {
    obs_output_info info{};
    info.id = kReplayChunkOutputId;
    info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED;
    info.get_name = chunk_output_get_name;
    info.create = chunk_output_create;
    info.destroy = chunk_output_destroy;
    info.start = chunk_output_start;
    info.stop = chunk_output_stop;
    info.encoded_packet = chunk_output_encoded_packet;
    info.get_total_bytes = chunk_output_get_total_bytes;
    info.encoded_video_codecs = "h264;hevc";
    info.encoded_audio_codecs = "aac;pcm_s16le";

    obs_register_output(&info);
}

ObsEncoderPipeline::ObsEncoderPipeline(const MasterClock *clock, ChunkIndex *shared_index)
    : clock_(clock)
    , shared_index_(shared_index) {}

ObsEncoderPipeline::~ObsEncoderPipeline() {
    stop();
}

void ObsEncoderPipeline::set_sync_offset_ms(int32_t offset_ms) noexcept {
    sync_offset_ms_.store(MasterClock::clamp_sync_offset_ms(offset_ms), std::memory_order_release);
}

int32_t ObsEncoderPipeline::sync_offset_ms() const noexcept {
    return sync_offset_ms_.load(std::memory_order_acquire);
}

bool ObsEncoderPipeline::active() const noexcept {
    return active_.load(std::memory_order_acquire);
}

uint64_t ObsEncoderPipeline::video_packets_written() const noexcept {
    return video_packets_.load(std::memory_order_acquire);
}

uint64_t ObsEncoderPipeline::audio_packets_written() const noexcept {
    return audio_packets_.load(std::memory_order_acquire);
}

uint64_t ObsEncoderPipeline::total_bytes_written() const noexcept {
    return total_bytes_.load(std::memory_order_acquire);
}

bool ObsEncoderPipeline::start(const ObsEncoderPipelineConfig &config) {
    stop();

    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
    sync_offset_ms_.store(MasterClock::clamp_sync_offset_ms(config_.sync_offset_ms), std::memory_order_release);

    // Ensure chunk writer defaults to real container + persisted frame/keyframe index.
    ChunkWriterConfig writer_cfg = config_.chunk_writer_config;
    writer_cfg.camera_id = config_.camera_id;
    if (writer_cfg.container == ChunkContainerFormat::Raw) {
        writer_cfg.container = ChunkContainerFormat::MpegTs;
    }
    writer_cfg.audio_codec = config_.audio_config.codec;
    if (config_.video_config.obs_encoder_id.find("hevc") != std::string::npos ||
        config_.video_config.obs_encoder_id.find("h265") != std::string::npos) {
        writer_cfg.video_codec = VideoCodec::Hevc;
    } else {
        writer_cfg.video_codec = VideoCodec::H264;
    }
    if (config_.video_config.override_width > 0 && config_.video_config.override_height > 0) {
        writer_cfg.video_width = config_.video_config.override_width;
        writer_cfg.video_height = config_.video_config.override_height;
    }
    writer_cfg.persist_index = true;

    writer_ = std::make_unique<ChunkWriter>(writer_cfg, shared_index_);

    // 1. Build video encoder settings from ResolvedEncoderConfig::obs_settings + GPU routing.
    const std::string settings_json = config_.video_config.obs_settings.dump();
    obs_data_t *v_settings = obs_data_create_from_json(settings_json.c_str());
    if (v_settings == nullptr) {
        v_settings = obs_data_create();
    }
    obs_data_set_int(v_settings, "gpu", static_cast<long long>(config_.video_config.gpu_index));

    const std::string v_name = std::format("obs_pro_replay_venc_cam{}", config_.camera_id);
    const std::string encoder_id =
        config_.video_config.obs_encoder_id.empty() ? "obs_x264" : config_.video_config.obs_encoder_id;

    video_encoder_ = obs_video_encoder_create(encoder_id.c_str(), v_name.c_str(), v_settings, nullptr);
    if (video_encoder_ == nullptr && encoder_id != "obs_x264") {
        blog(LOG_WARNING,
             "[obs-pro-replay] Video encoder '%s' unavailable for CAM%u; falling back to obs_x264",
             encoder_id.c_str(),
             config_.camera_id);
        video_encoder_ = obs_video_encoder_create("obs_x264", v_name.c_str(), v_settings, nullptr);
    }
    obs_data_release(v_settings);

    if (video_encoder_ == nullptr) {
        blog(LOG_ERROR, "[obs-pro-replay] Failed to create video encoder for CAM%u", config_.camera_id);
        writer_.reset();
        return false;
    }

    // Propagate independent rescale resolution if requested.
    if (config_.video_config.override_width > 0 && config_.video_config.override_height > 0) {
        obs_encoder_set_scaled_size(
            video_encoder_,
            config_.video_config.override_width,
            config_.video_config.override_height);
    }
    obs_encoder_set_video(video_encoder_, obs_get_video());

    // 2. Build audio encoder (PCM or AAC).
    obs_data_t *a_settings = obs_data_create();
    obs_data_set_int(a_settings, "bitrate", static_cast<long long>(config_.audio_config.bitrate_kbps));
    const std::string a_name = std::format("obs_pro_replay_aenc_cam{}", config_.camera_id);
    const char *a_id = config_.audio_config.obs_encoder_id();

    audio_encoder_ = obs_audio_encoder_create(
        a_id,
        a_name.c_str(),
        a_settings,
        config_.audio_config.mixer_idx,
        nullptr);
    if (audio_encoder_ == nullptr && config_.audio_config.codec == AudioCodecMode::Pcm) {
        blog(LOG_WARNING,
             "[obs-pro-replay] Audio encoder '%s' unavailable for CAM%u; falling back to ffmpeg_aac",
             a_id,
             config_.camera_id);
        audio_encoder_ = obs_audio_encoder_create(
            "ffmpeg_aac",
            a_name.c_str(),
            a_settings,
            config_.audio_config.mixer_idx,
            nullptr);
    }
    obs_data_release(a_settings);

    if (audio_encoder_ != nullptr) {
        obs_encoder_set_audio(audio_encoder_, obs_get_audio());
    }

    // 3. Create custom encoded output wiring packets straight into ChunkWriter.
    obs_data_t *out_settings = obs_data_create();
    obs_data_set_int(out_settings, kSettingPipelinePtr, static_cast<long long>(reinterpret_cast<uintptr_t>(this)));
    const std::string out_name = std::format("obs_pro_replay_out_cam{}", config_.camera_id);
    output_ = obs_output_create(kReplayChunkOutputId, out_name.c_str(), out_settings, nullptr);
    obs_data_release(out_settings);

    if (output_ == nullptr) {
        blog(LOG_ERROR, "[obs-pro-replay] Failed to create replay chunk output for CAM%u", config_.camera_id);
        obs_encoder_release(video_encoder_);
        video_encoder_ = nullptr;
        if (audio_encoder_ != nullptr) {
            obs_encoder_release(audio_encoder_);
            audio_encoder_ = nullptr;
        }
        writer_.reset();
        return false;
    }

    obs_output_set_video_encoder(output_, video_encoder_);
    if (audio_encoder_ != nullptr) {
        obs_output_set_audio_encoder(output_, audio_encoder_, 0);
    }

    if (!obs_output_start(output_)) {
        blog(LOG_ERROR, "[obs-pro-replay] Failed to start replay chunk output for CAM%u", config_.camera_id);
        obs_output_release(output_);
        output_ = nullptr;
        obs_encoder_release(video_encoder_);
        video_encoder_ = nullptr;
        if (audio_encoder_ != nullptr) {
            obs_encoder_release(audio_encoder_);
            audio_encoder_ = nullptr;
        }
        writer_.reset();
        return false;
    }

    active_.store(true, std::memory_order_release);
    blog(LOG_INFO,
         "[obs-pro-replay] Started encoder pipeline CAM%u (enc=%s gpu=%u rescale=%ux%u container=%s)",
         config_.camera_id,
         encoder_id.c_str(),
         config_.video_config.gpu_index,
         config_.video_config.override_width,
         config_.video_config.override_height,
         chunk_container_format_name(writer_cfg.container));
    return true;
}

void ObsEncoderPipeline::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    active_.store(false, std::memory_order_release);

    if (output_ != nullptr) {
        if (obs_output_active(output_)) {
            obs_output_stop(output_);
        }
        obs_output_release(output_);
        output_ = nullptr;
    }
    if (video_encoder_ != nullptr) {
        obs_encoder_release(video_encoder_);
        video_encoder_ = nullptr;
    }
    if (audio_encoder_ != nullptr) {
        obs_encoder_release(audio_encoder_);
        audio_encoder_ = nullptr;
    }
    if (writer_ != nullptr) {
        writer_->flush();
        writer_.reset();
    }
}

void ObsEncoderPipeline::handle_encoded_packet(const struct encoder_packet *packet) {
    if (packet == nullptr || packet->data == nullptr || packet->size == 0) {
        return;
    }

    const int64_t raw_pts_ns = packet_pts_to_ns(packet, clock_);
    const int64_t compensated_pts_ns = MasterClock::apply_sync_offset_ns(
        raw_pts_ns,
        sync_offset_ms_.load(std::memory_order_acquire));
    const SmpteTimecode tc = clock_ ? clock_->pts_to_timecode(compensated_pts_ns) : SmpteTimecode{};

    EncodedPacket pkt{};
    pkt.master_pts_ns = compensated_pts_ns;
    pkt.dts_ns = packet->dts_usec * 1000LL;
    pkt.timecode = tc;
    pkt.is_keyframe = packet->keyframe;
    pkt.media_type = (packet->type == OBS_ENCODER_AUDIO) ? PacketMediaType::Audio : PacketMediaType::Video;
    pkt.data = std::span<const uint8_t>(packet->data, packet->size);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!writer_) {
        return;
    }
    const auto entry = writer_->write_packet(pkt);
    total_bytes_.fetch_add(entry.byte_size, std::memory_order_relaxed);
    if (pkt.media_type == PacketMediaType::Audio) {
        audio_packets_.fetch_add(1, std::memory_order_relaxed);
    } else {
        video_packets_.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace obs_pro_replay
