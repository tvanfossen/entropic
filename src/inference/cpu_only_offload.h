// SPDX-License-Identifier: Apache-2.0
/**
 * @file cpu_only_offload.h
 * @brief A `gpu_layers: 0` tier is CPU-only (gh#235).
 *
 * In a CUDA build llama.cpp puts the KV cache (offload_kqv) and large
 * host-tensor ops (op_offload) on the GPU even with no layers offloaded. In
 * the two-device test, the "CPU" handle took VRAM the GPU handle had
 * planned for, and the A4B load then ran out. User decision 2026-11-25:
 * gpu_layers 0 means no VRAM, and an explicit offload_kqv still wins.
 *
 * @version 2.14.7
 */

#pragma once

#include <utility>

namespace entropic {

/**
 * @brief Resolve (offload_kqv, op_offload) for a context.
 * @param gpu_layers Configured GPU layers.
 * @param offload_kqv Configured offload_kqv.
 * @param offload_kqv_explicit Whether the config set offload_kqv.
 * @return {offload_kqv, op_offload}.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
inline std::pair<bool, bool> resolve_offload(int gpu_layers, bool offload_kqv,
                                             bool offload_kqv_explicit) {
    const bool cpu_only = gpu_layers == 0;
    const bool kqv = (cpu_only && !offload_kqv_explicit) ? false : offload_kqv;
    return {kqv, !cpu_only};
}

/**
 * @brief Whether the model should see no GPU devices at all (gh#235).
 *
 * offload_kqv and op_offload off were not enough: with GPU devices
 * present, llama.cpp still built CUDA backends for the context, and the
 * "CPU" handle took VRAM a GPU handle had planned for (second two-device
 * run). An empty device list leaves only the CPU backend. An explicit
 * offload_kqv: true keeps the devices, because the operator asked for the
 * KV cache on the GPU.
 *
 * @param gpu_layers Configured GPU layers.
 * @param offload_kqv Configured offload_kqv.
 * @param offload_kqv_explicit Whether the config set offload_kqv.
 * @return true to load with an empty device list.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
inline bool cpu_only_devices(int gpu_layers, bool offload_kqv,
                             bool offload_kqv_explicit) {
    return gpu_layers == 0 && !(offload_kqv_explicit && offload_kqv);
}

}  // namespace entropic
