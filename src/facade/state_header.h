// SPDX-License-Identifier: Apache-2.0
/**
 * @file state_header.h
 * @brief A header ahead of a saved KV state, checked before it is loaded
 *        (gh#146).
 *
 * entropic_state_load handed a file's bytes straight to
 * llama_state_seq_set_data. A blob from another model, another llama.cpp pin
 * (whose layout can change) or other cache types was refused as a bare
 * INTERNAL, or accepted and decoded into coherent-looking output from
 * another model's attention state. Saves now write:
 *
 *     "ENTROPIC-KV\n"  (12 bytes, magic)
 *     uint32 little-endian length of the JSON that follows
 *     {"format":1,"model":...,"llama_revision":...,
 *      "cache_type_k":...,"cache_type_v":...}
 *     the llama.cpp state bytes
 *
 * Loads refuse, with ENTROPIC_ERROR_STATE_INCOMPATIBLE naming the field, a
 * blob whose header is missing (written before v2.14.8) or disagrees.
 *
 * @version 2.14.8
 */

#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace entropic {

/// @brief What wrote a saved KV state.
struct StateIdentity {
    std::string model;           ///< gguf_identity_digest of the tier's model
    std::string llama_revision;  ///< Vendored llama.cpp revision
    std::string cache_type_k;    ///< KV key cache type
    std::string cache_type_v;    ///< KV value cache type
};

/// @brief The 12-byte magic at the start of every header.
inline constexpr char kStateMagic[] = "ENTROPIC-KV\n";
/// @brief Magic length, without its terminator.
inline constexpr size_t kStateMagicLen = sizeof(kStateMagic) - 1;
/// @brief Header format version.
inline constexpr int kStateFormat = 1;

/**
 * @brief The header bytes for @p id.
 * @param id What is writing the state.
 * @return Magic, length and JSON, ready to prefix the payload.
 * @req REQ-INFER-024
 * @version 2.14.8
 */
inline std::vector<uint8_t> state_header_bytes(const StateIdentity& id) {
    const std::string json = nlohmann::json{
        {"format", kStateFormat}, {"model", id.model},
        {"llama_revision", id.llama_revision},
        {"cache_type_k", id.cache_type_k}, {"cache_type_v", id.cache_type_v}}
        .dump();
    std::vector<uint8_t> out(kStateMagic, kStateMagic + kStateMagicLen);
    const auto n = static_cast<uint32_t>(json.size());
    for (int b = 0; 4 > b; ++b) {
        out.push_back(static_cast<uint8_t>((n >> (8 * b)) & 0xffu));
    }
    out.insert(out.end(), json.begin(), json.end());
    return out;
}

/**
 * @brief Parse the header at the start of @p buf.
 * @param buf The whole file.
 * @param[out] id What the header says wrote it.
 * @param[out] payload_at Offset of the llama.cpp state after the header.
 * @return "" on success; otherwise why it cannot be read.
 * @req REQ-INFER-024
 * @version 2.14.8
 */
inline std::string read_state_header(const std::vector<uint8_t>& buf,
                                     StateIdentity& id, size_t& payload_at) {
    const bool has_magic = buf.size() >= kStateMagicLen + 4
        && std::memcmp(buf.data(), kStateMagic, kStateMagicLen) == 0;
    if (!has_magic) {
        return "no entropic state header: the file was written before v2.14.8 "
               "or is not an entropic state file; save it again";
    }
    uint32_t n = 0;
    for (int b = 0; 4 > b; ++b) {
        n |= static_cast<uint32_t>(buf[kStateMagicLen + b]) << (8 * b);
    }
    const size_t start = kStateMagicLen + 4;
    auto j = (buf.size() >= start + n)
        ? nlohmann::json::parse(buf.begin() + static_cast<long>(start),
                                buf.begin() + static_cast<long>(start + n),
                                nullptr, false)
        : nlohmann::json();
    std::string err;
    if (!j.is_object() || j.value("format", 0) != kStateFormat) {
        err = "unreadable entropic state header (truncated, or another format)";
    } else {
        id.model = j.value("model", "");
        id.llama_revision = j.value("llama_revision", "");
        id.cache_type_k = j.value("cache_type_k", "");
        id.cache_type_v = j.value("cache_type_v", "");
        payload_at = start + n;
    }
    return err;
}

/**
 * @brief The first field where @p got differs from @p want, or "".
 * @param want The loading tier's identity.
 * @param got The identity in the file's header.
 * @return "" when they match; otherwise a message naming the field.
 * @req REQ-INFER-024
 * @version 2.14.8
 */
inline std::string state_identity_mismatch(const StateIdentity& want,
                                           const StateIdentity& got) {
    const std::pair<const char*, std::pair<std::string, std::string>> fields[] = {
        {"model", {want.model, got.model}},
        {"llama.cpp revision", {want.llama_revision, got.llama_revision}},
        {"cache_type_k", {want.cache_type_k, got.cache_type_k}},
        {"cache_type_v", {want.cache_type_v, got.cache_type_v}}};
    std::string err;
    for (const auto& [name, vals] : fields) {
        if (err.empty() && vals.first != vals.second) {
            err = std::string("saved state's ") + name + " is '" + vals.second
                + "' but this tier's is '" + vals.first + "'";
        }
    }
    return err;
}

}  // namespace entropic
