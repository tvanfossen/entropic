// SPDX-License-Identifier: Apache-2.0
/**
 * @file backend.h
 * @brief InferenceBackend concrete base class.
 *
 * Owns: lifecycle state machine, transition mutex, metrics, logging.
 * Subclasses override: do_load, do_activate, do_deactivate, do_unload,
 * do_generate, do_generate_streaming, do_complete, do_count_tokens,
 * do_evaluate_logprobs.
 *
 * @par Thread safety
 * - state() is lock-free (std::atomic<ModelState>)
 * - load/activate/deactivate/unload acquire transition_mutex_
 * - generate/generate_streaming/complete require ACTIVE state,
 *   do NOT acquire transition_mutex_ (generation is concurrent with
 *   state queries, but not with state transitions)
 * - evaluate_logprobs acquires eval_mutex_ (separate from transition
 *   and generation — evaluation can run concurrently with generation)
 *
 * @par State machine
 * @code
 *   COLD ──load()──> WARM ──activate()──> ACTIVE
 *     ^               |                     |
 *     └──unload()─────┘<──deactivate()──────┘
 * @endcode
 *
 * Internal to inference .so — not exposed across boundaries.
 *
 * @version 1.9.13
 */

#pragma once

#include <entropic/types/backend_capability.h>
#include <entropic/types/config.h>
#include <entropic/types/generation_result.h>
#include <entropic/types/logprob_result.h>
#include <entropic/types/message.h>
#include <entropic/interfaces/i_hook_handler.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace entropic {

/**
 * @brief Concrete base class for inference backends (80% logic).
 *
 * Public methods implement the lifecycle state machine, transition
 * locking, timing, and logging. Protected virtual methods are the
 * 20% that subclasses override with backend-specific logic.
 *
 * @par Transition rules (enforced by base class)
 * - load():              COLD → WARM (no-op if WARM/ACTIVE)
 * - activate():          WARM → ACTIVE (auto-loads if COLD)
 * - deactivate():        ACTIVE → WARM (no-op if not ACTIVE)
 * - unload():            any → COLD (idempotent)
 * - load_and_activate(): COLD → ACTIVE (convenience)
 *
 * Invalid transitions are no-ops with INFO log (not errors).
 *
 * @version 1.9.13
 */
class InferenceBackend {
public:
    virtual ~InferenceBackend() = default;

    /* ── Lifecycle (template methods — own the state machine) ── */

    /**
     * @brief Load model into CPU RAM (COLD → WARM).
     * @param config Model configuration (path, context length, GPU layers, etc.).
     * @return true on success.
     * @version 1.8.2
     */
    bool load(const ModelConfig& config);

    /**
     * @brief Promote to GPU (WARM → ACTIVE). Loads first if COLD.
     * @return true on success.
     * @version 1.8.2
     */
    bool activate();

    /**
     * @brief Release GPU layers (ACTIVE → WARM). No-op if not ACTIVE.
     * @version 1.8.2
     */
    void deactivate();

    /**
     * @brief Full unload (→ COLD). Releases all RAM + VRAM.
     * @version 1.8.2
     */
    void unload();

    /**
     * @brief Bring a model to ACTIVE in as few file reads as possible.
     *
     * From COLD this is ONE whole-file read, straight into the residency
     * the config asks for (gh#148). It used to be `load()` then
     * `activate()`: the first read placed every layer on the CPU with
     * `n_gpu_layers = 0`, and the second immediately threw that model away
     * and read the whole file again with the configured split. One cold
     * activation, two whole-file reads of a file that can be 13 GB.
     *
     * From WARM it promotes, which IS still a reload — llama.cpp ties
     * offloading to the model load (design decision #19), so a WARM model
     * cannot re-place its layers without being read again. That path is
     * what `keep_warm` buys and is deliberately unchanged.
     *
     * @param config Model configuration (path, context length, gpu_layers).
     * @return true when the backend is ACTIVE afterwards.
     * @req REQ-INFER-002
     * @version 2.13.0
     */
    bool load_and_activate(const ModelConfig& config);

    /* ── Generation (require ACTIVE state) ───────────────── */

    /**
     * @brief Generate a complete response.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @return GenerationResult with content, token count, timing.
     *         Returns error result if not ACTIVE.
     * @version 1.8.2
     */
    GenerationResult generate(
        const std::vector<Message>& messages,
        const GenerationParams& params);

    /**
     * @brief Generate a complete response with cancellation support.
     *
     * gh#81 (v2.4.2): the no-cancel `generate` overload above runs to
     * `max_tokens` or natural stop with no path to honor a mid-decode
     * interrupt. The engine's loop-top interrupt check can then take
     * a full generation cycle to fire — observed ~60s on qwen3_6_a3b
     * at max_tokens=400.
     *
     * This overload mirrors `generate_streaming`'s contract: the
     * backend polls `cancel` per token (latency: one token) and
     * returns a result with `finish_reason="cancelled"` and
     * `error_code=ENTROPIC_ERROR_CANCELLED` when cancellation lands.
     *
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param cancel Atomic flag — when true, subclass must stop decoding.
     * @return GenerationResult.
     * @version 2.4.2
     */
    GenerationResult generate(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::atomic<bool>& cancel);

    /**
     * @brief Generate with per-token streaming callback.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param on_token Called for each token (valid only during callback).
     * @param cancel Set to true to abort. Latency: one token.
     * @return GenerationResult with final content and timing.
     * @version 1.8.2
     */
    GenerationResult generate_streaming(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view token)> on_token,
        std::atomic<bool>& cancel);

    /**
     * @brief Generate via the speculative-decoding kernel (v2.1.11).
     *
     * Public wrapper around `do_generate_speculative`. Validates
     * ACTIVE state, then delegates to the subclass override. Backends
     * that do not implement the kernel return
     * `ENTROPIC_ERROR_NOT_SUPPORTED` — the orchestrator falls back to
     * `generate_streaming` in that case.
     *
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param on_token Per-accepted-token callback.
     * @param cancel Cancellation flag.
     * @return GenerationResult.
     * @version 2.1.11
     */
    GenerationResult generate_speculative(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view token)> on_token,
        std::atomic<bool>& cancel);

    /**
     * @brief Raw text completion without chat template.
     * @param prompt Raw prompt string (no chat formatting).
     * @param params Generation parameters.
     * @return GenerationResult.
     * @version 1.8.2
     */
    GenerationResult complete(
        const std::string& prompt,
        const GenerationParams& params);

    /* ── Evaluation (require ACTIVE state) ─────────────── */

    /**
     * @brief Evaluate per-token log-probabilities for a token sequence.
     * @param tokens Array of token IDs to evaluate.
     * @param n_tokens Number of tokens in the array (minimum 2).
     * @return LogprobResult with per-token logprobs and perplexity.
     * @throws std::runtime_error if model is not ACTIVE.
     * @throws std::runtime_error if n_tokens < 2.
     *
     * @par Thread safety
     * Serialized by eval_mutex_. Does not block generation.
     * Uses a temporary KV cache sequence ID — no mutation of
     * generation state.
     *
     * @version 1.9.10
     */
    LogprobResult evaluate_logprobs(
        const int32_t* tokens,
        int n_tokens);

    /**
     * @brief Compute perplexity for a token sequence.
     * @param tokens Array of token IDs.
     * @param n_tokens Number of tokens (minimum 2).
     * @return Perplexity as exp(-mean(logprobs)).
     *
     * Convenience method — calls evaluate_logprobs() and returns
     * only the perplexity value.
     *
     * @version 1.9.10
     */
    float compute_perplexity(
        const int32_t* tokens,
        int n_tokens);

    /* ── Queries (lock-free) ─────────────────────────────── */

    /**
     * @brief Current lifecycle state (lock-free read).
     * @return Current ModelState value.
     * @utility
     * @version 1.8.2
     */
    ModelState state() const { return state_.load(std::memory_order_acquire); }

    /**
     * @brief True when state is ACTIVE.
     * @return true if state is ACTIVE, false otherwise.
     * @utility
     * @version 1.8.2
     */
    bool is_active() const { return state() == ModelState::ACTIVE; }

    /**
     * @brief True when state is WARM or ACTIVE.
     * @return true if state is WARM or ACTIVE, false if COLD.
     * @utility
     * @version 1.8.2
     */
    bool is_loaded() const { return state() != ModelState::COLD; }

    /**
     * @brief Count tokens using model's tokenizer.
     * @return Exact count if loaded, len/4 estimate if COLD.
     * @version 1.8.2
     */
    int count_tokens(const std::string& text) const;

    /**
     * @brief Tokenize text to token IDs.
     * @param text Input text.
     * @return Token ID vector (empty if COLD or error).
     * @utility
     * @version 1.10.2
     */
    virtual std::vector<int32_t> tokenize_text(
        const std::string& text) const { return {}; }

    /**
     * @brief Model's context window size.
     * @return Maximum context length in tokens.
     * @utility
     * @version 1.8.2
     */
    int context_length() const { return config_.context_length; }

    /**
     * @brief Invalidate any backend-owned prompt/KV caches.
     *
     * Called when identity or prompt-prefix inputs change so stale
     * cached prefixes are never served against the new system prompt.
     * Default is a no-op for backends with no cache.
     * (P1-7, 2.0.6-rc16)
     *
     * @utility
     * @version 2.0.6-rc16
     */
    virtual void clear_prompt_cache() {}

    /**
     * @brief The tool-call CLOSE marker for the active chat format (gh#103).
     *
     * Returns the string that terminates a single tool call in the model's
     * native format (e.g. "</tool_call>"), or "" when there is no reliable
     * marker (no tools staged / content-only format). The orchestrator appends
     * it to GenerationParams.stop for tiers in "sequential" tool_call_mode so
     * the decode loop halts at the FIRST closed tool call (one tool/turn).
     * Default "" → no stop injected (batch behavior). Backends that own a
     * native tool-call format override this. (gh#103)
     *
     * @return Close marker, or empty if none applies.
     * @utility
     * @version 2.8.2
     */
    virtual std::string tool_call_close_marker() const { return ""; }

    /**
     * @brief Stored model config.
     * @return Const reference to the ModelConfig used for this backend.
     * @utility
     * @version 1.8.2
     */
    const ModelConfig& config() const { return config_; }

    /* ── Capability queries (v1.9.13) ────────────────────── */

    /**
     * @brief Query whether this backend supports a capability.
     * @param cap Capability to query.
     * @return true if supported.
     *
     * Base class returns false for all capabilities. Subclasses
     * override do_supports() to declare their capabilities.
     * Lock-free — no state transitions involved.
     *
     * @version 1.9.13
     */
    bool supports(BackendCapability cap) const;

    /**
     * @brief Get all supported capabilities as a vector.
     * @return Vector of capabilities this backend supports.
     *
     * Convenience method. Iterates BackendCapability enum, calls
     * supports() on each.
     *
     * @version 1.9.13
     */
    std::vector<BackendCapability> capabilities() const;

    /* ── Backend metadata (v1.9.13) ──────────────────────── */

    /**
     * @brief Get backend metadata.
     * @return BackendInfo populated from model metadata after load().
     *         Returns default (empty) info with name only if COLD.
     *
     * Base class returns a default-constructed BackendInfo with name
     * from do_backend_name(). Subclasses override do_info() to populate
     * architecture, quantization, memory usage, etc.
     *
     * @version 1.9.13
     */
    BackendInfo info() const;

    /**
     * @brief The tool-call GBNF the last render derived, if any (gh#154).
     *
     * The second grammar source (the first being
     * `GenerationParams::grammar`). It never appears on the params, so a
     * caller holding only the params cannot tell whether the decode was
     * constrained — the orchestrator asks the backend instead, and builds
     * `GenerationResult::grammar` from both.
     *
     * Base returns "" — a backend that stages no tools has no such
     * grammar, which is the honest answer rather than a stub.
     *
     * @return Render-derived tool-call GBNF, or "" when none is staged.
     * @req REQ-INFER-008
     * @version 2.13.0
     */
    virtual std::string active_tool_grammar() const { return {}; }

    /* ── Model state management (v1.9.13) ────────────────── */

    /**
     * @brief Save model state to buffer.
     * @param seq_id Sequence identifier (0 for single-sequence backends).
     * @param buffer Output buffer. Caller owns the returned data.
     * @return true on success. false if not ACTIVE or unsupported.
     *
     * For transformers: saves KV cache state for the sequence.
     * For recurrent: saves hidden state.
     *
     * @version 1.9.13
     */
    bool save_state(int seq_id, std::vector<uint8_t>& buffer) const;

    /**
     * @brief Restore model state from buffer.
     * @param seq_id Sequence identifier to restore into.
     * @param buffer Previously saved state buffer.
     * @return true on success. false if incompatible or unsupported.
     * @version 1.9.13
     */
    bool restore_state(int seq_id, const std::vector<uint8_t>& buffer);

    /**
     * @brief Clear/reset model state for a sequence.
     * @param seq_id Sequence identifier (-1 for all sequences).
     * @return true on success.
     *
     * For transformers: clears KV cache.
     * For recurrent: resets hidden state to initial values.
     *
     * @version 1.9.13
     */
    bool clear_state(int seq_id = -1);

    /* ── Multi-sequence generation (v1.9.13) ─────────────── */

    /**
     * @brief Generate with explicit sequence ID.
     * @param seq_id Sequence identifier for multi-sequence backends.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @return GenerationResult with seq_id set.
     *
     * Default: ignores seq_id, delegates to generate().
     *
     * @version 1.9.13
     */
    GenerationResult generate_seq(
        int seq_id,
        const std::vector<Message>& messages,
        const GenerationParams& params);

    /**
     * @brief Streaming generation with explicit sequence ID.
     * @param seq_id Sequence identifier.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param on_token Per-token callback.
     * @param cancel Cancellation flag.
     * @return GenerationResult with seq_id set.
     * @version 1.9.13
     */
    GenerationResult generate_streaming_seq(
        int seq_id,
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view token)> on_token,
        std::atomic<bool>& cancel);

    /* ── Same-prefix batch generation (gh#98, v2.8.0) ────── */

    /**
     * @brief Generate N independent same-prefix requests together.
     *
     * For traffic where N requests share a large verbatim prompt prefix and
     * differ only in a short suffix (e.g. NPC agents per game tick): the
     * shared prefix is prefilled once and fanned out to N sequences, then the
     * suffixes + outputs are decoded in batched forward passes, each sampled
     * under its own request's grammar. Requires ACTIVE state.
     *
     * @param requests Per-request message lists (all sharing a prefix).
     * @param params Per-request generation params (each may carry its grammar).
     * @param cancel Cooperative cancel flag.
     * @return One GenerationResult per request, in input order.
     * @version 2.8.0
     */
    std::vector<GenerationResult> generate_batch(
        const std::vector<std::vector<Message>>& requests,
        const std::vector<GenerationParams>& params,
        std::atomic<bool>& cancel);

protected:
    /* ── Subclass overrides (20%) ────────────────────────── */

    /**
     * @brief Load model into CPU RAM. Called under transition_mutex_.
     * @param config Validated model config.
     * @return true on success. Set last_error_ on failure.
     * @version 1.8.2
     */
    virtual bool do_load(const ModelConfig& config) = 0;

    /**
     * @brief Promote loaded model to GPU. Called under transition_mutex_.
     * @return true on success.
     * @version 1.8.2
     */
    virtual bool do_activate() = 0;

    /**
     * @brief Load COLD → ACTIVE in one step. Called under transition_mutex_.
     *
     * The default is the historical behaviour — load, then activate — so a
     * subclass that has no cheaper route (and every mock) keeps working
     * unchanged. `LlamaCppBackend` overrides it to read the file ONCE with
     * the configured `gpu_layers` instead of reading it once for the CPU
     * placement and again for the real one (gh#148).
     *
     * @param config Validated model config.
     * @return true on success. Set last_error_ on failure.
     * @req REQ-INFER-002
     * @version 2.13.0
     */
    virtual bool do_load_active(const ModelConfig& config) {
        return do_load(config) && do_activate();
    }

public:
    /**
     * @brief Drop one session's resident KV and release its slot (gh#165).
     *
     * Called when a session's conversation is REPLACED wholesale
     * (`entropic_session_context_set`), so the restored history cannot decode
     * against a prefix the conversation it replaced left in the cache. The
     * session's next turn costs a cold prefill, which is exactly what an
     * LRU-evicted session already costs.
     *
     * Default is a no-op: a backend with no per-session KV has nothing to
     * forget, and every mock therefore needs no override (decision #32 —
     * new methods carry a default implementation).
     *
     * @param session_key Session whose KV to drop; `""` is the default
     *        session.
     * @req REQ-LOOP-010
     * @version 2.13.0
     */
    virtual void forget_session_kv(const std::string& session_key) {
        (void)session_key;
    }

protected:

    /**
     * @brief Release GPU, keep CPU. Called under transition_mutex_.
     * @version 1.8.2
     */
    virtual void do_deactivate() = 0;

    /**
     * @brief Full unload. Called under transition_mutex_.
     * @version 1.8.2
     */
    virtual void do_unload() = 0;

    /**
     * @brief Subclass generation. Called only when ACTIVE.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @return Generation result populated by the subclass.
     * @version 1.8.2
     */
    virtual GenerationResult do_generate(
        const std::vector<Message>& messages,
        const GenerationParams& params) = 0;

    /**
     * @brief Subclass batch generation with cancel-flag support.
     *
     * gh#81 (v2.4.2): default implementation ignores `cancel` and
     * delegates to the no-cancel `do_generate` override, preserving
     * pre-v2.4.2 behavior for backends that haven't opted in. Backends
     * that want responsive interrupts override this method and poll
     * `cancel` per decode iteration (mirroring `do_generate_streaming`).
     *
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param cancel Atomic cancel flag; ignored by this default.
     * @return Generation result from the no-cancel `do_generate` override —
     *         behaviourally identical to not passing a flag at all.
     * @req REQ-INFER-005
     * @version 2.4.2
     */
    virtual GenerationResult do_generate(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::atomic<bool>& cancel) {
        (void)cancel;
        return do_generate(messages, params);
    }

    /**
     * @brief Subclass same-prefix batch generation (gh#98, v2.8.0).
     *
     * Default implementation is a transparent serial fallback: each request
     * runs through the single-request `do_generate` in turn. Backends that
     * support multi-sequence batched decode (LlamaCppBackend on a plain-KV
     * arch) override this to prefill the shared prefix once and fan out.
     *
     * @param requests Per-request message lists.
     * @param params Per-request generation params.
     * @param cancel Atomic cancel flag.
     * @return One result per request, in input order.
     * @utility
     * @version 2.8.0
     */
    virtual std::vector<GenerationResult> do_generate_batch(
        const std::vector<std::vector<Message>>& requests,
        const std::vector<GenerationParams>& params,
        std::atomic<bool>& cancel) {
        std::vector<GenerationResult> out;
        out.reserve(requests.size());
        for (std::size_t i = 0; i < requests.size(); ++i) {
            out.push_back(do_generate(requests[i], params[i], cancel));
        }
        return out;
    }

    /**
     * @brief Subclass streaming generation. Called only when ACTIVE.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param on_token Callback invoked per emitted token.
     * @param cancel Atomic flag — when true, subclass must stop streaming.
     * @return Generation result populated by the subclass.
     * @version 1.8.2
     */
    virtual GenerationResult do_generate_streaming(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view token)> on_token,
        std::atomic<bool>& cancel) = 0;

    /**
     * @brief Subclass speculative-decoding streaming generation.
     *
     * Same contract as `do_generate_streaming` (callback fires once
     * per *accepted* token, cancel flag honored between accept rounds)
     * but the backend is expected to drive a draft model through
     * `common_speculative_*` (or equivalent) to propose tokens, then
     * verify them in batch against the target. Output distribution
     * MUST be bit-identical to plain decode on rejection cases
     * (correctness contract from the v2.1.11 proposal).
     *
     * Default returns a result with `ENTROPIC_ERROR_NOT_SUPPORTED` —
     * backends that don't implement speculative fall through to the
     * standard streaming path via the orchestrator.
     *
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param on_token Callback for each accepted token.
     * @param cancel Atomic cancel flag.
     * @return Generation result. On NOT_SUPPORTED, caller should fall
     *         back to do_generate_streaming.
     * @version 2.1.11
     */
    virtual GenerationResult do_generate_speculative(
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view token)> on_token,
        std::atomic<bool>& cancel);

    /**
     * @brief Subclass raw completion. Called only when ACTIVE.
     * @param prompt Raw prompt string (no chat template applied).
     * @param params Generation parameters.
     * @return Generation result populated by the subclass.
     * @version 1.8.2
     */
    virtual GenerationResult do_complete(
        const std::string& prompt,
        const GenerationParams& params) = 0;

    /**
     * @brief Subclass token counting. Called only when model loaded.
     * @param text Text whose tokens should be counted.
     * @return Token count for the provided text.
     * @version 1.8.2
     */
    virtual int do_count_tokens(const std::string& text) const = 0;

    /**
     * @brief Backend-specific logprob evaluation.
     * @param tokens Token IDs to evaluate.
     * @param n_tokens Number of tokens.
     * @return LogprobResult with per-token logprobs (N-1 values).
     *
     * Called by evaluate_logprobs() after state validation and
     * eval_mutex_ acquisition. The base class handles state
     * assertion, minimum token count validation, mutex, perplexity
     * computation from logprobs, and logging. The implementation
     * handles batch allocation, decode calls, logit extraction,
     * and temporary seq_id lifecycle.
     *
     * @version 1.9.10
     */
    virtual LogprobResult do_evaluate_logprobs(
        const int32_t* tokens,
        int n_tokens) = 0;

    /* ── New overridable methods (v1.9.13) ───────────────── */

    /**
     * @brief Declare supported capabilities.
     * @param cap Capability to check.
     * @return true if this backend supports the capability.
     *
     * Default: returns false for everything.
     *
     * @version 1.9.13
     */
    virtual bool do_supports(BackendCapability cap) const;

    /**
     * @brief Return backend name identifier.
     * @return Short name (e.g. "llama.cpp", "axcl").
     *
     * Pure virtual — every backend must identify itself.
     *
     * @version 1.9.13
     */
    virtual std::string do_backend_name() const = 0;

    /**
     * @brief Populate backend metadata.
     * @return BackendInfo with model-specific details.
     *
     * Default: returns BackendInfo with name from do_backend_name().
     *
     * @version 1.9.13
     */
    virtual BackendInfo do_info() const;

    /**
     * @brief Save model state (KV cache or hidden state).
     * @param seq_id Sequence identifier.
     * @param buffer Output buffer.
     * @return true on success. Default: returns false (not supported).
     * @version 1.9.13
     */
    virtual bool do_save_state(int seq_id,
                               std::vector<uint8_t>& buffer) const;

    /**
     * @brief Restore model state.
     * @param seq_id Sequence identifier.
     * @param buffer State data to restore.
     * @return true on success. Default: returns false (not supported).
     * @version 1.9.13
     */
    virtual bool do_restore_state(int seq_id,
                                  const std::vector<uint8_t>& buffer);

    /**
     * @brief Clear/reset model state.
     * @param seq_id Sequence ID, or -1 for all.
     * @return true on success. Default: returns false (not supported).
     * @version 1.9.13
     */
    virtual bool do_clear_state(int seq_id);

    /**
     * @brief Generate with sequence ID.
     * @param seq_id Sequence identifier.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @return GenerationResult.
     *
     * Default: ignores seq_id, delegates to do_generate().
     *
     * @version 1.9.13
     */
    virtual GenerationResult do_generate_seq(
        int seq_id,
        const std::vector<Message>& messages,
        const GenerationParams& params);

    /**
     * @brief Streaming generation with sequence ID.
     * @param seq_id Sequence identifier.
     * @param messages Conversation history.
     * @param params Generation parameters.
     * @param on_token Per-token callback.
     * @param cancel Cancellation flag.
     * @return GenerationResult.
     *
     * Default: ignores seq_id, delegates to do_generate_streaming().
     *
     * @version 1.9.13
     */
    virtual GenerationResult do_generate_streaming_seq(
        int seq_id,
        const std::vector<Message>& messages,
        const GenerationParams& params,
        std::function<void(std::string_view token)> on_token,
        std::atomic<bool>& cancel);

    std::string last_error_;  ///< Last error message for diagnostics

    /**
     * @brief Fire ON_MODEL_LOAD pre-hook.
     * @param config Model config being loaded.
     * @return true if hook cancelled the load.
     * @version 2.14.6
     */
    bool fire_model_load_hook(const ModelConfig& config);  ///< @utility

    /**
     * @brief WARM → ACTIVE promotion. CALLER MUST HOLD transition_mutex_.
     *
     * Extracted from `activate()` (gh#148) so `load_and_activate` can pick
     * between the one-read cold path and this promotion under a SINGLE
     * acquisition of the non-recursive transition mutex.
     *
     * @return true when the backend is ACTIVE afterwards; false when it was
     *         neither WARM nor ACTIVE, or the activation failed.
     * @utility
     * @req REQ-INFER-002
     * @version 2.13.0
     */
    bool promote_to_active();

public:
    /**
     * @brief Set the hook dispatch interface.
     *
     * v2.14.7 (gh#226): public. It sat in a protected section, so nothing
     * outside a subclass could call it, and in production nothing did.
     *
     * @param hooks Hook dispatch interface.
     * @utility
     * @version 2.14.7
     */
    void set_hooks(const HookInterface& hooks) { hooks_ = hooks; }

protected:
    /// @brief State transition slot accessible to subclasses for
    /// test-only injection. Pre-v2.3.10 this lived in the private
    /// section, blocking LlamaCppBackend::inject_tokenizer_for_test
    /// from flipping the backend into WARM without a real model.
    /// Production code path (load/activate/etc) still owns the
    /// normal transitions; this opens just a side door for mocks.
    /// @version 2.3.10
    std::atomic<ModelState> state_{ModelState::COLD};

private:
    ModelConfig config_;
    std::mutex transition_mutex_;  ///< Guards state TRANSITIONS only
    std::mutex eval_mutex_;        ///< Guards evaluation calls (separate from generation) (v1.9.10)
    HookInterface hooks_;          ///< Hook dispatch (v1.9.1)
};

} // namespace entropic
