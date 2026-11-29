// SPDX-License-Identifier: Apache-2.0
/**
 * @file thinking_guard_test.cpp
 * @brief enable_thinking: false bans the reasoning-open token (v2.14.7).
 * @version 2.14.7
 */

#include <catch2/catch_test_macros.hpp>

#include "thinking_guard.h"

#include <map>
#include <string>
#include <vector>

using entropic::thinking_off_ban;

namespace {

/// A fake vocab: one control token per listed marker, the rest split.
struct FakeVocab {
    std::map<std::string, int32_t> control;  ///< marker -> control id
    /**
     * @brief Tokenize: a listed marker is one control token, else 3 pieces.
     * @param s Text.
     * @return Ids.
     * @utility
     * @version 2.14.7
     */
    std::vector<int32_t> tokenize(const std::string& s) const {
        auto it = control.find(s);
        return it != control.end() ? std::vector<int32_t>{it->second}
                                   : std::vector<int32_t>{7, 8, 9};
    }
};

}  // namespace

SCENARIO("v2.14.7: thinking off bans the reasoning-open token, and only that",
         "[inference][thinking][2.14.7][REQ-INFER-006]") {
    WHEN("the vocab has gemma4's <|channel> as a control token") {
        FakeVocab v{{{"<|channel>", 100}}};
        const auto ban = thinking_off_ban(
            [&](const std::string& s) { return v.tokenize(s); },
            [](int32_t t) { return t >= 100; });
        CHECK(ban == std::vector<int32_t>{100});
    }
    WHEN("the vocab has Qwen's <think> as a control token") {
        FakeVocab v{{{"<think>", 200}}};
        const auto ban = thinking_off_ban(
            [&](const std::string& s) { return v.tokenize(s); },
            [](int32_t t) { return t >= 100; });
        CHECK(ban == std::vector<int32_t>{200});
    }
    WHEN("a marker is not a single control token") {
        FakeVocab v{{}};  // every marker splits into ordinary pieces
        const auto ban = thinking_off_ban(
            [&](const std::string& s) { return v.tokenize(s); },
            [](int32_t t) { return t >= 100; });
        CHECK(ban.empty());  // never ban ordinary text
    }
}
