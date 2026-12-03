// SPDX-License-Identifier: Apache-2.0
/**
 * @file mtp_repack.h
 * @brief MTP needs the target and its head loaded without CPU weight
 *        repacking (gh#235).
 *
 * On the CPU, llama.cpp repacks quantized weights into an interleaved
 * layout (CPU_REPACK, e.g. q4_0_8x8) for faster matmuls. With MTP, the head
 * shares the target's KV and reads its hidden states, and every draft was
 * rejected while either model was repacked. Measured on E4B + its MTP head,
 * CPU-only build, test-gh106-mtp (2026-11-26):
 *
 * | target repack | head repack | drafted | accepted |
 * |---|---|---|---|
 * | on  | on  | 1024 | 0 |
 * | on  | off | 1024 | 0 |
 * | off | on  | 1024 | 0 |
 * | off | off | 176  | 32 (18.2%, same as on the GPU) |
 *
 * A CPU-only MTP tier therefore decoded at about 2 tok/s and looked hung:
 * the two-device test's CPU handle ran into its 900 s timeout.
 *
 * @version 2.14.7
 */

#pragma once

#include <entropic/types/config.h>

#include <string>
#include <vector>

namespace entropic {

/**
 * @brief Turn CPU weight repacking off for every tier that will run MTP.
 *
 * A tier runs MTP when its `speculative_mtp` override says so, otherwise
 * when the global `inference.speculative.mtp` does. That is the same rule
 * as ModelOrchestrator::resolve_mtp_effective. Called before any load,
 * because the target is loaded before the head is attached.
 *
 * @param cfg Parsed config (tiers mutated).
 * @return Names of the tiers changed, for the log.
 * @req REQ-INFER-015
 * @version 2.14.7
 */
inline std::vector<std::string> disable_repack_for_mtp_tiers(ParsedConfig& cfg) {
    std::vector<std::string> changed;
    for (auto& [name, tier] : cfg.models.tiers) {
        const bool mtp = tier.speculative_mtp.value_or(
            cfg.inference.speculative.mtp);
        if (mtp && tier.cpu_weight_repack) {
            tier.cpu_weight_repack = false;
            changed.push_back(name);
        }
    }
    return changed;
}

/**
 * @brief Whether any of the target's weights live in CPU memory.
 * @param gpu_layers Configured GPU layers (-1 or >= n_layer: all).
 * @param cpu_moe_layers Layers whose experts are kept on the host.
 * @param n_layer The model's layer count.
 * @param gpu_present Whether the build has a GPU device to offload to.
 * @return True when some weights are CPU-resident, and so may be repacked.
 * @req REQ-INFER-015
 * @version 2.14.7
 */
inline bool target_weights_on_cpu(int gpu_layers, int cpu_moe_layers,
                                  int n_layer, bool gpu_present) {
    const bool all_layers = gpu_layers < 0 || gpu_layers >= n_layer;
    return !gpu_present || !all_layers || cpu_moe_layers > 0;
}

}  // namespace entropic
