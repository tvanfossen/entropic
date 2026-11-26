// SPDX-License-Identifier: Apache-2.0
/**
 * @file kv_shape.h
 * @brief KV-cache size from a model's per-layer attention shape (gh#235).
 *
 * The estimator priced KV at a flat 16 KiB per token, and documented that as a
 * deliberate over-count for Gemma-4. Measured on the 26B-A4B IQ2 at a 4096
 * context and ubatch 256, llama.cpp allocates 370 MiB (120 MiB for the 5
 * global layers, 250 MiB for the 25 sliding-window layers). The flat rate
 * charged 64 MiB, so it under-counted by 306 MiB. That ate most of the 512 MiB
 * reserve meant for compute buffers, and `gpu_layers: auto` admitted
 * placements that then failed `cudaMalloc` (the v2.14.7 gate,
 * test-gh87-backend-common-chat and test-v2147-two-devices).
 *
 * This prices KV the way llama.cpp allocates it (llama-kv-cache.cpp):
 *   - each layer stores `head_count_kv[l] * key_length` K elements and
 *     `head_count_kv[l] * value_length` V elements per cell, with the SWA
 *     lengths for sliding-window layers;
 *   - V is sized at the widest layer's V for every layer. llama.cpp does that
 *     when the V cache is transposed (flash attention off) and widths vary.
 *     With flash attention on it is per layer, so this over-counts there: the
 *     safe direction;
 *   - a global layer holds `context` cells and a sliding-window layer
 *     `min(context, window + n_ubatch)`.
 *
 * @version 2.14.7
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace entropic {

/// @brief Per-layer attention metadata, as GGUF records it.
struct KvLayerShape {
    std::vector<int> head_count_kv;  ///< Per layer (a scalar key is expanded).
    std::vector<bool> swa;           ///< Per layer; empty means no SWA layers.
    int key_length = 0;              ///< Global-layer K head dim.
    int value_length = 0;            ///< Global-layer V head dim.
    int key_length_swa = 0;          ///< SWA-layer K head dim (0 = key_length).
    int value_length_swa = 0;        ///< SWA-layer V head dim (0 = value_length).
    int swa_window = 0;              ///< `sliding_window`; 0 = none.
};

/// @brief KV elements per cell, summed over each kind of layer.
struct KvCellCost {
    bool known = false;      ///< False: price with the flat rate instead.
    uint64_t full_k = 0;     ///< K elements per cell, global layers.
    uint64_t full_v = 0;     ///< V elements per cell, global layers.
    uint64_t swa_k = 0;      ///< K elements per cell, sliding-window layers.
    uint64_t swa_v = 0;      ///< V elements per cell, sliding-window layers.
    int swa_window = 0;      ///< Window, for the SWA cell count.
};

/**
 * @brief Whether layer @p l is a sliding-window layer.
 * @param s Attention shape.
 * @param l Layer index.
 * @return True for an SWA layer of a model with a window.
 * @utility
 * @version 2.14.7
 */
inline bool kv_layer_is_swa(const KvLayerShape& s, size_t l) {
    return !s.swa.empty() && s.swa[l] && s.swa_window > 0;
}

/**
 * @brief K or V elements per cell for one layer.
 * @param s Attention shape.
 * @param l Layer index.
 * @param value True for V, false for K.
 * @return heads x head dim for that layer.
 * @utility
 * @version 2.14.7
 */
inline uint64_t kv_layer_elems(const KvLayerShape& s, size_t l, bool value) {
    const bool w = kv_layer_is_swa(s, l);
    const int full = value ? s.value_length : s.key_length;
    const int swa = value ? s.value_length_swa : s.key_length_swa;
    const int dim = (w && swa > 0) ? swa : full;
    return static_cast<uint64_t>(std::max(s.head_count_kv[l], 0))
         * static_cast<uint64_t>(dim);
}

/**
 * @brief Per-cell KV element counts for a model's layers.
 * @param s Attention shape from the GGUF.
 * @return The cost; `known == false` when the shape is incomplete.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
inline KvCellCost kv_cell_cost(const KvLayerShape& s) {
    KvCellCost c;
    const size_t n = s.head_count_kv.size();
    const bool usable = n > 0 && s.key_length > 0 && s.value_length > 0
                     && (s.swa.empty() || s.swa.size() == n);
    if (!usable) { return c; }
    uint64_t v_max = 0;
    for (size_t l = 0; n > l; ++l) {
        v_max = std::max(v_max, kv_layer_elems(s, l, true));
    }
    for (size_t l = 0; n > l; ++l) {
        const bool w = kv_layer_is_swa(s, l);
        (w ? c.swa_k : c.full_k) += kv_layer_elems(s, l, false);
        (w ? c.swa_v : c.full_v) += v_max;  // transposed V: widest layer
    }
    c.swa_window = s.swa_window;
    c.known = true;
    return c;
}

/**
 * @brief KV bytes for one context of @p ctx cells (gh#235).
 * @param c Per-cell cost.
 * @param ctx Context length per session.
 * @param n_ubatch Physical batch; SWA layers hold window + ubatch cells.
 * @param sessions Sequences that each hold a context.
 * @param k_bytes_per_elem K cache bytes per element (2.0 for f16).
 * @param v_bytes_per_elem V cache bytes per element.
 * @return Bytes llama.cpp allocates for the KV cache.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
inline uint64_t kv_cache_bytes(const KvCellCost& c, int ctx, int n_ubatch,
                               int sessions, double k_bytes_per_elem,
                               double v_bytes_per_elem) {
    const auto cells = static_cast<double>(std::max(ctx, 0));
    const double swa_cells = c.swa_window > 0
        ? std::min(cells, static_cast<double>(c.swa_window
                                              + std::max(n_ubatch, 0)))
        : cells;
    const double per_session =
        cells * (static_cast<double>(c.full_k) * k_bytes_per_elem
                 + static_cast<double>(c.full_v) * v_bytes_per_elem)
        + swa_cells * (static_cast<double>(c.swa_k) * k_bytes_per_elem
                       + static_cast<double>(c.swa_v) * v_bytes_per_elem);
    return static_cast<uint64_t>(per_session
                                 * static_cast<double>(std::max(sessions, 1)));
}

}  // namespace entropic
