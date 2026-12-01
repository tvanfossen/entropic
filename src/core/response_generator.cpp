// SPDX-License-Identifier: Apache-2.0
/**
 * @file response_generator.cpp
 * @brief Response generation implementation.
 * @version 1.8.4
 */

#include <entropic/core/response_generator.h>

#include "prompt_log_util.h"  // gh#152: log the transcript, not the re-emission
#include <entropic/mcp/utf8_sanitize.h>
#include <entropic/types/error.h>
#include <entropic/types/logging.h>
#include <entropic/types/run_scope.h>

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <thread>
#include <unordered_map>

static auto logger = entropic::log::get("core.response_generator");

namespace entropic {

/**
 * @brief A grammar-bound run's params: its grammar, no tools (gh#231, v2.15.0).
 *
 * Single-shot by design: the generation is the answer, so nothing it could
 * call is offered and no forced call is asked for.
 *
 * @param params_json Params built for the tier.
 * @param ctx Loop context (metadata "run_grammar" when grammar-bound).
 * @return Params JSON, unchanged for an ordinary run.
 * @utility
 * @version 2.15.0
 */
static std::string with_run_grammar(const std::string& params_json, const LoopContext& ctx) {
    auto g = ctx.metadata.find("run_grammar");
    std::string out = params_json;
    if (g != ctx.metadata.end()) {
        auto j = nlohmann::json::parse(params_json, nullptr, false);
        if (j.is_object()) {
            j.erase("tools");
            j.erase("force_tool_call");
            j["grammar"] = g->second;
            out = j.dump();
        }
    }
    return out;
}


/**
 * @brief Whether the generation in progress must stop (gh#158).
 *
 * Two independent reasons, exactly as `StdioTransport::request_cancelled`
 * has them, and for the same reason. `events.interrupt` is the HANDLE-WIDE
 * flag — `entropic_interrupt()`, "stop everything". `current_run_cancelled()`
 * is the token of the run decoding right now, which is what
 * `entropic_interrupt_session(key)` sets.
 *
 * Pre-2.13.0 this path consulted the handle flag ALONE, which is the gap the
 * gh#158 audit found in its own first half: keying the run guard gave a
 * session its own cancel token, ba48877 taught the agent loop and the MCP
 * transports to poll it, and left the DECODE — the longest-running thing a
 * session does — answering only to the handle-wide flag. A per-session
 * interrupt therefore could not stop the generation it named.
 *
 * @param events Interrupt/pause flag pair (nullable fields tolerated).
 * @return true when this generation should cancel.
 * @utility
 * @version 2.13.0
 */
static bool generation_cancelled(const GenerationEvents& events) {
    return (events.interrupt != nullptr
            && events.interrupt->load(std::memory_order_acquire))
        || current_run_cancelled();
}

/// Per-tier system prompt hash for diff detection across delegations.
static std::unordered_map<std::string, size_t> s_tier_system_hash;
/// @brief gh#152: bodies already shown in this tier's prompt log.
static std::unordered_map<std::string, entropic::PromptLogDedup>
    s_tier_prompt_dedup;

/**
 * @brief Log the system message, in full only when it has changed.
 *
 * Tracks the system prompt hash per-tier so consecutive delegations to the
 * same tier correctly detect content drift.
 *
 * @param i Position in the message list.
 * @param msg The system message.
 * @param tier Locked tier name.
 * @utility
 * @version 2.12.2
 */
static void log_system_message(size_t i, const Message& msg,
                               const std::string& tier) {
    size_t h = std::hash<std::string>{}(msg.content);
    size_t prev = s_tier_system_hash[tier];
    s_tier_system_hash[tier] = h;
    if (h != prev || prev == 0) {
        logger->info("[{}] role=system hash={:016x} prev={:016x}\n{}",
                     i, h, prev, msg.content);
    } else {
        logger->info("[{}] role=system [unchanged, {} chars, hash={:016x}]",
                     i, msg.content.size(), h);
    }
}

/**
 * @brief Log one non-system message, in full the first time only.
 *
 * gh#152: this used to log every message in full on every turn. The list
 * grows monotonically, so a message emitted at turn 5 was re-logged by
 * turns 6, 7, 8 … and a reader counting model output by grepping the log
 * over-counted by roughly the number of remaining turns. A consumer read
 * 147 lines against 380 across two A/B arms and took it for one arm looping
 * 2.6x more; it was re-emission, and the hunt landed in their code.
 *
 * The system message has been elided this way since v2.0.6. Extending it to
 * the roles that ACCUMULATE is what makes the log read as the transcript it
 * was already being read as.
 *
 * @param i Position in the message list.
 * @param msg The message.
 * @param dedup Per-tier record of bodies already shown.
 * @utility
 * @version 2.12.2
 */
static void log_other_message(size_t i, const Message& msg,
                              entropic::PromptLogDedup& dedup) {
    const size_t h = std::hash<std::string>{}(msg.content);
    if (dedup.note(h) || entropic::prompt_log_unabridged()) {
        logger->info("[{}] role={}\n{}", i, msg.role, msg.content);
        return;
    }
    logger->info("{}", entropic::prompt_log_reference(
        i, msg.role, msg.content.size(), h));
}

/**
 * @brief Log the assembled prompt, each distinct body in full exactly once.
 *
 * A reader can count model output from this log without over-counting; set
 * ENTROPIC_LOG_FULL_PROMPT=1 for the unabridged pre-gh#152 dump when
 * diagnosing what the model actually saw.
 *
 * @param messages Message list being sent to inference.
 * @param tier Locked tier name.
 * @utility
 * @version 2.12.2
 */
static void log_prompt(const std::vector<Message>& messages,
                       const std::string& tier) {
    logger->info("─── Prompt ({} messages, tier={}) ───",
                 messages.size(), tier);
    auto& dedup = s_tier_prompt_dedup[tier];
    for (size_t i = 0; i < messages.size(); ++i) {
        if (messages[i].role == "system") {
            log_system_message(i, messages[i], tier);
        } else {
            log_other_message(i, messages[i], dedup);
        }
    }
    logger->info("─── End prompt ───");
}

/**
 * @brief Construct a response generator.
 * @param inference Inference interface.
 * @param loop_config Loop configuration.
 * @param callbacks Shared callbacks.
 * @param events Interrupt/pause flags.
 * @utility
 * @version 1.8.4
 */
ResponseGenerator::ResponseGenerator(
    const InferenceInterface& inference,
    const LoopConfig& loop_config,
    EngineCallbacks& callbacks,
    GenerationEvents events)
    : inference_(inference),
      loop_config_(loop_config),
      callbacks_(callbacks),
      events_(events) {}

/**
 * @brief Generate model response, routing first if needed.
 * @param ctx Loop context.
 * @return Generation result.
 * @req REQ-LOOP-003
 * @version 1.8.4
 */
GenerateResult ResponseGenerator::generate_response(LoopContext& ctx) {
    lock_tier_if_needed(ctx);

    if (loop_config_.stream_output) {
        return generate_streaming(ctx);
    }
    return generate_batch(ctx);
}

/**
 * @brief Check if a response indicates completion.
 * @param content Response content.
 * @param tool_calls_json Tool calls JSON.
 * @return true if complete.
 * @req REQ-IDEN-003
 * @version 1.8.4
 */
bool ResponseGenerator::is_response_complete(
    const std::string& content,
    const std::string& tool_calls_json) {
    if (inference_.is_response_complete == nullptr) {
        return !content.empty();
    }
    return inference_.is_response_complete(
        content.c_str(), tool_calls_json.c_str(),
        inference_.adapter_data) != 0;
}

/**
 * @brief Route and lock tier before first generation.
 * @param ctx Loop context.
 * @req REQ-IDEN-001
 * @version 1.8.4
 */
void ResponseGenerator::lock_tier_if_needed(LoopContext& ctx) {
    if (!ctx.locked_tier.empty()) {
        if (callbacks_.on_tier_selected != nullptr) {
            callbacks_.on_tier_selected(ctx.locked_tier.c_str(),
                                        callbacks_.user_data);
        }
        return;
    }

    if (inference_.route == nullptr) {
        ctx.locked_tier = "default";
        return;
    }

    auto msgs_json = serialize_messages(ctx.messages);
    char* result_json = nullptr;
    int rc = inference_.route(msgs_json.c_str(), &result_json,
                              inference_.orchestrator_data);
    if (rc == 0 && result_json != nullptr) {
        ctx.locked_tier = result_json;
        if (inference_.free_fn != nullptr) {
            inference_.free_fn(result_json);
        }
    } else {
        ctx.locked_tier = "default";
        logger->warn("Routing failed (rc={}), using default tier", rc);
    }

    logger->info("Locked tier: {}", ctx.locked_tier);
    if (callbacks_.on_tier_selected != nullptr) {
        callbacks_.on_tier_selected(ctx.locked_tier.c_str(),
                                    callbacks_.user_data);
    }
}

// ── Streaming token accumulator context ──────────────────

/**
 * @brief Context passed to the streaming token callback.
 * @utility
 * @version 1.8.4
 */
struct StreamAccumulator {
    std::string content;              ///< Accumulated content
    EngineCallbacks* callbacks;       ///< Callback reference
    GenerationEvents* events;         ///< Event flags
    const HookInterface* hooks;       ///< Hook dispatch (v1.9.1)
    int token_index = 0;              ///< Token counter (v1.9.1)
    bool interrupted = false;         ///< Set when interrupt detected
    /// @brief Pointer to the backend's cancel flag (gh#20, v2.1.5).
    ///
    /// When the interrupt event fires, the token callback writes 1
    /// here so the next iteration of the backend's decode loop stops
    /// within a single token instead of running to natural EOS.
    int* cancel_flag = nullptr;
    /// @brief Global observer — fires on every token alongside
    ///        callbacks->on_stream_chunk. (2.0.6-rc16)
    void (*observer)(const char*, size_t, void*) = nullptr;
    void* observer_data = nullptr;    ///< Observer user_data
};

/**
 * @brief Token callback for streaming generation.
 *
 * gh#158 (v2.13.0): the per-token interrupt poll consults this RUN's cancel
 * token as well as the handle-wide flag, so `entropic_interrupt_session`
 * stops the stream it names. The callback runs inline on the run's own
 * thread, which is what makes the thread-local token readable here.
 *
 * @param token Token string.
 * @param len Token length.
 * @param user_data StreamAccumulator pointer.
 * @req REQ-LOOP-008
 * @version 2.14.2
 */
static void stream_token_callback(
    const char* token,
    size_t len,
    void* user_data) {
    auto* acc = static_cast<StreamAccumulator*>(user_data);

    // gh#20 (v2.1.5): two coupled bugs lived here.
    //
    // (A) The previous implementation set `acc->interrupted = true`
    //     and returned early WITHOUT propagating the interrupt to the
    //     backend. The backend's cancel_flag stayed 0, so llama_cpp
    //     ran to natural EOS — up to 60s of wasted decode after the
    //     user pressed Ctrl-C.
    //
    // (B) The early return also dropped every post-interrupt token
    //     from `acc->content`. When the backend finally finished
    //     cleanly, the response_generator built the iter result from
    //     this truncated buffer (e.g. 7 chars instead of the 107
    //     decoded tokens forming a valid tool call), throwing away
    //     fully-formed output.
    //
    // The fix raises the cancel flag for the backend AND keeps
    // appending the token so the content buffer is complete up to
    // the cancel point. The backend stops on its next loop iteration
    // (<= 1 token wall-time); whatever made it through is preserved.
    bool just_interrupted = acc->events != nullptr
        && generation_cancelled(*acc->events)
        && !acc->interrupted;
    if (just_interrupted) {
        acc->interrupted = true;
        // gh#49 (v2.1.12): log the cancel-flag raise so a session
        // log can confirm the per-token interrupt poll observed the
        // engine-level flag. Pre-v2.1.12 the bissell-llm-studio
        // repro saw the "Engine interrupted" line on 0->1 transition
        // but no evidence the per-token poll ever fired — this log
        // is the first observable receipt of the propagation.
        logger->info("Stream interrupt observed at token {}; "
                     "raising backend cancel_flag",
                     acc->token_index);
        if (acc->cancel_flag != nullptr) {
            *acc->cancel_flag = 1;
        }
    }

    acc->content.append(token, len);
    // gh#208 (v2.14.2): a streaming run's own sink first — published to
    // this (the run's) thread. The handle-wide slot is only for a caller
    // that registered one outside any streaming run.
    if (!emit_to_current_run_stream(token, len)
        && acc->callbacks->on_stream_chunk != nullptr) {
        acc->callbacks->on_stream_chunk(token, len,
                                         acc->callbacks->user_data);
    }

    // Global observer — fires on every token regardless of whether
    // the caller registered on_stream_chunk. (2.0.6-rc16)
    if (acc->observer != nullptr) {
        acc->observer(token, len, acc->observer_data);
    }

    // Hook: ON_STREAM_TOKEN (v1.9.1)
    if (acc->hooks != nullptr && acc->hooks->fire_info != nullptr) {
        std::string json = "{\"token_index\":"
            + std::to_string(acc->token_index++) + "}";
        acc->hooks->fire_info(acc->hooks->registry,
            ENTROPIC_HOOK_ON_STREAM_TOKEN, json.c_str());
    }
}

/**
 * @brief The backend's reported finish reason, or "stop" (gh#245).
 * @param finish Backend-allocated reason, possibly NULL or empty.
 * @return The reason.
 * @utility
 * @version 2.14.7
 */
static std::string reported_finish(const char* finish) {
    return (finish != nullptr && *finish != '\0') ? std::string(finish)
                                                   : std::string("stop");
}

/**
 * @brief Free up to two inference-allocated strings.
 * @param free_fn The interface's free function (may be NULL).
 * @param a First string (may be NULL).
 * @param b Second string (may be NULL).
 * @utility
 * @version 2.14.7
 */
static void free_inference_strings(entropic_inference_free_fn free_fn,
                                   char* a, char* b) {
    if (free_fn == nullptr) { return; }
    if (a != nullptr) { free_fn(a); }
    if (b != nullptr) { free_fn(b); }
}

/**
 * @brief Resolve a stream's finish_reason from rc + content size.
 *
 * gh#20 (v2.1.5) resolution order: CANCELLED → "interrupted";
 * EVAL_CONTEXT_FULL → "context_overflow"; error with partial content →
 * "partial"; error with none → "error"; clean → "stop".
 *
 * v2.13.0: the overflow refusal is given its OWN reason rather than folded
 * into "error". "error" is not terminal for the loop — it falls through to
 * the empty-turn ladder, which appends a correction message and retries a
 * prompt that was already too big. Retrying it makes it bigger.
 *
 * @param rc Backend return code.
 * @param content_size Accumulated content length.
 * @return finish_reason string.
 * @utility
 * @version 2.13.0
 */
static std::string resolve_stream_finish_reason(int rc,
                                                size_t content_size) {
    std::string reason;
    if (rc == ENTROPIC_ERROR_CANCELLED) {
        logger->info("Stream cancelled by interrupt after {} chars",
                     content_size);
        reason = "interrupted";
    } else if (rc == ENTROPIC_ERROR_EVAL_CONTEXT_FULL) {
        logger->error("Stream refused: the prompt does not fit this tier's "
                      "context — see the inference log for the token "
                      "breakdown (rc={})", rc);
        reason = "context_overflow";
    } else if (rc != 0 && content_size > 0) {
        logger->warn("Stream failed (rc={}) after {} chars — "
                     "preserving partial", rc, content_size);
        reason = "partial";
    } else if (rc != 0) {
        logger->error("Stream failed (rc={}) with no partial content", rc);
        reason = "error";
    } else {
        reason = "stop";
    }
    return reason;
}

/**
 * @brief Inject prompts + serialize messages/params for a turn.
 *
 * v2.14.8 (gh#255): passes the active phase to build_params_json.
 *
 * @param ctx Loop context.
 * @param mode Label for the log line ("stream"/"batch").
 * @return {messages_json, params_json}.
 * @req REQ-LOOP-007
 *
 * v2.15.0 (gh#231): params go through with_run_grammar.
 * @version 2.15.0
 */
std::pair<std::string, std::string> ResponseGenerator::prepare_prompts(
    LoopContext& ctx, const char* mode) {
    // gh#87 (v2.7.0): tool defs no longer string-injected into the system
    // message — they flow as structured JSON via build_params_json →
    // params.tools, and common_chat renders them in the model's native
    // format. Only the runtime engine-state reminder is injected here.
    auto messages = inject_engine_state_reminder(ctx.messages, ctx);
    logger->info("Generate ({}): tier={}, {} messages",
                 mode, ctx.locked_tier, messages.size());
    log_prompt(messages, ctx.locked_tier);
    // v2.14.6: "1" forces any tool call; "complete" (the nudged turn already
    // answered in prose) forces the call AND offers entropic.complete only.
    auto force = ctx.metadata.find("force_tool_call");
    const std::string mode_value =
        force != ctx.metadata.end() ? force->second : "";
    return {serialize_messages(messages),
            with_run_grammar(build_params_json(ctx.locked_tier, ctx.session_key,
                                               !mode_value.empty(),
                                               mode_value == "complete"
                                                   ? "entropic.complete" : "",
                                               ctx.active_phase),
                             ctx)};
}

/**
 * @brief Generate via streaming.
 * v2.14.7 (gh#245): prefers generate_stream_ex, which reports the finish
 * reason.
 *
 * @param ctx Loop context.
 * @return Generation result.
 * @req REQ-LOOP-006
 * @req REQ-LOOP-008
 * @version 2.14.7
 */
GenerateResult ResponseGenerator::generate_streaming(LoopContext& ctx) {
    if (inference_.generate_stream == nullptr) {
        logger->warn("No streaming function, falling back to batch");
        return generate_batch(ctx);
    }

    auto [msgs_json, params_json] = prepare_prompts(ctx, "stream");

    int cancel_flag = 0;
    StreamAccumulator acc;
    acc.callbacks = &callbacks_;
    acc.events = &events_;
    acc.hooks = &hooks_;
    // gh#20 (v2.1.5): give the token callback a path to raise the
    // backend cancel flag when an interrupt is observed. Without
    // this, the previous implementation would early-return out of
    // the token callback without ever telling the backend to stop.
    acc.cancel_flag = &cancel_flag;
    // Wire the persistent stream observer so every token — including
    // batch entropic_run and delegate child-loop generations — reaches
    // any registered observer. (P0-1, 2.0.6-rc16)
    acc.observer = stream_observer_;
    acc.observer_data = stream_observer_data_;

    char* finish = nullptr;
    int rc = inference_.generate_stream_ex != nullptr
        ? inference_.generate_stream_ex(msgs_json.c_str(), params_json.c_str(),
                                        stream_token_callback, &acc,
                                        &cancel_flag, &finish,
                                        inference_.backend_data)
        : inference_.generate_stream(msgs_json.c_str(), params_json.c_str(),
                                     stream_token_callback, &acc,
                                     &cancel_flag, inference_.backend_data);

    GenerateResult result;
    result.finish_reason = resolve_stream_finish_reason(rc,
                                                        acc.content.size());
    // gh#245 (v2.14.7): a clean stream takes the backend's reason.
    if (result.finish_reason == "stop") {
        result.finish_reason = reported_finish(finish);
    }
    free_inference_strings(inference_.free_fn, finish, nullptr);
    // Issue #3 (v2.1.1): inbound boundary from llama_cpp. Models can emit
    // malformed UTF-8 mid-stream (partial multi-byte runs under XML-tool-call
    // pressure, decoder desyncs). Sanitize ONCE at message-finalization,
    // never per-token — a multi-byte codepoint may split across token
    // boundaries and per-token sanitize would corrupt valid output.
    // See include/entropic/mcp/utf8_sanitize.h for the boundary policy.
    result.content = mcp::sanitize_utf8(acc.content);
    result.tool_calls_json = "[]";
    logger->info("Generate complete (stream): finish={}, {} chars",
                 result.finish_reason, result.content.size());
    return result;
}

/**
 * @brief Whether a nullable stop flag is set (gh#158).
 * @param flag Flag pointer; nullptr means "no such flag", never "stop".
 * @return true when the flag exists and is set.
 * @utility
 * @version 2.13.0
 */
static bool flag_raised(const std::atomic<bool>* flag) {
    return flag != nullptr && flag->load(std::memory_order_acquire);
}

/**
 * @brief Start the poller that mirrors the stop flags into the C-ABI int.
 *
 * The C boundary carries `int*`, not `std::atomic<bool>*`, so something has
 * to bridge them; this is that something, and it polls at 10ms.
 *
 * gh#158 (v2.13.0): it watches TWO flags now — the handle-wide interrupt and
 * the token of the run that issued this generation. The run token must be
 * read HERE, on the run's own thread, because it is published as a
 * thread-local: calling `current_run_cancelled()` inside the lambda would
 * have run on the poller's thread, where nothing is installed, and answered
 * false forever.
 *
 * @param cancel_int The backend's cancel int; set to 1 when either flag
 *                   fires. Borrowed — must outlive the returned thread.
 * @param done Set by the caller to retire the poller. Borrowed likewise.
 * @return The poller thread, or a default-constructed (non-joinable) thread
 *         when there is no flag to watch.
 * @req REQ-LOOP-006
 * @utility
 * @version 2.13.0
 */
std::thread ResponseGenerator::spawn_cancel_poller(
    int& cancel_int, std::atomic<bool>& done) const {
    const std::atomic<bool>* handle_flag = events_.interrupt;
    const std::atomic<bool>* run_token = current_run_cancel();
    if (handle_flag == nullptr && run_token == nullptr) {
        return {};
    }
    return std::thread(
        [&cancel_int, &done, handle_flag, run_token]() {
            while (!done.load(std::memory_order_acquire)) {
                if (flag_raised(handle_flag) || flag_raised(run_token)) {
                    cancel_int = 1;
                    return;
                }
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(10));
            }
        });
}

/**
 * @brief Dispatch the batch backend call. See header. (gh#81, v2.4.2)
 *
 * gh#158 (v2.13.0): the cancel poller now watches this RUN's token as well
 * as the handle-wide flag — see `generation_cancelled`.
 *
 * v2.14.7 (gh#245): prefers generate_ex, which also reports the finish
 * reason; NULL cancel keeps the speculative dispatch, as plain generate.
 *
 * @return Status code from the selected generate entry point, 0 on
 *         success.
 * @req REQ-LOOP-006
 * @version 2.14.7
 */
int ResponseGenerator::dispatch_batch_generate(
    const std::string& msgs_json,
    const std::string& params_json,
    char** result_json,
    char** finish_reason) {
    const bool has_ex = inference_.generate_ex != nullptr;
    // Fall back to the no-cancel entry for backends that predate the
    // generate_cancellable ABI field.
    //
    // gh#110 (v2.9.6): also prefer the no-cancel entry whenever
    // speculative decoding is enabled. `generate_cancellable`'s
    // backing orchestrator call deliberately bypasses
    // run_generate_dispatch (speculative/MTP routing) — batch-with-
    // cancel only ever calls plain decode. The plain `generate` entry
    // point runs run_generate_dispatch and is therefore the only
    // batch path that can reach MTP. v1 tradeoff: a speculative batch
    // turn is not cancellable mid-decode (documented, not silent).
    if ((!has_ex && inference_.generate_cancellable == nullptr)
        || loop_config_.speculative_enabled) {
        return has_ex
            ? inference_.generate_ex(msgs_json.c_str(), params_json.c_str(),
                                     result_json, finish_reason, nullptr,
                                     inference_.backend_data)
            : inference_.generate(msgs_json.c_str(), params_json.c_str(),
                                  result_json, inference_.backend_data);
    }

    // The C-ABI side bridges this int → atomic<bool> for the backend
    // via its own poller; this side mirrors the engine's atomic
    // interrupt_flag_ → the int. Two cheap 10ms-poll hops, but it
    // keeps the C ABI int*-only (no atomic across the .so boundary).
    int cancel_int = generation_cancelled(events_) ? 1 : 0;

    std::atomic<bool> observer_done(false);
    std::thread observer = spawn_cancel_poller(cancel_int, observer_done);

    int rc = has_ex
        ? inference_.generate_ex(msgs_json.c_str(), params_json.c_str(),
                                 result_json, finish_reason, &cancel_int,
                                 inference_.backend_data)
        : inference_.generate_cancellable(msgs_json.c_str(),
                                          params_json.c_str(), result_json,
                                          &cancel_int,
                                          inference_.backend_data);

    observer_done.store(true, std::memory_order_release);
    if (observer.joinable()) { observer.join(); }
    return rc;
}

/**
 * @brief Map a TERMINAL batch return code onto the result, if it is one.
 *
 * Terminal means the loop must not treat the turn as a model failure it
 * can retry. Two codes qualify: a cancellation (gh#81, v2.4.2 — carries
 * whatever partial content arrived, and maps to "interrupted" so the
 * engine transitions to INTERRUPTED, mirroring
 * `resolve_stream_finish_reason`), and a v2.13.0 context refusal (carries
 * nothing, and no retry can shrink the prompt that caused it).
 *
 * Extracted from `generate_batch` so that function stays inside the knots
 * ABC gate once the second code joined it.
 *
 * @param rc Backend return code.
 * @param result_json Raw backend payload (may be NULL).
 * @param[out] result Result populated when rc is terminal.
 * @return true when rc was terminal and `result` is now final.
 * @utility
 * @version 2.13.0
 */
static bool apply_terminal_batch_rc(int rc, const char* result_json,
                                    GenerateResult& result) {
    if (rc == ENTROPIC_ERROR_CANCELLED) {
        result.finish_reason = "interrupted";
        if (result_json != nullptr) {
            result.content = mcp::sanitize_utf8(result_json);
        }
        result.tool_calls_json = "[]";
        logger->info("Generate cancelled (batch) after {} chars",
                     result.content.size());
    } else if (rc == ENTROPIC_ERROR_EVAL_CONTEXT_FULL) {
        result.finish_reason = "context_overflow";
        result.tool_calls_json = "[]";
        logger->error("Generate refused (batch): the prompt does not fit "
                      "this tier's context — see the inference log for the "
                      "token breakdown (rc={})", rc);
    } else {
        return false;
    }
    return true;
}

/**
 * @brief Generate via batch (non-streaming). (gh#81 cancel-aware, v2.4.2)
 * v2.14.7 (gh#245): finish_reason is the backend's when it reports one.
 *
 * @param ctx Loop context.
 * @return Generation result; finish_reason "context_overflow" when the
 *         backend refused the prompt (v2.13.0).
 * @req REQ-LOOP-003
 * @req REQ-INFER-026
 * @version 2.14.7
 */
GenerateResult ResponseGenerator::generate_batch(LoopContext& ctx) {
    if (inference_.generate == nullptr
        && inference_.generate_cancellable == nullptr
        && inference_.generate_ex == nullptr) {
        logger->error("No generate function available");
        return {"", "[]", "error"};
    }

    auto [msgs_json, params_json] = prepare_prompts(ctx, "batch");
    char* result_json = nullptr;
    char* finish = nullptr;

    // gh#81 (v2.4.2): prefer the cancellable dispatch so an interrupt
    // is honored mid-decode (was ~60s lag pre-fix).
    int rc = dispatch_batch_generate(msgs_json, params_json, &result_json,
                                     &finish);

    GenerateResult result;
    // Cancellation and the v2.13.0 context refusal are both terminal and
    // both shaped unlike a retryable failure — see apply_terminal_batch_rc.
    if (!apply_terminal_batch_rc(rc, result_json, result)) {
        if (rc == 0 && result_json != nullptr) {
            // Issue #3 (v2.1.1): inbound boundary, batch path. See the
            // streaming branch above for rationale; same policy applies.
            result.content = mcp::sanitize_utf8(result_json);
            // gh#245 (v2.14.7): the backend's reason ("length" when the
            // output budget cut the turn); "stop" when it reports none.
            result.finish_reason = reported_finish(finish);
            result.tool_calls_json = "[]";
            // Fire observer once with full content so the non-streaming
            // fallback still reaches registered observers. (2.0.6-rc16)
            if (stream_observer_ != nullptr && !result.content.empty()) {
                stream_observer_(result.content.data(),
                                 result.content.size(),
                                 stream_observer_data_);
            }
        } else {
            result.finish_reason = "error";
            logger->error("Generate failed (rc={})", rc);
        }
    }
    free_inference_strings(inference_.free_fn, result_json, finish);
    logger->info("Generate complete (batch): finish={}, {} chars",
                 result.finish_reason, result.content.size());
    return result;
}

/**
 * @brief Handle pause during streaming generation.
 *
 * v2.1.10 (gh#40 fallout): fire the persistent state_observer_ slot
 * in addition to the legacy callbacks_.on_state_change, so consumers
 * see PAUSED during streaming runs where the legacy callbacks have
 * been overwritten by run_streaming's set_callbacks() shuffle.
 *
 * gh#158 (v2.13.0): declining to inject cancels THIS run, not the handle.
 *
 * @param ctx Loop context.
 * @param partial Content generated so far.
 * @return Updated content.
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
std::string ResponseGenerator::handle_pause(
    LoopContext& ctx,
    const std::string& partial) {
    ctx.state = AgentState::PAUSED;
    if (callbacks_.on_state_change != nullptr) {
        callbacks_.on_state_change(
            static_cast<int>(AgentState::PAUSED),
            callbacks_.user_data);
    }
    // gh#40 fallout (v2.1.10): persistent slot fires alongside the
    // legacy on_state_change so consumers see PAUSED during
    // streaming runs where the legacy callbacks_ struct has been
    // overwritten by run_streaming's set_callbacks() shuffle.
    if (state_observer_ != nullptr) {
        state_observer_(static_cast<int>(AgentState::PAUSED),
                        state_observer_data_);
    }

    char* injection = nullptr;
    if (callbacks_.on_pause_prompt != nullptr) {
        callbacks_.on_pause_prompt(partial.c_str(), &injection,
                                    callbacks_.user_data);
    }

    if (injection == nullptr) {
        // gh#158: "the consumer declined to inject" means abandon THIS turn,
        // so raise this run's own token. Falling through to the handle-wide
        // flag (the pre-2.13.0 behaviour) would abort every concurrent
        // session's turn on one session's pause prompt.
        if (!cancel_current_run() && events_.interrupt != nullptr) {
            events_.interrupt->store(true);
        }
        return partial;
    }

    std::string inj(injection);
    if (inj.empty()) {
        ctx.state = AgentState::EXECUTING;
        return partial;
    }

    // Injection provided: append partial + injection to messages
    if (!partial.empty()) {
        Message partial_msg;
        partial_msg.role = "assistant";
        partial_msg.content = partial + "\n\n[Generation paused by user]";
        ctx.messages.push_back(std::move(partial_msg));
    }
    Message inject_msg;
    inject_msg.role = "user";
    inject_msg.content = "[User interjection]: " + inj
        + "\n\nPlease continue with this in mind.";
    ctx.messages.push_back(std::move(inject_msg));

    ctx.state = AgentState::EXECUTING;
    return "";
}

/**
 * @brief Serialize messages to JSON for inference interface.
 * @param messages Message list.
 * @return JSON array string (minimal format).
 * @utility
 * @version 1.8.4
 */
/**
 * @brief JSON-escape one string into a growing buffer.
 * @utility
 * @version 2.1.8
 */
static void json_escape_into(const std::string& s, std::string& out) {
    for (char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:   out += c;      break;
        }
    }
}

/**
 * @brief Serialize a single multimodal content_parts array (gh#37, v2.1.8).
 *
 * Emits `[{"type":"text","text":"..."}, {"type":"image","path":"..."}]`
 * directly — keeps core free of nlohmann/json (design rule #21).
 *
 * @utility
 * @version 2.1.8
 */
static void serialize_content_parts(
    const std::vector<ContentPart>& parts, std::string& out) {
    out += '[';
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) { out += ','; }
        if (parts[i].type == ContentPartType::IMAGE) {
            out += R"({"type":"image","path":")";
            json_escape_into(parts[i].image_path, out);
            out += R"(","url":")";
            json_escape_into(parts[i].image_url, out);
            out += R"("})";
        } else {
            out += R"({"type":"text","text":")";
            json_escape_into(parts[i].text, out);
            out += R"("})";
        }
    }
    out += ']';
}

/**
 * @brief Append a message's tool-use fields to its prompt JSON (v2.14.6).
 *
 * The model never saw its own tool calls: only role + content travelled, so
 * the history read "question, empty reply, result" and the model learned to
 * write result-shaped prose instead of calling (test-outside-root-approval).
 * These fields let the backend render the template's native tool turns.
 *
 * @param m Message.
 * @param json Output being built (one object, before its closing brace).
 * @utility
 * @version 2.14.6
 */
static void append_tool_fields(const Message& m, std::string& json) {
    const auto& md = m.metadata;
    const auto calls = md.find(tool_meta::kCalls);
    if (calls != md.end()) {
        json += ",\"" + std::string(tool_meta::kCalls) + "\":" + calls->second;
    }
    for (const char* key : {tool_meta::kCallText, tool_meta::kCallId, tool_meta::kName}) {
        const auto it = md.find(key);
        if (it == md.end()) { continue; }
        json += ",\"" + std::string(key) + "\":\"";
        json_escape_into(it->second, json);
        json += '"';
    }
}

/**
 * @brief Serialize a message list to the engine-canonical JSON wire shape.
 *
 * Hand-rolled — core has no nlohmann/json dependency (design rule
 * #21). For messages with non-empty `content_parts`, emits an
 * OpenAI-style content array so image parts survive the
 * engine→backend hop (gh#37, v2.1.8). Otherwise emits a plain
 * `"content":"..."` string.
 *
 * @param messages Message vector to serialize.
 * @return JSON array string ready for entropic_inference_generate.
 * @utility
 * @version 2.14.6
 */
std::string ResponseGenerator::serialize_messages(
    const std::vector<Message>& messages) {
    std::string json = "[";
    for (size_t i = 0; i < messages.size(); ++i) {
        if (i > 0) { json += ','; }
        json += "{\"role\":\"" + messages[i].role + "\",\"content\":";
        if (messages[i].content_parts.empty()) {
            json += '"';
            json_escape_into(messages[i].content, json);
            json += '"';
        } else {
            serialize_content_parts(messages[i].content_parts, json);
        }
        append_tool_fields(messages[i], json);  // v2.14.6
        json += '}';
    }
    json += ']';
    return json;
}

/**
 * @brief Narrow a tier's tool defs to the one named tool (v2.14.6).
 *
 * The forced retry after a prose answer may only conclude, so it is offered
 * entropic.complete alone and the forced grammar has nothing else to pick.
 * When the tier was never offered that tool the defs are returned unchanged,
 * the miss is logged as an ERROR, and @p offered is cleared so the caller
 * does not force the retry: forcing "any tool" on a tier that cannot conclude
 * only manufactures calls, and keeps the model from narrating into the
 * iteration cap or the thinking-budget cut, its only exits (v2.14.6 gate,
 * gh#181). configure refusing such a tier is gh#213. [reviewed]: added
 * `offered` so the caller can leave an unconcludable retry unforced.
 *
 * @param tools_json Tier tool defs (MCP JSON array string).
 * @param only_tool Tool name to keep.
 * @param tier Tier name (for the log line).
 * @param offered Set to whether the tier is offered @p only_tool.
 * @return Array holding only @p only_tool, or @p tools_json unchanged.
 * @req REQ-LOOP-004
 * @version 2.14.6 [reviewed]
 */
static std::string restrict_tools(const std::string& tools_json,
                                  const std::string& only_tool,
                                  const std::string& tier,
                                  bool& offered) {
    auto all = nlohmann::json::parse(tools_json, nullptr, false);
    auto kept = nlohmann::json::array();
    if (all.is_array()) {
        for (const auto& t : all) {
            if (t.is_object() && t.value("name", "") == only_tool) {
                kept.push_back(t);
            }
        }
    }
    std::string out = tools_json;
    offered = !kept.empty();
    if (!offered) {
        logger->error("[tools] tier '{}': forced retry may only call '{}', "
                      "but the tier is not offered it; keeping its tools {} "
                      "and NOT forcing the retry",
                      tier, only_tool, tools_json);
    } else {
        logger->info("[tools] tier '{}': forced retry offers only '{}'",
                     tier, only_tool);
        out = kept.dump();
    }
    return out;
}

/**
 * @brief Add a phase's set fields to the params as per-call values.
 *
 * Per-call values take precedence over the tier's own settings
 * (REQ-INFER-021), so a phase overrides exactly the fields it sets.
 *
 * @param j Params object (mutated).
 * @param pc The active phase's settings.
 * @return One-line summary of what was applied, for the log.
 * @req REQ-IDEN-004
 * @version 2.14.8
 */
static std::string append_phase_params(nlohmann::json& j,
                                       const PhaseConfig& pc) {
    std::string applied;
    auto put = [&](const char* key, const nlohmann::json& v) {
        j[key] = v;
        applied += std::string(applied.empty() ? "" : " ") + key + "="
                 + v.dump();
    };
    if (pc.temperature) { put("temperature", *pc.temperature); }
    if (pc.max_output_tokens) { put("max_tokens", *pc.max_output_tokens); }
    if (pc.enable_thinking) { put("enable_thinking", *pc.enable_thinking); }
    if (pc.repeat_penalty) { put("repeat_penalty", *pc.repeat_penalty); }
    return applied;
}


/**
 * @brief Build generation params JSON, including per-tier tool defs.
 *
 * gh#87 (v2.7.0): embeds the tier's structured tool definitions (from the
 * repurposed get_tool_prompt callback — now an MCP JSON array) under
 * `params.tools`. The backend stages them for common_chat rendering, which
 * emits the model's native tool-call format. Replaces the old system-message
 * string injection.
 *
 * v2.14.8 (gh#255): adds the active phase's set fields, logged at INFO.
 *
 * @param tier Locked tier name.
 * @param session_key Session key ("" omitted).
 * @param force_tool_call v2.14.6: force this generation's tool call.
 * @param only_tool v2.14.6: when non-empty, offer only this tool; a tier not
 *        offered it gets its own tools and an UNforced generation.
 * @param phase Active phase.
 * @return JSON string {tier, session?, force_tool_call?, tools?, phase
 *         fields?}.
 * @req REQ-IDEN-001
 * @version 2.14.8
 */
std::string ResponseGenerator::build_params_json(
    const std::string& tier, const std::string& session_key,
    bool force_tool_call, const std::string& only_tool,
    const std::string& phase) {
    nlohmann::json j = nlohmann::json::object();
    if (!tier.empty()) { j["tier"] = tier; }
    // gh#144 (v2.12.0): only emitted when non-empty, so a handle that never
    // names a session sends a byte-identical params payload.
    if (!session_key.empty()) { j["session"] = session_key; }

    bool offered = true;
    if (inference_.get_tool_prompt != nullptr) {
        char* tools = nullptr;
        int rc = inference_.get_tool_prompt(
            tier.c_str(), &tools, inference_.tool_prompt_data);
        if (rc == 0 && tools != nullptr) {
            j["tools"] = only_tool.empty()
                ? std::string(tools)
                : restrict_tools(tools, only_tool, tier, offered);
            if (inference_.free_fn) { inference_.free_fn(tools); }
        }
    }
    // v2.14.6: forced only when the retry can actually conclude.
    if (force_tool_call && offered) { j["force_tool_call"] = true; }
    auto pc = phase_resolver_ ? phase_resolver_(tier, phase) : std::nullopt;
    if (pc) {
        logger->info("[phase] tier '{}' phase '{}' applied: {}", tier, phase,
                     append_phase_params(j, *pc));
    }
    return j.dump();
}

/// v2.14.6: the iteration counter is sent only in the final this-many
/// iterations of the budget (REQ-LOOP-007).
static constexpr int kReminderWindow = 3;

/**
 * @brief Append "[engine] iteration N/MAX, tool calls so far K." as a
 *        NEW user message at the end of the prompt (per-turn reminder).
 *
 * Resolves effective max_iterations from ctx.effective_max_iterations
 * (per-identity override) or falls back to loop_config_.max_iterations.
 *
 * Issue #16 (v2.1.4): the reminder is injected as a fresh user message
 * rather than appended to the first system message's content. This keeps
 * the system message stable across turns so PromptCache hits actually
 * fire — pre-2.1.4 the per-turn reminder mutated the system message,
 * driving 100% miss rate (the cache key AND prefix_tokens both varied
 * each turn). The reminder lands at the END of the message list — the
 * most-recent context the model sees before generating — and is not
 * persisted into ctx.messages. (#16)
 *
 * v2.14.6: only when it matters — the iteration counter in the final
 * kReminderWindow iterations, and the one-shot validation / anti-spiral
 * lines whenever they are set. An ordinary turn carries no note.
 *
 * @return A copy of the message list with the reminder appended as a
 *         trailing user message when there is one to send; the caller's
 *         ctx.messages is unchanged.
 * @req REQ-LOOP-007
 * @version 2.14.6
 */
std::vector<Message> ResponseGenerator::inject_engine_state_reminder(
    const std::vector<Message>& messages,
    const LoopContext& ctx) {
    int max_iter = ctx.effective_max_iterations >= 0
        ? ctx.effective_max_iterations
        : loop_config_.max_iterations;
    // v2.14.6: the counter shows only near the budget. Sent every turn, the
    // model read it as the user's request ("I see you've provided a status
    // update", test-v2141) — after a native tool response it is the only
    // plain user text left. Where the budget is close it is worth saying.
    std::string reminder;
    if (max_iter - ctx.metrics.iterations < kReminderWindow) {
        reminder = "[engine] iteration "
            + std::to_string(ctx.metrics.iterations)
            + "/" + std::to_string(max_iter)
            + ", tool calls so far: "
            + std::to_string(ctx.metrics.tool_calls) + ".";
    }

    // Demo ask #2 (v2.1.0): if the previous turn was validator-rejected,
    // surface the reason so the model knows WHY it's being asked again.
    // Engine clears pending_validation_feedback after this turn — the
    // line is one-shot.
    if (!ctx.pending_validation_feedback.empty()) {
        reminder += (reminder.empty() ? "" : "\n")
                  + std::string("[engine] previous turn rejected: ")
                  + ctx.pending_validation_feedback;
    }
    // Demo ask #5 (v2.1.0): anti-spiral primitive. ToolExecutor
    // populated this when consecutive_same_tool_calls hit
    // max_consecutive_same_tool. Same one-shot lifecycle as the
    // validation feedback above; engine clears after this turn.
    if (!ctx.pending_anti_spiral_warning.empty()) {
        reminder += (reminder.empty() ? "" : "\n")
                  + std::string("[engine] anti-spiral: ")
                  + ctx.pending_anti_spiral_warning;
    }

    auto result = messages;
    if (!reminder.empty()) {
        Message reminder_msg;
        reminder_msg.role = "user";
        reminder_msg.content = std::move(reminder);
        result.push_back(std::move(reminder_msg));
    }
    return result;
}

} // namespace entropic
