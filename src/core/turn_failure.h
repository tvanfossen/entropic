// SPDX-License-Identifier: Apache-2.0
/**
 * @file turn_failure.h
 * @brief The sentence describing a failed turn, shared by the engine's
 *        top-level report and a failed delegation's summary (gh#222).
 * @version 2.14.7
 */

#pragma once

#include <entropic/core/engine_types.h>

#include <string>
#include <unordered_map>

namespace entropic {

/**
 * @brief The sentence a caller can act on, for each known failure reason.
 * @param reason failure_reason recorded by the loop.
 * @return The explanation, or "" for a reason with none (reported by name).
 * v2.14.7: output_budget_exhausted (gh#245).
 * @utility
 * @version 2.14.7
 */
inline std::string failure_explanation(const std::string& reason) {
    static const std::unordered_map<std::string, std::string> kWhy = {
        {"zero_tool_calls_with_explicit_completion",
         ": the tier must end every turn with a tool call "
         "(explicit_completion), and it answered without one through every "
         "retry"},
        {"context_overflow",
         ": the prompt does not fit the tier's context window"},
        {"generation_failed",
         ": generation failed on every retry — see the inference log for "
         "the backend error"},
        {"output_budget_exhausted",
         ": the reply reached the tier's max_output_tokens before it "
         "finished and was cut off; raise max_output_tokens for the tier or "
         "ask for a shorter answer"},
        {"empty_response",
         ": the model replied with nothing — no answer and no tool call — "
         "through every retry"},
    };
    const auto it = kWhy.find(reason);
    return it == kWhy.end() ? std::string{} : it->second;
}

/**
 * @brief Describe a failed top-level turn for its caller (gh#209/#212).
 *
 * Reads the reason the loop recorded when it entered ERROR; known reasons
 * get a sentence a caller can act on (failure_explanation), any other is
 * reported by name.
 *
 * @param ctx Finished loop context.
 * @return "" unless the run ended in ERROR.
 * v2.14.7: moved to turn_failure.h so a failed delegation reports the same
 * sentence (gh#222).
 *
 * @utility
 * @version 2.14.7
 */
inline std::string describe_turn_failure(const LoopContext& ctx) {
    std::string why;
    if (ctx.state == AgentState::ERROR) {
        auto meta = [&ctx](const char* key) {
            auto it = ctx.metadata.find(key);
            return it == ctx.metadata.end() ? std::string{} : it->second;
        };
        const auto reason = meta("failure_reason");
        why = (reason.empty() ? std::string("unknown") : reason)
            + " (tier '" + meta("failure_tier") + "')"
            + failure_explanation(reason);
    }
    return why;
}

} // namespace entropic
