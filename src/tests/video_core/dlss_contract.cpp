// SPDX-License-Identifier: GPL-3.0-or-later

#include <limits>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "video_core/dlss_contract.h"
#include "video_core/dlss_evaluation.h"

namespace DC = VideoCommon::DlssContract;

TEST_CASE("Spatial cutscene replacement decodes sRGB into float without temporal history",
          "[dlss_contract]") {
    using VideoCore::Surface::PixelFormat;
    REQUIRE(DC::ValidColorFormats(PixelFormat::A8B8G8R8_SRGB,
                                  PixelFormat::R16G16B16A16_FLOAT, false));
    REQUIRE_FALSE(DC::ValidColorFormats(PixelFormat::A8B8G8R8_SRGB,
                                        PixelFormat::R16G16B16A16_FLOAT, true));
    // Star Fox's HDR mode feeds its spatial stand-in float colour.
    REQUIRE(DC::ValidColorFormats(PixelFormat::B10G11R11_FLOAT,
                                  PixelFormat::R16G16B16A16_FLOAT, false));
    // HDR color can also be reconstructed into a half-float target with history.
    REQUIRE(DC::ValidColorFormats(PixelFormat::B10G11R11_FLOAT,
                                  PixelFormat::R16G16B16A16_FLOAT, true));
    for (const bool history : {false, true}) {
        REQUIRE(DC::ValidColorFormats(PixelFormat::B10G11R11_FLOAT,
                                      PixelFormat::B10G11R11_FLOAT, history));
        REQUIRE_FALSE(DC::ValidColorFormats(PixelFormat::A8B8G8R8_UNORM,
                                            PixelFormat::R16G16B16A16_FLOAT, history));
        REQUIRE_FALSE(DC::ValidColorFormats(PixelFormat::A8B8G8R8_SRGB,
                                            PixelFormat::A8B8G8R8_SRGB, history));
        REQUIRE_FALSE(DC::ValidColorFormats(PixelFormat::R16G16B16A16_FLOAT,
                                            PixelFormat::A8B8G8R8_SRGB, history));
    }
}

TEST_CASE("DLSS recording restores inputs before each evaluation failure returns", "[dlss_contract]") {
    using EvaluationResult = VideoCommon::DlssEvaluationResult;
    for (const auto failure : {EvaluationResult::Succeeded, EvaluationResult::OptionsFailed,
                               EvaluationResult::TokenFailed, EvaluationResult::ConstantsFailed,
                               EvaluationResult::EvaluateFailed}) {
        std::vector<int> events;
        bool sampled = false;
        bool partial_output = false;
        const auto result = VideoCommon::RecordDlssEvaluation(
            [&] { events.push_back(1); return failure != EvaluationResult::OptionsFailed; },
            [&] { events.push_back(2); return failure != EvaluationResult::TokenFailed; },
            [&] { events.push_back(3); sampled = true; },
            [&] { events.push_back(4); return failure != EvaluationResult::ConstantsFailed; },
            [&] { events.push_back(5); partial_output = true; return failure != EvaluationResult::EvaluateFailed; },
            [&] { events.push_back(6); sampled = false; });
        REQUIRE(result == failure);
        REQUIRE_FALSE(sampled);
        if (failure == EvaluationResult::OptionsFailed) {
            REQUIRE(events == std::vector<int>{1});
        } else if (failure == EvaluationResult::TokenFailed) {
            REQUIRE(events == std::vector<int>{1, 2});
        } else if (failure == EvaluationResult::ConstantsFailed) {
            REQUIRE(events == std::vector<int>{1, 2, 3, 4, 6});
        } else {
            REQUIRE(events == std::vector<int>{1, 2, 3, 4, 5, 6});
            REQUIRE(partial_output);
        }
    }
}

TEST_CASE("Scarlet keeps native color when delayed DLSS recording fails", "[dlss_contract][scarlet_upscale]") {
    using Result = VideoCommon::DlssEvaluationResult;
    for (const auto failure : {Result::Succeeded, Result::OptionsFailed, Result::TokenFailed,
                               Result::ConstantsFailed, Result::EvaluateFailed}) {
        bool failed = false;
        int native_color = 42;
        int output = 0;
        const bool committed = VideoCommon::CommitDlssOutput(
            true,
            [&] {
                const auto result = VideoCommon::RecordDlssEvaluation(
                    [&] { return failure != Result::OptionsFailed; },
                    [&] { return failure != Result::TokenFailed; }, [] {},
                    [&] { return failure != Result::ConstantsFailed; },
                    [&] { return failure != Result::EvaluateFailed; }, [] {});
                failed = result != Result::Succeeded;
                output = failed ? 0 : 99;
            },
            [&] { return failed; }, [&] { native_color = output; });
        CHECK(committed == (failure == Result::Succeeded));
        CHECK(native_color == (failure == Result::Succeeded ? 99 : 42));
    }
    bool drew = false;
    CHECK(VideoCommon::CommitDlssOutput(false, [] { FAIL("unexpected wait"); },
                                        [] { return true; }, [&] { drew = true; }));
    CHECK(drew);
}

TEST_CASE("Fast Fusion contract tracing selects exact captured shaders", "[dlss_contract]") {
    REQUIRE(DC::FastFusionProgramId == 0x040041E0212AE000ULL);
    REQUIRE_FALSE(DC::IsFastFusionCandidate(0x040057C02159A000ULL, DC::FastFusionCandidates[0]));
    for (const auto key : DC::FastFusionCandidates) {
        REQUIRE(DC::IsFastFusionCandidate(DC::FastFusionProgramId, key));
        for (unsigned bit = 0; bit < 64; ++bit) {
            REQUIRE_FALSE(DC::IsFastFusionCandidate(DC::FastFusionProgramId ^ (1ULL << bit), key));
            REQUIRE_FALSE(DC::IsFastFusionCandidate(DC::FastFusionProgramId, key ^ (1ULL << bit)));
        }
    }
    REQUIRE_FALSE(DC::IsFastFusionCandidate(0x04007EF01F8AE000ULL, DC::FastFusionCandidates[0]));
}

TEST_CASE("Temporal replacement rejects invalid extents and nonfinite constants", "[dlss_contract]") {
    REQUIRE(DC::FitsExtent({1280, 720}, {1280, 720}));
    REQUIRE(DC::FitsExtent({1280, 720}, {2560, 1440}));
    REQUIRE_FALSE(DC::FitsExtent({1280, 720}, {1279, 720}));
    REQUIRE_FALSE(DC::FitsExtent({1280, 720}, {1280, 719}));
    REQUIRE_FALSE(DC::FitsExtent({2560, 1440}, {1280, 720}));
    REQUIRE(DC::ValidGeometry({1280, 720}, {2560, 1440}, {0.25f, -0.25f}, {1.0f, 1.0f}));
    REQUIRE(DC::ValidGeometry({1280, 720}, {1280, 720}, {0.0f, 0.0f}, {1.0f, 1.0f}));
    for (const auto render : {std::array<unsigned, 2>{0, 720}, {1280, 0}, {1, 720}, {1280, 1}}) {
        REQUIRE_FALSE(DC::ValidGeometry(render, {2560, 1440}, {}, {1.0f, 1.0f}));
    }
    REQUIRE_FALSE(DC::ValidGeometry({1280, 720}, {1279, 1440}, {}, {1.0f, 1.0f}));
    REQUIRE_FALSE(DC::ValidGeometry({1280, 720}, {2560, 719}, {}, {1.0f, 1.0f}));
    for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::infinity(),
                                -std::numeric_limits<float>::infinity()}) {
        for (unsigned component = 0; component < 2; ++component) {
            std::array<float, 2> value{};
            value[component] = invalid;
            REQUIRE_FALSE(DC::ValidGeometry({1280, 720}, {2560, 1440}, value, {1.0f, 1.0f}));
            REQUIRE_FALSE(DC::ValidGeometry({1280, 720}, {2560, 1440}, {}, value));
        }
    }
}

TEST_CASE("Output motion uses display pixels and the current half-texel bias", "[dlss_contract]") {
    const auto decode = [](u32 grid_y, u32 last_y, float offset) {
        return DC::DecodeOutputMotion({60, grid_y}, {959, last_y}, {1919, 1079}, {1920, 1080},
                                      {offset, -0.987654328f});
    };
    const auto frame = decode(34, 539, -0.15625f);
    REQUIRE(frame);
    REQUIRE(frame->jitter[0] == 0.34375f);
    REQUIRE(frame->jitter[1] == -0.487654328f);
    REQUIRE(2.0f * frame->scale[0] == 1.0f / 960.0f);
    REQUIRE(2.0f * frame->scale[1] == 1.0f / 540.0f);
    REQUIRE(decode(34, 539, -0.84375f)->jitter[0] == -0.34375f);
    REQUIRE_FALSE(decode(33, 539, -0.15625f));
    REQUIRE_FALSE(decode(34, 543, -0.15625f));
    REQUIRE_FALSE(decode(34, 539, 0.01f));
    REQUIRE_FALSE(decode(34, 539, std::numeric_limits<float>::quiet_NaN()));
    REQUIRE_FALSE(DC::DecodeOutputMotion({60, 34}, {959, 539}, {1919, 1087}, {1920, 1080}, {}));
}

TEST_CASE("Full-frame motion reduction requires exact host extents", "[dlss_contract]") {
    REQUIRE(DC::CanReduceOutputMotion({960, 540}, {1920, 1080}, {1920, 1080}));
    REQUIRE(DC::CanReduceOutputMotion({1280, 720}, {2560, 1440}, {2560, 1440}));
    REQUIRE_FALSE(DC::CanReduceOutputMotion({960, 540}, {1920, 1088}, {1920, 1080}));
    REQUIRE_FALSE(DC::CanReduceOutputMotion({960, 540}, {1920, 1080}, {2560, 1440}));
    REQUIRE_FALSE(DC::CanReduceOutputMotion({960, 540}, {960, 540}, {1920, 1080}));
    REQUIRE_FALSE(DC::CanReduceOutputMotion({960, 544}, {1920, 1080}, {1920, 1080}));
    const auto decoded = DC::DecodeOutputMotion({80, 45}, {1279, 719}, {2559, 1439},
                                                {2560, 1440}, {-0.25f, -0.75f});
    REQUIRE(decoded.has_value());
    REQUIRE(decoded->scale[0] * 1280 == 0.5f);
    REQUIRE(decoded->scale[1] * 720 == 0.5f);
}

TEST_CASE("Only Hogwarts output motion raises the temporal weight of moving pixels",
          "[dlss_contract]") {
    REQUIRE(DC::TemporalMotionWeight(true, std::nullopt) == 0.65f);
    REQUIRE(DC::TemporalMotionWeight(false, std::nullopt) < 0.0f);
    for (const bool hogwarts : {false, true}) {
        REQUIRE(DC::TemporalMotionWeight(hogwarts, 0.3f) == 0.3f);
        REQUIRE(DC::TemporalMotionWeight(hogwarts, 0.0f) == 0.0f);
        REQUIRE(DC::TemporalMotionWeight(hogwarts, -1.0f) == -1.0f);
    }
}

TEST_CASE("Hogwarts selects the host upscaler and honors explicit overrides", "[dlss_contract]") {
    using Backend = DC::HogwartsUpscaler;
    REQUIRE(DC::HogwartsPreference(false, "") == Backend::Fsr);
    REQUIRE(DC::HogwartsPreference(true, "") == Backend::Dlss);
    REQUIRE(DC::HogwartsPreference(true, "fsr") == Backend::Fsr);
    REQUIRE(DC::HogwartsPreference(false, "dlss") == Backend::Fsr);
    REQUIRE(DC::HogwartsPreference(true, "dlss") == Backend::Dlss);
    for (bool enabled : {false, true}) {
        REQUIRE(DC::HogwartsPreference(enabled, "native") == Backend::Native);
        REQUIRE(DC::HogwartsPreference(enabled, "standin") == Backend::Standin);
        REQUIRE(DC::HogwartsPreference(enabled, "spatial") == Backend::Native);
    }
}
