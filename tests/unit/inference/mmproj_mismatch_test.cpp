// SPDX-License-Identifier: Apache-2.0
/**
 * @file mmproj_mismatch_test.cpp
 * @brief A configured mmproj that does not fit the model fails activation,
 *        typed, instead of continuing text-only (gh#240, v2.15.0).
 *
 * Qwen3.5-0.8B (CPU) paired with gemma-4-E4B's projector: the embedding
 * sizes differ, so mtmd cannot initialise. Before 2.15.0 the backend logged
 * an error and went ACTIVE text-only, and every re-activation leaked the
 * projector's buffers (upstream; fixed in llama.cpp by the f6d944f6d bump).
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include "llama_cpp_backend.h"

#include <cstdlib>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

SCENARIO("v2.15.0: a mismatched mmproj fails activation instead of continuing text-only",
         "[inference][gh240][mmproj][2.15.0][REQ-INFER-001]") {
    const char* home = std::getenv("HOME");
    REQUIRE(home != nullptr);
    const fs::path dir = fs::path(home) / ".entropic" / "models";
    const fs::path gguf = dir / "Qwen3.5-0.8B-Q8_0.gguf";
    const fs::path mmproj = dir / "gemma-4-E4B-it-mmproj-F16.gguf";
    // CI (CPU-only, no models) runs this target too: same rule as
    // backend_real_model_smoke_test, which warns and returns without them.
    if (!fs::is_regular_file(gguf) || !fs::is_regular_file(mmproj)) {
        WARN("model or mmproj absent under " << dir.string());
        return;
    }
    entropic::ModelConfig cfg;
    cfg.path = gguf;
    cfg.adapter = "qwen35";
    cfg.context_length = 512;
    cfg.gpu_layers = 0;
    cfg.use_mlock = false;
    cfg.flash_attn = false;
    cfg.n_threads = 2;
    cfg.mmproj_path = mmproj;
    entropic::LlamaCppBackend backend;
    REQUIRE(backend.load(cfg));
    CHECK_FALSE(backend.activate());
    CHECK(backend.state() != entropic::ModelState::ACTIVE);
    backend.unload();
}
