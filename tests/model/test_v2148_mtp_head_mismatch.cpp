// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_mtp_head_mismatch.cpp
 * @brief Model test: an MTP head built for another trunk is a typed error,
 *        not a GGML_ASSERT that kills the process (gh#221).
 *
 * The E4B QAT trunk paired with the E2B head (output width 1536 against
 * 2560) died in GGML_ASSERT(ggml_can_mul_mat). Under `entropic serve` that
 * kills every session. Here the mismatched pair must return
 * ENTROPIC_ERROR_SPECULATIVE_INCOMPATIBLE_CONFIG naming both files. The same
 * backend must then run MTP with the right head, so the process survived
 * and nothing was left half-built.
 *
 * @version 2.14.8
 */

#include "gh87_verify_helpers.h"  // LlamaCppBackend + config/result/message

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>

namespace {

/**
 * @brief E4B QAT trunk config, fully on the GPU.
 * @param path Trunk GGUF.
 * @return Config.
 * @utility
 * @version 2.14.8
 */
entropic::ModelConfig trunk_cfg(const std::filesystem::path& path) {
    entropic::ModelConfig cfg;
    cfg.path = path;
    cfg.adapter = "gemma4";
    cfg.context_length = 4096;
    cfg.gpu_layers = 99;
    cfg.keep_warm = false;
    cfg.use_mlock = false;
    cfg.flash_attn = false;
    cfg.n_batch = 512;
    return cfg;
}

}  // namespace

TEST_CASE("v2.14.8: a mismatched MTP head is refused with a typed error",
          "[model][gh221][mtp][2.14.8][REQ-INFER-015]") {
    auto trunk = gh87verify::model_path("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    auto wrong = gh87verify::model_path("mtp-gemma-4-E2B-it.gguf");
    auto right = gh87verify::model_path("mtp-gemma-4-E4B-it.gguf");
    // A missing model is a failure, never a skip.
    REQUIRE(std::filesystem::is_regular_file(trunk));
    REQUIRE(std::filesystem::is_regular_file(wrong));
    REQUIRE(std::filesystem::is_regular_file(right));

    entropic::LlamaCppBackend backend;
    REQUIRE(backend.load(trunk_cfg(trunk)));
    REQUIRE(backend.activate());

    std::atomic<bool> cancel{false};
    std::function<void(std::string_view)> no_stream;
    entropic::Message u;
    u.role = "user";
    u.content = "Continue: 1\n2\n3\n4\n";
    entropic::GenerationParams p;
    p.max_tokens = 16;
    p.temperature = 0.0f;

    auto bad = backend.generate_mtp({u}, p, no_stream, cancel, wrong.string(), 8);
    INFO("mismatch: code=" << bad.error_code << " msg=" << bad.error_message);
    CHECK(bad.error_code == ENTROPIC_ERROR_SPECULATIVE_INCOMPATIBLE_CONFIG);
    CHECK(bad.error_message.find("mtp-gemma-4-E2B-it.gguf") != std::string::npos);
    CHECK(bad.error_message.find("gemma-4-E4B-it-qat") != std::string::npos);

    auto good = backend.generate_mtp({u}, p, no_stream, cancel, right.string(), 8);
    INFO("match: code=" << good.error_code << " drafted=" << good.n_drafted);
    CHECK(good.error_code == ENTROPIC_OK);
    CHECK(good.n_drafted > 0);  // MTP actually ran after the refusal
    backend.deactivate();
    backend.unload();
}
