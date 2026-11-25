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
 * @brief Serialize messages as [{"role","content"}, ...] for storage.
 * @param messages Messages.
 * @return JSON array string.
 * @utility
 * @version 2.14.7
 */
inline std::string messages_to_storage_json(
    const std::vector<Message>& messages) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : messages) {
        arr.push_back({{"role", m.role}, {"content", m.content}});
    }
    return arr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace entropic
