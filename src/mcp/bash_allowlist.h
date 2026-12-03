// SPDX-License-Identifier: Apache-2.0
/**
 * @file bash_allowlist.h
 * @brief An identity's `bash_commands` list, checked at dispatch (gh#257).
 *
 * `bash_commands:` was parsed and never enforced, so a list such as
 * identity_qa's (pytest, make test, ...) restricted nothing. An entry
 * allows a command whose leading words equal the entry's words:
 * "python -m pytest" allows "python -m pytest -q tests/" and refuses
 * "python script.py". A leading-word match alone would let
 * "pytest; rm -rf ~" through, so under a list any shell control operator
 * (; & | ` $( > < or a newline) is refused outright.
 *
 * @version 2.14.8
 */

#pragma once

#include <sstream>
#include <string>
#include <vector>

namespace entropic {

/**
 * @brief Split on whitespace.
 * @param s Text.
 * @return The words.
 * @utility
 * @version 2.14.8
 */
inline std::vector<std::string> bash_words(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string w;
    while (in >> w) { out.push_back(w); }
    return out;
}

/**
 * @brief Whether @p words starts with every word of @p entry.
 * @param words The command's words.
 * @param entry The allowlist entry's words.
 * @return true on a leading-word match; an empty entry matches nothing.
 * @req REQ-MCP-028
 * @version 2.14.8
 */
inline bool bash_entry_matches(const std::vector<std::string>& words,
                               const std::vector<std::string>& entry) {
    bool match = !entry.empty() && entry.size() <= words.size();
    for (size_t i = 0; match && entry.size() > i; ++i) {
        match = words[i] == entry[i];
    }
    return match;
}

/**
 * @brief Why @p command is not allowed by @p allowed, or "" when it is.
 *
 * An empty list allows nothing. Callers pass no list at all for an
 * identity that declares none, which stays unrestricted.
 *
 * @param command The bash command.
 * @param allowed The effective `bash_commands` list.
 * @return "" when allowed; otherwise the reason, naming the command.
 * @req REQ-MCP-028
 * @version 2.14.8
 */
inline std::string bash_command_refusal(const std::string& command,
                                        const std::vector<std::string>& allowed) {
    std::string reason;
    if (command.find_first_of(";&|`<>\n") != std::string::npos
        || command.find("$(") != std::string::npos) {
        reason = "the command '" + command + "' contains a shell control "
                 "operator, which an identity with bash_commands may not use";
    } else {
        auto words = bash_words(command);
        bool ok = false;
        for (const auto& e : allowed) {
            ok = ok || bash_entry_matches(words, bash_words(e));
        }
        if (!ok) {
            std::string list;
            for (const auto& e : allowed) {
                list += (list.empty() ? "" : ", ") + e;
            }
            reason = "the command '" + command + "' is not in bash_commands ("
                   + (list.empty() ? std::string("empty: no commands") : list)
                   + ")";
        }
    }
    return reason;
}

}  // namespace entropic
