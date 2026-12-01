// SPDX-License-Identifier: Apache-2.0
/**
 * @file tool_executor.h
 * @brief Processes tool calls from model output.
 *
 * Handles approval flow, duplicate detection, circuit breaker,
 * tier allowlist enforcement, and bash_commands restriction (enforced
 * since v2.14.8, gh#257).
 * Subsystem of AgentEngine — receives shared dependencies by reference.
 *
 * @version 1.9.4
 */

#pragma once

#include <entropic/core/directives.h>
#include <entropic/core/engine_types.h>
#include <entropic/mcp/mcp_authorization.h>
#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/tool_call_history.h>
#include <entropic/types/tool_result.h>

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace entropic {

/* ToolExecutorHooks moved to engine_types.h — v2.0.2 */

/**
 * @brief Outcome of precondition checks for a single tool call.
 *
 * Binds the rejection message (if any) with the categorical
 * ToolResultKind so POST_TOOL_CALL hook consumers can branch on the
 * typed enum instead of grepping engine-authored prose. (E10,
 * 2.0.6-rc19)
 *
 * @version 2.0.6-rc19
 */
struct PreconditionCheck {
    std::optional<Message> rejection;   ///< Rejection message (nullopt if cleared)
    ToolResultKind kind = ToolResultKind::ok;  ///< Category on rejection
};

/**
 * @brief Processes tool calls from model output.
 *
 * Handles approval flow, duplicate detection, circuit breaker,
 * tier allowlist enforcement, and bash_commands restriction (enforced
 * since v2.14.8, gh#257).
 * Subsystem of AgentEngine.
 *
 * @version 1.8.5
 */
class ToolExecutor {
public:
    /**
     * @brief Construct with shared dependencies.
     * @param server_manager Server manager for tool execution.
     * @param loop_config Loop configuration.
     * @param callbacks Shared callbacks.
     * @param hooks Optional engine-level hooks.
     * @version 1.8.5
     */
    ToolExecutor(ServerManager& server_manager,
                 const LoopConfig& loop_config,
                 EngineCallbacks& callbacks,
                 ToolExecutorHooks hooks = {});

    /**
     * @brief Set permission persistence interface.
     * @param persist Permission persist callbacks (wired by facade).
     * @version 1.8.8
     */
    void set_permission_persist(const PermissionPersistInterface& persist);

    /**
     * @brief Resolve a session's MCP servers (gh#166, v2.13.0).
     *
     * Injected by the facade: only it knows which workspace a session is
     * bound to, and a workspace owns its OWN server instances because a
     * server holds one working directory. Unset (the default) means every
     * session uses the manager this executor was constructed with — the
     * pre-2.13.0 behaviour exactly.
     *
     * @param fn Resolver, or nullptr to clear.
     * @param user_data Forwarded to the resolver.
     * @version 2.13.0
     */
    void set_server_resolver(
        ServerManager* (*fn)(const std::string& session_key, void* user_data),
        void* user_data);

    /**
     * @brief Wire the per-tier allowed_tools map for dispatch-time
     *        enforcement. (gh#83, v2.5.2)
     *
     * Stores a pointer to the facade-owned map (keyed by tier name →
     * allowed tool names). The facade caches it after the executor is
     * constructed, so a pointer to the live map keeps the wiring
     * order-independent. nullptr (default) = no enforcement (the
     * pre-v2.5.2 pass-through behavior).
     *
     * @param map Pointer to the tier→allowed_tools map (facade-owned;
     *        must outlive the executor). nullptr disables enforcement.
     * @utility
     * @version 2.5.2
     */
    void set_tier_allowed_tools(
        const std::unordered_map<std::string,
                                 std::vector<std::string>>* map) {
        tier_allowed_tools_ = map;
    }

    /**
     * @brief Resolves (tier, phase) to the effective bash_commands (gh#257).
     *
     * nullopt means the identity declares no list, so bash is unrestricted.
     */
    using BashCommandsResolver =
        std::function<std::optional<std::vector<std::string>>(
            const std::string& tier, const std::string& phase)>;

    /**
     * @brief Install the bash_commands resolver (v2.14.8, gh#257).
     *
     * The facade installs one that reads the engine's tier info. Without
     * one, bash commands are not restricted.
     *
     * @param resolver Resolver (may be empty).
     * @req REQ-MCP-028
     * @version 2.14.8
     */
    void set_bash_commands_resolver(BashCommandsResolver resolver) {
        bash_commands_resolver_ = std::move(resolver);
    }

    /**
     * @brief Process a batch of tool calls.
     * @param ctx Mutable loop context.
     * @param tool_calls Tool calls from model output.
     * @return Vector of result messages to append to context.
     * @version 1.8.5
     */
    std::vector<Message> process_tool_calls(
        LoopContext& ctx,
        const std::vector<ToolCall>& tool_calls);

private:
    /**
     * @brief Sort tool calls so entropic.delegate is always last.
     * @param calls Input tool calls.
     * @return Sorted copy.
     * @version 1.8.5
     */
    static std::vector<ToolCall> sort_tool_calls(
        const std::vector<ToolCall>& calls);

    /**
     * @brief Extract directives from ServerResponse and process via hooks.
     * @param ctx Loop context (mutated by directive handlers).
     * @param raw_result ServerResponse JSON string.
     * @version 2.0.1
     */
    void extract_and_process_directives(
        LoopContext& ctx, const std::string& raw_result);

    /**
     * @brief Check duplicate tool call. Returns previous result or empty.
     * @param ctx Loop context.
     * @param call Tool call to check.
     * @return Previous result string, or empty if not duplicate.
     * @version 1.8.5
     */
    std::string check_duplicate(const LoopContext& ctx,
                                const ToolCall& call) const;

    /**
     * @brief Handle duplicate: increment counter, build feedback message.
     * @param ctx Loop context (mutated).
     * @param call The duplicate tool call.
     * @param previous_result Previous result text.
     * @return Feedback message.
     * @version 1.8.5
     */
    Message handle_duplicate(LoopContext& ctx,
                             const ToolCall& call,
                             const std::string& previous_result);

    /**
     * @brief Check tool approval (auto/allow-list/callback/deny).
     * @param call Tool call to check.
     * @return true if approved.
     * @version 1.8.5
     */
    bool check_approval(const ToolCall& call);

    /**
     * @brief Check the locked tier's allowed_tools.
     *
     * v2.14.8: bash_commands is checked by check_bash_commands; the
     * earlier brief claimed this did both, and nothing did (gh#257).
     *
     * @param ctx Loop context.
     * @param call Tool call to check.
     * @return Rejection message if blocked, nullopt if allowed.
     * @version 2.14.8
     */
    std::optional<Message> check_tier_allowed(
        const LoopContext& ctx, const ToolCall& call) const;

    /**
     * @brief Check a bash.execute call against bash_commands (gh#257).
     * @param ctx Loop context (locked tier and active phase).
     * @param call Tool call to check.
     * @return Rejection naming the tier and the command, or nullopt.
     * @req REQ-MCP-028
     * @version 2.14.8
     */
    std::optional<Message> check_bash_commands(
        const LoopContext& ctx, const ToolCall& call) const;

    /**
     * @brief MCP keys, then allowed_tools, then bash_commands (gh#257).
     * @param ctx Loop context.
     * @param call Tool call.
     * @return The first gate's rejection and kind; empty when all passed.
     * @req REQ-MCP-012
     * @version 2.14.8
     */
    PreconditionCheck check_authorization_gates(
        const LoopContext& ctx, const ToolCall& call) const;

    /**
     * @brief Execute a single tool call through ServerManager.
     * @param ctx Loop context (mutated: metrics, effective_tool_calls).
     * @param call Tool call to execute.
     * @return Pair of (result message, raw result string).
     * @version 1.8.5
     */
    std::pair<Message, std::string> execute_tool(
        LoopContext& ctx, const ToolCall& call);

    /**
     * @brief Stash a finished tool call in the history ring buffer.
     *
     * Extracted from execute_tool to keep it knots-clean (P1-11).
     *
     * @param call The tool call.
     * @param args_json Serialized args (for the params summary).
     * @param result_text Parsed result text (for status/summary).
     * @param ms Elapsed milliseconds.
     * @param iteration Loop iteration the call ran in.
     * @utility
     * @version 2.3.7
     */
    void record_tool_history(const ToolCall& call,
                             const std::string& args_json,
                             const std::string& result_text,
                             long long ms, int iteration);

    /**
     * @brief Stub earlier results of the same file read (gh#254).
     *
     * When read_file returns a path (and range) already in context, the
     * earlier results for it become "[superseded: ...]" stubs; originals
     * stay in metadata["original_content"]. Only a successful read
     * supersedes. Tags this result read_path / read_key for pruning's
     * digest.
     *
     * @param ctx Loop context.
     * @param call This call.
     * @param[in,out] msg This call's result.
     * @param kind This result's kind.
     * @utility
     * @version 2.15.0
     */
    void supersede_earlier_reads(LoopContext& ctx, const ToolCall& call,
                                 Message& msg, ToolResultKind kind) const;

    /**
     * @brief Post-execution processing for a tool call.
     *
     * Extracted from process_single_call to keep it knots-clean. Caps
     * the result, records duplicate-detection state, classifies the
     * result kind, fires the post-tool hook, updates anti-spiral
     * tracking, logs, and processes emitted directives.
     *
     * @param ctx Loop context.
     * @param call The tool call.
     * @param[in,out] msg Result message (content may be capped).
     * @param raw_result Raw server result string.
     * @param exec_ms Execution time (ms).
     * @utility
     * @version 2.3.7
     */
    void finalize_tool_call(LoopContext& ctx, const ToolCall& call,
                            Message& msg, const std::string& raw_result,
                            double exec_ms);

    /**
     * @brief Emit the per-tool-call info log line.
     * @param ctx Loop context.
     * @param call The tool call.
     * @param exec_ms Execution time (ms).
     * @param raw_result Raw server result (for size).
     * @param kind Classified result kind.
     * @utility
     * @version 2.3.7
     */
    void log_tool_call(LoopContext& ctx, const ToolCall& call,
                       double exec_ms, const std::string& raw_result,
                       ToolResultKind kind);

    /**
     * @brief Generate duplicate detection key: name + sorted args.
     * @param call Tool call.
     * @return Key string.
     * @version 1.8.5
     */
    static std::string tool_call_key(const ToolCall& call);

    /**
     * @brief Record tool call for duplicate detection (skip errors).
     * @param ctx Loop context (mutated: recent_tool_calls map in metadata).
     * @param call Tool call.
     * @param result Result string.
     * @version 1.8.5
     */
    void record_tool_call(LoopContext& ctx,
                          const ToolCall& call,
                          const std::string& result);

    /**
     * @brief Create a permission denied message.
     * @param call Tool call that was denied.
     * @param reason Denial reason.
     * @return Feedback message.
     * @version 1.8.5
     */
    static Message create_denied_message(const ToolCall& call,
                                         const std::string& reason);

    /**
     * @brief Create a tool error message.
     * @param call Tool call that failed.
     * @param error Error description.
     * @return Feedback message.
     * @version 1.8.5
     */
    static Message create_error_message(const ToolCall& call,
                                        const std::string& error);

    /**
     * @brief Fire state change callback.
     * @param ctx Loop context.
     * @utility
     * @version 1.8.5
     */
    void fire_state_callback(const LoopContext& ctx);

    /**
     * @brief Truncate to effective per-turn call limit.
     * @param calls Tool calls (mutated).
     * @param limit Effective call limit (after per-identity override applied).
     * @utility
     * @version 2.0.6-rc16
     */
    void truncate_to_limit(std::vector<ToolCall>& calls, int limit) const;

    /**
     * @brief Check preconditions (MCP keys, tier, duplicate, approval).
     * @param ctx Loop context.
     * @param call Tool call.
     * @return PreconditionCheck with rejection + typed kind.
     * @utility
     * @version 2.0.6-rc19
     */
    PreconditionCheck check_call_preconditions(
        LoopContext& ctx, const ToolCall& call);

    /**
     * @brief Terminal approval + duplicate-counter reset step.
     * @param ctx Loop context.
     * @param call Tool call.
     * @return PreconditionCheck with rejection+kind on denial.
     * @utility
     * @version 2.0.6-rc19
     */
    PreconditionCheck check_approval_pc(
        LoopContext& ctx, const ToolCall& call);

    /**
     * @brief Validate tool arguments against schema constraints.
     * @param call Tool call to validate.
     * @return Rejection message, or nullopt on pass.
     * @version 2.0.6
     */
    std::optional<Message> check_schema(const ToolCall& call);

    /**
     * @brief Check duplicate detection and global approval.
     * @param ctx Loop context.
     * @param call Tool call.
     * @return Rejection message if blocked, nullopt if clear.
     * @utility
     * @version 1.9.4
     */
    std::optional<Message> check_dup_or_approval(
        LoopContext& ctx, const ToolCall& call);

    /**
     * @brief Process a single tool call (precondition check + execute).
     *
     * Works on a COPY of @p incoming: gh#168 lets the PRE_TOOL_CALL hook
     * rewrite the call's arguments, and everything after that point must
     * observe the rewritten call.
     *
     * @param ctx Loop context.
     * @param incoming Tool call as the model emitted it.
     * @return Result messages.
     * @utility
     * @version 2.13.0
     */
    std::vector<Message> process_single_call(
        LoopContext& ctx, const ToolCall& incoming);

    /**
     * @brief Check if batch should stop.
     * @param ctx Loop context.
     * @param results Results so far.
     * @return true if stop.
     * @req REQ-MCP-012
     * @version 1.8.5
     */
    bool should_stop_batch(const LoopContext& ctx,
                           const std::vector<Message>& results) const;

    /**
     * @brief Run post-tool hooks.
     * @param ctx Loop context.
     * @utility
     * @version 1.8.5
     */
    void run_post_tool_hooks(LoopContext& ctx);

    /**
     * @brief Create circuit breaker message.
     * @return Feedback message.
     * @utility
     * @version 1.8.5
     */
    static Message create_circuit_breaker_message();

    /**
     * @brief Create duplicate notification message.
     * @param call Duplicate tool call.
     * @param previous_result Previous result.
     * @return Feedback message.
     * @utility
     * @version 1.8.5
     */
    static Message create_duplicate_message(
        const ToolCall& call,
        const std::string& previous_result);

    /**
     * @brief Serialize tool call arguments to JSON.
     * @param call Tool call.
     * @return JSON string.
     * @utility
     * @version 1.8.5
     */
    static std::string serialize_args(const ToolCall& call);

    /**
     * @brief Serialize full tool call to JSON.
     * @param call Tool call.
     * @return JSON string.
     * @utility
     * @version 1.8.5
     */
    static std::string serialize_tool_call(const ToolCall& call);

    /**
     * @brief Build enriched POST_TOOL_CALL hook context JSON.
     * @param call Tool call that was executed.
     * @param raw_result Raw server response JSON (may be empty on reject).
     * @param elapsed_ms Execution duration in milliseconds.
     * @param tier Active tier (empty → "lead" fallback).
     * @param iteration Loop iteration at dispatch time.
     * @param kind Typed outcome category (E10).
     * @return JSON string with tool_name, args, result, directives,
     *         elapsed_ms, tier, iteration, result_kind.
     * @utility
     * @version 2.0.6-rc19
     */
    static std::string build_post_tool_json(
        const ToolCall& call,
        const std::string& raw_result,
        double elapsed_ms,
        const std::string& tier,
        int iteration,
        ToolResultKind kind);

    /**
     * @brief Update anti-spiral tracking for a just-dispatched tool.
     *
     * Increments ctx.consecutive_same_tool_calls when @p tool_name
     * matches ctx.last_tool_name; resets to 1 (and updates
     * last_tool_name) otherwise. When the count reaches
     * loop_config_.max_consecutive_same_tool, populates
     * ctx.pending_anti_spiral_warning so the next turn's system
     * reminder tells the model to pivot tools or complete. The
     * warning is one-shot — engine clears post-emit (same lifecycle
     * as pending_validation_feedback).
     *
     * Demo ask #5, v2.1.0.
     *
     * @param ctx Loop context (mutates anti-spiral fields).
     * @param tool_name Name of the tool that just executed.
     * @utility
     * @version 2.1.0
     */
    void update_anti_spiral_tracking(LoopContext& ctx,
                                     const std::string& tool_name);

    /**
     * @brief Compute the effective hard-block threshold.
     *
     * Reads loop_config_.max_consecutive_same_tool_hard_block. When
     * negative (sentinel), derives as max_consecutive_same_tool + 2.
     * When non-negative, returns it verbatim — set to a very large
     * value to effectively disable the hard block while keeping the
     * soft advisory warning.
     *
     * @return Effective hard-block threshold (>=1 in practice).
     * @utility
     * @version 2.1.4
     */
    int effective_hard_block_threshold() const;

    /**
     * @brief Check whether @p tool_name should be hard-blocked by the
     *        anti-spiral primitive given the current consecutive-call
     *        counter on @p ctx.
     *
     * Distinct from update_anti_spiral_tracking (post-execute, populates
     * the soft advisory warning): this fires PRE-execute and produces a
     * typed rejected_anti_spiral result without dispatching the tool.
     * Issue #14, v2.1.4.
     *
     * @param ctx Loop context (read-only).
     * @param call Tool call about to be dispatched.
     * @return PreconditionCheck with rejection + kind=rejected_anti_spiral
     *         when blocked; default-constructed (no rejection) otherwise.
     * @utility
     * @version 2.1.4
     */
    PreconditionCheck check_anti_spiral_hard_block(
        const LoopContext& ctx, const ToolCall& call) const;

    /**
     * @brief Refuse a call whose exact arguments have already failed
     *        @c max_identical_failures times.
     *
     * The sibling above counts consecutive calls by tool NAME, so a
     * single call repeating with identical arguments registers as one
     * name and never reaches that threshold; its counter also resets per
     * delegation, since each child gets a fresh LoopContext. Duplicate
     * detection cannot see it either, because record_tool_call keeps
     * error results out of the cache on purpose (v1.8.5).
     *
     * Found by the v2.13.0 gate: a delegated child re-issued one
     * byte-identical refused read four times and the test died on its
     * 120s timeout with the iteration cap never binding.
     *
     * @param ctx Loop context (read-only).
     * @param call Tool call about to be dispatched.
     * @return PreconditionCheck with rejection + kind=rejected_anti_spiral
     *         when the repeat budget is spent; default-constructed
     *         otherwise.
     * @req REQ-MCP-016
     * @utility
     * @version 2.13.0
     */
    PreconditionCheck check_repeated_failure(
        const LoopContext& ctx, const ToolCall& call) const;

    /**
     * @brief Run both pre-dispatch spiral blocks in order.
     *
     * Grouped so check_call_preconditions states one pre-dispatch step
     * rather than two, and so a third spiral rule lands here instead of
     * growing that function past its complexity budget.
     *
     * @param ctx Loop context (read-only).
     * @param call Tool call about to be dispatched.
     * @return The first rejection of the two, or default-constructed.
     * @utility
     * @version 2.13.0
     */
    PreconditionCheck check_spiral_blocks(
        const LoopContext& ctx, const ToolCall& call) const;

    /**
     * @brief Truncate @p content in-place if it exceeds the byte cap.
     *
     * Reads loop_config_.max_tool_result_bytes; when 0, no-op. When
     * the cap is positive and content exceeds it, content is shrunk
     * to (cap - tail.size()) bytes followed by a
     * "[... truncated, N more bytes]" tail so downstream consumers
     * (the model, classification, history) see the bounded form
     * with a clear marker that bytes were lost. Applied at the
     * inbound boundary — before classification (#44) and recording.
     *
     * Demo ask #6, v2.1.0.
     *
     * @param content Tool-result text to bound (mutated in place).
     * @utility
     * @version 2.1.1-rc1
     */
    void apply_result_size_cap(std::string& content) const;

    /**
     * @brief Build PRE_TOOL_CALL hook context JSON.
     * @param call Tool call being attempted.
     * @param tier Active tier (empty → "lead" fallback).
     * @param iteration Loop iteration at dispatch time.
     * @return JSON string with tool_name, args, tier, iteration.
     * @utility
     * @version 2.0.6-rc19
     */
    static std::string build_pre_tool_json(
        const ToolCall& call,
        const std::string& tier,
        int iteration);

    /**
     * @brief Fire POST_TOOL_CALL hook (if wired) and apply any transform.
     *
     * Consolidates post-hook firing for all paths (pre-hook cancel,
     * precondition reject, executed) so no exit path drops the hook.
     *
     * If the hook writes ``*modified_json`` (per the contract in
     * ``types/hooks.h``), the engine treats that string as the new
     * ``Message::content`` for the result this tool call produced.
     * Issue #2 (v2.1.1): pre-2.1.1 the engine called free() on
     * ``*modified_json`` without applying it, silently breaking
     * redaction/enrichment hooks. Note: ``kind`` is computed BEFORE
     * the hook fires (and is passed into ``ctx_json`` so the hook can
     * react to it), so a transformed ``msg.content`` may not match
     * the kind that downstream code carries — this is intentional;
     * kind is an INPUT to the hook, not an output of the message.
     *
     * @param ctx Loop context.
     * @param call Tool call.
     * @param raw_result Raw server response (may be empty on reject paths).
     * @param elapsed_ms Duration in ms.
     * @param kind Typed outcome category.
     * @param msg The message this call produced; ``msg.content`` is
     *            replaced if the hook returns a non-null transformation.
     * @utility
     * @version 2.1.1
     */
    void fire_post_tool_hook(const LoopContext& ctx,
                             const ToolCall& call,
                             const std::string& raw_result,
                             double elapsed_ms,
                             ToolResultKind kind,
                             Message& msg);

    /**
     * @brief Fire PRE_TOOL_CALL hook; returns true if cancelled.
     *
     * gh#168 (v2.13.0): when the hook returns 0 AND writes
     * ``*modified_json``, the modification is APPLIED to @p call before
     * dispatch. Pre-2.13.0 this path did ``free(mod); return rc != 0;``
     * — the channel ``entropic.h`` advertises in its allocation
     * contract was discarded for every tool on every call.
     *
     * @param ctx Loop context (read-only).
     * @param[in,out] call Tool call; its ARGUMENTS may be rewritten by
     *                the hook. Untouched when the hook cancels, writes
     *                nothing, or hands back a payload the guard refuses.
     * @return true if hook returned non-zero (cancel).
     * @utility
     * @version 2.13.0
     */
    bool fire_pre_tool_hook(const LoopContext& ctx, ToolCall& call);

    /**
     * @brief Apply a PRE_TOOL_CALL hook's ``*modified_json`` to a call.
     *
     * gh#168 (v2.13.0). The payload is the same object shape the hook
     * received in its ``context_json``; only ``args`` is read, and only
     * ``args`` may change:
     *
     * - ``args`` MUST be present and MUST be a JSON object. It replaces
     *   both ``ToolCall::arguments_json`` and ``ToolCall::arguments``,
     *   so everything computed downstream — schema validation, the
     *   duplicate-detection key, permission patterns, the POST hook's
     *   context — sees one consistent call.
     * - ``tool_name``, if present, MUST equal the call's own name. A
     *   hook may enrich a call; it may NOT re-route it to a different
     *   tool, which would let a plugin bypass per-tier allowed_tools.
     * - The payload crosses a plugin ``.so``, so it is run through
     *   mcp::sanitize_utf8 BEFORE parsing (gh#113/#114/#132 class);
     *   nlohmann rejects an ill-formed byte inside a string, so
     *   sanitizing after the parse would refuse a merely-dirty payload.
     *
     * REFUSAL IS LOUD AND TOTAL: any violation logs at ERROR with the
     * reason and the verbatim payload, and the call is then dispatched
     * with the model's ORIGINAL arguments. Cancellation keeps exactly
     * one channel (a non-zero return), so a buggy host hook can never
     * turn itself into an agent-visible tool denial, and a partly-valid
     * payload is never half-applied.
     *
     * @param[in,out] call Tool call whose arguments are rewritten.
     * @param modified The hook's NUL-terminated payload (non-null).
     * @return true when the rewrite was applied, false when refused.
     * @utility
     * @version 2.13.0
     */
    static bool apply_pre_tool_modification(ToolCall& call,
                                            const char* modified);

    /**
     * @brief Fire tool complete callback.
     * @param call Tool call.
     * @param result Result text.
     * @param ms Duration in milliseconds.
     * @utility
     * @version 1.8.5
     */
    void fire_tool_complete_callback(const ToolCall& call,
                                     const std::string& result,
                                     long long ms);

    ServerManager& server_manager_;       ///< Default server manager
    /// @brief gh#166: resolves the session's workspace servers (nullable).
    ServerManager* (*server_resolver_)(const std::string&, void*) = nullptr;
    void* server_resolver_data_ = nullptr;   ///< gh#166: resolver user data

    /**
     * @brief The servers a session's tool call must run against (gh#166).
     * @param session_key Session the call belongs to.
     * @return The bound workspace's manager, else the constructed one.
     * @version 2.13.0
     */
    ServerManager& servers_for(const std::string& session_key) const;

    const LoopConfig& loop_config_;       ///< Loop configuration
    EngineCallbacks& callbacks_;          ///< Shared callbacks
    ToolExecutorHooks hooks_;             ///< Engine hooks
    PermissionPersistInterface permission_persist_; ///< Permission persistence (v1.8.8)
    /// @brief Per-tier allowed_tools for dispatch-time enforcement
    /// (gh#83, v2.5.2). Pointer to the facade-owned map; nullptr =
    /// enforcement disabled (pre-v2.5.2 pass-through).
    const std::unordered_map<std::string, std::vector<std::string>>*
        tier_allowed_tools_ = nullptr;
    BashCommandsResolver bash_commands_resolver_;  ///< gh#257
    HookInterface hook_iface_;            ///< Hook dispatch (v1.9.1)
    ToolCallHistory history_{100};        ///< Recent tool calls (P1-11, 2.0.6-rc16)
    std::atomic<size_t> history_seq_{0};  ///< Monotonic sequence for records

public:
    /**
     * @brief Access the tool-call history ring buffer.
     * @return Const reference to history (read-only for validator
     *         retry enrichment and diagnostic tools).
     * @utility
     * @version 2.0.6-rc16
     */
    const ToolCallHistory& tool_history() const { return history_; }

    /**
     * @brief Set the hook dispatch interface.
     * @param hooks Hook dispatch interface.
     * @utility
     * @version 1.9.1
     */
    void set_hooks(const HookInterface& hooks) { hook_iface_ = hooks; }

    /**
     * @brief Set the MCP authorization manager.
     * @param auth_mgr Authorization manager (must outlive ToolExecutor).
     * @utility
     * @version 1.9.4
     */
    void set_authorization_manager(MCPAuthorizationManager* auth_mgr) {
        auth_mgr_ = auth_mgr;
    }

private:
    MCPAuthorizationManager* auth_mgr_ = nullptr; ///< MCP key authorization (v1.9.4)

    /**
     * @brief Check MCP authorization for a tool call.
     * @param ctx Loop context (provides current identity).
     * @param call Tool call to check.
     * @return Error message if denied, nullopt if authorized.
     * @utility
     * @version 1.9.4
     */
    std::optional<Message> check_mcp_authorization(
        const LoopContext& ctx,
        const ToolCall& call) const;
};

} // namespace entropic
