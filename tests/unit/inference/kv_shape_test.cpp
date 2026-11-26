// SPDX-License-Identifier: Apache-2.0
/**
 * @file kv_shape_test.cpp
 * @brief KV priced from the model's attention shape (gh#235).
 *
 * Figures are tonight's measurement of gemma-4 26B-A4B IQ2 (v2.14.7 gate,
 * test-gh87-backend-common-chat), context 4096, ubatch 256, f16 KV:
 * llama.cpp allocated 120 MiB for the 5 global layers and 250 MiB for the
 * 25 sliding-window layers. The GGUF says: head_count_kv 8 on SWA layers and
 * 2 on every sixth (global) layer, key/value_length 512, *_swa 256, window
 * 1024.
 *
 * @version 2.14.7
 */

#include "kv_shape.h"
#include "vram_footprint.h"

#include <catch2/catch_test_macros.hpp>

using namespace entropic;

namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;

/**
 * @brief gemma-4 26B-A4B's attention shape, from its GGUF.
 * @return The shape.
 * @utility
 * @version 2.14.7
 */
KvLayerShape a4b_shape() {
    KvLayerShape s;
    for (int l = 0; 30 > l; ++l) {
        const bool global = (l % 6) == 5;
        s.head_count_kv.push_back(global ? 2 : 8);
        s.swa.push_back(!global);
    }
    s.key_length = 512;
    s.value_length = 512;
    s.key_length_swa = 256;
    s.value_length_swa = 256;
    s.swa_window = 1024;
    return s;
}

}  // namespace

SCENARIO("v2.14.7: A4B's KV is priced as llama.cpp allocates it",
         "[inference][vram][gh235][2.14.7][REQ-INFER-019]") {
    const KvCellCost c = kv_cell_cost(a4b_shape());
    REQUIRE(c.known);
    CHECK(c.full_k == 5u * 2u * 512u);
    CHECK(c.full_v == 5u * 2048u);   // transposed V: the widest layer's
    CHECK(c.swa_k == 25u * 8u * 256u);
    CHECK(c.swa_v == 25u * 2048u);
    const uint64_t kv = kv_cache_bytes(c, 4096, 256, 1, 2.0, 2.0);
    CHECK(kv == 370u * kMiB);  // 120 global + 250 SWA, as measured
}

SCENARIO("v2.14.7: the A4B estimate covers the buffers that failed to fit",
         "[inference][vram][gh235][2.14.7][REQ-INFER-019]") {
    FootprintInputs in;
    in.weights_bytes = 9535ull * kMiB;
    in.gpu_layers = -1;
    in.context_length = 4096;
    in.vram_reserve_mb = 512;
    in.n_ubatch = 256;
    in.kv = kv_cell_cost(a4b_shape());
    const FootprintEstimate est = estimate_vram_footprint(in);
    REQUIRE(est.known);
    // Weights + 370 MiB KV + the reserve. The flat rate charged 64 MiB of
    // KV and admitted a placement whose compute buffer then failed.
    CHECK(est.bytes >= (9535ull + 370ull + 512ull) * kMiB);
}

SCENARIO("v2.14.7: an incomplete attention shape falls back to the flat rate",
         "[inference][vram][gh235][2.14.7][REQ-INFER-019]") {
    KvLayerShape s = a4b_shape();
    s.swa.pop_back();  // length disagrees with head_count_kv
    CHECK_FALSE(kv_cell_cost(s).known);
    KvLayerShape none;
    CHECK_FALSE(kv_cell_cost(none).known);
}
