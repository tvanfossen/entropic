// SPDX-License-Identifier: Apache-2.0
/**
 * @file special_text.h
 * @brief Finding special-token text inside message text (gh#263, v2.15.0).
 *
 * Pure helpers shared by the text tokenizer (split around specials) and the
 * vision path (defang the render mtmd tokenizes). Keyed by first byte so a
 * scan only compares at plausible starts.
 *
 * @version 2.15.0
 */
#pragma once

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace entropic {

/// @brief First byte -> special-token texts starting with it, longest first.
using SpecialTexts = std::unordered_map<char, std::vector<std::string>>;

/**
 * @brief Where the next special-token text starts in text, from pos.
 * @param text Text.
 * @param pos Start offset.
 * @param specials Special texts by first byte.
 * @return Offset of the first match, or npos.
 * @utility
 * @version 2.15.0
 */
inline size_t next_special(const std::string& text, size_t pos, const SpecialTexts& specials) {
    size_t hit = std::string::npos;
    for (size_t i = pos; text.size() > i && hit == std::string::npos; ++i) {
        auto it = specials.find(text[i]);
        if (it == specials.end()) { continue; }
        for (const auto& sp : it->second) {
            if (text.compare(i, sp.size(), sp) == 0) { hit = i; break; }
        }
    }
    return hit;
}

/**
 * @brief Byte length of the UTF-8 code point starting with c.
 * @param c Lead byte.
 * @return 1-4.
 * @utility
 * @version 2.15.0
 */
inline size_t utf8_len(unsigned char c) {
    size_t n = 1;
    if ((c & 0xE0) == 0xC0) { n = 2; }
    else if ((c & 0xF0) == 0xE0) { n = 3; }
    else if ((c & 0xF8) == 0xF0) { n = 4; }
    return n;
}

/**
 * @brief Break every special-token text in message text with a zero-width space.
 *
 * For a tokenizer the caller cannot feed token ids to (mtmd, gh#263): a
 * U+200B after the first code point of each occurrence keeps it from
 * matching the token, while the model still reads the same characters.
 *
 * @param text Message text.
 * @param specials Special texts by first byte.
 * @return The text, defanged.
 * @utility
 * @version 2.15.0
 */
inline std::string defang_specials(const std::string& text, const SpecialTexts& specials) {
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (text.size() > pos) {
        const size_t hit = next_special(text, pos, specials);
        const size_t end = hit == std::string::npos ? text.size() : hit;
        out.append(text, pos, end - pos);
        if (hit == std::string::npos) { break; }
        const size_t cp = utf8_len(static_cast<unsigned char>(text[hit]));
        out.append(text, hit, cp);
        out += "\xE2\x80\x8B";  // U+200B ZERO WIDTH SPACE
        pos = hit + cp;
    }
    return out;
}

}  // namespace entropic
