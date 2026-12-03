// SPDX-License-Identifier: Apache-2.0
/**
 * @file entropic.cpp
 * @brief librentropic facade — C API implementation.
 *
 * Owns the EntropicEngine handle struct and implements lifecycle
 * (create/configure/destroy), generation, and subsystem stubs.
 * Stubs are wired to real subsystems across Phases 0-5.
 *
 * @version 2.0.0
 */

#include "engine_handle.h"
#include "../inference/schema_grammar.h"  // gh#231
#include "completion_gate.h"
#include "gguf_metadata.h"   // gh#146: model identity for saved state
#include "state_header.h"    // gh#146
#include "dynamic_identity.h"
#include "final_text.h"  // gh#209/#212 (v2.14.5)

#include <functional>
#include <entropic/config/loader.h>
#include <entropic/config/validate.h>  // gh#154: configure-time grammar check
#include <entropic/mcp/servers/entropic_server.h>
#include <entropic/entropic.h>
#include <entropic/prompts/manager.h>
#include <entropic/types/logging.h>
#include "llama_cpp_backend.h"
#include <entropic/inference/interface_factory.h>
#include <entropic/inference/orchestrator.h>
#include <entropic/interfaces/i_inference_backend.h>
#include <entropic/types/messages_json.h>
#include "json_serializers.h"
#include "utf8_safe.h"
#include "../inference/tool_call_serialize.h"  // gh#98: shared typed serializer

#include <nlohmann/json.hpp>

#include <atomic>

#include <cstdlib>
#include <fstream>
#include <vector>
#include <cstring>
#include <filesystem>
#include <new>
#include <stdexcept>
#include <string>

static auto s_log = entropic::log::get("facade");

/**
 * @brief Run a C-API entry-point body inside an exception barrier.
 *
 * gh#74 (v2.3.13): every `extern "C"` function in this translation
 * unit MUST guarantee that no C++ exception escapes back into the
 * caller (per `docs/architecture-cpp.md`'s "exceptions do not cross
 * .so boundaries" rule). Wraps the body in try/catch and maps the
 * three exception families we've actually seen to documented error
 * codes:
 *
 *   - `std::filesystem::filesystem_error` → `ENTROPIC_ERROR_IO`
 *   - `nlohmann::json::exception`         → `ENTROPIC_ERROR_INVALID_CONFIG`
 *   - any other `std::exception`          → `ENTROPIC_ERROR_INTERNAL`
 *
 * The handle's `last_error` is populated with `what()` when handle is
 * non-null so consumers can read it via `entropic_last_error()`. Logs
 * at error level on every catch so the operator sees the exception
 * type alongside the C error code that surfaced.
 *
 * Rolled out incrementally — v2.3.13 covers the three configure
 * entry points that gh#74 reported as visibly leaking. Other extern-C
 * functions can wrap their bodies the same way as needed.
 *
 * @param handle Engine handle for `last_error` write (may be NULL).
 * @param fn Body returning the natural success / error code.
 * @return `fn()`'s return value on no exception; mapped error code
 *         otherwise.
 * @req REQ-ABI-002
 * @version 2.3.13
 */
template <typename Fn>
static entropic_error_t c_api_try(entropic_handle_t handle, Fn&& fn) {
    entropic_error_t rc = ENTROPIC_ERROR_INTERNAL;
    try {
        rc = fn();
    } catch (const std::filesystem::filesystem_error& e) {
        if (handle) { handle->last_error = e.what(); }
        s_log->error("c_api filesystem_error: {}", e.what());
        rc = ENTROPIC_ERROR_IO;
    } catch (const nlohmann::json::exception& e) {
        if (handle) { handle->last_error = e.what(); }
        s_log->error("c_api json::exception: {}", e.what());
        rc = ENTROPIC_ERROR_INVALID_CONFIG;
    } catch (const std::exception& e) {
        if (handle) { handle->last_error = e.what(); }
        s_log->error("c_api std::exception: {}", e.what());
        rc = ENTROPIC_ERROR_INTERNAL;
    }
    return rc;
}

/**
 * @brief Allocate a C string copy via the engine allocator.
 *
 * Uses entropic_alloc so the caller can free with entropic_free().
 * Returns NULL on allocation failure (OOM).
 *
 * @param src Source string (null-terminated).
 * @return Heap-allocated copy, or NULL on OOM.
 * @req REQ-API-008
 * @version 2.0.1
 */
static char* alloc_cstr(const char* src) {
    if (!src) { return nullptr; }
    size_t len = std::strlen(src) + 1;
    auto* dst = static_cast<char*>(entropic_alloc(len));
    if (dst) { std::memcpy(dst, src, len); }
    return dst;
}

/**
 * @brief Allocate a C string copy from std::string.
 * @param src Source string.
 * @return Heap-allocated copy, or NULL on OOM.
 * @req REQ-API-008
 * @version 2.0.1
 */
static char* alloc_cstr(const std::string& src) {
    return alloc_cstr(src.c_str());
}

/* setup_ggml_logging moved to ModelOrchestrator::initialize() — Step 7 */

// gh#58 follow-up (v2.2.6): per-handle last_error. Pre-v2.2.6 the
// public API in src/types/error.cpp ignored the handle parameter and
// returned a single thread-local buffer, so every handle->last_error
// assignment in the facade was unreadable from the consumer side.
// Thread-local cache here means the returned const char* stays valid
// until the *same* thread calls entropic_last_error again — matching
// the documented v1.8.0 contract.
static thread_local std::string s_last_error_cache;
static thread_local char s_pre_create_error[512] = "";

/**
 * @brief Read the per-handle last_error under api_mutex.
 *
 * Pre-v2.2.6 the public symbol lived in src/types/error.cpp and
 * ignored its handle parameter (v1.8.0 TODO never done). Moved here
 * because the private engine_handle struct is only visible in the
 * facade. Returns a thread-local cache copy so the pointer stays
 * valid until the same thread reads again — matches the v1.8.0
 * contract documented in include/entropic/types/error.h.
 *
 * @return Thread-local copy of this handle's last error message; the
 *        empty string when there is none. Never NULL, never freed by
 *        the caller.
 * @req REQ-API-007
 * @req REQ-API-003
 * @req REQ-ABI-001
 * @version 2.2.6
 */
extern "C" const char* entropic_last_error(entropic_handle_t handle) {
    if (!handle) { return s_pre_create_error; }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    s_last_error_cache = handle->last_error;
    return s_last_error_cache.c_str();
}

/**
 * @brief Check handle prerequisites for orchestrator APIs.
 * @param h Engine handle.
 * @return ENTROPIC_OK if valid, error code otherwise.
 * @req REQ-API-005
 * @version 2.0.0
 */
static entropic_error_t check_orchestrator(entropic_handle_t h) {
    if (!h) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!h->configured.load() || !h->orchestrator) {
        return ENTROPIC_ERROR_INVALID_STATE;
    }
    return ENTROPIC_OK;
}

/**
 * @brief Check handle prerequisites for MCP auth APIs.
 * @param h Engine handle.
 * @return ENTROPIC_OK if valid, error code otherwise.
 * @req REQ-API-005
 * @version 2.0.0
 */
static entropic_error_t check_mcp_auth(entropic_handle_t h) {
    if (!h) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!h->configured.load() || !h->mcp_auth) {
        return ENTROPIC_ERROR_INVALID_STATE;
    }
    return ENTROPIC_OK;
}

/**
 * @brief Check handle prerequisites for identity manager APIs.
 * @param h Engine handle.
 * @return ENTROPIC_OK if valid, error code otherwise.
 * @req REQ-API-005
 * @version 2.0.0
 */
static entropic_error_t check_identity(entropic_handle_t h) {
    if (!h) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!h->configured.load() || !h->identity_manager) {
        return ENTROPIC_ERROR_INVALID_STATE;
    }
    return ENTROPIC_OK;
}

/* find_tier_by_model_path moved to ModelsConfig::find_tier_by_path() — v2.0.1 */

/**
 * @brief Resolve a tier name to a resident backend, loading it if needed.
 *
 * gh#157 (v2.13.0): was `require_active_backend`, which threw
 * "model not active" whenever the tier's model was not already in VRAM.
 * That was survivable while the default tier always loaded at configure;
 * with `models.defer_load` it made the state and evaluation APIs
 * unreachable until some OTHER call happened to trigger a load. They now
 * take the same residency-gated path a generation does.
 *
 * The caller holds the handle's turn claim, so this cannot race a run.
 *
 * @param h Engine handle (must have orchestrator).
 * @param tier_name Tier name string.
 * @return Non-null backend pointer in ACTIVE state.
 * @throws std::runtime_error if the tier is unknown, or its model cannot
 *         be made resident (refused by the VRAM gate, or load failure).
 * @utility
 * @req REQ-INFER-019
 * @version 2.13.0
 */
static entropic::InferenceBackend* require_ready_backend(
    entropic_handle_t h, const char* tier_name)
{
    const std::string tier(tier_name);
    if (h->orchestrator->get_backend(tier) == nullptr) {
        throw std::runtime_error("no backend for tier: " + tier);
    }
    auto* backend = h->orchestrator->ensure_model(tier);
    if (backend == nullptr || !backend->is_active()) {
        throw std::runtime_error(
            "model could not be made resident for tier: " + tier);
    }
    return backend;
}

extern "C" {

/**
 * @brief Create a new engine instance.
 *
 * Allocates the engine handle struct and initializes Phase 0
 * members (hook_registry, api_mutex, last_error, state flags).
 * Subsystem pointers remain null until entropic_configure().
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-API-002
 * @req REQ-API-003
 * @req REQ-ABI-001
 * @version 2.0.2
 */
entropic_error_t entropic_create(entropic_handle_t* handle) {
    if (handle == nullptr) {
        return ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    entropic::log::init(spdlog::level::info);
    entropic_inference_log_silence();  // silent until configure enables

    auto* engine = new (std::nothrow) entropic_engine();
    if (engine == nullptr) {
        *handle = nullptr;
        return ENTROPIC_ERROR_OUT_OF_MEMORY;
    }

    // gh#59 (v2.3.1): assign a monotonic log id. Used by the
    // HandleAwareSink dispatcher to route session.log writes to the
    // right file when multiple handles coexist. 0 is reserved for
    // "no handle scope active."
    static std::atomic<int> s_log_id_counter{0};
    engine->log_id = ++s_log_id_counter;

    s_log->info("entropic_create() — v{} (log_id={})",
                CONFIG_ENTROPIC_VERSION_STRING, engine->log_id);

    *handle = engine;
    return ENTROPIC_OK;
}

/**
 * @brief Post-parse config setup: load bundled models, set configured.
 *
 * @param h Engine handle.
 * @return ENTROPIC_OK or error code.
 * @utility
 * @version 2.0.0
 */
/**
 * @brief Pre-load bundled models from default locations.
 *
 * Tries compile-time and source-tree data dirs before config
 * is parsed, so registry keys resolve during config loading.
 *
 * @param h Engine handle.
 * @utility
 * @version 2.0.1
 */
/* preload_bundled_models moved to BundledModels::auto_discover_and_load() — Step 6 */

/* InferenceInterface wiring moved to inference/interface_factory.cpp — Step 3 */

/* InferenceInterface C-wrappers + factory moved to inference/interface_factory.cpp — Step 3 */

/* facade_process_directives → engine->build_directive_hooks() — v2.0.2 */
/* facade_resolve_tier/tier_exists/handoff/param → engine->set_tier_info() — v2.0.2 */
/* wire_engine_interfaces → inline in configure_common — v2.0.2 */

// ── Tool prompt injection (v2.0.4) ─────────────────────────

/**
 * @brief Resolve the allowed_tools list for a tier.
 *
 * gh#211 (v2.14.4): tri-state. nullopt = the tier declares no allowlist
 * (unrestricted); an EMPTY list = it declared `allowed_tools: []`, which
 * means no tools. The two were collapsed into one empty vector, so the
 * bundled compactor, scribe and benchmark_judge were offered every tool.
 *
 * @param h Engine handle.
 * @param tier Tier name.
 * @return The declared list, or nullopt when none is declared.
 * @utility
 * @version 2.14.4
 */
static std::optional<std::vector<std::string>> resolve_allowed_tools(
    entropic_engine* h, const std::string& tier) {
    std::optional<std::vector<std::string>> out;
    auto cached = h->tier_allowed_tools.find(tier);
    if (cached != h->tier_allowed_tools.end()) {
        out = cached->second;  // primary: identity frontmatter (v2.0.4)
    } else if (h->identity_manager) {
        // Fallback: a dynamic identity's list (empty there = not declared).
        auto* cfg = h->identity_manager->get(tier);
        if (cfg && !cfg->allowed_tools.empty()) { out = cfg->allowed_tools; }
    }
    return out;
}

/**
 * @brief Filter tool definitions by a tier's allowlist.
 * @param all_tools Parsed JSON array of all tool definitions.
 * @param allowed Declared allowlist; nullopt = no filter (gh#211: an
 *        empty list now filters out everything, as declared).
 * @return JSON strings of matching tools.
 * @utility
 * @version 2.14.4
 */
static std::vector<std::string> filter_tools(
    const nlohmann::json& all_tools,
    const std::optional<std::vector<std::string>>& allowed) {
    std::vector<std::string> result;
    for (const auto& tool : all_tools) {
        std::string name = tool.value("name", "");
        bool pass = !allowed.has_value()
            || std::find(allowed->begin(), allowed->end(), name)
               != allowed->end();
        if (pass) { result.push_back(tool.dump()); }
    }
    return result;
}

/**
 * @brief Re-parse filtered tool defs into one JSON array string.
 * @param tool_jsons Per-tool JSON definition strings.
 * @return JSON array text; unparseable entries are dropped.
 * @utility
 * @version 2.13.0
 */
static std::string tool_defs_array(
    const std::vector<std::string>& tool_jsons) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& tj : tool_jsons) {
        auto obj = nlohmann::json::parse(tj, nullptr, false);
        if (!obj.is_discarded()) { arr.push_back(std::move(obj)); }
    }
    return arr.dump();
}

/**
 * @brief Build formatted tool prompt for a tier.
 *
 * gh#87 (v2.7.0): returns the per-tier-filtered tool defs as a structured
 * MCP JSON array (`[{name, description, inputSchema}, ...]`), NOT an
 * adapter-formatted prompt string. The defs flow into `params.tools` and
 * common_chat renders them in the model's native format — so no adapter
 * `format_tools` and no system-message string injection. The field's
 * contract ("tool definitions for tier") is unchanged; only the payload
 * shape evolved from formatted-prompt to structured-JSON.
 *
 * @param tier Tier name.
 * @param result Output: heap-allocated JSON-array string. Caller frees.
 * @param user_data Engine handle.
 * @return 0 on success, non-zero if no tools available.
 * @callback
 * @version 2.14.4
 */
static int facade_get_tool_prompt(const char* tier, char** result,
                                  void* user_data) {
    auto* h = static_cast<entropic_engine*>(user_data);
    *result = nullptr;
    // gh#166: the tools a turn sees belong to the SESSION's workspace. The
    // key arrives through `entropic::current_run_session()` because this
    // callback's signature lives in an interface header.
    auto* servers = (h != nullptr && h->server_manager)
        ? entropic::workspace_servers(h, entropic::current_run_session())
        : nullptr;
    if (servers == nullptr) { return 1; }
    auto all_tools = nlohmann::json::parse(servers->list_tools(),
                                           nullptr, false);
    auto tool_jsons = filter_tools(
        all_tools, resolve_allowed_tools(h, tier ? tier : ""));
    if (!all_tools.is_array() || all_tools.empty() || tool_jsons.empty()) {
        return 1;
    }
    *result = strdup(tool_defs_array(tool_jsons).c_str());
    return 0;
}


/**
 * @brief Wire engine interrupt propagation into MCP transports (P1-10).
 *
 * Extracted from configure_common to keep that function under the
 * 50-SLOC quality gate.  On first interrupt(), the lambda calls
 * ServerManager::interrupt_external_tools() which trips the cancel flag
 * in every StdioTransport so in-flight reads return within ~100ms.
 *
 * @param h Engine handle with engine and server_manager constructed.
 * @utility
 * @version 2.12.1
 */
static void wire_external_interrupt(entropic_handle_t h) {
    h->engine->set_external_interrupt(
        [](void* ud) {
            auto* sm = static_cast<entropic::ServerManager*>(ud);
            if (sm) { sm->interrupt_external_tools(); }
        }, h->server_manager.get());
    // gh#150: wire the release alongside the abort, never separately. A
    // handle that can interrupt its transports but not un-interrupt them
    // is the defect itself, so the two are registered together and any
    // future call site gets both or neither.
    h->engine->set_external_reset(
        [](void* ud) {
            auto* sm = static_cast<entropic::ServerManager*>(ud);
            if (sm) { sm->clear_external_tool_interrupts(); }
        }, h->server_manager.get());
}

/**
 * @brief Propagate any pre-configure stream observer to the new engine.
 *
 * Handles the edge case where a caller registers a stream observer
 * before entropic_configure() — the handle stores it on arrival, and
 * this helper re-binds it when the AgentEngine is constructed so
 * observers never miss tokens on a late-bound engine. (P0-1)
 *
 * @param h Engine handle with engine just constructed.
 * @req REQ-API-010
 * @version 2.0.6-rc16
 */
static void rewire_stream_observer(entropic_handle_t h) {
    if (h->stream_observer != nullptr && h->engine) {
        h->engine->set_stream_observer(
            h->stream_observer, h->stream_observer_data);
    }
}

/**
 * @brief Propagate any pre-configure queue observer to the new engine.
 *
 * Sibling of rewire_stream_observer for the mid-gen queue
 * consumption callback (gh#40, v2.1.10). Re-binds the handle-stored
 * observer when the AgentEngine is constructed so observers never
 * miss queue-consumption events on a late-bound engine.
 *
 * @param h Engine handle with engine just constructed.
 * @req REQ-API-010
 * @version 2.1.10
 */
static void rewire_queue_observer(entropic_handle_t h) {
    if (h->queue_observer != nullptr && h->engine) {
        h->engine->set_queue_observer(
            h->queue_observer, h->queue_observer_data);
    }
}

/**
 * @brief Propagate any pre-configure state observer to the new engine.
 *
 * gh#40 fallout (v2.1.10): pre-existing behavior wired the observer
 * via `engine->set_callbacks()`, which is wiped by run_streaming.
 * Re-bind through the persistent slot so pre-configure registrations
 * survive engine construction AND streaming runs.
 *
 * @param h Engine handle with engine just constructed.
 * @req REQ-API-010
 * @version 2.1.10
 */
static void rewire_state_observer(entropic_handle_t h) {
    if (h->state_observer != nullptr && h->engine) {
        h->engine->set_state_observer(
            h->state_observer, h->state_observer_data);
    }
}

/**
 * @brief Propagate pre-configure critique callbacks to a newly-
 *        constructed ConstitutionalValidator (gh#50, v2.1.12).
 *
 * Same pattern as rewire_state_observer: the handle owns the
 * authoritative slot; configure_common reconstructs the validator
 * each call, so the rewire helper re-applies the consumer's
 * registered callbacks after every (re)construction.
 *
 * @param h Engine handle with validator just constructed (or NULL).
 * @req REQ-API-010
 * @version 2.1.12
 */
static void rewire_critique_callbacks(entropic_handle_t h) {
    if ((h->critique_start_cb != nullptr || h->critique_end_cb != nullptr)
            && h->validator) {
        h->validator->set_critique_callbacks(
            h->critique_start_cb,
            h->critique_end_cb,
            h->critique_cb_data);
    }
}

/**
 * @brief Re-bind every pre-configure observer to the new engine.
 *
 * Aggregates the three rewire helpers so configure_common stays
 * under the SLOC ceiling. (gh#40 fallout, v2.1.10)
 *
 * @param h Engine handle with engine just constructed.
 * @req REQ-API-010
 * @version 2.1.12
 */
static void rewire_observers(entropic_handle_t h) {
    rewire_stream_observer(h);
    rewire_queue_observer(h);
    rewire_critique_callbacks(h);
    rewire_state_observer(h);
}

/**
 * @brief Warn when a tier-config grammar meets an identity that owes completion.
 *
 * v2.14.5. Across two sources this is allowed (gh#154 requires it to
 * configure), but every turn of the tier will be nudged and then fail with
 * ENTROPIC_ERROR_TURN_FAILED — the operator should hear that at configure.
 *
 * @param name Tier name.
 * @param tier Tier configuration.
 * @param fm The tier's identity frontmatter.
 * @utility
 * @version 2.14.5
 */
static void warn_grammar_completion(const std::string& name,
                                    const entropic::TierConfig& tier,
                                    const entropic::prompts::IdentityFrontmatter& fm) {
    if (tier.grammar.has_value() && fm.explicit_completion.value_or(false)) {
        s_log->warn("tier '{}': config grammar '{}' on an identity with "
                    "explicit_completion: true — a grammar-constrained tier "
                    "cannot make the completing tool call, so every turn "
                    "will fail (ENTROPIC_ERROR_TURN_FAILED); set "
                    "explicit_completion: false in the identity",
                    name, tier.grammar->string());
    }
}

/**
 * @brief A tier's parsed identity as a static IdentityConfig (gh#262).
 * @param name Tier (and identity) name.
 * @param parsed The tier's parsed identity file.
 * @param info The engine's tier info just built from it.
 * @return The identity config the identity API reports.
 * @utility
 * @version 2.15.0
 */
static entropic::IdentityConfig static_identity_config(
    const std::string& name, const entropic::prompts::ParsedIdentity& parsed,
    const entropic::ChildContextInfo& info) {
    const auto& fm = parsed.frontmatter;
    entropic::IdentityConfig cfg;
    cfg.name = name;
    cfg.system_prompt = parsed.body;
    cfg.focus = fm.focus;
    cfg.examples = fm.examples;
    cfg.grammar_id = fm.grammar.value_or("");
    cfg.auto_chain = fm.auto_chain.value_or("");
    cfg.allowed_tools = info.allowed_tools;
    cfg.bash_commands = fm.bash_commands.value_or(std::vector<std::string>{});
    if (fm.max_output_tokens) { cfg.max_output_tokens = *fm.max_output_tokens; }
    if (fm.temperature) { cfg.temperature = *fm.temperature; }
    if (fm.enable_thinking) { cfg.enable_thinking = *fm.enable_thinking; }
    cfg.interstitial = fm.interstitial;
    cfg.routable = fm.routable;
    cfg.explicit_completion = info.explicit_completion;
    cfg.phases = info.phases;
    cfg.max_iterations_override = fm.max_iterations;
    cfg.max_tool_calls_per_turn_override = fm.max_tool_calls_per_turn;
    cfg.origin = entropic::IdentityOrigin::STATIC;
    return cfg;
}

/**
 * @brief Register per-tier ChildContextInfo with the engine.
 *
 * Extracted from configure_common to keep that function under the
 * 50-SLOC quality gate. Iterates the configured tiers, resolves each
 * identity file, and registers the assembled context with the engine.
 *
 * @param h Engine handle (engine must be constructed).
 * @param data_dir Resolved data directory for identity files.
 * @param shared_prefix Prefix assembled from constitution + app context.
 * @utility
 *
 * v2.15.0 (gh#262): also registers each tier's identity as a static
 * identity, so the identity API lists the configured ones.
 * @version 2.15.0
 */
static void populate_tier_info(entropic_handle_t h,
                               const std::filesystem::path& data_dir,
                               const std::string& shared_prefix) {
    std::vector<entropic::IdentityConfig> statics;  // gh#262
    for (const auto& [name, tier] : h->config.models.tiers) {
        entropic::ChildContextInfo info;
        info.valid = true;
        auto parsed = entropic::prompts::resolve_tier_identity_full(
            tier, name, data_dir);
        info.system_prompt = shared_prefix + parsed.body;
        // v2.14.5: a grammar-bound tier no longer owes one by default.
        info.explicit_completion = entropic::prompts::derive_explicit_completion(
            tier, parsed.frontmatter);
        warn_grammar_completion(name, tier, parsed.frontmatter);
        // E6 (2.0.6-rc18): propagate per-identity caps from frontmatter
        // so AgentEngine::tri_get_tier_param surfaces them to the loop
        // and tool executor. -1 = "use global loop_config default".
        info.max_iterations_override =
            parsed.frontmatter.max_iterations;
        info.max_tool_calls_per_turn_override =
            parsed.frontmatter.max_tool_calls_per_turn;
        info.max_consecutive_empty_turns_override =
            parsed.frontmatter.max_consecutive_empty_turns;
        info.allowed_tools = resolve_allowed_tools(h, name)  // gh#121
            .value_or(std::vector<std::string>{});
        // gh#255 (v2.14.8): the identity's phases, applied per generation.
        if (parsed.frontmatter.phases) { info.phases = *parsed.frontmatter.phases; }
        info.bash_commands = parsed.frontmatter.bash_commands;  // gh#257
        h->engine->set_tier_info(name, info);
        statics.push_back(static_identity_config(name, parsed, info));
    }
    // gh#262 (v2.15.0): IdentityManager::load_static had no production
    // caller, so the configured identities never reached the manager and
    // entropic_list_identities / get_identity_config saw only dynamic ones.
    if (h->identity_manager) { h->identity_manager->load_static(statics); }
}

// ── configure_common ───────────────────────────────────────

/**
 * @brief Initialize persistence: storage + session logger.
 * @param h Engine handle with config.log_dir set.
 * @utility
 * @version 2.0.1
 */
/**
 * @brief StorageInterface bridge: create_delegation trampoline.
 *
 * Translates the engine's StorageInterface callback into a call against
 * `SqliteStorageBackend::create_delegation`. gh#32 (v2.1.6) closes a
 * pre-existing wiring gap: the engine declared the interface but the
 * facade never populated it, so per-delegation storage records were
 * silently dropped. This is the bridge that finally connects them.
 *
 * @callback
 * @version 2.1.6
 */
static bool si_create_delegation(
        const char* parent_id, const char* delegating_tier,
        const char* target_tier, const char* task, int max_turns,
        std::string& delegation_id, std::string& child_conversation_id,
        void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    if (sb == nullptr) { return false; }
    return sb->create_delegation(
        parent_id ? parent_id : "",
        delegating_tier ? delegating_tier : "",
        target_tier ? target_tier : "",
        task ? task : "",
        max_turns, delegation_id, child_conversation_id);
}

/**
 * @brief StorageInterface bridge: create_conversation trampoline.
 *
 * Forwards `AgentEngine::run`'s root-conversation creation to the
 * `SqliteStorageBackend`. Pre-v2.1.12 (gh#48) the interface had no
 * `create_conversation` callback, so the root conversation row was
 * never inserted and every subsequent delegation's FK to
 * `conversations(id)` failed silently against the empty parent id.
 *
 * @callback
 * @version 2.1.12
 */
static bool si_create_conversation(
        const char* title, std::string& conversation_id,
        void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    if (sb == nullptr) { return false; }
    conversation_id = sb->create_conversation(
        title ? title : "session", std::nullopt, std::nullopt);
    return !conversation_id.empty();
}

/**
 * @brief StorageInterface bridge: complete_delegation trampoline.
 * @callback
 * @version 2.1.6
 */
static bool si_complete_delegation(
        const char* delegation_id, const char* status,
        const char* summary, void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    if (sb == nullptr || delegation_id == nullptr) { return false; }
    std::optional<std::string> sum;
    if (summary != nullptr) { sum = summary; }
    return sb->complete_delegation(delegation_id,
                                   status ? status : "completed", sum);
}

/**
 * @brief StorageInterface bridge: save_conversation trampoline.
 * @callback
 * v2.15.0 (gh#224): replaces the conversation's messages.
 * @version 2.15.0
 */
static bool si_save_conversation(
        const char* conversation_id, const char* messages_json,
        void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    if (sb == nullptr || conversation_id == nullptr
        || messages_json == nullptr) {
        return false;
    }
    // gh#224 (v2.15.0): the engine saves a conversation whole after every
    // turn / delegation iteration, so this replaces (save_messages appends).
    return sb->replace_messages(conversation_id, messages_json);
}

/**
 * @brief StorageInterface bridge: save_snapshot trampoline.
 * @callback
 * @version 2.1.6
 */
static bool si_save_snapshot(
        const char* conversation_id, const char* messages_json,
        void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    if (sb == nullptr || conversation_id == nullptr
        || messages_json == nullptr) {
        return false;
    }
    return sb->save_snapshot(conversation_id, messages_json);
}

/**
 * @brief StorageInterface bridge: latest_delegation_for_target (gh#162).
 * @param target_tier Tier to search for.
 * @param[out] delegation_id Resolved id on success.
 * @param user_data SqliteStorageBackend pointer.
 * @return true when a completed delegation to that tier exists.
 * @callback
 * @req REQ-DELEG-006
 * @version 2.13.0
 */
static bool si_latest_delegation_for_target(
        const char* target_tier, std::string& delegation_id,
        void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    if (sb == nullptr || target_tier == nullptr) { return false; }
    return sb->latest_delegation_for_target(target_tier, delegation_id);
}

/**
 * @brief The resume payload: the child conversation plus its row's fields.
 * @param conv Loaded child conversation.
 * @param del Delegation row.
 * @param target Target tier.
 * @return Payload JSON text.
 * @utility
 * @version 2.15.0
 */
static std::string resume_payload(nlohmann::json conv, const nlohmann::json& del,
                                  const std::string& target) {
    conv["target_tier"] = target;
    conv["delegation_id"] = del.value("id", std::string{});
    conv["status"] = del.value("status", std::string{});  // gh#232
    return conv.dump();
}

/**
 * @brief StorageInterface bridge: load_delegation_with_messages.
 *
 * Resolves delegation id → child_conversation_id → conversation messages,
 * then returns the composed JSON with `target_tier` and `messages` at
 * the top level. Used by `entropic.resume_delegation` (gh#32, v2.1.6).
 *
 * @param delegation_id Delegation id to load.
 * @param[out] result_json Composed conversation JSON.
 * @param user_data SqliteStorageBackend pointer.
 * @return true when the delegation and its conversation were found.
 * @callback
 *
 * v2.15.0 (gh#232): also returns the row's status.
 * @version 2.15.0
 */
static bool si_load_delegation_with_messages(
        const char* delegation_id, std::string& result_json,
        void* user_data) {
    auto* sb = static_cast<entropic::SqliteStorageBackend*>(user_data);
    bool ok = sb != nullptr && delegation_id != nullptr;
    std::string del_json;
    nlohmann::json del, conv;
    std::string child_id, target, conv_json;
    if (ok) {
        ok = sb->get_delegation_by_id(delegation_id, del_json);
    }
    if (ok) {
        del = nlohmann::json::parse(del_json, nullptr, false);
        ok = del.is_object();
    }
    if (ok) {
        child_id = del.value("child_conversation_id", std::string{});
        target = del.value("target_tier", std::string{});
        ok = !child_id.empty() && !target.empty()
             && sb->load_conversation(child_id, conv_json);
    }
    if (ok) {
        conv = nlohmann::json::parse(conv_json, nullptr, false);
        ok = conv.is_object();
    }
    if (ok) { result_json = resume_payload(conv, del, target); }
    return ok;
}

/**
 * @brief Build a populated StorageInterface bound to `sb`.
 *
 * gh#32 (v2.1.6): pre-2.1.6 nothing called `AgentEngine::set_storage`
 * so the engine's StorageInterface fields were all nullptr and the
 * delegation/compaction storage paths were dead code. This builder
 * closes that gap.
 *
 * @param sb Storage backend (non-owning).
 * @return StorageInterface ready to pass to `AgentEngine::set_storage`.
 * @utility
 * @version 2.13.0
 */
static entropic::StorageInterface build_storage_iface(
        entropic::SqliteStorageBackend* sb) {
    entropic::StorageInterface si{};
    si.create_conversation = si_create_conversation;
    si.create_delegation = si_create_delegation;
    si.complete_delegation = si_complete_delegation;
    si.save_conversation = si_save_conversation;
    si.save_snapshot = si_save_snapshot;
    si.load_delegation_with_messages = si_load_delegation_with_messages;
    si.latest_delegation_for_target = si_latest_delegation_for_target;
    si.user_data = sb;
    return si;
}

/**
 * @brief Initialize persistence: storage + session logger + StorageInterface.
 * @utility
 * @version 2.1.6
 */
static void init_persistence(entropic_handle_t h) {
    if (h->config.log_dir.empty()) { return; }
    auto db_path = h->config.log_dir / "entropic.db";
    h->storage = std::make_unique<entropic::SqliteStorageBackend>(db_path);
    if (h->storage->initialize()) {
        s_log->info("storage: {}", db_path.string());
    } else {
        s_log->warn("storage init failed, continuing without persistence");
        h->storage.reset();
    }
    // gh#32 (v2.1.6): wire StorageInterface into the engine so the
    // create_delegation/save_conversation paths actually persist (they
    // were dead code pre-2.1.6 because nothing populated the iface).
    if (h->storage && h->engine) {
        h->engine->set_storage(build_storage_iface(h->storage.get()));
    }
    h->session_logger = std::make_unique<entropic::SessionLogger>(
        h->config.log_dir);
}

/**
 * @brief Collect valid delegation targets from handoff_rules.
 *
 * Only tiers that appear as TARGETS in handoff_rules are included.
 * Sources are excluded — a tier should not appear in its own
 * delegate enum (self-delegation creates a worktree cycle for no
 * purpose and confuses small models).
 *
 * When handoff_rules is empty, falls back to all configured tiers
 * except the default tier (preserves delegation for simple configs
 * that define multiple tiers without explicit routing).
 *
 * @param config Parsed engine config.
 * @return Deduplicated tier names for delegate/pipeline schemas.
 * @utility
 * @version 2.0.6
 */
static std::vector<std::string> collect_delegatable_tiers(
    const entropic::ParsedConfig& config) {
    std::unordered_set<std::string> targets;
    for (const auto& [source, dests] : config.routing.handoff_rules) {
        for (const auto& t : dests) { targets.insert(t); }
    }
    if (targets.empty()) {
        for (const auto& [name, tier] : config.models.tiers) {
            if (name != config.models.default_tier) {
                targets.insert(name);
            }
        }
    }
    return {targets.begin(), targets.end()};
}

/**
 * @brief Initialize MCP servers with resolved working directory.
 *
 * v2.13.0: also wires the default set's filesystem server to the handle's
 * outside-root path-approval slot.
 *
 * @param h Engine handle with config loaded.
 * @param data_dir Bundled data directory path.
 * @utility
 * @version 2.14.0
 */
static void init_mcp_servers(entropic_handle_t h,
                             const std::filesystem::path& data_dir) {
    auto root = h->config.mcp.working_dir.empty()
        ? std::filesystem::current_path()
        : std::filesystem::path(h->config.mcp.working_dir);
    h->server_manager = std::make_unique<entropic::ServerManager>(
        h->config.permissions, root);
    auto tier_names = collect_delegatable_tiers(h->config);
    // gh#162 (v2.13.0): tiers that refuse a contextless delegation, so the
    // delegate/pipeline tools can say no at the boundary.
    std::vector<std::string> require_context;
    for (const auto& [name, tier] : h->config.models.tiers) {
        if (tier.requires_context) { require_context.push_back(name); }
    }
    h->server_manager->init_builtins(
        h->config.mcp, tier_names, data_dir.string(), require_context);
    // v2.13.0: under `allow_outside_root: optional` the DEFAULT set asks
    // the host's path approver. Workspaces are built elsewhere and never
    // reach this line — they stay hard-confined (gh#166).
    entropic::wire_outside_root_approver(h);

    // gh#133 (v2.10.1): load dlopen plugins after the builtins so a plugin
    // colliding with a built-in server name is rejected rather than shadowing
    // it. Failures are already logged per-path with a typed code; startup
    // continues so the rest of the engine stays usable and the operator sees
    // the whole diagnosis at once.
    h->server_manager->load_plugins(h->config.mcp);

    // v2.14.0: the default set connects external servers too — declared ones
    // (mcp.external_servers, dead since v1.8.7: nothing called initialize()
    // here) and enabled .mcp.json ones, behind the same gate as a workspace.
    entropic::wire_external_server_policy(h, *h->server_manager, true);
    h->server_manager->initialize();
}

/**
 * @brief Build shared system prompt prefix (constitution + app_context).
 * @param h Engine handle with config loaded.
 * @param data_dir Bundled data directory.
 * @return Concatenated prefix string.
 * @utility
 * @version 2.13.0
 */
static std::string build_shared_prompt_prefix(
    entropic_handle_t h,
    const std::filesystem::path& data_dir) {
    std::string constitution, app_ctx;
    // gh#156: was two discarded error strings; the shared loader logs them.
    entropic::prompts::load_shared_prompt_sources(
        h->config, data_dir, constitution, app_ctx);
    std::string prefix;
    if (!constitution.empty()) { prefix += constitution + "\n\n"; }
    if (!app_ctx.empty()) { prefix += app_ctx + "\n\n"; }
    return prefix;
}

/**
 * @brief Cache per-tier frontmatter fields (allowed_tools, validation_rules, relay).
 * @param h Engine handle with config + engine constructed.
 * @param data_dir Bundled data directory.
 * @utility
 * @version 2.0.11
 */
/**
 * @brief Thread frontmatter sampler optionals into a tier config.
 *
 * gh#82/gh#85: each knob copies only when the frontmatter set it, so
 * the orchestrator's per-tier resolution can apply it as the tier
 * baseline. Extracted from apply_identity_frontmatter to keep that
 * function under the cognitive-complexity gate.
 *
 * @param tc Tier config (mutated).
 * @param fm Parsed identity frontmatter.
 * @req REQ-API-013
 *
 * v2.15.0 (gh#259): threads require_tool_call.
 * @version 2.15.0
 */
static void thread_frontmatter_sampler(
    entropic::TierConfig& tc,
    const entropic::prompts::IdentityFrontmatter& fm) {
    // gh#95 (v2.7.4): thread the identity `grammar:` key so the orchestrator's
    // resolve_grammar_key() finds it and constrains the tier's generation.
    // Without this the field is parsed but dropped here — registers OK, never
    // enforces (same class as the gh#82/85/94 sampler-threading gaps).
    if (fm.grammar.has_value()) {
        tc.grammar = std::filesystem::path(*fm.grammar);
    }
    if (fm.temperature.has_value()) { tc.temperature = *fm.temperature; }
    if (fm.max_output_tokens.has_value()) {
        tc.max_output_tokens = *fm.max_output_tokens;
    }
    if (fm.top_p.has_value()) { tc.top_p = *fm.top_p; }
    if (fm.top_k.has_value()) { tc.top_k = *fm.top_k; }
    if (fm.min_p.has_value()) { tc.min_p = *fm.min_p; }
    if (fm.presence_penalty.has_value()) {
        tc.presence_penalty = *fm.presence_penalty;
    }
    if (fm.frequency_penalty.has_value()) {
        tc.frequency_penalty = *fm.frequency_penalty;
    }
    // gh#86 (v2.5.4): repeat_penalty + enable_thinking.
    if (fm.repeat_penalty.has_value()) { tc.repeat_penalty = *fm.repeat_penalty; }
    if (fm.enable_thinking.has_value()) {
        tc.enable_thinking = *fm.enable_thinking;
    }
    // gh#259 (v2.15.0): parsed now, and threaded like the gh#86 fields.
    if (fm.require_tool_call.has_value()) {
        tc.require_tool_call = *fm.require_tool_call;
    }
}

/**
 * @brief Apply a parsed identity's frontmatter to the engine handle.
 * @param h Engine handle.
 * @param name Tier name.
 * @param fm Parsed frontmatter.
 * @req REQ-API-013
 * @version 2.7.3
 */
static void apply_identity_frontmatter(
    entropic_handle_t h,
    const std::string& name,
    const entropic::prompts::IdentityFrontmatter& fm) {
    if (fm.allowed_tools.has_value()) {
        h->tier_allowed_tools[name] = *fm.allowed_tools;
    }
    if (!fm.validation_rules.empty()) {
        h->tier_validation_rules[name] = fm.validation_rules;
    }
    if (fm.relay_single_delegate) {
        h->engine->set_relay_single_delegate(name);
    }
    // gh#94 (v2.7.3): per-tier frontmatter SAMPLERS are threaded earlier, in
    // thread_frontmatter_samplers() BEFORE init_orchestrator, so they land in
    // the orchestrator's by-value config snapshot. Threading them HERE (after
    // the snapshot) was the gh#94 ordering bug — the values reached h->config
    // but never the orchestrator's frozen copy, so tiers ran defaults.
}

/**
 * @brief Cache per-tier frontmatter fields from identity files.
 *
 * v2.14.8 (gh#257): also wires the executor's bash_commands resolver.
 *
 * @param h Engine handle with config + engine constructed.
 * @param data_dir Bundled data directory.
 * @req REQ-API-013
 * @version 2.14.8
 */
static void cache_tier_allowed_tools(
    entropic_handle_t h,
    const std::filesystem::path& data_dir) {
    for (const auto& [name, tier] : h->config.models.tiers) {
        std::filesystem::path id_path;
        if (tier.identity.has_value()) {
            id_path = tier.identity.value();
        } else if (!tier.identity_disabled) {
            id_path = data_dir / "prompts" / ("identity_" + name + ".md");
        }
        if (id_path.empty() || !std::filesystem::exists(id_path)) {
            continue;
        }
        entropic::prompts::ParsedIdentity id;
        if (entropic::prompts::load_identity(id_path, id).empty()) {
            apply_identity_frontmatter(h, name, id.frontmatter);
        }
    }
    // gh#83 (v2.5.2): hand the populated allowlist map to the executor
    // for dispatch-time enforcement. A pointer to the handle-owned map
    // keeps this order-independent vs wire_tool_executor.
    if (h->tool_executor) {
        h->tool_executor->set_tier_allowed_tools(&h->tier_allowed_tools);
        // gh#257 (v2.14.8): bash.execute is checked against bash_commands.
        h->tool_executor->set_bash_commands_resolver(
            [h](const std::string& tier, const std::string& phase) {
                return h->engine->resolve_bash_commands(tier, phase);
            });
    }
}

/**
 * @brief Thread per-tier frontmatter SAMPLERS into config pre-orchestrator.
 *
 * gh#94 (v2.7.3): the orchestrator snapshots `h->config` BY VALUE in
 * init_orchestrator() (`config_ = config`). The engine-bound frontmatter
 * wiring (cache_tier_allowed_tools → apply_identity_frontmatter) necessarily
 * runs LATER, after the engine exists. Threading sampler knobs there left them
 * in `h->config` but never in the orchestrator's frozen copy, so every tier
 * silently ran GenerationParams defaults regardless of frontmatter. This pass
 * threads ONLY the dependency-free sampler knobs into each tier BEFORE
 * init_orchestrator, so the snapshot carries them. The engine-dependent
 * wiring (allowed_tools, relay_single_delegate, tool_executor) stays in
 * wire_prompts_and_persistence.
 *
 * @param h Engine handle (config tiers mutated in place).
 * @param data_dir Bundled data directory (identity file resolution).
 * @req REQ-API-013
 * @version 2.7.3
 */
static void thread_frontmatter_samplers(
    entropic_handle_t h,
    const std::filesystem::path& data_dir) {
    for (auto& [name, tier] : h->config.models.tiers) {
        std::filesystem::path id_path;
        if (tier.identity.has_value()) {
            id_path = tier.identity.value();
        } else if (!tier.identity_disabled) {
            id_path = data_dir / "prompts" / ("identity_" + name + ".md");
        }
        if (id_path.empty() || !std::filesystem::exists(id_path)) {
            continue;
        }
        entropic::prompts::ParsedIdentity id;
        if (entropic::prompts::load_identity(id_path, id).empty()) {
            thread_frontmatter_sampler(tier, id.frontmatter);
        }
    }
}

/**
 * @brief Wire the ToolExecutor and attach it to the engine.
 * @param h Engine handle with engine + server_manager constructed.
 * @utility
 * @version 2.0.3
 */
/**
 * @brief C-safe accessor for ToolExecutor's history (P1-11).
 *
 * Extracted to satisfy the 3-return complexity gate.
 *
 * @param count Max entries to serialize.
 * @param ud ToolExecutor pointer.
 * @return malloc'd JSON string, or nullptr when empty/unset.
 * @utility
 * @version 2.0.6-rc16
 */
static char* tool_history_json_thunk(size_t count, void* ud) {
    auto* exec = static_cast<entropic::ToolExecutor*>(ud);
    if (exec == nullptr) { return nullptr; }
    auto s = exec->tool_history().to_json(count);
    if (s.empty() || s == "[]") { return nullptr; }
    auto* out = static_cast<char*>(std::malloc(s.size() + 1));
    if (out != nullptr) {
        std::memcpy(out, s.data(), s.size());
        out[s.size()] = '\0';
    }
    return out;
}

/**
 * @brief Wire the ToolExecutor and attach it to the engine.
 *
 * Constructs the ToolExecutor from existing subsystems, builds the
 * ToolExecutionInterface bridge (process_tool_calls + history_json
 * thunk), and registers it with the AgentEngine.
 *
 * @param h Engine handle with engine + server_manager constructed.
 * @req REQ-API-013
 * @req REQ-MCP-014
 * @version 2.13.0
 */
static void wire_tool_executor(entropic_handle_t h) {
    h->tool_executor = std::make_unique<entropic::ToolExecutor>(
        *h->server_manager,
        h->engine->loop_config(),
        h->engine->callbacks(),
        h->engine->build_directive_hooks());
    entropic::ToolExecutionInterface tei;
    tei.process_tool_calls = [](entropic::LoopContext& ctx,
        const std::vector<entropic::ToolCall>& calls,
        void* ud) -> std::vector<entropic::Message> {
        return static_cast<entropic::ToolExecutor*>(ud)
            ->process_tool_calls(ctx, calls);
    };
    tei.user_data = h->tool_executor.get();
    tei.history_json = tool_history_json_thunk;  // P1-11
    tei.free_fn = [](char* p) { std::free(p); };
    // gh#166 (v2.13.0): a bound session's tool calls run against its
    // workspace's own server instances, not the handle's default set.
    h->tool_executor->set_server_resolver(
        +[](const std::string& key, void* ud)
            -> entropic::ServerManager* {
            return entropic::workspace_servers(
                static_cast<entropic_handle_t>(ud), key);
        }, h);
    h->engine->set_tool_executor(tei);
}

/**
 * @brief Return the validator's last verdict as JSON for ON_COMPLETE.
 *
 * Shape: {ran, verdict, violations[], revisions_applied}. Verdict
 * is a string from {passed, revised, rejected_reverted_length,
 * rejected_max_revisions}. Returns malloc'd buffer; engine frees.
 * (E3, 2.0.6-rc17)
 *
 * @param ud entropic_engine handle.
 * @return JSON string or NULL if validator not configured.
 * @callback
 * @version 2.1.5
 */
static char* sp_get_validation(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    if (h == nullptr || h->validator == nullptr) { return nullptr; }
    auto r = h->validator->last_result();
    nlohmann::json v;
    v["ran"] = true;
    switch (r.verdict) {
    case entropic::ValidationVerdict::passed:
        v["verdict"] = "passed"; break;
    case entropic::ValidationVerdict::revised:
        v["verdict"] = "revised"; break;
    case entropic::ValidationVerdict::rejected_reverted_length:
        v["verdict"] = "rejected_reverted_length"; break;
    case entropic::ValidationVerdict::rejected_max_revisions:
        v["verdict"] = "rejected_max_revisions"; break;
    case entropic::ValidationVerdict::skipped:
        v["verdict"] = "skipped"; break;
    case entropic::ValidationVerdict::paused_pending_consumer:
        v["verdict"] = "paused_pending_consumer"; break;
    case entropic::ValidationVerdict::passed_consumer_override:
        v["verdict"] = "passed_consumer_override"; break;
    }
    v["revisions_applied"] = r.revision_count;
    // gh#30 (v2.1.5): structured fields the consumer needs to render
    // a "retry / override / re-prompt" UI without parsing free-form
    // reason strings.
    v["attempt_n"] = r.attempt_n;
    nlohmann::json violations = nlohmann::json::array();
    for (const auto& vi : r.final_critique.violations) {
        violations.push_back({
            {"rule", vi.rule},
            {"rule_id", vi.rule},        // alias for gh#30 schema
            {"rule_text", vi.rule},      // alias for gh#30 schema
            {"excerpt", vi.excerpt},
            {"quote", vi.excerpt},       // alias matching gh#30 "evidence.quote"
            {"explanation", vi.explanation},
            {"severity", "error"},       // gh#30: hard rejection only today
        });
    }
    v["violations"] = violations;
    return strdup(v.dump().c_str());
}

/**
 * @brief Wire hook dispatch and attach the constitutional validator.
 *
 * Bridges the handle's HookRegistry to the engine's HookInterface
 * (function-pointer indirection required by the .so boundary). If
 * constitutional validation is enabled and constitution text was
 * loaded, constructs and attaches the validator as a POST_GENERATE
 * hook.
 *
 * @param h Engine handle with engine constructed.
 * @param iface Inference interface (passed to validator for critique generation).
 * @param constitution_text Constitution text (may be empty).
 * @utility
 * @version 2.14.7
 */
static void wire_hooks_and_validator(
    entropic_handle_t h,
    entropic::InferenceInterface& iface,
    const std::string& constitution_text) {
    entropic::HookInterface hook_iface;
    hook_iface.registry = &h->hook_registry;
    hook_iface.fire_pre = [](void* reg, entropic_hook_point_t pt,
        const char* json, char** out) -> int {
        return static_cast<entropic::HookRegistry*>(reg)
            ->fire_pre(pt, json, out);
    };
    hook_iface.fire_post = [](void* reg, entropic_hook_point_t pt,
        const char* json, char** out) {
        static_cast<entropic::HookRegistry*>(reg)
            ->fire_post(pt, json, out);
    };
    hook_iface.fire_info = [](void* reg, entropic_hook_point_t pt,
        const char* json) {
        static_cast<entropic::HookRegistry*>(reg)->fire_info(pt, json);
    };
    h->engine->set_hooks(hook_iface);
    // E9 (2.0.6-rc19): forward the same hook dispatch to the tool
    // executor so PRE_TOOL_CALL / POST_TOOL_CALL actually fire.
    // Prior wiring only touched the engine; tool_executor_ held a
    // null HookInterface and silently skipped all tool hooks.
    if (h->tool_executor) {
        h->tool_executor->set_hooks(hook_iface);
    }
    // gh#226 (v2.14.7): the inference layer never got the dispatch, so
    // ON_MODEL_LOAD/UNLOAD, ON_ADAPTER_SWAP and ON_VRAM_PRESSURE never fired.
    if (h->orchestrator) {
        h->orchestrator->set_hooks(hook_iface);
    }

    if (h->config.constitutional_validation.enabled
        && !constitution_text.empty()) {
        h->validator = std::make_unique<entropic::ConstitutionalValidator>(
            h->config.constitutional_validation, constitution_text);
        h->validator->attach(&hook_iface, &iface);
        // gh#108 (v2.10.3): resolve reasoning delimiters PER TIER. One
        // validator serves every tier, but thinking format is a per-family
        // property — before this, the validator hardcoded `<think>` and so
        // handed the critique model raw `<|channel>` reasoning on a Gemma-4
        // tier, exactly the failure it exists to prevent. The facade is the
        // lowest layer that can see both, so it owns the lambda; core takes
        // plain strings and keeps no dependency on inference.
        h->validator->set_marker_resolver(
            [h](const std::string& tier)
                -> std::pair<std::string, std::string> {
                auto* adapter = (h->orchestrator != nullptr)
                    ? h->orchestrator->get_adapter(tier) : nullptr;
                if (adapter == nullptr) { return {"<think>", "</think>"}; }
                auto m = adapter->thinking_markers();
                return {m.open, m.close};
            });
        // E3 (2.0.6-rc17): expose validator verdict via ON_COMPLETE
        // hook context.
        h->engine->set_validation_provider(sp_get_validation, h);
        s_log->info("Constitutional validator attached (max_revisions={})",
                     h->config.constitutional_validation.max_revisions);
    }
}

// ── State provider callbacks ─────────────────────────────

/**
 * @brief State provider: get_config.
 * @callback
 * @version 2.0.6
 */
static char* sp_get_config(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    nlohmann::json j;
    j["default_tier"] = h->config.models.default_tier;
    j["log_level"] = h->config.log_level;
    j["log_dir"] = h->config.log_dir.string();
    j["ggml_logging"] = h->config.ggml_logging;
    return strdup(j.dump().c_str());
}

/**
 * @brief Build the assembled system prompt the engine would send for
 *        a given tier (constitution + app_context + identity body +
 *        tool defs). Returns "" on any failure.
 *
 * Demo ask #3 (v2.1.0). Static parts only — does NOT include the
 * per-turn iteration / validation reminders, since those are
 * runtime-dependent. Runtime augmentations live in
 * ResponseGenerator::inject_engine_state_reminder.
 *
 * @utility
 * @version 2.13.0
 */
static std::string build_assembled_prompt_for_tier(
    entropic_engine* h, const std::string& tier_name) {
    auto data_dir = entropic::config::resolve_data_dir(h->config);
    std::string constitution, app_ctx;
    // gh#156: was two discarded error strings; the shared loader logs them.
    entropic::prompts::load_shared_prompt_sources(
        h->config, data_dir, constitution, app_ctx);
    std::string identity_body;
    auto it = h->config.models.tiers.find(tier_name);
    if (it != h->config.models.tiers.end()) {
        identity_body = entropic::prompts::resolve_tier_identity(
            it->second, tier_name, data_dir);
    }
    std::string out;
    if (!constitution.empty()) { out += constitution + "\n\n"; }
    if (!app_ctx.empty()) { out += app_ctx + "\n\n"; }
    if (!identity_body.empty()) { out += identity_body; }

    // gh#87 (v2.7.0): tool defs are no longer string-injected into the
    // system prompt — they flow via params.tools and common_chat renders
    // them in the model's native format. So the assembled system-prompt
    // preview no longer includes a tool section.
    return out;
}

/**
 * @brief State provider: get_identities.
 *
 * Returns an array of objects per tier:
 *   [{"name":"lead","assembled_prompt":"…"}, ...]
 *
 * The assembled_prompt is the static system prompt the engine would
 * send for that tier (constitution + app_context + identity body +
 * tool defs), excluding per-turn runtime augmentations. Demo ask #3:
 * lets `entropic.inspect identity <tier>` return what the model
 * actually sees, without running inference. (v2.1.0)
 *
 * @callback
 * @version 2.1.0
 */
static char* sp_get_identities(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& [name, _] : h->config.models.tiers) {
        nlohmann::json entry;
        entry["name"] = name;
        entry["assembled_prompt"] =
            build_assembled_prompt_for_tier(h, name);
        arr.push_back(std::move(entry));
    }
    return strdup(arr.dump().c_str());
}

/**
 * @brief State provider: get_tools.
 * @callback
 * @version 2.0.6
 */
static char* sp_get_tools(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    if (!h->server_manager) { return strdup("[]"); }
    return strdup(h->server_manager->list_tools().c_str());
}

/**
 * @brief State provider: get_history — conversation context snapshot.
 * @callback
 *
 * Returns the current conversation as a JSON array of
 * {role, content_preview, token_count_est} objects, suitable for
 * context_inspect MCP tool and inspect --target history. (P2-16)
 *
 * Content previews are truncated at 200 bytes on a UTF-8 codepoint
 * boundary via `entropic::facade::utf8_safe_substr` — byte-indexed truncation would
 * slice multi-byte codepoints and cause `arr.dump()` below to throw
 * `nlohmann::json::type_error.316` (gh#56).
 *
 * @param max_entries Maximum messages to return (0 = all).
 * @param ud Engine handle.
 * @return JSON array string (caller frees via free()).
 * @version 2.2.3
 */
static char* sp_get_history(int max_entries, void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    if (!h || !h->engine) { return strdup("[]"); }
    const auto& msgs = h->engine->get_messages();
    nlohmann::json arr = nlohmann::json::array();
    int start = 0;
    if (max_entries > 0
        && static_cast<int>(msgs.size()) > max_entries) {
        start = static_cast<int>(msgs.size()) - max_entries;
    }
    for (int i = start; i < static_cast<int>(msgs.size()); ++i) {
        const auto& m = msgs[static_cast<size_t>(i)];
        std::string preview = m.content.size() > 200
            ? entropic::facade::utf8_safe_substr(m.content, 200) + "..."
            : m.content;
        arr.push_back({
            {"role",             m.role},
            {"content_preview",  preview},
            {"token_count_est",  m.content.size() / 4u}
        });
    }
    return strdup(arr.dump().c_str());
}

/**
 * @brief State provider: get_residency — VRAM residency snapshot.
 * @callback
 *
 * Backs the engine's introspection surface for "what models are
 * loaded right now". Mirrors the C ABI `entropic_residency_snapshot`
 * JSON schema. Returns an empty residency object when the
 * orchestrator is not yet constructed (pre-configure). (gh#57)
 *
 * @param ud Engine handle.
 * @return JSON object string (caller frees via free()).
 * @version 2.2.4
 */
static char* sp_get_residency(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    if (!h || !h->orchestrator) {
        return strdup("{\"vram_total_bytes\":0,\"vram_budget_bytes\":0,"
                      "\"vram_headroom_bytes\":0,\"backend\":\"unknown\","
                      "\"residency\":[]}");
    }
    return strdup(h->orchestrator->residency_snapshot_json().c_str());
}

/**
 * @brief State provider: get_state (runtime environment).
 * @callback
 * @version 2.0.6
 */
static char* sp_get_state(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    nlohmann::json j;
    j["engine_state"] = h->configured.load() ? "configured" : "init";
    j["default_tier"] = h->config.models.default_tier;

    nlohmann::json tiers = nlohmann::json::array();
    for (const auto& [name, _] : h->config.models.tiers) {
        tiers.push_back(name);
    }
    j["active_tiers"] = tiers;

    if (h->server_manager) {
        j["working_dir"] = h->server_manager->project_dir().string();
        j["registered_servers"] = h->server_manager->server_names();
    }
    j["data_dir"] = entropic::config::resolve_data_dir(
        h->config).string();
    j["log_dir"] = h->config.log_dir.string();
    return strdup(j.dump().c_str());
}

/**
 * @brief One TTFT aggregate as JSON (gh#261).
 * @param t Aggregate.
 * @return {count, first_ms, mean_ms, max_ms}.
 * @utility
 * @version 2.15.0
 */
static nlohmann::json ttft_stats_json(const entropic::TtftStats& t) {
    return {{"count", t.count}, {"first_ms", t.first_ms},
            {"mean_ms", t.mean_ms()}, {"max_ms", t.max_ms}};
}

/**
 * @brief TTFT aggregates for entropic_metrics_json (gh#261, v2.15.0).
 * @param h Engine handle.
 * @return {runs: {session: stats}, per_tier: {tier: stats}}.
 * @utility
 * @version 2.15.0
 */
static nlohmann::json ttft_json(entropic_engine* h) {
    nlohmann::json j = {{"runs", nlohmann::json::object()},
                        {"per_tier", nlohmann::json::object()}};
    if (h != nullptr && h->orchestrator) {
        for (const auto& [k, t] : h->orchestrator->run_ttft()) { j["runs"][k] = ttft_stats_json(t); }
        for (const auto& [k, t] : h->orchestrator->tier_ttft()) { j["per_tier"][k] = ttft_stats_json(t); }
    }
    return j;
}

/**
 * @brief Serialize the orchestrator's per-generation records (gh#154).
 *
 * One object per generation, oldest first. Until v2.13.0 NO
 * `GenerationResult` field reached any consumer: `prefill_tokens` was
 * serialized nowhere, `tok/s` and the speculative draft/accept counts
 * went to the log and died there, and whether a grammar constrained the
 * decode was observable only as a MISSING log line. Three days of
 * measurements were published against that and withdrawn.
 *
 * @param h Engine handle (orchestrator may be null before configure).
 * @return JSON array; `[]` when nothing has generated yet.
 * @utility
 *
 * v2.15.0 (gh#261): each record carries ttft_ms, tier and session.
 * @version 2.15.0
 */
static nlohmann::json generations_json(entropic_engine* h) {
    nlohmann::json arr = nlohmann::json::array();
    if (h == nullptr || !h->orchestrator) { return arr; }
    for (const auto& rec : h->orchestrator->generation_records()) {
        arr.push_back({
            {"ttft_ms",          rec.ttft_ms},       // gh#261
            {"tier",             rec.tier},          // gh#261
            {"session",          rec.session_key},   // gh#261
            {"finish_reason",    rec.finish_reason},
            {"token_count",      rec.token_count},
            {"prefill_tokens",   rec.prefill_tokens},
            {"throughput_tok_s", rec.throughput_tok_s},
            {"n_drafted",        rec.n_drafted},
            {"n_accepted",       rec.n_accepted},
            {"grammar", {
                {"source",          rec.grammar.source},
                {"key",             rec.grammar.key},
                {"resolved",        rec.grammar.resolved},
                {"conflict_winner", rec.grammar.conflict_winner},
            }},
        });
    }
    return arr;
}

/**
 * @brief State provider: get_metrics.
 *
 * Returns LoopMetrics from the most recent run plus a per-tier
 * accumulator as JSON. Flat fields: iterations, tool_calls,
 * tokens_used, errors, duration_ms (all zero before any run).
 * The `per_tier` object maps tier name → metrics since engine start.
 * (P2-15 + follow-up)
 *
 * gh#154 (v2.13.0): `generations` carries one record per generation —
 * the only route by which a GenerationResult field has ever crossed the
 * C ABI. Always present, even before a run, so a consumer never has to
 * guess whether the key appears.
 *
 * @callback
 *
 * v2.15.0 (gh#261): `ttft` holds the per-run and per-tier aggregates.
 * @version 2.15.0
 */
static char* sp_get_metrics(void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    if (!h || !h->engine) { return strdup("{}"); }
    auto m = h->engine->last_loop_metrics();
    nlohmann::json j;
    j["generations"] = generations_json(h);
    j["ttft"] = ttft_json(h);  // gh#261 (v2.15.0)
    j["iterations"]  = m.iterations;
    j["tool_calls"]  = m.tool_calls;
    j["tokens_used"] = m.tokens_used;
    j["errors"]      = m.errors;
    j["duration_ms"] = m.duration_ms();
    // Per-tier breakdown (P2-15 follow-up, 2.0.6-rc16.2)
    nlohmann::json per_tier = nlohmann::json::object();
    for (auto& [tier, tm] : h->engine->per_tier_metrics()) {
        per_tier[tier] = {
            {"iterations",  tm.iterations},
            {"tool_calls",  tm.tool_calls},
            {"tokens_used", tm.tokens_used},
            {"errors",      tm.errors},
            {"duration_ms", tm.duration_ms()},
        };
    }
    j["per_tier"] = per_tier;
    return strdup(j.dump().c_str());
}

/**
 * @brief State provider: get_docs.
 * @callback
 * @version 2.0.6
 */
static char* sp_get_docs(const char* section, void* ud) {
    (void)section;
    (void)ud;
    return strdup("");
}

/**
 * @brief State provider: search_delegations (gh#32, v2.1.6).
 * @callback
 *
 * Substring-search past delegation result summaries via the SQLite
 * storage backend. v2.14.0 (gh#203): returns the shape i_mcp_server.h
 * declares — `{delegation_id, target_tier, summary, completed_at}` per
 * record — instead of storage's raw rows (`id`, `result_summary`, ...).
 *
 * @param query Substring to match.
 * @param max_results Maximum records.
 * @param ud Engine handle.
 * @return JSON array (caller frees), or NULL when no storage is configured.
 * @version 2.14.0
 */
static char* sp_search_delegations(
        const char* query, int max_results, void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    std::string out;
    if (h == nullptr || !h->storage || query == nullptr
        || !h->storage->search_delegations(query, max_results, out)) {
        return nullptr;
    }
    auto rows = nlohmann::json::parse(out, nullptr, false);
    nlohmann::json records = nlohmann::json::array();
    for (const auto& r : rows.is_array() ? rows : nlohmann::json::array()) {
        nlohmann::json rec;
        rec["delegation_id"] = r.value("id", "");
        rec["target_tier"] = r.value("target_tier", "");
        rec["summary"] = r.value("result_summary", "");
        rec["completed_at"] = r.value("completed_at", "");
        records.push_back(std::move(rec));
    }
    return strdup(records.dump().c_str());
}

/**
 * @brief State provider: load_delegation_conversation (gh#32, v2.1.6).
 *
 * Delegates to the engine-facing StorageInterface bridge so both
 * surfaces stay in lockstep.
 *
 * @callback
 * @version 2.1.6
 */
static char* sp_load_delegation_conversation(
        const char* delegation_id, void* ud) {
    auto* h = static_cast<entropic_engine*>(ud);
    if (h == nullptr || !h->storage || delegation_id == nullptr) {
        return nullptr;
    }
    std::string out;
    if (!si_load_delegation_with_messages(
            delegation_id, out, h->storage.get())) {
        return nullptr;
    }
    return strdup(out.c_str());
}

/**
 * @brief Wire state provider to the EntropicServer.
 *
 * v2.2.4 (gh#57): registers the additional `get_residency` callback so
 * the engine's introspection surface reflects the current VRAM
 * residency set alongside config/identities/tools/history/metrics.
 *
 * @param h Engine handle with all subsystems constructed.
 * @utility
 * @version 2.2.4
 */
static void wire_state_provider(entropic_handle_t h) {
    if (!h->server_manager) { return; }
    auto* es = dynamic_cast<entropic::EntropicServer*>(
        h->server_manager->get_server("entropic"));
    if (es == nullptr) { return; }

    entropic_state_provider_t sp{};
    sp.get_config = sp_get_config;
    sp.get_identities = sp_get_identities;
    sp.get_tools = sp_get_tools;
    sp.get_history = sp_get_history;
    sp.get_state = sp_get_state;
    sp.get_metrics = sp_get_metrics;
    sp.get_docs = sp_get_docs;
    // gh#32 (v2.1.6): storage-backed delegation recall + resume.
    sp.search_delegations = sp_search_delegations;
    sp.load_delegation_conversation = sp_load_delegation_conversation;
    // gh#57 (v2.2.4): VRAM residency-set snapshot.
    sp.get_residency = sp_get_residency;
    sp.user_data = h;
    es->set_state_provider(sp);
    s_log->info("State provider wired to entropic server");
}

/**
 * @brief Pass per-identity validation rules to the validator.
 * @param h Engine handle with validator + tier_validation_rules populated.
 * @utility
 * @version 2.0.6
 */
static void wire_tier_validation_rules(entropic_handle_t h) {
    if (!h->validator) { return; }
    for (const auto& [name, rules] : h->tier_validation_rules) {
        h->validator->set_tier_rules(name, rules);
    }
}

// ── gh#160: delegation isolation wiring ────────────────────

/**
 * @brief Root a session's MCP tools resolve against (gh#160).
 *
 * An unbound session uses the handle's ServerManager root —
 * `mcp.working_dir` else the process cwd — which is the value gh#160 says
 * the sandbox should have been using all along instead of the engine's
 * own `repo_dir`. gh#166 re-points THIS one function at the session's
 * named workspace; nothing else in the delegation path moved.
 *
 * @param session_key Caller-scoped session key.
 * @param ud Engine handle.
 * @return The session's tool root.
 * @req REQ-DELEG-005
 * @callback
 * @version 2.13.0
 */
static std::filesystem::path facade_session_root(
    const std::string& session_key, void* ud) {
    auto* h = static_cast<entropic_handle_t>(ud);
    auto* servers = entropic::workspace_servers(h, session_key);
    if (servers == nullptr) { return {}; }
    return servers->project_dir();
}

/**
 * @brief External tools a sandboxed child could write through (gh#160).
 * @param session_key Session the delegation runs under (gh#166 routes on it).
 * @param allowed Child's tool allow-list (empty = everything).
 * @param ud Engine handle.
 * @return Fully-qualified names lacking `readOnlyHint: true`.
 * @callback
 * @version 2.13.0
 */
static std::vector<std::string> facade_unsafe_external_tools(
    const std::string& session_key,
    const std::vector<std::string>& allowed, void* ud) {
    auto* h = static_cast<entropic_handle_t>(ud);
    auto* servers = entropic::workspace_servers(h, session_key);
    if (servers == nullptr) { return {}; }
    // gh#166: a workspace's external servers connect when the workspace is
    // created, so their annotations are already cached by the time a
    // delegation is admitted — no lazy spawn is needed at the gate.
    return servers->external_tools_without_readonly_hint(allowed);
}

/**
 * @brief Install the gh#160 session-root + dir-swap seams on the engine.
 * @param h Engine handle with engine + server_manager constructed.
 * @utility
 * @version 2.14.8
 */
static void wire_session_roots(entropic_handle_t h) {
    entropic::SessionRootInterface iface;
    iface.resolve_root = facade_session_root;
    iface.unsafe_external_tools = facade_unsafe_external_tools;
    iface.user_data = h;
    h->engine->set_session_root_interface(iface);
    h->engine->set_dir_swap(entropic::swap_session_tool_dir, h);
    // gh#177 (v2.14.8): a finished child's own todo list is released.
    entropic::TodoCallbacks todo;
    todo.release_scope = [](const std::string& scope, void* ud) {
        entropic::release_session_tool_state(static_cast<entropic_handle_t>(ud),
                                             scope);
    };
    todo.user_data = h;
    h->engine->set_todo_callbacks(todo);
}

/**
 * @brief Build LoopConfig from parsed config.
 * @param h Engine handle with config populated.
 * @return Populated LoopConfig.
 * @utility
 * @version 2.13.0
 */
static entropic::LoopConfig build_loop_config(entropic_handle_t h) {
    entropic::LoopConfig lc;
    // gh#110 (v2.9.6): was hardcoded true, making the agent loop always
    // stream and therefore permanently out of MTP's envelope (MTP
    // rejects a bound on_token callback — see mtp_envelope.h).
    lc.stream_output = h->config.generation.stream_output;
    lc.speculative_enabled = h->config.inference.speculative.enabled;
    // gh#160 (v2.13.0): opt-in delegation sandboxing. OFF means no
    // snapshot is taken at all — the wasted copy the issue reported
    // disappears with the feature it was never serving.
    lc.delegation_isolation =
        h->config.delegation.isolation
        == entropic::DelegationIsolation::sandbox;
    lc.auto_approve_tools = h->config.permissions.auto_approve;
    auto it = h->config.models.tiers.find(h->config.models.default_tier);
    if (it != h->config.models.tiers.end()) {
        lc.context_length = it->second.context_length;
    }
    // gh#80 (v2.5.0): map the generation.budget_mode string to the
    // BudgetMode enum. Unknown values resolve to off with a warning.
    const std::string& bm = h->config.generation.budget_mode;
    if (bm == "tokens") {
        lc.budget_mode = entropic::BudgetMode::tokens;
    } else if (bm == "wall_clock") {
        lc.budget_mode = entropic::BudgetMode::wall_clock;
    } else {
        if (bm != "off") {
            s_log->warn("Unknown generation.budget_mode '{}' — "
                        "treating as 'off'", bm);
        }
        lc.budget_mode = entropic::BudgetMode::off;
    }
    lc.budget_limit = h->config.generation.budget_limit;
    // A non-positive limit can't gate anything — disable to avoid a
    // pathological "exhausted at zero" loop.
    if (lc.budget_limit <= 0) {
        lc.budget_mode = entropic::BudgetMode::off;
    }
    return lc;
}

/**
 * @brief Start the Streamable-HTTP listener when one is configured (gh#204).
 *
 * Fails LOUD: an operator who set `mcp.external.http_port` asked for a URL
 * clients will connect to, and a host that silently is not serving it is
 * worse than one that refuses to come up.
 *
 * @param h Engine handle, with external_bridge running.
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_IO with last_error set.
 * @req REQ-BRIDGE-001
 * @version 2.14.0
 */
static entropic_error_t start_http_listener(entropic_handle_t h) {
    const int port = h->config.mcp.external.http_port;
    std::string err;
    if (port != 0 && (port < 0 || port > 65535)) {
        err = "mcp.external.http_port out of range: " + std::to_string(port);
    } else if (port != 0 && !h->external_bridge) {
        err = "the unix bridge did not start";
    } else if (port != 0) {
        h->http_listener = std::make_unique<entropic::http::HttpListener>(
            h->external_bridge.get(), port);
        if (!h->http_listener->start(err)) { h->http_listener.reset(); }
    }
    if (!err.empty()) {
        h->last_error = "HTTP listener: " + err;
        s_log->error("{}", h->last_error);
    }
    return err.empty() ? ENTROPIC_OK : ENTROPIC_ERROR_IO;
}

/**
 * @brief Start the external MCP bridge if enabled in config.
 *
 * Creates an ExternalBridge listening on a unix domain socket so
 * external MCP clients (Claude Code, etc.) can talk to the running
 * engine without spawning a separate process.
 *
 * @param h Engine handle (must be fully configured).
 * @req REQ-BRIDGE-001
 * @version 2.14.0
 */
static void start_external_bridge(entropic_handle_t h) {
    if (!h->config.mcp.external.enabled) { return; }
    // Same derivation the self-connection guard uses (gh#200).
    h->external_bridge = std::make_unique<entropic::ExternalBridge>(
        h, h->config.mcp.external, entropic::bridge_project_dir(h));
    if (!h->external_bridge->start()) {
        s_log->warn("External MCP bridge failed to start");
        h->external_bridge.reset();
    }
}

/**
 * @brief Post-parse config setup: subsystem construction + wiring.
 *
 * v2.1.10 (gh#40 + fallout): observer rewiring at engine construction
 * is bundled into `rewire_observers` so pre-configure stream, queue,
 * and state observers all survive engine construction AND the
 * EngineCallbacks shuffle that run_streaming performs.
 *
 * @param h Engine handle with config populated.
 * @return ENTROPIC_OK or error code.
 * @utility
 * @version 2.1.10.1
 */
/**
 * @brief Refuse a second configure on the same handle (gh#58).
 *
 * Re-configure would leak raw pointers captured during the first
 * pass into subsystems that already wired against the original
 * orchestrator/engine/mcp_auth.
 *
 * @return ENTROPIC_OK when the handle is not yet configured,
 *        ENTROPIC_ERROR_INVALID_STATE when it already is.
 * @req REQ-API-004
 * @version 2.2.5
 */
static entropic_error_t reject_if_configured(entropic_handle_t h) {
    if (!h->configured.load()) { return ENTROPIC_OK; }
    h->last_error = "handle already configured";
    s_log->error("{}", h->last_error);
    return ENTROPIC_ERROR_INVALID_STATE;
}

/**
 * @brief Shared body of all entropic_configure* entry points.
 * @utility
 * @version 2.2.6
 */
/**
 * @brief Construct the orchestrator + grammar fallback for a handle.
 *
 * Extracted from `configure_common` in v2.2.9 to keep SLOC under the
 * knots gate after v2.2.6's per-handle InterfaceContext wiring grew
 * the body past 50 lines.
 *
 * @return ENTROPIC_OK on success, an error code when orchestrator
 *        construction fails.
 * @req REQ-API-013
 * @req REQ-API-004
 * @version 2.2.9
 */
static entropic_error_t init_orchestrator(
    entropic_handle_t h, const std::filesystem::path& data_dir) {
    h->orchestrator = std::make_unique<entropic::ModelOrchestrator>();
    if (!h->orchestrator->initialize(h->config)) {
        h->last_error = "orchestrator initialization failed";
        s_log->error("{}", h->last_error);
        return ENTROPIC_ERROR_LOAD_FAILED;
    }
    // Fallback grammar loading: only if initialize() didn't find
    // grammars via config_dir. Avoids overwriting patched grammars.
    if (h->orchestrator->grammar_registry().size() == 0) {
        h->orchestrator->load_grammars_from(data_dir / "grammars");
    }
    return ENTROPIC_OK;
}

/**
 * @brief Build the engine + inference interfaces (configure step 2).
 *
 * Extracted from configure_common to keep it knots-clean. Creates the
 * MCP-auth + identity managers, the per-handle orchestrator interface
 * (gh#58), the AgentEngine, and rewires observers/interrupt/tools.
 *
 * @param h Engine handle.
 * @param data_dir Resolved data directory.
 * @utility
 * @version 2.13.0 [reviewed]
 */
static void init_engine_and_interfaces(
    entropic_handle_t h, const std::filesystem::path& data_dir) {
    h->mcp_auth = std::make_unique<entropic::MCPAuthorizationManager>();
    h->identity_manager = std::make_unique<entropic::IdentityManager>(
        entropic::IdentityManagerConfig{});
    // P1-7: route identity changes to prompt-cache invalidation.
    h->identity_manager->set_cache_invalidator(
        [](void* ud) {
            auto* orch = static_cast<entropic::ModelOrchestrator*>(ud);
            if (orch) { orch->clear_all_prompt_caches(); }
        }, h->orchestrator.get());
    init_mcp_servers(h, data_dir);

    // gh#58 follow-up (v2.2.6): per-handle InterfaceContext. Pre-v2.2.6
    // build_orchestrator_interface stored the context in a process-
    // global static, so a second configure freed the first handle's
    // context and h1.run() segfaulted on a use-after-free.
    h->inference_iface = entropic::build_orchestrator_interface(
        h->orchestrator.get(), h->config.models.default_tier,
        &h->inference_iface_ctx);
    h->inference_iface.get_tool_prompt = facade_get_tool_prompt;
    h->inference_iface.tool_prompt_data = h;
    auto lc = build_loop_config(h);
    h->engine = std::make_unique<entropic::AgentEngine>(
        h->inference_iface, lc, h->config.compaction);
    // gh#76 (v2.3.27): wire the compactor registry now that the engine
    // owns the CompactionManager that backs the default-compactor
    // fallback. Pre-v2.3.27 the field was declared but never
    // constructed, so every `entropic_register_compactor` /
    // `entropic_compact` call returned INVALID_STATE.
    h->compactor_registry =
        std::make_unique<entropic::CompactorRegistry>(
            h->engine->compaction_manager());
    rewire_observers(h);  // gh#40 + fallout (v2.1.10)
    wire_external_interrupt(h);  // P1-10
    // gh#158 (v2.13.0): opt-in per-session-key run concurrency, default off.
    h->engine->set_concurrent_sessions(h->config.concurrent_sessions);
    wire_session_roots(h);  // gh#160
    wire_tool_executor(h);
}

/**
 * @brief Assemble prompts + wire validation/persistence (config step 3).
 *
 * Extracted from configure_common to keep it knots-clean.
 *
 * @param h Engine handle.
 * v2.14.7 (gh#225): keeps the shared prefix on the handle so a dynamic
 * identity's prompt is assembled the same way as a static tier's.
 *
 * @param data_dir Resolved data directory.
 * @utility
 *
 * v2.15.0 (gh#260): wires the orchestrator's raw-output sink to the
 * session model log.
 * @version 2.15.0
 */
static void wire_prompts_and_persistence(
    entropic_handle_t h, const std::filesystem::path& data_dir) {
    auto shared_prefix = build_shared_prompt_prefix(h, data_dir);
    h->shared_prompt_prefix = shared_prefix;
    cache_tier_allowed_tools(h, data_dir);       // gh#121: must fill h->tier_allowed_tools
    populate_tier_info(h, data_dir, shared_prefix);  // before populate reads it
    h->engine->set_handoff_rules(h->config.routing.handoff_rules);

    wire_hooks_and_validator(h, h->inference_iface, shared_prefix);
    wire_tier_validation_rules(h);

    init_persistence(h);
    wire_state_provider(h);

    h->engine->set_system_prompt(
        entropic::prompts::assemble(h->config, data_dir));
    if (h->session_logger) {
        h->engine->set_session_logger(h->session_logger.get());
        // gh#260 (v2.15.0): non-streaming generations reach the model log
        // too. Every MTP host is non-streaming, and its log stayed 0 bytes.
        if (h->orchestrator) {
            auto* log = h->session_logger.get();
            h->orchestrator->set_raw_output_sink(
                [log](const std::string& tier, const std::string& raw) {
                    log->log_generation(tier, raw);
                });
        }
    }
}

/**
 * @brief Reject a configured prompt path that cannot be loaded (gh#156).
 *
 * Runs between `resolve_data_dir` and `init_orchestrator` on purpose:
 * the diagnosis costs a stat and a parse, and the step it precedes
 * loads a multi-gigabyte model. Failing after that would make the
 * consumer pay for the load before being told the prompt they
 * configured is not in it.
 *
 * @param h Engine handle carrying the parsed config.
 * @param data_dir Resolved data directory.
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_INVALID_CONFIG with
 *        `last_error` set to an actionable message.
 * @req REQ-API-004
 * @utility
 * @version 2.13.0
 */
static entropic_error_t validate_prompt_sources(
    entropic_handle_t h, const std::filesystem::path& data_dir) {
    auto err = entropic::prompts::validate_configured_prompts(
        h->config, data_dir);
    entropic_error_t rc = ENTROPIC_OK;
    if (!err.empty()) {
        h->last_error = err;
        s_log->error("configure: {}", err);
        rc = ENTROPIC_ERROR_INVALID_CONFIG;
    }
    return rc;
}

/**
 * @brief Refuse a tier that owes a completion it cannot call (gh#213).
 *
 * Runs with validate_prompt_sources, before the model loads: it reads only
 * identity frontmatter.
 *
 * @param h Engine handle carrying the parsed config.
 * @param data_dir Resolved data directory.
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_INVALID_CONFIG with last_error
 *         naming the tier.
 * @req REQ-LOOP-004
 *
 * v2.15.0: passes the identity's own max_iterations (a capped tier
 * is not refused).
 * @version 2.15.0
 */
static entropic_error_t validate_completion_reachable(
    entropic_handle_t h, const std::filesystem::path& data_dir) {
    entropic_error_t rc = ENTROPIC_OK;
    for (const auto& [name, tier] : h->config.models.tiers) {
        if (rc != ENTROPIC_OK) { break; }
        auto parsed = entropic::prompts::resolve_tier_identity_full(
            tier, name, data_dir);
        auto err = entropic::unfinishable_completion_error(
            name,
            entropic::prompts::derive_explicit_completion(
                tier, parsed.frontmatter),
            parsed.frontmatter.allowed_tools,
            parsed.frontmatter.max_iterations);  // v2.15.0: a cap is an exit
        if (!err.empty()) {
            h->last_error = err;
            s_log->error("configure: {}", err);
            rc = ENTROPIC_ERROR_INVALID_CONFIG;
        }
    }
    return rc;
}

/**
 * @brief Warn about a tier grammar stem that resolves to nothing (gh#154).
 *
 * Runs AFTER thread_frontmatter_samplers — the common spelling of a tier
 * grammar is an identity frontmatter `grammar:` key, which is not on the
 * TierConfig until that step threads it.
 *
 * A WARNING, not a refusal. `entropic_grammar_register` and
 * `entropic_grammar_register_file` both go through `check_orchestrator`,
 * so they cannot be called until configure has returned — meaning
 * "configure, then register this tier's grammar" is the ONLY sequence
 * available to a consumer whose grammar lives in memory or at a path the
 * engine cannot discover. gh#154 shipped this as
 * ENTROPIC_ERROR_INVALID_CONFIG and locked that sequence out;
 * `tests/model/test_gh95_identity_grammar.cpp` is a copy of it. The
 * refusal now happens at FIRST USE
 * (`ModelOrchestrator::refuse_unresolved_tier_grammar`), where the tier
 * being selected proves nobody is going to register it.
 *
 * @param h Engine handle carrying the parsed config.
 * @param data_dir Resolved data directory.
 * @req REQ-INFER-007
 * @utility
 * @version 2.13.0
 */
static void warn_tier_grammars_step(
    entropic_handle_t h, const std::filesystem::path& data_dir) {
    auto warning = entropic::config::warn_unresolved_tier_grammars(
        h->config,
        entropic::config::grammar_search_paths(h->config, data_dir));
    if (!warning.empty()) {
        s_log->warn("configure: {}", warning);
    }
}

/**
 * @brief Shared body of all entropic_configure* entry points.
 *
 * gh#154 (v2.13.0): an unresolved tier grammar is WARNED about here and
 * refused at first use instead — the calls that register one need the
 * orchestrator this function is about to build.
 *
 * v2.14.8 (gh#213): refuses an unfinishable explicit_completion tier.
 *
 * @return ENTROPIC_OK on success, else the first failing step's
 *        error code.
 * @req REQ-API-004
 * @version 2.14.8
 */
static entropic_error_t configure_common(entropic_handle_t h) {
    auto rc = reject_if_configured(h);
    if (rc != ENTROPIC_OK) { return rc; }
    // gh#59 follow-up (v2.3.7): honor console_logging before any init
    // logging fires. When false, strip the stderr console sink so the
    // file sink (already installed by setup_session) is the only route
    // — TUI consumers paint to fd 2 and can't tolerate engine output
    // there. Default (true) is a no-op; operators keep stderr logs.
    entropic::log::set_console_enabled(h->config.console_logging);
    auto data_dir = entropic::config::resolve_data_dir(h->config);
    // gh#156 (v2.13.0): a configured constitution / app_context path that
    // cannot be loaded is a config error, and it is raised HERE — before
    // init_orchestrator loads the model.
    rc = validate_prompt_sources(h, data_dir);
    if (rc == ENTROPIC_OK) {
        rc = validate_completion_reachable(h, data_dir);  // gh#213
    }
    if (rc == ENTROPIC_OK) {
        // gh#94 (v2.7.3): thread per-tier frontmatter samplers into the
        // config BEFORE the orchestrator snapshots it by value. The
        // engine-bound frontmatter wiring stays in
        // wire_prompts_and_persistence (post-engine).
        thread_frontmatter_samplers(h, data_dir);
        // gh#154 (v2.13.0): name a tier grammar stem that does not resolve
        // YET. Not a refusal — entropic_grammar_register* needs the
        // orchestrator this call is about to build, so a consumer's only
        // legal order is configure-then-register. The run that selects the
        // tier is what fails, loudly and typed, if nobody ever did.
        warn_tier_grammars_step(h, data_dir);
    }
    if (rc == ENTROPIC_OK) {
        rc = init_orchestrator(h, data_dir);
    }
    if (rc != ENTROPIC_OK) { return rc; }

    init_engine_and_interfaces(h, data_dir);
    wire_prompts_and_persistence(h, data_dir);

    h->configured.store(true);
    start_external_bridge(h);
    // gh#204: an explicitly configured HTTP listener that cannot start fails
    // configure, so a headless host exits instead of running unreachable.
    const auto http_rc = start_http_listener(h);
    s_log->info("configure complete");
    return http_rc;
}

/**
 * @brief entropic_configure body — wrapped by `c_api_try` in the public entry.
 * @return ENTROPIC_OK on success, else the configure error code.
 * @req REQ-API-004
 * @req REQ-ABI-002
 * @version 2.9.5
 */
static entropic_error_t do_configure_json(
    entropic_handle_t handle, const char* config_json) {
    handle->bundled_models.auto_discover_and_load();
    auto err = entropic::config::load_config_from_string(
        config_json, handle->bundled_models, handle->config);
    if (!err.empty()) {
        handle->last_error = err;
        s_log->error("configure: {}", err);
        return ENTROPIC_ERROR_INVALID_CONFIG;
    }
    // gh#109 follow-up: parity with configure_dir/configure_from_file.
    // Without this, a JSON-string config that sets "log_dir" got no
    // session.log at all — config.log_dir was honored for the sqlite/
    // conversation store (init_persistence) but never wired to the
    // per-handle log dispatcher, so no file sink existed for any
    // HandleLogScope-tagged log line to route to.
    if (!handle->config.log_dir.empty()) {
        entropic::log::setup_session(handle->config.log_dir);
        entropic::log::register_handle_log(
            handle->log_id, handle->config.log_dir);
    }
    return configure_common(handle);
}

/**
 * @brief Configure the engine from a JSON/YAML config string.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-API-004
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.0.2
 */
entropic_error_t entropic_configure(
    entropic_handle_t handle,
    const char* config_json) {
    if (!handle || !config_json) {
        return !handle ? ENTROPIC_ERROR_INVALID_HANDLE
                       : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    return c_api_try(handle,
        [&]() { return do_configure_json(handle, config_json); });
}

/**
 * @brief entropic_configure_from_file body — wrapped by `c_api_try`.
 * @return ENTROPIC_OK on success, else the configure error code.
 * @req REQ-API-004
 * @req REQ-ABI-002
 * @version 2.3.13
 */
static entropic_error_t do_configure_from_file(
    entropic_handle_t handle, const char* config_path) {
    handle->bundled_models.auto_discover_and_load();
    auto err = entropic::config::load_config_from_file(
        config_path, handle->bundled_models, handle->config);
    if (!err.empty()) {
        handle->last_error = err;
        s_log->error("configure_from_file: {}", err);
        return ENTROPIC_ERROR_INVALID_CONFIG;
    }
    // Parity with configure_dir: if the parsed config specifies a
    // log_dir, start session logging there. Without this, consumers
    // using the file-based API get no session.log on disk even when
    // their YAML declares log_dir.
    if (!handle->config.log_dir.empty()) {
        entropic::log::setup_session(handle->config.log_dir);
        // gh#59 (v2.3.1): per-handle dispatcher file sink so log lines
        // emitted within this handle's HandleLogScope route to this
        // handle's session.log only.
        entropic::log::register_handle_log(
            handle->log_id, handle->config.log_dir);
    }
    return configure_common(handle);
}

/**
 * @brief Configure the engine from a YAML config file.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-API-004
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.0.5
 */
entropic_error_t entropic_configure_from_file(
    entropic_handle_t handle,
    const char* config_path) {
    if (!handle || !config_path) {
        return !handle ? ENTROPIC_ERROR_INVALID_HANDLE
                       : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    return c_api_try(handle,
        [&]() { return do_configure_from_file(handle, config_path); });
}

/**
 * @brief entropic_configure_dir body — wrapped by `c_api_try`.
 * @return ENTROPIC_OK on success, else the configure error code.
 * @req REQ-API-004
 * @req REQ-CFG-001
 * @req REQ-ABI-002
 * @version 2.3.13
 */
static entropic_error_t do_configure_dir(
    entropic_handle_t handle, const char* project_dir) {
    // Session logging FIRST — capture everything from preload through init.
    if (project_dir && project_dir[0] != '\0') {
        entropic::log::setup_session(project_dir);
        // gh#59 (v2.3.1): per-handle dispatcher registration. Routes
        // session.log writes for this handle's HandleLogScope-tagged
        // threads to this handle's file only — no cross-handle bleed.
        entropic::log::register_handle_log(handle->log_id, project_dir);
    }
    handle->bundled_models.auto_discover_and_load();
    std::filesystem::path proj_dir = (project_dir && project_dir[0] != '\0')
        ? project_dir : "";
    auto err = entropic::config::load_layered(
        proj_dir, "default_config.yaml",
        handle->bundled_models, handle->config);
    if (!err.empty()) {
        handle->last_error = err;
        s_log->error("configure_dir: {}", err);
        return ENTROPIC_ERROR_INVALID_CONFIG;
    }
    auto rc = configure_common(handle);
    // gh#31 (v2.1.6): propagate the configured project_dir into the
    // engine so `AgentEngine::get_repo_dir()` uses it as the sandbox
    // snapshot source.
    if (rc == ENTROPIC_OK && handle->engine && !proj_dir.empty()) {
        handle->engine->set_project_dir(std::filesystem::absolute(proj_dir));
    }
    return rc;
}

/**
 * @brief Configure using layered resolution (project dir).
 *
 * Loads bundled default → global → project config.local.yaml → env.
 * Sets config.log_dir to project_dir if not already set. gh#31
 * (v2.1.6): propagates project_dir to AgentEngine::set_project_dir
 * so sandbox snapshots use the configured tree rather than CWD.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-API-004
 * @req REQ-CFG-001
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.1.6
 */
entropic_error_t entropic_configure_dir(
    entropic_handle_t handle,
    const char* project_dir) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    return c_api_try(handle,
        [&]() { return do_configure_dir(handle, project_dir); });
}

/**
 * @brief Destroy an engine instance.
 *
 * Tears down subsystems in reverse creation order. Each
 * subsystem pointer is null-safe. After this call, the
 * handle is invalid.
 *
 * @req REQ-API-002
 * @req REQ-API-003
 * @req REQ-ABI-001
 * @version 2.14.0
 */
void entropic_destroy(entropic_handle_t handle) {
    if (handle == nullptr) {
        return;
    }
    s_log->info("entropic_destroy()");

    // Stop external bridge FIRST — it holds a raw pointer to handle
    // gh#204: the HTTP front end dispatches into the bridge — stop it first.
    handle->http_listener.reset();
    if (handle->external_bridge) {
        handle->external_bridge->stop();
        handle->external_bridge.reset();
    }

    entropic_inference_log_silence();

    // gh#58 follow-up (v2.2.6): release per-handle InterfaceContext
    // before the orchestrator unloads, since the context holds a raw
    // orchestrator pointer used by the iface callbacks.
    entropic::destroy_orchestrator_interface(handle->inference_iface_ctx);
    handle->inference_iface_ctx = nullptr;

    // gh#166 (v2.13.0): named workspaces own server instances with live
    // child processes. Shut them down explicitly, before the engine that
    // may still hold a resolver pointing at them goes away — teardown
    // order is the recurring gh#58 failure shape, not left to chance.
    {
        std::lock_guard<std::mutex> guard(handle->workspace_mutex);
        for (auto& [name, ws] : handle->workspaces) {
            if (ws && ws->servers) { ws->servers->shutdown(); }
        }
        handle->workspaces.clear();
        handle->session_workspace.clear();
    }

    // gh#59 (v2.3.1): release the per-handle session.log file sink so
    // a subsequent handle that happens to reuse the same log_id can
    // open the file fresh. Safe on never-registered ids.
    entropic::log::unregister_handle_log(handle->log_id);

    // Phase 1+ subsystem teardown will go here in reverse order.
    // Phase 0: struct itself owns hook_registry by value.
    delete handle;
}

/**
 * @brief Get the library version string.
 * @return Static version string.
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.8.0
 */
const char* entropic_version(void) {
    return CONFIG_ENTROPIC_VERSION_STRING;
}

/**
 * @brief Get the plugin API version number.
 * @return API version integer.
 * @req REQ-TYPE-002
 * @req REQ-ABI-001
 * @version 2.0.0
 */
int entropic_api_version(void) {
    return 2;
}

/**
 * @brief gh#35: idle-time accessor for host-side idle-exit policies.
 * @return Seconds since the most recent run on this handle; 0 when
 *        the handle is NULL or no run has happened yet.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.3.0
 */
int64_t entropic_seconds_since_last_activity(entropic_handle_t handle) {
    if (!handle || !handle->engine) { return 0; }
    return handle->engine->seconds_since_last_activity();
}

/**
 * @brief Allocate memory using the engine's allocator.
 *
 * @return Pointer to allocated memory, or NULL on failure.
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.8.0
 */
void* entropic_alloc(size_t size) {
    return malloc(size);
}

/**
 * @brief Free memory allocated by the engine.
 *
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.8.0
 */
void entropic_free(void* ptr) {
    free(ptr);
}

/**
 * @brief The return code for a turn that ran to its end (gh#209/#212).
 *
 * A turn the loop FAILED — explicit-completion retries exhausted, a prompt
 * that does not fit — used to return ENTROPIC_OK with an ordinary-looking
 * conversation, and a caller had no way to tell it from an answer. It now
 * returns ENTROPIC_ERROR_TURN_FAILED. last_error carries the reason and,
 * when the turn wrote something substantive, that text labelled as
 * unconfirmed (facade_text::failure_detail). The engine has rolled the
 * failed turn out of the session; result_json, where the entry point has
 * one, still holds the run's conversation as evidence.
 *
 * Read on the run's own thread, after the turn — the engine keys the
 * failure by the session that thread is bound to.
 *
 * @param handle Engine handle (engine already validated).
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_TURN_FAILED.
 * @utility
 * @version 2.14.5
 */
static entropic_error_t turn_outcome(entropic_handle_t handle) {
    auto failure = handle->engine->last_turn_failure();
    if (!failure.empty()) {
        // The failed turn is no longer in the session (it was rolled back),
        // so its unconfirmed text travels here — the only channel the
        // streaming entry points have.
        const auto turn = facade_json::serialize_messages(
            handle->engine->last_failed_turn());
        auto* servers = entropic::workspace_servers(
            handle, handle->engine->active_session_key());
        const auto names = servers != nullptr
            ? facade_text::tool_names_of(servers->list_tools())
            : facade_text::ToolNames{};
        auto detail = facade_text::failure_detail(failure, turn.c_str(), &names);
        // Under the same lock entropic_last_error() reads it with: runs on
        // other sessions may be finishing concurrently.
        entropic::HandleApiLock lock(handle);
        handle->last_error = std::move(detail);
    }
    return failure.empty() ? ENTROPIC_OK : ENTROPIC_ERROR_TURN_FAILED;
}

/**
 * @brief Single-turn blocking agentic run.
 *
 * Appends the user input to the conversation, runs the engine loop
 * synchronously to completion (or interrupt/error), and returns the
 * serialized result.
 *
 * @param handle Engine handle returned by entropic_create.
 * @param input Null-terminated user input string.
 * @param result_json Out-parameter receiving a newly allocated JSON
 *                    result string (caller owns, free with
 *                    entropic_free).
 * @return ENTROPIC_OK on success, error code otherwise.
 * @req REQ-API-002
 * @req REQ-API-009
 * @req REQ-API-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.14.5
 */
entropic_error_t entropic_run(
    entropic_handle_t handle,
    const char* input,
    char** result_json) {
    // gh#109: NO api_mutex — a long turn must not block entropic_interrupt()
    // called from another thread. gh#144 (v2.12.0): the claim is a single
    // compare-exchange, so that property holds by construction. The guard is
    // declared BEFORE validation but claim() is evaluated LAST in the chain
    // below, so a call rejected for a bad argument never momentarily claims
    // the engine and bounces a legitimate concurrent caller.
    entropic::HandleTurnGuard turn(handle);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !input || !result_json || !handle->engine
        || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!input || !result_json) ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : !handle->engine ? ENTROPIC_ERROR_INVALID_STATE
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    try {
        auto result = handle->engine->run_turn(input);
        *result_json = alloc_cstr(
            facade_json::serialize_messages(result));
        // Synthetic completion sentinel — lets observers detect the
        // end of a non-streaming run. Contract: (token="", len=0).
        // (P0-1, 2.0.6-rc16)
        if (handle->stream_observer != nullptr) {
            handle->stream_observer(
                "", 0, handle->stream_observer_data);
        }
        return turn_outcome(handle);  // gh#209/#212
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run: {}", handle->last_error);
        // P3-19 follow-up (2.0.6-rc16.2): surface partial context on
        // crash so callers can recover tool_results and any partial
        // assistant content accumulated before the failure.
        try {
            *result_json = alloc_cstr(
                facade_json::serialize_messages(
                    handle->engine->get_messages()));
        } catch (...) {
            *result_json = nullptr;
        }
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/**
 * @brief Run + serialize for entropic_run_as (gh#99).
 *
 * Extracted so entropic_run_as stays within the knots returns gate.
 * @utility
 * @return ENTROPIC_OK or ENTROPIC_ERROR_GENERATE_FAILED.
 * @version 2.14.5
 */
static entropic_error_t run_as_inner(
    entropic_handle_t handle, const char* tier, const char* input,
    char** result_json) {
    try {
        auto result = handle->engine->run_turn_as(tier, input);
        *result_json = alloc_cstr(facade_json::serialize_messages(result));
        // Synthetic completion sentinel (token="", len=0), matching run().
        if (handle->stream_observer != nullptr) {
            handle->stream_observer("", 0, handle->stream_observer_data);
        }
        return turn_outcome(handle);  // gh#209/#212
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_as: {}", handle->last_error);
        // Define *result_json on the error path, matching entropic_run()'s
        // documented identical contract: surface partial context, else nullptr.
        try {
            *result_json = alloc_cstr(
                facade_json::serialize_messages(handle->engine->get_messages()));
        } catch (...) {
            *result_json = nullptr;
        }
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/**
 * @brief Single-turn blocking run under a named tier (gh#99).
 *
 * Per-call tier/grammar/identity selection on the shared resident model: runs
 * `input` under `tier_or_identity`'s grammar + system prompt + samplers with no
 * 2nd model load and no reconfigure. Same result contract as entropic_run().
 *
 * @param handle Engine handle returned by entropic_create.
 * @param tier_or_identity Tier name to run this call under.
 * @param input Null-terminated user input string.
 * @param result_json Out: newly allocated JSON result (caller frees with
 *                    entropic_free).
 * @return ENTROPIC_OK on success; ENTROPIC_ERROR_IDENTITY_NOT_FOUND for an
 *         unknown tier; other error codes per entropic_run().
 * @req REQ-API-009
 * @req REQ-API-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.12.0
 */
entropic_error_t entropic_run_as(
    entropic_handle_t handle,
    const char* tier_or_identity,
    const char* input,
    char** result_json) {
    // gh#109: NO api_mutex — a long turn must not block entropic_interrupt()
    // called from another thread. gh#144 (v2.12.0): the claim is a single
    // compare-exchange, so that property holds by construction. The guard is
    // declared BEFORE validation but claim() is evaluated LAST in the chain
    // below, so a call rejected for a bad argument never momentarily claims
    // the engine and bounces a legitimate concurrent caller.
    entropic::HandleTurnGuard turn(handle);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !tier_or_identity || !input || !result_json
        || !handle->engine || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!tier_or_identity || !input || !result_json)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : !handle->engine ? ENTROPIC_ERROR_INVALID_STATE
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    if (!handle->engine->has_tier(tier_or_identity)) {
        handle->last_error =
            std::string("unknown tier: ") + tier_or_identity;
        s_log->error("run_as: {}", handle->last_error);
        return ENTROPIC_ERROR_IDENTITY_NOT_FOUND;
    }
    return run_as_inner(handle, tier_or_identity, input, result_json);
}

/**
 * @brief Serialize batch results to a JSON array string (gh#98).
 * @param results Per-request generation results.
 * @return JSON array: [{content, finish_reason, tool_calls}, ...].
 * @utility
 * @version 2.10.0
 */
static std::string serialize_batch_results(
    const std::vector<entropic::GenerationResult>& results) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& r : results) {
        nlohmann::json obj;
        obj["content"] = entropic::mcp::sanitize_utf8(r.content);
        obj["finish_reason"] = r.finish_reason;
        obj["tool_calls"] = nlohmann::json::parse(
            entropic::serialize_tool_calls(r.tool_calls), nullptr, false);
        arr.push_back(std::move(obj));
    }
    return arr.dump();
}

/**
 * @brief Build per-request messages for entropic_run_batch (gh#98).
 *
 * Each request becomes [system(tier prompt), user(prompt)] so same-tier
 * requests share a prompt prefix the backend can prefill once.
 * @param handle Engine handle (for per-tier system prompts).
 * @param tiers C array of tier names (entries may be NULL → default).
 * @param prompts C array of user prompts.
 * @param n Request count.
 * @param[out] tiers_out Normalized tier strings ("" for NULL/default).
 * @return Per-request message lists.
 * @utility
 * @version 2.8.0
 */
static std::vector<std::vector<entropic::Message>> build_batch_messages(
    entropic_handle_t handle, const char** tiers, const char** prompts,
    size_t n, std::vector<std::string>& tiers_out) {
    std::vector<std::vector<entropic::Message>> msgs(n);
    tiers_out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        tiers_out[i] = (tiers && tiers[i]) ? tiers[i] : "";
        const std::string& sys =
            handle->engine->tier_system_prompt(tiers_out[i]);
        std::vector<entropic::Message> m;
        if (!sys.empty()) {
            entropic::Message s;
            s.role = "system";
            s.content = sys;
            m.push_back(std::move(s));
        }
        entropic::Message u;
        u.role = "user";
        u.content = prompts[i] ? prompts[i] : "";
        m.push_back(std::move(u));
        msgs[i] = std::move(m);
    }
    return msgs;
}

/**
 * @brief Same-prefix batch run on a shared resident model (gh#98).
 *
 * Runs N independent same-prefix requests together: the shared prompt prefix
 * is prefilled once and fanned out, each request sampled under its tier's
 * grammar. One-shot generations (no agentic loop) — suited to per-tick game
 * agents. Results are returned as a single JSON array string.
 *
 * @param handle Engine handle.
 * @param tiers C array of N tier names (entries may be NULL → default tier).
 * @param prompts C array of N user prompts.
 * @param n Request count.
 * @param[out] result_json JSON array of N {content, finish_reason, tool_calls}.
 *             Caller frees with entropic_free().
 * @return ENTROPIC_OK on success; error codes per entropic_run().
 * @req REQ-API-009
 * @req REQ-INFER-018
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.13.0
 */
entropic_error_t entropic_run_batch(
    entropic_handle_t handle,
    const char** tiers,
    const char** prompts,
    size_t n,
    char** result_json) {
    // gh#109: NO api_mutex — a long turn must not block entropic_interrupt()
    // called from another thread. gh#144 (v2.12.0): the claim is a single
    // compare-exchange, so that property holds by construction. The guard is
    // declared BEFORE validation but claim() is evaluated LAST in the chain
    // below, so a call rejected for a bad argument never momentarily claims
    // the engine and bounces a legitimate concurrent caller.
    entropic::HandleTurnGuard turn(handle);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !prompts || !result_json || !handle->engine
        || n == 0 || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!prompts || !result_json || n == 0)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : !handle->engine ? ENTROPIC_ERROR_INVALID_STATE
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    try {
        std::vector<std::string> tiers_vec;
        auto msgs = build_batch_messages(handle, tiers, prompts, n, tiers_vec);
        std::vector<entropic::GenerationParams> params(n);
        // gh#158 (v2.13.0): this was a LOCAL `std::atomic<bool> cancel{false}`
        // that nothing in the tree could ever set, so a batch was
        // uninterruptible — `entropic_interrupt()` returned OK and the batch
        // ran to completion. The run's own cancel token is the flag the
        // handle-wide interrupt and `entropic_interrupt_session` both set,
        // and `run_batch_gen_loop` already polls its argument per step.
        std::atomic<bool>& cancel = handle->engine->run_cancel_flag();
        auto results = handle->orchestrator->generate_batch(
            msgs, params, tiers_vec, cancel);
        *result_json = alloc_cstr(serialize_batch_results(results));
        return ENTROPIC_OK;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_batch: {}", handle->last_error);
        // Define *result_json on the error path (C-ABI: output params must be
        // defined). No partial batch recovery — an empty JSON array.
        *result_json = alloc_cstr("[]");
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/* StreamBridge + think filter moved to inference/stream_think_filter.cpp — Step 4 */

/* StreamCtx + stream_chunk_cb → engine->run_streaming() — v2.0.2 */

/**
 * @brief Streaming generation — delegates entirely to engine.
 *
 * @param handle Engine handle returned by entropic_create.
 * @param input User message to generate a response for.
 * @param on_token Callback invoked for each generated token.
 * @param user_data Opaque pointer passed back to the callback.
 * @param cancel_flag Optional pointer; set *cancel_flag to non-zero from another thread to stop generation.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-009
 * @req REQ-API-010
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.14.5
 */
entropic_error_t entropic_run_streaming(
    entropic_handle_t handle,
    const char* input,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag) {
    // gh#109: NO api_mutex — a long turn must not block entropic_interrupt()
    // called from another thread. gh#144 (v2.12.0): the claim is a single
    // compare-exchange, so that property holds by construction. The guard is
    // declared BEFORE validation but claim() is evaluated LAST in the chain
    // below, so a call rejected for a bad argument never momentarily claims
    // the engine and bounces a legitimate concurrent caller.
    entropic::HandleTurnGuard turn(handle);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !input || !on_token || !handle->engine
        || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!input || !on_token || !handle->engine)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }


    // Observer multiplexing is handled inside ResponseGenerator — the
    // facade passes on_token through untouched. (P0-1, 2.0.6-rc16)
    try {
        int code = handle->engine->run_streaming(
            input, on_token, user_data, cancel_flag);
        if (handle->stream_observer != nullptr) {
            handle->stream_observer(
                "", 0, handle->stream_observer_data);
        }
        return code == 1 ? ENTROPIC_ERROR_CANCELLED : turn_outcome(handle);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_streaming: {}", handle->last_error);
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

// ── gh#37 (v2.1.8): multimodal messages entry points ──────────

/**
 * @brief Parse messages_json and check vision-tier availability (gh#37/gh#41).
 *
 * Parses the wire-format messages array via the shared utility and,
 * if any message carries image content_parts, verifies that the
 * orchestrator has at least one tier whose `capabilities` includes
 * `"vision"`. Returns the parsed vector on success; throws on
 * parse failure (caller catches and maps to ENTROPIC_ERROR_*).
 *
 * @param handle Engine handle (already validated by caller).
 * @param messages_json Caller-provided JSON array string.
 * @param[out] out_rc Set to ENTROPIC_OK on success, or to a specific
 *        error code (NO_VISION_TIER) when validation fails.
 * @return Parsed messages on success, empty vector on failure.
 * @utility
 * @version 2.1.8
 */
static std::vector<entropic::Message> parse_and_check_vision(
    entropic_handle_t handle,
    const char* messages_json,
    entropic_error_t& out_rc) {
    auto msgs = entropic::parse_messages_json(messages_json);
    if (entropic::any_message_has_images(msgs)
            && handle->orchestrator
            && !handle->orchestrator->has_vision_capable_tier()) {
        out_rc = ENTROPIC_ERROR_NO_VISION_TIER;
        return {};
    }
    out_rc = ENTROPIC_OK;
    return msgs;
}

/**
 * @brief Blocking multimodal run (gh#37, v2.1.8).
 * @utility
 * @version 2.1.8
 */
/**
 * @brief Inner blocking-run dispatch — no front validation (gh#37).
 *
 * Caller has already verified handle, args, and engine pointer.
 * Parses messages, runs the multimodal vision check, dispatches
 * the turn, serializes the result, and fires the synthetic
 * stream-observer completion sentinel. Returns the canonical
 * entropic_error_t status — single exit.
 *
 * @utility
 * @version 2.14.5
 */
static entropic_error_t run_messages_inner(
    entropic_handle_t handle,
    const char* messages_json,
    char** result_json) {
    entropic_error_t vrc = ENTROPIC_OK;
    auto msgs = parse_and_check_vision(handle, messages_json, vrc);
    if (vrc != ENTROPIC_OK) { return vrc; }
    auto result = handle->engine->run_turn(std::move(msgs));
    *result_json = alloc_cstr(
        facade_json::serialize_messages(result));
    if (handle->stream_observer != nullptr) {
        handle->stream_observer(
            "", 0, handle->stream_observer_data);
    }
    return turn_outcome(handle);  // gh#209/#212
}

/**
 * @brief Blocking multimodal agentic run (gh#37, v2.1.8).
 *
 * Front-line argument validation, then dispatches to
 * run_messages_inner() under a try/catch that maps unexpected
 * exceptions to ENTROPIC_ERROR_GENERATE_FAILED. See the public
 * declaration in entropic.h for the full error matrix.
 *
 * @param handle Engine handle.
 * @param messages_json JSON array of message objects.
 * @param result_json Out-param: malloc'd JSON result. Caller frees.
 * @return ENTROPIC_OK or one of the documented error codes.
 * @req REQ-API-009
 * @req REQ-INFER-025
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.12.0
 */
entropic_error_t entropic_run_messages(
    entropic_handle_t handle,
    const char* messages_json,
    char** result_json) {
    // gh#109: NO api_mutex — a long turn must not block entropic_interrupt()
    // called from another thread. gh#144 (v2.12.0): the claim is a single
    // compare-exchange, so that property holds by construction. The guard is
    // declared BEFORE validation but claim() is evaluated LAST in the chain
    // below, so a call rejected for a bad argument never momentarily claims
    // the engine and bounces a legitimate concurrent caller.
    entropic::HandleTurnGuard turn(handle);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !messages_json || !result_json
            || !handle->engine || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!messages_json || !result_json || !handle->engine)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    try {
        return run_messages_inner(handle, messages_json, result_json);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_messages: {}", handle->last_error);
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/**
 * @brief Streaming multimodal run (gh#37, v2.1.8).
 * @utility
 * @version 2.1.8
 */
/**
 * @brief Inner streaming dispatch — no front validation (gh#37).
 * @utility
 * @version 2.14.5
 */
static entropic_error_t run_messages_stream_inner(
    entropic_handle_t handle,
    const char* messages_json,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag) {
    entropic_error_t vrc = ENTROPIC_OK;
    auto msgs = parse_and_check_vision(handle, messages_json, vrc);
    if (vrc != ENTROPIC_OK) { return vrc; }
    int code = handle->engine->run_streaming(
        std::move(msgs), on_token, user_data, cancel_flag);
    if (handle->stream_observer != nullptr) {
        handle->stream_observer(
            "", 0, handle->stream_observer_data);
    }
    return code == 1 ? ENTROPIC_ERROR_CANCELLED : turn_outcome(handle);
}

/**
 * @brief Streaming multimodal agentic run (gh#37, v2.1.8).
 *
 * Streaming sibling of entropic_run_messages. Same validation
 * + try/catch shape; dispatches to run_messages_stream_inner()
 * under a try/catch. The first token may be delayed by
 * vision-encoder latency when image content is present.
 *
 * @param handle Engine handle.
 * @param messages_json JSON array of message objects.
 * @param on_token Per-token callback (UTF-8 filtered).
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional int*; non-zero cancels.
 * @return ENTROPIC_OK or one of the documented error codes.
 * @req REQ-API-009
 * @req REQ-INFER-025
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.12.0
 */
entropic_error_t entropic_run_messages_streaming(
    entropic_handle_t handle,
    const char* messages_json,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag) {
    // gh#109: NO api_mutex — a long turn must not block entropic_interrupt()
    // called from another thread. gh#144 (v2.12.0): the claim is a single
    // compare-exchange, so that property holds by construction. The guard is
    // declared BEFORE validation but claim() is evaluated LAST in the chain
    // below, so a call rejected for a bad argument never momentarily claims
    // the engine and bounces a legitimate concurrent caller.
    entropic::HandleTurnGuard turn(handle);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !messages_json || !on_token
            || !handle->engine || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!messages_json || !on_token || !handle->engine)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    try {
        return run_messages_stream_inner(
            handle, messages_json, on_token, user_data, cancel_flag);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_messages_streaming: {}", handle->last_error);
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/**
 * @brief Set a global stream observer callback.
 * @param handle Engine handle.
 * @param observer Token callback (NULL to clear).
 * @param user_data Forwarded to observer.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-010
 * @req REQ-API-005
 * @version 2.0.6-rc16
 */
entropic_error_t entropic_set_stream_observer(
    entropic_handle_t handle,
    void (*observer)(const char* token, size_t len, void* user_data),
    void* user_data) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    handle->stream_observer = observer;
    handle->stream_observer_data = user_data;
    // Propagate to engine so every generation path (streaming, batch,
    // and child-loop delegations) reaches the observer. (P0-1, 2.0.6-rc16)
    if (handle->engine) {
        handle->engine->set_stream_observer(observer, user_data);
    }
    return ENTROPIC_OK;
}

// ── gh#30 (v2.1.5): validation retry controls ─────────────

/**
 * @brief Toggle automatic constitutional revision.
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_INVALID_HANDLE when
 *        handle is NULL.
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
entropic_error_t entropic_validation_set_auto_retry(
    entropic_handle_t handle, int enabled) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (handle->validator) {
        handle->validator->set_auto_retry(enabled != 0);
    }
    return ENTROPIC_OK;
}

/**
 * @brief Resume a paused constitutional revision pass.
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_INVALID_HANDLE when
 *        handle is NULL, ENTROPIC_ERROR_INVALID_STATE when no
 *        validator exists.
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
entropic_error_t entropic_validation_resume_retry(
    entropic_handle_t handle) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->validator) { return ENTROPIC_ERROR_INVALID_STATE; }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    return handle->validator->resume_retry();
}

/**
 * @brief Accept the last paused attempt as the final answer.
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_INVALID_HANDLE when
 *        handle is NULL, ENTROPIC_ERROR_INVALID_STATE when no
 *        validator exists.
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
entropic_error_t entropic_validation_accept_last(
    entropic_handle_t handle) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->validator) { return ENTROPIC_ERROR_INVALID_STATE; }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    return handle->validator->accept_last();
}

/**
 * @brief Register attempt-boundary callback on the validator.
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_INVALID_HANDLE when
 *        handle is NULL.
 * @req REQ-API-010
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
entropic_error_t entropic_set_attempt_boundary_cb(
    entropic_handle_t handle,
    ent_validation_attempt_boundary_cb cb,
    void* user_data) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (handle->validator) {
        handle->validator->set_attempt_boundary_cb(cb, user_data);
    }
    return ENTROPIC_OK;
}

/**
 * @brief Register delegation start/complete callbacks (gh#29, v2.1.5).
 * @param handle Engine handle.
 * @param on_start Pre-delegation gate (nullable clears).
 * @param on_complete Post-delegation result (nullable clears).
 * @param user_data Forwarded to both callbacks.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-010
 * @req REQ-DELEG-002
 * @req REQ-API-005
 * @version 2.1.5
 */
entropic_error_t entropic_set_delegation_callbacks(
    entropic_handle_t handle,
    ent_delegation_start_cb on_start,
    ent_delegation_complete_cb on_complete,
    void* user_data) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (handle->engine) {
        handle->engine->set_delegation_callbacks(
            on_start, on_complete, user_data);
    }
    return ENTROPIC_OK;
}

/**
 * @brief Register a state-change observer on the handle.
 *
 * v2.1.10 (gh#40 fallout): routes through the engine's persistent
 * state_observer slot rather than the legacy
 * EngineCallbacks.on_state_change. The legacy path is wiped by
 * run_streaming's set_callbacks() shuffle, which silently broke the
 * documented external-MCP-bridge use case for streaming runs.
 *
 * @param handle Engine handle.
 * @param observer State observer (NULL to clear).
 * @param user_data Forwarded to observer.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-010
 * @req REQ-LOOP-001
 * @req REQ-API-005
 * @version 2.1.10
 */
entropic_error_t entropic_set_state_observer(
    entropic_handle_t handle,
    void (*observer)(int state, void* user_data),
    void* user_data) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    handle->state_observer = observer;
    handle->state_observer_data = user_data;
    if (handle->engine) {
        // gh#40 fallout (v2.1.10): route through the engine's
        // persistent state-observer slot rather than the legacy
        // EngineCallbacks::on_state_change. The legacy path is
        // wiped by run_streaming's set_callbacks() shuffle, so
        // wiring there silently failed for streaming runs (the
        // exact bridge use case this API was designed for).
        handle->engine->set_state_observer(observer, user_data);
    }
    return ENTROPIC_OK;
}

/**
 * @brief Register critique start/end callbacks on the handle
 *        (gh#50, v2.1.12).
 *
 * Saves the callback pair on the handle (the authoritative slot)
 * and re-applies to the current ConstitutionalValidator if one is
 * already constructed. Subsequent `entropic_configure*` calls
 * rebuild the validator; the `rewire_critique_callbacks` helper
 * re-applies this slot from the handle automatically.
 *
 * @param handle Engine handle.
 * @param start_cb Pre-critique callback (NULL to disable).
 * @param end_cb Post-critique callback (NULL to disable).
 * @param user_data Forwarded to both callbacks.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-010
 * @req REQ-VALID-002
 * @req REQ-API-005
 * @version 2.1.12
 */
entropic_error_t entropic_set_critique_callbacks(
    entropic_handle_t handle,
    void (*start_cb)(void* user_data),
    void (*end_cb)(void* user_data),
    void* user_data) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    handle->critique_start_cb = start_cb;
    handle->critique_end_cb = end_cb;
    handle->critique_cb_data = user_data;
    if (handle->validator) {
        handle->validator->set_critique_callbacks(
            start_cb, end_cb, user_data);
    }
    return ENTROPIC_OK;
}

/**
 * @brief Interrupt a running generation (thread-safe).
 *
 * @param handle Engine handle returned by entropic_create.
 * @return ENTROPIC_OK if interrupted.
 * @req REQ-API-009
 * @req REQ-LOOP-006
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_interrupt(entropic_handle_t handle) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->engine) { return ENTROPIC_ERROR_INVALID_STATE; }
    handle->engine->interrupt();
    return ENTROPIC_OK;
}

/**
 * @brief Interrupt one session's run — see entropic.h (gh#158, v2.13.0).
 *
 * No `api_mutex`: gh#109's property applies here for the same reason it
 * applies to `entropic_interrupt` — a cancellation must not queue behind the
 * turn it is cancelling. The engine's `runs_mutex_` is held for one map
 * lookup.
 *
 * @param handle Engine handle.
 * @param session_key Session whose run to interrupt; NULL = default.
 * @return ENTROPIC_OK, or NOT_RUNNING when that session has no run.
 * @req REQ-API-009
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
entropic_error_t entropic_interrupt_session(
    entropic_handle_t handle,
    const char* session_key) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->engine) { return ENTROPIC_ERROR_INVALID_STATE; }
    const bool found = handle->engine->interrupt_session(
        session_key != nullptr ? session_key : "");
    return found ? ENTROPIC_OK : ENTROPIC_ERROR_NOT_RUNNING;
}

/**
 * @brief Pause one session at its next generation boundary (gh#233).
 * @param handle Engine handle.
 * @param session_key Session key.
 * @return ENTROPIC_OK, or the documented error.
 * @req REQ-LOOP-009
 * @version 2.15.0
 */
entropic_error_t entropic_pause_session(entropic_handle_t handle,
                                        const char* session_key) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->engine) { return ENTROPIC_ERROR_INVALID_STATE; }
    handle->engine->pause_session(session_key != nullptr ? session_key : "");
    return ENTROPIC_OK;
}

/**
 * @brief Resume a paused session (gh#233).
 * @param handle Engine handle.
 * @param session_key Session key.
 * @return ENTROPIC_OK when it was paused, or the documented error.
 * @req REQ-LOOP-009
 * @version 2.15.0
 */
entropic_error_t entropic_resume_session(entropic_handle_t handle,
                                         const char* session_key) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->engine) { return ENTROPIC_ERROR_INVALID_STATE; }
    return handle->engine->resume_session(session_key != nullptr ? session_key : "")
        ? ENTROPIC_OK : ENTROPIC_ERROR_NOT_RUNNING;
}

/**
 * @brief Resume a delegation a crash interrupted (gh#232). See header.
 * @param handle Engine handle.
 * @param delegation_id Delegation id.
 * @param[out] result_json Result JSON (free with entropic_free).
 * @return ENTROPIC_OK, or the documented error.
 * @req REQ-DELEG-002
 * @version 2.15.0
 */
entropic_error_t entropic_resume_delegation(entropic_handle_t handle,
                                            const char* delegation_id,
                                            char** result_json) {
    entropic_error_t pre = ENTROPIC_OK;
    if (!handle) {
        pre = ENTROPIC_ERROR_INVALID_HANDLE;
    } else if (delegation_id == nullptr || result_json == nullptr) {
        pre = ENTROPIC_ERROR_INVALID_ARGUMENT;
    } else if (!handle->configured.load() || !handle->engine) {
        pre = ENTROPIC_ERROR_INVALID_STATE;
    }
    if (pre != ENTROPIC_OK) { return pre; }
    *result_json = nullptr;
    nlohmann::json out;
    const bool ran = handle->engine->resume_interrupted_delegation(delegation_id, out);
    *result_json = strdup(out.dump().c_str());
    entropic_error_t rc = ENTROPIC_OK;
    if (!ran) {
        rc = out.value("error_kind", "") == "running"
            ? ENTROPIC_ERROR_ALREADY_RUNNING : ENTROPIC_ERROR_STORAGE_FAILED;
    }
    return rc;
}

// ── Mid-generation user-message queue (gh#40, v2.1.10) ────────

/**
 * @brief Enqueue a follow-up user message while a run is in flight.
 *
 * Pure passthrough to the engine's thread-safe queue primitive. Does
 * NOT take api_mutex — `entropic_run_streaming` holds nothing while
 * the agent loop is running, so this call must be lock-disjoint from
 * the run path to avoid deadlock. The engine's per-queue mutex
 * guarantees thread safety on the queue itself.
 *
 * @return ENTROPIC_OK on success; INVALID_HANDLE for a NULL handle,
 *        INVALID_ARGUMENT for a NULL message, INVALID_STATE when no
 *        run is in flight, QUEUE_FULL when the bounded queue is at
 *        capacity.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.10
 */
entropic_error_t entropic_queue_user_message(
    entropic_handle_t handle, const char* message) {
    entropic_error_t rc = ENTROPIC_OK;
    if (!handle) {
        rc = ENTROPIC_ERROR_INVALID_HANDLE;
    } else if (!message) {
        rc = ENTROPIC_ERROR_INVALID_ARGUMENT;
    } else if (!handle->engine || !handle->engine->is_running()) {
        rc = ENTROPIC_ERROR_INVALID_STATE;
    } else if (!handle->engine->queue_user_message(message)) {
        rc = ENTROPIC_ERROR_QUEUE_FULL;
    }
    return rc;
}

/**
 * @brief Snapshot the mid-gen queue depth.
 * @return ENTROPIC_OK on success (depth 0 when the engine is not
 *        built), INVALID_HANDLE for a NULL handle, INVALID_ARGUMENT
 *        for a NULL count.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.10
 */
entropic_error_t entropic_user_message_queue_depth(
    entropic_handle_t handle, size_t* count) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!count) { return ENTROPIC_ERROR_INVALID_ARGUMENT; }
    *count = handle->engine
        ? handle->engine->user_message_queue_depth() : 0;
    return ENTROPIC_OK;
}

/**
 * @brief Drop all queued mid-gen user messages.
 * @return ENTROPIC_OK on success (a benign no-op before configure),
 *        ENTROPIC_ERROR_INVALID_HANDLE when handle is NULL.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.10
 */
entropic_error_t entropic_clear_user_message_queue(
    entropic_handle_t handle) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (handle->engine) {
        handle->engine->clear_user_message_queue();
    }
    return ENTROPIC_OK;
}

/**
 * @brief Register the queue-consumption observer.
 *
 * Stores on the handle so pre-configure registration is preserved,
 * then forwards to the engine if it exists. The engine member is the
 * source of truth at fire time — set_callbacks() shuffles in the
 * streaming path do not touch this slot.
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_INVALID_HANDLE when
 *        handle is NULL.
 * @req REQ-API-010
 * @req REQ-API-005
 * @version 2.1.10
 */
entropic_error_t entropic_set_queue_observer(
    entropic_handle_t handle,
    void (*observer)(const char*, size_t, void*),
    void* user_data) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    handle->queue_observer = observer;
    handle->queue_observer_data = user_data;
    if (handle->engine) {
        handle->engine->set_queue_observer(observer, user_data);
    }
    return ENTROPIC_OK;
}

// ── Conversation Context (v2.0.1) ────────────────────────────

/**
 * @brief Clear conversation history.
 *
 * gh#158 (v2.13.0): also releases the cleared session's per-session tool
 * state (read-before-write reads, todo list) — the model no longer holds
 * what it read, so a later write must read again.
 *
 * @param handle Engine handle returned by entropic_create.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @req REQ-LOOP-009
 * @version 2.13.0
 */
entropic_error_t entropic_context_clear(entropic_handle_t handle) {
    if (!handle || !handle->engine) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    const auto key = handle->engine->active_session_key();
    handle->engine->clear_conversation();
    entropic::release_session_tool_state(handle, key);
    return ENTROPIC_OK;
}

/**
 * @brief Get conversation as JSON array.
 * @param handle Engine handle returned by entropic_create.
 * @param messages_json Out-param: newly allocated JSON string (caller owns; free with entropic_free).
 * @return ENTROPIC_OK on success.
 * @req REQ-SAFE-001
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.12.0
 */
entropic_error_t entropic_context_get(
    entropic_handle_t handle, char** messages_json) {
    // gh#144 (v2.12.0): the !handle->engine leg is new — an unconfigured
    // handle has no engine, and this function dereferenced it. The siblings
    // entropic_context_clear and entropic_context_usage both guarded it;
    // this one and entropic_context_count did not. INVALID_HANDLE matches
    // those siblings' contract for an unconfigured handle.
    //
    // Ordering matters and is not the siblings': a NULL out-param on a
    // created-but-unconfigured handle must still report INVALID_ARGUMENT,
    // which v2.3.10 pinned. Folded into one exit for the returns <= 3 gate.
    if (!handle || !messages_json || !handle->engine) {
        return (handle != nullptr && messages_json == nullptr)
            ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    *messages_json = alloc_cstr(
        facade_json::serialize_messages(handle->engine->get_messages()));
    return ENTROPIC_OK;
}

static entropic_error_t run_session_with(
    entropic_handle_t handle, const char* session_key, const char* input,
    char** result_json, const std::function<std::vector<entropic::Message>()>& run);

/**
 * @brief Run a turn on a named session (gh#144, v2.12.0).
 *
 * The keyed sibling of entropic_run(). A NULL or empty `session_key` means
 * the default session, so this is exactly entropic_run() in that case.
 *
 * The key is OPAQUE — the engine never interprets it. Two callers that pass
 * the same string deliberately share a conversation; that choice belongs to
 * the consumer, which is the only party that knows what identifies a caller.
 *
 * Added as a NEW NAMED FUNCTION rather than by changing entropic_run's
 * signature, per REQ-ABI-001 and the entropic_run -> _streaming -> _messages
 * -> _as -> _batch lineage, none of which ever modified an existing one. It
 * is additive, so ENTROPIC_API_VERSION does NOT move.
 *
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param input User input.
 * @param result_json Out: JSON result (free with entropic_free).
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_ALREADY_RUNNING when a turn is
 *         already in flight on this handle.
 * @req REQ-API-009
 * @req REQ-LOOP-001
 *
 * v2.15.0 (gh#231): body shared with run_session_opts (run_session_with).
 * @version 2.15.0
 */
entropic_error_t entropic_run_session(
    entropic_handle_t handle,
    const char* session_key,
    const char* input,
    char** result_json) {
    return run_session_with(handle, session_key, input, result_json,
                            [&] { return handle->engine->run_turn(input); });
}

/**
 * @brief What is wrong with run_session_opts options, or "" (gh#231).
 * @param j Parsed options.
 * @return The problem, or "" when the shape is valid.
 * @utility
 * @version 2.15.0
 */
static std::string options_shape_error(const nlohmann::json& j) {
    const bool has_g = j.is_object() && j.contains("grammar");
    const bool has_s = j.is_object() && j.contains("json_schema");
    std::string err;
    if (has_g == has_s) {
        err = "options must hold exactly one of \"grammar\" or \"json_schema\"";
    } else if (has_g && !j["grammar"].is_string()) {
        err = "\"grammar\" must be a GBNF string";
    } else if (has_s && !j["json_schema"].is_object()) {
        err = "\"json_schema\" must be a JSON Schema object";
    }
    return err;
}

/**
 * @brief The grammar valid options name: given, or from the schema (gh#231).
 * @param j Options with a valid shape.
 * @param[out] gbnf The grammar.
 * @return "" on success, else the conversion error.
 * @utility
 * @version 2.15.0
 */
static std::string options_grammar(const nlohmann::json& j, std::string& gbnf) {
    std::string err;
    if (j.contains("grammar")) {
        gbnf = j["grammar"].get<std::string>();
    } else if (!entropic::json_schema_to_gbnf(j["json_schema"].dump(), gbnf, err)) {
        err = "json_schema could not be converted: " + err;
    }
    return err;
}

/**
 * @brief The grammar a run_session_opts call is bound to (gh#231, v2.15.0).
 *
 * Exactly one of {"grammar": GBNF string} or {"json_schema": object}; the
 * schema is converted (json_schema_to_gbnf). The result must be valid GBNF.
 *
 * @param h Handle (last_error is set on a refusal).
 * @param options_json Options JSON.
 * @param[out] gbnf The grammar.
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_INVALID_ARGUMENT.
 * @utility
 * @version 2.15.0
 */
static entropic_error_t grammar_from_options(entropic_handle_t h, const char* options_json,
                                             std::string& gbnf) {
    const auto j = options_json != nullptr
        ? nlohmann::json::parse(options_json, nullptr, false) : nlohmann::json{};
    std::string err = options_shape_error(j);
    if (err.empty()) { err = options_grammar(j, gbnf); }
    if (err.empty()) { err = entropic::GrammarRegistry::validate(gbnf); }
    if (!err.empty()) {
        h->last_error = "run_session_opts: " + err;
        s_log->error("{}", h->last_error);
    }
    return err.empty() ? ENTROPIC_OK : ENTROPIC_ERROR_INVALID_ARGUMENT;
}

/**
 * @brief Run a turn under options; a grammar makes it single-shot (gh#231). See header.
 * @param handle Engine handle.
 * @param session_key Session key.
 * @param input User input.
 * @param options_json {grammar} or {json_schema}.
 * @param result_json Out: JSON result.
 * @return ENTROPIC_OK, or the documented error.
 * @req REQ-INFER-008
 * @version 2.15.0
 */
entropic_error_t entropic_run_session_opts(
    entropic_handle_t handle,
    const char* session_key,
    const char* input,
    const char* options_json,
    char** result_json) {
    std::string gbnf;
    entropic_error_t rc = !handle ? ENTROPIC_ERROR_INVALID_HANDLE
        : (!input || !result_json) ? ENTROPIC_ERROR_INVALID_ARGUMENT
        : grammar_from_options(handle, options_json, gbnf);
    if (rc == ENTROPIC_OK) {
        rc = run_session_with(handle, session_key, input, result_json, [&] {
            return handle->engine->run_turn_with_grammar(input, gbnf);
        });
    }
    return rc;
}

/**
 * @brief The shared body of the run_session entry points (v2.15.0).
 *
 * Extracted from entropic_run_session so run_session_opts (gh#231) runs
 * under the same turn guard, error mapping and result serialization.
 *
 * @param handle Engine handle.
 * @param session_key Session key.
 * @param input User input (checked non-null).
 * @param result_json Out: JSON result.
 * @param run The engine call that runs the turn.
 * @return ENTROPIC_OK, or the run_session errors.
 * @utility
 * @version 2.15.0
 */
static entropic_error_t run_session_with(
    entropic_handle_t handle, const char* session_key, const char* input,
    char** result_json, const std::function<std::vector<entropic::Message>()>& run) {
    entropic::HandleTurnGuard turn(handle, session_key);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !input || !result_json || !handle->engine
        || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!input || !result_json) ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : !handle->engine ? ENTROPIC_ERROR_INVALID_STATE
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    handle->engine->set_active_session(session_key ? session_key : "");
    try {
        auto result = run();
        *result_json = alloc_cstr(
            facade_json::serialize_messages(result));
        if (handle->stream_observer != nullptr) {
            handle->stream_observer("", 0, handle->stream_observer_data);
        }
        return turn_outcome(handle);  // gh#209/#212
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_session: {}", handle->last_error);
        *result_json = nullptr;
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/**
 * @brief Run a turn on a named session under a named tier (gh#144).
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param tier_or_identity Tier to lock this call to.
 * @param input User input.
 * @param result_json Out: JSON result (free with entropic_free).
 * @return ENTROPIC_OK, ENTROPIC_ERROR_IDENTITY_NOT_FOUND for an unknown
 *         tier, or ENTROPIC_ERROR_ALREADY_RUNNING.
 * @req REQ-API-009
 * @req REQ-IDEN-001
 * @version 2.13.0
 */
entropic_error_t entropic_run_session_as(
    entropic_handle_t handle,
    const char* session_key,
    const char* tier_or_identity,
    const char* input,
    char** result_json) {
    entropic::HandleTurnGuard turn(handle, session_key);
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !tier_or_identity || !input || !result_json
        || !handle->engine || !turn.claim()) {
        return rc != ENTROPIC_OK ? rc
            : (!tier_or_identity || !input || !result_json)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : !handle->engine ? ENTROPIC_ERROR_INVALID_STATE
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    if (!handle->engine->has_tier(tier_or_identity)) {
        handle->last_error =
            std::string("unknown tier: ") + tier_or_identity;
        return ENTROPIC_ERROR_IDENTITY_NOT_FOUND;
    }
    handle->engine->set_active_session(session_key ? session_key : "");
    return run_as_inner(handle, tier_or_identity, input, result_json);
}

/**
 * @brief Validate a streaming session turn's arguments (gh#205).
 * @param handle Engine handle (orchestrator already checked).
 * @param tier Requested tier, or nullptr for a routed turn.
 * @param input User input.
 * @param on_token Token callback.
 * @return ENTROPIC_OK, or the first argument error.
 * @utility
 * @version 2.14.0
 */
static entropic_error_t check_stream_args(
    entropic_handle_t handle, const char* tier, const char* input,
    void (*on_token)(const char*, size_t, void*)) {
    entropic_error_t rc = ENTROPIC_OK;
    if (!input || !on_token || !handle->engine) {
        rc = ENTROPIC_ERROR_INVALID_ARGUMENT;
    } else if (tier != nullptr && !handle->engine->has_tier(tier)) {
        handle->last_error = std::string("unknown tier: ") + tier;
        rc = ENTROPIC_ERROR_IDENTITY_NOT_FOUND;
    }
    return rc;
}

/**
 * @brief Run one streaming turn on a claimed session (gh#144, gh#205).
 * @param handle Engine handle.
 * @param session_key Session key; NULL = default.
 * @param tier Tier to lock to, or "" to route.
 * @param input User input.
 * @param on_token Token callback.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional cancel flag.
 * @return ENTROPIC_OK, CANCELLED, or GENERATE_FAILED.
 * @utility
 * @version 2.14.5
 */
static entropic_error_t stream_session_turn(
    entropic_handle_t handle, const char* session_key, const std::string& tier,
    const char* input, void (*on_token)(const char*, size_t, void*),
    void* user_data, int* cancel_flag) {
    handle->engine->set_active_session(session_key ? session_key : "");
    try {
        int code = handle->engine->run_streaming(
            input, on_token, user_data, cancel_flag, tier);
        if (handle->stream_observer != nullptr) {
            handle->stream_observer("", 0, handle->stream_observer_data);
        }
        return code == 1 ? ENTROPIC_ERROR_CANCELLED : turn_outcome(handle);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("run_session_streaming: {}", handle->last_error);
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
}

/**
 * @brief Streaming turn on a named session, optionally under a tier.
 * @param handle Engine handle.
 * @param session_key Session key; NULL = default.
 * @param tier Tier to lock to, or nullptr to route.
 * @param input User input.
 * @param on_token Token callback.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional cancel flag.
 * @return As entropic_run_session_streaming_as().
 * @utility
 * @version 2.14.0
 */
static entropic_error_t run_session_streaming_impl(
    entropic_handle_t handle, const char* session_key, const char* tier,
    const char* input, void (*on_token)(const char*, size_t, void*),
    void* user_data, int* cancel_flag) {
    entropic::HandleTurnGuard turn(handle, session_key);
    auto rc = check_orchestrator(handle);
    if (rc == ENTROPIC_OK) { rc = check_stream_args(handle, tier, input, on_token); }
    if (rc == ENTROPIC_OK && !turn.claim()) { rc = ENTROPIC_ERROR_ALREADY_RUNNING; }
    if (rc == ENTROPIC_OK) {
        rc = stream_session_turn(handle, session_key, tier ? tier : "",
                                 input, on_token, user_data, cancel_flag);
    }
    return rc;
}

/**
 * @brief Streaming turn on a named session (gh#144, v2.12.0).
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param input User input.
 * @param on_token Per-token callback.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional cancel flag.
 * @return ENTROPIC_OK or ENTROPIC_ERROR_ALREADY_RUNNING.
 * @req REQ-API-009
 * @version 2.14.0
 */
entropic_error_t entropic_run_session_streaming(
    entropic_handle_t handle,
    const char* session_key,
    const char* input,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag) {
    return run_session_streaming_impl(handle, session_key, nullptr, input,
                                      on_token, user_data, cancel_flag);
}

/**
 * @brief Streaming turn on a named session under a named tier (gh#205).
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param tier_or_identity Tier to lock this turn to.
 * @param input User input.
 * @param on_token Per-token callback.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional cancel flag.
 * @return See entropic.h.
 * @req REQ-API-009
 * @req REQ-IDEN-001
 * @version 2.14.0
 */
entropic_error_t entropic_run_session_streaming_as(
    entropic_handle_t handle,
    const char* session_key,
    const char* tier_or_identity,
    const char* input,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag) {
    if (tier_or_identity == nullptr) { return ENTROPIC_ERROR_INVALID_ARGUMENT; }
    return run_session_streaming_impl(handle, session_key, tier_or_identity,
                                      input, on_token, user_data, cancel_flag);
}

/**
 * @brief Read one session's conversation as JSON (gh#144, v2.12.0).
 * @param handle Engine handle.
 * @param session_key Session to read; NULL or "" = default session.
 * @param messages_json Out: JSON array (free with entropic_free).
 * @return ENTROPIC_OK on success.
 * @req REQ-LOOP-001
 * @version 2.12.0
 */
entropic_error_t entropic_session_context_get(
    entropic_handle_t handle,
    const char* session_key,
    char** messages_json) {
    if (!handle || !messages_json || !handle->engine) {
        return (handle != nullptr && messages_json == nullptr)
            ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);
    *messages_json = alloc_cstr(facade_json::serialize_messages(
        handle->engine->messages_for(session_key ? session_key : "")));
    return ENTROPIC_OK;
}

/**
 * @brief Parse a restore payload into messages (gh#165, v2.13.0).
 *
 * Split out so `entropic_session_context_set` stays inside the knots
 * returns gate, and so the parse failure has exactly one spelling.
 *
 * @param handle Engine handle (for last_error).
 * @param messages_json Payload in the shape session_context_get emits.
 * @param[out] out Parsed messages.
 * @return true on success; false with handle->last_error set.
 * @utility
 * @version 2.13.0
 */
static bool parse_restore_payload(entropic_handle_t handle,
                                  const char* messages_json,
                                  std::vector<entropic::Message>& out) {
    try {
        out = entropic::parse_messages_json(messages_json);
        return true;
    } catch (const std::exception& e) {
        handle->last_error =
            std::string("session_context_set: malformed messages JSON: ")
            + e.what();
        s_log->error("{}", handle->last_error);
        return false;
    }
}

/**
 * @brief Parse, replace and invalidate for entropic_session_context_set.
 *
 * Runs no turn and touches no model. Refuses only the session that is
 * RUNNING; every other session stays mutable mid-run, because what must not
 * move under a turn is the conversation it appends to, not the handle.
 *
 * On success the session's resident KV is dropped, so the restored history
 * cannot decode against a prefix the conversation it replaced left behind,
 * and its per-session tool state (gh#158: read-before-write reads, todo
 * list) is released for the same reason.
 *
 * @param handle Engine handle (validated by the caller).
 * @param key Session to replace; "" = default.
 * @param messages_json JSON array of message objects.
 * @return ENTROPIC_OK, INVALID_ARGUMENT, or ALREADY_RUNNING.
 * @utility
 * @version 2.13.0 [reviewed]
 */
static entropic_error_t session_context_set_inner(
    entropic_handle_t handle,
    const std::string& key,
    const char* messages_json) {
    std::vector<entropic::Message> msgs;
    if (!parse_restore_payload(handle, messages_json, msgs)) {
        return ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    if (!handle->engine->set_session_messages(key, std::move(msgs))) {
        handle->last_error =
            "session_context_set: a run on session '" + key
            + "' is in flight";
        return ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    // Whatever the old conversation left resident is now a prefix of a
    // history that no longer exists. Warm-keep would still be correct (it
    // matches TOKENS, and re-decodes the divergent tail), but the gate is
    // token equality rather than conversation identity — so the restore is
    // made correct by construction instead of by that argument.
    if (handle->orchestrator) {
        handle->orchestrator->forget_session_kv(key);
    }
    // gh#158: the reads and todos that described the replaced history
    // describe nothing now.
    entropic::release_session_tool_state(handle, key);
    return ENTROPIC_OK;
}

/**
 * @brief Replace one session's conversation — see entropic.h (gh#165).
 *
 * Front validation only; the work is in session_context_set_inner, split
 * out for the knots returns gate.
 *
 * @param handle Engine handle.
 * @param session_key Session to replace; NULL = default.
 * @param messages_json JSON array of message objects.
 * @return ENTROPIC_OK, INVALID_ARGUMENT, or ALREADY_RUNNING.
 * @req REQ-LOOP-010
 * @version 2.13.0
 */
entropic_error_t entropic_session_context_set(
    entropic_handle_t handle,
    const char* session_key,
    const char* messages_json) {
    if (!handle || !handle->engine || !messages_json) {
        return (handle != nullptr && handle->engine != nullptr)
            ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);
    return session_context_set_inner(
        handle, session_key != nullptr ? session_key : "", messages_json);
}

/**
 * @brief Message count for one session (gh#144, v2.12.0).
 * @param handle Engine handle.
 * @param session_key Session to count; NULL or "" = default session.
 * @param count Out: message count.
 * @return ENTROPIC_OK on success.
 * @req REQ-LOOP-001
 * @version 2.12.0
 */
entropic_error_t entropic_session_context_count(
    entropic_handle_t handle,
    const char* session_key,
    size_t* count) {
    if (!handle || !count || !handle->engine) {
        return (handle != nullptr && count == nullptr)
            ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);
    *count = handle->engine->message_count_for(
        session_key ? session_key : "");
    return ENTROPIC_OK;
}

/**
 * @brief Clear one session's history, leaving others intact (gh#144).
 *
 * The unscoped entropic_context_clear wiped every caller's context, which is
 * why the issue observed it "is not isolation" — with two callers active
 * there was no ordering in which it was correct.
 *
 * gh#158 (v2.13.0): also releases that session's per-session tool state
 * (read-before-write reads, todo list), and only that session's.
 *
 * @param handle Engine handle.
 * @param session_key Session to clear; NULL or "" = default session.
 * @return ENTROPIC_OK on success.
 * @req REQ-LOOP-001
 * @req REQ-LOOP-009
 * @version 2.13.0
 */
entropic_error_t entropic_session_context_clear(
    entropic_handle_t handle,
    const char* session_key) {
    if (!handle || !handle->engine) {
        return ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);
    const std::string key = session_key ? session_key : "";
    handle->engine->clear_conversation_for(key);
    entropic::release_session_tool_state(handle, key);
    return ENTROPIC_OK;
}

/**
 * @brief Forget a session entirely (gh#144, v2.12.0).
 *
 * gh#158 (v2.13.0): also releases that session's per-session tool state
 * (read-before-write reads, todo list), so dropped sessions leave nothing
 * behind on the servers.
 *
 * @param handle Engine handle.
 * @param session_key Session to drop; "" is cleared rather than erased.
 * @return ENTROPIC_OK on success.
 * @req REQ-LOOP-001
 * @req REQ-LOOP-009
 * @version 2.13.0
 */
entropic_error_t entropic_session_drop(
    entropic_handle_t handle,
    const char* session_key) {
    if (!handle || !handle->engine) {
        return ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);
    const std::string key = session_key ? session_key : "";
    handle->engine->drop_session(key);
    entropic::release_session_tool_state(handle, key);
    return ENTROPIC_OK;
}

/**
 * @brief List the sessions this handle holds (gh#144, v2.12.0).
 *
 * Feeds the bridge's status tool so an operator can see which callers the
 * host is serving, and is what every session test asserts against.
 *
 * @param handle Engine handle.
 * @param sessions_json Out: JSON array of {key, messages}
 *                      (free with entropic_free).
 * @return ENTROPIC_OK on success.
 * @req REQ-LOOP-001
 * @version 2.12.0
 */
entropic_error_t entropic_session_list(
    entropic_handle_t handle,
    char** sessions_json) {
    if (!handle || !sessions_json || !handle->engine) {
        return (handle != nullptr && sessions_json == nullptr)
            ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_INVALID_HANDLE;
    }
    entropic::HandleApiLock lock(handle);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& key : handle->engine->session_keys()) {
        arr.push_back({{"key", key},
                       {"messages", handle->engine->message_count_for(key)}});
    }
    *sessions_json = alloc_cstr(arr.dump());
    return ENTROPIC_OK;
}

/**
 * @brief Get conversation message count.
 * @param handle Engine handle returned by entropic_create.
 * @param count Out-param: receives the token count.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.12.0
 */
entropic_error_t entropic_context_count(
    entropic_handle_t handle, size_t* count) {
    // gh#144 (v2.12.0): see entropic_context_get — same missing engine
    // guard, same ordering constraint, same single-exit fold.
    if (!handle || !count || !handle->engine) {
        return (handle != nullptr && count == nullptr)
            ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_INVALID_HANDLE;
    }
    *count = handle->engine->message_count();
    return ENTROPIC_OK;
}

/**
 * @brief Convert a JSON Schema to GBNF (gh#231). See header.
 * @param schema_json Schema JSON text.
 * @param gbnf Output (malloc'd).
 * @return ENTROPIC_OK, or the documented error.
 * @req REQ-API-005
 * @version 2.15.0
 */
entropic_error_t entropic_json_schema_to_gbnf(const char* schema_json,
                                              char** gbnf) {
    if (schema_json == nullptr || gbnf == nullptr) {
        return ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    std::string out;
    std::string why;
    entropic_error_t rc = ENTROPIC_ERROR_INVALID_CONFIG;
    if (entropic::json_schema_to_gbnf(schema_json, out, why)) {
        *gbnf = alloc_cstr(out.c_str());
        rc = ENTROPIC_OK;
    } else {
        s_log->error("entropic_json_schema_to_gbnf: {}", why);
    }
    return rc;
}

/**
 * @brief One session's context-window pressure (gh#230). See header.
 * @param handle Engine handle.
 * @param session_key Session ("" or NULL = default).
 * @param tokens_used Output.
 * @param capacity Output.
 * @return ENTROPIC_OK, or the documented error.
 * @req REQ-API-005
 * @version 2.15.0
 */
entropic_error_t entropic_session_context_usage(
    entropic_handle_t handle,
    const char* session_key,
    size_t* tokens_used,
    size_t* capacity) {
    if (!handle || !handle->engine) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!tokens_used || !capacity) { return ENTROPIC_ERROR_INVALID_ARGUMENT; }
    entropic::HandleApiLock lock(handle);
    auto [used, max] = handle->engine->context_usage(
        handle->engine->messages_for(session_key ? session_key : ""));
    *tokens_used = static_cast<size_t>(used);
    *capacity = static_cast<size_t>(max);
    return max > 0 ? ENTROPIC_OK : ENTROPIC_ERROR_INVALID_STATE;
}

/**
 * @brief Read current context-window pressure (gh#39, v2.1.8).
 *
 * Mirrors the `Context: N/M tokens (P%)` line emitted by
 * core.context_manager. Reads from the engine's existing
 * `context_usage(messages)` helper against the current conversation.
 *
 * @param handle Engine handle.
 * @param tokens_used Out-param: tokens in the current conversation.
 * @param capacity Out-param: active tier's configured context_length.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.8
 */
entropic_error_t entropic_context_usage(
    entropic_handle_t handle,
    size_t* tokens_used,
    size_t* capacity) {
    if (!handle || !handle->engine) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!tokens_used || !capacity) { return ENTROPIC_ERROR_INVALID_ARGUMENT; }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    auto [used, max] = handle->engine->context_usage(
        handle->engine->get_messages());
    *tokens_used = static_cast<size_t>(used);
    *capacity = static_cast<size_t>(max);
    return max > 0 ? ENTROPIC_OK : ENTROPIC_ERROR_INVALID_STATE;
}

/**
 * @brief What a tier's saved KV state must have been written by (gh#146).
 * @param handle Engine handle.
 * @param tier_name Tier.
 * @return The identity; model is "" for an unknown tier or unreadable GGUF.
 * @req REQ-INFER-024
 * @version 2.14.8
 */
static entropic::StateIdentity tier_state_identity(entropic_handle_t handle,
                                                   const char* tier_name) {
    entropic::StateIdentity id;
    id.llama_revision = CONFIG_ENTROPIC_LLAMA_REVISION;
    auto it = handle->config.models.tiers.find(tier_name);
    if (it != handle->config.models.tiers.end()) {
        id.model = entropic::gguf_identity_digest(it->second.path.string());
        id.cache_type_k = it->second.cache_type_k;
        id.cache_type_v = it->second.cache_type_v;
    }
    return id;
}

/**
 * @brief Save tier's KV cache to file body (gh#23 v2.3.25).
 *
 * v2.14.8 (gh#146): the file starts with a header naming the model,
 * llama.cpp revision and cache types (state_header.h).
 *
 * @utility
 * @version 2.14.8
 */
static entropic_error_t do_state_save(
    entropic_handle_t handle, const char* tier_name, const char* path) {
    if (!handle->orchestrator) { return ENTROPIC_ERROR_INVALID_STATE; }
    auto* backend = require_ready_backend(handle, tier_name);
    std::vector<uint8_t> buf;
    if (!backend->save_state(0, buf)) { return ENTROPIC_ERROR_INTERNAL; }
    auto blob = entropic::state_header_bytes(
        tier_state_identity(handle, tier_name));
    blob.insert(blob.end(), buf.begin(), buf.end());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    bool ok = out.is_open()
        && out.write(reinterpret_cast<const char*>(blob.data()),
                     static_cast<std::streamsize>(blob.size())).good();
    return ok ? ENTROPIC_OK : ENTROPIC_ERROR_IO;
}

/**
 * @brief Save a tier's KV cache to a file (gh#23 v2.3.25, MVP item 13).
 * @return ENTROPIC_OK on success.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.13.0
 */
entropic_error_t entropic_state_save(
    entropic_handle_t handle,
    const char* tier_name,
    const char* path) {
    // gh#157: this may now LOAD the tier's model. Claim the turn so the
    // load cannot land in the middle of a generation on another thread.
    entropic::HandleTurnGuard turn(handle);
    if (!handle || !tier_name || !path
        || (handle->engine != nullptr && !turn.claim())) {
        return !handle ? ENTROPIC_ERROR_INVALID_HANDLE
            : (!tier_name || !path) ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    entropic::HandleApiLock lock(handle);
    return c_api_try(handle,
        [&]() { return do_state_save(handle, tier_name, path); });
}

/**
 * @brief Load tier's KV cache from file body (gh#23 v2.3.25).
 * @utility
 * @version 2.3.25
 */
/**
 * @brief Read the entire contents of `path` into `out_buf`.
 * @return true on success (file exists, non-empty, read fully).
 * @utility
 * @version 2.3.25
 */
static bool read_state_file(const char* path, std::vector<uint8_t>& out_buf) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) { return false; }
    auto sz = static_cast<std::streamsize>(in.tellg());
    if (sz <= 0) { return false; }
    in.seekg(0, std::ios::beg);
    out_buf.resize(static_cast<size_t>(sz));
    return static_cast<bool>(
        in.read(reinterpret_cast<char*>(out_buf.data()), sz));
}

/**
 * @brief Why a saved state cannot be loaded into a tier, or "" (gh#146).
 * @param handle Engine handle.
 * @param tier_name Tier.
 * @param buf The whole file.
 * @param[out] payload_at Offset of the llama.cpp state.
 * @return "" when the header matches the tier; otherwise the reason.
 * @req REQ-INFER-024
 * @version 2.14.8
 */
static std::string state_load_refusal(entropic_handle_t handle,
                                      const char* tier_name,
                                      const std::vector<uint8_t>& buf,
                                      size_t& payload_at) {
    entropic::StateIdentity got;
    std::string err = entropic::read_state_header(buf, got, payload_at);
    if (err.empty()) {
        err = entropic::state_identity_mismatch(
            tier_state_identity(handle, tier_name), got);
    }
    return err;
}

/**
 * @brief Load tier's KV cache from file body (gh#23 v2.3.25).
 *
 * v2.14.8 (gh#146): the header is checked BEFORE the tier's model is
 * needed, so a stale or foreign blob is refused with
 * ENTROPIC_ERROR_STATE_INCOMPATIBLE and last_error naming the field,
 * without loading anything.
 *
 * @utility
 * @version 2.14.8
 */
static entropic_error_t do_state_load(
    entropic_handle_t handle, const char* tier_name, const char* path) {
    if (!handle->orchestrator) { return ENTROPIC_ERROR_INVALID_STATE; }
    std::vector<uint8_t> buf;
    if (!read_state_file(path, buf)) { return ENTROPIC_ERROR_IO; }
    size_t at = 0;
    const std::string refusal = state_load_refusal(handle, tier_name, buf, at);
    entropic_error_t rc = ENTROPIC_ERROR_STATE_INCOMPATIBLE;
    if (refusal.empty()) {
        auto* backend = require_ready_backend(handle, tier_name);
        const std::vector<uint8_t> payload(
            buf.begin() + static_cast<long>(at), buf.end());
        rc = backend->restore_state(0, payload) ? ENTROPIC_OK
                                                : ENTROPIC_ERROR_INTERNAL;
    } else {
        handle->last_error = refusal;
        s_log->error("entropic_state_load('{}', '{}'): {}", tier_name, path,
                     refusal);
    }
    return rc;
}

/**
 * @brief Restore a tier's KV cache from a file (gh#23 v2.3.25).
 * @return ENTROPIC_OK on success.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.13.0
 */
entropic_error_t entropic_state_load(
    entropic_handle_t handle,
    const char* tier_name,
    const char* path) {
    // gh#157: may load the tier's model — see entropic_state_save.
    entropic::HandleTurnGuard turn(handle);
    if (!handle || !tier_name || !path
        || (handle->engine != nullptr && !turn.claim())) {
        return !handle ? ENTROPIC_ERROR_INVALID_HANDLE
            : (!tier_name || !path) ? ENTROPIC_ERROR_INVALID_ARGUMENT
            : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    entropic::HandleApiLock lock(handle);
    return c_api_try(handle,
        [&]() { return do_state_load(handle, tier_name, path); });
}

/**
 * @brief Get loop metrics as JSON (flat + per_tier).
 *
 * Reuses the state-provider sp_get_metrics builder so handle_status
 * and the entropic.inspect tool return the same shape. (P2-15
 * follow-up, 2.0.6-rc16.2)
 *
 * @param handle Engine handle.
 * @param[out] out Output JSON; caller frees via entropic_free.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.0.6-rc16.2
 */
entropic_error_t entropic_metrics_json(
    entropic_handle_t handle, char** out) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!out) { return ENTROPIC_ERROR_INVALID_ARGUMENT; }
    *out = sp_get_metrics(handle);
    return ENTROPIC_OK;
}

// ── LoRA Adapter APIs (v1.9.2 → v2.0.0) ────────────────────

/**
 * @brief Body of entropic_adapter_load — resolve the tier, make its model
 *        resident, load the adapter against it (gh#157).
 * @param handle Engine handle (configured, orchestrator present).
 * @param adapter_name Unique adapter identifier.
 * @param adapter_path Path to the adapter GGUF.
 * @param base_model_path Model path identifying the owning tier.
 * @param scale LoRA scale.
 * @return ENTROPIC_OK, or ENTROPIC_ERROR_ADAPTER_LOAD_FAILED.
 * @throws std::runtime_error when the path names no tier, or its model
 *         cannot be made resident.
 * @utility
 * @version 2.13.0
 */
static entropic_error_t do_adapter_load(
    entropic_handle_t handle, const char* adapter_name,
    const char* adapter_path, const char* base_model_path, float scale)
{
    auto tier = handle->config.models.find_tier_by_path(base_model_path);
    if (tier.empty()) {
        throw std::runtime_error("no tier for model: "
            + std::string(base_model_path));
    }
    // gh#157: load the base model if it is not resident, rather than
    // returning INTERNAL "backend not ready" — which is what a deferred
    // (or released, gh#164) tier looks like.
    auto* base = handle->orchestrator->ensure_model(tier);
    auto* llama = dynamic_cast<entropic::LlamaCppBackend*>(base);
    if (!llama || !llama->llama_model_ptr()) {
        throw std::runtime_error("backend not ready for tier: " + tier);
    }
    bool ok = handle->orchestrator->adapter_manager().load(
        adapter_name, adapter_path, llama->llama_model_ptr(), scale);
    return ok ? ENTROPIC_OK : ENTROPIC_ERROR_ADAPTER_LOAD_FAILED;
}

/**
 * @brief Load a LoRA adapter into RAM.
 *
 * Requires a configured engine. The adapter_manager needs llama_model*
 * pointers that are only available from a loaded backend, so this resolves
 * `base_model_path` to a tier and — since gh#157 (v2.13.0) — LOADS that
 * tier's model if it is not resident, instead of failing with
 * "backend not ready". Claims the handle's turn, so the load cannot land
 * mid-generation.
 *
 * @param handle Engine handle.
 * @param adapter_name Unique adapter identifier.
 * @param adapter_path Path to the adapter GGUF.
 * @param base_model_path Model path identifying the owning tier.
 * @param scale LoRA scale.
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_ALREADY_RUNNING when a
 *         turn is in flight, else an error code.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.13.0
 */
entropic_error_t entropic_adapter_load(
    entropic_handle_t handle,
    const char* adapter_name,
    const char* adapter_path,
    const char* base_model_path,
    float scale)
{
    auto rc = check_orchestrator(handle);
    // gh#157: may load the base model — claim the turn first.
    entropic::HandleTurnGuard turn(handle);
    if (rc != ENTROPIC_OK || !adapter_name || !adapter_path
        || !base_model_path
        || (handle->engine != nullptr && !turn.claim())) {
        return rc != ENTROPIC_OK ? rc
            : (!adapter_name || !adapter_path || !base_model_path)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
                : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
    return c_api_try(handle, [&]() {
        return do_adapter_load(handle, adapter_name, adapter_path,
                               base_model_path, scale);
    });
}

/**
 * @brief Unload a LoRA adapter.
 *
 * Adapter unload requires llama_context* for deactivation if HOT.
 * The C API cannot safely provide this — use tier-based adapter
 * configuration for lifecycle management.
 *
 * @return ENTROPIC_OK on success, error code on failure.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_adapter_unload(
    entropic_handle_t handle,
    const char* adapter_name)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !adapter_name) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        auto& mgr = handle->orchestrator->adapter_manager();
        auto info = mgr.info(adapter_name);
        if (info.state == entropic::AdapterState::COLD) {
            throw std::runtime_error("adapter not loaded: "
                + std::string(adapter_name));
        }
        auto tier = handle->orchestrator->last_used_tier();
        auto* base = handle->orchestrator->get_backend(tier);
        auto* llama = dynamic_cast<entropic::LlamaCppBackend*>(base);
        mgr.unload(adapter_name, llama ? llama->llama_context_ptr() : nullptr);
        return ENTROPIC_OK;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        return ENTROPIC_ERROR_INTERNAL;
    }
}

/**
 * @brief Swap active LoRA adapter.
 *
 * Adapter swap requires llama_context* for activation/deactivation.
 * The C API cannot safely provide this — use tier-based adapter
 * configuration for lifecycle management.
 *
 * @return ENTROPIC_OK on success, error code on failure.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_adapter_swap(
    entropic_handle_t handle,
    const char* adapter_name)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !adapter_name) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        auto tier = handle->orchestrator->last_used_tier();
        auto* base = handle->orchestrator->get_backend(tier);
        auto* llama = dynamic_cast<entropic::LlamaCppBackend*>(base);
        if (!llama || !llama->llama_context_ptr()) {
            throw std::runtime_error("no active llama context for swap");
        }
        bool ok = handle->orchestrator->adapter_manager().swap(
            adapter_name, llama->llama_context_ptr());
        return ok ? ENTROPIC_OK : ENTROPIC_ERROR_ADAPTER_SWAP_FAILED;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        return ENTROPIC_ERROR_INTERNAL;
    }
}

/**
 * @brief Query adapter lifecycle state.
 *
 * Returns the AdapterState as an integer: 0=COLD, 1=WARM, 2=HOT.
 * Returns -1 if the handle is invalid or adapter name not found.
 *
 * @return AdapterState as int, or -1 on error.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
int entropic_adapter_state(
    entropic_handle_t handle,
    const char* adapter_name)
{
    if (!handle || !handle->configured.load()
        || !handle->orchestrator || !adapter_name) {
        return -1;
    }
    try {
        auto st = handle->orchestrator->adapter_manager().state(adapter_name);
        return static_cast<int>(st);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("adapter_state: {}", handle->last_error);
        return -1;
    }
}

/**
 * @brief Get adapter info as JSON string.
 *
 * Returns a JSON object with name, state, scale, ram_bytes, path,
 * tier_name, and base_model_path. Caller frees with entropic_free().
 *
 * @return JSON string (caller frees), or NULL on error.
 * @req REQ-INFER-023
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_adapter_info(
    entropic_handle_t handle,
    const char* adapter_name)
{
    if (!handle || !handle->configured.load()
        || !handle->orchestrator || !adapter_name) {
        return nullptr;
    }
    try {
        auto ai = handle->orchestrator->adapter_manager().info(adapter_name);
        return alloc_cstr(
            facade_json::serialize_adapter_info(ai).c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("adapter_info: {}", handle->last_error);
        return nullptr;
    }
}

/**
 * @brief List all known adapters as a JSON array.
 *
 * Returns a JSON array of objects, each with name, state, scale,
 * and tier_name. Caller frees with entropic_free().
 *
 * @return JSON array string (caller frees), or NULL on error.
 * @req REQ-INFER-023
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_adapter_list(entropic_handle_t handle)
{
    if (!handle || !handle->configured.load() || !handle->orchestrator) {
        return nullptr;
    }
    try {
        auto adapters = handle->orchestrator->adapter_manager().list_adapters();
        return alloc_cstr(
            facade_json::serialize_adapter_list(adapters).c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("adapter_list: {}", handle->last_error);
        return nullptr;
    }
}

// ── Grammar Registry APIs (v1.9.3 → v2.0.0) ────────────────

/**
 * @brief Register a grammar by key with GBNF content.
 *
 * Delegates to GrammarRegistry::register_grammar(). The grammar is
 * validated on registration; invalid grammars are still stored with
 * error metadata.
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_ALREADY_EXISTS if
 *         key already registered.
 * @req REQ-INFER-007
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_grammar_register(
    entropic_handle_t handle,
    const char* key,
    const char* gbnf_content)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !key || !gbnf_content) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        bool ok = handle->orchestrator->grammar_registry()
            .register_grammar(key, gbnf_content);
        s_log->info("grammar_register: key={} ok={}", key, ok);
        return ok ? ENTROPIC_OK : ENTROPIC_ERROR_ALREADY_EXISTS;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("grammar_register: {}", handle->last_error);
        return ENTROPIC_ERROR_INTERNAL;
    }
}

/**
 * @brief Register a grammar from a GBNF file.
 *
 * Delegates to GrammarRegistry::register_from_file(). File is read,
 * validated, and stored under the given key.
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_IO if file unreadable,
 *         ENTROPIC_ERROR_ALREADY_EXISTS if key exists.
 * @req REQ-INFER-007
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_grammar_register_file(
    entropic_handle_t handle,
    const char* key,
    const char* path)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !key || !path) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        bool ok = handle->orchestrator->grammar_registry()
            .register_from_file(key, path);
        s_log->info("grammar_register_file: key={} ok={}", key, ok);
        return ok ? ENTROPIC_OK : ENTROPIC_ERROR_IO;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("grammar_register_file: {}", handle->last_error);
        return ENTROPIC_ERROR_INTERNAL;
    }
}

/**
 * @brief Remove a grammar from the registry.
 *
 * Delegates to GrammarRegistry::deregister(). Bundled grammars can
 * also be removed (allows overriding defaults).
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_GRAMMAR_NOT_FOUND
 *         if key not registered.
 * @req REQ-INFER-007
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_grammar_deregister(
    entropic_handle_t handle,
    const char* key)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !key) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        bool ok = handle->orchestrator->grammar_registry().deregister(key);
        s_log->info("grammar_deregister: key={} ok={}", key, ok);
        return ok ? ENTROPIC_OK : ENTROPIC_ERROR_GRAMMAR_NOT_FOUND;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("grammar_deregister: {}", handle->last_error);
        return ENTROPIC_ERROR_INTERNAL;
    }
}

/**
 * @brief Get grammar GBNF content by key.
 *
 * Returns the raw GBNF content string for the named grammar.
 * Caller frees with entropic_free().
 *
 * @return GBNF string (caller frees), or NULL if not found.
 * @req REQ-INFER-007
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_grammar_get(
    entropic_handle_t handle,
    const char* key)
{
    if (!handle || !handle->configured.load()
        || !handle->orchestrator || !key) {
        return nullptr;
    }
    try {
        auto content = handle->orchestrator->grammar_registry().get(key);
        return content.empty() ? nullptr : alloc_cstr(content.c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("grammar_get: {}", handle->last_error);
        return nullptr;
    }
}

/**
 * @brief Validate a GBNF grammar string without registering.
 *
 * Stateless validation — does not require a handle or loaded model.
 * Delegates to GrammarRegistry::validate().
 *
 * @return NULL if valid; error description string (caller frees) if
 *         invalid.
 * @req REQ-INFER-007
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_grammar_validate(const char* gbnf_content) {
    if (!gbnf_content) { return alloc_cstr("null input"); }
    try {
        auto err = entropic::GrammarRegistry::validate(gbnf_content);
        return err.empty() ? nullptr : alloc_cstr(err.c_str());
    } catch (const std::exception& e) {
        return alloc_cstr(e.what());
    }
}

/**
 * @brief List all registered grammars as a JSON array.
 *
 * Returns metadata for each grammar: key, source, validated flag,
 * and error string. Content is omitted for efficiency. Caller frees
 * with entropic_free().
 *
 * @return JSON array string (caller frees), or NULL on error.
 * @req REQ-INFER-007
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_grammar_list(entropic_handle_t handle)
{
    if (!handle || !handle->configured.load() || !handle->orchestrator) {
        return nullptr;
    }
    try {
        auto entries = handle->orchestrator->grammar_registry().list();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& e : entries) {
            arr.push_back({{"key", e.key},
                           {"source", e.source},
                           {"validated", e.validated},
                           {"error", e.error}});
        }
        return alloc_cstr(arr.dump().c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("grammar_list: {}", handle->last_error);
        return nullptr;
    }
}

// ── GPU Resource Profile APIs (v1.9.7 → v2.0.0) ─────────────

/**
 * @brief Register a custom GPU resource profile from JSON.
 *
 * Parses the JSON string into a GPUResourceProfile and delegates to
 * ProfileRegistry::register_profile(). Required JSON fields: "name".
 * Optional: "n_batch", "n_threads", "n_threads_batch", "description".
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_ALREADY_EXISTS if
 *         name exists, ENTROPIC_ERROR_INVALID_ARGUMENT on parse error.
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_profile_register(
    entropic_handle_t handle,
    const char* profile_json)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !profile_json) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        auto j = nlohmann::json::parse(profile_json);
        entropic::GPUResourceProfile p;
        p.name = j.value("name", "");
        if (p.name.empty()) { throw std::invalid_argument("missing 'name'"); }
        p.n_batch = j.value("n_batch", 512);
        p.n_threads = j.value("n_threads", 0);
        p.n_threads_batch = j.value("n_threads_batch", 0);
        p.description = j.value("description", "");
        bool ok = handle->orchestrator->profile_registry()
            .register_profile(p);
        s_log->info("profile_register: name={} ok={}", p.name, ok);
        return ok ? ENTROPIC_OK : ENTROPIC_ERROR_ALREADY_EXISTS;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("profile_register: {}", handle->last_error);
        return ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
}

/**
 * @brief Remove a GPU resource profile by name.
 *
 * Delegates to ProfileRegistry::deregister(). Bundled profiles can
 * be removed.
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_PROFILE_NOT_FOUND
 *         if name not registered.
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
entropic_error_t entropic_profile_deregister(
    entropic_handle_t handle,
    const char* name)
{
    auto rc = check_orchestrator(handle);
    if (rc != ENTROPIC_OK || !name) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        bool ok = handle->orchestrator->profile_registry().deregister(name);
        s_log->info("profile_deregister: name={} ok={}", name, ok);
        return ok ? ENTROPIC_OK : ENTROPIC_ERROR_PROFILE_NOT_FOUND;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("profile_deregister: {}", handle->last_error);
        return ENTROPIC_ERROR_INTERNAL;
    }
}

/**
 * @brief Get a GPU resource profile by name as JSON.
 *
 * Returns the profile as a JSON object with name, n_batch, n_threads,
 * n_threads_batch, and description. Falls back to "balanced" if name
 * not found (see ProfileRegistry::get). Caller frees with
 * entropic_free().
 *
 * @return JSON string (caller frees), or NULL on error.
 * @req REQ-INFER-019
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_profile_get(
    entropic_handle_t handle,
    const char* name)
{
    if (!handle || !handle->configured.load()
        || !handle->orchestrator || !name) {
        return nullptr;
    }
    try {
        auto p = handle->orchestrator->profile_registry().get(name);
        nlohmann::json j;
        j["name"] = p.name;
        j["n_batch"] = p.n_batch;
        j["n_threads"] = p.n_threads;
        j["n_threads_batch"] = p.n_threads_batch;
        j["description"] = p.description;
        return alloc_cstr(j.dump().c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("profile_get: {}", handle->last_error);
        return nullptr;
    }
}

/**
 * @brief List all registered profile names as a JSON array.
 *
 * Returns a sorted JSON array of profile name strings. Caller frees
 * with entropic_free().
 *
 * @return JSON array string (caller frees), or NULL on error.
 * @req REQ-INFER-019
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_profile_list(entropic_handle_t handle)
{
    if (!handle || !handle->configured.load() || !handle->orchestrator) {
        return nullptr;
    }
    try {
        auto names = handle->orchestrator->profile_registry().list();
        nlohmann::json arr = nlohmann::json(names);
        return alloc_cstr(arr.dump().c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("profile_list: {}", handle->last_error);
        return nullptr;
    }
}

// ── Throughput Query APIs (v1.9.7 → v2.0.0) ─────────────────

/**
 * @brief Get EWMA throughput estimate in tokens per second.
 *
 * Delegates to ThroughputTracker::tok_per_sec(). Returns the
 * smoothed estimate from recent generations. model_path is accepted
 * for API compatibility but the orchestrator tracks a single global
 * throughput (one tracker, not per-model).
 *
 * @return Tokens per second estimate, or 0.0 on error/no data.
 * @req REQ-INFER-021
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
double entropic_throughput_tok_per_sec(
    entropic_handle_t handle,
    const char* model_path)
{
    (void)model_path;
    if (!handle || !handle->configured.load() || !handle->orchestrator) {
        return 0.0;
    }
    try {
        return handle->orchestrator->throughput_tracker().tok_per_sec();
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("throughput_tok_per_sec: {}", handle->last_error);
        return 0.0;
    }
}

/**
 * @brief Reset throughput tracking data.
 *
 * Clears all recorded samples. model_path is accepted for API
 * compatibility but the orchestrator tracks a single global throughput.
 *
 * @param handle Engine handle returned by entropic_create.
 * @param model_path Path or registry key identifying the model whose throughput should be reset.
 * @req REQ-INFER-021
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.0
 */
void entropic_throughput_reset(
    entropic_handle_t handle,
    const char* model_path)
{
    (void)model_path;
    if (!handle || !handle->configured.load() || !handle->orchestrator) {
        return;
    }
    try {
        handle->orchestrator->throughput_tracker().reset();
        s_log->info("throughput_reset: data cleared");
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("throughput_reset: {}", handle->last_error);
    }
}

// ── MCP Authorization APIs (v1.9.4 → v2.0.0) ────────────────

/**
 * @brief Grant an MCP tool key to an identity.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_grant_mcp_key(
    entropic_handle_t handle,
    const char* identity_name,
    const char* pattern,
    entropic_mcp_access_level_t level)
{
    auto rc = check_mcp_auth(handle);
    if (rc != ENTROPIC_OK || !identity_name || !pattern) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    auto lvl = static_cast<entropic::MCPAccessLevel>(level);
    return handle->mcp_auth->grant(identity_name, pattern, lvl);
}

/**
 * @brief Revoke an MCP tool key from an identity.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_revoke_mcp_key(
    entropic_handle_t handle,
    const char* identity_name,
    const char* pattern)
{
    auto rc = check_mcp_auth(handle);
    if (rc != ENTROPIC_OK || !identity_name || !pattern) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    return handle->mcp_auth->revoke(identity_name, pattern);
}

/**
 * @brief Check MCP key authorization for an identity.
 *
 * @return 1 if authorized, 0 if denied, -1 on error.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 2.0.0
 */
int entropic_check_mcp_key(
    entropic_handle_t handle,
    const char* identity_name,
    const char* tool_name,
    entropic_mcp_access_level_t level)
{
    if (!handle || !handle->configured.load()
        || !handle->mcp_auth || !identity_name || !tool_name) {
        return -1;
    }
    auto lvl = static_cast<entropic::MCPAccessLevel>(level);
    return handle->mcp_auth->check_access(identity_name, tool_name, lvl) ? 1 : 0;
}

/**
 * @brief List MCP keys for an identity as JSON array.
 *
 * @return JSON array string (caller frees), or NULL on error.
 * @req REQ-MCP-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_list_mcp_keys(
    entropic_handle_t handle,
    const char* identity_name)
{
    if (!handle || !handle->configured.load()
        || !handle->mcp_auth || !identity_name) {
        return nullptr;
    }
    try {
        auto keys = handle->mcp_auth->list_keys(identity_name);
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& k : keys) {
            arr.push_back({{"pattern", k.tool_pattern},
                           {"level", static_cast<int>(k.level)}});
        }
        return alloc_cstr(arr.dump().c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        return nullptr;
    }
}

/**
 * @brief Grant a key from one identity to another.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_grant_mcp_key_from(
    entropic_handle_t handle,
    const char* granter,
    const char* grantee,
    const char* pattern,
    entropic_mcp_access_level_t level)
{
    auto rc = check_mcp_auth(handle);
    if (rc != ENTROPIC_OK || !granter || !grantee || !pattern) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    auto lvl = static_cast<entropic::MCPAccessLevel>(level);
    return handle->mcp_auth->grant_from(granter, grantee, pattern, lvl);
}

/**
 * @brief Serialize all identity key sets to JSON.
 *
 * @return JSON string (caller frees), or NULL on error.
 * @req REQ-MCP-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_serialize_mcp_keys(entropic_handle_t handle)
{
    if (!handle || !handle->configured.load() || !handle->mcp_auth) {
        return nullptr;
    }
    try {
        auto json = handle->mcp_auth->serialize_all();
        return alloc_cstr(json.c_str());
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        return nullptr;
    }
}

/**
 * @brief Deserialize all identity key sets from JSON.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_deserialize_mcp_keys(
    entropic_handle_t handle,
    const char* json)
{
    auto rc = check_mcp_auth(handle);
    if (rc != ENTROPIC_OK || !json) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    bool ok = handle->mcp_auth->deserialize_all(json);
    return ok ? ENTROPIC_OK : ENTROPIC_ERROR_INVALID_CONFIG;
}

// ── Dynamic Identity Management APIs (v1.9.6 → v2.0.0) ──────

/**
 * @brief Register (or report) a dynamic identity after create/update.
 *
 * gh#225 (v2.14.7): run_as gates on AgentEngine::has_tier, which only knew
 * the tiers registered at configure, so a created identity could never be
 * run. On success the identity's context goes to the engine; on a refusal
 * the reason goes to last_error and the log.
 *
 * @param h Engine handle.
 * @param cfg The identity just created or updated.
 * @param rc Result of the create/update.
 * @param err Parse refusal ("" when the JSON was accepted).
 * @req REQ-IDEN-002
 * @version 2.14.7
 */
static void register_dynamic_identity(entropic_handle_t h,
                                      const entropic::IdentityConfig& cfg,
                                      entropic_error_t rc,
                                      const std::string& err) {
    if (!err.empty()) {
        h->last_error = err;
        s_log->error("identity '{}' refused: {}", cfg.name, err);
    } else if (rc == ENTROPIC_OK && h->engine) {
        h->engine->set_tier_info(cfg.name,
            entropic::facade::child_info_for_identity(
                cfg, h->shared_prompt_prefix));
        s_log->info("identity '{}' registered with the engine; it runs on "
                    "fallback tier '{}'", cfg.name,
                    h->config.routing.fallback_tier);
    }
}

/**
 * @brief Create a dynamic identity from JSON config.
 *
 * v2.14.7 (gh#225): parses every accepted field, refuses the sampling and
 * model fields by name, and registers the identity with the engine.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.14.7
 */
entropic_error_t entropic_create_identity(
    entropic_handle_t handle,
    const char* config_json)
{
    auto rc = check_identity(handle);
    if (rc != ENTROPIC_OK || !config_json) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        auto j = nlohmann::json::parse(config_json);
        entropic::IdentityConfig cfg;
        auto err = entropic::facade::identity_config_from_json(
            j, j.is_object() ? j.value("name", "") : "", cfg);
        rc = err.empty() ? handle->identity_manager->create(cfg)
                         : ENTROPIC_ERROR_INVALID_CONFIG;
        register_dynamic_identity(handle, cfg, rc, err);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        rc = ENTROPIC_ERROR_INVALID_CONFIG;
    }
    return rc;
}

/**
 * @brief Update an existing dynamic identity.
 *
 * v2.14.7 (gh#225): same parsing as create; re-registers with the engine.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.14.7
 */
entropic_error_t entropic_update_identity(
    entropic_handle_t handle,
    const char* name,
    const char* config_json)
{
    auto rc = check_identity(handle);
    if (rc != ENTROPIC_OK || !name || !config_json) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    try {
        auto j = nlohmann::json::parse(config_json);
        entropic::IdentityConfig cfg;
        auto err = entropic::facade::identity_config_from_json(j, name, cfg);
        rc = err.empty() ? handle->identity_manager->update(name, cfg)
                         : ENTROPIC_ERROR_INVALID_CONFIG;
        register_dynamic_identity(handle, cfg, rc, err);
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        rc = ENTROPIC_ERROR_INVALID_CONFIG;
    }
    return rc;
}

/**
 * @brief Destroy a dynamic identity.
 *
 * v2.14.7 (gh#225): also unregisters it from the engine.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 2.14.7
 */
entropic_error_t entropic_destroy_identity(
    entropic_handle_t handle,
    const char* name)
{
    auto rc = check_identity(handle);
    if (rc != ENTROPIC_OK || !name) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    rc = handle->identity_manager->destroy(name);
    if (rc == ENTROPIC_OK && handle->engine) {
        handle->engine->remove_tier_info(name);  // gh#225
    }
    return rc;
}

/**
 * @brief A phase's set fields as JSON (gh#262); unset fields are omitted.
 * @param ph Phase config.
 * @return Object holding only the fields the phase sets.
 * @utility
 * @version 2.15.0
 */
static nlohmann::json phase_json(const entropic::PhaseConfig& ph) {
    nlohmann::json p = nlohmann::json::object();
    if (ph.temperature) { p["temperature"] = *ph.temperature; }
    if (ph.max_output_tokens) { p["max_output_tokens"] = *ph.max_output_tokens; }
    if (ph.enable_thinking) { p["enable_thinking"] = *ph.enable_thinking; }
    if (ph.repeat_penalty) { p["repeat_penalty"] = *ph.repeat_penalty; }
    if (ph.bash_commands) { p["bash_commands"] = *ph.bash_commands; }
    return p;
}

/**
 * @brief One identity's configuration as JSON (gh#262, v2.15.0).
 * @param cfg Identity config.
 * @return name, system_prompt, origin, focus, examples, allowed_tools,
 *         bash_commands, grammar_id, auto_chain, routable, interstitial,
 *         explicit_completion, max_iterations, max_tool_calls_per_turn,
 *         the sampler defaults, and phases (name to set fields).
 * @utility
 * @version 2.15.0
 */
static nlohmann::json identity_config_json(const entropic::IdentityConfig& cfg) {
    nlohmann::json j;
    j["name"] = cfg.name;
    j["system_prompt"] = entropic::mcp::sanitize_utf8(cfg.system_prompt);
    j["origin"] = (cfg.origin == entropic::IdentityOrigin::STATIC)
                   ? "static" : "dynamic";
    j["focus"] = cfg.focus;
    j["examples"] = cfg.examples;
    j["allowed_tools"] = cfg.allowed_tools;
    j["bash_commands"] = cfg.bash_commands;
    j["grammar_id"] = cfg.grammar_id;
    j["auto_chain"] = cfg.auto_chain;
    j["routable"] = cfg.routable;
    j["interstitial"] = cfg.interstitial;
    j["explicit_completion"] = cfg.explicit_completion;
    j["max_iterations"] = cfg.max_iterations_override;
    j["max_tool_calls_per_turn"] = cfg.max_tool_calls_per_turn_override;
    j["max_output_tokens"] = cfg.max_output_tokens;
    j["temperature"] = cfg.temperature;
    j["enable_thinking"] = cfg.enable_thinking;
    nlohmann::json phases = nlohmann::json::object();
    for (const auto& [name, ph] : cfg.phases) { phases[name] = phase_json(ph); }
    j["phases"] = std::move(phases);
    return j;
}

/**
 * @brief Add the model tier of the same name, when configured (gh#262).
 * @param h Engine handle.
 * @param name Identity (and tier) name.
 * @param[in,out] j Identity JSON.
 * @utility
 * @version 2.15.0
 */
static void add_tier_fields(entropic_handle_t h, const std::string& name,
                            nlohmann::json& j) {
    auto it = h->config.models.tiers.find(name);
    if (it != h->config.models.tiers.end()) {
        j["tier"] = {{"model", it->second.path.string()},
                     {"require_tool_call",
                      it->second.require_tool_call.value_or(false)}};
    }
}

/**
 * @brief Re-read static identities and the constitution (gh#234). See header.
 * @param handle Engine handle.
 * @return ENTROPIC_OK, or the documented error.
 * @req REQ-IDEN-002
 * @version 2.15.0
 */
entropic_error_t entropic_reload_identities(entropic_handle_t handle) {
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->configured.load() || !handle->engine) {
        return ENTROPIC_ERROR_INVALID_STATE;
    }
    entropic::HandleApiLock lock(handle);
    const auto data_dir = entropic::config::resolve_data_dir(handle->config);
    // Validate before changing anything: a bad file keeps the old config.
    entropic_error_t rc = validate_prompt_sources(handle, data_dir);
    if (rc == ENTROPIC_OK) {
        const auto shared_prefix = build_shared_prompt_prefix(handle, data_dir);
        handle->shared_prompt_prefix = shared_prefix;
        cache_tier_allowed_tools(handle, data_dir);
        populate_tier_info(handle, data_dir, shared_prefix);
        handle->engine->set_system_prompt(
            entropic::prompts::assemble(handle->config, data_dir));
        s_log->info("identities reloaded from {} (new sessions only)",
                    data_dir.string());
    }
    return rc;
}

/**
 * @brief Get identity config as JSON by name.
 *
 * @return JSON string (caller frees), or NULL if not found.
 * @req REQ-IDEN-002
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 *
 * v2.15.0 (gh#262): returns role, tools, flags, limits and phases, plus
 * the model tier of the same name when one is configured.
 * @version 2.15.0
 */
char* entropic_get_identity_config(
    entropic_handle_t handle,
    const char* name)
{
    if (!handle || !handle->identity_manager || !name) { return nullptr; }
    try {
        auto* cfg = handle->identity_manager->get(name);
        if (!cfg) { throw std::runtime_error("identity not found"); }
        nlohmann::json j = identity_config_json(*cfg);  // gh#262
        add_tier_fields(handle, cfg->name, j);
        return alloc_cstr(j.dump().c_str());
    } catch (...) {
        return nullptr;
    }
}

/**
 * @brief List all identity names as JSON array.
 *
 * @return JSON array string (caller frees), or NULL.
 * @req REQ-IDEN-002
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.0.2
 */
char* entropic_list_identities(entropic_handle_t handle)
{
    if (!handle || !handle->identity_manager) { return nullptr; }
    try {
        auto names = handle->identity_manager->list();
        nlohmann::json arr(names);
        return alloc_cstr(arr.dump().c_str());
    } catch (...) {
        return nullptr;
    }
}

/**
 * @brief Get identity count (total and dynamic).
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_identity_count(
    entropic_handle_t handle,
    size_t* total,
    size_t* dynamic)
{
    auto rc = check_identity(handle);
    if (rc != ENTROPIC_OK || !total) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    *total = handle->identity_manager->count();
    if (dynamic) { *dynamic = handle->identity_manager->count_dynamic(); }
    return ENTROPIC_OK;
}

// ── Log-Probability Evaluation APIs (v1.9.10 → v2.0.0) ──────

/**
 * @brief Copy a LogprobResult into the caller's C struct.
 *
 * Extracted in v2.13.0 so `entropic_get_logprobs` stays under the ABC gate
 * once the gh#157 lazy-load precondition landed. Arrays are malloc'd here
 * and freed by `entropic_free_logprob_result`.
 *
 * @param lr Engine-side result.
 * @param[out] result Caller-owned struct; its array members are allocated.
 * @utility
 * @version 2.13.0
 */
static void fill_logprob_result(const entropic::LogprobResult& lr,
                                entropic_logprob_result_t* result) {
    result->n_tokens = lr.n_tokens;
    result->n_logprobs = lr.n_logprobs;
    result->perplexity = lr.perplexity;
    result->total_logprob = lr.total_logprob;
    result->logprobs = static_cast<float*>(
        malloc(sizeof(float) * lr.logprobs.size()));
    std::copy(lr.logprobs.begin(), lr.logprobs.end(), result->logprobs);
    result->tokens = static_cast<int32_t*>(
        malloc(sizeof(int32_t) * lr.tokens.size()));
    std::copy(lr.tokens.begin(), lr.tokens.end(), result->tokens);
}

/**
 * @brief Evaluate per-token log-probabilities for a token sequence.
 *
 * Resolves model_id as a tier name, retrieves the backend, and
 * delegates to InferenceBackend::evaluate_logprobs(). The result
 * arrays are engine-allocated — free with entropic_free_logprob_result().
 *
 * @return ENTROPIC_OK on success, error code on failure.
 * @req REQ-INFER-024
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.13.0
 */
entropic_error_t entropic_get_logprobs(
    entropic_handle_t handle,
    const char* model_id,
    const int32_t* tokens,
    int n_tokens,
    entropic_logprob_result_t* result)
{
    auto rc = check_orchestrator(handle);
    // gh#157: may load the tier's model — claim the turn first.
    entropic::HandleTurnGuard turn(handle);
    if (rc != ENTROPIC_OK || !model_id || !tokens || !result || n_tokens < 2
        || (handle->engine != nullptr && !turn.claim())) {
        return rc != ENTROPIC_OK ? rc
            : (!model_id || !tokens || !result || n_tokens < 2)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
                : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        auto* backend = require_ready_backend(handle, model_id);
        fill_logprob_result(backend->evaluate_logprobs(tokens, n_tokens),
                            result);
        return ENTROPIC_OK;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("get_logprobs: {}", handle->last_error);
        return ENTROPIC_ERROR_EVAL_FAILED;
    }
}

/**
 * @brief Compute perplexity for a token sequence.
 *
 * Convenience wrapper — resolves the tier backend and calls
 * InferenceBackend::compute_perplexity().
 *
 * @return ENTROPIC_OK on success, error code on failure.
 * @req REQ-INFER-024
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.13.0
 */
entropic_error_t entropic_compute_perplexity(
    entropic_handle_t handle,
    const char* model_id,
    const int32_t* tokens,
    int n_tokens,
    float* perplexity)
{
    auto rc = check_orchestrator(handle);
    // gh#157: may load the tier's model — claim the turn first.
    entropic::HandleTurnGuard turn(handle);
    if (rc != ENTROPIC_OK || !model_id || !tokens || !perplexity
        || n_tokens < 2 || (handle->engine != nullptr && !turn.claim())) {
        return rc != ENTROPIC_OK ? rc
            : (!model_id || !tokens || !perplexity || n_tokens < 2)
                ? ENTROPIC_ERROR_INVALID_ARGUMENT
                : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    try {
        entropic::HandleApiLock lock(handle);  // gh#59 v2.3.1: mutex + log scope
        auto* backend = require_ready_backend(handle, model_id);
        *perplexity = backend->compute_perplexity(tokens, n_tokens);
        return ENTROPIC_OK;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("compute_perplexity: {}", handle->last_error);
        return ENTROPIC_ERROR_EVAL_FAILED;
    }
}

/**
 * @brief Free internal arrays of a logprob result.
 *
 * Frees logprobs and tokens arrays, then NULLs the pointers to
 * prevent double-free. The struct itself is caller-owned.
 *
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.9.10
 */
void entropic_free_logprob_result(entropic_logprob_result_t* result)
{
    if (result == nullptr) {
        return;
    }
    free(result->logprobs);
    result->logprobs = nullptr;
    free(result->tokens);
    result->tokens = nullptr;
}

// ── Vision Query API (v1.9.11 → v2.0.0) ─────────────────────

/**
 * @brief Check if a model has vision (multimodal) capability.
 *
 * Resolves model_id as a tier name, retrieves the backend, and
 * queries BackendCapability::VISION. Returns 1 if the model has
 * an mmproj loaded, 0 if text-only.
 *
 * @return 1 if vision-capable, 0 if text-only or error.
 * @req REQ-INFER-025
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.13.0
 */
int entropic_model_has_vision(
    entropic_handle_t handle,
    const char* model_id)
{
    if (!handle || !handle->configured.load()
        || !handle->orchestrator || !model_id) {
        return 0;
    }
    try {
        // gh#157: answer from CONFIG, not from the backend. The backend's
        // has_vision_ is set while the mmproj context is built during
        // ACTIVATION, so an unloaded tier answered 0 — wrong, not unknown —
        // and with models.defer_load unloaded is the normal state.
        return handle->orchestrator->tier_declares_vision(model_id) ? 1 : 0;
    } catch (const std::exception& e) {
        handle->last_error = e.what();
        s_log->error("model_has_vision: {}", handle->last_error);
        return 0;
    }
}

// ── Constitutional Validation APIs (v1.9.8 → v2.0.0) ────────

/**
 * @brief Enable or disable constitutional validation globally.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-VALID-001
 * @req REQ-API-005
 * @version 2.0.2
 */
entropic_error_t entropic_validation_set_enabled(
    entropic_handle_t handle,
    bool enabled)
{
    if (!handle) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    if (!handle->validator) { return ENTROPIC_ERROR_INVALID_STATE; }
    handle->validator->set_global_enabled(enabled);
    return ENTROPIC_OK;
}

/**
 * @brief Set per-identity validation override.
 *
 * @return ENTROPIC_OK on success.
 * @req REQ-VALID-001
 * @req REQ-API-005
 * @version 2.0.0
 */
entropic_error_t entropic_validation_set_identity(
    entropic_handle_t handle,
    const char* identity_name,
    bool enabled)
{
    if (!handle || !handle->validator) {
        return !handle ? ENTROPIC_ERROR_INVALID_HANDLE
                       : ENTROPIC_ERROR_INVALID_STATE;
    }
    if (!identity_name) { return ENTROPIC_ERROR_INVALID_ARGUMENT; }
    handle->validator->set_identity_validation(identity_name, enabled);
    return ENTROPIC_OK;
}

/**
 * @brief Get last validation result as JSON.
 *
 * @return JSON string (caller frees), or NULL if no result.
 * @req REQ-VALID-001
 * @req REQ-API-008
 * @req REQ-API-005
 * @req REQ-ABI-002
 * @version 2.10.0
 */
char* entropic_validation_last_result(entropic_handle_t handle)
{
    if (!handle || !handle->validator) { return nullptr; }
    try {
        auto result = handle->validator->last_result();
        nlohmann::json j;
        j["content"] = entropic::mcp::sanitize_utf8(result.content);
        j["was_revised"] = result.was_revised;
        j["revision_count"] = result.revision_count;
        return alloc_cstr(j.dump().c_str());
    } catch (...) {
        return nullptr;
    }
}

/**
 * @brief Get diagnostic prompt text for /diagnose command (stub).
 *
 * @param handle Engine handle returned by entropic_create.
 * @param prompt_out Out-param: newly allocated JSON string (caller owns; free with entropic_free).
 * @return ENTROPIC_OK on success, error code on failure.
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.0.2
 */
entropic_error_t entropic_get_diagnostic_prompt(
    entropic_handle_t handle,
    char** prompt_out) {
    if (handle == nullptr || prompt_out == nullptr) {
        return ENTROPIC_ERROR_INVALID_ARGUMENT;
    }
    (void)handle;
    static const char* prompt =
        "[SYSTEM DIRECTIVE: SELF-DIAGNOSIS]\n\n"
        "Analyze your recent actions and identify any issues. "
        "Follow these steps:\n\n"
        "1. Call entropic.diagnose to get a full engine state "
        "snapshot.\n"
        "2. Review the tool call history for:\n"
        "   - Repeated failures (same tool, same error)\n"
        "   - Duplicate tool calls (circuit breaker risk)\n"
        "   - Tool calls that returned errors\n"
        "   - Unexpected state (wrong phase, wrong tier)\n"
        "3. Review your reasoning for:\n"
        "   - Actions that didn't achieve the stated goal\n"
        "   - Unnecessary tool calls\n"
        "   - Missing context that led to errors\n"
        "4. Produce a structured assessment:\n"
        "   - FINDINGS: What went wrong (be specific)\n"
        "   - ROOT CAUSE: Why it went wrong\n"
        "   - RECOMMENDATION: What to do differently\n\n"
        "Be honest and specific. The goal is accurate "
        "self-assessment, not self-defense.\n";
    *prompt_out = alloc_cstr(prompt);
    return ENTROPIC_OK;
}

/**
 * @brief Query speculative-decoding compatibility for the configured
 *        target/draft pair.
 *
 * Delegates to `ModelOrchestrator::check_speculative_compat()`. The
 * orchestrator owns both sides of the pairing (active main tier as
 * target, `"draft"` role on the secondary loader as draft) and runs
 * the architecture + tokenizer rules from
 * `entropic::speculative::check_compat`.
 *
 * @param handle Engine handle.
 * @param compatible Required out-param: 1 when compatible.
 * @param diagnostic Optional out-param: heap-allocated diagnostic
 *        string on incompatibility (NULL on compatible pair). Caller
 *        frees with entropic_free_string.
 * @return ENTROPIC_OK / ENTROPIC_ERROR_INVALID_HANDLE /
 *         ENTROPIC_ERROR_INVALID_STATE.
 * @req REQ-INFER-016
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.1.11
 */
entropic_error_t entropic_speculative_compat(
    entropic_handle_t handle,
    int* compatible,
    char** diagnostic) {
    if (handle == nullptr || compatible == nullptr) {
        return ENTROPIC_ERROR_INVALID_HANDLE;
    }
    if (!handle->orchestrator) {
        return ENTROPIC_ERROR_INVALID_STATE;
    }
    auto info = handle->orchestrator->check_speculative_compat();
    *compatible = info.compatible ? 1 : 0;
    if (diagnostic != nullptr) {
        *diagnostic = info.compatible
                          ? nullptr
                          : alloc_cstr(info.diagnostic);
    }
    return ENTROPIC_OK;
}

/* ── VRAM-aware tier residency (v2.2.4, gh#57) ─────────── */

/**
 * @brief Register a residency observer on the orchestrator.
 *
 * Stores the C callback + user_data on the handle and bridges to the
 * orchestrator's `std::function` slot via a small capture lambda. The
 * orchestrator fires the lambda synchronously on each load / evict /
 * activation_swap transition; the lambda forwards to the C callback
 * with the residency-event enum, tier name, model path, and footprint.
 *
 * @return ENTROPIC_OK on success, ENTROPIC_ERROR_INVALID_HANDLE when
 *        handle is NULL.
 * @req REQ-API-010
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @version 2.2.4
 */
entropic_error_t entropic_set_residency_observer(
    entropic_handle_t handle,
    entropic_residency_observer_t observer,
    void* user_data) {
    if (handle == nullptr) { return ENTROPIC_ERROR_INVALID_HANDLE; }
    // Engine-not-configured (no orchestrator yet) and observer==nullptr
    // both collapse to a no-op set: pre-configure registration is
    // ignored (consumers must re-register after configure_*), and
    // an explicit nullptr clears any prior slot. Done as one branch
    // to stay under the knots return-count gate.
    entropic::ModelOrchestrator::ResidencyObserverFn fn;
    if (observer != nullptr) {
        fn = [observer, user_data](
            entropic::ModelOrchestrator::ResidencyEvent event,
            const std::string& tier_name,
            const std::string& model_path,
            size_t footprint) {
            observer(static_cast<entropic_residency_event_t>(event),
                     tier_name.c_str(),
                     model_path.c_str(),
                     footprint,
                     user_data);
        };
    }
    if (handle->orchestrator) {
        handle->orchestrator->set_residency_observer(std::move(fn));
    }
    return ENTROPIC_OK;
}

/**
 * @brief Release a resident model, keeping conversations and registrations.
 *
 * Schema and contract are documented on the declaration in entropic.h.
 * Claims the handle's turn first: unloading frees the llama context a
 * decode would be running on, and `swap_mutex_` does not serialize
 * generation, so "refuse while running" is the only safe answer.
 *
 * @param handle Engine handle.
 * @param tier_name Tier to release, or NULL/"" for every resident model.
 * @return ENTROPIC_OK, INVALID_HANDLE, INVALID_STATE, MODEL_NOT_FOUND or
 *         ALREADY_RUNNING.
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @version 2.14.6
 */
entropic_error_t entropic_release_model(
    entropic_handle_t handle,
    const char* tier_name) {
    auto rc = check_orchestrator(handle);
    entropic::HandleTurnGuard turn(handle);
    // gh#217 (v2.14.6): EXCLUSIVE. claim() covered only the default
    // session, so a decode in any other session kept running while this
    // unloaded its model — a CUDA error that killed `entropic serve`.
    if (rc != ENTROPIC_OK
        || (handle->engine != nullptr && !turn.claim_exclusive())) {
        return rc != ENTROPIC_OK ? rc : ENTROPIC_ERROR_ALREADY_RUNNING;
    }
    entropic::HandleApiLock lock(handle);
    return c_api_try(handle, [&]() {
        return handle->orchestrator->release_models(
            tier_name != nullptr ? tier_name : "");
    });
}

/**
 * @brief Return the engine's current residency-set snapshot as JSON.
 *
 * Delegates to `ModelOrchestrator::residency_snapshot_json` which
 * holds the swap mutex briefly for a consistent read of the loaded
 * tier set and footprint accounting. The returned string is
 * heap-allocated and must be freed by the caller with
 * `entropic_free_string`.
 *
 * @return ENTROPIC_OK on success; INVALID_HANDLE for a NULL handle
 *        or out_json, INVALID_STATE when no orchestrator exists.
 * @req REQ-INFER-019
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.2.4
 */
entropic_error_t entropic_residency_snapshot(
    entropic_handle_t handle,
    char** out_json) {
    entropic_error_t rc = ENTROPIC_OK;
    if (handle == nullptr || out_json == nullptr) {
        rc = ENTROPIC_ERROR_INVALID_HANDLE;
    } else if (!handle->orchestrator) {
        rc = ENTROPIC_ERROR_INVALID_STATE;
    } else {
        std::string snapshot =
            handle->orchestrator->residency_snapshot_json();
        *out_json = alloc_cstr(snapshot);
        if (*out_json == nullptr) {
            rc = ENTROPIC_ERROR_OUT_OF_MEMORY;
        }
    }
    return rc;
}

} // extern "C"
