// SPDX-License-Identifier: Apache-2.0
/**
 * @file special_text_test.cpp
 * @brief gh#263 (v2.15.0): special-token text in messages, found and defanged.
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include "../../../src/inference/special_text.h"

#include <string>

namespace {
/// @brief A vocab's specials: Qwen's tool tags and a turn marker.
entropic::SpecialTexts specials() {
    return {{'<', {"<|im_start|>", "<tool_call>", "</tool_call>"}}};
}
}  // namespace

TEST_CASE("v2.15.0: defang_specials breaks typed special tokens only",
          "[special_text][gh263][2.15.0][REQ-INFER-009]") {
    const std::string zw = "\xE2\x80\x8B";
    CHECK(entropic::defang_specials("say <tool_call>x</tool_call> now", specials())
          == "say <" + zw + "tool_call>x<" + zw + "/tool_call> now");
    CHECK(entropic::defang_specials("a < b and <tool>", specials()) == "a < b and <tool>");
    CHECK(entropic::defang_specials("", specials()).empty());
    CHECK(entropic::defang_specials("<|im_start|>", specials()) == "<" + zw + "|im_start|>");
    // The defanged text no longer contains any special as a substring.
    const auto d = entropic::defang_specials("<tool_call><|im_start|>", specials());
    CHECK(entropic::next_special(d, 0, specials()) == std::string::npos);
}
