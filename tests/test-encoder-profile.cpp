#include "ingest/encoder-profile.hpp"

#include <gtest/gtest.h>

namespace obs_pro_replay {
namespace {

TEST(EncoderProfileTest, ModeAAdvancedSmartGopProtectionVsStrictCopy) {
    const std::string ini = R"(
[Output]
Mode=Advanced

[AdvOut]
RecEncoder=obs_nvenc_h264_tex
Encoder=obs_x264
RecRescale=true
RecRescaleRes=1920x1080
)";
    const nlohmann::json rec_json = {
        {"rate_control", "CQP"},
        {"cqp", 18},
        {"preset", "p5"},
        {"gpu", 1},
        {"keyint_sec", 4},
        {"bf", 2},
    };
    const auto snap = ObsProfileSnapshot::parse_basic_ini(ini, rec_json);

    // Smart Replay GOP Protection ON (default): preserves encoder/CQP/preset/GPU, overrides short GOP & bf=0
    const auto protected_cfg = EncoderProfileResolver::resolve_mode_a(
        snap,
        InheritObsOptions{.smart_gop_protection = true, .protected_gop_frames = 15, .target_fps = 60});

    EXPECT_EQ(protected_cfg.mode, EncoderProfileMode::InheritObsRecording);
    EXPECT_EQ(protected_cfg.obs_output_mode, ObsOutputMode::Advanced);
    EXPECT_FALSE(protected_cfg.fell_back_to_stream_encoder);
    EXPECT_EQ(protected_cfg.obs_encoder_id, "obs_nvenc_h264_tex");
    EXPECT_EQ(protected_cfg.rate_control, "CQP");
    ASSERT_TRUE(protected_cfg.qp_value.has_value());
    EXPECT_EQ(*protected_cfg.qp_value, 18u);
    EXPECT_EQ(protected_cfg.preset, "p5");
    EXPECT_EQ(protected_cfg.gpu_index, 1u);
    EXPECT_EQ(protected_cfg.override_width, 1920u);
    EXPECT_EQ(protected_cfg.override_height, 1080u);

    EXPECT_TRUE(protected_cfg.smart_gop_protection_applied);
    EXPECT_EQ(protected_cfg.keyint_frames, 15u);
    EXPECT_EQ(protected_cfg.max_b_frames, 0u);
    EXPECT_EQ(protected_cfg.obs_settings["keyint"], 15);
    EXPECT_EQ(protected_cfg.obs_settings["bf"], 0);
    EXPECT_EQ(protected_cfg.inherited_keyint_sec, 4u);
    EXPECT_EQ(protected_cfg.inherited_max_b_frames, 2u);

    // Smart Replay GOP Protection OFF: 100% strict copy of inherited OBS settings
    const auto strict_cfg = EncoderProfileResolver::resolve_mode_a(
        snap,
        InheritObsOptions{.smart_gop_protection = false, .protected_gop_frames = 15, .target_fps = 60});

    EXPECT_FALSE(strict_cfg.smart_gop_protection_applied);
    EXPECT_EQ(strict_cfg.keyint_sec, 4u);
    EXPECT_EQ(strict_cfg.keyint_frames, 240u);
    EXPECT_EQ(strict_cfg.max_b_frames, 2u);
    EXPECT_EQ(strict_cfg.obs_settings["keyint_sec"], 4);
    EXPECT_EQ(strict_cfg.obs_settings["bf"], 2);
}

TEST(EncoderProfileTest, ModeAAdvancedAndSimpleStreamEncoderFallback) {
    // Advanced mode with RecEncoder=none -> falls back to stream encoder + streamEncoder.json
    const std::string adv_ini = R"(
[Output]
Mode=Advanced

[AdvOut]
RecEncoder=none
Encoder=h264_texture_amf
)";
    const nlohmann::json stream_json = {
        {"rate_control", "CBR"},
        {"bitrate", 8000},
        {"keyint_sec", 2},
        {"bf", 2},
    };
    const auto adv_snap = ObsProfileSnapshot::parse_basic_ini(adv_ini, nlohmann::json::object(), stream_json);
    const auto adv_cfg = EncoderProfileResolver::resolve_mode_a(adv_snap);

    EXPECT_TRUE(adv_cfg.fell_back_to_stream_encoder);
    EXPECT_EQ(adv_cfg.obs_encoder_id, "h264_texture_amf");
    EXPECT_EQ(adv_cfg.rate_control, "CBR");
    EXPECT_EQ(adv_cfg.bitrate_kbps, 8000u);
    EXPECT_EQ(adv_cfg.max_b_frames, 0u); // Smart GOP protection on by default

    // Simple mode with RecQuality=Stream -> falls back to SimpleOutput StreamEncoder & VBitrate
    const std::string simple_ini = R"(
[Output]
Mode=Simple

[SimpleOutput]
RecQuality=Stream
StreamEncoder=nvenc
VBitrate=6500
Preset=veryfast
)";
    const auto simple_snap = ObsProfileSnapshot::parse_basic_ini(simple_ini);
    const auto simple_cfg = EncoderProfileResolver::resolve_mode_a(simple_snap);

    EXPECT_EQ(simple_cfg.obs_output_mode, ObsOutputMode::Simple);
    EXPECT_TRUE(simple_cfg.fell_back_to_stream_encoder);
    EXPECT_EQ(simple_cfg.obs_encoder_id, "obs_nvenc_h264_tex");
    EXPECT_EQ(simple_cfg.rate_control, "CBR");
    EXPECT_EQ(simple_cfg.bitrate_kbps, 6500u);
    EXPECT_EQ(simple_cfg.max_b_frames, 0u);
}

TEST(EncoderProfileTest, ModeBCustomHardwareAllBackendsAndValidation) {
    // NVENC CQP with GOP=15, GPU=1, 1080p override
    const auto nvenc = EncoderProfileResolver::resolve_mode_b(CustomHardwareOptions{
        .backend = HardwareEncoderBackend::Nvenc,
        .codec = VideoCodec::H264,
        .gop_frames = 15,
        .max_b_frames = 0,
        .rate_control = RateControlMode::Cqp,
        .qp_or_icq_level = 19,
        .gpu_index = 1,
        .override_width = 1920,
        .override_height = 1080,
        .preset = "p4",
    });
    EXPECT_EQ(nvenc.mode, EncoderProfileMode::CustomHardware);
    EXPECT_EQ(nvenc.obs_encoder_id, "obs_nvenc_h264_tex");
    EXPECT_EQ(nvenc.keyint_frames, 15u);
    EXPECT_EQ(nvenc.max_b_frames, 0u);
    EXPECT_EQ(nvenc.rate_control, "CQP");
    EXPECT_EQ(nvenc.qp_value, 19u);
    EXPECT_EQ(nvenc.gpu_index, 1u);
    EXPECT_EQ(nvenc.obs_settings["width"], 1920);
    EXPECT_EQ(nvenc.obs_settings["height"], 1080);

    // QSV ICQ with GOP=1 (all-intra)
    const auto qsv = EncoderProfileResolver::resolve_mode_b(CustomHardwareOptions{
        .backend = HardwareEncoderBackend::Qsv,
        .codec = VideoCodec::H264,
        .gop_frames = 1,
        .max_b_frames = 0,
        .rate_control = RateControlMode::Icq,
        .qp_or_icq_level = 21,
    });
    EXPECT_EQ(qsv.obs_encoder_id, "obs_qsv11_v2");
    EXPECT_EQ(qsv.rate_control, "ICQ");
    EXPECT_EQ(qsv.obs_settings["icq_quality"], 21);

    // AMF HEVC VBR with GOP=30
    const auto amf = EncoderProfileResolver::resolve_mode_b(CustomHardwareOptions{
        .backend = HardwareEncoderBackend::Amf,
        .codec = VideoCodec::Hevc,
        .gop_frames = 30,
        .max_b_frames = 0,
        .rate_control = RateControlMode::Vbr,
        .bitrate_kbps = 12000,
        .max_bitrate_kbps = 20000,
    });
    EXPECT_EQ(amf.obs_encoder_id, "h265_texture_amf");
    EXPECT_EQ(amf.rate_control, "VBR");
    EXPECT_EQ(amf.bitrate_kbps, 12000u);
    EXPECT_EQ(amf.max_bitrate_kbps, 20000u);

    // x264 CBR with GOP=10
    const auto x264 = EncoderProfileResolver::resolve_mode_b(CustomHardwareOptions{
        .backend = HardwareEncoderBackend::X264,
        .gop_frames = 10,
        .max_b_frames = 0,
        .rate_control = RateControlMode::Cbr,
        .bitrate_kbps = 10000,
    });
    EXPECT_EQ(x264.obs_encoder_id, "obs_x264");
    EXPECT_EQ(x264.keyint_frames, 10u);

    // Invalid GOP rejected
    EXPECT_THROW(
        (void)EncoderProfileResolver::resolve_mode_b(CustomHardwareOptions{.gop_frames = 24}),
        std::invalid_argument);

    // ICQ on non-QSV rejected
    EXPECT_THROW(
        (void)EncoderProfileResolver::resolve_mode_b(
            CustomHardwareOptions{.backend = HardwareEncoderBackend::Nvenc, .rate_control = RateControlMode::Icq}),
        std::invalid_argument);
}

} // namespace
} // namespace obs_pro_replay
