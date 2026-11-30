// SPDX-License-Identifier: Apache-2.0
/**
 * @file orchestrator.h
 * @brief ModelOrchestrator — multi-model lifecycle and routing.
 *
 * @par Responsibilities
 * - Model pool deduplication (one backend per unique .gguf path)
 * - Per-tier adapters (identity-specific, independent of shared backend)
 * - VRAM lifecycle: one ACTIVE main tier, router always ACTIVE
 * - Tier routing via router model (raw completion, digit classification)
 * - Handoff rule enforcement
 * - Swap logic: keep_warm → WARM, otherwise → COLD
 *
 * @par Thread safety
 * Uses std::mutex for tier swap operations. State queries on individual
 * backends are lock-free (atomic). Generation calls are not serialized.
 *
 * Internal to inference .so.
 *
 * @version 1.8.2
 */

#pragma once

#include <map>
#include <entropic/inference/backend.h>
#include <entropic/inference/adapter_manager.h>
#include <entropic/inference/grammar_registry.h>
#include <entropic/inference/profile_registry.h>
#include <entropic/inference/secondary_model_loader.h>
#include <entropic/inference/throughput_tracker.h>
#include <entropic/inference/adapters/adapter_base.h>
#include <entropic/types/config.h>
#include <entropic/types/error.h>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct llama_context;  // Forward declaration for adapter management
struct llama_model;    // Forward declaration for speculative compat (v2.1.11)

namespace entropic {

// v2.13.1: `gpu_layers: auto` types. Declared, not included — they live in
// src/inference/ and the public header must not pull a private one in.
struct GgufShape;
struct AutoPlacement;

/**
 * @brief Result metadata from a routing decision.
 * @version 1.9.2 — added adapter_name, adapter_swap_ms
 */
struct RoutingResult {
    std::string tier_name;                ///< Selected tier
    std::string previous_tier;            ///< Previous tier (empty if first)
    std::string model_raw;                ///< Raw model output (e.g. "2")
    std::string swap_action = "none";     ///< "none", "reused", "loaded"
    double routing_ms = 0.0;              ///< Total routing time
    std::string adapter_name;             ///< Active adapter (empty = base model) (v1.9.2)
    double adapter_swap_ms = 0.0;         ///< Adapter swap latency (v1.9.2)
};

/**
 * @brief Per-tier sampler overrides parsed from identity frontmatter.
 *
 * gh#82 (v2.4.4) introduced temperature + max_output_tokens; gh#85
 * (v2.5.3) adds the remaining sampler knobs. Each is `std::optional`
 * — engaged only when the tier's frontmatter set it. Grouped in a
 * struct so `apply_tier_sampler_overrides` stays a single testable
 * call as the knob set grows.
 *
 * @version 2.5.3
 */
struct TierSamplerOverrides {
    std::optional<float> temperature;        ///< gh#82
    std::optional<int>   max_output_tokens;  ///< gh#82
    std::optional<float> top_p;              ///< gh#85
    std::optional<int>   top_k;              ///< gh#85
    std::optional<float> min_p;              ///< gh#85
    std::optional<float> presence_penalty;   ///< gh#85
    std::optional<float> frequency_penalty;  ///< gh#85
    std::optional<float> repeat_penalty;     ///< gh#86
    std::optional<bool>  enable_thinking;    ///< gh#86
    std::optional<std::string> tool_call_mode;  ///< gh#103
};

/**
 * @brief Apply per-tier sampler overrides to params. (gh#82/gh#85)
 *
 * Pure precedence helper, free function for unit-testability. For each
 * knob, applies the tier-configured value ONLY when the optional is
 * engaged AND the incoming param is still at the GenerationParams
 * struct default — preserving an explicit per-call override.
 *
 * @param params Generation params (mutated).
 * @param ov Tier sampler overrides (nullopt fields are skipped).
 * @utility
 * @version 2.5.3
 */
ENTROPIC_EXPORT void apply_tier_sampler_overrides(
    GenerationParams& params,
    const TierSamplerOverrides& ov);

/**
 * @brief Multi-model lifecycle and routing orchestrator.
 *
 * Manages model pool deduplication, per-tier adapters, VRAM lifecycle,
 * and digit-based tier routing via a router model.
 *
 * @version 1.8.2
 */
class ModelOrchestrator {
public:
    /**
     * @brief Initialize from parsed config.
     * @param config Full engine config.
     * @return true on success.
     * @version 1.8.2
     */
    bool initialize(const ParsedConfig& config);

    /**
     * @brief Shutdown — unload all models.
     * @version 1.8.2
     */
    void shutdown();

    /**
     * @brief Destructor — invokes shutdown() and AdapterManager::unload_all().
     *
     * Combines two fixes:
     * - gh#63 (v2.2.9): make `shutdown()` actually run on destroy, so
     *   VRAM release on handle teardown is explicit rather than relying
     *   on the shared_ptr<LlamaCppBackend> cascade. Pre-v2.2.9 nothing
     *   called shutdown() during the destroy path.
     * - gh#58 close-out (v2.3.0): also call `AdapterManager::unload_all()`
     *   so loaded LoRA `llama_adapter_lora*` handles don't leak. Pre-
     *   v2.3.0 `AdapterManager` had no destructor — same shape as the
     *   pre-v2.2.8 `LlamaCppBackend` leak.
     *
     * Teardown order matters: backends first (frees llama_contexts),
     * then adapter handles (safe because the contexts that referenced
     * HOT adapters are gone). Out-of-line so the .cpp can stage the
     * two calls in the right sequence and keep the header free of
     * implementation noise.
     *
     * @utility
     * @version 2.3.0
     */
    ~ModelOrchestrator();

    /* ── Generation ──────────────────────────────────────── */

    /**
     * @brief Generate using routed or explicit tier.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param tier_name Explicit tier, or empty for routing.
     * @return GenerationResult with routing/swap timing.
     * @version 1.8.2
     */
    GenerationResult generate(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        const std::string& tier_name = "");

    /**
     * @brief Batch generation with cancel support. (gh#81, v2.4.2)
     *
     * Mirrors `generate` plus a cancel-flag reference; the backend
     * polls the flag per decode step. Closes the gh#81 60s-lag gap
     * where the batch path had no path to honor mid-decode cancel.
     *
     * @return Generation result, with an error result when no model is available.
     * @version 2.4.2
     */
    GenerationResult generate(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::atomic<bool>& cancel,
        const std::string& tier_name = "");

    /**
     * @brief Same-prefix batch generation on a shared resident model (gh#98).
     *
     * All N requests run on ONE backend (resolved from the lead tier — they
     * share the model pool). Each request's params are resolved per its tier
     * (grammar + samplers), then dispatched to the backend's `generate_batch`,
     * which prefills the shared prompt prefix once and fans out. Adapter parse
     * is applied per result.
     *
     * @param messages_list Per-request message lists (built with each tier's
     *        system prompt so same-tier requests share a prefix).
     * @param params_list Per-request base params.
     * @param tiers Per-request tier names ("" = lead/default).
     * @param cancel Cancel flag.
     * @return One GenerationResult per request, in input order.
     * @version 2.8.0
     */
    std::vector<GenerationResult> generate_batch(
        const std::vector<std::vector<Message>>& messages_list,
        const std::vector<GenerationParams>& params_list,
        const std::vector<std::string>& tiers,
        std::atomic<bool>& cancel);

    /**
     * @brief Streaming generation.
     * @return Result with content parsed by the shared rule; ENTROPIC_ERROR_GENERATE_FAILED when no model resolves for the tier, or ENTROPIC_ERROR_GRAMMAR_NOT_FOUND when its grammar is unregistered.
     * @version 1.8.2
     */
    GenerationResult generate_streaming(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view)> on_token,
        std::atomic<bool>& cancel,
        const std::string& tier_name = "");

    /* ── Routing ─────────────────────────────────────────── */

    /**
     * @brief Route to tier using router model.
     * @param messages Current conversation.
     * @return Selected tier name.
     * @version 1.8.2
     */
    std::string route(const std::vector<Message>& messages);

    /* ── Queries ─────────────────────────────────────────── */

    /**
     * @brief Last routing result.
     * @return Copy of the most recent routing decision.
     * @version 1.8.2
     */
    RoutingResult last_routing_result() const;

    /**
     * @brief Last used tier name.
     * @return Name of the tier that served the last generation.
     * @version 1.8.2
     */
    std::string last_used_tier() const;

    /**
     * @brief Currently loaded model tier names.
     * @return Names of the tiers whose models are currently loaded.
     * @version 1.8.2
     */
    std::vector<std::string> loaded_models() const;

    /**
     * @brief All configured tier names.
     * @return Names of every configured tier.
     * @version 1.8.2
     */
    std::vector<std::string> available_models() const;

    /**
     * @brief Check if handoff is permitted.
     * @return true only when `from` has an explicit rule set listing `to`; an empty rule set denies every pair.
     * @version 1.8.2
     */
    bool can_handoff(const std::string& from, const std::string& to) const;

    /**
     * @brief Get adapter for a tier.
     * @return The tier's adapter, or nullptr when the tier has none.
     * @version 1.8.2
     */
    ChatAdapter* get_adapter(const std::string& tier_name) const;

    /**
     * @brief Get the inference backend for a tier (for evaluation APIs).
     * @param tier_name Tier name (e.g. "lead", "eng").
     * @return Backend pointer, or nullptr if tier not found.
     * @version 1.10.2
     */
    InferenceBackend* get_backend(const std::string& tier_name) const;

    /**
     * @brief Get a tier's backend, loading it if it is not resident (gh#157).
     *
     * The public face of the residency-gated activation path the generation
     * entry points already use: admits the tier against the VRAM budget,
     * swaps out the incumbent, activates, fires
     * `ResidencyEvent::Loaded` and preloads the model's LoRA adapters.
     *
     * This exists because `models.defer_load` makes "no model is loaded yet"
     * a normal state rather than a startup transient, and the non-generation
     * consumers of a backend — `entropic_state_save`, `entropic_state_load`,
     * `entropic_get_logprobs`, `entropic_compute_perplexity`,
     * `entropic_adapter_load` — used to reach straight for `get_backend` and
     * throw "model not active". They lazy-load through here instead.
     *
     * Takes the swap mutex. Callers that hold it must use `get_model`.
     *
     * @param tier_name Tier to make resident.
     * @return ACTIVE backend, or nullptr when the tier is unknown, refused
     *         by the residency gate, or fails to load.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    InferenceBackend* ensure_model(const std::string& tier_name);

    /**
     * @brief Release resident model(s), keeping every registration (gh#164).
     *
     * Unloads the backend(s), fires `ResidencyEvent::Evicted` for every tier
     * that was backed by one, and clears the active-tier record so the next
     * `get_model` / `ensure_model` reloads through the residency gate.
     *
     * What is DELIBERATELY kept: the tier configs, the grammar registry, the
     * footprint estimates, and the LoRA adapter REGISTRATIONS. The swap path
     * (`deactivate_current_if_needed`) calls `unload_all_for_model`, which
     * ERASES adapter entries — correct for a tier that is being replaced,
     * wrong for one the consumer intends to bring back. Release frees the
     * llama adapter handles and leaves the registrations COLD, to be re-bound
     * by `preload_adapters_for_model` at the next activation.
     *
     * Takes the swap mutex. It does NOT serialize generation — the caller
     * (the facade) holds the handle's turn claim, which is what makes
     * unloading a live context safe.
     *
     * @param tier_name Tier to release, or empty for every resident model
     *        including the secondary roles (router, draft). An MTP head is
     *        owned by its target backend and is torn down with it.
     * @return ENTROPIC_OK, or ENTROPIC_ERROR_MODEL_NOT_FOUND for an unknown
     *         tier name. Releasing an already-unloaded tier is a no-op.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    entropic_error_t release_models(const std::string& tier_name);

    /**
     * @brief Whether a tier is configured for vision, per CONFIG (gh#157).
     *
     * True when the tier declares the `"vision"` capability or carries an
     * `mmproj` path. Deliberately does NOT consult the backend: the
     * backend's answer comes from `has_vision_`, which is set while the
     * mmproj context is built during ACTIVATION, so an unloaded tier
     * reported "no vision" — a wrong answer, not an unknown one, and
     * `models.defer_load` makes unloaded the normal state.
     *
     * @param tier_name Tier name.
     * @return true when the configured tier is vision-capable.
     * @utility
     * @req REQ-INFER-025
     * @version 2.13.0
     */
    bool tier_declares_vision(const std::string& tier_name) const;

    /**
     * @brief Access the LoRA adapter manager.
     * @return Reference to AdapterManager.
     * @utility
     * @version 1.9.2
     */
    AdapterManager& adapter_manager() { return lora_manager_; }

    /**
     * @brief Give the inference layer the handle's hook dispatch (gh#226).
     *
     * v2.14.7: nothing called InferenceBackend::set_hooks or
     * AdapterManager::set_hook_interface in production, so ON_MODEL_LOAD,
     * ON_MODEL_UNLOAD, ON_ADAPTER_SWAP and ON_VRAM_PRESSURE never fired.
     * Applies to every pooled backend, the adapter manager, and role
     * backends created later.
     *
     * @param hooks Hook dispatch.
     * @version 2.14.7
     */
    void set_hooks(const HookInterface& hooks);

    /**
     * @brief Access the grammar registry.
     * @return Reference to GrammarRegistry.
     * @utility
     * @version 1.9.3
     */
    GrammarRegistry& grammar_registry() { return grammar_registry_; }

    /**
     * @brief Per-generation metric records, oldest first (gh#154).
     *
     * A bounded ring — the last `kMaxGenerationRecords` generations this
     * orchestrator ran. Serialized into `entropic_metrics_json` as
     * `generations[]`, which is the only route by which any
     * `GenerationResult` field has ever reached a C consumer: `tok/s`,
     * `prefill_tokens`, the speculative draft/accept counts and the
     * grammar provenance were all computed, logged and then dropped.
     *
     * @return A copy, so the caller never holds the lock.
     * @version 2.13.0
     */
    std::vector<GenerationRecord> generation_records() const;

    /**
     * @brief Start a session's run-scoped TTFT aggregate (gh#261, v2.15.0).
     *
     * The facade calls it when a turn is claimed, so run_ttft() covers
     * exactly that session's current (or last) run.
     *
     * @param session_key Session ("" = default).
     * @req REQ-INFER-008
     * @version 2.15.0
     */
    void begin_run(const std::string& session_key);

    /**
     * @brief TTFT of each session's current or last run (gh#261, v2.15.0).
     * @return Session -> aggregate.
     * @req REQ-INFER-008
     * @version 2.15.0
     */
    std::map<std::string, TtftStats> run_ttft() const;

    /**
     * @brief TTFT per tier since start (gh#261, v2.15.0).
     * @return Tier -> aggregate.
     * @req REQ-INFER-008
     * @version 2.15.0
     */
    std::map<std::string, TtftStats> tier_ttft() const;

    /// @brief Ring capacity for generation_records().
    /// @version 2.13.0
    static constexpr size_t kMaxGenerationRecords = 64;

    /**
     * @brief Access the GPU resource profile registry.
     * @return Reference to ProfileRegistry.
     * @utility
     * @version 2.0.0
     */
    ProfileRegistry& profile_registry() { return profile_registry_; }

    /**
     * @brief Access the throughput tracker.
     * @return Reference to ThroughputTracker.
     * @utility
     * @version 2.0.0
     */
    ThroughputTracker& throughput_tracker() { return throughput_tracker_; }

    /**
     * @brief Load grammars from an explicit directory path.
     * @param grammar_dir Path containing .gbnf files.
     * @return Number of grammars loaded.
     * @version 2.0.6
     */
    size_t load_grammars_from(const std::filesystem::path& grammar_dir);

    /**
     * @brief Invalidate prompt/KV caches across every pooled backend.
     *
     * Used when identity content (system prompt prefix) changes so
     * no cached prefix is served against the new prompt.
     * (P1-7, 2.0.6-rc16)
     *
     * @utility
     * @version 2.0.6-rc16
     */
    void clear_all_prompt_caches();

    /**
     * @brief Return true if any configured tier declares the
     *        `"vision"` capability (gh#41, v2.1.8).
     *
     * Read-only lookup over the parsed ModelsConfig — does not
     * touch backend state. Used by the facade's
     * entropic_run_messages entry point to short-circuit with
     * `ENTROPIC_ERROR_NO_VISION_TIER` before dispatching a
     * multimodal turn that no tier can handle.
     *
     * @utility
     * @version 2.1.8
     */
    bool has_vision_capable_tier() const;

    /**
     * @brief Result of a speculative-decoding compatibility check.
     *
     * @version 2.1.11
     */
    struct SpeculativeCompatInfo {
        bool compatible = false;     ///< true when speculative may proceed
        std::string diagnostic;      ///< Reason on failure (empty on ok)
    };

    /**
     * @brief Check whether the currently-configured target/draft pair
     *        is compatible for speculative decoding.
     *
     * Reads the active main tier as the target (verifier) and the
     * `"draft"` role on the `SecondaryModelLoader` as the proposer.
     * Returns `compatible=false` with a specific diagnostic when:
     *   - No main tier is loaded (target unavailable).
     *   - No draft role is loaded (no proposer configured).
     *   - `entropic::speculative::check_compat` rejects the pairing
     *     (recurrent target, tokenizer mismatch, etc.).
     *
     * @return SpeculativeCompatInfo.
     * @utility
     * @version 2.1.11
     */
    SpeculativeCompatInfo check_speculative_compat() const;

    /**
     * @brief Runtime toggle for the speculative-decoding path.
     *
     * Lets consumers (and tests) flip speculative on/off without
     * reinitializing the orchestrator. Defaults to whatever
     * `inference.speculative.enabled` was in the parsed config at
     * init time.
     *
     * @param enabled true to route through the speculative kernel
     *        when a compatible draft is loaded.
     * @utility
     * @version 2.1.11
     */
    void set_speculative_enabled(bool enabled) {
        config_.inference.speculative.enabled = enabled;
    }

    /* ── VRAM-aware tier residency (v2.2.4, gh#57) ────────── */

    /**
     * @brief Residency observer event codes — mirror the C ABI enum
     *        `entropic_residency_event_t` exactly (LOADED=0,
     *        EVICTED=1, ACTIVATION_SWAP=2).
     * @version 2.2.4
     */
    enum class ResidencyEvent : int {
        Loaded = 0,
        Evicted = 1,
        ActivationSwap = 2,
    };

    /**
     * @brief Residency observer callback type (internal C++ form).
     *
     * Fires synchronously from inside `get_model` /
     * `deactivate_current_if_needed` while the swap mutex is held.
     * Must not call back into the orchestrator on the same thread.
     *
     * @param event         Lifecycle event code.
     * @param tier_name     Tier whose backing model changed VRAM state.
     * @param model_path    Resolved GGUF path for the model.
     * @param footprint     Estimated VRAM footprint in bytes.
     * @callback
     * @version 2.2.4
     */
    using ResidencyObserverFn = std::function<void(
        ResidencyEvent event,
        const std::string& tier_name,
        const std::string& model_path,
        size_t footprint)>;

    /**
     * @brief Register a residency observer. Replaces the previous one.
     *
     * Passing an empty `std::function` clears the observer.
     *
     * @param cb Observer callable, or empty to clear.
     * @utility
     * @version 2.2.4
     */
    void set_residency_observer(ResidencyObserverFn cb);

    /// @brief Receives each non-streaming generation's raw output (gh#260).
    using RawOutputSinkFn = std::function<void(const std::string& tier,
                                               const std::string& raw)>;

    /**
     * @brief Register the raw-output sink. Replaces the previous one.
     *
     * gh#260 (v2.15.0): session_model.log was written only from the
     * streaming path, so a non-streaming host (every MTP host) had no raw
     * model log. The sink is called once per non-streaming generation with
     * the raw text (reasoning channel and tool-call markup included). The
     * streaming path never calls it: it logs its own tokens. Configure-time
     * only.
     *
     * @param sink Sink callable, or empty to clear.
     * @utility
     * @version 2.15.0
     */
    void set_raw_output_sink(RawOutputSinkFn sink);

    /**
     * @brief Serialize the current residency set as a JSON string.
     *
     * Schema is documented on the C ABI entry point
     * `entropic_residency_snapshot` (entropic.h). Read-only — takes the
     * swap mutex briefly to obtain a consistent snapshot.
     *
     * @return JSON object string.
     * @utility
     * @version 2.2.4
     */
    std::string residency_snapshot_json() const;

    /**
     * @brief Drop one session's resident KV on every loaded tier (gh#165).
     *
     * Called after `entropic_session_context_set` replaces a conversation, so
     * the restored history cannot decode against the prefix the conversation
     * it replaced left in the cache.
     *
     * Takes `generation_mutex_` — it touches the live `llama_context`, which
     * a concurrent decode is using. The resulting order from the facade is
     * `api_mutex` -> `generation_mutex_` -> `swap_mutex_`, and it does not
     * close a cycle: gh#109 removed `api_mutex` from every run entry point,
     * so nothing holds it while taking `generation_mutex_` from the other
     * side.
     *
     * @param session_key Session whose KV to drop; `""` is the default.
     * @req REQ-LOOP-010
     * @version 2.13.0
     */
    void forget_session_kv(const std::string& session_key);

    /**
     * @brief Engine-tracked VRAM budget in bytes (0 = unknown).
     *
     * Sources, in priority order: `ENTROPIC_VRAM_BUDGET_BYTES`
     * environment override → CUDA `cudaMemGetInfo` (when the CUDA
     * inference backend is the active build) → 0. When 0, the
     * orchestrator does not enforce a per-tier budget gate.
     *
     * @utility
     * @version 2.2.4
     */
    size_t vram_budget_bytes() const { return vram_budget_bytes_; }

    /**
     * @brief Estimated VRAM footprint for a given tier in bytes.
     *
     * Sum of GGUF weights file size and a context-length-derived KV
     * cache estimate plus the configured `vram_reserve_mb` headroom.
     * Returns 0 if the tier is unknown.
     *
     * @param tier_name Tier name.
     * @utility
     * @version 2.2.4
     */
    size_t tier_footprint_bytes(const std::string& tier_name) const;

    /**
     * @brief Last residency-related error code, or `ENTROPIC_OK` if none.
     *
     * Set by `get_model` when a tier-fit check fails (returns
     * `ENTROPIC_ERROR_TIER_MODEL_TOO_LARGE`). The facade clears it after
     * translating to the C ABI return code. Independent of the
     * `last_error_` string carried on individual backends.
     *
     * @utility
     * @version 2.2.4
     */
    entropic_error_t last_residency_error() const { return last_residency_error_; }

    /**
     * @brief Clear `last_residency_error()`.
     * @utility
     * @version 2.2.4
     */
    void clear_last_residency_error() { last_residency_error_ = ENTROPIC_OK; }

    /**
     * @brief Pick the canonical vision-capable tier name (gh#41).
     *
     * Returns the first tier (iteration order of the parsed
     * `models.tiers` map) whose capabilities include `"vision"`,
     * or empty string if none exists. Multi-tier policy refinements
     * (e.g. prefer the default tier when it qualifies) can layer on
     * top later — single-vision-tier deployments are the common
     * case for v2.1.8 (gh#42 ships the primary tier as the only
     * vision-capable bundled entry).
     *
     * @return Vision tier name, or "" if none configured.
     * @utility
     * @version 2.1.8
     */
    std::string select_vision_tier() const;

    /**
     * @brief Test-only forwarder to the private per-tier sampler default
     *        application (gh#94, audit task #71).
     *
     * Exposes ModelOrchestrator::apply_tier_sampler_defaults so a CPU unit
     * test can assert the effective sampler values produced by the MEMBER
     * path — specifically the `tier.X -> ov.X` 9-line hand-copy
     * (orchestrator.cpp) that the free `apply_tier_sampler_overrides` tests
     * cannot reach. The tier is looked up in `config_`, so the caller must
     * have a config assigned (initialize() assigns config_ before any model
     * load, so a failed init still populates it). Pure forwarder — no
     * behavior of its own.
     *
     * @param params Generation params (mutated in place).
     * @param tier_name Tier whose frontmatter sampler config to apply.
     * @utility
     * @version 2.8.0
     */
    void apply_tier_sampler_defaults_for_test(GenerationParams& params,
                                              const std::string& tier_name) {
        apply_tier_sampler_defaults(params, tier_name);
    }

private:
    HookInterface hooks_{};  ///< Handle hook dispatch (gh#226)

    /**
     * @brief Apply a tier's named GPUResourceProfile (gh#228).
     * @param tier_name Tier being admitted.
     * @return false when the profile is not registered (tier refused).
     * @version 2.14.7
     */
    bool apply_tier_profile(const std::string& tier_name);

    /**
     * @brief Fire ON_VRAM_PRESSURE (gh#226).
     * @param action "refuse" or "evict".
     * @param tier Tier refused, or the tier being evicted.
     * @param detail Code name or reason.
     * @version 2.14.7
     */
    void fire_vram_pressure(const char* action, const std::string& tier,
                            const std::string& detail) const;

    /**
     * @brief Attach grammar provenance and append a metric record (gh#154).
     *
     * One call at the tail of every orchestrated generation, so "one
     * record per generation" is structural rather than a convention each
     * path has to remember. Provenance is computed from the resolved
     * params plus the backend's staged tool grammar — the same two inputs
     * the sampler's application site reads.
     *
     * @param result Completed result (mutated: `grammar` populated).
     * @param resolved_params Params as the backend saw them.
     * @param model Backend that ran the decode (may be null).
     *
     * v2.15.0 (gh#261): takes the tier, records tier/session/TTFT.
     * @version 2.15.0
     */
    void record_generation(GenerationResult& result,
                           const GenerationParams& resolved_params,
                           const InferenceBackend* model,
                           const std::string& tier);

    /**
     * @brief Shared tail of both non-streaming generate() overloads.
     *
     * Adapter parse, turn diagnostics, timing, the gh#154 metric record
     * and the orchestration log line — byte-identical in both overloads
     * before v2.13.0, and the ABC budget said so once the record was
     * added. One tail also means a new step cannot land on one overload
     * and not the other, which is how the batch path came to bypass
     * speculative dispatch (#49).
     *
     * @param result Completed result (mutated throughout).
     * @param model Backend that ran the decode.
     * @param resolved_params Params as the backend saw them.
     * @param selected Tier that ran.
     * @param routing_ms Router classification time.
     * @param swap_ms Model-swap time.
     * @param t_start Start of the whole orchestration.
     * @version 2.13.0
     */
    void finish_generation(GenerationResult& result,
                           InferenceBackend* model,
                           const GenerationParams& resolved_params,
                           const std::string& selected,
                           double routing_ms,
                           double swap_ms,
                           std::chrono::steady_clock::time_point t_start);

    /* ── gh#154: bounded per-generation metric ring ──────── */
    mutable std::mutex records_mutex_;
    /// gh#261 (v2.15.0): TTFT per session's current run / per tier (records_mutex_).
    std::map<std::string, TtftStats> run_ttft_;
    std::map<std::string, TtftStats> tier_ttft_;
    std::vector<GenerationRecord> generation_records_;

    /* ── Model pool (one backend per unique path) ────────── */
    std::unordered_map<std::string, std::shared_ptr<InferenceBackend>> model_pool_;

    /* ── Tier → backend mapping (many-to-one) ────────────── */
    std::unordered_map<std::string, std::shared_ptr<InferenceBackend>> tiers_;

    /* ── Per-tier adapters (one-to-one, identity-specific) ── */
    std::unordered_map<std::string, std::unique_ptr<ChatAdapter>> adapters_;

    /* ── Secondary models (router, draft, future thinking) ── */
    /**
     * @brief Role-keyed lifecycle for non-primary models.
     *
     * Absorbed the legacy `router_` field in v2.1.11 (gh#27). Router
     * remains accessible via `secondary_loader_.get("router")`; the
     * speculative draft slot lands alongside it under the `"draft"`
     * key (v2.1.11, gh#36).
     *
     * @version 2.1.11
     */
    SecondaryModelLoader secondary_loader_;

    /* ── Routing state ───────────────────────────────────── */
    std::unordered_map<std::string, std::string> tier_map_;  ///< digit → tier name
    std::unordered_map<std::string, std::unordered_set<std::string>> handoff_rules_;
    std::string default_tier_;
    std::string loaded_main_tier_;
    RoutingResult last_routing_result_;
    std::vector<std::string> tier_history_;  ///< Recent tiers, max 5

    mutable std::mutex swap_mutex_;  ///< Guards tier swap + residency mutations

    /**
     * @brief gh#158 (v2.13.0): the ONE lock on the generation path.
     *
     * @par What it protects
     * Everything a generation touches that is one-per-backend: the shared
     * `llama_context` and its KV cache, `LlamaCppBackend::active_slot_` and
     * `residency_`, the staged tool arena, the sampler chain, and
     * `last_routing_result_` / `loaded_main_tier_` / `tier_history_` here.
     * Nothing but the (then per-handle) run guard serialized `llama_decode`
     * before gh#158; keying runs per session removes that accidental
     * serialization, so it has to become a deliberate one.
     *
     * @par Scope: one GENERATION, not one decode
     * Held across a whole `generate*` call, which is what makes concurrent
     * runs interleave at GENERATION boundaries — a side request waits for
     * the current generation, not for the whole multi-iteration turn. That
     * is the property gh#158 asks for; a finer lock around `llama_decode`
     * alone would leave `active_slot_` and the staged arena racing.
     *
     * @par Lock ORDER — the whole rule, in one line
     * `generation_mutex_` → `swap_mutex_` / `records_mutex_` → the backend's
     * `transition_mutex_` / `mtp_mutex_`.
     *
     * It is IMPOSSIBLE TO INVERT by construction, not by discipline: this
     * lock is acquired at exactly five sites, all of them entry points of
     * this class (`generate` x2, `generate_batch`, `generate_streaming`,
     * `classify_task`), and no holder of any inner lock calls any of them.
     * `get_model` takes `swap_mutex_` and RELEASES it before returning, so
     * no caller ever holds an inner lock across a generation. If a future
     * change makes a `swap_mutex_` holder generate, THAT is the inversion —
     * and it is a compile-visible call from inside a `lock_guard` scope.
     *
     * @par Why recursive
     * `generate()` routes, and `route()` → `classify_task()` decodes on the
     * router. Both are generation entry points, so the outer one re-enters
     * the lock on the SAME thread. A plain mutex would self-deadlock the
     * first time a run routed; a recursive one makes re-entry a non-event
     * rather than a rule someone has to remember. It does not weaken the
     * exclusion: a different thread still waits.
     */
    mutable std::recursive_mutex generation_mutex_;

    ParsedConfig config_;

    /* ── Residency tracking (v2.2.4, gh#57) ──────────────── */

    /**
     * @brief Per-tier VRAM footprint cache (bytes).
     *
     * Populated lazily on first `get_model` for a tier from
     * `estimate_footprint_bytes`. Keys are tier names. Mutable so the
     * const `tier_footprint_bytes()` / `residency_snapshot_json()`
     * accessors can memoize on first lookup.
     * @version 2.2.4
     */
    mutable std::unordered_map<std::string, size_t> tier_footprint_bytes_;

    /**
     * @brief Monotonic ms since orchestrator init at the most recent
     *        activation of each tier. LRU eviction candidate is the
     *        lowest value.
     * @version 2.2.4
     */
    std::unordered_map<std::string, long long> tier_last_activation_ms_;

    /**
     * @brief Engine start point — basis for `tier_last_activation_ms_`.
     * @version 2.2.4
     */
    std::chrono::steady_clock::time_point start_time_{std::chrono::steady_clock::now()};

    /**
     * @brief Cached VRAM budget in bytes. 0 = unknown / unenforced.
     *
     * `ENTROPIC_VRAM_BUDGET_BYTES` env override, else the free VRAM reported
     * by the active GPU device (gh#142). Sampled once. Eager handles sample
     * at `initialize()`; a `defer_load` handle samples at its FIRST admission
     * instead (gh#198), because asking the device creates a CUDA context an
     * idle handle has no use for. Read it through `ensure_vram_budget()` on
     * any path that enforces it.
     * @version 2.14.0
     */
    size_t vram_budget_bytes_{0};

    /// @brief Whether vram_budget_bytes_ has been resolved yet (gh#198).
    /// Guarded by swap_mutex_ after initialize().
    /// @version 2.14.0
    bool vram_budget_resolved_{false};

    /// @brief initialize() chose to defer the device probe (gh#198). Kept
    /// separate from "not resolved", which is also true of an orchestrator
    /// that was never initialised — that one is "unknown", not "deferred".
    /// @version 2.14.0
    bool vram_budget_deferred_{false};

    /**
     * @brief Residency observer (empty = no observer registered).
     * @version 2.2.4
     */
    ResidencyObserverFn residency_observer_;
    RawOutputSinkFn raw_output_sink_;  ///< gh#260: non-streaming raw output

    /**
     * @brief Send one non-streaming generation's raw output to the sink.
     * @param tier Tier that generated it.
     * @param result The generation.
     * @utility
     * @version 2.15.0
     */
    void emit_raw_output(const std::string& tier,
                         const GenerationResult& result) const;

    /**
     * @brief Last residency-related error stash (cleared by facade).
     * @version 2.2.4
     */
    entropic_error_t last_residency_error_{ENTROPIC_OK};

    /**
     * @brief Operator-actionable text for `last_residency_error_` (gh#148).
     *
     * Empty falls back to the gh#57 VRAM-budget wording. A typed refusal
     * that cannot say WHICH setting to change is only half a diagnosis,
     * and the two gh#148 refusals each name a different one.
     * @version 2.13.0
     */
    std::string last_residency_message_;

    /**
     * @brief Compute the cached/estimated footprint for a tier in bytes.
     *
     * Weights priced by their offload placement + context-length × a
     * per-token KV estimate scaled by the cache type + the vision
     * projector when the tier declares one + `vram_reserve_mb` × 1MiB.
     * Used by the budget gate and by the snapshot.
     *
     * Returns 0 for "unknown", which the gate reads as "do not enforce".
     * A partially offloaded tier is unknown by construction: how much of
     * the file lands on the GPU depends on the model's layer count, and
     * guessing would refuse configurations that demonstrably work
     * (gh#142).
     *
     * @param tier_name Tier name (must be present in `config_.models.tiers`).
     * @return Estimated footprint bytes. 0 if unknown or unpriceable.
     * @utility
     * @req REQ-INFER-019
     * @version 2.11.0
     */
    size_t estimate_footprint_bytes(const std::string& tier_name) const;

    /**
     * @brief Log the largest context that would fit a refused tier (gh#142).
     *
     * @param tier_name Tier being refused for VRAM.
     * @utility
     * @req REQ-INFER-019
     * @version 2.11.0
     */
    void log_fit_recommendation(const std::string& tier_name) const;

    /**
     * @brief Resolve the VRAM budget at initialize time.
     *
     * `ENTROPIC_VRAM_BUDGET_BYTES` takes precedence whenever it is SET,
     * including when it is empty or unparseable — those resolve to 0 and
     * therefore DISABLE the gate, which is the escape hatch for an
     * operator who wants the pre-gh#142 behaviour back. The device
     * fallback must not override an explicit setting.
     *
     * Only when the variable is ABSENT does this fall back to the FREE
     * VRAM the active GPU device reports. That returns 0 when there is no
     * GPU device (CPU build or no usable card), where 0 means budget
     * unknown → gate disabled — correct, since a CPU tier has no VRAM to
     * exhaust.
     *
     * Before gh#142 the fallback was documented here but never
     * implemented, so the gate was dead on every deployment that did not
     * set the variable.
     *
     * @return Bytes, or 0 when there is no device to ask.
     * @utility
     * @req REQ-INFER-019
     * @version 2.11.0
     */
    static size_t resolve_vram_budget_bytes();

    /**
     * @brief Resolve the VRAM budget once, on first need (gh#198).
     *
     * Idempotent. Called from `initialize()` for an eager handle and from
     * `residency_admits()` (under swap_mutex_) for every admission, so a
     * deferred handle measures at its first load and never before. Logs the
     * budget with its real source — the env override or the device.
     * @utility
     * @req REQ-INFER-019
     * @version 2.14.0
     */
    void ensure_vram_budget();

    /**
     * @brief Whether initialize() should probe the device now.
     *
     * False only for a `defer_load` handle with no env override: the override
     * costs nothing to read, the device costs a CUDA context.
     * @param config Parsed engine config.
     * @return true to resolve the budget at initialize().
     * @utility
     * @version 2.14.0
     */
    static bool budget_resolves_at_init(const ParsedConfig& config);

    /**
     * @brief Route ggml/llama logs to a file before any model loads.
     * @param config Parsed engine config.
     * @utility
     * @version 2.14.0
     */
    static void route_ggml_logs(const ParsedConfig& config);

    /**
     * @brief Fire the residency observer if registered.
     *
     * @param event       Event code.
     * @param tier_name   Tier name.
     * @param model_path  Resolved GGUF path.
     * @param footprint   Bytes (0 if unknown).
     * @utility
     * @version 2.2.4
     */
    void fire_residency_observer(
        ResidencyEvent event,
        const std::string& tier_name,
        const std::string& model_path,
        size_t footprint);

    /* ── LoRA adapter management (v1.9.2) ────────────────── */
    AdapterManager lora_manager_;  ///< LoRA adapter lifecycle

    /* ── Grammar registry (v1.9.3) ────────────────────────── */
    GrammarRegistry grammar_registry_;  ///< Named grammar storage and resolution

    /* ── Profile registry (v2.0.0) ───────────────────────── */
    ProfileRegistry profile_registry_;  ///< Named GPU resource profiles

    /* ── Throughput tracker (v2.0.0) ─────────────────────── */
    ThroughputTracker throughput_tracker_;  ///< EWMA throughput measurement

    /* ── Internal ────────────────────────────────────────── */

    /**
     * @brief Get model for tier, loading/swapping as needed.
     * @return Backend pointer, or nullptr on a refused activation or a load failure.
     * @version 1.8.2
     */
    InferenceBackend* get_model(const std::string& tier_name);

    /**
     * @brief Record activation timestamp and fire ActivationSwap when
     *        the active tier changes during a reuse hit. Extracted to
     *        keep `get_model` under the knots SLOC/complexity gate.
     * @utility
     * @version 2.2.4
     */
    void record_activation_reuse(const std::string& tier_name);

    /**
     * @brief Run the VRAM-budget gate for a tier. Returns true to
     *        proceed with load; false (with `last_residency_error_`
     *        set) means refuse the activation.
     *
     * gh#148 (v2.13.0) added two steps ahead of the footprint check:
     * `gpu_layers: auto` is resolved, and an explicit configuration that
     * provably cannot work is refused with a typed code.
     *
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    bool residency_admits(const std::string& tier_name);

    /**
     * @brief Resolve `gpu_layers: auto` from measured free VRAM (gh#148).
     * @param tier_name Tier being admitted.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    void resolve_auto_gpu_layers(const std::string& tier_name);

    /**
     * @brief Bytes of the draft head, when speculative decode is configured.
     * @return Draft GGUF size, or 0 when off or unreadable.
     * @utility
     * @version 2.13.1
     */
    uint64_t resident_draft_bytes() const;

    /**
     * @brief Keep v2.13.0's estimate when the GGUF shape cannot be read.
     * @param tier_name Tier being resolved.
     * @param file_bytes Size of the tier's GGUF.
     * @param why Why the shape was unusable, for the log.
     * @utility
     * @version 2.13.1
     */
    void fall_back_to_weights_estimate(const std::string& tier_name,
                                       uint64_t file_bytes, const char* why);

    /**
     * @brief State what `gpu_layers: auto` decided, and from what.
     * @param tier_name Tier being resolved.
     * @param shape The model's GGUF shape.
     * @param placement The chosen placement.
     * @param file_bytes Size of the tier's GGUF.
     * @utility
     * @version 2.13.1
     */
    /**
     * @brief Expert bytes a tier's `cpu_moe_layers` leaves in host RAM.
     * @param cfg Tier config, post-auto-resolution.
     * @return Host-resident expert bytes, or 0.
     * @utility
     * @version 2.13.1
     */
    static uint64_t host_expert_bytes_for(const ModelConfig& cfg);

    void log_auto_placement(const std::string& tier_name,
                            const GgufShape& shape,
                            const AutoPlacement& placement,
                            uint64_t file_bytes) const;

    /**
     * @brief Write a derived auto placement into the tier's config (gh#243).
     * @param tier_name Tier being resolved.
     * @param shape The model's shape.
     * @param placement The placement to apply (known).
     * @param file_bytes Size of the tier's GGUF.
     * @utility
     * @version 2.14.8
     */
    void apply_auto_placement(const std::string& tier_name,
                              const GgufShape& shape,
                              const AutoPlacement& placement,
                              uint64_t file_bytes);

    /**
     * @brief Refuse an explicit config that provably cannot work (gh#148).
     * @param tier_name Tier being admitted.
     * @return true to proceed; false with `last_residency_error_` set.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    bool config_admits(const std::string& tier_name);

    /**
     * @brief Log a refusal and stash its typed code + message (gh#148).
     * @param tier_name Tier being refused.
     * @param code Typed error the facade will surface.
     * @param why Operator-actionable explanation.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    void refuse_residency(const std::string& tier_name,
                          entropic_error_t code,
                          const std::string& why);

    /**
     * @brief Load + activate a tier with residency bookkeeping. Returns
     *        the backend pointer on success, nullptr on failure.
     * @utility
     * @version 2.2.4
     */
    InferenceBackend* activate_and_track(
        const std::string& tier_name,
        const std::shared_ptr<InferenceBackend>& backend);

    /**
     * @brief Build the failing GenerationResult for a missing/oversize
     *        tier. Translates the orchestrator's residency-error stash
     *        into a typed C ABI error code and clears it.
     * @utility
     * @version 2.2.4
     */
    GenerationResult build_no_model_error(const std::string& tier_name);

    /**
     * @brief Deactivate current main tier for swap.
     * @version 1.8.2
     */
    void deactivate_current_if_needed(InferenceBackend* incoming);

    /**
     * @brief Ensure the active tier's LoRA adapter is loaded.
     *
     * Extracted from get_model to keep it knots-clean. Swaps the
     * LoRA adapter for `result`'s backend and records the timing +
     * active-adapter name on last_routing_result_.
     *
     * @param tier_name Tier whose adapter to ensure.
     * @param result Active backend (LoRA applied to its context).
     * @utility
     * @version 2.3.7
     */
    void ensure_tier_lora(const std::string& tier_name,
                          InferenceBackend* result);

    /**
     * @brief Warm-deactivate or cold-unload the current main tier.
     *
     * Extracted from deactivate_current_if_needed. keep_warm=true →
     * deactivate; false → unload + fire Evicted residency event.
     *
     * @param current The backend leaving the active slot.
     * @utility
     * @version 2.3.7
     */
    void unload_or_warm_current(InferenceBackend* current);

    /**
     * @brief Classify task using router model.
     * @return Pair of (tier_name, raw_digit); ("","") when the router is not loaded, (default tier, "") when no digit mapped.
     * @version 1.8.2
     */
    std::pair<std::string, std::string> classify_task(
        const std::vector<Message>& messages);

    /**
     * @brief Deactivate any active LoRA adapter.
     * @param ctx llama_context to clear from.
     * @return true if an adapter was deactivated.
     * @version 1.9.2
     */
    bool deactivate_if_active(llama_context* ctx);

    /**
     * @brief Ensure correct LoRA adapter is active for a tier.
     *
     * If tier has adapter_path, activates it. If tier has no
     * adapter_path, deactivates any active adapter.
     *
     * @param tier_name Target tier.
     * @param ctx llama_context for activation.
     * @return Adapter swap time in ms (0 if no swap needed).
     * @version 1.9.2
     */
    double ensure_adapter_for_tier(
        const std::string& tier_name, llama_context* ctx);

    /**
     * @brief Unload one backend, keeping its adapter registrations (gh#164).
     * @param backend Backend to release. Null or already-COLD is a no-op.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    void release_backend(InferenceBackend* backend);

    /**
     * @brief Fire Evicted for every tier backed by `backend` (gh#164), and
     *        clear the active-tier record when it names one of them.
     * @param backend Backend that was just unloaded.
     * @utility
     * @req REQ-INFER-019
     * @version 2.13.0
     */
    void announce_eviction(const InferenceBackend* backend);

    /**
     * @brief Re-ensure the secondary roles (router, draft) after a release
     *        (gh#164).
     *
     * `entropic_release_model(NULL)` drops them along with the tiers, and
     * neither `classify_task` nor the speculative path reloads a role on
     * its own — routing would have degraded to the default tier, silently
     * and permanently, for the rest of the handle's life. Both calls are
     * no-ops when the role is already loaded.
     *
     * @utility
     * @req REQ-INFER-020
     * @version 2.13.0
     */
    void ensure_secondary_roles();

    /**
     * @brief Preload the LoRA adapters of every tier sharing one backend,
     *        at that backend's activation (gh#157).
     *
     * Replaces the init-time `preload_adapters()`, which required the base
     * model to be loaded already and therefore skipped — permanently, with
     * only a warning — every tier whose GGUF was not the default tier's.
     *
     * @param backend Freshly activated backend.
     * @utility
     * @req REQ-INFER-023
     * @version 2.13.0
     */
    void preload_adapters_for_model(InferenceBackend* backend);

    /**
     * @brief Build per-tier backends and adapters from config.
     * @param config Full engine config.
     * @return true on success, false if any tier model file is missing.
     * @utility
     * @version 2.0.2
     */
    bool create_tier_backends(const ParsedConfig& config);

    /**
     * @brief Build routing maps (tier_map_, handoff_rules_) from config.
     * @param config Full engine config.
     * @utility
     * @version 2.0.2
     */
    void build_routing_tables(const ParsedConfig& config);

    /**
     * @brief Activate the default tier (and load if not yet loaded).
     * @param config Full engine config.
     * @return true on success.
     * @utility
     * @version 2.0.2
     */
    bool activate_default_tier(const ParsedConfig& config);

    /**
     * @brief Activate the router model if configured.
     * @param config Full engine config.
     * @utility
     * @version 2.0.2
     */
    void activate_router(const ParsedConfig& config);

    /**
     * @brief Activate the speculative-draft model if configured.
     *
     * Loads the draft GGUF (resolved via the bundled-models registry
     * or as a literal path) into the secondary loader's `"draft"`
     * role when `config.inference.speculative.enabled` is true and a
     * `draft_model` value is set. Logs but does NOT fail engine init
     * if the draft cannot be loaded — speculative is opt-in, so a
     * misconfigured draft degrades to plain decode rather than
     * blocking startup.
     *
     * @param config Full engine config.
     * @utility
     * @version 2.1.11
     */
    void activate_draft(const ParsedConfig& config);

    /**
     * @brief Load bundled grammars from data directory at startup.
     * @version 1.9.3
     */
    void load_bundled_grammars();

    /**
     * @brief Resolve grammar_key to grammar content string.
     * @param params Generation params (mutated).
     * @param tier_name Active tier for frontmatter fallback.
     * @version 1.9.3
     */
    void resolve_grammar_key(GenerationParams& params,
                             const std::string& tier_name);

    /**
     * @brief Resolve this dispatch's grammar, refusing an unregistered
     *        TIER grammar before anything decodes (gh#154).
     *
     * gh#154 first refused an unresolvable tier stem at CONFIGURE. That
     * broke the documented register-after-configure workflow:
     * `entropic_grammar_register` and `entropic_grammar_register_file`
     * both require an orchestrator, which exists only after configure, so
     * a consumer holding its grammar in memory (or at a path the engine
     * cannot discover) had no legal order of calls left. Configure now
     * warns; the refusal lands HERE, at first use, where "not registered
     * yet" and "never going to be" are finally distinguishable.
     *
     * Runs BEFORE `get_model`, so a doomed run costs no model swap and
     * cannot decode. The rule itself is not re-implemented: this calls
     * `resolve_grammar_key` and asks `tier_grammar_unresolved` about the
     * result.
     *
     * @param params Params for this dispatch (mutated: grammar resolved).
     * @param tier_name Selected tier.
     * @return A refusal result carrying `ENTROPIC_ERROR_GRAMMAR_NOT_FOUND`
     *         when the tier named a grammar the registry does not hold;
     *         `std::nullopt` otherwise.
     * @req REQ-INFER-007
     * @utility
     * @version 2.13.0
     */
    std::optional<GenerationResult> refuse_unresolved_tier_grammar(
        GenerationParams& params, const std::string& tier_name);

    /**
     * @brief Resolve each batch arm's grammar, refusing the whole batch
     *        if any arm's tier grammar is unregistered (gh#154).
     *
     * A batch is ONE decode over a shared prefill, so it cannot run
     * half-constrained: one unresolved arm refuses all of them, with the
     * offending tier named.
     *
     * @param params_list Per-request base params.
     * @param tiers Per-request tier names ("" = `lead`).
     * @param lead Lead tier name, used for empty entries.
     * @param[out] out Grammar-resolved params, one per request.
     * @return The refusal result, or `std::nullopt` when every arm resolves.
     * @req REQ-INFER-007
     * @utility
     * @version 2.13.0
     */
    std::optional<GenerationResult> refuse_unresolved_batch_grammars(
        const std::vector<GenerationParams>& params_list,
        const std::vector<std::string>& tiers,
        const std::string& lead,
        std::vector<GenerationParams>& out);

    /**
     * @brief Apply tier sampler defaults + stage tools for every batch arm.
     *
     * Split out of `generate_batch` when the gh#154 grammar gate pushed it
     * past the ABC gate. Runs after the shared model is resolved — which
     * is precisely why the grammar refusal cannot live here.
     *
     * @param model Backend all arms share.
     * @param tiers Per-request tier names ("" = `lead`).
     * @param lead Lead tier name.
     * @param resolved Grammar-resolved params, staged in place.
     * @utility
     * @version 2.13.0
     */
    void stage_batch_arms(InferenceBackend* model,
                          const std::vector<std::string>& tiers,
                          const std::string& lead,
                          std::vector<GenerationParams>& resolved);

    /**
     * @brief Apply per-tier sampler config to params. (gh#82, v2.4.4)
     *
     * Sets `params.temperature` / `params.max_tokens` from the tier's
     * frontmatter-configured values when (a) the tier has them set and
     * (b) the incoming params are still at the GenerationParams struct
     * default — i.e. an explicit per-call override is preserved.
     *
     * @param params Generation params (mutated).
     * @param tier_name Active tier.
     * @version 2.4.4
     */
    void apply_tier_sampler_defaults(GenerationParams& params,
                                     const std::string& tier_name);

    /**
     * @brief Apply tier sampler defaults + stage tools for a generate
     *        dispatch (gh#87).
     *
     * Copies params, applies per-tier sampler defaults, and stages the
     * turn's tool defs on the backend for common_chat rendering. Single
     * call so the generate entry points stay under the knots ABC/SLOC
     * gates.
     *
     * gh#154 (v2.13.0): grammar resolution moved OUT of here to
     * `refuse_unresolved_tier_grammar`, which every entry point calls
     * before `get_model` — the refusal has to happen before a model is
     * resolved, and this runs after one. `params` therefore arrives with
     * its grammar already resolved.
     *
     * @param model Active backend (tools staged here).
     * @param params Grammar-resolved generation params.
     * @param tier_name Selected tier.
     * @return Resolved params (tools staged as a side effect on `model`).
     * @utility
     * @version 2.13.0
     */
    GenerationParams resolve_and_stage(InferenceBackend* model,
                                       const GenerationParams& params,
                                       const std::string& tier_name);

    /**
     * @brief Resolve speculative target/draft llama_model pointers
     *        from current orchestrator state.
     *
     * @param[out] target_out Active main-tier llama_model, or nullptr.
     * @param[out] draft_out  Configured draft llama_model, or nullptr.
     * @return Empty string on success; diagnostic on missing side.
     * @utility
     * @version 2.1.11
     */
    std::string resolve_speculative_pair(
        llama_model*& target_out, llama_model*& draft_out) const;

    /**
     * @brief Attempt to route through the speculative kernel for
     *        non-streaming generate. Returns true when the kernel ran
     *        (result populated); false to fall back to plain decode.
     * @param tier_name Resolved tier name, for the per-tier `speculative.mtp`
     *        override (gh#108, v2.9.4) — empty when no tier context applies.
     * @utility
     * @version 2.9.4
     */
    bool try_speculative_route(
        InferenceBackend* model,
        const std::vector<Message>& messages,
        const GenerationParams& params,
        const std::string& tier_name,
        GenerationResult& result);

    /**
     * @brief Dispatch a generate call to either the speculative kernel
     *        (when enabled + pair compatible) or the standard
     *        non-streaming path. Extracted to keep generate() under
     *        the SLOC gate.
     * @param tier_name Resolved tier name, threaded through to the
     *        per-tier `speculative.mtp` override (gh#108, v2.9.4).
     * @utility
     * @version 2.9.4
     */
    GenerationResult run_generate_dispatch(
        InferenceBackend* model,
        const std::vector<Message>& messages,
        const GenerationParams& params,
        const std::string& tier_name);

    /**
     * @brief Same as `try_speculative_route` but for the streaming
     *        path — passes the per-token callback and cancel flag
     *        through to the kernel.
     * @param tier_name Resolved tier name, for the per-tier `speculative.mtp`
     *        override (gh#108, v2.9.4).
     * @utility
     * @version 2.9.4
     */
    bool try_speculative_route_streaming(
        InferenceBackend* model,
        const std::vector<Message>& messages,
        const GenerationParams& params,
        const std::string& tier_name,
        std::function<void(std::string_view)> on_token,
        std::atomic<bool>& cancel,
        GenerationResult& result);

    /**
     * @brief Route a generate call through the target-owned MTP kernel
     *        (gh#106). The target backend owns the MTP head (no separate
     *        draft backend); the head GGUF is `speculative.draft.path` and
     *        the draft window is `speculative.n_draft`. Returns true when
     *        the kernel ran (result populated); false to fall back to
     *        plain decode (non-llama backend, or kernel NOT_SUPPORTED).
     * @utility
     * @version 2.9.0
     */
    bool try_mtp_route(
        InferenceBackend* model,
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view)> on_token,
        std::atomic<bool>& cancel,
        GenerationResult& result);

    /**
     * @brief Resolve whether MTP should be attempted for this tier+request
     *        (gh#108, v2.9.4): a tier's `speculative_mtp` override wins over
     *        the global `speculative.mtp` flag when set; the request-level
     *        grammar safety net (a dynamic `params.grammar` on an
     *        MTP-effective tier) is applied by the caller, not here.
     * @utility
     * @version 2.9.4
     */
    bool resolve_mtp_effective(const std::string& tier_name) const;
};

} // namespace entropic
