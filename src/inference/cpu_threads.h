// SPDX-License-Identifier: Apache-2.0
/**
 * @file cpu_threads.h
 * @brief CPU thread counts for a llama context (gh#228).
 *
 * `n_threads: 0` resolved to std::thread::hardware_concurrency(), which
 * counts hyperthreads. Measured in gh#228 (E4B QAT Q4 on an i7-7700K, 4
 * cores / 8 threads): 4 threads gave 7.7 tok/s and 8 gave 7.0, so the
 * default landed on the slower setting. The default is now the physical
 * core count. `n_threads_batch` (prefill and batch decode) was never set,
 * so it stayed at llama.cpp's 4 whatever the operator configured; it now
 * follows n_threads unless set.
 *
 * @version 2.14.7
 */

#pragma once

#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

namespace entropic {

/**
 * @brief Count physical cores in /proc/cpuinfo text.
 *
 * A physical core is a distinct ("physical id", "core id") pair. Text with
 * no core ids (some ARM kernels) yields 0, and the caller falls back.
 *
 * @param cpuinfo /proc/cpuinfo contents.
 * @return Physical core count, or 0 when it cannot be read.
 * @utility
 * @version 2.14.7
 */
inline int count_physical_cores(const std::string& cpuinfo) {
    std::set<std::pair<std::string, std::string>> cores;
    std::istringstream in(cpuinfo);
    std::string line;
    std::string physical = "0";
    auto value_of = [](const std::string& l) {
        auto colon = l.find(':');
        auto v = colon == std::string::npos ? std::string{} : l.substr(colon + 1);
        auto start = v.find_first_not_of(" \t");
        return start == std::string::npos ? std::string{} : v.substr(start);
    };
    while (std::getline(in, line)) {
        if (line.rfind("physical id", 0) == 0) { physical = value_of(line); }
        if (line.rfind("core id", 0) == 0) {
            cores.emplace(physical, value_of(line));
        }
    }
    return static_cast<int>(cores.size());
}

/**
 * @brief The host's physical core count, falling back to logical CPUs.
 * @return Physical cores; hardware_concurrency() when /proc/cpuinfo has no
 *         core ids; 4 when even that is unknown.
 * @utility
 * @version 2.14.7
 */
inline int host_physical_cores() {
    std::ifstream f("/proc/cpuinfo");
    std::stringstream ss;
    ss << f.rdbuf();
    int n = count_physical_cores(ss.str());
    if (n <= 0) { n = static_cast<int>(std::thread::hardware_concurrency()); }
    return n > 0 ? n : 4;
}

/**
 * @brief Resolve (n_threads, n_threads_batch) for a context (gh#228).
 * @param n_threads Configured generation threads (0 = auto).
 * @param n_threads_batch Configured batch threads (0 = follow n_threads).
 * @param physical_cores Host physical cores.
 * @return The pair to give llama.cpp.
 * @utility
 * @version 2.14.7
 */
inline std::pair<int, int> resolve_cpu_threads(int n_threads,
                                               int n_threads_batch,
                                               int physical_cores) {
    const int gen = n_threads > 0 ? n_threads : physical_cores;
    return {gen, n_threads_batch > 0 ? n_threads_batch : gen};
}

}  // namespace entropic
