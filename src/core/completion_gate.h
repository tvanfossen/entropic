// SPDX-License-Identifier: Apache-2.0
/**
 * @file completion_gate.h
 * @brief A tier that owes an explicit completion must be able to call one
 *        (gh#213).
 *
 * `explicit_completion: true` means a turn ends only with a concluding call:
 * entropic.complete, or entropic.delegate / entropic.pipeline, through which
 * a single-delegate relay tier concludes. An allowlist that excludes all
 * three (for example `allowed_tools: []`) made every turn burn its retries
 * and fail with zero_tool_calls_with_explicit_completion. It is refused at
 * configure, naming the tier.
 *
 * @version 2.14.8
 */

#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace entropic {

/**
 * @brief The tools that can conclude a turn that owes explicit completion.
 * @return entropic.complete, entropic.delegate, entropic.pipeline.
 * @utility
 * @version 2.14.8
 */
inline const std::vector<std::string>& concluding_tools() {
    static const std::vector<std::string> kTools = {
        "entropic.complete", "entropic.delegate", "entropic.pipeline"};
    return kTools;
}

/**
 * @brief The concluding tools @p allowed lets a tier call.
 * @param allowed The tier's declared allowlist; nullopt = every tool.
 * @return The callable concluding tools, in concluding_tools() order.
 * @req REQ-LOOP-004
 * @version 2.14.8
 */
inline std::vector<std::string> callable_concluding_tools(
    const std::optional<std::vector<std::string>>& allowed) {
    std::vector<std::string> out;
    for (const auto& t : concluding_tools()) {
        if (!allowed || std::find(allowed->begin(), allowed->end(), t)
                            != allowed->end()) {
            out.push_back(t);
        }
    }
    return out;
}

/**
 * @brief Why a tier can never finish a turn, or "" when it can (gh#213).
 *
 * v2.15.0 (maintainer decision 2026-12-01): a tier whose identity sets its
 * own max_iterations is not refused, because the cap is its deliberate exit.
 * That is gh#169's capped delegate, which hands its parent the last summary
 * it wrote. The global default cap does not count: gh#213's case is a tier
 * nobody meant to end that way.
 *
 * @param tier Tier name.
 * @param explicit_completion Whether the tier owes a concluding call.
 * @param allowed The tier's declared allowlist; nullopt = every tool.
 * @param identity_max_iterations The identity's own cap; -1 (or <= 0) = none.
 * @return "" when the tier can conclude; otherwise the refusal, naming it.
 * @req REQ-LOOP-004
 * @version 2.15.0
 */
inline std::string unfinishable_completion_error(
    const std::string& tier, bool explicit_completion,
    const std::optional<std::vector<std::string>>& allowed,
    int identity_max_iterations = -1) {
    std::string err;
    if (explicit_completion && identity_max_iterations <= 0
        && callable_concluding_tools(allowed).empty()) {
        err = "tier '" + tier + "' sets explicit_completion: true but its "
              "allowed_tools excludes entropic.complete, entropic.delegate "
              "and entropic.pipeline, so no turn can ever finish; allow one "
              "of them, set explicit_completion: false, or give the "
              "identity its own max_iterations if the cap is meant to end it";
    }
    return err;
}

}  // namespace entropic
