// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2147_failed_load_exit.cpp
 * @brief Model test: a load that fails after its weights are on the GPU
 *        frees them, so the process exits cleanly (gh#244).
 *
 * v2.14.6 overnight gate, every attempt of test-v219-gemma4-a4b and
 * test-gh87-orchestrator-cutover: gemma4_a4b_iq2 put 31/31 layers on the
 * GPU, llama_init_from_model could not allocate its compute buffer, the
 * load failed and was reported, and then the process aborted at exit
 * ("CUDA error: driver shutting down", ggml_backend_cuda_buffer_free_buffer).
 * The model outlived the failure and was freed during static teardown.
 *
 * The backend here lives in a static, like the harness's global context, so
 * it is destroyed after main returns: the teardown the abort happened in.
 * Full offload plus a 128K f16 KV cache cannot fit the dev card, so the
 * context allocation fails after the weights load. ctest sees the abort as
 * a failure even though every assertion passed.
 *
 * @version 2.14.7
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/types/config.h>

#include "../../src/inference/llama_cpp_backend.h"

#include <cstdlib>
#include <filesystem>
#include <memory>

namespace {

/// @brief Outlives main(), as the harness's global context does.
std::unique_ptr<entropic::LlamaCppBackend> g_backend;

/**
 * @brief The A4B IQ2 GGUF the gate used.
 * @return Path under ~/.entropic/models.
 * @utility
 * @version 2.14.7
 */
std::filesystem::path a4b_path() {
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home != nullptr ? home : "") / ".entropic"
         / "models" / "gemma-4-26B-A4B-it-UD-IQ2_M.gguf";
}

}  // namespace

TEST_CASE("v2.14.7: a load that fails after the weights are resident frees "
          "them and the process exits cleanly",
          "[model][inference][gh244][2.14.7]") {
    const auto path = a4b_path();
    REQUIRE(std::filesystem::exists(path));  // a missing model is a failure
    entropic::ModelConfig cfg;
    cfg.path = path;
    cfg.adapter = "gemma4";
    cfg.gpu_layers = -1;            // every layer on the GPU
    cfg.context_length = 131072;    // f16 KV this size cannot also fit
    cfg.cache_type_k = "f16";
    cfg.cache_type_v = "f16";
    cfg.use_mlock = false;
    cfg.flash_attn = false;
    g_backend = std::make_unique<entropic::LlamaCppBackend>();
    const bool ok = g_backend->load_and_activate(cfg);
    REQUIRE_FALSE(ok);  // the premise: the context allocation failed
    CHECK(g_backend->llama_model_ptr() == nullptr);
    CHECK(g_backend->llama_context_ptr() == nullptr);
    // g_backend is NOT reset: its destructor runs after main returns.
}
