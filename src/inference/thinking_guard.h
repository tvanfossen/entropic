// SPDX-License-Identifier: Apache-2.0
/**
 * @file thinking_guard.h
 * @brief enable_thinking: false is enforced in decoding, not only hinted to
 *        the chat template (v2.14.7, user decision 2026-11-27).
 *
 * The flag reached the template, but nothing stopped the model from opening
 * its reasoning channel anyway. gemma-4 E4B with thinking off still emitted
 * <|channel>thought about one turn in three on test-v2147-length-loop and
 * spent its 64-token budget there. With thinking off, the reasoning-open
 * token is banned through logit_bias, which every decode path reads (plain,
 * speculative and MTP).
 *
 * @version 2.14.7
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace entropic {

/**
 * @brief Reasoning-open markers of the supported families.
 * @return gemma4's <|channel> and the <think> of Qwen and Nemotron.
 * @utility
 * @version 2.14.7
 */
inline const std::vector<std::string>& thinking_open_markers() {
    static const std::vector<std::string> kMarkers = {"<|channel>", "<think>"};
    return kMarkers;
}

/**
 * @brief Tokens to ban when thinking is off.
 *
 * A marker is banned only when the vocab encodes it as ONE special token
 * (control or user-defined: Qwen3.5's <think> is user-defined). A vocab
 * without that token would split the marker into ordinary text pieces, and
 * banning those would forbid normal output.
 *
 * @param tokenize Tokenizes text with special tokens parsed.
 * @param is_control Whether a token id is a special (control or
 *        user-defined) token.
 * @return Token ids to bias to -infinity (possibly empty).
 * @req REQ-INFER-006
 * @version 2.14.7
 */
inline std::vector<int32_t> thinking_off_ban(
    const std::function<std::vector<int32_t>(const std::string&)>& tokenize,
    const std::function<bool(int32_t)>& is_control) {
    std::vector<int32_t> out;
    for (const auto& marker : thinking_open_markers()) {
        const auto ids = tokenize(marker);
        if (ids.size() == 1 && is_control(ids[0])) { out.push_back(ids[0]); }
    }
    return out;
}

}  // namespace entropic
