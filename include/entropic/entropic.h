// SPDX-License-Identifier: Apache-2.0
/**
 * @file entropic.h
 * @brief Public C API for the Entropic inference engine.
 *
 * This is the unified facade. Most consumers link against librentropic
 * and include only this header. All functions are pure C — no C++ types
 * cross this boundary.
 *
 * @par Lifecycle
 * @code
 *   entropic_handle_t h = NULL;
 *   entropic_create(&h);
 *   entropic_configure(h, config_json);
 *   entropic_run(h, "Hello", &result);
 *   entropic_free(result);
 *   entropic_destroy(h);
 * @endcode
 *
 * @par Thread safety
 * Each function documents its thread safety class:
 * - **Thread-safe**: callable from any thread at any time.
 * - **Serialized per-handle**: one call at a time per handle;
 *   different handles are fully independent.
 * - **Single-threaded init/destroy**: must not race with any other
 *   call on the same handle.
 *
 * @par Error handling
 * Functions returning entropic_error_t set per-handle error state on
 * failure. Call entropic_last_error(handle) for the detailed message.
 *
 * @par Memory ownership
 * Functions returning char* transfer ownership to the caller.
 * Free with entropic_free(). Consumers providing buffers the engine
 * will free (e.g., hook modified_json) MUST allocate with
 * entropic_alloc(). Strings returned as const char* are owned by
 * the handle and valid until the next call on that handle.
 *
 * @par Serving many MCP clients (v2.14.0, gh#204)
 * With `mcp.external.enabled` and `mcp.external.http_port: N`, configure
 * also serves the external MCP bridge over Streamable HTTP at
 * `http://127.0.0.1:N/mcp` (loopback only; reach it remotely with
 * `ssh -L N:127.0.0.1:N host`). Clients authenticate with
 * `Authorization: Bearer <token>`, where the token is the contents of
 * `$HOME/.entropic/serve/N.token`: 64 hex characters, regenerated on every
 * start, mode 0600 in a 0700 directory, removed by entropic_destroy().
 * Requests carrying an `Origin` header or a foreign `Host` are refused. If
 * the port cannot be served, configure fails with ENTROPIC_ERROR_IO.
 * `entropic serve --config FILE --port N` is the headless host built on
 * this. See docs/security.md.
 *
 * @req REQ-API-014
 * @req REQ-ABI-001
 * @req REQ-ABI-002
 * @version 2.14.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <entropic/entropic_config.h>
#include <entropic/entropic_export.h>
#include <entropic/types/error.h>
#include <entropic/types/hooks.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Lifecycle ────────────────────────────────────────── */

/**
 * @brief Create a new engine instance.
 *
 * Allocates and initializes an engine handle. The engine is idle until
 * entropic_configure() is called.
 *
 * @param[out] handle Pointer to receive the new handle. Set to NULL on failure.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — handle is NULL.
 *         - ENTROPIC_ERROR_OUT_OF_MEMORY — allocation failed.
 *
 * @threadsafety Single-threaded init/destroy.
 * @req REQ-API-002
 * @req REQ-API-003
 * @req REQ-ABI-001
 * @version 1.8.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_create(entropic_handle_t* handle);

/**
 * @brief Configure the engine from a JSON config string.
 *
 * Parses the JSON, validates against the config schema, resolves model
 * paths, and prepares the engine for operation. Does NOT load models
 * (that happens on first generate or explicit activate).
 *
 * @par External MCP servers (v2.14.0)
 * Every configure entry point — this, entropic_configure_from_file() and
 * entropic_configure_dir() — connects the handle's external MCP servers
 * before returning: every entry in `mcp.external_servers` (the operator
 * declared it), plus each server discovered in `<mcp.working_dir>/.mcp.json`
 * or `~/.entropic/.mcp.json` that is ENABLED. A discovered server is refused
 * when named in `mcp.disabled_mcpjson_servers`, connected when named in
 * `mcp.enabled_mcpjson_servers` or `mcp.enable_all_project_mcp_servers` is
 * true, and otherwise connected only if an
 * ENTROPIC_HOOK_PRE_MCP_SERVER_CONNECT hook approves it — with no such hook
 * registered it is NOT connected. Register that hook between
 * entropic_create() and configure for it to see the default set's servers;
 * workspaces (entropic_workspace_create()) apply the same policy to their own
 * root. Any entry that would connect back to this handle's own bridge socket
 * is refused. Before v2.14.0 `mcp.external_servers` was never connected and
 * discovery ran only for workspaces, unconditionally.
 *
 * JSON is used at the C API boundary because it's universal — any language
 * can produce it. Config FILES are YAML (parsed by ryml inside
 * librentropic-config.so). Use entropic_configure_from_file() to load
 * YAML config files directly without manual JSON conversion.
 *
 * @param handle Engine handle.
 * @param config_json JSON string with engine configuration.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — config_json is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — config validation failed.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-API-004
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.14.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_configure(
    entropic_handle_t handle,
    const char* config_json);

/**
 * @brief Configure engine from a YAML or JSON config file.
 *
 * Convenience wrapper that reads the file, parses it (YAML via ryml or
 * JSON via nlohmann/json based on extension), and applies the configuration.
 *
 * @param handle Engine handle.
 * @param config_path Path to YAML (.yaml/.yml) or JSON (.json) config file.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — config_path is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — config validation failed.
 *         - ENTROPIC_ERROR_IO — file not found or unreadable.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-API-004
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 1.8.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_configure_from_file(
    entropic_handle_t handle,
    const char* config_path);

/**
 * @brief Configure engine using layered config resolution.
 *
 * Loads configuration in priority order (highest wins):
 * 1. Compiled defaults
 * 2. Bundled default (data/default_config.yaml)
 * 3. Global config (~/.entropic/config.yaml)
 * 4. Project config ({project_dir}/config.local.yaml)
 * 5. Environment variables (ENTROPIC_*)
 *
 * This is the recommended configuration path for most consumers.
 * The project_dir also sets the working directory for log files
 * and session state (e.g., ".hello-world", ".entropic").
 *
 * @param handle Engine handle.
 * @param project_dir Project config directory (null-terminated).
 *        Contains config.local.yaml and receives session logs.
 *        Pass NULL or "" to use only global + bundled defaults.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — config validation failed.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-API-004
 * @req REQ-CFG-001
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.0.1
 */
ENTROPIC_EXPORT entropic_error_t entropic_configure_dir(
    entropic_handle_t handle,
    const char* project_dir);

/**
 * @brief Destroy an engine instance and free all resources.
 *
 * Unloads models, closes storage, destroys all child objects.
 * After this call, the handle is invalid. Passing NULL is a no-op.
 *
 * @param handle Engine handle to destroy (NULL-safe).
 *
 * @threadsafety Single-threaded init/destroy. Must not race with any
 *               other call on the same handle.
 * @req REQ-API-002
 * @req REQ-API-003
 * @req REQ-ABI-001
 * @version 1.8.0
 */
ENTROPIC_EXPORT void entropic_destroy(entropic_handle_t handle);

/* ── Version ──────────────────────────────────────────── */

/**
 * @brief Get the library version string.
 *
 * Returns the full semver string (e.g., "1.8.9"). The pointer has
 * static lifetime — valid for the entire process.
 *
 * @return Static null-terminated version string. Never NULL. Do NOT free.
 *
 * @threadsafety Thread-safe.
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.8.0
 */
ENTROPIC_EXPORT const char* entropic_version(void);

/**
 * @brief Get the C API version number.
 *
 * Returns an integer starting at 1. Incremented on breaking changes:
 * signature changes, function removals, enum renumbering, or behavior
 * changes. Adding new functions does NOT increment this value.
 *
 * Compare with ENTROPIC_API_VERSION at compile time for version checks.
 *
 * @return API version integer.
 *
 * @threadsafety Thread-safe.
 * @req REQ-TYPE-002
 * @req REQ-ABI-001
 * @version 1.8.0
 *
 * @see ENTROPIC_API_VERSION (compile-time constant in entropic_config.h)
 */
ENTROPIC_EXPORT int entropic_api_version(void);

/**
 * @brief Seconds since the engine last serviced a run (gh#35, v2.3.0).
 *
 * Returns the wall-clock seconds delta between now and the entry time
 * of the most recent `entropic_run*` call on this handle. Returns 0
 * when no run has ever happened on this handle (no activity to be
 * idle relative to).
 *
 * Intended for host-side idle-exit policies: a headless `entropic
 * serve` or sassafras-class consumer process can poll this at its own
 * cadence and call `entropic_destroy` once the engine has been idle
 * for longer than the host's configured threshold. The engine itself
 * does NOT auto-exit — that's a host policy decision.
 *
 * @param handle Engine handle. May be NULL.
 * @return Seconds idle, or 0 if handle is NULL / no activity yet.
 *
 * @threadsafety Thread-safe.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.3.0
 */
ENTROPIC_EXPORT int64_t entropic_seconds_since_last_activity(
    entropic_handle_t handle);

/* ── Memory ───────────────────────────────────────────── */

/**
 * @brief Allocate memory using the engine's allocator.
 *
 * All cross-boundary allocations (hook modified_json, consumer-provided
 * strings that the engine will free) MUST use this function. Paired
 * with entropic_free().
 *
 * @param size Number of bytes to allocate.
 * @return Pointer to allocated memory, or NULL on failure.
 *
 * @threadsafety Thread-safe.
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.8.0
 */
ENTROPIC_EXPORT void* entropic_alloc(size_t size);

/**
 * @brief Free memory allocated by the engine or entropic_alloc().
 *
 * All char* return values that transfer ownership MUST be freed with
 * this function. Passing NULL is a no-op.
 *
 * @param ptr Pointer to free (from engine return value or entropic_alloc).
 *
 * @threadsafety Thread-safe.
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.8.0
 */
ENTROPIC_EXPORT void entropic_free(void* ptr);

/* ── Execution ────────────────────────────────────────── */

/**
 * @brief Synchronous agentic loop.
 *
 * Runs the full agentic loop: generate, parse tool calls, execute tools,
 * re-generate until complete. Blocks until the loop finishes or is
 * interrupted via entropic_interrupt().
 *
 * @param handle Engine handle.
 * @param input User message (null-terminated).
 * @param[out] result_json JSON result string. Caller must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_GENERATE_FAILED — inference error.
 *         - ENTROPIC_ERROR_ALREADY_RUNNING — another run in progress.
 *         - ENTROPIC_ERROR_INTERRUPTED — cancelled via entropic_interrupt().
 *         - ENTROPIC_ERROR_TURN_FAILED — the turn ran but the engine failed
 *           it (v2.14.5, gh#209/gh#212): explicit-completion retries
 *           exhausted, or the prompt does not fit the tier. The conversation
 *           is still delivered (result_json, or the session context for the
 *           streaming entry points); entropic_last_error() says why. Text in
 *           it is NOT an answer the turn confirmed. This applies to every
 *           run entry point that drives the agent loop, including the
 *           _as, _session and _messages variants.
 *
 * @threadsafety NOT serialized. gh#109 removed api_mutex from every run
 *   entry point so a long turn cannot block entropic_interrupt() from another
 *   thread; the pre-2.12.0 claim that this call was "serialized per-handle" was
 *   stale from that moment and is what led a consumer to build on a guarantee
 *   that did not exist (gh#144). As of 2.12.0 a run entered while another is in
 *   flight on the same handle returns ENTROPIC_ERROR_ALREADY_RUNNING rather
 *   than racing. Callers wanting to QUEUE rather than be refused must serialize
 *   above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-API-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.8.4
 *
 * @par Memory ownership
 * Caller must free *result_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_run(
    entropic_handle_t handle,
    const char* input,
    char** result_json);

/**
 * @brief Single-turn agentic run under a named tier (gh#99).
 *
 * Per-call tier/grammar/identity selection on the shared resident model.
 * Runs `input` under `tier_or_identity`'s grammar + system prompt + samplers
 * without loading a second model or reconfiguring the handle — so one process
 * can interleave agent kinds (e.g. an "npc" verb-grammar tier and a
 * "companion" free-text tier) on a single resident model. Identical result
 * contract to entropic_run().
 *
 * @param handle Engine handle.
 * @param tier_or_identity Tier name to run this call under (null-terminated).
 * @param input User message (null-terminated).
 * @param[out] result_json JSON result string. Caller must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — NULL tier/input/result_json.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — unknown tier name.
 *         - ENTROPIC_ERROR_GENERATE_FAILED — inference error.
 *
 * @threadsafety NOT serialized. gh#109 removed api_mutex from every run
 *   entry point so a long turn cannot block entropic_interrupt() from another
 *   thread; the pre-2.12.0 claim that this call was "serialized per-handle" was
 *   stale from that moment and is what led a consumer to build on a guarantee
 *   that did not exist (gh#144). As of 2.12.0 a run entered while another is in
 *   flight on the same handle returns ENTROPIC_ERROR_ALREADY_RUNNING rather
 *   than racing. Callers wanting to QUEUE rather than be refused must serialize
 *   above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-API-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.8.0
 *
 * @par Memory ownership
 * Caller must free *result_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_as(
    entropic_handle_t handle,
    const char* tier_or_identity,
    const char* input,
    char** result_json);

/**
 * @brief Same-prefix batch run on a shared resident model (gh#98).
 *
 * Runs N independent requests that share a large prompt prefix (e.g. game
 * agents per tick: a shared constitution/context + a short per-agent suffix)
 * together — the shared prefix is prefilled once and fanned out, each request
 * sampled under its tier's grammar. These are one-shot generations (no agentic
 * tool loop). On a plain-KV model with a real shared prefix and enough
 * sequence slots (configure n_parallel >= n) the batch fast-path engages;
 * otherwise each request runs serially (correct, just without the prefill win).
 *
 * @param handle Engine handle.
 * @param tiers Array of N tier names; an entry may be NULL for the default
 *        tier. May be NULL to use the default tier for all.
 * @param prompts Array of N user prompt strings (null-terminated).
 * @param n Number of requests.
 * @param[out] result_json JSON array of N objects
 *        `{"content","finish_reason","tool_calls"}`, in input order. Caller
 *        must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — NULL prompts/result_json or n==0.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_GENERATE_FAILED — inference error.
 *
 * @threadsafety NOT serialized. gh#109 removed api_mutex from every run
 *   entry point so a long turn cannot block entropic_interrupt() from another
 *   thread; the pre-2.12.0 claim that this call was "serialized per-handle" was
 *   stale from that moment and is what led a consumer to build on a guarantee
 *   that did not exist (gh#144). As of 2.12.0 a run entered while another is in
 *   flight on the same handle returns ENTROPIC_ERROR_ALREADY_RUNNING rather
 *   than racing. Callers wanting to QUEUE rather than be refused must serialize
 *   above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-INFER-018
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.8.0
 *
 * @par Memory ownership
 * Caller must free *result_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_batch(
    entropic_handle_t handle,
    const char** tiers,
    const char** prompts,
    size_t n,
    char** result_json);

/**
 * @brief Streaming agentic loop with token callback.
 *
 * Same as entropic_run() but invokes on_token for each generated token.
 * The token pointer is valid only for the callback duration — copy if
 * retention is needed.
 *
 * @param handle Engine handle.
 * @param input User message (null-terminated).
 * @param on_token Called for each generated token. Must not call back
 *        into the entropic API (deadlock risk).
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Pointer to int. Set to non-zero to cancel. May be NULL.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_GENERATE_FAILED — inference error.
 *         - ENTROPIC_ERROR_ALREADY_RUNNING — another run in progress.
 *         - ENTROPIC_ERROR_CANCELLED — cancelled via cancel_flag.
 *         - ENTROPIC_ERROR_INTERRUPTED — cancelled via entropic_interrupt().
 *         - ENTROPIC_ERROR_TURN_FAILED — the turn ran but the engine failed
 *           it (v2.14.5, gh#209/gh#212): explicit-completion retries
 *           exhausted, or the prompt does not fit the tier. The conversation
 *           is still delivered (result_json, or the session context for the
 *           streaming entry points); entropic_last_error() says why. Text in
 *           it is NOT an answer the turn confirmed. This applies to every
 *           run entry point that drives the agent loop, including the
 *           _as, _session and _messages variants.
 *
 * @threadsafety NOT serialized. gh#109 removed api_mutex from every run
 *   entry point so a long turn cannot block entropic_interrupt() from another
 *   thread; the pre-2.12.0 claim that this call was "serialized per-handle" was
 *   stale from that moment and is what led a consumer to build on a guarantee
 *   that did not exist (gh#144). As of 2.12.0 a run entered while another is in
 *   flight on the same handle returns ENTROPIC_ERROR_ALREADY_RUNNING rather
 *   than racing. Callers wanting to QUEUE rather than be refused must serialize
 *   above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-API-010
 * @req REQ-API-005
 * @version 1.8.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_streaming(
    entropic_handle_t handle,
    const char* input,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag);

/**
 * @brief Multimodal-aware agentic run with messages-array input (gh#37).
 *
 * Identical contract to entropic_run() except the input is a JSON
 * array of message objects (OpenAI-compatible content arrays). Each
 * message may carry `content` as a string OR as an array of content
 * parts (`{"type":"text","text":...}` or `{"type":"image","path":...,"url":...}`).
 * Image content parts survive end-to-end into the inference backend.
 *
 * The existing entropic_run() entry point is preserved unchanged
 * for back-compat; consumers that don't need multimodal input keep
 * using it (no JSON serialize/parse on their fast path).
 *
 * Routing: when any message carries an image part, the orchestrator
 * routes to a tier whose `capabilities` includes `vision`. If no
 * such tier is configured, ENTROPIC_ERROR_NO_VISION_TIER is
 * returned with diagnostics identifying the active tier and any
 * vision-capable tiers (if any).
 *
 * @param handle Engine handle.
 * @param messages_json JSON array of message objects (UTF-8,
 *        null-terminated).
 * @param result_json Out-param: newly allocated JSON result string.
 *        Caller frees with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — messages_json /
 *           result_json is NULL or malformed.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_NO_VISION_TIER — image content but no
 *           vision-capable tier configured (gh#41).
 *         - ENTROPIC_ERROR_GENERATE_FAILED — inference error.
 *
 * @threadsafety NOT serialized. gh#109 removed api_mutex from every run
 *   entry point so a long turn cannot block entropic_interrupt() from another
 *   thread; the pre-2.12.0 claim that this call was "serialized per-handle" was
 *   stale from that moment and is what led a consumer to build on a guarantee
 *   that did not exist (gh#144). As of 2.12.0 a run entered while another is in
 *   flight on the same handle returns ENTROPIC_ERROR_ALREADY_RUNNING rather
 *   than racing. Callers wanting to QUEUE rather than be refused must serialize
 *   above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-INFER-025
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.1.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_messages(
    entropic_handle_t handle,
    const char* messages_json,
    char** result_json);

/**
 * @brief Streaming variant of entropic_run_messages (gh#37).
 *
 * Same multimodal input contract as entropic_run_messages, with
 * per-token streaming through on_token. The first token may be
 * delayed by vision-encoder latency when image content is present.
 *
 * @param handle Engine handle.
 * @param messages_json JSON array of message objects.
 * @param on_token Per-token callback. Must not call back into API.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional int* set to non-zero to cancel.
 * @return ENTROPIC_OK on success. See entropic_run_messages() for
 *         error codes.
 *
 * @threadsafety NOT serialized. gh#109 removed api_mutex from every run
 *   entry point so a long turn cannot block entropic_interrupt() from another
 *   thread; the pre-2.12.0 claim that this call was "serialized per-handle" was
 *   stale from that moment and is what led a consumer to build on a guarantee
 *   that did not exist (gh#144). As of 2.12.0 a run entered while another is in
 *   flight on the same handle returns ENTROPIC_ERROR_ALREADY_RUNNING rather
 *   than racing. Callers wanting to QUEUE rather than be refused must serialize
 *   above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-INFER-025
 * @req REQ-API-005
 * @version 2.1.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_messages_streaming(
    entropic_handle_t handle,
    const char* messages_json,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag);

/**
 * @brief Set a global stream observer callback.
 *
 * Fires for every token generated from every entry point — interactive
 * entropic_run_streaming(), non-streaming entropic_run(), and delegate
 * child-loop generations. Runs alongside any per-call on_token callback
 * registered via entropic_run_streaming(). Registration before
 * entropic_configure() is allowed — the observer is wired to the engine
 * when it is constructed.
 *
 * At the end of any entropic_run() or entropic_run_streaming() call,
 * the observer is invoked once with (token="", len=0) as a synthetic
 * completion sentinel so consumers can detect end-of-turn regardless
 * of the entry point.
 *
 * Use case: TUI consumers register this once to observe activity from
 * both interactive input and external MCP bridge requests.
 *
 * @threadsafety The observer may be invoked from the engine thread
 *        servicing the current run (serialized per-handle) and from
 *        the external-bridge worker thread that drives async MCP
 *        ask tasks. Consumer callbacks must be thread-safe.
 *
 * @param handle Engine handle.
 * @param observer Token callback (same signature as on_token). NULL to clear.
 * @param user_data Forwarded to observer.
 * @return ENTROPIC_OK on success.
 * @req REQ-API-010
 * @req REQ-API-005
 * @version 2.0.6-rc16
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_stream_observer(
    entropic_handle_t handle,
    void (*observer)(const char* token, size_t len, void* user_data),
    void* user_data);

/**
 * @brief Register an engine state-change observer.
 *
 * Fires on every AgentState transition. State integers map 1:1 to
 * entropic_agent_state_t. Used by async subscribers (e.g. the external
 * MCP bridge) to project engine-side phases — PLANNING, EXECUTING,
 * WAITING_TOOL, VERIFYING, DELEGATING — onto user-visible task status.
 * Pass observer=NULL to clear.
 *
 * @threadsafety Callback fires on whichever thread is running the turn
 *        — a delegated child loop runs INLINE on its parent's thread,
 *        there is no separate delegation thread — and with
 *        `concurrent_sessions` on (the v2.13.0 default) several run
 *        threads can fire it at once. Must be thread-safe.
 *
 * @param handle Engine handle.
 * @param observer State-change callback (state_int, user_data).
 * @param user_data Forwarded to observer.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @req REQ-API-010
 * @req REQ-LOOP-001
 * @req REQ-API-005
 * @version 2.0.6-rc16.2
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_state_observer(
    entropic_handle_t handle,
    void (*observer)(int state, void* user_data),
    void* user_data);

/**
 * @brief Register start/end callbacks for constitutional critique
 *        generation (gh#50, v2.1.12).
 *
 * The constitutional validator's critique pass typically runs for
 * 20-30 seconds while `AgentState` stays parked at `EXECUTING`
 * (no transition signals it). Consumers that want a "validating
 * response…" UI indicator can register these callbacks to bracket
 * that window precisely.
 *
 * `start_cb` fires immediately before the synchronous
 * `inference_->generate()` call inside `run_critique()`; `end_cb`
 * fires immediately after it returns (regardless of success or
 * failure). Both fire even when the critique pass produces no
 * violations.
 *
 * The slot is independent of the legacy `EngineCallbacks` struct —
 * it survives `entropic_run_streaming`'s internal callback shuffle
 * and any `entropic_configure*` reconstruction (the handle owns the
 * authoritative slot and re-applies it to each newly-built
 * validator). Pass `NULL` for either callback to opt out of just
 * that edge; pass `NULL` for both to clear the slot.
 *
 * @param handle Engine handle.
 * @param start_cb Pre-critique callback (NULL to disable).
 * @param end_cb Post-critique callback (NULL to disable).
 * @param user_data Forwarded to both callbacks verbatim.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Thread-safe. Callbacks may be reassigned at any
 *               time; the validator snapshots the slot under a
 *               mutex before each fire so an in-flight critique
 *               cannot tear a partial reassignment.
 * @req REQ-API-010
 * @req REQ-VALID-002
 * @req REQ-API-005
 * @version 2.1.12
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_critique_callbacks(
    entropic_handle_t handle,
    void (*start_cb)(void* user_data),
    void (*end_cb)(void* user_data),
    void* user_data);

/**
 * @brief Interrupt a running generation.
 *
 * Signals the engine to abort the current entropic_run() or
 * entropic_run_streaming() call. The interrupted call returns
 * ENTROPIC_ERROR_INTERRUPTED. If nothing is running, returns
 * ENTROPIC_ERROR_NOT_RUNNING.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_NOT_RUNNING — nothing to interrupt.
 *
 * @threadsafety Thread-safe. Designed for cross-thread cancellation.
 * @req REQ-API-009
 * @req REQ-LOOP-006
 * @req REQ-API-005
 * @version 1.8.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_interrupt(entropic_handle_t handle);

/**
 * @brief Interrupt the run belonging to ONE session (gh#158, v2.13.0).
 *
 * `entropic_interrupt()` means "every run on this handle" and keeps that
 * meaning. This means "that one": with `concurrent_sessions: true` a handle
 * may have several turns in flight, and a host that cancels one client's
 * request must not abort the others.
 *
 * Deliberately does NOT trip the external-transport interrupt latch, which
 * `ServerManager::interrupt_external_tools()` applies to EVERY transport at
 * once — using it here would abort another session's in-flight MCP call and
 * hand that session an empty result it cannot tell from a real one, which is
 * the defect gh#150 was filed for. The interrupted run's own tool call still
 * aborts, because the run publishes its cancel token to its own thread and
 * the transport polls it per request.
 *
 * Added as a NEW NAMED FUNCTION rather than by changing
 * `entropic_interrupt`'s signature, per REQ-ABI-001. Additive, so
 * ENTROPIC_API_VERSION does NOT move.
 *
 * @param handle Engine handle.
 * @param session_key Session whose run to interrupt; NULL or "" = default.
 * @return ENTROPIC_OK when a run was found and flagged.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle is not configured.
 *         - ENTROPIC_ERROR_NOT_RUNNING — that session has no run in flight.
 *
 * @threadsafety Thread-safe. Designed for cross-thread cancellation.
 * @req REQ-API-009
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_interrupt_session(
    entropic_handle_t handle,
    const char* session_key);

/**
 * @brief Pause one session at its next generation boundary (gh#233, v2.15.0).
 *
 * Pause only, with no preemption. The session's run, now or its next one,
 * waits before its next generation until entropic_resume_session, or
 * until it is interrupted (entropic_interrupt_session / entropic_interrupt),
 * which ends the run. A paused session's KV may be evicted meanwhile, so
 * resuming can cost a cold prefill. Other sessions are unaffected.
 *
 * @param handle Engine handle.
 * @param session_key Session to pause; NULL or "" = default.
 * @return ENTROPIC_OK.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle is not configured.
 *
 * @threadsafety Thread-safe. Designed to be called from another thread.
 * @req REQ-LOOP-009
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_pause_session(
    entropic_handle_t handle,
    const char* session_key);

/**
 * @brief Resume a paused session (gh#233, v2.15.0).
 * @param handle Engine handle.
 * @param session_key Session to resume; NULL or "" = default.
 * @return ENTROPIC_OK when it was paused.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle is not configured.
 *         - ENTROPIC_ERROR_NOT_RUNNING — that session was not paused.
 *
 * @threadsafety Thread-safe.
 * @req REQ-LOOP-009
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_resume_session(
    entropic_handle_t handle,
    const char* session_key);

/**
 * @brief Resume a delegation a crash interrupted (gh#232, v2.15.0).
 *
 * At storage open, delegations whose owning process is gone are marked
 * 'interrupted'. A row owned by a live process, such as another handle on the
 * same database, is left alone. One caveat: if the dead owner's PID has been
 * reused by an unrelated process, the row stays 'running'.
 *
 * This resumes one such delegation from its last saved turn (a child is saved
 * after every iteration, and before its tool calls run), on its own tier.
 *
 * A tool call that was in flight at the crash is NOT re-run. The child gets a
 * result saying the call's outcome is unknown, and POST_TOOL_CALL fires for
 * it with result_kind "interrupted" so the host can check the side effect.
 *
 * @param handle Engine handle (configured, storage enabled).
 * @param delegation_id Delegation to resume.
 * @param[out] result_json On success: {delegation_id, target, success,
 *        summary, unknown_tool_calls}. On refusal: {delegation_id, error,
 *        error_kind}. Free with entropic_free.
 * @return ENTROPIC_OK when the child ran.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — a NULL argument.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle is not configured.
 *         - ENTROPIC_ERROR_ALREADY_RUNNING — the delegation is still running.
 *         - ENTROPIC_ERROR_STORAGE_FAILED — unknown id, or storage is off.
 *
 * @threadsafety Runs a child loop on the default session, like a turn.
 * @req REQ-DELEG-002
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_resume_delegation(
    entropic_handle_t handle,
    const char* delegation_id,
    char** result_json);

/* ── Mid-generation message queue (v2.1.10, gh#40) ────── */

/**
 * @brief Queue a user message to be injected at the next top-level
 *        turn boundary.
 *
 * The queued message is appended to a bounded FIFO inside the engine
 * and consumed automatically when the current top-level turn reaches
 * `AgentState::COMPLETE` — i.e. when the currently-running
 * `entropic_run` / `entropic_run_streaming` / `entropic_run_messages`*
 * call finishes its agent loop. The engine then immediately seeds a
 * fresh turn with the dequeued message under the same per-call
 * `on_token` wiring, so streaming consumers see a clean per-turn
 * token stream without protocol changes.
 *
 * The queue is NOT a cancellation primitive: it does not interrupt
 * the in-flight turn. Consumers wanting to stop the current turn
 * should use `entropic_interrupt`.
 *
 * The queue drain triggers only at top-level COMPLETE. Delegation
 * boundaries (parent loop resuming after a child loop returns) are
 * NOT drain points — injecting a fresh user message there would
 * corrupt the parent's reasoning context.
 *
 * @threadsafety Thread-safe. Designed to be called from a different
 *        thread than the one running the agent loop.
 *
 * @param handle  Engine handle.
 * @param message Null-terminated UTF-8 user input text.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — message is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — no run is currently in
 *           flight on this handle (just call `entropic_run_streaming`
 *           directly).
 *         - ENTROPIC_ERROR_QUEUE_FULL — queue is at
 *           `message_queue_capacity` (default 8). Retry after a turn
 *           completes, or call `entropic_clear_user_message_queue`.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.10
 */
ENTROPIC_EXPORT entropic_error_t entropic_queue_user_message(
    entropic_handle_t handle,
    const char* message);

/**
 * @brief Query the current depth of the mid-gen user-message queue.
 *
 * Snapshot value — may be stale by the time the caller reads it if
 * the engine consumes a message concurrently. Intended for consumer
 * UI feedback ("3 queued"), not for synchronization.
 *
 * @threadsafety Thread-safe.
 *
 * @param handle Engine handle.
 * @param count  Out-param: receives the queue depth.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — count is NULL.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.10
 */
ENTROPIC_EXPORT entropic_error_t entropic_user_message_queue_depth(
    entropic_handle_t handle,
    size_t* count);

/**
 * @brief Drop all queued user messages.
 *
 * Consumer-initiated retract. Does NOT affect the in-flight turn —
 * only the not-yet-consumed pending messages are discarded.
 *
 * @threadsafety Thread-safe.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.10
 */
ENTROPIC_EXPORT entropic_error_t entropic_clear_user_message_queue(
    entropic_handle_t handle);

/**
 * @brief Register an observer for queue-consumption events.
 *
 * Fires immediately before the engine seeds the next turn with a
 * popped queued message. Lets consumer UIs clear the "queued" badge
 * for the corresponding scrollback item.
 *
 * The `consumed` buffer is valid only for the callback's duration —
 * copy it if the consumer needs to hold it. `remaining` reflects the
 * queue depth *after* the pop (i.e. messages still waiting).
 *
 * Pass observer=NULL to clear.
 *
 * @threadsafety Callback fires from the engine thread between turns.
 *        Must be thread-safe.
 *
 * @param handle    Engine handle.
 * @param observer  Callback (consumed_text, remaining_depth, user_data).
 * @param user_data Forwarded to observer.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 * @req REQ-API-010
 * @req REQ-API-005
 * @version 2.1.10
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_queue_observer(
    entropic_handle_t handle,
    void (*observer)(const char* consumed,
                     size_t remaining,
                     void* user_data),
    void* user_data);

/* ── Speculative decoding (v2.1.11, gh#36) ─────────────── */

/**
 * @brief Query whether the configured target/draft pair is compatible
 *        for speculative decoding.
 *
 * Inspects the active main tier (verifier) and the configured draft
 * model (`inference.speculative.draft_model`) for:
 *   - target architecture is NOT recurrent (Mamba/RWKV/hybrid)
 *   - matching tokenizer vocab type, BOS/EOS, vocab size
 *   - prefix-equal token texts in the overlap range
 *
 * No model state is allocated for the query — purely metadata-level
 * inspection on the already-loaded models. The check is exposed as a
 * separate entrypoint (rather than only at generate time) so consumers
 * can validate a planned pairing during configuration and surface a
 * clear diagnostic before kicking off a turn.
 *
 * @param handle Engine handle.
 * @param[out] compatible 1 if the pair is compatible, 0 otherwise.
 *             Required (must be non-NULL).
 * @param[out] diagnostic On `*compatible == 0`, a heap-allocated
 *             NUL-terminated string identifying the failed rule. On
 *             compatible pairs, set to NULL. Caller frees with
 *             `entropic_free_string`. May be NULL if the caller does
 *             not want the diagnostic text.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle/compatible is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE  — engine not configured.
 * @req REQ-INFER-016
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.1.11
 */
ENTROPIC_EXPORT entropic_error_t entropic_speculative_compat(
    entropic_handle_t handle,
    int* compatible,
    char** diagnostic);

/* ── VRAM-aware tier residency (v2.2.4, gh#57) ────────── */

/**
 * @brief Reasons fired by `entropic_residency_observer_t`.
 *
 * Stable contract — values are part of the C ABI. New reasons are
 * appended; existing values do not change.
 *
 * @version 2.2.4
 */
typedef enum {
    ENTROPIC_RESIDENCY_LOADED = 0,            ///< Tier model just loaded into VRAM
    ENTROPIC_RESIDENCY_EVICTED = 1,           ///< Tier model just unloaded to free VRAM
    ENTROPIC_RESIDENCY_ACTIVATION_SWAP = 2,   ///< Active tier swapped without unload (multi-resident hit)
} entropic_residency_event_t;

/**
 * @brief Residency observer callback.
 *
 * Fires from the engine thread synchronously with the corresponding
 * orchestrator lifecycle transition, while the residency-set mutex is
 * held. The callback MUST NOT call back into entropic on the same
 * handle — keep it short (log / counter increment / queue-and-return).
 *
 * @param event       One of `entropic_residency_event_t`.
 * @param tier_name   Tier whose backing model entered/left VRAM.
 *                    NUL-terminated, valid only for the callback's duration.
 * @param model_path  Resolved GGUF path for the model. NUL-terminated,
 *                    valid only for the callback's duration.
 * @param footprint_bytes Tracked VRAM footprint (weights + KV + headroom
 *                    estimate). 0 if the engine could not estimate.
 * @param user_data   Opaque pointer registered alongside the callback.
 * @callback
 * @version 2.2.4
 */
typedef void (*entropic_residency_observer_t)(
    entropic_residency_event_t event,
    const char* tier_name,
    const char* model_path,
    size_t footprint_bytes,
    void* user_data);

/**
 * @brief Register a residency observer on a handle.
 *
 * Only one observer per handle. Passing observer=NULL clears it.
 * Surface for consumer UIs (Models tabs, dashboards) to track which
 * tier models are currently in VRAM without polling
 * `entropic_residency_snapshot`.
 *
 * @param handle    Engine handle.
 * @param observer  Callback, or NULL to clear.
 * @param user_data Forwarded to observer.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 * @req REQ-API-010
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @version 2.2.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_residency_observer(
    entropic_handle_t handle,
    entropic_residency_observer_t observer,
    void* user_data);

/**
 * @brief Snapshot of the engine's current VRAM residency set.
 *
 * Returns a JSON object describing every tier-backing model currently
 * resident in VRAM, the engine's VRAM budget, and per-model footprint
 * accounting. Suitable for consumer Models-tab "what is loaded right
 * now" widgets.
 *
 * JSON shape:
 * @code
 * {
 *   "vram_total_bytes":     17179869184,
 *   "vram_headroom_bytes":   2147483648,
 *   "vram_budget_bytes":    17179869184,
 *   "backend":              "cuda",
 *   "residency": [
 *     {
 *       "tier":              "lead_explorer",
 *       "model_path":        "/.../qwen3_6_a3b.gguf",
 *       "footprint_bytes":   14000000000,
 *       "weights_bytes":     13100000000,
 *       "kv_cache_bytes":      450000000,
 *       "headroom_bytes":      450000000,
 *       "last_activation_ms": 12345
 *     }
 *   ]
 * }
 * @endcode
 *
 * `last_activation_ms` is monotonic milliseconds since engine start at
 * the most recent activation of that tier (lower = older = first LRU
 * eviction candidate). When VRAM capacity is unknown (non-CUDA build,
 * detection failed), `vram_total_bytes` is 0 and `backend` is "unknown";
 * the residency array is still populated.
 *
 * @param handle Engine handle.
 * @param[out] out_json Heap-allocated NUL-terminated JSON string. Caller
 *             frees with `entropic_free_string`.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle/out_json is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_OUT_OF_MEMORY — allocation failed.
 * @req REQ-INFER-019
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.2.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_residency_snapshot(
    entropic_handle_t handle,
    char** out_json);

/**
 * @brief Release a resident model, keeping everything else on the handle.
 *
 * A loaded model otherwise stays in VRAM for the life of the handle: the
 * engine evicts only when a DIFFERENT tier needs the space, so a host that
 * wants the GPU back had to destroy the handle — which also destroys every
 * session's conversation, re-runs configure and re-registers MCP servers.
 * Weights and conversation state have very different lifetimes; this
 * separates them.
 *
 * Unloads the tier's backend and fires `ENTROPIC_RESIDENCY_EVICTED` for
 * every tier that was backed by it. KEPT: the handle, its config, its
 * registered MCP servers, all session conversations, and the tier's LoRA
 * adapter REGISTRATIONS — their llama handles are freed with the model and
 * re-bound at the next activation, so a release does not silently
 * deregister an adapter the consumer loaded.
 *
 * The next use reloads lazily through the residency gate, exactly as a
 * `models.defer_load` first use does (gh#157). There is no idle timer:
 * only the host knows what idle means for its users.
 *
 * @param handle Engine handle.
 * @param tier_name Tier to release, or NULL/"" for EVERY resident model —
 *        every tier plus the secondary roles (router, speculative draft)
 *        and any MTP head, which the target backend owns and tears down
 *        with itself.
 * @return ENTROPIC_OK on success — including when the tier was already
 *         unloaded, which is a no-op rather than an error.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine not configured.
 *         - ENTROPIC_ERROR_MODEL_NOT_FOUND — no such tier.
 *         - ENTROPIC_ERROR_ALREADY_RUNNING — a turn is in flight on this
 *           handle. Unloading a model mid-generation frees the context the
 *           decode is running on, so the call is refused rather than
 *           serialized behind the turn.
 *
 * @threadsafety Claims the handle's turn; concurrent with nothing.
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.13.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_release_model(
    entropic_handle_t handle,
    const char* tier_name);

/* ── Conversation Context (v2.0.1) ───────────────────── */

/**
 * @brief Clear conversation history, starting a new session.
 *
 * Removes all messages (system, user, assistant, tool) from the
 * conversation. The next entropic_run() call starts fresh with
 * only the system prompt.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.0.1
 */
ENTROPIC_EXPORT entropic_error_t entropic_context_clear(
    entropic_handle_t handle);

/**
 * @brief Get the current conversation history as a JSON array.
 *
 * Returns the full message history including system prompt, user
 * messages, assistant responses, and tool call results.
 *
 * @param handle Engine handle.
 * @param[out] messages_json Output: JSON array of message objects.
 *             Each object has "role" and "content" fields.
 *             Caller must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — messages_json is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-SAFE-001
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.0.1
 *
 * @par Memory ownership
 * Caller must free *messages_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_context_get(
    entropic_handle_t handle,
    char** messages_json);

/**
 * @brief Run a turn on a named session (gh#144).
 *
 * The keyed sibling of entropic_run(). A NULL or empty session_key means the
 * default session, so this is exactly entropic_run() in that case.
 *
 * The key is OPAQUE — the engine never interprets it. A consumer hosting one
 * engine for several callers picks whatever identifies a caller for it (a
 * canonical repository path, a hash). Two callers passing the SAME key share
 * a conversation deliberately; that choice belongs to the consumer.
 *
 * Added as a new named function rather than by changing entropic_run's
 * signature, per REQ-ABI-001. It is additive, so ENTROPIC_API_VERSION does
 * not move.
 *
 * @param handle Engine handle returned by entropic_create.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param input Null-terminated user input.
 * @param result_json Out: newly allocated JSON result (free with
 *                    entropic_free).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_ALREADY_RUNNING — a turn is in flight on this
 *           handle. One turn at a time: there is one model and one context.
 *         - Other codes per entropic_run().
 * @threadsafety NOT serialized. A second concurrent run on the same handle
 *   is refused rather than queued; a host wanting callers to WAIT must
 *   serialize above this layer, as the external MCP bridge does.
 * @req REQ-API-009
 * @req REQ-LOOP-001
 * @version 2.12.0
 *
 * @par Memory ownership
 * Caller must free *result_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_session(
    entropic_handle_t handle,
    const char* session_key,
    const char* input,
    char** result_json);

/**
 * @brief Run a turn on a session under options (gh#231, v2.15.0).
 *
 * options_json holds exactly one of:
 * - {"grammar": "<GBNF>"}: the generation must match this grammar;
 * - {"json_schema": {...}}: converted with entropic_json_schema_to_gbnf.
 *
 * A grammar-bound run is SINGLE-SHOT (maintainer design): one generation,
 * sent the grammar and no tools, and its output is the answer, with no
 * tool parsing and no explicit completion owed. Hooks, session history and
 * persistence apply as for entropic_run_session. The next ordinary turn is
 * unconstrained again.
 *
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param input User input.
 * @param options_json Options, as above.
 * @param result_json Out: JSON result, as entropic_run_session (free with
 *        entropic_free).
 * @return ENTROPIC_OK on success, the entropic_run_session errors, or
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT: missing or contradictory
 *           options, or a grammar / schema that is not valid. Nothing runs,
 *           and last_error says why.
 *
 * @threadsafety As entropic_run_session.
 * @req REQ-INFER-008
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_session_opts(
    entropic_handle_t handle,
    const char* session_key,
    const char* input,
    const char* options_json,
    char** result_json);

/**
 * @brief Run a turn on a named session under a named tier (gh#144).
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param tier_or_identity Tier to lock this call to.
 * @param input Null-terminated user input.
 * @param result_json Out: newly allocated JSON result (free with
 *                    entropic_free).
 * @return ENTROPIC_OK; ENTROPIC_ERROR_IDENTITY_NOT_FOUND for an unknown
 *         tier; ENTROPIC_ERROR_ALREADY_RUNNING when a turn is in flight.
 * @threadsafety NOT serialized. See entropic_run_session().
 * @req REQ-API-009
 * @req REQ-IDEN-001
 * @version 2.12.0
 *
 * @par Memory ownership
 * Caller must free *result_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_session_as(
    entropic_handle_t handle,
    const char* session_key,
    const char* tier_or_identity,
    const char* input,
    char** result_json);

/**
 * @brief Streaming turn on a named session (gh#144).
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param input Null-terminated user input.
 * @param on_token Per-token callback.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional cancel flag (NULL for none).
 * @return ENTROPIC_OK; ENTROPIC_ERROR_CANCELLED when cancelled;
 *         ENTROPIC_ERROR_ALREADY_RUNNING when a turn is in flight.
 * @threadsafety NOT serialized. See entropic_run_session().
 * @req REQ-API-009
 * @version 2.12.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_session_streaming(
    entropic_handle_t handle,
    const char* session_key,
    const char* input,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag);

/**
 * @brief Streaming turn on a named session, under a named tier (gh#205).
 *
 * The streaming counterpart of entropic_run_session_as(): the turn is locked
 * to `tier_or_identity` with exactly its semantics (the tier's grammar and
 * samplers apply to this turn; its system prompt is seeded only on an empty
 * conversation). This is what lets ONE host serve several output contracts —
 * before it, a streaming caller could not pick a tier at all, so a consumer
 * needing two tiers ran two hosts.
 *
 * A set `cancel_flag` stops THIS turn only, never another session's (v2.14.0;
 * the same now holds for entropic_run_session_streaming()).
 *
 * Additive: ENTROPIC_API_VERSION does not move.
 *
 * @param handle Engine handle.
 * @param session_key Session to run under; NULL or "" = default session.
 * @param tier_or_identity Tier (or identity) to lock this turn to.
 * @param input Null-terminated user input.
 * @param on_token Per-token callback.
 * @param user_data Forwarded to on_token.
 * @param cancel_flag Optional cancel flag (NULL for none).
 * @return ENTROPIC_OK; ENTROPIC_ERROR_CANCELLED when cancelled;
 *         ENTROPIC_ERROR_IDENTITY_NOT_FOUND for an unknown tier;
 *         ENTROPIC_ERROR_ALREADY_RUNNING when this session has a turn in
 *         flight; ENTROPIC_ERROR_INVALID_ARGUMENT for a NULL tier, input or
 *         callback.
 * @threadsafety NOT serialized. See entropic_run_session().
 * @req REQ-API-009
 * @req REQ-IDEN-001
 * @version 2.14.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_run_session_streaming_as(
    entropic_handle_t handle,
    const char* session_key,
    const char* tier_or_identity,
    const char* input,
    void (*on_token)(const char* token, size_t len, void* user_data),
    void* user_data,
    int* cancel_flag);

/**
 * @brief Read one session's conversation as a JSON array (gh#144).
 * @param handle Engine handle.
 * @param session_key Session to read; NULL or "" = default session.
 * @param messages_json Out: newly allocated JSON array (free with
 *                      entropic_free).
 * @return ENTROPIC_OK on success.
 * @threadsafety Serialized per-handle.
 * @req REQ-LOOP-001
 * @version 2.12.0
 *
 * @par Memory ownership
 * Caller must free *messages_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_context_get(
    entropic_handle_t handle,
    const char* session_key,
    char** messages_json);

/**
 * @brief Replace one session's conversation (gh#165, v2.13.0).
 *
 * The write counterpart `entropic_session_context_get` never had. Accepts
 * exactly what that call emits, so a host can snapshot on shutdown and
 * restore on start — which is what makes a session survive a process
 * restart, and what makes `entropic_release_model` (gh#164) usable: weights
 * and conversations get independent lifetimes.
 *
 * Replaces that session's conversation, runs NO turn and touches no model.
 * The only way to get messages in before this was `entropic_run_session`,
 * which appends and then RUNS — replaying a stored conversation that way
 * re-executes the whole agentic loop per message, tool calls included.
 *
 * @par What is refused, and what is not
 * Refuses `ENTROPIC_ERROR_ALREADY_RUNNING` when a run on THAT session is in
 * flight — the conversation a turn is appending to must not be swapped under
 * it. Every OTHER session stays mutable mid-run: a busy handle is not a
 * reason to refuse, only a busy conversation is.
 *
 * @par What restoring invalidates
 * The session's resident KV and its sequence slot are dropped, so the
 * restored history cannot decode against a prefix the old conversation left
 * behind. Its next turn costs a cold prefill, which is exactly what an
 * evicted session already costs.
 *
 * @param handle Engine handle.
 * @param session_key Session to replace; NULL or "" = default session.
 * @param messages_json JSON array of message objects, in the shape
 *        `entropic_session_context_get` emits.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL or unconfigured.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — messages_json is NULL or is
 *           not a parseable JSON array.
 *         - ENTROPIC_ERROR_ALREADY_RUNNING — a run on that session is in
 *           flight; the conversation was left untouched.
 * @threadsafety Serialized per-handle.
 * @req REQ-LOOP-010
 * @version 2.13.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_context_set(
    entropic_handle_t handle,
    const char* session_key,
    const char* messages_json);

/**
 * @brief Message count for one session (gh#144).
 * @param handle Engine handle.
 * @param session_key Session to count; NULL or "" = default session.
 * @param count Out: message count.
 * @return ENTROPIC_OK on success.
 * @threadsafety Serialized per-handle.
 * @req REQ-LOOP-001
 * @version 2.12.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_context_count(
    entropic_handle_t handle,
    const char* session_key,
    size_t* count);

/**
 * @brief Clear one session's history, leaving other sessions intact (gh#144).
 *
 * The unscoped entropic_context_clear() wipes EVERY session, which with more
 * than one caller active is never the right thing.
 *
 * @param handle Engine handle.
 * @param session_key Session to clear; NULL or "" = default session.
 * @return ENTROPIC_OK on success.
 * @threadsafety Serialized per-handle.
 * @req REQ-LOOP-001
 * @version 2.12.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_context_clear(
    entropic_handle_t handle,
    const char* session_key);

/**
 * @brief Forget a session entirely (gh#144).
 *
 * The default session ("") is cleared rather than erased, so the unscoped
 * accessors remain total.
 *
 * @param handle Engine handle.
 * @param session_key Session to drop.
 * @return ENTROPIC_OK on success.
 * @threadsafety Serialized per-handle.
 * @req REQ-LOOP-001
 * @version 2.12.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_drop(
    entropic_handle_t handle,
    const char* session_key);

/**
 * @brief List the sessions this handle currently holds (gh#144).
 * @param handle Engine handle.
 * @param sessions_json Out: newly allocated JSON array of
 *                      {key, messages} (free with entropic_free).
 * @return ENTROPIC_OK on success.
 * @threadsafety Serialized per-handle.
 * @req REQ-LOOP-001
 * @version 2.12.0
 *
 * @par Memory ownership
 * Caller must free *sessions_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_list(
    entropic_handle_t handle,
    char** sessions_json);

/* ── Named Workspaces (v2.13.0, gh#166) ───────────────── */

/**
 * @brief Create a named workspace rooted at a directory (gh#166).
 *
 * One resident model, many projects. A workspace owns its OWN built-in
 * and plugin MCP server instances rooted at `dir`, its own external MCP
 * servers, and its own delegation sandbox — because a server holds one
 * working directory, and two repositories cannot share one instance.
 * Weights, tiers and identity stay handle-wide, so opening a second
 * repository costs no model reload.
 *
 * Creating a workspace changes nothing for existing sessions: a session
 * that is never bound keeps using `mcp.working_dir` (else the process
 * cwd) exactly as before.
 *
 * A workspace's filesystem tools are HARD-confined to `dir`: whatever the
 * host set for `mcp.filesystem.allow_outside_root`, `outside_root_allow`
 * or `entropic_set_path_approval_callback`, a path outside `dir` is
 * refused ("Path escapes project root: ..."), because outside one
 * workspace is inside another (v2.13.0). `outside_root_deny` still
 * applies — it can only narrow.
 *
 * @param handle Engine handle (must be configured).
 * @param name Workspace name, unique per handle. Non-empty.
 * @param dir Existing directory the workspace's tools resolve against.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle not configured.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — NULL/empty name or dir, a
 *           name already in use, or a dir that is not a directory.
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @req REQ-MCP-027
 * @version 2.13.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_workspace_create(
    entropic_handle_t handle,
    const char* name,
    const char* dir);

/**
 * @brief Bind a session to a workspace (gh#166).
 *
 * Every tool call that session makes — and every delegation sandbox it
 * opens — then resolves against that workspace's root and servers.
 *
 * Binding is ONCE per session. A session that already holds messages is
 * refused: its conversation cites paths relative to the root it was
 * working in, and silently re-rooting it would make every one of those
 * citations wrong without a single error.
 *
 * @param handle Engine handle (must be configured).
 * @param session_key Session key; "" (or NULL) is the default session.
 * @param name Workspace name previously passed to
 *        `entropic_workspace_create`.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle not configured, or the
 *           session already holds messages.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — unknown workspace name.
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @req REQ-MCP-027
 * @version 2.13.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_bind_workspace(
    entropic_handle_t handle,
    const char* session_key,
    const char* name);

/**
 * @brief Give a workspace its own app_context (gh#179).
 *
 * One resident model serving several repositories: each workspace's
 * sessions are seeded with the handle's constitution and tier identity,
 * and THIS text in the app_context slot instead of the handle's. Taken
 * verbatim, like `app_context: {content: ...}` (gh#141).
 *
 * Applies to every session bound to the workspace whose conversation has
 * not started — a started conversation keeps the system message it was
 * seeded with. Bind order does not matter. A delegated child of a bound
 * session gets the workspace's prompt for its tier too.
 *
 * A workspace can also take its text from a file in its root, opt-in, via
 * the `workspace_app_context` config key (e.g. `.entropic/ENTROPIC.md`);
 * this call overrides whatever that loaded.
 *
 * @param handle Engine handle (must be configured).
 * @param name Workspace name previously passed to entropic_workspace_create().
 * @param app_context The workspace's app_context text; "" = no app_context
 *        for this workspace; NULL = drop the override and use the handle's.
 * @return ENTROPIC_OK on success, otherwise the error below.
 * @retval ENTROPIC_ERROR_INVALID_HANDLE handle is NULL.
 * @retval ENTROPIC_ERROR_INVALID_STATE handle not configured.
 * @retval ENTROPIC_ERROR_INVALID_ARGUMENT NULL/empty or unknown name.
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @req REQ-MCP-027
 * @version 2.14.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_workspace_set_app_context(
    entropic_handle_t handle,
    const char* name,
    const char* app_context);

/**
 * @brief Get the number of messages in the conversation.
 *
 * @param handle Engine handle.
 * @param[out] count Output: number of messages.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — count is NULL.
 *
 * @threadsafety Thread-safe (read-only).
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.0.1
 */
ENTROPIC_EXPORT entropic_error_t entropic_context_count(
    entropic_handle_t handle,
    size_t* count);

/**
 * @brief Read current context-window pressure for the active tier.
 *
 * Returns the same (used, capacity) pair the engine's
 * core.context_manager logs at info level. Cheap — counts tokens
 * across the current conversation against the active tier's
 * `context_length`. Suitable for ~1 Hz consumer polling (e.g. a
 * "6727/32768 tokens (20%)" UI gauge).
 *
 * @param handle Engine handle.
 * @param[out] tokens_used Output: tokens currently in the conversation.
 * @param[out] capacity Output: configured context_length for the
 *             active tier.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — either out pointer is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — engine has no active tier
 *           (rare; before first tier_lock / configure).
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.1.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_context_usage(
    entropic_handle_t handle,
    size_t* tokens_used,
    size_t* capacity);

/**
 * @brief Context-window pressure of one session (gh#230, v2.15.0).
 *
 * The session-keyed form of entropic_context_usage. The event form is the
 * ENTROPIC_HOOK_ON_CONTEXT_USAGE info hook, which fires after each
 * generation and each compaction with the same numbers.
 *
 * @param handle Engine handle.
 * @param session_key Session ("" or NULL = the default session).
 * @param[out] tokens_used Output: tokens in that session's conversation.
 * @param[out] capacity Output: the active tier's context_length.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — either out pointer is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — no active tier yet.
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_session_context_usage(
    entropic_handle_t handle,
    const char* session_key,
    size_t* tokens_used,
    size_t* capacity);

/**
 * @brief Convert a JSON Schema to a GBNF grammar (gh#231, v2.15.0).
 *
 * Uses llama.cpp's own converter, so the grammar is what its sampler
 * expects. Pair it with the per-call "grammar" option of
 * entropic_run_session_opts to make a final, typed-artifact turn. A
 * grammar-bound turn cannot make tool calls.
 *
 * @param schema_json JSON Schema document as JSON text.
 * @param[out] gbnf Output: malloc'd GBNF. Caller frees with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — a NULL argument.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — unparseable JSON or an
 *           unsupported schema.
 *
 * @threadsafety Thread-safe (no handle).
 * @req REQ-API-005
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_json_schema_to_gbnf(
    const char* schema_json,
    char** gbnf);

/**
 * @brief Save a tier's KV-cache state to a file (gh#23 MVP item 13).
 *
 * Persists the active backend's KV cache (sequence 0) for the named
 * tier to disk. Useful for warm-restart scenarios: save after the
 * system prompt + identity is prefilled, then on a fresh process
 * `entropic_state_load` skips re-tokenizing + decoding that prefix.
 *
 * @param handle Engine handle.
 * @param tier_name Tier whose backend KV cache to capture.
 * @param path Destination file path (will be truncated/created).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — tier_name or path is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — tier not active.
 *         - ENTROPIC_ERROR_IO — file write failure.
 *         - ENTROPIC_ERROR_INTERNAL — backend save_state returned false.
 *
 * @par Format
 * v2.14.8 (gh#146): a header, then the llama.cpp `llama_state_get_data`
 * bytes. The header is `ENTROPIC-KV\n`, a little-endian uint32 length, and
 * JSON naming the tier's model (a GGUF metadata digest), the vendored
 * llama.cpp revision and the cache types. `entropic_state_load` checks it.
 * Files written before v2.14.8 carry no header and are refused.
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.14.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_state_save(
    entropic_handle_t handle,
    const char* tier_name,
    const char* path);

/**
 * @brief Restore a tier's KV-cache state from a file (gh#23 MVP item 13).
 *
 * Counterpart to `entropic_state_save`. v2.14.8 (gh#146): the file's
 * header must name this tier's model, the same llama.cpp revision and the
 * same cache types. It is checked before the tier's model is loaded, so a
 * stale or foreign file is refused without loading anything.
 *
 * @param handle Engine handle.
 * @param tier_name Tier whose backend KV cache to restore.
 * @param path Source file path.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — tier_name or path is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — tier not active.
 *         - ENTROPIC_ERROR_IO — file read failure or empty file.
 *         - ENTROPIC_ERROR_STATE_INCOMPATIBLE — no header (saved before
 *           v2.14.8), or the header names another model, llama.cpp
 *           revision or cache type; entropic_last_error names the field.
 *         - ENTROPIC_ERROR_INTERNAL — backend restore_state returned false.
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-API-005
 * @req REQ-ABI-001
 * @version 2.14.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_state_load(
    entropic_handle_t handle,
    const char* tier_name,
    const char* path);

/**
 * @brief Get loop metrics from the most recent run as JSON.
 *
 * Populates *out with a malloc'd JSON string containing flat fields
 * (iterations, tool_calls, tokens_used, errors, duration_ms) and a
 * per_tier object keyed by tier name. Caller must entropic_free(*out).
 *
 * `generations` holds one record per generation (gh#154); since v2.15.0
 * each also carries ttft_ms, tier and session (gh#261).
 *
 * v2.15.0 (gh#261): `ttft` holds time-to-first-token aggregates, each as
 * {count, first_ms, mean_ms, max_ms}:
 * - `ttft.runs[session]`: that session's current or last run (a run starts
 *   when its turn is claimed);
 * - `ttft.per_tier[tier]`: since the handle started.
 *
 * @param handle Engine handle.
 * @param[out] out Output: malloc'd JSON string. Caller frees via entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — out is NULL.
 *
 * @threadsafety Thread-safe (read-only).
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_metrics_json(
    entropic_handle_t handle,
    char** out);

/* ── Delegation Callbacks (v2.1.5, gh#29) ──────────────── */

/**
 * @brief Consumer decision returned from delegation callbacks.
 *
 * Used by both `ent_delegation_start_cb` (gate the delegation before it
 * runs) and `ent_delegation_complete_cb` (decide what to do with the
 * resulting patch).
 *
 * @version 2.1.5
 */
typedef enum {
    ENT_DECISION_ACCEPT = 0,
    ENT_DECISION_REJECT = 1
} ent_decision_t;

/**
 * @brief Request describing a delegation that is about to run.
 *
 * Passed to `ent_delegation_start_cb`. All pointers are owned by the
 * engine and valid only for the callback's duration — copy any string
 * the consumer needs to retain.
 *
 * @version 2.1.5
 */
typedef struct {
    const char* delegation_id;   ///< Short id ("d1", "d2", "pipeline")
    const char* target_tier;     ///< Tier name (e.g. "researcher")
    const char* task;            ///< Task description text
    int depth;                   ///< Delegation depth (1 = top-level child)
    int is_pipeline;             ///< 1 for pipeline stages, 0 for single
} ent_delegation_request_t;

/**
 * @brief Result of a finalized delegation, delivered to the consumer.
 *
 * Passed to `ent_delegation_complete_cb`. The engine NEVER applies the
 * patch — that is the consumer's responsibility (typically through
 * `entropic.helpers.apply_patch` on the Python side, or `git apply` in
 * the consumer's own logic, with the user's explicit consent).
 *
 * All pointers are owned by the engine and valid only for the
 * callback's duration. The patch buffer is a unified diff produced by
 * `git diff --no-index --binary` and is suitable for `git apply` in any
 * tree. `files_touched` is a NULL-terminated array of relative paths.
 *
 * @version 2.1.5
 */
typedef struct {
    const char* delegation_id;   ///< Short id (matches request)
    const char* target_tier;     ///< Tier that executed
    int success;                 ///< 1 if child reached COMPLETE, 0 otherwise
    const char* summary;         ///< Final summary text from the child
    const char* patch;           ///< Unified diff (may be empty string)
    size_t patch_len;            ///< Byte length of patch (excluding NUL)
    const char* const* files_touched; ///< NULL-terminated array of relpaths
    size_t files_touched_len;    ///< Count (excluding the NULL terminator)
} ent_delegation_result_t;

/**
 * @brief Callback fired before a delegation runs.
 *
 * The consumer can return `ENT_DECISION_REJECT` to abort the delegation
 * before any child loop runs (defense-in-depth gate for user consent or
 * policy enforcement). On REJECT the engine records a failure result
 * and returns control to the parent loop without spawning a child.
 *
 * @param req Request descriptor (engine-owned, callback-scoped).
 * @param user_data Pointer passed to `entropic_set_delegation_callbacks`.
 * @return ENT_DECISION_ACCEPT to proceed, ENT_DECISION_REJECT to abort.
 * @version 2.1.5
 */
typedef ent_decision_t (*ent_delegation_start_cb)(
    const ent_delegation_request_t* req, void* user_data);

/**
 * @brief Callback fired after a delegation produces a patch.
 *
 * Invoked once per delegation (and once per pipeline as a whole — the
 * pipeline shares a single sandbox). The engine discards the sandbox
 * directory regardless of the consumer's return value.
 *
 * @par Default-deny behavior
 * If no callback is registered (NULL), the engine writes the patch to
 * `~/.entropic/sandbox/<session-id>/pending/<delegation-id>.patch` and
 * logs at WARN — a diagnostic fallback, not a delivery channel
 * (path is session-scoped). Same path is used when the registered
 * callback returns `ENT_DECISION_REJECT`.
 *
 * @param res Result descriptor (engine-owned, callback-scoped).
 * @param user_data Pointer passed to `entropic_set_delegation_callbacks`.
 * @return ENT_DECISION_ACCEPT if the consumer took responsibility for
 *         the patch (the engine simply discards the sandbox);
 *         ENT_DECISION_REJECT to dump the patch to the pending dir for
 *         later inspection.
 * @version 2.1.5
 */
typedef ent_decision_t (*ent_delegation_complete_cb)(
    const ent_delegation_result_t* res, void* user_data);

/**
 * @brief Register start/complete callbacks for delegations.
 *
 * Both callbacks are optional. Passing NULL for either clears that
 * slot. A typical consumer registers `on_complete` to receive patches
 * and (optionally) `on_start` to gate or audit delegations before they
 * run.
 *
 * Replaces the pre-2.1.5 silent auto-merge-to-`develop` behavior that
 * caused gh#29 (engine corrupting the user's repo state): the engine
 * never runs `git checkout`, creates branches, commits or merges in the
 * user's repository, on any path.
 *
 * @par What "isolation" does and does not mean (gh#160, v2.13.0)
 * These callbacks fire only when `delegation.isolation: sandbox` is
 * configured. The default is `none`, and under `none` a delegated child
 * uses the SAME working directory as its parent — its edits land in the
 * project directly and NO patch is produced. Every release from v2.1.5
 * to v2.12.2 behaved that way regardless of configuration, because the
 * directory-swap callback had no production caller; the claim that the
 * engine "never writes to the user's project directory" described an
 * intention, not the shipped wiring. With `sandbox` it is true again:
 * the child's tools are pointed at
 * `~/.entropic/sandbox/<session>/<delegation-id>/`, and the diff comes
 * back here for the consumer to apply with the user's consent.
 * External (stdio/SSE) MCP servers cannot be moved into the sandbox, so
 * a delegation whose child can reach one that does not declare
 * `readOnlyHint: true` is refused rather than run uncontained.
 *
 * @param handle Engine handle.
 * @param on_start Pre-delegation gate callback (NULL to clear).
 * @param on_complete Post-delegation result callback (NULL to clear).
 * @param user_data Pointer forwarded to both callbacks.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle. Callbacks fire on the thread
 *        that is running the parent turn — a child loop runs inline on
 *        it, not on a thread of its own — so with `concurrent_sessions`
 *        on (the v2.13.0 default) they may fire from several run
 *        threads at once and must be thread-safe.
 * @req REQ-API-010
 * @req REQ-DELEG-002
 * @req REQ-DELEG-005
 * @req REQ-API-005
 * @version 2.1.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_delegation_callbacks(
    entropic_handle_t handle,
    ent_delegation_start_cb on_start,
    ent_delegation_complete_cb on_complete,
    void* user_data);

/* ── Outside-Root Path Approval (v2.13.0) ─────────────── */

/**
 * @brief What a filesystem tool is about to do with a path.
 *
 * `read_file` and `list_directory` READ; `write_file` and `edit_file`
 * WRITE.
 *
 * @version 2.13.0
 */
typedef enum {
    ENT_PATH_ACCESS_READ = 0,
    ENT_PATH_ACCESS_WRITE = 1
} ent_path_access_t;

/**
 * @brief One filesystem access OUTSIDE the project root, awaiting the
 *        host's decision.
 *
 * Passed to `ent_path_approval_cb`. Every string is engine-owned and valid
 * only for the callback's duration — copy what must be retained. `path` is
 * the CANONICAL path the tool resolved (symlinks and `..` already
 * resolved), so what the host shows the user is what would be touched,
 * not what the model typed.
 *
 * @version 2.13.0
 */
typedef struct {
    const char* path;         ///< Canonical absolute path outside the root
    const char* root;         ///< Canonical project root it lies outside
    const char* tool;         ///< Fully-qualified tool ("filesystem.write_file")
    ent_path_access_t access; ///< READ or WRITE
    const char* session_key;  ///< Session running the call ("" = default)
} ent_path_approval_request_t;

/**
 * @brief Host decision for one outside-root filesystem access.
 *
 * Consulted only under `mcp.filesystem.allow_outside_root: optional` (the
 * default), and only for a path that is outside the root AND matches
 * neither `outside_root_deny` (always refused, never asked) nor
 * `outside_root_allow` (always served, never asked). One call per tool
 * call — the engine remembers nothing between them.
 *
 * @param req Request descriptor (engine-owned, callback-scoped).
 * @param user_data Pointer passed to `entropic_set_path_approval_callback`.
 * @return ENT_DECISION_ACCEPT to serve this one access;
 *         ENT_DECISION_REJECT to refuse it — the model then receives a
 *         tool error beginning `outside_root_rejected:`.
 * @version 2.13.0
 */
typedef ent_decision_t (*ent_path_approval_cb)(
    const ent_path_approval_request_t* req, void* user_data);

/**
 * @brief Register the approver for filesystem access outside the root.
 *
 * `mcp.filesystem.allow_outside_root` is tri-state: `false` refuses every
 * path outside the root, `true` serves every one, and `optional` — the
 * default since v2.13.0 — asks THIS callback. With no callback registered,
 * `optional` REFUSES, with a tool error beginning
 * `outside_root_approval_required:` that names the path and says how to
 * configure access. It never fails open.
 *
 * Until v2.13.0 the bundled `data/default_config.yaml` set the flag to
 * `true`, so every consumer on bundled defaults gave the model unconfined
 * read and write of the whole filesystem. A host that relied on that must
 * now choose: register this callback, pre-approve directories with
 * `outside_root_allow`, or set `allow_outside_root: true` explicitly.
 *
 * @par Not approval: permissions.auto_approve
 * `permissions.auto_approve` does NOT approve an outside-root access. It
 * skips per-TOOL permission prompts; it does not widen the filesystem
 * boundary. An auto_approve host that wants outside access uses
 * `outside_root_allow` or `allow_outside_root: true`.
 *
 * @par Not consulted: named workspaces
 * A session bound to a workspace (`entropic_workspace_create`) is
 * confined to that workspace's root unconditionally: its servers ignore
 * this callback and `outside_root_allow`, because outside one workspace
 * is inside another (gh#166).
 *
 * @param handle Engine handle. Registration before `entropic_configure*`
 *        is kept and applied when the servers are built.
 * @param cb Approver, or NULL to clear (escapes then refuse).
 * @param user_data Pointer forwarded to `cb`.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Thread-safe. `cb` fires on the thread running the turn
 *        that made the tool call — with `concurrent_sessions` on, several
 *        at once — so it must be thread-safe, and it may block (to ask a
 *        person) without holding up other sessions' registration.
 * @req REQ-MCP-021
 * @req REQ-API-010
 * @req REQ-API-005
 * @version 2.13.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_path_approval_callback(
    entropic_handle_t handle,
    ent_path_approval_cb cb,
    void* user_data);

/* ── Validation Retry Controls (v2.1.5, gh#30) ───────── */

/**
 * @brief Stream-side callback fired between constitutional revision passes.
 *
 * Lets consumers split rendered output between attempt N and attempt N+1
 * cleanly instead of inferring boundaries from rejection timing. Fires
 * immediately before the engine begins re-streaming a revised attempt.
 *
 * @param attempt_n Index of the attempt about to start (1-based — the
 *        first revision pass after the original generation is N=1).
 * @param user_data Pointer passed to `entropic_set_attempt_boundary_cb`.
 * @version 2.1.5
 */
typedef void (*ent_validation_attempt_boundary_cb)(
    int attempt_n, void* user_data);

/**
 * @brief Toggle automatic constitutional revision after rejection.
 *
 * When `enabled` is true (the default), the engine immediately injects
 * critique feedback into the conversation and re-streams attempt N+1
 * after each failing constitutional pass. When `enabled` is false, the
 * engine instead stops after the first failing critique and surfaces
 * the rejection through `entropic_validation_last_result()` with
 * verdict `paused_pending_consumer`. The consumer is then expected to
 * call either `entropic_validation_resume_retry()` (opt into revision)
 * or `entropic_validation_accept_last()` (treat the rejected attempt as
 * the final answer).
 *
 * @param handle Engine handle.
 * @param enabled True to restore default auto-revision (the pre-2.1.5
 *        behavior); false to disable it.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Thread-safe.
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_validation_set_auto_retry(
    entropic_handle_t handle,
    int enabled);

/**
 * @brief Opt the engine into running the constitutional revision pass.
 *
 * Resumes auto-revision for the currently paused validation state (set
 * by the most recent `entropic_run()` when auto-retry was disabled and
 * a critique failed). Runs synchronously and updates the conversation
 * with the revised content. If no validation is paused this is a no-op.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — no paused validation.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_validation_resume_retry(
    entropic_handle_t handle);

/**
 * @brief Finalize the last attempt as the turn's response.
 *
 * Used after `entropic_validation_set_auto_retry(handle, false)` has
 * paused the engine on a critique rejection: instructs the engine to
 * keep the rejected attempt as-is (i.e. the user overrode the
 * validator). Clears the paused validation state and updates the last
 * validation result to verdict `passed_consumer_override`.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — no paused validation.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_validation_accept_last(
    entropic_handle_t handle);

/**
 * @brief Register an attempt-boundary callback for the validator.
 *
 * Fires once per revision pass with the upcoming attempt number. Pass
 * NULL to clear. The callback runs on the engine's generation thread —
 * keep it short and non-blocking.
 *
 * @param handle Engine handle.
 * @param cb Attempt-boundary callback (NULL to clear).
 * @param user_data Pointer forwarded to `cb`.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-API-010
 * @req REQ-VALID-003
 * @req REQ-API-005
 * @version 2.1.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_set_attempt_boundary_cb(
    entropic_handle_t handle,
    ent_validation_attempt_boundary_cb cb,
    void* user_data);

/* ── External MCP Servers (v1.8.7) ───────────────────── */

/**
 * @brief Register an external MCP server at runtime.
 *
 * Connects to the server immediately. For stdio: spawns child process.
 * For SSE: connects to HTTP endpoint.
 *
 * @warning The two transports differ in how they answer an interrupt, and
 *          the choice is made HERE, so it is stated here. A stdio server's
 *          in-flight call aborts within ~100ms of entropic_interrupt() and
 *          the suppression is released at the start of the next run
 *          (gh#150). An SSE server has NO interrupt support: an in-flight
 *          request runs to completion or to its own timeout, and
 *          entropic_interrupt() does not shorten it. A consumer cannot
 *          otherwise tell which behaviour it gets, because the transport
 *          is implied by the shape of config_json rather than named.
 *
 * @param handle Engine handle.
 * @param name Unique server name (null-terminated).
 * @param config_json JSON configuration:
 *   Stdio: {"command":"...","args":[...],"env":{...}}
 *   SSE:   {"url":"http://..."}
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — name or config_json is NULL.
 *         - ENTROPIC_ERROR_SERVER_ALREADY_EXISTS — name already registered.
 *         - ENTROPIC_ERROR_CONNECTION_FAILED — transport connect failed.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-025
 * @req REQ-API-005
 * @version 1.8.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_register_mcp_server(
    entropic_handle_t handle,
    const char* name,
    const char* config_json);

/**
 * @brief Deregister an external MCP server.
 *
 * Disconnects and removes the server. In-progress tool calls
 * are not interrupted but subsequent calls will fail.
 *
 * @param handle Engine handle.
 * @param name Server name to remove (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — name is NULL.
 *         - ENTROPIC_ERROR_SERVER_NOT_FOUND — name not registered.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-025
 * @req REQ-API-005
 * @version 1.8.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_deregister_mcp_server(
    entropic_handle_t handle,
    const char* name);

/**
 * @brief List all MCP servers with status information.
 *
 * Returns both in-process and external servers.
 *
 * @param handle Engine handle.
 * @return JSON string: {"servers":{"name":{...ServerInfo...},...}}.
 *         Caller must free with entropic_free(). NULL on error.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-025
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.8.7
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_list_mcp_servers(
    entropic_handle_t handle);

/* ── Storage (v1.8.8) ────────────────────────────────── */

/**
 * @brief Open or create a SQLite storage backend.
 *
 * Initializes persistent storage for conversations, delegations, and
 * session logs. The database file is created if it does not exist.
 * Storage is optional — the engine operates in-memory without it.
 *
 * @param handle Engine handle.
 * @param db_path Path to SQLite database file.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — db_path is NULL.
 *         - ENTROPIC_ERROR_STORAGE_FAILED — database open/init failed.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-STOR-001
 * @req REQ-API-005
 * @version 1.8.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_storage_open(
    entropic_handle_t handle,
    const char* db_path);

/**
 * @brief Close the storage backend and flush pending writes.
 *
 * No-op if storage was never opened.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-STOR-001
 * @req REQ-API-005
 * @version 1.8.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_storage_close(
    entropic_handle_t handle);

/* ── Identity (v1.8.9) ───────────────────────────────── */

/**
 * @brief Load an identity by name from the configuration.
 *
 * Resolves the identity name against the loaded config, loads the
 * identity's system prompt and tool filter, and sets it as the
 * active identity for subsequent entropic_run() calls.
 *
 * @param handle Engine handle.
 * @param identity_name Null-terminated identity name (e.g., "eng", "lead").
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — identity_name is NULL.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — name not in config.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — identity config malformed.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 1.8.9
 */
ENTROPIC_EXPORT entropic_error_t entropic_load_identity(
    entropic_handle_t handle,
    const char* identity_name);

/**
 * @brief Get the current active identity as a JSON string.
 *
 * Returns a JSON object with identity name, system prompt hash,
 * allowed_tools list, and phase configuration.
 *
 * @param handle Engine handle.
 * @param[out] identity_json Output: JSON string. Caller must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — identity_json is NULL.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — no identity loaded.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.8.9
 *
 * @par Memory ownership
 * Caller must free *identity_json with entropic_free().
 */
ENTROPIC_EXPORT entropic_error_t entropic_get_identity(
    entropic_handle_t handle,
    char** identity_json);

/* ── Hooks (v1.9.1) ──────────────────────────────────── */

/**
 * @brief Register a callback for an engine hook point.
 *
 * Multiple callbacks can be registered for the same hook point.
 * They execute in ascending priority order (0 = highest priority).
 * A pre-hook returning non-zero cancels the operation.
 * A pre-hook returning modified JSON (via context_json out-param)
 * modifies the operation's input.
 *
 * @param handle     Engine handle.
 * @param hook_point The hook point to register for.
 * @param callback   Function pointer invoked when the hook fires.
 * @param user_data  Opaque pointer passed to callback.
 * @param priority   Execution priority (0 = first, higher = later).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — callback is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — invalid hook_point value.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-HOOK-001
 * @req REQ-API-005
 * @version 1.9.1
 */
ENTROPIC_EXPORT entropic_error_t entropic_register_hook(
    entropic_handle_t handle,
    entropic_hook_point_t hook_point,
    entropic_hook_callback_t callback,
    void* user_data,
    int priority);

/**
 * @brief Deregister a previously registered hook callback.
 *
 * Matches on (hook_point, callback, user_data) triple. If no match
 * is found, returns ENTROPIC_OK (idempotent).
 *
 * @param handle     Engine handle.
 * @param hook_point The hook point to deregister from.
 * @param callback   The callback function pointer to remove.
 * @param user_data  The user_data that was passed during registration.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-HOOK-001
 * @req REQ-API-005
 * @version 1.9.1
 */
ENTROPIC_EXPORT entropic_error_t entropic_deregister_hook(
    entropic_handle_t handle,
    entropic_hook_point_t hook_point,
    entropic_hook_callback_t callback,
    void* user_data);

/* ── LoRA Adapters (v1.9.2) ───────────────────────────── */

/**
 * @brief Load a LoRA adapter into RAM.
 *
 * @param handle Engine handle.
 * @param adapter_name Unique adapter identifier.
 * @param adapter_path Path to the LoRA .gguf file.
 * @param base_model_path Base model this adapter targets (must be loaded).
 * @param scale LoRA scaling factor (1.0 = full strength).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_MODEL_NOT_FOUND — base model not loaded.
 *         - ENTROPIC_ERROR_ADAPTER_LOAD_FAILED — adapter file invalid.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — adapter already loaded.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @version 1.9.2
 */
ENTROPIC_EXPORT entropic_error_t entropic_adapter_load(
    entropic_handle_t handle,
    const char* adapter_name,
    const char* adapter_path,
    const char* base_model_path,
    float scale);

/**
 * @brief Unload a LoRA adapter.
 *
 * @param handle Engine handle.
 * @param adapter_name Adapter to unload.
 * @return ENTROPIC_OK on success. Idempotent if already COLD.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @version 1.9.2
 */
ENTROPIC_EXPORT entropic_error_t entropic_adapter_unload(
    entropic_handle_t handle,
    const char* adapter_name);

/**
 * @brief Swap the active LoRA adapter.
 *
 * @param handle Engine handle.
 * @param adapter_name Adapter to activate (must be WARM or HOT).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_ADAPTER_NOT_FOUND — adapter not loaded.
 *         - ENTROPIC_ERROR_ADAPTER_SWAP_FAILED — swap failed.
 *         - ENTROPIC_ERROR_ADAPTER_CANCELLED — hook cancelled.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @version 1.9.2
 */
ENTROPIC_EXPORT entropic_error_t entropic_adapter_swap(
    entropic_handle_t handle,
    const char* adapter_name);

/**
 * @brief Query adapter state.
 *
 * @param handle Engine handle.
 * @param adapter_name Adapter identifier.
 * @return State as int: 0=COLD, 1=WARM, 2=HOT. -1 if not found.
 *
 * @threadsafety Thread-safe.
 * @req REQ-INFER-023
 * @req REQ-API-005
 * @version 1.9.2
 */
ENTROPIC_EXPORT int entropic_adapter_state(
    entropic_handle_t handle,
    const char* adapter_name);

/**
 * @brief Get adapter info as JSON.
 *
 * @param handle Engine handle.
 * @param adapter_name Adapter identifier.
 * @return JSON string with adapter metadata. Caller frees with
 *         entropic_free(). NULL if adapter not found.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-023
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.2
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_adapter_info(
    entropic_handle_t handle,
    const char* adapter_name);

/**
 * @brief List all adapters as JSON array.
 *
 * @param handle Engine handle.
 * @return JSON array of AdapterInfo objects. Caller frees with
 *         entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-023
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.2
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_adapter_list(entropic_handle_t handle);

/* ── Grammar Registry (v1.9.3) ───────────────────────── */

/**
 * @brief Register a grammar by key from a GBNF content string.
 *
 * @param handle Engine handle.
 * @param key Unique grammar name (null-terminated).
 * @param gbnf_content Raw GBNF grammar string (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — key or gbnf_content is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — key already exists.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-007
 * @req REQ-API-005
 * @version 1.9.3
 */
ENTROPIC_EXPORT entropic_error_t entropic_grammar_register(
    entropic_handle_t handle,
    const char* key,
    const char* gbnf_content);

/**
 * @brief Register a grammar from a file path.
 *
 * @param handle Engine handle.
 * @param key Grammar name (if NULL, uses filename stem).
 * @param path Path to .gbnf file (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — path is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — key already exists.
 *         - ENTROPIC_ERROR_LOAD_FAILED — file unreadable.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-007
 * @req REQ-API-005
 * @version 1.9.3
 */
ENTROPIC_EXPORT entropic_error_t entropic_grammar_register_file(
    entropic_handle_t handle,
    const char* key,
    const char* path);

/**
 * @brief Remove a grammar from the registry.
 *
 * @param handle Engine handle.
 * @param key Grammar name (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — key is NULL.
 *         - ENTROPIC_ERROR_GRAMMAR_NOT_FOUND — key not registered.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-007
 * @req REQ-API-005
 * @version 1.9.3
 */
ENTROPIC_EXPORT entropic_error_t entropic_grammar_deregister(
    entropic_handle_t handle,
    const char* key);

/**
 * @brief Get grammar content by key.
 *
 * @param handle Engine handle.
 * @param key Grammar name (null-terminated).
 * @return GBNF content string. Caller frees with entropic_free().
 *         NULL if key not found.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-007
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.3
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_grammar_get(
    entropic_handle_t handle,
    const char* key);

/**
 * @brief Validate a GBNF grammar string without registering.
 *
 * @param gbnf_content Raw GBNF string to validate (null-terminated).
 * @return NULL on success (valid grammar). Error description string on
 *         failure. Caller frees with entropic_free().
 *
 * @note This is a static function — does not require an engine handle.
 *       Can be called before engine initialization.
 *
 * @threadsafety Thread-safe.
 * @req REQ-INFER-007
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.9.3
 *
 * @par Memory ownership
 * Caller must free non-NULL returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_grammar_validate(const char* gbnf_content);

/**
 * @brief List all registered grammars as JSON array.
 *
 * @param handle Engine handle.
 * @return JSON array of grammar metadata objects:
 *         [{"key":"compactor","source":"bundled","validated":true}, ...]
 *         Content strings are NOT included (use entropic_grammar_get).
 *         Caller frees with entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-007
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.3
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_grammar_list(entropic_handle_t handle);

/* ── GPU Resource Profiles (v1.9.7) ──────────────────── */

/**
 * @brief Register a custom GPU resource profile.
 *
 * @param handle Engine handle.
 * @param profile_json JSON string: {"name":"...", "n_batch":N,
 *        "n_threads":N, "n_threads_batch":N, "description":"..."}.
 *        Only "name" is required; other fields default.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — profile_json is NULL.
 *         - ENTROPIC_ERROR_ALREADY_EXISTS — name already registered.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @version 1.9.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_profile_register(
    entropic_handle_t handle,
    const char* profile_json);

/**
 * @brief Remove a GPU resource profile.
 *
 * @param handle Engine handle.
 * @param name Profile name (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_PROFILE_NOT_FOUND — name not registered.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-019
 * @req REQ-API-005
 * @version 1.9.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_profile_deregister(
    entropic_handle_t handle,
    const char* name);

/**
 * @brief Get a profile by name as JSON.
 *
 * @param handle Engine handle.
 * @param name Profile name (null-terminated).
 * @return JSON string of GPUResourceProfile fields.
 *         NULL if handle is NULL or name not found.
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-019
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.7
 */
ENTROPIC_EXPORT char* entropic_profile_get(
    entropic_handle_t handle,
    const char* name);

/**
 * @brief List all registered profiles as JSON array.
 *
 * @param handle Engine handle.
 * @return JSON array of profile objects.
 *         NULL if handle is NULL.
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-019
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.7
 */
ENTROPIC_EXPORT char* entropic_profile_list(entropic_handle_t handle);

/* ── Throughput Query (v1.9.7) ───────────────────────── */

/**
 * @brief Get current throughput estimate for a model.
 *
 * @param handle Engine handle.
 * @param model_path Path to the model (same key as ModelConfig.path).
 * @return Tokens per second (EWMA). 0.0 if no data or handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-021
 * @req REQ-API-005
 * @version 1.9.7
 */
ENTROPIC_EXPORT double entropic_throughput_tok_per_sec(
    entropic_handle_t handle,
    const char* model_path);

/**
 * @brief Reset throughput tracking data for a model.
 *
 * @param handle Engine handle.
 * @param model_path Model path. NULL = reset all models.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-021
 * @req REQ-API-005
 * @version 1.9.7
 */
ENTROPIC_EXPORT void entropic_throughput_reset(
    entropic_handle_t handle,
    const char* model_path);

/* ── MCP Authorization (v1.9.4) ──────────────────────── */

/**
 * @brief Access level enum for MCP authorization.
 * @version 1.9.4
 */
typedef enum {
    ENTROPIC_MCP_ACCESS_NONE  = 0, ///< No access
    ENTROPIC_MCP_ACCESS_READ  = 1, ///< Read-only operations
    ENTROPIC_MCP_ACCESS_WRITE = 2, ///< Read + write operations
} entropic_mcp_access_level_t;

/**
 * @brief Grant an MCP tool key to an identity.
 *
 * If the identity has no key set, one is created automatically
 * (enabling enforcement).
 *
 * @param handle Engine handle.
 * @param identity_name Identity/tier name (null-terminated).
 * @param pattern Tool pattern string (null-terminated).
 * @param level Access level to grant.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — identity_name or pattern is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 1.9.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_grant_mcp_key(
    entropic_handle_t handle,
    const char* identity_name,
    const char* pattern,
    entropic_mcp_access_level_t level);

/**
 * @brief Revoke an MCP tool key from an identity.
 *
 * @param handle Engine handle.
 * @param identity_name Identity/tier name (null-terminated).
 * @param pattern Tool pattern string (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — identity_name or pattern is NULL.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — identity not registered.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 1.9.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_revoke_mcp_key(
    entropic_handle_t handle,
    const char* identity_name,
    const char* pattern);

/**
 * @brief Check if a tool call is authorized for an identity.
 *
 * @param handle Engine handle.
 * @param identity_name Identity/tier name (null-terminated).
 * @param tool_name Fully-qualified tool name (null-terminated).
 * @param level Required access level.
 * @return 1 if authorized, 0 if denied, -1 on error.
 *
 * @threadsafety Thread-safe.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 1.9.4
 */
ENTROPIC_EXPORT int entropic_check_mcp_key(
    entropic_handle_t handle,
    const char* identity_name,
    const char* tool_name,
    entropic_mcp_access_level_t level);

/**
 * @brief List all MCP keys for an identity as JSON.
 *
 * @param handle Engine handle.
 * @param identity_name Identity/tier name (null-terminated).
 * @return JSON array of key objects. Caller frees with entropic_free().
 *         NULL if identity not found or error.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.4
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_list_mcp_keys(
    entropic_handle_t handle,
    const char* identity_name);

/**
 * @brief Grant a key from one identity to another.
 *
 * The granter must possess the key at >= the granted level.
 *
 * @param handle Engine handle.
 * @param granter Granting identity (null-terminated).
 * @param grantee Receiving identity (null-terminated).
 * @param pattern Tool pattern to grant (null-terminated).
 * @param level Access level to grant.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — either identity not registered.
 *         - ENTROPIC_ERROR_PERMISSION_DENIED — granter lacks the key.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 1.9.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_grant_mcp_key_from(
    entropic_handle_t handle,
    const char* granter,
    const char* grantee,
    const char* pattern,
    entropic_mcp_access_level_t level);

/**
 * @brief Serialize all identity key sets to JSON.
 *
 * @param handle Engine handle.
 * @return JSON object string. Caller frees with entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-010
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.4
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_serialize_mcp_keys(
    entropic_handle_t handle);

/**
 * @brief Deserialize all identity key sets from JSON.
 *
 * Replaces all current key sets with the deserialized state.
 *
 * @param handle Engine handle.
 * @param json JSON object string.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — json is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — parse failure.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-MCP-010
 * @req REQ-API-005
 * @version 1.9.4
 */
ENTROPIC_EXPORT entropic_error_t entropic_deserialize_mcp_keys(
    entropic_handle_t handle,
    const char* json);

/* ── Audit (v1.9.5) ──────────────────────────────────────── */

/**
 * @brief Flush the audit logger to disk immediately.
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — no audit logger configured.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-STOR-008
 * @req REQ-API-005
 * @version 1.9.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_audit_flush(
    entropic_handle_t handle);

/**
 * @brief Get the number of audit log entries recorded this session.
 * @param handle Engine handle.
 * @param[out] count Output: number of entries recorded.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — count is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — no audit logger configured.
 *
 * @threadsafety Lock-free read.
 * @req REQ-STOR-008
 * @req REQ-API-005
 * @version 1.9.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_audit_count(
    entropic_handle_t handle,
    size_t* count);

/**
 * @brief Read audit log entries from a JSONL file.
 *
 * Reads and parses entries from an audit.jsonl file. No tool calls
 * are executed — this is inspection only.
 *
 * @param handle Engine handle.
 * @param path Path to audit.jsonl file (null-terminated).
 * @param filter_json Filter criteria as JSON, or NULL for no filter.
 *        Format: {"caller_id": "eng", "tool_name": "filesystem.*"}
 *        All fields optional. Absent fields match everything.
 * @param[out] result_json Output: JSON array of audit entries.
 *             Caller must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — path or result_json is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — path cannot be read.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-STOR-008
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.5
 */
ENTROPIC_EXPORT entropic_error_t entropic_audit_read(
    entropic_handle_t handle,
    const char* path,
    const char* filter_json,
    char** result_json);

/* ── Dynamic Identity Management (v1.9.6) ────────────── */

/**
 * @brief Create a dynamic identity.
 *
 * @param handle Engine handle.
 * @param config_json Identity configuration as JSON string.
 *        Required fields: "name", "system_prompt", "focus" (array, min 1).
 *        Optional fields: "examples", "auto_chain", "allowed_tools"
 *        (non-empty; omit for every tool), "bash_commands", "mcp_keys"
 *        ([{"tool_pattern", "level": "READ"|"WRITE"}]), "interstitial",
 *        "routable", "explicit_completion".
 *
 * A dynamic identity runs on `routing.fallback_tier`'s model and sampling.
 * Since v2.14.7 (gh#225) the sampling and model fields ("grammar_id",
 * "adapter_path", "max_output_tokens", "temperature", "repeat_penalty",
 * "enable_thinking", "phases") and any unknown field are refused with
 * ENTROPIC_ERROR_INVALID_CONFIG and a last_error naming them; before, they
 * were accepted and ignored. Once created, the identity can be run with
 * entropic_run_as and the session variants.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — config_json is NULL.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — validation failed.
 *         - ENTROPIC_ERROR_LIMIT_REACHED — max_identities exceeded.
 *         - ENTROPIC_ERROR_ALREADY_EXISTS — name already taken.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 2.14.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_create_identity(
    entropic_handle_t handle,
    const char* config_json);

/**
 * @brief Update a dynamic identity.
 *
 * @param handle Engine handle.
 * @param name Identity name (null-terminated).
 * @param config_json Full replacement config as JSON string, with the
 *        fields entropic_create_identity accepts.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — name or config_json is NULL.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — identity doesn't exist.
 *         - ENTROPIC_ERROR_PERMISSION_DENIED — identity is static.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — validation failed.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 2.14.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_update_identity(
    entropic_handle_t handle,
    const char* name,
    const char* config_json);

/**
 * @brief Destroy a dynamic identity.
 *
 * @param handle Engine handle.
 * @param name Identity name (null-terminated).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — name is NULL.
 *         - ENTROPIC_ERROR_IDENTITY_NOT_FOUND — identity doesn't exist.
 *         - ENTROPIC_ERROR_PERMISSION_DENIED — identity is static.
 *         - ENTROPIC_ERROR_IN_USE — identity active in delegation.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 2.14.7
 */
ENTROPIC_EXPORT entropic_error_t entropic_destroy_identity(
    entropic_handle_t handle,
    const char* name);

/**
 * @brief Re-read the static identity files and the constitution (gh#234, v2.15.0).
 *
 * Maintainer design:
 * - A reload applies to NEW sessions only. Sessions in progress keep the
 *   system prompt they started with. One edge: a delegation child or
 *   pipeline stage created AFTER the reload starts a new conversation, so
 *   it gets the reloaded tier prompt, even inside an older session.
 * - The files are validated first. If one fails to load, nothing changes,
 *   and the call returns ENTROPIC_ERROR_INVALID_CONFIG with last_error
 *   naming the file.
 * - What reloads: identity prompt text, the constitution and app context,
 *   focus/examples, allowed_tools, bash_commands, phases, loop limits and
 *   explicit_completion.
 * - What does not: model, placement and sampler settings, which the
 *   orchestrator reads at configure time; those need a new handle.
 *
 * @param handle Engine handle.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_STATE — handle is not configured.
 *         - ENTROPIC_ERROR_INVALID_CONFIG — a file failed to load; the old
 *           configuration is kept.
 *
 * @threadsafety Serialized per-handle (api_mutex).
 * @req REQ-IDEN-002
 * @version 2.15.0
 */
ENTROPIC_EXPORT entropic_error_t entropic_reload_identities(
    entropic_handle_t handle);

/**
 * @brief Get identity configuration as JSON by name.
 *
 * v2.15.0 (gh#262): a read-only view a host can show. Fields:
 * - name, system_prompt (full text), origin ("static"|"dynamic");
 * - focus and examples (the role);
 * - allowed_tools, bash_commands, grammar_id, auto_chain;
 * - routable, interstitial, explicit_completion;
 * - max_iterations and max_tool_calls_per_turn (-1 = global);
 * - max_output_tokens, temperature and enable_thinking;
 * - phases: an object of phase name to the fields that phase sets;
 * - tier: {model, require_tool_call}, present only when a model tier of the
 *   same name is configured.
 * Before 2.15.0 only name, system_prompt and origin were returned.
 *
 * @param handle Engine handle.
 * @param name Identity name (null-terminated).
 * @return JSON string of identity config. Caller frees with entropic_free().
 *         NULL if identity not found or handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 2.15.0
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_get_identity_config(
    entropic_handle_t handle,
    const char* name);

/**
 * @brief List all identity names as JSON array.
 *
 * @param handle Engine handle.
 * @return JSON array of identity name strings.
 *         Caller frees with entropic_free(). NULL on error.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-IDEN-002
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.6
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 */
ENTROPIC_EXPORT char* entropic_list_identities(
    entropic_handle_t handle);

/**
 * @brief Get identity count.
 *
 * @param handle Engine handle.
 * @param total Output: total identity count (static + dynamic).
 * @param dynamic Output: dynamic identity count only. Pass NULL to skip.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — total is NULL.
 *
 * @threadsafety Thread-safe.
 * @req REQ-IDEN-002
 * @req REQ-API-005
 * @version 1.9.6
 */
ENTROPIC_EXPORT entropic_error_t entropic_identity_count(
    entropic_handle_t handle,
    size_t* total,
    size_t* dynamic);

/* ── Compaction Hooks (v1.9.9) ───────────────────────── */

/**
 * @brief Compactor function type.
 *
 * A compactor takes a JSON array of messages, a configuration JSON,
 * and produces a compacted JSON array of messages plus a summary string.
 *
 * @param messages_json   JSON array of messages to compact.
 * @param config_json     Compaction configuration (threshold, identity, etc.).
 * @param out_messages    Output: compacted messages JSON. Caller frees with entropic_free().
 * @param out_summary     Output: summary text. Caller frees with entropic_free(). May be NULL.
 * @param user_data       Opaque pointer from registration.
 * @return 0 on success, non-zero on failure.
 *
 * @par Config JSON schema:
 * @code
 * {
 *   "identity": "eng",
 *   "token_count": 12000,
 *   "max_tokens": 16384,
 *   "threshold_percent": 0.75,
 *   "force": false
 * }
 * @endcode
 *
 * @callback
 * @version 1.9.10
 */
typedef int (*entropic_compactor_fn)(
    const char* messages_json,
    const char* config_json,
    char** out_messages,
    char** out_summary,
    void* user_data);

/**
 * @brief Trigger compaction on the current context.
 *
 * Forces compaction regardless of threshold. Runs through the full
 * pipeline: PRE_COMPACT hooks -> compactor -> POST_COMPACT hooks.
 *
 * @param handle        Engine handle.
 * @param identity      Identity context for compactor selection (NULL = current).
 * @param result_json   Output: compaction result JSON. Caller frees with entropic_free().
 *                      NULL if no compaction occurred (e.g., cancelled by hook).
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE
 *         - ENTROPIC_ERROR_COMPACTION_FAILED
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-COMPACT-001
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.9
 */
ENTROPIC_EXPORT entropic_error_t entropic_compact(
    entropic_handle_t handle,
    const char* identity,
    char** result_json);

/**
 * @brief Register a custom compactor for an identity.
 *
 * Replaces the default compaction strategy for the specified identity.
 * Pass identity="" to set a global fallback for all identities without
 * a per-identity compactor.
 *
 * Resolution order: per-identity -> global custom ("") -> built-in default.
 * Only one compactor per identity. Re-registering replaces the previous.
 *
 * @param handle     Engine handle.
 * @param identity   Identity name, or "" for global fallback.
 * @param compactor  Compactor function pointer.
 * @param user_data  Opaque pointer passed to compactor on each call.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE
 *         - ENTROPIC_ERROR_INVALID_CONFIG (NULL compactor)
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-COMPACT-001
 * @req REQ-API-005
 * @version 1.9.9
 */
ENTROPIC_EXPORT entropic_error_t entropic_register_compactor(
    entropic_handle_t handle,
    const char* identity,
    entropic_compactor_fn compactor,
    void* user_data);

/**
 * @brief Deregister a custom compactor for an identity.
 *
 * After deregistration, the identity falls back to the global custom
 * compactor (if any), then to the built-in default.
 *
 * @param handle     Engine handle.
 * @param identity   Identity name, or "" for global fallback.
 * @return ENTROPIC_OK on success (idempotent).
 *         - ENTROPIC_ERROR_INVALID_HANDLE
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-COMPACT-001
 * @req REQ-API-005
 * @version 1.9.9
 */
ENTROPIC_EXPORT entropic_error_t entropic_deregister_compactor(
    entropic_handle_t handle,
    const char* identity);

/**
 * @brief Get the built-in default compactor function pointer.
 *
 * Useful for consumers that want to wrap the default behavior
 * (e.g., add logging, metrics, or post-processing around it).
 *
 * @param handle     Engine handle.
 * @param compactor  Output: default compactor function pointer.
 * @param user_data  Output: user_data to pass to the default compactor.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT (NULL compactor output)
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-COMPACT-001
 * @req REQ-API-005
 * @version 1.9.9
 */
ENTROPIC_EXPORT entropic_error_t entropic_get_default_compactor(
    entropic_handle_t handle,
    entropic_compactor_fn* compactor,
    void** user_data);

/* ── Log-Probability Evaluation (v1.9.10) ────────────── */

/**
 * @brief Per-token log-probability result.
 *
 * Contains per-token log-probabilities for a sequence evaluated
 * against a loaded model. The logprobs array has (n_tokens - 1)
 * entries: logprobs[i] is the log-probability of tokens[i+1]
 * given tokens[0..i].
 *
 * The struct itself is caller-owned (stack or heap). The internal
 * logprobs and tokens arrays are engine-allocated and must be freed
 * via entropic_free_logprob_result().
 *
 * @version 1.9.10
 */
typedef struct entropic_logprob_result {
    float* logprobs;        /**< Per-token log-probabilities (N-1 values). Engine-allocated. */
    int32_t* tokens;        /**< Input tokens echoed back (N values). Engine-allocated. */
    float perplexity;       /**< exp(-mean(logprobs)) over the sequence. */
    float total_logprob;    /**< Sum of all logprob values. */
    int n_tokens;           /**< Number of input tokens. */
    int n_logprobs;         /**< Number of logprob values (n_tokens - 1). */
} entropic_logprob_result_t;

/**
 * @brief Evaluate per-token log-probabilities for a token sequence.
 *
 * Runs the token sequence through the model and returns the
 * log-probability of each token given its preceding context.
 * Evaluation-only — no sampling, no generation, no KV cache
 * mutation visible to ongoing generation.
 *
 * @param handle     Engine handle.
 * @param model_id   Model identifier (tier name or model key).
 * @param tokens     Array of token IDs to evaluate.
 * @param n_tokens   Number of tokens (minimum 2).
 * @param result     Output: logprob result. Caller frees internal
 *                   arrays with entropic_free_logprob_result().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE
 *         - ENTROPIC_ERROR_MODEL_NOT_FOUND (unknown model_id)
 *         - ENTROPIC_ERROR_MODEL_NOT_ACTIVE (model not ACTIVE)
 *         - ENTROPIC_ERROR_EVAL_CONTEXT_FULL (exceeds n_ctx)
 *         - ENTROPIC_ERROR_INVALID_CONFIG (n_tokens < 2)
 *         - ENTROPIC_ERROR_EVAL_FAILED (llama_decode error)
 *
 * @threadsafety Serialized per-model via eval_mutex. Does not
 *               block generation on the same model.
 * @req REQ-INFER-024
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.10
 */
ENTROPIC_EXPORT entropic_error_t entropic_get_logprobs(
    entropic_handle_t handle,
    const char* model_id,
    const int32_t* tokens,
    int n_tokens,
    entropic_logprob_result_t* result);

/**
 * @brief Compute perplexity for a token sequence.
 *
 * Convenience — calls entropic_get_logprobs() internally and
 * returns only the perplexity value.
 *
 * @param handle     Engine handle.
 * @param model_id   Model identifier (tier name or model key).
 * @param tokens     Array of token IDs to evaluate.
 * @param n_tokens   Number of tokens (minimum 2).
 * @param perplexity Output: perplexity value.
 * @return ENTROPIC_OK on success. Same error codes as
 *         entropic_get_logprobs().
 *
 * @threadsafety Same as entropic_get_logprobs().
 * @req REQ-INFER-024
 * @req REQ-API-005
 * @version 1.9.10
 */
ENTROPIC_EXPORT entropic_error_t entropic_compute_perplexity(
    entropic_handle_t handle,
    const char* model_id,
    const int32_t* tokens,
    int n_tokens,
    float* perplexity);

/**
 * @brief Free internal arrays of a logprob result.
 *
 * Frees the logprobs and tokens arrays, then NULLs the pointers
 * to prevent double-free. The result struct itself is caller-owned
 * and is NOT freed.
 *
 * @param result Pointer to result struct. NULL-safe (no-op).
 * @req REQ-API-008
 * @req REQ-ABI-001
 * @version 1.9.10
 */
ENTROPIC_EXPORT void entropic_free_logprob_result(
    entropic_logprob_result_t* result);

/* ── Constitutional Validation (v1.9.8) ──────────────── */

/**
 * @brief Enable or disable constitutional validation.
 *
 * When disabled, the POST_GENERATE hook is deregistered (zero
 * overhead). When re-enabled, it is re-registered.
 *
 * @param handle Engine handle.
 * @param enabled true to enable, false to disable.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-VALID-001
 * @req REQ-API-005
 * @version 1.9.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_validation_set_enabled(
    entropic_handle_t handle,
    bool enabled);

/**
 * @brief Set per-identity validation override.
 *
 * @param handle Engine handle.
 * @param identity_name Identity name (null-terminated).
 * @param enabled true to enable, false to disable for this identity.
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *         - ENTROPIC_ERROR_INVALID_ARGUMENT — identity_name is NULL.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-VALID-001
 * @req REQ-API-005
 * @version 1.9.8
 */
ENTROPIC_EXPORT entropic_error_t entropic_validation_set_identity(
    entropic_handle_t handle,
    const char* identity_name,
    bool enabled);

/**
 * @brief Get the last validation result as JSON.
 *
 * @param handle Engine handle.
 * @return JSON string with validation metadata from the last generation.
 *         NULL if no validation has run. Caller frees with entropic_free().
 *
 *         Return format:
 *         {"was_revised": false, "revision_count": 0, "compliant": true,
 *          "violations": [], "tier": "eng"}
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-VALID-001
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.8
 */
ENTROPIC_EXPORT char* entropic_validation_last_result(
    entropic_handle_t handle);

/* ── Vision / Multimodal (v1.9.11) ────────────────────── */

/**
 * @brief Check if a model has vision capability.
 *
 * Returns 1 when the specified model has an mmproj loaded (vision
 * encoder active). Returns 0 for text-only models or unknown model_id.
 *
 * @param handle Engine handle.
 * @param model_id Model identifier (tier name, e.g. "primary").
 * @return 1 if vision-capable (mmproj loaded), 0 if text-only.
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-INFER-025
 * @req REQ-API-005
 * @version 1.9.11
 */
ENTROPIC_EXPORT int entropic_model_has_vision(
    entropic_handle_t handle,
    const char* model_id);

/* ── Diagnose / Self-Inspection (v1.9.12) ─────────────── */

/**
 * @brief Get the diagnostic prompt text for /diagnose command.
 *
 * Returns the bundled diagnostic prompt that consumers inject as
 * a user message to trigger model self-diagnosis. The prompt
 * instructs the model to call entropic.diagnose and produce
 * structured self-assessment.
 *
 * @param handle Engine handle.
 * @param[out] prompt_out Output: diagnostic prompt string.
 *             Caller must free with entropic_free().
 * @return ENTROPIC_OK on success.
 *         - ENTROPIC_ERROR_INVALID_HANDLE — handle is NULL.
 *
 * @par Memory ownership
 * Caller must free returned string with entropic_free().
 *
 * @threadsafety Serialized per-handle.
 * @req REQ-API-008
 * @req REQ-API-005
 * @version 1.9.12
 */
ENTROPIC_EXPORT entropic_error_t entropic_get_diagnostic_prompt(
    entropic_handle_t handle,
    char** prompt_out);

#ifdef __cplusplus
}
#endif
