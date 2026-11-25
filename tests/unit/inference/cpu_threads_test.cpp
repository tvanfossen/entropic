// SPDX-License-Identifier: Apache-2.0
/**
 * @file cpu_threads_test.cpp
 * @brief Thread defaults count physical cores; batch threads are set (gh#228).
 * @version 2.14.7
 */

#include <catch2/catch_test_macros.hpp>

#include "cpu_only_offload.h"
#include "cpu_threads.h"

#include <string>

namespace {

/**
 * @brief /proc/cpuinfo for one socket, 4 cores, 2 threads each.
 * @return Text.
 * @utility
 * @version 2.14.7
 */
std::string four_core_eight_thread() {
    std::string out;
    for (int cpu = 0; cpu < 8; ++cpu) {
        out += "processor\t: " + std::to_string(cpu) + "\n"
             + "physical id\t: 0\n"
             + "core id\t\t: " + std::to_string(cpu % 4) + "\n\n";
    }
    return out;
}

}  // namespace

SCENARIO("v2.14.7: thread defaults use physical cores and set batch threads",
         "[inference][threads][2.14.7][REQ-INFER-006]") {
    WHEN("cpuinfo lists 4 cores with 2 threads each") {
        CHECK(entropic::count_physical_cores(four_core_eight_thread()) == 4);
    }
    WHEN("cpuinfo has no core ids") {
        CHECK(entropic::count_physical_cores("processor : 0\n") == 0);
    }
    WHEN("nothing is configured") {
        CHECK(entropic::resolve_cpu_threads(0, 0, 4)
              == std::pair<int, int>{4, 4});
    }
    WHEN("only n_threads is configured, batch follows it") {
        CHECK(entropic::resolve_cpu_threads(6, 0, 4)
              == std::pair<int, int>{6, 6});
    }
    WHEN("both are configured") {
        CHECK(entropic::resolve_cpu_threads(0, 2, 4)
              == std::pair<int, int>{4, 2});
    }
}

// gh#235 (v2.14.7): a gpu_layers 0 tier used VRAM for its KV cache and
// compute, starving a GPU handle in the same process.
SCENARIO("v2.14.7: a gpu_layers 0 tier keeps KV and ops off the GPU",
         "[inference][offload][2.14.7][REQ-INFER-019]") {
    CHECK(entropic::resolve_offload(0, true, false)
          == std::pair<bool, bool>{false, false});
    CHECK(entropic::resolve_offload(0, true, true)    // explicit wins
          == std::pair<bool, bool>{true, false});
    CHECK(entropic::resolve_offload(-1, true, false)  // GPU tier unchanged
          == std::pair<bool, bool>{true, true});
    CHECK(entropic::resolve_offload(20, false, true)
          == std::pair<bool, bool>{false, true});
    // Second two-device run: offload flags off still let llama.cpp build a
    // CUDA backend for the context. A CPU-only tier sees no devices at all.
    CHECK(entropic::cpu_only_devices(0, true, false));
    CHECK_FALSE(entropic::cpu_only_devices(0, true, true));  // asked for GPU KV
    CHECK_FALSE(entropic::cpu_only_devices(-1, true, false));
}
