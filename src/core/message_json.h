// SPDX-License-Identifier: Apache-2.0
/**
 * @file message_json.h
 * @brief Messages → the JSON array StorageInterface takes (gh#224).
 *
 * One serializer for every storage write (conversation saves and
 * compaction snapshots). The compaction one escaped only `"`, `\` and
 * newline, so a tab or carriage return made invalid JSON, which
 * save_messages rejects. nlohmann's dump with error_handler::replace also
 * keeps invalid UTF-8 from throwing type_error.316 (gh#3).
 *
 * @version 2.14.7
 */

#pragma once

#include <entropic/types/message.h>

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace entropic {

/**
 * @brief One message as its storage object (gh#232, v2.15.0).
 *
 * Keeps what a resume needs to tell a call from a result: an assistant's
 * calls go in "tool_calls" (the [{id,name,arguments}] array the prompt
 * renders), a result's tool name and call id in "tool_results". Both are
 * columns the messages table already had and nothing filled.
 *
 * @param m Message.
 * @return The storage object.
 * @utility
 * @version 2.15.0
 */
inline nlohmann::json message_to_storage(const Message& m) {
    nlohmann::json o = {{"role", m.role}, {"content", m.content}};
    auto calls = m.metadata.find(tool_meta::kCalls);
    if (calls != m.metadata.end()) {
        auto parsed = nlohmann::json::parse(calls->second, nullptr, false);
        if (parsed.is_array()) { o["tool_calls"] = std::move(parsed); }
    }
    auto name = m.metadata.find(tool_meta::kName);
    if (name != m.metadata.end()) {
        auto id = m.metadata.find(tool_meta::kCallId);
        o["tool_results"] = nlohmann::json::array({{
            {"tool_name", name->second},
            {"tool_call_id", id != m.metadata.end() ? id->second : ""}}});
    }
    return o;
}

/**
 * @brief A stored message back as a Message (gh#232, v2.15.0).
 *
 * The inverse of message_to_storage: restores the call / result metadata so
 * a resumed history renders as native tool turns again.
 *
 * @param o Storage object (as load_conversation returns it).
 * @return The message; role empty when o has none.
 * @utility
 * @version 2.15.0
 */
inline Message message_from_storage(const nlohmann::json& o) {
    Message m;
    m.role = o.value("role", "");
    m.content = o.value("content", "");
    auto calls = o.find("tool_calls");
    if (calls != o.end() && calls->is_array() && !calls->empty()) {
        m.metadata[tool_meta::kCalls] = calls->dump();
    }
    auto results = o.find("tool_results");
    if (results != o.end() && results->is_array() && !results->empty()
        && (*results)[0].is_object()) {
        const auto& r = (*results)[0];
        m.metadata[tool_meta::kName] = r.value("tool_name", "");
        m.metadata[tool_meta::kCallId] = r.value("tool_call_id", "");
    }
    return m;
}

/**
 * @brief Serialize messages for storage.
 *
 * v2.15.0 (gh#232): each message through message_to_storage, so calls and
 * results survive a save.
 *
 * @param messages Messages.
 * @return JSON array string.
 * @utility
 * @version 2.15.0
 */
inline std::string messages_to_storage_json(
    const std::vector<Message>& messages) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : messages) { arr.push_back(message_to_storage(m)); }
    return arr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace entropic
