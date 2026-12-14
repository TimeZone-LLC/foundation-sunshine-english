/**
 * @file tests/unit/test_video.cpp
 * @brief Test src/video.*.
 */
#include <src/video.h>

#include <src/config.h>
#include <src/display_device/display_device.h>

#include "../tests_common.h"

#include <algorithm>
#include <limits>

namespace {

  double
  millis(std::chrono::duration<double, std::milli> duration) {
    return duration.count();
  }

}  // namespace

TEST(VideoInputActivityBoostPolicy, UsesConfiguredBoostCadenceWhenMinimumIsAuto) {
  const auto base_frame_time = video::minimum_frame_time_for_vrr(240, 0);
  const auto policy = video::make_input_activity_boost_policy({
    true,
    true,
    240,
    0,
    60,
    150,
  });

  ASSERT_TRUE(policy.configured);
  ASSERT_TRUE(policy.useful);
  EXPECT_EQ(policy.fps, 60);
  EXPECT_NEAR(millis(base_frame_time), 1000.0 / 120.0, 0.001);
  EXPECT_NEAR(millis(policy.frame_time), 1000.0 / 60.0, 0.001);

  const auto effective_frame_time = video::effective_minimum_frame_time(base_frame_time, policy, true, 0);
  EXPECT_NEAR(millis(effective_frame_time), 1000.0 / 60.0, 0.001);
}

TEST(VideoInputActivityBoostPolicy, KeepsAutoBoostAtConfiguredCadenceOn144FpsStreams) {
  const auto base_frame_time = video::minimum_frame_time_for_vrr(144, 0);
  const auto policy = video::make_input_activity_boost_policy({
    true,
    true,
    144,
    0,
    60,
    150,
  });

  ASSERT_TRUE(policy.useful);
  EXPECT_NEAR(millis(base_frame_time), 1000.0 / 72.0, 0.001);
  EXPECT_NEAR(millis(video::effective_minimum_frame_time(base_frame_time, policy, true, 0)), 1000.0 / 60.0, 0.001);
}

TEST(VideoInputActivityBoostPolicy, DisablesBoostWhenExplicitMinimumIsAlreadyAsFast) {
  const auto policy = video::make_input_activity_boost_policy({
    true,
    true,
    144,
    60,
    60,
    150,
  });

  EXPECT_TRUE(policy.configured);
  EXPECT_FALSE(policy.useful);

  const auto base_frame_time = video::minimum_frame_time_for_vrr(144, 60);
  EXPECT_NEAR(millis(video::effective_minimum_frame_time(base_frame_time, policy, true, 60)), 1000.0 / 60.0, 0.001);
}

TEST(VideoInputActivityBoostPolicy, UsesBoostWhenExplicitMinimumIsSlower) {
  const auto base_frame_time = video::minimum_frame_time_for_vrr(144, 30);
  const auto policy = video::make_input_activity_boost_policy({
    true,
    true,
    144,
    30,
    60,
    150,
  });

  ASSERT_TRUE(policy.useful);
  EXPECT_NEAR(millis(video::effective_minimum_frame_time(base_frame_time, policy, true, 30)), 1000.0 / 60.0, 0.001);
}

TEST(VideoInputActivityBoostPolicy, CapsBoostAtStreamFps) {
  const auto policy = video::make_input_activity_boost_policy({
    true,
    true,
    120,
    0,
    240,
    150,
  });

  ASSERT_TRUE(policy.useful);
  EXPECT_EQ(policy.fps, 120);
  EXPECT_NEAR(millis(policy.frame_time), 1000.0 / 120.0, 0.001);
}

TEST(HlgSystemGamma, UsesBt2100ProductionMonitorFormula) {
  EXPECT_NEAR(video::hlg_system_gamma(400.0f), 1.0328653f, 0.00001f);
  EXPECT_NEAR(video::hlg_system_gamma(678.0f), 1.12912f, 0.00001f);
  EXPECT_NEAR(video::hlg_system_gamma(1000.0f), 1.2f, 0.00001f);
  EXPECT_NEAR(video::hlg_system_gamma(2000.0f), 1.32643f, 0.00001f);
}

TEST(HlgSystemGamma, UsesBt2100ExtendedRangeFormula) {
  EXPECT_NEAR(video::hlg_system_gamma(300.0f), 0.99949f, 0.00001f);
  EXPECT_NEAR(video::hlg_system_gamma(4000.0f), 1.48119f, 0.00001f);
}

TEST(HlgSystemGamma, FallsBackToReferencePeakForInvalidValues) {
  EXPECT_NEAR(video::hlg_system_gamma(0.0f), 1.2f, 0.00001f);
  EXPECT_NEAR(video::hlg_system_gamma(-1.0f), 1.2f, 0.00001f);
  EXPECT_NEAR(video::hlg_system_gamma(std::numeric_limits<float>::quiet_NaN()), 1.2f, 0.00001f);
}

TEST(VideoBitrate, ConvertsTotalBitrateToEncoderBitrate) {
  EXPECT_EQ(video::encoder_bitrate_from_total_bitrate(50000, 10), 45000);
  EXPECT_EQ(video::encoder_bitrate_from_total_bitrate(50000, 80), 10000);
  EXPECT_EQ(video::encoder_bitrate_from_total_bitrate(50000, 0), 50000);
  EXPECT_EQ(video::encoder_bitrate_from_total_bitrate(50000, -1), 50000);
  EXPECT_EQ(video::encoder_bitrate_from_total_bitrate(50000, 81), 50000);
}

TEST(VideoBitrate, ConvertsCappedTotalRequestToEncoderBitrate) {
  EXPECT_EQ(video::encoder_bitrate_for_total_request(90000, 0, 10), 81000);
  EXPECT_EQ(video::encoder_bitrate_for_total_request(90000, 50000, 10), 45000);
  EXPECT_EQ(video::encoder_bitrate_for_total_request(40000, 50000, 10), 36000);
}

TEST(VideoBitrate, CapsInitialEncoderBitrateUsingTotalBitrateLimit) {
  EXPECT_EQ(video::cap_initial_encoder_bitrate(90000, 0, 10), 90000);
  EXPECT_EQ(video::cap_initial_encoder_bitrate(90000, 50000, 10), 45000);
  EXPECT_EQ(video::cap_initial_encoder_bitrate(40000, 50000, 10), 40000);
}

TEST(VideoDynamicRange, FallsBackToAConsistentSdrPipelineWhenUnsupported) {
  video::encoder_t encoder {"test", {}, {}, {}, {}, 0};
  encoder.h264.name = "h264_test";
  encoder.hevc.name = "hevc_test";
  encoder.av1.name = "av1_test";
  encoder.hevc[video::encoder_t::DYNAMIC_RANGE] = false;

  video::config_t requested {};
  requested.videoFormat = 1;
  requested.dynamicRange = 1;
  requested.dynamic_hdr_format = 4;
  requested.pre_encode_filter = platf::pre_encode_filter_e::external_sdr_to_hdr;
  requested.frame_pipeline_policy = platf::resolve_frame_pipeline_policy(1, true);
  requested.frame_pipeline_policy_resolved = true;

  const auto effective = video::resolve_dynamic_range(encoder, requested);

  EXPECT_EQ(effective.dynamicRange, 0);
  EXPECT_EQ(effective.dynamic_hdr_format, 0);
  EXPECT_EQ(effective.pre_encode_filter, platf::pre_encode_filter_e::none);
  EXPECT_EQ(effective.frame_pipeline_policy.output.transfer, platf::wire_transfer_e::sdr);
  EXPECT_EQ(requested.dynamicRange, 1);
}

TEST(VideoDynamicRange, PreservesSupportedHdrAndRejectsUnsupportedHdr444) {
  video::encoder_t encoder {"test", {}, {}, {}, {}, 0};
  encoder.hevc.name = "hevc_test";
  encoder.hevc[video::encoder_t::DYNAMIC_RANGE] = true;

  video::config_t requested {};
  requested.videoFormat = 1;
  requested.dynamicRange = 2;

  EXPECT_EQ(video::resolve_dynamic_range(encoder, requested).dynamicRange, 2);

  requested.chromaSamplingType = 1;
  EXPECT_EQ(video::resolve_dynamic_range(encoder, requested).dynamicRange, 0);

  encoder.hevc[video::encoder_t::YUV444] = true;
  EXPECT_EQ(video::resolve_dynamic_range(encoder, requested).dynamicRange, 2);
}

/**
 * @brief Reset the published probe results before and after each test.
 */
struct EncoderProbeResultsTest: testing::Test {
  /**
   * @brief Start from an empty published state.
   */
  void
  SetUp() override {
    video::reset_encoder_probe_results();
  }

  /**
   * @brief Leave no published state behind for other tests.
   */
  void
  TearDown() override {
    video::reset_encoder_probe_results();
  }
};

TEST_F(EncoderProbeResultsTest, FailedCodecProbeDoesNotPublishCapabilities) {
  video::encoder_t encoder {"test", {}, {}, {}, {}, 0};
  for (auto *codec : { &encoder.h264, &encoder.hevc, &encoder.av1 }) {
    (*codec)[video::encoder_t::PASSED] = false;
    (*codec)[video::encoder_t::YUV444] = true;
    (*codec)[video::encoder_t::DYNAMIC_RANGE] = true;
  }

  video::record_encoder_probe_results(encoder);

  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_FALSE(video::last_encoder_probe_supported_yuv444_for_codec[i]) << i;
    EXPECT_FALSE(video::last_encoder_probe_supported_dynamic_range_for_codec[i]) << i;
  }
}

TEST_F(EncoderProbeResultsTest, SubsequentProbeReplacesPriorResults) {
  constexpr uint32_t ref_frames_invalidation = 1 << 8;  // Mirrors REF_FRAMES_INVALIDATION in video.cpp.
  video::encoder_t first {"first", {}, {}, {}, {}, ref_frames_invalidation};
  for (auto *codec : { &first.h264, &first.hevc, &first.av1 }) {
    (*codec)[video::encoder_t::PASSED] = true;
    (*codec)[video::encoder_t::YUV444] = true;
    (*codec)[video::encoder_t::DYNAMIC_RANGE] = true;
  }

  // The second encoder only supports plain 8-bit 4:2:0 H.264.
  video::encoder_t second {"second", {}, {}, {}, {}, 0};
  second.h264[video::encoder_t::PASSED] = true;

  video::record_encoder_probe_results(first);
  ASSERT_TRUE(video::last_encoder_probe_supported_ref_frames_invalidation);
  ASSERT_TRUE(video::last_encoder_probe_supported_yuv444_for_codec[1]);
  ASSERT_TRUE(video::last_encoder_probe_supported_dynamic_range_for_codec[2]);

  video::record_encoder_probe_results(second);

  EXPECT_FALSE(video::last_encoder_probe_supported_ref_frames_invalidation);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_FALSE(video::last_encoder_probe_supported_yuv444_for_codec[i]) << i;
    EXPECT_FALSE(video::last_encoder_probe_supported_dynamic_range_for_codec[i]) << i;
  }
}

TEST(HdrPipelineStatus, RunningStreamFollowsGlobalSwitchAndKeepsItsParameters) {
  video::hdr_pipeline_status_t pipeline;
  pipeline.nr_toggle_supported = true;
  const auto id = video::register_hdr_pipeline_status(pipeline);
  ASSERT_EQ(video::request_nr_enabled(id, true, 75), 202);
  const auto off = video::requested_nr_settings(id, false).value();
  EXPECT_FALSE(off.enabled);
  EXPECT_EQ(off.scale_percent, 75);
  video::update_hdr_pipeline_status(id, pipeline);
  const auto on = video::requested_nr_settings(id, true).value();
  EXPECT_TRUE(on.enabled);
  EXPECT_GT(on.revision, off.revision);
  EXPECT_EQ(video::requested_nr_settings(id, true)->revision, on.revision);
  video::unregister_hdr_pipeline_status(id);
}

TEST(HdrPipelineStatus, RequestChangesRaiseADeferredSignal) {
  video::hdr_pipeline_status_t pipeline;
  pipeline.nr_toggle_supported = true;
  const auto id = video::register_hdr_pipeline_status(pipeline);
  const auto signal = video::nr_change_signal(id);
  ASSERT_TRUE(signal);
  EXPECT_TRUE(signal->pop(std::chrono::milliseconds { 0 }));
  EXPECT_FALSE(signal->pop(std::chrono::milliseconds { 0 }));
  signal->raise(false);
  EXPECT_FALSE(signal->peek());
  EXPECT_FALSE(signal->pop(std::chrono::milliseconds { 0 }));
  EXPECT_EQ(video::request_nr_enabled(id, true), 202);
  EXPECT_TRUE(signal->pop(std::chrono::milliseconds { 0 }));
  EXPECT_FALSE(signal->pop(std::chrono::milliseconds { 0 }));
  video::notify_nr_change();
  EXPECT_TRUE(signal->pop(std::chrono::milliseconds { 0 }));
  video::unregister_hdr_pipeline_status(id);
  EXPECT_FALSE(video::nr_change_signal(id));
}

TEST(HdrPipelineStatus, LiveNrRequestsAreScopedAndSurviveStaleStatusPublication) {
  video::hdr_pipeline_status_t status;
  status.nr_toggle_supported = true;
  const auto first = video::register_hdr_pipeline_status(status);
  const auto second = video::register_hdr_pipeline_status(status);
  EXPECT_EQ(video::request_nr_enabled(first, true), 202);
  video::update_hdr_pipeline_status(first, status);
  EXPECT_EQ(video::requested_nr_settings(first).value().enabled, true);
  EXPECT_EQ(video::requested_nr_settings(second).value().enabled, false);
  EXPECT_EQ(video::request_nr_enabled(first, false), 202);
  EXPECT_EQ(video::requested_nr_settings(first).value().enabled, false);
  video::unregister_hdr_pipeline_status(first);
  EXPECT_EQ(video::request_nr_enabled(first, true), 404);
  EXPECT_FALSE(video::requested_nr_settings(first).has_value());
  video::unregister_hdr_pipeline_status(second);
  status.nr_toggle_supported = false;
  const auto blocked = video::register_hdr_pipeline_status(status);
  EXPECT_EQ(video::request_nr_enabled(blocked, true), 409);
  video::unregister_hdr_pipeline_status(blocked);
}

TEST(HdrPipelineStatus, ScaleRequestsValidateAndRollbackWithoutOverwritingNewerCommands) {
  video::hdr_pipeline_status_t status;
  status.nr_toggle_supported = true;
  const auto id = video::register_hdr_pipeline_status(status);
  EXPECT_EQ(video::request_nr_enabled(id, true, 67), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 75), 202);
  video::update_hdr_pipeline_status(id, status);
  EXPECT_EQ(video::requested_nr_settings(id)->scale_percent, 75);
  const auto attempt = video::requested_nr_settings(id).value();
  EXPECT_TRUE(video::rollback_nr_settings(id, attempt, { true, 100 }));
  EXPECT_EQ(video::requested_nr_settings(id)->scale_percent, 100);
  EXPECT_EQ(video::request_nr_enabled(id, true, 50), 202);
  EXPECT_FALSE(video::rollback_nr_settings(id, attempt, { true, 100 }));
  EXPECT_EQ(video::requested_nr_settings(id)->scale_percent, 50);
  EXPECT_EQ(video::request_nr_enabled(id, false), 202);
  EXPECT_FALSE(video::rollback_nr_settings(id, attempt, { true, 100 }));
  EXPECT_EQ(video::requested_nr_settings(id)->scale_percent, 50);
  video::unregister_hdr_pipeline_status(id);
}

TEST(HdrPipelineStatus, RegistersUpdatesAndRemovesPipelineState) {
  video::hdr_pipeline_status_t status {
    .hdr_mode = "hlg",
    .analysis_mode = "auto",
    .analysis_active = true,
    .metadata_formats = { "hdr_vivid" },
    .conversion_path = "compute_shader_direct",
  };

  const auto id = video::register_hdr_pipeline_status(status);
  auto statuses = video::get_hdr_pipeline_statuses();
  auto entry = std::ranges::find(statuses, id, &video::hdr_pipeline_status_t::id);
  ASSERT_NE(entry, statuses.end());
  EXPECT_EQ(entry->hdr_mode, "hlg");
  EXPECT_FALSE(entry->scene_metadata_active);

  status.scene_metadata_active = true;
  video::update_hdr_pipeline_status(id, status);
  statuses = video::get_hdr_pipeline_statuses();
  entry = std::ranges::find(statuses, id, &video::hdr_pipeline_status_t::id);
  ASSERT_NE(entry, statuses.end());
  EXPECT_TRUE(entry->scene_metadata_active);

  video::unregister_hdr_pipeline_status(id);
  statuses = video::get_hdr_pipeline_statuses();
  EXPECT_EQ(std::ranges::find(statuses, id, &video::hdr_pipeline_status_t::id), statuses.end());
}

struct EncoderTest: PlatformTestSuite, testing::WithParamInterface<video::encoder_t *> {
  void
  SetUp() override {
    auto &encoder = *GetParam();
    const auto probe_display_name = display_device::get_display_name(config::video.output_name);
    if (!video::validate_encoder(encoder, false, std::nullopt, probe_display_name)) {
      // Encoder failed validation,
      // if it's software - fail, otherwise skip
      if (encoder.name == "software") {
        FAIL() << "Software encoder not available";
      }
      else {
        GTEST_SKIP() << "Encoder not available";
      }
    }
  }
};

INSTANTIATE_TEST_SUITE_P(
  EncoderVariants,
  EncoderTest,
  testing::Values(
#if !defined(__APPLE__)
    &video::nvenc,
#endif
#ifdef _WIN32
    &video::amdvce,
    &video::quicksync,
#endif
#ifdef __linux__
    &video::vaapi,
#endif
#ifdef __APPLE__
    &video::videotoolbox,
#endif
    &video::software),
  [](const auto &info) { return std::string(info.param->name); });

TEST_P(EncoderTest, ValidateEncoder) {
  // todo:: test something besides fixture setup
}

TEST(HdrPipelineStatus, LiveControlsValidateAndPreserveNewerRequests) {
  video::hdr_pipeline_status_t initial;
  initial.nr_toggle_supported = true;
  const auto id = video::register_hdr_pipeline_status(initial);
  for (int scale = 20; scale <= 100; scale += 5) {
    EXPECT_EQ(video::request_nr_enabled(id, false, scale), 202);
  }
  for (int scale : {0, 19, 21, 67, 101}) EXPECT_EQ(video::request_nr_enabled(id, true, scale), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, -0.1f), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, 1.1f), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, std::nullopt, true, 4), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, 0.5f, true, 2, 4, 0.75f, true), 202);
  const auto failed = video::requested_nr_settings(id).value();
  EXPECT_FLOAT_EQ(failed.intensity, 0.5f);
  EXPECT_TRUE(failed.ui_correction);
  EXPECT_EQ(failed.motion_quality, 2);
  EXPECT_EQ(failed.style, 4);
  EXPECT_FLOAT_EQ(failed.skin_structure_strength, 0.75f);
  EXPECT_TRUE(failed.auto_mask);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, 1.0f, false, 0, 5), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, 1.0f, false, 0, 0, -0.1f), 400);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, 1.0f, false, 0, 0, 1.1f), 400);
  video::update_hdr_pipeline_status(id, initial);
  EXPECT_FLOAT_EQ(video::requested_nr_settings(id)->intensity, 0.5f);
  EXPECT_TRUE(video::rollback_nr_settings(id, failed, {true, 100, 1.0f, false, 0}));
  EXPECT_FLOAT_EQ(video::requested_nr_settings(id)->intensity, 1.0f);
  EXPECT_EQ(video::requested_nr_settings(id)->style, 0);
  EXPECT_FLOAT_EQ(video::requested_nr_settings(id)->skin_structure_strength, 0.0f);
  EXPECT_FALSE(video::requested_nr_settings(id)->auto_mask);
  EXPECT_EQ(video::request_nr_enabled(id, true, 20, 0.5f, true, 2, 4, 0.75f, true), 202);
  // Even an identical later request must not be overwritten by an old failure.
  EXPECT_FALSE(video::rollback_nr_settings(id, failed, {true, 100}));
  EXPECT_EQ(video::request_nr_enabled(id, false), 202);
  EXPECT_FLOAT_EQ(video::requested_nr_settings(id)->intensity, 0.5f);
  video::unregister_hdr_pipeline_status(id);
}
