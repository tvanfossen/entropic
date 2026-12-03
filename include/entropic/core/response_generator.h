// SPDX-License-Identifier: Apache-2.0
/**
 * @file response_generator.h
 * @brief Response generation subsystem for the agentic loop.
 *
 * Handles tier routing via inference interface, system prompt assembly,
 * streaming with interrupt/pause, and tool call parsing.
 *
 * @version 1.8.4
 */

#pragma once

#include <entropic/core/engine_types.h>
#include <entropic/core/stream_think_filter.h>
#include <entropic/interfaces/i_hook_handler.h>
#include <entropic/interfaces/i_inference_callbacks.h>

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace entropic {

/**
 * @brief Result of a generate_response call.
 * @version 1.8.4
 */
struct GenerateResult {
    std::string content;        ///< Cleaned response content
    std::string tool_calls_json; ///< Tool calls as JSON (empty if none)
    std::string finish_reason;  ///< "stop", "length", "interrupted"
};

/**
 * @brief Handles model response generation, tier routing, pause/injection.
 *
 * Subsystem of AgentEngine. Uses InferenceInterface function pointers
 * to communicate with the inference layer without compile-time dependency.
 *
 * @version 1.8.4
 */
class ResponseGenerator {
public:
    /**
     * @brief Construct a response generator.
     * @param inference Inference interface (function pointers).
     * @param loop_config Loop configuration.
     * @param callbacks Shared callbacks (reference).
     * @param events Interrupt/pause signal flags.
     * @version 1.8.4
     */
    ResponseGenerator(const InferenceInterface& inference,
                      const LoopConfig& loop_config,
                      EngineCallbacks& callbacks,
                      GenerationEvents events);

    /**
     * @brief Generate model response, routing tier first if needed.
     * @param ctx Loop context (mutated: tier locked, system prompt rebuilt).
     * @return Generation result with content and tool calls.
     * @req REQ-LOOP-003
     * @version 1.8.4
     */
    GenerateResult generate_response(LoopContext& ctx);

    /**
     * @brief Check if the last response indicates completion.
     * @param content Response content.
     * @param tool_calls_json Tool calls JSON (may be "[]").
     * @return true if response is complete.
     * @req REQ-IDEN-003
     * @version 1.8.4
     */
    bool is_response_complete(const std::string& content,
                              const std::string& tool_calls_json);

private:
    /**
     * @brief Route and lock tier before first generation.
     * @param ctx Loop context.
     * @req REQ-IDEN-001
     * @version 1.8.4
     */
    void lock_tier_if_needed(LoopContext& ctx);

    /**
     * @brief Generate via streaming with interrupt/pause.
     * @param ctx Loop context.
     * @return Generation result.
     * @req REQ-LOOP-006
     * @req REQ-LOOP-008
     * @version 1.8.4
     */
    GenerateResult generate_streaming(LoopContext& ctx);

    /**
     * @brief Generate via batch (non-streaming).
     * @param ctx Loop context.
     * @return Generation result.
     * @req REQ-LOOP-003
     * @version 1.8.4
     */
    GenerateResult generate_batch(LoopContext& ctx);

    /**
     * @brief Dispatch the batch backend call, honoring interrupts. (gh#81, v2.4.2)
     *
     * Prefers `inference_.generate_cancellable` when wired: spawns a
     * short-lived observer thread mirroring the engine's
     * `interrupt_flag_` into the C-ABI int cancel flag for the
     * duration of the call. Falls back to plain `inference_.generate`
     * for backends without the cancellable field.
     *
     * v2.14.7 (gh#245): prefers `inference_.generate_ex`, which also
     * reports the finish reason.
     *
     * @param msgs_json Serialized messages.
     * @param params_json Serialized params.
     * @param[out] result_json Backend-allocated result (caller frees).
     * @param[out] finish_reason Backend-allocated finish reason (caller
     *        frees), left NULL when the backend has no generate_ex.
     * @return Backend return code (0 ok, ENTROPIC_ERROR_CANCELLED on
     *         interrupt, other error codes otherwise).
     * @req REQ-LOOP-006
     * @version 2.14.7
     */
    int dispatch_batch_generate(
        const std::string& msgs_json,
        const std::string& params_json,
        char** result_json,
        char** finish_reason);

    /**
     * @brief Start the poller that mirrors the stop flags into the C int.
     * @param cancel_int Backend cancel int; borrowed, set to 1 on stop.
     * @param done Retirement flag; borrowed.
     * @return The poller thread, non-joinable when nothing to watch.
     * @utility
     * @version 2.13.0
     */
    std::thread spawn_cancel_poller(int& cancel_int,
                                    std::atomic<bool>& done) const;

    /**
     * @brief Inject prompts + serialize messages/params for a turn.
     *
     * Shared prep extracted from generate_streaming/generate_batch to
     * keep both knots-clean. Injects tool prompt + engine-state
     * reminder, logs, and serializes.
     *
     * @param ctx Loop context.
     * @param mode Label for the log line ("stream"/"batch").
     * @return {messages_json, params_json}.
     * @req REQ-LOOP-007
     * @version 2.3.7
     */
    std::pair<std::string, std::string> prepare_prompts(
        LoopContext& ctx, const char* mode);

    /**
     * @brief Handle pause during streaming generation.
     * @param ctx Loop context.
     * @param partial Content generated so far.
     * @return Updated content after pause handling.
     * @req REQ-LOOP-006
     * @version 1.8.4
     */
    std::string handle_pause(LoopContext& ctx,
                             const std::string& partial);

    /**
     * @brief Serialize messages to JSON for inference interface.
     * @param messages Message list.
     * @return JSON string.
     * @version 1.8.4
     */
    static std::string serialize_messages(
        const std::vector<Message>& messages);

    /**
     * @brief Build generation params JSON with tier routing.
     * @param tier Locked tier name (embedded in params for orchestrator).
     * @param session_key Session key ("" omitted).
     * @param force_tool_call v2.14.6: force this generation's tool call.
     * @param only_tool v2.14.6: when non-empty, offer only this tool (the
     *        forced retry after a prose answer may only conclude).
     * @param phase v2.14.8 (gh#255): the active phase; its set fields are
     *        added as per-call sampler values.
     * @return JSON string {tier, session?, force_tool_call?, tools?,
     *         phase fields?}.
     * @req REQ-IDEN-001
     * @version 2.14.8
     */
    std::string build_params_json(const std::string& tier,
                                  const std::string& session_key = "",
                                  bool force_tool_call = false,
                                  const std::string& only_tool = "",
                                  const std::string& phase = "default");

    /**
     * @brief Append an "[engine] iteration N/MAX..." reminder to the
     *        first system message.
     *
     * Demo ask #1 (v2.1.0): models in deep delegations have no view of
     * their own iteration count or remaining budget. Identity prompts
     * encode anti-spiral rules ("after 3 calls, pivot") that the model
     * cannot enforce because it doesn't know its own count. This
     * helper surfaces the engine-side counters as a system-prompt
     * augmentation visible to every generation step. No new persistent
     * messages are appended — the line is added to the system content
     * for THIS turn only.
     *
     * @param messages Caller's message vector (returned augmented copy).
     * @param ctx Loop context — pulls metrics.iterations and
     *            metrics.tool_calls; max_iterations is resolved against
     *            the per-tier override (effective_max_iterations) or
     *            falls back to LoopConfig.max_iterations.
     * @return Messages with the reminder line appended to the system
     *         message; original returned unchanged when no system
     *         message exists.
     * @req REQ-LOOP-007
     * @version 2.1.0
     */
    std::vector<Message> inject_engine_state_reminder(
        const std::vector<Message>& messages,
        const LoopContext& ctx);

    InferenceInterface inference_;     ///< Inference function pointers
    LoopConfig loop_config_;           ///< Loop configuration
    EngineCallbacks& callbacks_;       ///< Shared callbacks
    GenerationEvents events_;          ///< Interrupt/pause flags
    HookInterface hooks_;              ///< Hook dispatch (v1.9.1)
    /// @brief Global stream observer fires on every token from every
    ///        generation path — batch entropic_run, entropic_run_streaming,
    ///        and delegate child loops. Persists across EngineCallbacks
    ///        reassignment in run_streaming (stored separately). (2.0.6-rc16)
    TokenCallback stream_observer_ = nullptr;
    void* stream_observer_data_ = nullptr;

    /// @brief Persistent state-transition observer, parallel to
    /// stream_observer_. Survives the EngineCallbacks reassignment
    /// done by run_streaming so the PAUSED transition emitted from
    /// handle_pause still reaches the consumer. (gh#40 fallout, v2.1.10)
    void (*state_observer_)(int, void*) = nullptr;
    void* state_observer_data_ = nullptr;

public:
    /**
     * @brief Set the hook dispatch interface.
     * @param hooks Hook dispatch interface.
     * @utility
     * @version 1.9.1
     */
    void set_hooks(const HookInterface& hooks) { hooks_ = hooks; }

    /**
     * @brief Set the global stream observer.
     *
     * Fires for every token from every generation path: batch
     * entropic_run, entropic_run_streaming, and delegate child loops.
     * Stored separately from EngineCallbacks so it survives the
     * set_callbacks() reassignment done by run_streaming.
     *
     * @param observer Callback invoked with each token (nullable).
     * @param user_data Forwarded to observer unchanged.
     * @utility
     * @version 2.0.6-rc16
     */
    void set_stream_observer(TokenCallback observer, void* user_data) {
        stream_observer_ = observer;
        stream_observer_data_ = user_data;
    }

    /**
     * @brief Get the registered stream observer callback.
     * @return Function pointer (nullptr if unset).
     * @utility
     * @version 2.0.6-rc16
     */
    TokenCallback stream_observer() const { return stream_observer_; }

    /**
     * @brief Set the persistent state-transition observer.
     *
     * Mirrors set_stream_observer's persistent-slot pattern so the
     * PAUSED transition emitted from handle_pause reaches the
     * consumer even after run_streaming overwrites EngineCallbacks.
     *
     * @param observer State callback (nullable).
     * @param user_data Forwarded to observer.
     * @req REQ-LOOP-001
     * @version 2.1.10
     */
    void set_state_observer(
        void (*observer)(int, void*), void* user_data) {
        state_observer_ = observer;
        state_observer_data_ = user_data;
    }

    /**
     * @brief Get the observer's user_data pointer.
     * @return Opaque pointer passed to observer callbacks.
     * @utility
     * @version 2.0.6-rc16
     */
    void* stream_observer_data() const { return stream_observer_data_; }

    /**
     * @brief Resolves (tier, phase) to the phase's settings (gh#255).
     *
     * nullopt means the tier declares no such phase, so nothing overrides
     * the tier's own sampler settings.
     */
    using PhaseResolver = std::function<std::optional<PhaseConfig>(
        const std::string& tier, const std::string& phase)>;

    /**
     * @brief Install the phase resolver (v2.14.8, gh#255).
     *
     * The engine installs one that reads its tier info. Without one, no
     * phase reaches a generation.
     *
     * @param resolver Resolver (may be empty).
     * @req REQ-IDEN-004
     * @version 2.14.8
     */
    void set_phase_resolver(PhaseResolver resolver) {
        phase_resolver_ = std::move(resolver);
    }

private:
    PhaseResolver phase_resolver_;  ///< gh#255: (tier, phase) → settings
};

} // namespace entropic
