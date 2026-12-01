// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_vram_bytes.cpp
 * @brief Model test: a loaded backend reports the device memory it holds
 *        (gh#242).
 *
 * LlamaCppBackend::info().vram_bytes was hard-coded to 0, so the model
 * suite's VRAM leak watch (VRAM_LEAK_THRESHOLD in model_test_context.h)
 * could never fire, and "VRAM: before=0 after=0" was printed for every
 * test. That is why the gate never caught #240 (about 1.1 GB per load).
 *
 * Qwen3.5-0.8B fully on the GPU: info().vram_bytes must be non-zero and
 * within tolerance of the drop in free device memory the load caused.
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include "../../src/inference/llama_cpp_backend.h"

#include "../../src/inference/device_memory.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>

namespace fs = std::filesystem;

SCENARIO("v2.15.0: a GPU-resident backend reports its device memory",
         "[model][gh242][vram][2.15.0][REQ-INFER-024]") {
    const char* home = std::getenv("HOME");
    REQUIRE(home != nullptr);
    const fs::path gguf =
        fs::path(home) / ".entropic" / "models" / "Qwen3.5-0.8B-Q8_0.gguf";
    REQUIRE(fs::is_regular_file(gguf));  // missing model fails, never skips
    entropic::ModelConfig cfg;
    cfg.path = gguf;
    cfg.adapter = "qwen35";
    cfg.context_length = 4096;
    cfg.gpu_layers = 99;
    cfg.use_mlock = false;
    cfg.flash_attn = false;
    cfg.cache_type_k = "f16";
    cfg.cache_type_v = "f16";

    const uint64_t free_before = entropic::query_device_free_vram_bytes();
    REQUIRE(free_before > 0);  // a GPU build with a device
    entropic::LlamaCppBackend backend;
    REQUIRE(backend.load(cfg));
    REQUIRE(backend.activate());
    const uint64_t free_after = entropic::query_device_free_vram_bytes();
    const uint64_t reported = backend.info().vram_bytes;
    const uint64_t measured =
        free_before > free_after ? free_before - free_after : 0;
    INFO("reported=" << reported << " measured drop=" << measured);
    CHECK(reported > 0);
    // The driver's own overhead (CUDA context, pool slack) is in the drop
    // and not in llama.cpp's buffers, so allow the report to run under it,
    // but it must not exceed it by much or be a small fraction of it.
    CHECK(reported <= measured + (64ull << 20));
    CHECK(reported * 2 >= measured);
    backend.deactivate();
    backend.unload();
}
