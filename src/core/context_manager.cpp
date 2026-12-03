// SPDX-License-Identifier: Apache-2.0
/**
 * @file context_manager.cpp
 * @brief Context management implementation.
 * @version 1.8.4
 */

#include <entropic/core/context_manager.h>
#include <entropic/types/logging.h>

static auto logger = entropic::log::get("core.context_manager");

namespace entropic {

/**
 * @brief Construct a context manager.
 * @param compaction Compaction manager reference.
 * @param callbacks Engine callbacks reference.
 * @param hooks Engine-level hooks.
 * @utility
 * @version 1.8.4
 */
ContextManager::ContextManager(
    CompactionManager& compaction,
    EngineCallbacks& callbacks,
    ContextManagerHooks hooks)
    : compaction_(compaction),
      callbacks_(callbacks),
      hooks_(std::move(hooks)) {}

/**
 * @brief Refresh context limit from tier config.
 * @param ctx Loop context (unused, kept for interface consistency).
 * @param context_length New max tokens (0 = no change).
 * @utility
 * @version 1.8.4
 */
void ContextManager::refresh_context_limit(
    LoopContext& ctx,
    int context_length) {
    (void)ctx;
    if (context_length <= 0) {
        return;
    }
    if (context_length != compaction_.counter.max_tokens) {
        logger->debug("Updating context limit: {} -> {}",
                      compaction_.counter.max_tokens, context_length);
        compaction_.counter.max_tokens = context_length;
    }
}

/**
 * @brief Whether a tool result was already stubbed or superseded (gh#254).
 * @param content Message content.
 * @return true for a "[Previous:" or "[superseded:" stub.
 * @utility
 * @version 2.15.0
 */
static bool already_stubbed(const std::string& content) {
    return content.rfind("[Previous:", 0) == 0
        || content.rfind("[superseded:", 0) == 0;
}

/**
 * @brief The deterministic digest of a pruned file read (gh#254).
 *
 * Built by the engine, no model call: path, size, line count, the first
 * lines, and how to get the full text back.
 *
 * @param tool Tool name (how to re-read).
 * @param path The path read.
 * @param body The read's full text.
 * @return The digest text.
 * @utility
 * @version 2.15.0
 */
static std::string read_digest(const std::string& tool, const std::string& path,
                               const std::string& body) {
    constexpr int kFirstLines = 5;
    constexpr size_t kLineCap = 200;
    size_t lines = 0;
    std::string first;
    size_t start = 0;
    while (body.size() > start) {
        size_t nl = body.find('\n', start);
        const size_t end = nl == std::string::npos ? body.size() : nl;
        if (kFirstLines > static_cast<int>(lines)) {
            first += body.substr(start, std::min(end - start, kLineCap)) + "\n";
        }
        ++lines;
        start = end + 1;
    }
    return "[Previous: " + tool + " result — digest]\npath: " + path
         + "\nsize: " + std::to_string(body.size()) + " bytes, "
         + std::to_string(lines) + " lines\nfirst lines:\n" + first
         + "(re-read with " + tool + " for the full text)";
}

/**
 * @brief Stub one tool result, keeping the original in metadata (gh#254).
 *
 * A file read (metadata read_path) becomes a digest; anything else the
 * generic "[Previous: ...]" stub. The original stays in
 * metadata["original_content"] for the validator (Issue #5, v2.1.3), now
 * on both prune paths.
 *
 * @param msg Tool result message.
 * @return Characters the stub replaced.
 * @utility
 * @version 2.15.0
 */
static int stub_tool_result(Message& msg) {
    auto name_it = msg.metadata.find("tool_name");
    const std::string name = name_it != msg.metadata.end() ? name_it->second : "unknown";
    const int chars = static_cast<int>(msg.content.size());
    msg.metadata["original_content"] = msg.content;
    auto path = msg.metadata.find("read_path");
    msg.content = path != msg.metadata.end()
        ? read_digest(name, path->second, msg.content)
        : "[Previous: " + name + " result — " + std::to_string(chars) + " chars, pruned]";
    return chars;
}

/**
 * @brief Replace old tool results with stubs.
 * @param ctx Loop context.
 * @param keep_recent Number of recent results to keep.
 * @return (pruned_count, freed_chars).
 * @req REQ-COMPACT-002
 *
 * v2.15.0 (gh#254): stubs through stub_tool_result (digest for file
 * reads; original kept in metadata on this path too).
 * @version 2.15.0
 */
std::pair<int, int> ContextManager::prune_tool_results(
    LoopContext& ctx,
    int keep_recent) {
    std::vector<size_t> indices;
    for (size_t i = 0; i < ctx.messages.size(); ++i) {
        auto it = ctx.messages[i].metadata.find("tool_name");
        if (it != ctx.messages[i].metadata.end()) {
            indices.push_back(i);
        }
    }

    size_t cut = 0;
    if (keep_recent > 0
        && indices.size() > static_cast<size_t>(keep_recent)) {
        cut = indices.size() - static_cast<size_t>(keep_recent);
    } else {
        return {0, 0};
    }

    int pruned = 0;
    int freed = 0;
    for (size_t j = 0; j < cut; ++j) {
        auto& msg = ctx.messages[indices[j]];
        if (already_stubbed(msg.content)) {
            continue;
        }
        freed += stub_tool_result(msg);  // gh#254: one stub builder
        ++pruned;
    }

    if (pruned > 0) {
        compaction_.counter.clear_cache();
        logger->info("Pruned {} tool result(s), freed {} chars",
                     pruned, freed);
    }
    return {pruned, freed};
}

/**
 * @brief Auto-prune tool results older than TTL iterations.
 *
 * Issue #6 (v2.1.3): pre-2.1.3 this fired on every iteration regardless
 * of context fill. A 25-minute session against a 32K-token context
 * window observed 78 prune events even though peak fill was 29% —
 * dropping evidence that wasn't crowding anything out and forcing the
 * tier to re-issue duplicate tool calls for data it already had (16
 * `Duplicate tool call` warnings in the affected session). Now gated
 * on context fill: below ``warning_threshold_percent`` (the same
 * threshold ``inject_context_warning`` uses) prune is a no-op. At/above
 * the threshold, prune by TTL as before. Companion fix to issue #5
 * (validator runs against post-prune context) — fixing this issue
 * eliminates the bug class entirely whenever context has headroom.
 *
 * @param ctx Loop context.
 * @req REQ-COMPACT-002
 *
 * v2.15.0 (gh#254): stubs through stub_tool_result, so a pruned file
 * read becomes a deterministic digest; superseded stubs are skipped.
 * @version 2.15.0
 */
void ContextManager::prune_old_tool_results(LoopContext& ctx) {
    // Gate on context fill — below the warning threshold, pruning has
    // no benefit and only loses evidence the validator + dedup cache
    // depend on. Same threshold ``inject_context_warning`` uses so
    // operators see the warning at exactly the fill where pruning
    // starts engaging. Set ``warning_threshold_percent`` to 0 in
    // config to restore the pre-2.1.3 always-prune behaviour.
    float threshold = compaction_.config.warning_threshold_percent;
    float usage = compaction_.counter.usage_percent(ctx.messages);
    if (usage < threshold) {
        return;
    }

    int ttl = compaction_.config.tool_result_ttl;
    int current = ctx.metrics.iterations;
    int pruned = 0;

    for (auto& msg : ctx.messages) {
        auto tn = msg.metadata.find("tool_name");
        if (tn == msg.metadata.end()) {
            continue;
        }
        if (already_stubbed(msg.content)) {
            continue;
        }
        auto ai = msg.metadata.find("added_at_iteration");
        if (ai == msg.metadata.end()) {
            continue;
        }
        int added = 0;
        try { added = std::stoi(ai->second); }
        catch (...) { continue; }
        if (current - added < ttl) {
            continue;
        }
        // Issue #5 (v2.1.3, companion fix): preserve the original
        // content in metadata before stubbing. The model adapter still
        // sees the stub (which is the whole point of pruning — save
        // context for the agent's next inference), but the
        // constitutional validator's POST_GENERATE hook can read
        // original_content to verify citations against actual evidence
        // instead of the stub. Without this, a long delegation that
        // legitimately fills the context window has its file:line
        // citations false-flagged as hallucinations because the stub
        // is the only evidence the validator sees.
        (void)stub_tool_result(msg);  // gh#254: digest for file reads
        ++pruned;
    }

    if (pruned > 0) {
        compaction_.counter.clear_cache();
        logger->info("[AUTO-PRUNE] Pruned {} results (TTL={})", pruned, ttl);
    }
}

/**
 * @brief Inject context usage warning if over threshold.
 * @param ctx Loop context.
 * @req REQ-COMPACT-002
 * @version 1.8.4
 */
void ContextManager::inject_context_warning(LoopContext& ctx) {
    float threshold = compaction_.config.warning_threshold_percent;
    float usage = compaction_.counter.usage_percent(ctx.messages);
    if (usage < threshold) {
        return;
    }

    auto last = ctx.metadata.find("last_warning_iteration");
    std::string iter_str = std::to_string(ctx.metrics.iterations);
    if (last != ctx.metadata.end() && last->second == iter_str) {
        return;
    }

    int max_tok = compaction_.counter.max_tokens;
    int cur_tok = compaction_.counter.count_messages(ctx.messages);
    int pct = static_cast<int>(usage * 100.0f);

    Message warning;
    warning.role = "user";
    warning.content = "[CONTEXT WARNING] Context at "
        + std::to_string(pct) + "% capacity ("
        + std::to_string(cur_tok) + "/" + std::to_string(max_tok)
        + " tokens). Capture findings with entropic.todo if needed,"
          " then call entropic.prune_context.";
    ctx.messages.push_back(std::move(warning));
    ctx.metadata["last_warning_iteration"] = iter_str;
    logger->info("[WARNING] Context at {}% — warning injected", pct);
}

/**
 * @brief Check and perform compaction if needed.
 * @param ctx Loop context.
 * @param force Bypass threshold check.
 * @req REQ-COMPACT-001
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
void ContextManager::check_compaction(
    LoopContext& ctx,
    bool force) {
    int cur = compaction_.counter.count_messages(ctx.messages);
    int max = compaction_.counter.max_tokens;
    if (max > 0) {
        int pct = (cur * 100) / max;
        logger->info("Context: {}/{} tokens ({}%)", cur, max, pct);
    }

    if (fire_pre_compact_hook(ctx, force)) { return; }

    auto result = compaction_.check_and_compact(
        ctx.messages, force, ctx.conversation_id);

    if (result.compacted) {
        fire_post_compact_hooks(ctx, result.old_token_count,
                                result.new_token_count);
    }
}

/**
 * @brief Fire ON_PRE_COMPACT; report whether compaction was cancelled.
 * @param ctx Loop context.
 * @param force Whether this is a forced compaction.
 * @return true if a hook cancelled compaction.
 * @req REQ-COMPACT-001
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
bool ContextManager::fire_pre_compact_hook(LoopContext& ctx, bool force) {
    if (hook_iface_.fire_pre == nullptr) { return false; }
    int tok = compaction_.counter.count_messages(ctx.messages);
    std::string json = "{\"token_count\":"
        + std::to_string(tok) + ",\"force\":"
        + (force ? "true" : "false") + "}";
    char* mod = nullptr;
    int rc = hook_iface_.fire_pre(hook_iface_.registry,
        ENTROPIC_HOOK_ON_PRE_COMPACT, json.c_str(), &mod);
    free(mod);
    if (rc != 0) {
        logger->info("ON_PRE_COMPACT hook cancelled compaction");
        return true;
    }
    return false;
}

/**
 * @brief Fire post-compaction callbacks + ON_POST_COMPACT hook.
 * @param ctx Loop context.
 * @param old_count Token count before compaction.
 * @param new_count Token count after compaction.
 * @req REQ-COMPACT-001
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
void ContextManager::fire_post_compact_hooks(LoopContext& ctx, int old_count,
                                             int new_count) {
    logger->info("Compacted: {} -> {} tokens", old_count, new_count);
    if (callbacks_.on_compaction != nullptr) {
        std::string json = "{\"old\":" + std::to_string(old_count)
            + ",\"new\":" + std::to_string(new_count) + "}";
        callbacks_.on_compaction(json.c_str(), callbacks_.user_data);
    }

    // Hook: ON_POST_COMPACT (v1.9.1)
    if (hook_iface_.fire_post != nullptr) {
        std::string json = "{\"tokens_before\":" + std::to_string(old_count)
            + ",\"tokens_after\":" + std::to_string(new_count) + "}";
        char* out = nullptr;
        hook_iface_.fire_post(hook_iface_.registry,
            ENTROPIC_HOOK_ON_POST_COMPACT, json.c_str(), &out);
        free(out);
    }

    if (hooks_.after_compaction) {
        hooks_.after_compaction(ctx);
    }
}

} // namespace entropic
