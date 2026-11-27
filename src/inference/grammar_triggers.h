// SPDX-License-Identifier: Apache-2.0
/**
 * @file grammar_triggers.h
 * @brief A lazy tool-call grammar's triggers, carried in vendor-neutral form
 *        (gh#241).
 *
 * An AUTO tools render gives a LAZY grammar and the triggers that arm it
 * (rendered->grammar_triggers). The backend header keeps llama.cpp's
 * common types out, so the triggers are stored the way llama.cpp's
 * common_sampler consumes them: regex patterns and token ids. The
 * conversion below is common_sampler_init's (common/sampling.cpp), so plain
 * decode arms on exactly what the speculative path arms on.
 *
 * @version 2.14.8
 */

#pragma once

#include <common.h>

#include <cstdint>
#include <string>
#include <vector>

namespace entropic {

/**
 * @brief Triggers as patterns and tokens, the form both decode paths take.
 * @version 2.14.8
 */
struct LazyTriggerLists {
    std::vector<std::string> patterns;  ///< Regexes (WORD escaped, FULL anchored)
    std::vector<int32_t> tokens;        ///< Token-id triggers
};

/**
 * @brief Convert a render's triggers as common_sampler_init does.
 *
 * WORD is regex-escaped, PATTERN passes through, PATTERN_FULL is anchored
 * with ^ and $ unless already anchored, TOKEN becomes a token id.
 *
 * @param triggers rendered->grammar_triggers.
 * @return Patterns and tokens.
 * @req REQ-INFER-008
 * @version 2.14.8
 */
inline LazyTriggerLists lazy_trigger_lists(
    const std::vector<common_grammar_trigger>& triggers) {
    LazyTriggerLists out;
    for (const auto& t : triggers) {
        if (t.type == COMMON_GRAMMAR_TRIGGER_TYPE_TOKEN) {
            out.tokens.push_back(t.token);
        } else if (t.type == COMMON_GRAMMAR_TRIGGER_TYPE_WORD) {
            out.patterns.push_back(regex_escape(t.value));
        } else if (t.type == COMMON_GRAMMAR_TRIGGER_TYPE_PATTERN_FULL) {
            const std::string& v = t.value;
            out.patterns.push_back(v.empty() ? std::string("^$")
                : (v.front() != '^' ? "^" : "") + v + (v.back() != '$' ? "$" : ""));
        } else {
            out.patterns.push_back(t.value);
        }
    }
    return out;
}

/**
 * @brief The stored lists back as common_params_sampling triggers.
 *
 * Patterns go back as PATTERN (already escaped or anchored), so
 * common_sampler_init passes them through unchanged.
 *
 * @param patterns Converted patterns.
 * @param tokens Token-id triggers.
 * @return Triggers for cps.grammar_triggers.
 * @req REQ-INFER-008
 * @version 2.14.8
 */
inline std::vector<common_grammar_trigger> to_common_triggers(
    const std::vector<std::string>& patterns, const std::vector<int32_t>& tokens) {
    std::vector<common_grammar_trigger> out;
    for (const auto& p : patterns) {
        out.push_back({COMMON_GRAMMAR_TRIGGER_TYPE_PATTERN, p, LLAMA_TOKEN_NULL});
    }
    for (int32_t t : tokens) {
        out.push_back({COMMON_GRAMMAR_TRIGGER_TYPE_TOKEN, "", t});
    }
    return out;
}

}  // namespace entropic
