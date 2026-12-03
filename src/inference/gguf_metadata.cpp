// SPDX-License-Identifier: LGPL-3.0-or-later
/**
 * @file gguf_metadata.cpp
 * @brief Metadata-only GGUF reads for the residency estimator (v2.13.1).
 * @version 2.14.7
 */
#include "gguf_metadata.h"

#include "expert_offload.h"

#include <gguf.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <regex>
#include <string>
#include <vector>

namespace entropic {

namespace {

/**
 * @brief Read a u32 metadata key, or a fallback when it is absent.
 * @param ctx Open gguf context (metadata only).
 * @param key Fully qualified key name.
 * @param fallback Value to return when the key is missing.
 * @return The key's value, or fallback.
 * @utility
 * @version 2.13.1
 */
int u32_or(const gguf_context* ctx, const std::string& key, int fallback) {
    const int64_t id = gguf_find_key(ctx, key.c_str());
    if (id < 0) { return fallback; }
    return static_cast<int>(gguf_get_val_u32(ctx, id));
}

/**
 * @brief Zero-based block index a tensor belongs to, or -1 for none.
 *
 * Reads the `blk.<n>.` prefix llama.cpp gives every per-layer tensor.
 * Anything without it — token embeddings, the output head, final norms — is
 * resident no matter how many layers are offloaded, and is counted
 * separately so per-layer cost is not inflated by it.
 *
 * @param name Tensor name.
 * @return Block index, or -1 when the tensor belongs to no block.
 * @utility
 * @version 2.13.1
 */
int block_index_of(const std::string& name) {
    static const std::regex blk("^blk\\.([0-9]+)\\.");
    std::smatch m;
    if (!std::regex_search(name, m, blk)) { return -1; }
    return std::stoi(m[1].str());
}

/**
 * @brief Read a per-layer integer key: an array, or a scalar for every layer.
 * @param ctx Open gguf context (metadata only).
 * @param key Fully qualified key name.
 * @param n_layers Layer count, for expanding a scalar.
 * @return One value per layer; empty when absent or of an unexpected type.
 * @utility
 * @version 2.14.7
 */
std::vector<int> per_layer_ints(const gguf_context* ctx, const std::string& key,
                                int n_layers) {
    std::vector<int> out;
    const int64_t id = gguf_find_key(ctx, key.c_str());
    if (id < 0) { return out; }
    const auto type = gguf_get_kv_type(ctx, id);
    if (type == GGUF_TYPE_UINT32 || type == GGUF_TYPE_INT32) {
        out.assign(static_cast<size_t>(std::max(n_layers, 0)),
                   static_cast<int>(gguf_get_val_u32(ctx, id)));
    } else if (type == GGUF_TYPE_ARRAY
               && (gguf_get_arr_type(ctx, id) == GGUF_TYPE_UINT32
                   || gguf_get_arr_type(ctx, id) == GGUF_TYPE_INT32)) {
        const auto* data =
            static_cast<const int32_t*>(gguf_get_arr_data(ctx, id));
        out.assign(data, data + gguf_get_arr_n(ctx, id));
    }
    return out;
}

/**
 * @brief Read a per-layer bool array key (sliding_window_pattern).
 * @param ctx Open gguf context (metadata only).
 * @param key Fully qualified key name.
 * @return One value per layer; empty when absent or not a bool array.
 * @utility
 * @version 2.14.7
 */
std::vector<bool> per_layer_bools(const gguf_context* ctx,
                                  const std::string& key) {
    std::vector<bool> out;
    const int64_t id = gguf_find_key(ctx, key.c_str());
    if (id < 0 || gguf_get_kv_type(ctx, id) != GGUF_TYPE_ARRAY
        || gguf_get_arr_type(ctx, id) != GGUF_TYPE_BOOL) {
        return out;
    }
    const auto* data = static_cast<const int8_t*>(gguf_get_arr_data(ctx, id));
    for (size_t i = 0; gguf_get_arr_n(ctx, id) > i; ++i) {
        out.push_back(data[i] != 0);
    }
    return out;
}

/**
 * @brief The model's attention shape, for pricing KV (gh#235).
 *
 * A model with a sliding window but no per-layer pattern is priced as if
 * every layer were global: that over-counts, which is the safe direction.
 *
 * @param ctx Open gguf context (metadata only).
 * @param arch `general.architecture`.
 * @param n_layers `<arch>.block_count`.
 * @return Per-cell KV cost; `known == false` when the keys are missing.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
KvCellCost read_kv_cost(const gguf_context* ctx, const std::string& arch,
                        int n_layers) {
    KvLayerShape s;
    const std::string a = arch + ".attention.";
    s.head_count_kv = per_layer_ints(ctx, a + "head_count_kv", n_layers);
    s.key_length = u32_or(ctx, a + "key_length", 0);
    s.value_length = u32_or(ctx, a + "value_length", 0);
    s.key_length_swa = u32_or(ctx, a + "key_length_swa", 0);
    s.value_length_swa = u32_or(ctx, a + "value_length_swa", 0);
    s.swa = per_layer_bools(ctx, a + "sliding_window_pattern");
    s.swa_window = s.swa.empty() ? 0 : u32_or(ctx, a + "sliding_window", 0);
    return kv_cell_cost(s);
}

}  // namespace

/**
 * @brief Read a GGUF's shape from its metadata, without loading tensor data.
 * @param path Filesystem path to the `.gguf`.
 * @return The shape; `known == false` when unreadable or architecture-less.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
GgufShape read_gguf_shape(const std::string& path) {
    GgufShape shape;

    // no_alloc: map the header, the KV metadata and the tensor index; read
    // none of the tensor data. A 10 GB model costs the same as a 1 GB one.
    gguf_init_params params{};
    params.no_alloc = true;
    params.ctx = nullptr;

    gguf_context* ctx = gguf_init_from_file(path.c_str(), params);
    if (ctx == nullptr) {
        return shape;  // known stays false — caller must fall back.
    }

    const int64_t arch_id = gguf_find_key(ctx, "general.architecture");
    if (arch_id < 0) {
        gguf_free(ctx);
        return shape;  // No architecture means no way to name the other keys.
    }
    shape.architecture = gguf_get_val_str(ctx, arch_id);

    shape.block_count =
        u32_or(ctx, shape.architecture + ".block_count", 0);
    shape.expert_count =
        u32_or(ctx, shape.architecture + ".expert_count", 0);
    // gh#235 (v2.14.7): the attention shape, so KV is priced as allocated.
    shape.kv = read_kv_cost(ctx, shape.architecture, shape.block_count);

    // Sum the tensor index. Expert bytes are summed by MATCHING llama.cpp's
    // own expert pattern rather than by assuming experts are some fraction
    // of a layer — the difference between a measurement and a heuristic.
    const std::regex experts(kExpertTensorRegex);
    const int64_t n_tensors = gguf_get_n_tensors(ctx);
    for (int64_t i = 0; i < n_tensors; ++i) {
        const std::string name = gguf_get_tensor_name(ctx, i);
        const auto bytes = static_cast<uint64_t>(gguf_get_tensor_size(ctx, i));
        if (block_index_of(name) < 0) {
            shape.non_block_bytes += bytes;
            continue;
        }
        shape.block_bytes += bytes;
        if (std::regex_search(name, experts)) {
            shape.expert_bytes += bytes;
        }
    }

    gguf_free(ctx);

    // A file whose tensors carry no block prefix tells us nothing about
    // per-layer cost, so it is not a usable shape even though it parsed.
    shape.known = shape.block_count > 0 && shape.block_bytes > 0;
    return shape;
}

/**
 * @brief The metadata a GGUF identity is computed over (gh#146).
 * @param ctx Open gguf context (metadata only).
 * @return architecture, general.name, then each tensor's name:type:size.
 * @utility
 * @version 2.14.8
 */
static std::string gguf_canonical_metadata(const gguf_context* ctx) {
    std::string canon;
    for (const char* key : {"general.architecture", "general.name"}) {
        const int64_t id = gguf_find_key(ctx, key);
        const bool is_str = id >= 0 && gguf_get_kv_type(ctx, id) == GGUF_TYPE_STRING;
        canon += std::string(key) + "=" + (is_str ? gguf_get_val_str(ctx, id) : "")
               + "\n";
    }
    for (int64_t i = 0; gguf_get_n_tensors(ctx) > i; ++i) {
        canon += std::string(gguf_get_tensor_name(ctx, i)) + ":"
               + std::to_string(static_cast<int>(gguf_get_tensor_type(ctx, i)))
               + ":" + std::to_string(gguf_get_tensor_size(ctx, i)) + "\n";
    }
    return canon;
}

/**
 * @brief FNV-1a-64 of @p s as 16 hex digits (not a security hash).
 * @param s Input.
 * @return Lowercase hex.
 * @utility
 * @version 2.14.8
 */
static std::string fnv1a64_hex(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : s) { h = (h ^ c) * 0x100000001b3ULL; }
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(h));
    return hex;
}

/**
 * @brief A stable identity for a GGUF, from its metadata (gh#146).
 * @param path GGUF path.
 * @return "gguf:<16 hex digits>", or "" when the file cannot be read.
 * @req REQ-INFER-024
 * @version 2.14.8
 */
std::string gguf_identity_digest(const std::string& path) {
    gguf_init_params params{};
    params.no_alloc = true;
    params.ctx = nullptr;
    gguf_context* ctx = gguf_init_from_file(path.c_str(), params);
    if (ctx == nullptr) { return ""; }
    std::string canon = gguf_canonical_metadata(ctx);
    gguf_free(ctx);
    std::error_code ec;
    canon += "bytes=" + std::to_string(std::filesystem::file_size(path, ec)) + "\n";
    return "gguf:" + fnv1a64_hex(canon);
}

}  // namespace entropic
