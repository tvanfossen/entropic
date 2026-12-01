// SPDX-License-Identifier: Apache-2.0
/**
 * @file engine_types.h
 * @brief Types for the agentic loop engine.
 *
 * LoopConfig, LoopContext, LoopMetrics, EngineCallbacks, GenerationEvents,
 * InterruptContext, InterruptMode, ToolApproval. Used across engine
 * subsystems (AgentEngine, ResponseGenerator, ContextManager).
 *
 * @version 1.8.4
 */

#pragma once

#include <entropic/core/directives.h>
#include <entropic/types/config.h>
#include <entropic/types/enums.h>
#include <entropic/types/message.h>
#include <entropic/types/tool_call.h>

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace entropic {

/**
 * @brief C++ enum class for agent execution states.
 *
 * Maps 1:1 to C entropic_agent_state_t for cross-boundary use.
 *
 * @version 1.8.0
 */
enum class AgentState : int {
    IDLE          = ENTROPIC_AGENT_STATE_IDLE,
    PLANNING      = ENTROPIC_AGENT_STATE_PLANNING,
    EXECUTING     = ENTROPIC_AGENT_STATE_EXECUTING,
    WAITING_TOOL  = ENTROPIC_AGENT_STATE_WAITING_TOOL,
    VERIFYING     = ENTROPIC_AGENT_STATE_VERIFYING,
    DELEGATING    = ENTROPIC_AGENT_STATE_DELEGATING,
    COMPLETE      = ENTROPIC_AGENT_STATE_COMPLETE,
    ERROR         = ENTROPIC_AGENT_STATE_ERROR,
    INTERRUPTED   = ENTROPIC_AGENT_STATE_INTERRUPTED,
    PAUSED        = ENTROPIC_AGENT_STATE_PAUSED,
};

/**
 * @brief How to handle generation interrupt.
 * @version 1.8.4
 */
enum class InterruptMode {
    CANCEL,  ///< Discard partial response, stop
    PAUSE,   ///< Keep partial response, await input
    INJECT,  ///< Keep partial, inject context, continue
};

/**
 * @brief Tool approval responses from user.
 * @version 1.8.4
 */
enum class ToolApproval {
    DENY,         ///< Deny this once
    ALLOW,        ///< Allow this once
    ALWAYS_DENY,  ///< Deny and save to config
    ALWAYS_ALLOW, ///< Allow and save to config
};

/**
 * @brief Thinking-budget gating mode. (gh#80, v2.5.0)
 *
 * Charges generation effort that does NOT produce a tool call against
 * a budget; a tool call resets the counter. On exhaustion the engine
 * nudges the model to complete, then hard-cuts with a failure note
 * visible in history. Opt-in: `off` is the default and preserves
 * pre-v2.5.0 behavior exactly.
 *
 * @version 2.5.0
 */
enum class BudgetMode {
    off,         ///< Disabled (default) — no thinking-budget gating
    tokens,      ///< Gate on generated tokens since the last tool call
    wall_clock,  ///< Gate on wall-clock seconds since the last tool call
};

/**
 * @brief Configuration for the agentic loop.
 * @version 1.8.4
 */
struct LoopConfig {
    int max_iterations = 15;            ///< Max loop iterations before forced stop
    int max_consecutive_errors = 3;     ///< Errors before ERROR state
    int max_tool_calls_per_turn = 10;   ///< Tool calls per iteration (v1.8.5)
    int idle_timeout_seconds = 300;     ///< Idle timeout (reserved)
    int context_length = 16384;         ///< Context budget for compaction (v2.0.4)
    bool require_plan_for_complex = true; ///< Planning gate (reserved)
    bool stream_output = true;          ///< Stream vs batch generation
    /// @brief gh#110 (v2.9.6): mirrors `inference.speculative.enabled`
    /// from config, plumbed through since core.so has zero dependency
    /// on config.so (design rule 2). Used only by
    /// `ResponseGenerator::dispatch_batch_generate` to pick the
    /// dispatching (speculative-capable) batch entry point over the
    /// cancel-aware one when `stream_output` is false — the
    /// cancel-aware `generate_cancellable` bypasses speculative/MTP
    /// routing entirely (see orchestrator.cpp `generate(...cancel...)`
    /// doc comment).
    bool speculative_enabled = false;
    /// @brief gh#160 (v2.13.0): mirrors `delegation.isolation == sandbox`.
    ///
    /// Plumbed like `speculative_enabled` above — core.so has no
    /// dependency on config.so. OFF (the default and every shipped
    /// release's real behaviour) means no sandbox is created at all, so
    /// the snapshot cost gh#160 reported disappears with it.
    bool delegation_isolation = false;
    bool auto_approve_tools = false;    ///< Skip tool approval (v1.8.5)
    /// @brief Anti-spiral SOFT threshold: after N consecutive calls of
    /// the SAME tool (regardless of arg similarity, since exact-arg
    /// duplicates are already handled by recent_tool_calls), the
    /// engine populates pending_anti_spiral_warning so the next turn's
    /// system reminder tells the model to pivot tools or complete.
    /// Advisory only — the engine does NOT block the call.
    /// (Demo ask #5, v2.1.0)
    int max_consecutive_same_tool = 5;
    /// @brief Anti-spiral HARD threshold: when consecutive same-tool
    /// calls exceed this, the engine blocks the call BEFORE dispatch
    /// and returns a rejected_anti_spiral typed result. Negative
    /// (default sentinel -1) means derive at config-load time as
    /// (max_consecutive_same_tool + 2). Set to a large value to
    /// effectively disable the hard block while keeping the soft
    /// advisory warning. (#14, v2.1.4)
    int max_consecutive_same_tool_hard_block = -1;
    /// @brief How many times one EXACT call (tool + sorted arguments) may
    /// fail before the engine refuses it pre-dispatch.
    ///
    /// Distinct from the two thresholds above, which count consecutive
    /// calls by tool NAME and so cannot see a single call repeating with
    /// identical arguments — and which reset per delegation, since each
    /// child gets a fresh LoopContext.
    ///
    /// 3 tolerates the retry that v1.8.5 deliberately allows (a genuinely
    /// transient failure gets a second attempt) and refuses the third. A
    /// third identical attempt against an identical error is not a retry,
    /// it is a spiral: nothing about the call or the world has changed.
    /// (v2.13.0, from the gate's test-e7-delegation timeout)
    int max_identical_failures = 3;
    /// @brief gh#64: cap on N consecutive failed delegations targeting
    /// the same tier. When the lead re-delegates to a target that has
    /// just failed `max_consecutive_failed_delegations` times in a row,
    /// the engine blocks the call BEFORE dispatching the child loop and
    /// pushes a `[DELEGATION REJECTED] ... stop retrying` message to
    /// the lead's context so it pivots or completes. Defaults to 2 —
    /// any failure deserves a retry; chronic failures don't. Reset
    /// counter on (a) successful delegation, (b) delegation to a
    /// different target, or (c) any non-delegation tool call.
    int max_consecutive_failed_delegations = 2;
    /// @brief Maximum byte length for a single tool's result content
    /// before the engine truncates with a "[... truncated, N more
    /// bytes]" tail. Single global cap; per-tool overrides not yet
    /// supported. 0 disables truncation. Default 16 KB — large enough
    /// for typical filesystem.read_file / git.diff returns, small
    /// enough that runaway tool output cannot exhaust the context
    /// budget alone. (Demo ask #6, v2.1.0)
    int max_tool_result_bytes = 16384;
    /// @brief Capacity of the mid-generation user-message queue
    /// surfaced by `entropic_queue_user_message`. When the queue is
    /// at this depth, additional enqueues return
    /// `ENTROPIC_ERROR_QUEUE_FULL`. (gh#40, v2.1.10)
    int message_queue_capacity = 8;

    /// @brief Thinking-budget gating mode (gh#80, v2.5.0). Default
    /// `off` — opt-in, no behavior change for existing consumers.
    /// When `tokens` or `wall_clock`, generation that does not emit a
    /// tool call is charged against `budget_limit`; a tool call resets
    /// the counter. Applies to all tiers uniformly.
    /// @version 2.5.0
    BudgetMode budget_mode = BudgetMode::off;

    /// @brief Budget ceiling for the active `budget_mode`: generated
    /// tokens (mode `tokens`) or wall-clock seconds (mode `wall_clock`)
    /// of tool-call-free generation before the engine first nudges the
    /// model to complete, then hard-cuts. Ignored when `budget_mode`
    /// is `off`. Must be > 0 to engage. (gh#80, v2.5.0)
    /// @version 2.5.0
    int budget_limit = 0;
};

/**
 * @brief Metrics collected during loop execution.
 * @version 1.8.4
 */
struct LoopMetrics {
    int iterations = 0;     ///< Total iterations completed
    int tool_calls = 0;     ///< Total tool calls executed
    int tokens_used = 0;    ///< Total tokens consumed
    int errors = 0;         ///< Total errors encountered
    double start_time = 0.0; ///< Loop start (seconds since epoch)
    double end_time = 0.0;  ///< Loop end (seconds since epoch)

    /**
     * @brief Get loop duration in milliseconds.
     * @return Duration in ms.
     * @version 1.8.4
     */
    int duration_ms() const;
};

/**
 * @brief Pending single delegation (stored by dir_delegate handler).
 *
 * gh#32 (v2.1.6): `resume_from_delegation_id` opts into resume mode.
 * When non-empty, the engine loads the prior delegation's child
 * conversation from storage and seeds the new child_ctx with it
 * before running the supplied task.
 *
 * @version 2.1.6
 */
struct PendingDelegation {
    std::string target;                    ///< Target tier name
    std::string task;                      ///< Task description
    int max_turns = -1;                    ///< Max turns for child (-1 = default)
    std::string resume_from_delegation_id; ///< gh#32 (v2.1.6): empty = cold start
    /// @brief gh#162 (v2.13.0): file references the lead already earned,
    /// seeded into the child's opening message as references (not excerpts).
    std::vector<ContextRef> context;
    /// @brief gh#162 (v2.13.0): resume the latest delegation to `target`.
    /// The engine resolves the storage id at admission.
    bool resume_by_target = false;
};

/**
 * @brief Pending multi-stage pipeline (stored by dir_pipeline handler).
 * @version 1.8.6
 */
struct PendingPipeline {
    std::vector<std::string> stages; ///< Tier names in order
    std::string task;                ///< Task description
    std::vector<ContextRef> context; ///< gh#162 (v2.13.0): seeded file references
};

/**
 * @brief Resolved tier information for building child delegation contexts.
 *
 * v2.13.0 removed a `tools` member carrying tool JSON definitions. The
 * facade never populated it and nothing in `src/` or `include/` ever read
 * what it fed (`LoopContext::all_tools`). A child's tool menu comes from
 * tier config — `get_tool_prompt(tier)` → `resolve_allowed_tools(h, tier)`
 * — and its dispatch gate from `allowed_tools` below, which IS live: it
 * feeds `AgentEngine::tri_get_tier_param`, `get_tier_allowed_tools` and
 * gh#160's `isolation_unsafe_tools` readOnlyHint refusal.
 *
 * @version 2.14.8
 */
struct ChildContextInfo {
    std::string system_prompt;              ///< Built for target tier
    std::vector<std::string> allowed_tools; ///< Allowed tool names (gh#121)
    bool explicit_completion = false;       ///< Requires entropic.complete?
    std::string completion_instructions;    ///< Instructions for explicit completion
    bool valid = false;                     ///< False if tier not found
    int max_iterations_override = -1;              ///< Per-tier max_iterations (-1 = global, P3-18)
    int max_tool_calls_per_turn_override = -1;     ///< Per-tier tool cap (-1 = global, P3-18)
    int max_consecutive_empty_turns_override = -1; ///< Per-tier empty-turn allowance (-1 = global default, gh#123)
    /// @brief The identity's named phases (v2.14.8, gh#255). Empty when it
    ///        declares none; phase_change then accepts only "default".
    std::unordered_map<std::string, PhaseConfig> phases;
    /// @brief The identity's bash_commands (v2.14.8, gh#257). nullopt =
    ///        unrestricted; an empty list = no commands.
    std::optional<std::vector<std::string>> bash_commands;
};

/**
 * @brief One workspace's assembled system prompts (gh#179, v2.14.0).
 *
 * Built by the facade from the handle's constitution, the WORKSPACE's
 * app_context and each tier's identity — the same assembly the handle-wide
 * prompts get, with one source swapped. A session bound to the workspace
 * is seeded with these instead of the handle's.
 *
 * @version 2.14.0
 */
struct WorkspacePrompts {
    std::string default_prompt;                                ///< Untiered first turn
    std::unordered_map<std::string, std::string> tier_prompts; ///< Tier → system prompt
};

/**
 * @brief Tier resolution callbacks for delegation and auto-chain.
 *
 * Injected by the facade. Allows core.so to resolve tier identity
 * information without depending on prompts.so or inference.so.
 *
 * @version 1.8.6
 */
struct TierResolutionInterface {
    /// @brief Build context info for a child delegation to the given tier.
    ChildContextInfo (*resolve_tier)(
        const std::string& tier_name, void* user_data) = nullptr;

    /// @brief Get a string parameter from tier identity frontmatter.
    /// @return Parameter value, or empty string if not found.
    std::string (*get_tier_param)(
        const std::string& tier_name,
        const std::string& param_name,
        void* user_data) = nullptr;

    /// @brief Get valid handoff targets from a tier.
    std::vector<std::string> (*get_handoff_targets)(
        const std::string& tier_name, void* user_data) = nullptr;

    /// @brief Check if a tier exists in the configuration.
    bool (*tier_exists)(
        const std::string& tier_name, void* user_data) = nullptr;

    void* user_data = nullptr; ///< Opaque pointer (facade context)
};

/**
 * @brief Where a session's tools live, and what it can reach (gh#160).
 *
 * Injected by the facade, like `TierResolutionInterface` (decision #23):
 * core.so cannot see the `ServerManager` — it lives on the facade handle —
 * yet the sandbox root has to BE the root the tools actually resolve
 * against, or the snapshot diffs a tree nobody wrote to. That mismatch is
 * gh#160: the engine snapshotted its own `repo_dir`, the filesystem/bash/
 * git servers used `mcp.working_dir`, and the resulting patch was 0 bytes.
 *
 * This is deliberately ONE seam. gh#166 re-points `resolve_root` at the
 * session's named workspace without any other part of the delegation
 * wiring changing.
 *
 * @version 2.13.0
 */
struct SessionRootInterface {
    /// @brief Root directory this session's MCP tools resolve against.
    /// @param session_key Caller-scoped session key ("" = default session).
    /// @param user_data Opaque pointer (facade handle).
    /// @return Absolute root, or empty when none is configured.
    std::filesystem::path (*resolve_root)(
        const std::string& session_key, void* user_data) = nullptr;

    /// @brief Child-visible EXTERNAL tools that are not declared read-only.
    ///
    /// An external (stdio/SSE) MCP server is a separate process with its
    /// own cwd; nothing the engine does can move it into a sandbox. If the
    /// child can call one that may write, the isolation guarantee is false,
    /// so the delegation is refused rather than silently downgraded.
    ///
    /// @param session_key Session the delegation runs under.
    /// @param allowed_tools Child's tool allow-list (empty = everything).
    /// @param user_data Opaque pointer (facade handle).
    /// @return Fully-qualified names of tools lacking `readOnlyHint: true`.
    std::vector<std::string> (*unsafe_external_tools)(
        const std::string& session_key,
        const std::vector<std::string>& allowed_tools,
        void* user_data) = nullptr;

    void* user_data = nullptr; ///< Opaque pointer (facade context)
};

/**
 * @brief Mutable state carried through the agentic loop.
 *
 * All mutable loop state lives here. The engine itself is stateless
 * between run() calls (except context_anchors which persist).
 *
 * @version 2.0.6-rc16
 */
struct LoopContext {
    std::vector<Message> messages;                         ///< Conversation history
    std::vector<ToolCall> pending_tool_calls;              ///< Pending tool calls (v1.8.5)
    AgentState state = AgentState::IDLE;                   ///< Current state
    LoopMetrics metrics;                                   ///< Timing and counts
    int consecutive_errors = 0;                            ///< Error streak counter
    int consecutive_duplicate_attempts = 0;                ///< Stuck-model detector
    int effective_tool_calls = 0;                          ///< Non-blocked calls this iteration
    bool has_pending_tool_results = false;                 ///< Tool results awaiting presentation
    std::string locked_tier;                               ///< Tier locked for this loop ("" = none)
    std::string task_id;                                   ///< External task ID (MCP integration)
    /// @brief Caller-scoped session this turn belongs to (gh#144, v2.12.0).
    /// Distinct from conversation_id below, which is a STORAGE FK minted
    /// fresh on every run() and is neither caller-supplied nor stable. This
    /// is opaque, caller-supplied and stable — the backend maps it to a KV
    /// sequence.
    std::string session_key;
    /// @brief Directory this loop's tools are currently pointed at (gh#160).
    ///
    /// Empty for a loop running against the session's own root. Set by
    /// `DelegationManager` on a child context when that child runs inside a
    /// sandbox, so a NESTED delegation restores its parent's sandbox rather
    /// than the project root when it finishes. Pre-gh#160 the restore target
    /// was always the repo root, which handed the outer delegation's
    /// remaining turns straight back to the user's working tree.
    std::string active_root;
    std::string conversation_id;                             ///< Conversation ID for storage (v1.8.8)
    std::string source = "human";                          ///< Message source
    std::string base_system;                               ///< Base system prompt (pre-tier formatting)
    std::unordered_map<std::string, std::string> metadata; ///< Runtime metadata
    int delegation_depth = 0;                              ///< 0 = root, 1+ = child
    /// @brief gh#177 (v2.14.8): the key a loop's OWN state lives under
    ///        (todo list, context anchors). "" at the root, which means
    ///        session_key; a delegated child gets its own, under the
    ///        session's, while still sharing session_key (gh#158).
    std::string state_scope;
    std::vector<std::string> delegation_ancestor_tiers;    ///< Tier stack from root to this loop (P1-9, 2.0.6-rc16)
    std::string parent_conversation_id;                    ///< Parent conv ID (delegation)
    std::vector<std::string> child_conversation_ids;       ///< Spawned child IDs
    std::string active_phase = "default";                  ///< Active inference phase
    std::unordered_map<std::string, std::string> recent_tool_calls; ///< Duplicate detection cache (v1.8.5)
    /// @brief How often each exact call (tool + sorted args) has FAILED.
    ///
    /// v2.13.0: `record_tool_call` deliberately keeps error results out of
    /// `recent_tool_calls` so a transient failure does not poison the call
    /// for the rest of the turn (v1.8.5). Correct for one retry, but it
    /// left the retry count unbounded — a delegated child re-issued one
    /// byte-identical refused read four times and died on its timeout.
    /// Counted separately so the transient retry survives and only the
    /// repeat is bounded.
    std::unordered_map<std::string, int> failed_tool_calls;
    std::optional<PendingDelegation> pending_delegation;  ///< Stored by dir_delegate (v1.8.6)
    std::optional<PendingPipeline> pending_pipeline;      ///< Stored by dir_pipeline (v1.8.6)
    int effective_max_iterations = -1;           ///< Per-identity override (-1 = LoopConfig, P3-18)
    int effective_max_tool_calls_per_turn = -1;  ///< Per-identity override (-1 = LoopConfig, P3-18)
    /// @brief gh#185 (v2.14.8): the tier whose identity overrides are in
    ///        force; re-applied when locked_tier differs.
    std::string overrides_tier;
    /// @brief gh#185: effective_max_iterations before any tier override;
    ///        a tier that sets none reverts to it.
    int baseline_max_iterations = -1;
    /// @brief gh#185: effective_max_tool_calls_per_turn's baseline.
    int baseline_max_tool_calls_per_turn = -1;
    /// @brief gh#182 (v2.13.0): the `max_turns` the MODEL asked for when it
    /// issued this child's `entropic.delegate` call. -1 (or any value < 1)
    /// means the argument was omitted, which leaves the bound exactly where
    /// it was before this field existed.
    ///
    /// Deliberately NOT folded into `effective_max_iterations`: that field
    /// is the OPERATOR's setting (identity frontmatter, else LoopConfig),
    /// and the two are resolved together by `resolve_max_iterations`, which
    /// takes the STRICTER. Keeping them apart is what makes "a model may
    /// lower a bound, never raise one" a property of the resolver rather
    /// than of the order in which two writers happened to run.
    /// @version 2.13.0
    int delegated_max_turns = -1;
    /// @brief One-shot reminder text consumed by the next per-turn
    /// system prompt assembly. Engine populates after a rejected
    /// validation; ResponseGenerator emits as a "[engine] previous
    /// turn rejected: …" line and the engine clears it post-emit.
    /// (Demo ask #2, v2.1.0)
    std::string pending_validation_feedback;

    /// @brief One-shot anti-spiral reminder for the next per-turn
    /// system prompt. Populated by ToolExecutor when
    /// consecutive_same_tool_calls reaches LoopConfig
    /// .max_consecutive_same_tool; ResponseGenerator emits as a
    /// "[engine] anti-spiral: <tool> called N times consecutively;
    /// pivot or complete next turn." line; engine clears post-emit.
    /// (Demo ask #5, v2.1.0)
    std::string pending_anti_spiral_warning;

    /// @brief Name of the most recently dispatched tool. Used to
    /// detect runs of the same tool for the anti-spiral primitive.
    /// Reset to "" when a different tool runs.
    /// (Demo ask #5, v2.1.0)
    std::string last_tool_name;

    /// @brief Count of CONSECUTIVE successful calls to the same tool
    /// (last_tool_name). Reset to 0 when a different tool runs.
    /// Compared against LoopConfig::max_consecutive_same_tool.
    /// (Demo ask #5, v2.1.0)
    int consecutive_same_tool_calls = 0;

    /// @brief gh#80 (v2.5.0): tokens generated since the last tool call
    /// (mode `tokens`). Reset to 0 whenever a tool call is dispatched.
    /// @version 2.5.0
    int budget_tokens_since_tool = 0;

    /// @brief gh#80 (v2.5.0): wall-clock epoch-seconds marking the start
    /// of the current tool-call-free window (mode `wall_clock`). 0.0
    /// means "no open window" — set on the first tool-call-free
    /// generation, reset to 0.0 on any tool call.
    /// @version 2.5.0
    double budget_window_start_s = 0.0;

    /// @brief gh#80 (v2.5.0): true once the engine has emitted the
    /// "emit completion now" nudge for the current budget window. The
    /// next exhaustion without a tool call escalates to a hard cut.
    /// Reset to false on any tool call.
    /// @version 2.5.0
    bool budget_completion_nudged = false;

    /// @brief gh#64: target tier of the most recent FAILED delegation
    /// (DelegationResult.success == false). Empty when last delegation
    /// succeeded, no delegation has run, or a non-delegation tool ran.
    std::string last_failed_delegation_target;

    /// @brief gh#64: count of consecutive failed delegations against
    /// last_failed_delegation_target. Reset on success or target
    /// switch (intentionally NOT reset on a non-delegation tool call —
    /// if a lead reads files between two attempts at the same failing
    /// target, we still want to enforce the cap). Compared against
    /// LoopConfig::max_consecutive_failed_delegations.
    int consecutive_failed_delegations = 0;

    /// @brief gh#187 (v2.14.7): failures per (target, task) pair in this
    /// loop, keyed "target\ntask". Unlike the gh#64 counter, another
    /// target's failure does not reset it, so a lead that alternates
    /// between delegations still cannot re-run one that keeps failing. A
    /// success clears its pair.
    std::unordered_map<std::string, int> delegation_pair_failures;

    /// @brief gh#187: the latest failure summary per pair (same key), named
    /// in the rejection so the lead can act on it.
    std::unordered_map<std::string, std::string> delegation_pair_reasons;
};

/**
 * @brief Callback function pointer types for engine events.
 *
 * All callbacks are optional (nullptr = no-op). The engine checks
 * for nullptr before invoking. user_data pointers are passed through
 * unchanged — the engine never dereferences them.
 *
 * @version 1.8.4
 */
struct EngineCallbacks {
    void (*on_state_change)(int state, void* ud) = nullptr;            ///< AgentState as int
    void (*on_stream_chunk)(const char* chunk, size_t len,
                            void* ud) = nullptr;                       ///< Per-token streaming
    void (*on_tier_selected)(const char* tier, void* ud) = nullptr;    ///< Tier routing result
    void (*on_routing_complete)(const char* json, void* ud) = nullptr; ///< Full routing JSON
    void (*on_tool_call)(const char* json, void* ud) = nullptr;        ///< Tool call request
    void (*on_tool_start)(const char* json, void* ud) = nullptr;       ///< Tool execution start
    void (*on_tool_complete)(const char* json, const char* result,
                             double ms, void* ud) = nullptr;           ///< Tool execution done
    void (*on_presenter_notify)(const char* key, const char* json,
                                void* ud) = nullptr;                   ///< UI notification
    void (*on_compaction)(const char* json, void* ud) = nullptr;       ///< Compaction result
    void (*on_pause_prompt)(const char* partial, char** injection,
                            void* ud) = nullptr;                       ///< Pause: get injection
    void (*on_tool_record)(const char* tier, const char* json,
                           const char* result, const char* error,
                           double ms, void* ud) = nullptr;             ///< Tool audit record
    void (*on_delegation_start)(const char* child_id, const char* tier,
                                const char* task, void* ud) = nullptr; ///< Delegation spawned
    void (*on_delegation_complete)(const char* child_id, const char* tier,
                                   const char* summary, int success,
                                   void* ud) = nullptr;                ///< Delegation returned
    const char* (*error_sanitizer)(const char* raw, void* ud) = nullptr; ///< Sanitize errors
    void* user_data = nullptr; ///< Opaque pointer passed to all callbacks
};

/**
 * @brief Tool execution callback type.
 *
 * Called by the engine when tool calls are parsed from model output.
 * The facade wires this to ToolExecutor::process_tool_calls().
 *
 * @param ctx Mutable loop context.
 * @param tool_calls Tool calls to process.
 * @param user_data Opaque pointer (ToolExecutor instance).
 * @return Result messages to append to context.
 * @version 1.8.5
 */
using ToolExecutionFn = std::vector<Message> (*)(
    LoopContext& ctx,
    const std::vector<ToolCall>& tool_calls,
    void* user_data);

/**
 * @brief Tool execution interface for the engine.
 *
 * Injected by the facade. Allows core.so to process tool calls
 * without depending on mcp.so.
 *
 * @version 1.8.5
 */
struct ToolExecutionInterface {
    ToolExecutionFn process_tool_calls = nullptr; ///< Dispatches tool calls
    void* user_data = nullptr;                     ///< Opaque pointer (ToolExecutor*)

    /**
     * @brief Optional: return a compact JSON summary of recent tool
     *        calls (for validator retry enrichment / diagnostics).
     *
     * Caller owns the returned C string (free via ToolExecutionFree).
     * Nullptr means the executor has no history surface.
     * (P1-11, 2.0.6-rc16)
     */
    char* (*history_json)(size_t count, void* user_data) = nullptr;

    /// @brief Free function for strings returned by history_json.
    void (*free_fn)(char*) = nullptr;
};

/**
 * @brief Engine-level hooks called during tool processing.
 *
 * Bridges ToolExecutor (mcp.so) to DirectiveProcessor (core.so).
 * Defined in engine_types.h because it only uses core types.
 *
 * @version 2.0.2
 */
struct ToolExecutorHooks {
    /// @brief Called after each tool execution.
    /// @version 1.8.5
    void (*after_tool)(LoopContext& ctx, void* user_data) = nullptr;

    /// @brief Process directives from tool results.
    /// @version 1.8.5
    DirectiveResult (*process_directives)(
        LoopContext& ctx,
        const std::vector<const Directive*>& directives,
        void* user_data) = nullptr;

    void* user_data = nullptr; ///< Opaque pointer for hooks
};

/**
 * @brief Storage interface for conversation persistence.
 *
 * Injected by the facade. Allows core.so to persist conversations,
 * delegation records, and compaction snapshots without depending
 * on storage.so. All callbacks are optional (nullptr = no-op).
 *
 * @version 1.8.8
 */
struct StorageInterface {
    /// @brief Create a root conversation row.
    ///
    /// Called once at `AgentEngine::run()` init when storage is wired
    /// so the engine's `LoopContext::conversation_id` is populated for
    /// the rest of the session. Pre-v2.1.12 (gh#48): no callback
    /// existed, root conversation_id stayed empty, every delegation's
    /// foreign-key insert into `delegations(parent_conversation_id)`
    /// failed silently against the empty parent string.
    ///
    /// @param title Display title (e.g., session description).
    /// @param[out] conversation_id Newly created conversation ID.
    /// @param user_data Opaque pointer.
    /// @return true on success and `conversation_id` populated.
    /// @version 2.1.12
    bool (*create_conversation)(
        const char* title,
        std::string& conversation_id,
        void* user_data) = nullptr;

    /// @brief Save a compaction snapshot (full history before compaction).
    /// @param conversation_id Conversation to snapshot.
    /// @param messages_json JSON array of all messages.
    /// @param user_data Opaque pointer.
    /// @return true on success.
    bool (*save_snapshot)(
        const char* conversation_id,
        const char* messages_json,
        void* user_data) = nullptr;

    /// @brief Create a delegation record with child conversation.
    /// @param parent_id Parent conversation ID.
    /// @param delegating_tier Source tier.
    /// @param target_tier Target tier.
    /// @param task Task description.
    /// @param max_turns Turn limit (0 = unlimited).
    /// @param[out] delegation_id Created delegation ID.
    /// @param[out] child_conversation_id Created child conversation ID.
    /// @param user_data Opaque pointer.
    /// @return true on success.
    bool (*create_delegation)(
        const char* parent_id,
        const char* delegating_tier,
        const char* target_tier,
        const char* task,
        int max_turns,
        std::string& delegation_id,
        std::string& child_conversation_id,
        void* user_data) = nullptr;

    /// @brief Complete a delegation record.
    /// @param delegation_id Delegation ID.
    /// @param status "completed" or "failed".
    /// @param summary Result summary (may be nullptr).
    /// @param user_data Opaque pointer.
    /// @return true on success.
    bool (*complete_delegation)(
        const char* delegation_id,
        const char* status,
        const char* summary,
        void* user_data) = nullptr;

    /// @brief Save messages to a conversation.
    /// @param conversation_id Conversation ID.
    /// @param messages_json JSON array of message objects.
    /// @param user_data Opaque pointer.
    /// @return true on success.
    bool (*save_conversation)(
        const char* conversation_id,
        const char* messages_json,
        void* user_data) = nullptr;

    /// @brief Load a delegation's full child conversation (gh#32, v2.1.6).
    ///
    /// Resolves the delegation by id, then loads the child conversation
    /// it spawned. Returns a JSON object whose top-level fields include
    /// `target_tier`, `messages` (array), and `delegation_id`. The
    /// engine uses this on resume_delegation to seed a fresh child
    /// context with the prior conversation history.
    ///
    /// @param delegation_id Delegation id (storage PK).
    /// @param[out] result_json Conversation JSON (target_tier + messages).
    /// @param user_data Opaque pointer (storage backend).
    /// @return true on success and the delegation+conversation were found.
    bool (*load_delegation_with_messages)(
        const char* delegation_id,
        std::string& result_json,
        void* user_data) = nullptr;

    /// @brief Most recent COMPLETED delegation to a tier (gh#162, v2.13.0).
    ///
    /// Backs `entropic.resume_delegation`'s `target` form: the lead names
    /// the specialist, not a storage id it would have to fetch first.
    ///
    /// @param target_tier Tier to search for.
    /// @param[out] delegation_id Resolved id on success.
    /// @param user_data Opaque pointer (storage backend).
    /// @return true when a completed delegation to that tier exists.
    bool (*latest_delegation_for_target)(
        const char* target_tier,
        std::string& delegation_id,
        void* user_data) = nullptr;

    void* user_data = nullptr; ///< Opaque pointer (storage backend)
};

/**
 * @brief Permission persistence callback type.
 *
 * Called when a user approves ALWAYS_ALLOW or ALWAYS_DENY
 * so the pattern can be saved to disk. Injected by the facade.
 *
 * @param pattern Permission pattern string.
 * @param allow true for allow, false for deny.
 * @param user_data Opaque pointer (PermissionPersister*).
 * @version 1.8.8
 */
using PermissionPersistFn = void (*)(
    const char* pattern, bool allow, void* user_data);

/**
 * @brief Permission persistence interface.
 * @version 1.8.8
 */
struct PermissionPersistInterface {
    PermissionPersistFn persist = nullptr; ///< Persist callback
    void* user_data = nullptr;             ///< Opaque pointer
};

/**
 * @brief Atomic flags for interrupt/pause signaling.
 *
 * Passed to ResponseGenerator. UI thread writes, generation thread reads.
 *
 * @version 1.8.4
 */
struct GenerationEvents {
    std::atomic<bool>* interrupt = nullptr; ///< Hard interrupt flag
    std::atomic<bool>* pause = nullptr;     ///< Pause flag
};

/**
 * @brief Context for interrupted/paused generation.
 * @version 1.8.4
 */
struct InterruptContext {
    std::string partial_content;             ///< Content generated before interrupt
    std::vector<ToolCall> partial_tool_calls; ///< Parsed tool calls (if any)
    std::string injection;                   ///< User injection content
    InterruptMode mode = InterruptMode::PAUSE; ///< Interrupt handling mode
};

/**
 * @brief Get the string name for an AgentState value.
 * @param state Agent state.
 * @return Static string. Never NULL.
 * @utility
 * @version 1.8.4
 */
const char* agent_state_name(AgentState state);

} // namespace entropic
