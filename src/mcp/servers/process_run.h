// SPDX-License-Identifier: Apache-2.0
/**
 * @file process_run.h
 * @brief Run one child process under a deadline and the run's cancel token
 *        (gh#140).
 *
 * The child leads its own process group. On the deadline, on a cancel, and
 * after a normal exit, the whole group is SIGKILLed, then the child is
 * reaped: nothing is left running and no zombie remains. Shared by the
 * bash and git servers. Git used a blocking waitpid with no deadline, so a
 * hung git (hook, credential prompt, lock, network) held the turn forever.
 *
 * @version 2.14.8
 */

#pragma once

#include <string>
#include <vector>

namespace entropic {

/**
 * @brief One command's outcome.
 * @req REQ-MCP-023
 * @version 2.14.8
 */
struct ProcessRun {
    std::string output;        ///< Combined stdout+stderr (partial on timeout)
    int exit_code = -1;        ///< Exit status; 128+N if killed by signal N
    bool timed_out = false;    ///< The deadline expired and the group was killed
    bool cancelled = false;    ///< The run was interrupted and the group was killed (gh#172)
    long long elapsed_ms = 0;  ///< Wall time, spawn to reap
};

/**
 * @brief Run @p argv to completion, its deadline or a cancel.
 * @param argv Program (looked up on PATH) and arguments; no shell.
 * @param timeout_s Wall-clock limit in seconds.
 * @param tag Log prefix ("bash", "git").
 * @return The run.
 * @req REQ-MCP-023
 * @version 2.14.8
 */
ProcessRun run_process(const std::vector<std::string>& argv, int timeout_s,
                       const std::string& tag);

}  // namespace entropic
