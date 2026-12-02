// SPDX-License-Identifier: Apache-2.0
/**
 * @file engine.cpp
 * @brief AgentEngine implementation — the agentic loop.
 * @version 1.8.6
 */

#include <set>
#include <entropic/core/engine.h>
#include <entropic/core/delegation.h>
#include <entropic/core/delegate_hook_payload.h>
#include <entropic/core/sandbox.h>
#include <entropic/mcp/utf8_sanitize.h>
#include <entropic/types/logging.h>

#include "message_json.h"
#include "completion_gate.h"
#include "turn_failure.h"
#include <entropic/types/run_scope.h>
#include <entropic/types/tool_result.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <sstream>

static auto logger = entropic::log::get("core.engine");

namespace entropic {

namespace {
/// @brief gh#231 (v2.15.0): the grammar THIS thread's next run is bound to.
thread_local std::string t_run_grammar;
}  // namespace

// ── Hook dispatch helpers ────────────────────────────────

/**
 * @brief Fire an informational hook if the interface is wired.
 * @param hooks Hook interface.
 * @param point Hook point.
 * @param json Context JSON.
 * @req REQ-HOOK-002
 * @version 1.9.1
 */
static void fire_hook_info(const HookInterface& hooks,
                           entropic_hook_point_t point,
                           const char* json) {
    if (hooks.fire_info != nullptr) {
        hooks.fire_info(hooks.registry, point, json);
    }
}

/**
 * @brief Build + fire the ON_LOOP_START info hook.
 * @param hooks Hook interface.
 * @param ctx Loop context.
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
static void fire_loop_start_hook(const HookInterface& hooks,
                                 const LoopContext& ctx) {
    std::string json = "{\"message_count\":"
        + std::to_string(ctx.messages.size())
        + ",\"delegation_depth\":"
        + std::to_string(ctx.delegation_depth) + "}";
    fire_hook_info(hooks, ENTROPIC_HOOK_ON_LOOP_START, json.c_str());
}

/**
 * @brief Build + fire the ON_LOOP_END info hook.
 * @param hooks Hook interface.
 * @param ctx Loop context.
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
static void fire_loop_end_hook(const HookInterface& hooks,
                               const LoopContext& ctx) {
    std::string json = "{\"final_state\":\""
        + std::string(agent_state_name(ctx.state))
        + "\",\"iterations\":"
        + std::to_string(ctx.metrics.iterations) + "}";
    fire_hook_info(hooks, ENTROPIC_HOOK_ON_LOOP_END, json.c_str());
}

/**
 * @brief Build + fire the ON_LOOP_ITERATION info hook.
 * @param hooks Hook interface.
 * @param ctx Loop context.
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
static void fire_loop_iteration_hook(const HookInterface& hooks,
                                     const LoopContext& ctx) {
    std::string json = "{\"iteration\":"
        + std::to_string(ctx.metrics.iterations)
        + ",\"state\":\"" + agent_state_name(ctx.state)
        + "\",\"consecutive_errors\":"
        + std::to_string(ctx.consecutive_errors) + "}";
    fire_hook_info(hooks, ENTROPIC_HOOK_ON_LOOP_ITERATION, json.c_str());
}

/**
 * @brief Build + fire the ON_CONTEXT_ASSEMBLE info hook.
 * @param hooks Hook interface.
 * @param ctx Loop context.
 * @param usage (used_tokens, max_tokens) of the assembled context.
 * @req REQ-HOOK-002
 *
 * v2.15.0 (gh#230): carries session_key, used_tokens and max_tokens.
 * @version 2.15.0
 */
static void fire_context_assemble_hook(const HookInterface& hooks,
                                       const LoopContext& ctx,
                                       std::pair<int, int> usage) {
    // gh#230 (v2.15.0): the token counts and the tier's budget too.
    nlohmann::json j;
    j["message_count"] = ctx.messages.size();
    j["session_key"] = ctx.session_key;
    j["used_tokens"] = usage.first;
    j["max_tokens"] = usage.second;
    fire_hook_info(hooks, ENTROPIC_HOOK_ON_CONTEXT_ASSEMBLE, j.dump().c_str());
}

// Forward declaration
static void remove_anchor_messages(LoopContext& ctx,
                                    const std::string& key);

/**
 * @brief Get current time as seconds since epoch.
 * @return Time in seconds (double).
 * @utility
 * @version 1.8.4
 */
static double now_seconds() {
    auto now = std::chrono::steady_clock::now();
    auto dur = now.time_since_epoch();
    auto ms = std::chrono::duration_cast<
        std::chrono::milliseconds>(dur);
    return static_cast<double>(ms.count()) / 1000.0;
}

/**
 * @brief Construct an agent engine.
 * @param inference Inference interface.
 * @param loop_config Loop configuration.
 * @param compaction_config Compaction configuration.
 * @utility
 * @version 2.14.8
 */
AgentEngine::AgentEngine(
    const InferenceInterface& inference,
    const LoopConfig& loop_config,
    const CompactionConfig& compaction_config)
    : inference_(inference),
      loop_config_(loop_config),
      token_counter_(loop_config.context_length),
      compaction_manager_(compaction_config, token_counter_),
      context_manager_(
          compaction_manager_, callbacks_,
          ContextManagerHooks{
              [this](LoopContext& ctx) { reinject_context_anchors(ctx); }
          }),
      response_generator_(
          inference, loop_config, callbacks_,
          GenerationEvents{&interrupt_flag_, &pause_flag_}) {
    // gh#144 (v2.12.0): the default session must exist before any accessor
    // runs. get_messages() and message_count() return a reference / a count
    // from `conversations_.at("")`, and every pre-2.12.0 caller reaches them
    // without ever naming a session — so the entry is created here, once, and
    // never erased.
    conversations_[""];
    register_directive_handlers();
    // gh#255 (v2.14.8): every generation applies the locked tier's active
    // phase, read from tier info.
    response_generator_.set_phase_resolver(
        [this](const std::string& tier, const std::string& phase) {
            return resolve_phase(tier, phase);
        });
}

/**
 * @brief Set callback functions for loop events.
 * @param callbacks Callback configuration.
 * @utility
 * @version 1.8.4
 */
void AgentEngine::set_callbacks(const EngineCallbacks& callbacks) {
    callbacks_ = callbacks;
}

/**
 * @brief Set the tool execution interface.
 * @param tool_exec Tool execution interface.
 * @utility
 * @version 1.8.5
 */
void AgentEngine::set_tool_executor(
    const ToolExecutionInterface& tool_exec) {
    tool_exec_ = tool_exec;
}

/**
 * @brief Set tier resolution interface for delegation.
 * @param tier_res Tier resolution callbacks.
 * @req REQ-IDEN-001
 * @version 1.8.6
 */
void AgentEngine::set_tier_resolution(
    const TierResolutionInterface& tier_res) {
    tier_res_ = tier_res;
}

/**
 * @brief Set the storage interface for persistence.
 * @param storage Storage callbacks (nullable).
 * @utility
 * @version 1.8.8
 */
void AgentEngine::set_storage(const StorageInterface& storage) {
    storage_ = storage;
    compaction_manager_.set_storage(&storage_);
}

/**
 * @brief Set the hook dispatch interface.
 * @param hooks Hook dispatch interface.
 * @req REQ-HOOK-002
 * @version 1.9.1
 */
void AgentEngine::set_hooks(const HookInterface& hooks) {
    hooks_ = hooks;
    response_generator_.set_hooks(hooks);
    context_manager_.set_hooks(hooks);
    directive_processor_.set_hooks(hooks);
}

/**
 * @brief Set the global stream observer.
 *
 * Delegates to ResponseGenerator which owns the choke point for every
 * generation path (streaming, batch, and child-loop delegations).
 *
 * @param observer Token callback (nullable).
 * @param user_data Forwarded to observer.
 * @utility
 * @version 2.0.6-rc16
 */
void AgentEngine::set_stream_observer(
    TokenCallback observer, void* user_data) {
    response_generator_.set_stream_observer(observer, user_data);
}

/**
 * @brief Register delegation start/complete callbacks (gh#29, v2.1.5).
 * @param on_start Pre-delegation gate (nullable).
 * @param on_complete Post-delegation result (nullable).
 * @param user_data Forwarded to both callbacks.
 * @req REQ-DELEG-002
 * @version 2.1.6
 */
void AgentEngine::set_delegation_callbacks(
    ent_decision_t (*on_start)(const ent_delegation_request_t*, void*),
    ent_decision_t (*on_complete)(const ent_delegation_result_t*, void*),
    void* user_data) {
    std::lock_guard<std::mutex> lock(delegation_cb_mutex_);
    delegation_cb_.start = on_start;
    delegation_cb_.complete = on_complete;
    delegation_cb_.user_data = user_data;
}

/**
 * @brief Atomically snapshot the registered delegation callbacks.
 * @return Copy of the current callback triple.
 * @req REQ-DELEG-002
 * @version 2.1.5
 */
AgentEngine::DelegationCallbacks
AgentEngine::delegation_callbacks_snapshot() const {
    std::lock_guard<std::mutex> lock(delegation_cb_mutex_);
    return delegation_cb_;
}

/**
 * @brief Register validation JSON provider for ON_COMPLETE context.
 * @param provider JSON builder callback (nullable).
 * @param user_data Forwarded to provider.
 * @req REQ-DELEG-003
 * @version 2.0.6-rc17
 */
void AgentEngine::set_validation_provider(
    char* (*provider)(void*), void* user_data) {
    validation_provider_ = provider;
    validation_provider_data_ = user_data;
}

/**
 * @brief Get the tier resolution interface.
 * @return Tier resolution interface.
 * @req REQ-IDEN-001
 * @version 1.8.6
 */
const TierResolutionInterface& AgentEngine::tier_resolution() const {
    return tier_res_;
}

/**
 * @brief Bring the identity loop limits in line with the locked tier (gh#185).
 * @param ctx Loop context.
 * @req REQ-IDEN-001
 * @version 2.14.8
 */
void AgentEngine::sync_identity_overrides(LoopContext& ctx) {
    if (ctx.locked_tier.empty() || ctx.locked_tier == ctx.overrides_tier) {
        return;
    }
    ctx.effective_max_iterations = ctx.baseline_max_iterations;
    ctx.effective_max_tool_calls_per_turn = ctx.baseline_max_tool_calls_per_turn;
    apply_identity_overrides(ctx);
    logger->info("[override] tier '{}' -> '{}': max_iterations={} "
                 "max_tool_calls_per_turn={}", ctx.overrides_tier,
                 ctx.locked_tier, ctx.effective_max_iterations,
                 ctx.effective_max_tool_calls_per_turn);
    ctx.overrides_tier = ctx.locked_tier;
}

/**
 * @brief Apply per-identity max_iterations / max_tool_calls_per_turn overrides.
 *
 * Reads override values from TierResolutionInterface.get_tier_param for
 * "max_iterations" and "max_tool_calls_per_turn". Stores results in ctx so
 * should_stop and ToolExecutor::truncate_to_limit can respect them without
 * coupling to the identity layer. No-op when locked_tier is empty or the
 * tier resolver is unset.
 *
 * @param ctx Loop context to update (effective_max_* fields).
 * @req REQ-IDEN-001
 * @version 2.0.6-rc16
 */
void AgentEngine::apply_identity_overrides(LoopContext& ctx) {
    if (ctx.locked_tier.empty() || tier_res_.get_tier_param == nullptr) {
        return;
    }
    auto mi = tier_res_.get_tier_param(
        ctx.locked_tier, "max_iterations", tier_res_.user_data);
    if (!mi.empty()) {
        ctx.effective_max_iterations = std::atoi(mi.c_str());
        logger->info("[override] tier={} max_iterations={}",
                     ctx.locked_tier, ctx.effective_max_iterations);
    }
    auto mt = tier_res_.get_tier_param(
        ctx.locked_tier, "max_tool_calls_per_turn", tier_res_.user_data);
    if (!mt.empty()) {
        ctx.effective_max_tool_calls_per_turn = std::atoi(mt.c_str());
        logger->info("[override] tier={} max_tool_calls_per_turn={}",
                     ctx.locked_tier, ctx.effective_max_tool_calls_per_turn);
    }
}

/**
 * @brief Resolve effective max_iterations, honouring per-identity override.
 *
 * gh#182 (v2.13.0): a delegated child also carries the `max_turns` the
 * MODEL asked for on `entropic.delegate`. The two bounds are resolved
 * here, and the STRICTER wins — a model may LOWER the operator's limit,
 * never raise it. `delegated_max_turns < 1` is "the argument was
 * omitted" and leaves this function exactly as it was.
 *
 * Why the resolver and not the two writers: `apply_identity_overrides`
 * runs at loop entry and `DelegationManager::run_child` sets the child's
 * request before that, so folding one into the other would make the
 * outcome depend on their order. Taking the min at READ time cannot.
 *
 * @param ctx Loop context.
 * @return Per-identity override if set (>=0), otherwise LoopConfig
 *         default, clamped down by a child's max_turns when it carries one.
 * @req REQ-IDEN-001
 * @req REQ-LOOP-002
 * @req REQ-DELEG-002
 * @version 2.13.0
 */
int AgentEngine::resolve_max_iterations(const LoopContext& ctx) const {
    int operator_limit = ctx.effective_max_iterations >= 0
        ? ctx.effective_max_iterations
        : loop_config_.max_iterations;
    if (ctx.delegated_max_turns < 1) {
        return operator_limit;
    }
    return std::min(operator_limit, ctx.delegated_max_turns);
}

/**
 * @brief Resolve effective max_tool_calls_per_turn, honouring override.
 * @param ctx Loop context.
 * @return Per-identity override if set (>=0), otherwise LoopConfig default.
 * @req REQ-IDEN-001
 * @version 2.0.6-rc16
 */
int AgentEngine::resolve_max_tool_calls(const LoopContext& ctx) const {
    return ctx.effective_max_tool_calls_per_turn >= 0
        ? ctx.effective_max_tool_calls_per_turn
        : loop_config_.max_tool_calls_per_turn;
}

/**
 * @brief Everything a loop needs done to its context before it runs.
 *
 * gh#183 (v2.13.0): the ONE preamble both entry points share.
 * `apply_identity_overrides` used to be called only from `run_loop` —
 * the door a delegation CHILD comes through — so a tier's identity
 * `max_iterations` / `max_tool_calls_per_turn` applied when that tier
 * ran as a child and were silently ignored when the SAME tier ran as
 * the lead through `run()`. One preamble rather than a second call
 * site, because two copies of a setup sequence drift.
 *
 * What is deliberately NOT in here: the interrupt reset and the pause
 * clear. Those are exactly what the two entries must keep doing
 * DIFFERENTLY — `run()` is always a fresh top-level turn and resets
 * unconditionally, while `run_loop` resets only when `inherit_interrupt`
 * is false, so a child cannot swallow a parent interrupt raised at
 * dispatch (gh#81). Hoisting them would hand a top-level run a child's
 * inheritance semantics, or the reverse.
 *
 * @param ctx Loop context, mutated in place.
 * @req REQ-IDEN-001
 * @req REQ-LOOP-001
 * @req REQ-COMPACT-002
 * @version 2.14.8
 */
void AgentEngine::begin_loop_preamble(LoopContext& ctx) {
    // gh#185 (v2.14.8): the baseline a tier without overrides reverts to.
    ctx.baseline_max_iterations = ctx.effective_max_iterations;
    ctx.baseline_max_tool_calls_per_turn = ctx.effective_max_tool_calls_per_turn;
    sync_identity_overrides(ctx);
    reinject_context_anchors(ctx);
    if (ctx.metrics.start_time == 0.0) {
        ctx.metrics.start_time = now_seconds();
    }
    set_state(ctx, AgentState::PLANNING);
}

/**
 * @brief Run the engine loop on a pre-built context.
 * @param ctx Loop context to execute.
 * @param inherit_interrupt When true, do not reset the interrupt flag.
 * @req REQ-LOOP-001
 * @req REQ-LOOP-006
 * @req REQ-COMPACT-002
 * @req REQ-IDEN-001
 * @version 2.14.8
 */
void AgentEngine::run_loop(LoopContext& ctx, bool inherit_interrupt) {
    // gh#158 (v2.13.0): publish THIS run's cancel token to THIS thread, so
    // an external MCP tool call made from inside the loop aborts when its
    // own session is interrupted and not when some other session is. The
    // scope restores the previous token, so a child delegation loop nested
    // inside a parent turn cannot orphan the parent's.
    RunCancelScope cancel_scope(&run_cancel_flag());
    // gh#81 (v2.4.3): child delegation loops inherit the parent's
    // interrupt state — clearing it here would swallow a parent
    // interrupt raised just before the child was dispatched. Only a
    // fresh top-level turn resets.
    if (!inherit_interrupt) {
        reset_interrupt();
        clear_pause_for_fresh_turn();
    }
    begin_loop_preamble(ctx);  // gh#183: shared with run()
    loop(ctx);
    ctx.metrics.end_time = now_seconds();
    accumulate_per_tier(ctx);
    if (!ctx.state_scope.empty()) {  // gh#177: a child's anchors end with it
        std::lock_guard<std::mutex> guard(anchors_mutex_);
        context_anchors_.erase(ctx.state_scope);
    }
}

/**
 * @brief Clear the handle-wide pause only when nothing else is running.
 *
 * gh#158 (v2.13.0). `pause_flag_` is handle-wide BY DESIGN — see decision
 * #66: `pause()` is raised from a thread that owns no run, so unlike the
 * interrupt it cannot be routed to a session by a thread-local token, and
 * there is no `entropic_pause_session` because no consumer has asked for
 * one. What was NOT by design is that a fresh turn cleared it
 * unconditionally: starting run B silently un-paused run A, the same shape
 * as the interrupt defect this issue set out to fix.
 *
 * So the clear is conditional. With one run in flight (which includes every
 * `concurrent_sessions: false` configuration) this is exactly the old
 * `pause_flag_.store(false)`. With another run already in flight, the pause
 * belongs to that run and a starting turn leaves it alone.
 *
 * @utility
 * @version 2.13.0
 */
void AgentEngine::clear_pause_for_fresh_turn() {
    std::size_t others = 0;
    {
        std::lock_guard<std::mutex> guard(runs_mutex_);
        others = active_runs_.size();
    }
    if (others <= 1) {
        pause_flag_.store(false);
    }
}

/**
 * @brief Run the engine on initial messages.
 * @param messages System + user messages.
 * @param tier_override gh#99: if non-empty, lock the run to this tier
 *        (lock_tier_if_needed honors a pre-set locked_tier and skips routing).
 * @return Final messages.
 * @req REQ-LOOP-001
 * @req REQ-LOOP-002
 * @req REQ-COMPACT-002
 * @req REQ-IDEN-001
 *
 * v2.15.0 (gh#224): the run's close-out (metrics, then persistence only
 * for a turn that did not fail) is finish_run.
 * v2.15.0 (gh#231): a grammar-bound run carries its grammar in ctx.metadata.
 * @version 2.15.0 [reviewed 2]
 */
std::vector<Message> AgentEngine::run(std::vector<Message> messages,
                                      const std::string& tier_override) {
    // gh#35: update activity timestamp at run() entry so any host
    // polling `seconds_since_last_activity` for an idle-exit policy
    // sees a fresh value as soon as work begins.
    last_activity_epoch_s_.store(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    // gh#158 (v2.13.0): see run_loop — this run's cancel token, published
    // to this run's thread for the duration of the loop.
    RunCancelScope cancel_scope(&run_cancel_flag());

    LoopContext ctx;
    ctx.messages = std::move(messages);
    ctx.locked_tier = tier_override;  // gh#99: "" routes; non-empty locks
    // gh#144 (v2.12.0): carry the caller-scoped session down to the backend,
    // which maps it to a KV sequence. "" is the default session.
    ctx.session_key = active_session_key();
    ctx.metrics.start_time = now_seconds();

    init_session_conversation(ctx);
    if (!t_run_grammar.empty()) { ctx.metadata["run_grammar"] = t_run_grammar; }  // gh#231

    // A fresh top-level turn always starts un-interrupted and un-paused;
    // only a child loop inherits (gh#81). That asymmetry is why these two
    // are NOT part of the shared preamble below.
    reset_interrupt();
    clear_pause_for_fresh_turn();

    // gh#183 (v2.13.0): the same preamble run_loop runs — which is how a
    // tier's identity overrides finally reach a run where that tier is the
    // LEAD and not somebody's delegate. start_time is already set above, so
    // the preamble leaves it alone.
    begin_loop_preamble(ctx);

    loop(ctx);

    finish_run(ctx);
    return ctx.messages;
}

/**
 * @brief Close out a top-level run: metrics, then persistence (v2.15.0).
 *
 * Extracted from run (ABC gate). The failure is recorded first, so a failed
 * turn (rolled back by settle_turn) is never persisted (gh#224).
 *
 * @param ctx Finished loop context.
 * @utility
 * @version 2.15.0
 */
void AgentEngine::finish_run(LoopContext& ctx) {
    ctx.metrics.end_time = now_seconds();
    accumulate_run_metrics(ctx);
    if (last_turn_failure().empty()) { persist_run_conversation(ctx); }
    logger->info("Loop complete: {} iterations, {}ms",
                 ctx.metrics.iterations, ctx.metrics.duration_ms());
}

/**
 * @brief Save a finished run's messages to its root conversation (gh#224).
 *
 * v2.14.7: init_session_conversation created the row, and nothing ever
 * filled it. Each run owns its own row, so the run's full transcript is
 * saved once, when the loop ends.
 *
 * @param ctx Finished loop context.
 * @req REQ-DELEG-002
 *
 * v2.15.0 (gh#224): the row is the session's, and the save replaces its
 * messages; run() skips it for a failed turn.
 * @version 2.15.0
 */
void AgentEngine::persist_run_conversation(const LoopContext& ctx) {
    if (storage_.save_conversation == nullptr || ctx.conversation_id.empty()) {
        return;
    }
    if (storage_.save_conversation(ctx.conversation_id.c_str(),
                                   messages_to_storage_json(ctx.messages)
                                       .c_str(),
                                   storage_.user_data)) {
        logger->info("Saved conversation {} ({} messages)",
                     ctx.conversation_id, ctx.messages.size());
    } else {
        logger->error("Saving conversation {} failed", ctx.conversation_id);
    }
}

/**
 * @brief Create the root conversation row for a run (gh#48).
 * @param ctx Loop context.
 * @req REQ-DELEG-002
 *
 * v2.15.0 (gh#224): the row belongs to the SESSION, created on its first
 * run and reused by every later turn (it was one row per run).
 * @version 2.15.0
 */
void AgentEngine::init_session_conversation(LoopContext& ctx) {
    // gh#48 (v2.1.12): create the root conversation row when storage
    // is wired so `ctx.conversation_id` carries a valid FK into
    // `conversations(id)`. Every downstream delegation copies
    // `parent_ctx.conversation_id` into `child_ctx.parent_conversation_id`
    // (`delegation.cpp:387`); without this, the empty string propagates
    // and every `INSERT INTO delegations` violates the FK silently,
    // making `entropic.followup` return empty across an entire session.
    if (storage_.create_conversation == nullptr) { return; }
    // gh#224 (v2.15.0): one row per session, reused by every later turn.
    auto& convo = active_conversation();
    if (!convo.conversation_id.empty()) {
        ctx.conversation_id = convo.conversation_id;
        return;
    }
    std::string conv_id;
    if (storage_.create_conversation("session", conv_id, storage_.user_data)
        && !conv_id.empty()) {
        convo.conversation_id = conv_id;
        ctx.conversation_id = std::move(conv_id);
    } else {
        logger->warn("Storage create_conversation failed at run() init; "
                     "delegations will not persist this session (gh#48)");
    }
}

/**
 * @brief Fold a finished run's metrics into the per-tier totals.
 *
 * gh#158 (v2.13.0): both halves under `metrics_mutex_`.
 * gh#209/#212 (v2.14.5): also records whether the turn FAILED, keyed by the
 * run's session, for last_turn_failure().
 *
 * @param ctx Loop context (with completed metrics).
 * @utility
 * @version 2.14.5
 */
void AgentEngine::accumulate_run_metrics(LoopContext& ctx) {
    auto failure = describe_turn_failure(ctx);
    if (!failure.empty()) {
        logger->error("[turn] session '{}' turn failed: {}",
                      ctx.session_key, failure);
    }
    {
        std::lock_guard<std::mutex> guard(metrics_mutex_);
        last_metrics_ = ctx.metrics;  // P2-15: snapshot for entropic_status
        turn_failures_[ctx.session_key] = std::move(failure);
    }
    accumulate_per_tier(ctx);
}

/**
 * @brief Why the active session's last turn failed — see header.
 * @return The recorded failure, or "".
 * @utility
 * @version 2.14.5
 */
std::string AgentEngine::last_turn_failure() const {
    const auto key = active_session_key();
    std::lock_guard<std::mutex> guard(metrics_mutex_);
    auto it = turn_failures_.find(key);
    return it == turn_failures_.end() ? std::string{} : it->second;
}

/**
 * @brief The active session's last failed turn — see header.
 * @return Its messages, or empty.
 * @utility
 * @version 2.14.5
 */
std::vector<Message> AgentEngine::last_failed_turn() const {
    const auto key = active_session_key();
    std::lock_guard<std::mutex> guard(metrics_mutex_);
    auto it = failed_turns_.find(key);
    return it == failed_turns_.end() ? std::vector<Message>{} : it->second;
}

/**
 * @brief Keep a turn's supersede stubs in the stored history (gh#254).
 *
 * settle_turn commits only the messages a run appended, so a re-read's
 * "[superseded: ...]" stub of an EARLIER message was dropped at the end of
 * every turn and the stored copy came back next turn. A stub is carried
 * back only where both sides hold the same read (read_key), so a run whose
 * history changed shape (compaction) cannot misplace one.
 *
 * @param convo Stored conversation.
 * @param result The run's messages.
 * @param sent_len How many messages the run was given.
 * @utility
 * @version 2.15.0
 */
static void carry_back_superseded(ConversationState& convo,
                                  const std::vector<Message>& result,
                                  size_t sent_len) {
    const size_t n = std::min({sent_len, result.size(), convo.messages.size()});
    int carried = 0;
    for (size_t i = 0; n > i; ++i) {
        const auto& r = result[i];
        auto& c = convo.messages[i];
        auto rk = r.metadata.find("read_key");
        auto ck = c.metadata.find("read_key");
        const bool same_read = rk != r.metadata.end() && ck != c.metadata.end()
            && rk->second == ck->second;
        if (same_read && r.content.rfind("[superseded:", 0) == 0
            && c.content != r.content) {
            c = r;
            ++carried;
        }
    }
    if (carried > 0) {
        logger->info("gh#254: {} superseded read(s) kept in the stored history",
                     carried);
    }
}

/**
 * @brief Keep a finished turn, or roll a failed one back — see header.
 * @param convo Session conversation.
 * @param result Run's full message list.
 * @param turn_begin Session size before the turn's user message(s).
 * @param sent_len Session size after them.
 * @return true when kept.
 * @utility
 *
 * v2.15.0 (gh#254): carries supersede stubs back into the stored history.
 * @version 2.15.0
 */
bool AgentEngine::settle_turn(ConversationState& convo,
                              const std::vector<Message>& result,
                              size_t turn_begin, size_t sent_len) {
    const bool failed = !last_turn_failure().empty();
    if (failed) {
        const size_t from = std::min(turn_begin, result.size());
        std::vector<Message> turn(result.begin() + static_cast<long>(from),
                                  result.end());
        logger->warn("[turn] session '{}': failed turn rolled back — {} "
                     "message(s) removed, session back to {}",
                     active_session_key(), turn.size(), turn_begin);
        convo.messages.resize(std::min(turn_begin, convo.messages.size()));
        std::lock_guard<std::mutex> guard(metrics_mutex_);
        failed_turns_[active_session_key()] = std::move(turn);
    } else {
        carry_back_superseded(convo, result, sent_len);  // gh#254
        for (size_t i = sent_len; i < result.size(); ++i) {
            convo.messages.push_back(result[i]);
        }
    }
    return !failed;
}

/**
 * @brief Fold one run's metrics into the per-tier totals (gh#158).
 * @param ctx Loop context (with completed metrics).
 * @utility
 * @version 2.13.0
 */
void AgentEngine::accumulate_per_tier(const LoopContext& ctx) {
    std::lock_guard<std::mutex> guard(metrics_mutex_);
    // Per-tier accumulator (P2-15 follow-up, 2.0.6-rc16.2)
    auto& tm = per_tier_metrics_[
        ctx.locked_tier.empty() ? "lead" : ctx.locked_tier];
    tm.iterations  += ctx.metrics.iterations;
    tm.tool_calls  += ctx.metrics.tool_calls;
    tm.tokens_used += ctx.metrics.tokens_used;
    tm.errors      += ctx.metrics.errors;
    tm.end_time    += (ctx.metrics.end_time - ctx.metrics.start_time);
}

/**
 * @brief Metrics from the most recent completed run — see header (gh#158).
 * @return A copy of `last_metrics_`, taken under `metrics_mutex_`.
 * @utility
 * @version 2.13.0
 */
LoopMetrics AgentEngine::last_loop_metrics() const {
    std::lock_guard<std::mutex> guard(metrics_mutex_);
    return last_metrics_;
}

/**
 * @brief Per-tier aggregated metrics — see header (gh#158).
 * @return A copy of the per-tier map, taken under `metrics_mutex_`.
 * @utility
 * @version 2.13.0
 */
std::unordered_map<std::string, LoopMetrics>
AgentEngine::per_tier_metrics() const {
    std::lock_guard<std::mutex> guard(metrics_mutex_);
    return per_tier_metrics_;
}

/**
 * @brief The last assistant message with something in it (gh#169).
 *
 * "Substantive" is byte-level: any content that is not entirely
 * whitespace. The loop has not yet pushed its cap message when this
 * runs, so there is no engine-authored marker to filter out.
 *
 * @param ctx Loop context.
 * @return The content, or "" when the run produced none.
 * @utility
 * @version 2.13.0
 */
static std::string last_substantive_assistant(const LoopContext& ctx) {
    std::string found;
    for (auto rit = ctx.messages.rbegin();
         rit != ctx.messages.rend() && found.empty(); ++rit) {
        if (rit->role == "assistant"
            && rit->content.find_first_not_of(" \t\r\n")
               != std::string::npos) {
            found = rit->content;
        }
    }
    return found;
}

/**
 * @brief A run's tool results as handback lines, oldest first (v2.15.0).
 *
 * For a forced stop whose agent wrote no text: what each tool call did,
 * marked completed or failed by its result_kind, so a parent is not told
 * "no output" over work that was done (a sassafras-class trace: a lesson
 * created, then reported to the user as failed). Bounded: the last 8
 * results, each its first line up to 200 characters.
 *
 * @param ctx Loop context.
 * @return "- tool (completed|failed): text" lines; "" when no tool ran.
 * @utility
 * @version 2.15.0
 */
static std::string tool_record(const LoopContext& ctx) {
    constexpr size_t kMaxResults = 8;
    constexpr size_t kLineCap = 200;
    std::vector<std::string> lines;
    for (const auto& m : ctx.messages) {
        auto name = m.metadata.find("tool_name");
        if (name == m.metadata.end()) { continue; }
        auto kind = m.metadata.find("result_kind");
        const bool ok = kind == m.metadata.end()
            || kind->second == "ok" || kind->second == "ok_empty";
        const std::string first = m.content.substr(0, m.content.find('\n'));
        lines.push_back("- " + name->second + (ok ? " (completed): " : " (failed): ")
                        + first.substr(0, kLineCap));
    }
    const size_t from = lines.size() > kMaxResults ? lines.size() - kMaxResults : 0;
    std::string out;
    for (size_t i = from; lines.size() > i; ++i) { out += lines[i] + "\n"; }
    if (!out.empty()) { out.pop_back(); }
    return out;
}

/**
 * @brief Build an engine-forced stop's final assistant content.
 *
 * Shared by BOTH engine-authored terminals — the iteration cap (gh#169)
 * and the thinking-budget hard cut (gh#181). Either one ANNOTATES the
 * agent's last substantive output instead of replacing it:
 * DelegationManager::extract_summary reads the last assistant message,
 * so replacing it handed the parent a placeholder where the child's
 * work belonged. One annotator, because two hand-rolled copies of the
 * same wording is how the two paths drift apart.
 *
 * The two branches are worded differently on purpose — a child that
 * produced nothing must stay distinguishable from one that produced
 * work and then ran out. That distinction matters MORE on the budget
 * path: the cut fires when a model narrates instead of calling a tool,
 * so "it produced something first" is less often true there.
 *
 * @param carried Last substantive assistant content ("" when none).
 * @param reason Reason clause, rendered inside the trailing bracket.
 * @param stop_noun What stopped the run ("cap" / "cut"), used only in
 *                  the nothing-was-produced wording.
 * @return The content for the synthetic completion message.
 * @utility
 * @version 2.13.0
 */
static std::string annotate_hard_stop(const std::string& carried,
                                      const std::string& reason,
                                      const std::string& stop_noun) {
    std::string out = "[" + reason
        + " — no substantive output was produced before the "
        + stop_noun + "]";
    if (!carried.empty()) {
        out = carried + "\n\n[" + reason
            + " — the text above is the agent's last substantive output; "
              "it did not signal completion]";
    }
    return out;
}

/**
 * @brief Synthesize the final assistant message a forced stop owes.
 *
 * Appends the annotated last substantive output as the final assistant
 * message, records the caller's terminal_reason (unchanged by gh#169 /
 * gh#181, and still what DelegationResult::success and the parent-tier
 * relay read), plus the typed cap_carried_content signal, and forces
 * COMPLETE.
 *
 * @param ctx Loop context (messages, metadata and state mutated).
 * @param reason Reason clause for annotate_hard_stop.
 * @param stop_noun What stopped the run ("cap" / "cut").
 * @param terminal_reason Value written to metadata["terminal_reason"].
 * @req REQ-LOOP-002
 * @req REQ-LOOP-005
 *
 * v2.15.0: when the agent wrote no text but called tools, the content is
 * its tool record (tool_record) and cap_carried_content is "tool_results".
 * @version 2.15.0
 */
void AgentEngine::finish_with_carried_output(
    LoopContext& ctx,
    const std::string& reason,
    const std::string& stop_noun,
    const std::string& terminal_reason) {
    std::string carried = last_substantive_assistant(ctx);
    // v2.15.0: a child that only called tools wrote no text; its tool record
    // is then the work it did, and the parent must hear it.
    const std::string record = carried.empty() ? tool_record(ctx) : std::string{};
    Message forced;
    forced.role = "assistant";
    forced.content = record.empty()
        ? annotate_hard_stop(carried, reason, stop_noun)
        : "[" + reason + " — the agent wrote no closing summary. Its tool "
          "results, oldest first:\n" + record + "]";
    ctx.messages.push_back(std::move(forced));
    ctx.metadata["terminal_reason"] = terminal_reason;
    ctx.metadata["cap_carried_content"] =
        !carried.empty() ? "true" : (record.empty() ? "false" : "tool_results");
    set_state(ctx, AgentState::COMPLETE);
}

/**
 * @brief Force the synthetic completion the iteration cap owes (gh#169).
 *
 * gh#181 (v2.13.0): the mechanism moved to
 * finish_with_carried_output, now shared with the thinking-budget hard
 * cut. The rendered text and terminal_reason are unchanged.
 *
 * @param ctx Loop context (messages, metadata and state mutated).
 * @req REQ-LOOP-002
 * @version 2.13.0 [reviewed]
 */
void AgentEngine::force_iteration_cap_completion(LoopContext& ctx) {
    finish_with_carried_output(
        ctx,
        "iteration cap reached after "
            + std::to_string(ctx.metrics.iterations) + " iterations",
        "cap",
        "budget_exhausted");
}

/**
 * @brief Main loop.
 * @param ctx Loop context.
 * @req REQ-LOOP-002
 * @req REQ-HOOK-002
 *
 * v2.15.0 (gh#232): a delegation child is saved after every iteration.
 * @version 2.15.0
 */
void AgentEngine::loop(LoopContext& ctx) {
    fire_loop_start_hook(hooks_, ctx);  // ON_LOOP_START (v1.9.1)

    while (!should_stop(ctx)) {
        ctx.metrics.iterations++;

        if (run_interrupted()) {
            set_state(ctx, AgentState::INTERRUPTED);
            break;
        }

        execute_iteration(ctx);
        // gh#232 (v2.15.0): a delegation child is saved after every
        // completed iteration, so a crash mid-chain leaves its turns to
        // resume from (it was saved once, after the child loop).
        if (ctx.delegation_depth > 0) { persist_run_conversation(ctx); }

        if (ctx.state == AgentState::ERROR) {
            break;
        }
    }

    if (ctx.metrics.iterations >= resolve_max_iterations(ctx)
        && !is_terminal_state(ctx)) {
        // P3-18 follow-up (2.0.6-rc16.2): force synthetic completion
        // so the facade returns a proper result when the cap is hit.
        // E7 (2.0.6-rc18): mark ctx.metadata with the terminal reason
        // so delegate result and parent-tier relay can surface that
        // the child did not complete naturally.
        // gh#169 (v2.13.0): the cap ANNOTATES the agent's last
        // substantive output instead of replacing it with a placeholder
        // — the parent reads the last assistant message, and the child's
        // real summary exists at cap time.
        logger->warn("Loop ended due to max iterations ({}/{}) — "
                     "forcing synthetic entropic.complete",
                     ctx.metrics.iterations, resolve_max_iterations(ctx));
        force_iteration_cap_completion(ctx);
    }

    fire_loop_end_hook(hooks_, ctx);  // ON_LOOP_END (v1.9.1)
}

/**
 * @brief Fire ON_CONTEXT_USAGE with the session's numbers (gh#230).
 * @param ctx Loop context.
 * @req REQ-HOOK-002
 * @version 2.15.0
 */
void AgentEngine::fire_context_usage_hook(const LoopContext& ctx) const {
    const auto [used, max] = context_usage(ctx.messages);
    nlohmann::json j;
    j["session_key"] = ctx.session_key;
    j["used_tokens"] = used;
    j["max_tokens"] = max;
    j["message_count"] = ctx.messages.size();
    fire_hook_info(hooks_, ENTROPIC_HOOK_ON_CONTEXT_USAGE, j.dump().c_str());
}

/**
 * @brief Refresh, prune and compact the context before a generation.
 *
 * Fires ON_CONTEXT_USAGE when pruning or compaction changed the context
 * (gh#230), then ON_CONTEXT_ASSEMBLE with the token counts.
 *
 * @param ctx Loop context.
 * @req REQ-LOOP-003
 * @req REQ-HOOK-002
 * @version 2.15.0
 */
void AgentEngine::prepare_iteration_context(LoopContext& ctx) {
    context_manager_.refresh_context_limit(ctx, 0);
    const size_t before = ctx.messages.size();
    context_manager_.prune_old_tool_results(ctx);
    context_manager_.check_compaction(ctx);
    if (ctx.messages.size() != before) { fire_context_usage_hook(ctx); }  // gh#230
    fire_context_assemble_hook(hooks_, ctx, context_usage(ctx.messages));
}

/**
 * @brief Execute a single loop iteration.
 * @param ctx Loop context.
 * @req REQ-LOOP-003
 * @req REQ-HOOK-002
 *
 * v2.15.0 (gh#230): fires ON_CONTEXT_USAGE after each generation and
 * after a compaction that changed the context.
 *
 * v2.15.0 (gh#233): a paused session waits at the generation boundary.
 * Context preparation moved to prepare_iteration_context (ABC limit).
 * @version 2.15.0 [reviewed 3]
 */
void AgentEngine::execute_iteration(LoopContext& ctx) {
    logger->info("[LOOP] iter {}/{} state={} msgs={}",
                 ctx.metrics.iterations,
                 resolve_max_iterations(ctx),
                 agent_state_name(ctx.state),
                 ctx.messages.size());

    fire_loop_iteration_hook(hooks_, ctx);  // ON_LOOP_ITERATION (v1.9.1)
    prepare_iteration_context(ctx);
    set_state(ctx, AgentState::EXECUTING);

    // gh#233 (v2.15.0): a paused session waits here, at the boundary. An
    // interrupt while paused returns without generating, and the loop's own
    // stop check then ends the run as interrupted.
    if (wait_while_session_paused(ctx)) { return; }
    // Hook: PRE_GENERATE — can cancel (v1.9.1)
    if (fire_pre_hook(ENTROPIC_HOOK_PRE_GENERATE, ctx.metrics.iterations)) {
        set_state(ctx, AgentState::COMPLETE);
        return;
    }

    auto result = response_generator_.generate_response(ctx);
    sync_identity_overrides(ctx);  // gh#185: the router may just have locked it
    dispatch_post_generate(ctx, result);
    process_generation_result(ctx, result);
    fire_context_usage_hook(ctx);  // gh#230: usage after this generation
}

/**
 * @brief A turn's parsed tool calls as the JSON the prompt carries (v2.14.6).
 * @param calls Parsed calls.
 * @return JSON array text: [{id, name, arguments}], arguments as JSON text.
 * @utility
 * @version 2.14.6
 */
static std::string tool_calls_to_json(const std::vector<ToolCall>& calls) {
    auto arr = nlohmann::json::array();
    for (const auto& c : calls) {
        arr.push_back({{"id", c.id}, {"name", c.name},
                       {"arguments", c.arguments_json.empty() ? "{}" : c.arguments_json}});
    }
    return arr.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

/**
 * @brief End a grammar-bound run at its generation (gh#231, v2.15.0).
 *
 * The constrained output IS the answer: kept verbatim, never parsed for
 * tool calls, and no explicit completion is owed.
 *
 * @param ctx Loop context.
 * @param result The generation.
 * @return true when this run was grammar-bound (and is now COMPLETE).
 * @utility
 * @version 2.15.0
 */
bool AgentEngine::finish_single_shot(LoopContext& ctx, GenerateResult& result) {
    const bool bound = ctx.metadata.count("run_grammar") > 0;
    if (bound) {
        logger->info("[ITER] grammar-bound run: {} chars, finish={}; output is the answer",
                     result.content.size(), result.finish_reason);
        ctx.messages.push_back(Message{"assistant", result.content});
        set_state(ctx, AgentState::COMPLETE);
    }
    return bound;
}

/**
 * @brief Run one turn whose single generation is bound to a grammar (gh#231).
 * @param input User input.
 * @param gbnf GBNF grammar.
 * @return The conversation after the turn.
 * @req REQ-INFER-008
 * @version 2.15.0
 */
std::vector<Message> AgentEngine::run_turn_with_grammar(const std::string& input,
                                                        const std::string& gbnf) {
    struct Bind {
        explicit Bind(const std::string& g) { t_run_grammar = g; }
        ~Bind() { t_run_grammar.clear(); }
    } bind(gbnf);
    return run_turn(input);
}

/**
 * @brief Run a generation's tool calls, or decide what a call-free one means.
 *
 * Extracted from process_generation_result (ABC gate, v2.15.0).
 * - A call cut off at the output limit is never run (reject_truncated_calls).
 *   The first such generation gets a retry: the model is told to send a
 *   shorter call. A second in a row is decided as gh#245 decides any reply
 *   cut at the limit (output_budget_exhausted), so it cannot loop.
 * - Otherwise the calls run (gh#232: a child is saved first). With no call,
 *   evaluate_no_tool_decision decides.
 *
 * @param ctx Loop context.
 * @param cleaned The generation's text, calls stripped.
 * @param calls The parsed calls.
 * @param finish_reason The generation's finish reason.
 * @return true when a tool really executed (gh#84: resets the budget).
 * @req REQ-LOOP-003
 * @version 2.15.0
 */
bool AgentEngine::dispatch_or_decide(LoopContext& ctx, const std::string& cleaned,
                                     const std::vector<ToolCall>& calls,
                                     const std::string& finish_reason) {
    bool made_progress = false;
    if (!calls.empty() && finish_reason == "length") {
        reject_truncated_calls(ctx, calls);
        const int cuts = 1 + std::stoi(ctx.metadata.count("truncated_calls") > 0
                                       ? ctx.metadata["truncated_calls"] : "0");
        ctx.metadata["truncated_calls"] = std::to_string(cuts);
        if (cuts >= 2) { evaluate_no_tool_decision(ctx, cleaned, finish_reason); }
    } else if (!calls.empty() && tool_exec_.process_tool_calls != nullptr) {
        ctx.metadata.erase("truncated_calls");
        if (ctx.delegation_depth > 0) { persist_run_conversation(ctx); }  // gh#232
        made_progress = process_tool_results(ctx, calls);
        if (made_progress) {  // gh#123 / v2.14.6: a real call clears the debt
            ctx.metadata["zero_tool_call_retries"] = "0";
            ctx.metadata.erase("force_tool_call");
        }
    } else {
        ctx.metadata.erase("truncated_calls");
        evaluate_no_tool_decision(ctx, cleaned, finish_reason);
    }
    return made_progress;
}

/**
 * @brief Turn a generation result into the next loop state.
 * @param ctx Loop context.
 * @param result Generation result.
 * @req REQ-LOOP-003
 *
 * v2.15.0 (gh#232): a child is saved before its tool calls run.
 * v2.15.0 (gh#231): a grammar-bound run ends at its first generation.
 * v2.15.0: a call from a length-cut generation is answered, not run.
 * @version 2.15.0 [reviewed 3]
 */
void AgentEngine::process_generation_result(LoopContext& ctx,
                                            GenerateResult& result) {
    if (finish_single_shot(ctx, result)) { return; }  // gh#231
    auto [cleaned, tool_calls] = parse_tool_calls(result.content);
    logger->info("[ITER] finish={}, {} tool call(s), {} chars",
                 result.finish_reason, tool_calls.size(),
                 cleaned.size());
    Message assistant_msg{"assistant", cleaned};
    // v2.14.6: keep the model's own call for the prompt it is shown next.
    // Only the cleaned text was stored, so the history read "question, empty
    // reply, result" — results with no call — and the model began writing
    // result-shaped prose ("Error: not_found") instead of calling the tool.
    // `content` stays clean for consumers, storage and answer selection;
    // ResponseGenerator::serialize_messages renders this instead.
    if (!tool_calls.empty()) {
        assistant_msg.metadata[tool_meta::kCallText] = result.content;
        assistant_msg.metadata[tool_meta::kCalls] = tool_calls_to_json(tool_calls);
    }
    ctx.messages.push_back(std::move(assistant_msg));

    const bool made_progress = dispatch_or_decide(ctx, cleaned, tool_calls,
                                                  result.finish_reason);

    // gh#80 (v2.5.0): charge the thinking budget before dispatch so a
    // budget-triggered terminal is honored by dispatch_pending_or_halt.
    charge_thinking_budget(ctx, result.content.size(), made_progress);

    dispatch_pending_or_halt(ctx);
}

/**
 * @brief Charge the thinking budget — see header. (gh#80, v2.5.0)
 * @req REQ-LOOP-005
 * @version 2.5.0
 */
void AgentEngine::charge_thinking_budget(
    LoopContext& ctx, size_t content_len, bool made_tool_call) {
    if (loop_config_.budget_mode == BudgetMode::off) { return; }

    // A tool call is productive action — reset the window and the
    // nudge latch so the model earns a fresh thinking allowance.
    if (made_tool_call) {
        ctx.budget_tokens_since_tool = 0;
        ctx.budget_window_start_s = 0.0;
        ctx.budget_completion_nudged = false;
        return;
    }

    int units = budget_units_consumed(ctx, content_len);
    if (units < loop_config_.budget_limit) { return; }

    if (!ctx.budget_completion_nudged) {
        nudge_budget_completion(ctx);
    } else {
        hard_cut_budget(ctx);
    }
}

/**
 * @brief Accumulate + return budget units consumed this window. (gh#80)
 * @return Running total of budget units consumed in the current window,
 *         including this turn's contribution.
 * @req REQ-LOOP-005
 * @version 2.5.0
 */
int AgentEngine::budget_units_consumed(LoopContext& ctx, size_t content_len) {
    if (loop_config_.budget_mode == BudgetMode::tokens) {
        // Estimate generated tokens from content length — the
        // function-pointer inference ABI doesn't thread an exact count
        // back. ~4 chars/token; content includes <think> blocks, which
        // is exactly the deliberation we want to charge.
        constexpr size_t kCharsPerToken = 4;
        ctx.budget_tokens_since_tool +=
            static_cast<int>(content_len / kCharsPerToken);
        return ctx.budget_tokens_since_tool;
    }
    // wall_clock
    if (ctx.budget_window_start_s == 0.0) {
        ctx.budget_window_start_s = now_seconds();
    }
    return static_cast<int>(now_seconds() - ctx.budget_window_start_s);
}

/**
 * @brief First-exhaustion nudge: push "emit completion now". (gh#80)
 * @req REQ-LOOP-005
 * @version 2.5.0
 */
void AgentEngine::nudge_budget_completion(LoopContext& ctx) {
    ctx.budget_completion_nudged = true;
    ctx.budget_tokens_since_tool = 0;
    ctx.budget_window_start_s =
        (loop_config_.budget_mode == BudgetMode::wall_clock)
            ? now_seconds() : 0.0;
    logger->warn("[BUDGET] thinking budget reached ({} {}); nudging completion",
                 loop_config_.budget_limit,
                 loop_config_.budget_mode == BudgetMode::tokens
                     ? "tokens" : "seconds");
    Message nudge{"user",
        "[engine] thinking budget reached — emit entropic.complete now "
        "with your best current answer. Further deliberation without a "
        "tool call will be cut off."};
    ctx.messages.push_back(std::move(nudge));
}

/**
 * @brief Second-exhaustion hard cut, failure visible in history. (gh#80)
 *
 * gh#181 (v2.13.0): the cut ANNOTATES the run's last substantive
 * assistant content instead of replacing it with a placeholder — the
 * sibling defect of gh#169 on the other budget path. A child hard-cut
 * here handed its parent "[thinking budget exhausted — ... no tool call
 * was emitted]" where its result belonged, because
 * DelegationManager::extract_summary takes the last assistant message.
 *
 * terminal_reason stays "budget_exhausted_thinking" — a DISTINCT value
 * from the iteration cap's "budget_exhausted", and one a consumer may
 * key on to tell the two stops apart.
 *
 * @param ctx Loop context (messages, metadata and state mutated).
 * @req REQ-LOOP-005
 * @version 2.13.0
 */
void AgentEngine::hard_cut_budget(LoopContext& ctx) {
    logger->warn("[BUDGET] thinking budget exhausted after nudge — "
                 "hard-cutting turn");
    finish_with_carried_output(
        ctx,
        "thinking budget exhausted after the completion nudge went "
        "unheeded; no tool call was emitted",
        "cut",
        "budget_exhausted_thinking");
}

/**
 * @brief Dispatch a queued delegation/pipeline, or halt if the turn
 *        became terminal / interrupted during tool processing.
 *
 * Extracted from process_generation_result (v2.4.3) to keep it under
 * the knots ABC gate. Two guards run before the dispatch:
 *  - gh#81 (Case 2): an interrupt observed during tool processing
 *    transitions to INTERRUPTED rather than launching a fresh
 *    delegation/pipeline generation.
 *  - gh#77: a terminal state set by a sibling tool call (e.g.
 *    entropic.complete alongside entropic.pipeline) drops the queued
 *    action instead of running it.
 *
 * @param ctx Loop context.
 * @req REQ-LOOP-003
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
void AgentEngine::dispatch_pending_or_halt(LoopContext& ctx) {
    if (run_interrupted() && !is_terminal_state(ctx)) {
        logger->info("[ITER] interrupt observed during tool processing — "
                     "halting before pending dispatch");
        set_state(ctx, AgentState::INTERRUPTED);
        return;
    }

    if (is_terminal_state(ctx)) {
        if (ctx.pending_delegation.has_value()
         || ctx.pending_pipeline.has_value()) {
            logger->info("[ITER] terminal state reached during batch "
                         "tool processing — dropping pending {}",
                         ctx.pending_delegation.has_value()
                             ? "delegation" : "pipeline");
        }
        return;
    }

    if (ctx.pending_delegation.has_value()) {
        ctx.metrics.iterations--;
        execute_pending_delegation(ctx);
    } else if (ctx.pending_pipeline.has_value()) {
        ctx.metrics.iterations--;
        execute_pending_pipeline(ctx);
    }
}

/**
 * @brief Evaluate what to do when no tool calls were effective.
 * @param ctx Loop context.
 * @param content Response content.
 * @param finish_reason Finish reason from generation.
 * @req REQ-LOOP-004
 * @version 2.14.6
 */
void AgentEngine::evaluate_no_tool_decision(
    LoopContext& ctx,
    const std::string& content,
    const std::string& finish_reason) {
    if (handle_terminal_finish_reasons(ctx, finish_reason)) { return; }
    if (try_auto_chain(ctx, finish_reason, content)) {
        logger->info("[DECISION] auto-chain triggered");
        return;
    }
    if (record_explicit_completion_failure(ctx, finish_reason, content)) {
        return;
    }
    if (response_generator_.is_response_complete(content, "[]")) {
        logger->info("[DECISION] response complete");
        set_state(ctx, AgentState::COMPLETE);
    }
}

/**
 * @brief Short-circuit evaluation for terminal finish reasons.
 *
 * Handles "interrupted", "context_overflow" and "length" before the
 * tier-specific logic runs. Keeps evaluate_no_tool_decision under the
 * 3-return cap. (P1-6, 2.0.6-rc16)
 *
 * v2.13.0 adds "context_overflow": the backend refused the turn because
 * its prompt could not fit the tier's context. That is terminal by
 * construction — the empty-turn ladder below would append a correction
 * message and retry, which makes the prompt LARGER, and after three such
 * turns reports "zero_tool_calls_with_explicit_completion", sending the
 * operator after a model that was never given a chance to answer. The
 * single-exit shape is what keeps this at one return.
 *
 * v2.14.7 (gh#245): "length" fails the turn as output_budget_exhausted.
 *
 * @param ctx Loop context.
 * @param finish_reason Generation finish reason.
 * @return true if a terminal reason was handled (caller returns).
 * @req REQ-LOOP-006
 * @req REQ-INFER-026
 * @version 2.14.7
 */
bool AgentEngine::handle_terminal_finish_reasons(
    LoopContext& ctx, const std::string& finish_reason) {
    bool handled = true;
    if (finish_reason == "interrupted") {
        logger->info("[DECISION] interrupted");
        set_state(ctx, AgentState::INTERRUPTED);
    } else if (finish_reason == "context_overflow") {
        ctx.metadata["failure_reason"] = "context_overflow";
        ctx.metadata["failure_tier"] = ctx.locked_tier;
        logger->error("[DECISION] prompt does not fit tier '{}' context — "
                      "failing the turn instead of retrying it; the "
                      "inference log carries the token breakdown",
                      ctx.locked_tier);
        set_state(ctx, AgentState::ERROR);
    } else if (finish_reason == "length") {
        // gh#245 (v2.14.7, option (c)): the turn was cut at max_output_tokens.
        // "continuing" was unreachable (the interface carried no finish
        // reason) and would only have re-generated; a forced call cut the
        // same way can never parse, so the nudge ladder would burn every
        // retry on calls that cannot fit. Fail it, typed and loud.
        ctx.metadata["failure_reason"] = "output_budget_exhausted";
        ctx.metadata["failure_tier"] = ctx.locked_tier;
        logger->error("[DECISION] tier '{}' reply hit max_output_tokens "
                      "before it finished — failing the turn "
                      "(output_budget_exhausted) instead of retrying a "
                      "reply that cannot fit", ctx.locked_tier);
        set_state(ctx, AgentState::ERROR);
    } else {
        handled = false;
    }
    return handled;
}

/**
 * @brief Split a comma-separated list (the get_tier_param form).
 * @param csv Comma-separated names.
 * @return The names, in order.
 * @utility
 * @version 2.14.8
 */
static std::vector<std::string> split_csv(const std::string& csv) {
    std::vector<std::string> out;
    std::stringstream in(csv);
    std::string item;
    while (std::getline(in, item, ',')) {
        if (!item.empty()) { out.push_back(item); }
    }
    return out;
}

/**
 * @brief How many empty or tool-less turns a tier may take before failing.
 * @param tier Tier name.
 * @return max_consecutive_empty_turns for the tier, default 3 (gh#123).
 * @utility
 * @version 2.14.6
 */
int AgentEngine::empty_turn_ceiling(const std::string& tier) const {
    int ceiling = 3;
    if (tier_res_.get_tier_param != nullptr) {
        auto cv = tier_res_.get_tier_param(
            tier, "max_consecutive_empty_turns", tier_res_.user_data);
        if (!cv.empty()) { ceiling = std::atoi(cv.c_str()); }
    }
    return ceiling;
}

/**
 * @brief The correction appended after an empty or tool-less turn (v2.14.6).
 *
 * A tier that owes a completion call is told to make one, naming the tools
 * it can call; a tier that owes only an answer is told its reply was empty.
 *
 * @param ctx Loop context.
 * @param owes_call true when the tier requires explicit completion.
 * @return The [SYSTEM] correction text.
 * @req REQ-LOOP-004
 * @version 2.14.8
 */
std::string AgentEngine::empty_turn_nudge(const LoopContext& ctx,
                                          bool owes_call) const {
    // gh#213 (v2.14.8): name only the concluding tools this tier can call.
    // The hint used to be the whole allowlist, or a default that named
    // entropic.inspect, which concludes nothing.
    std::optional<std::vector<std::string>> allowed;
    if (tier_res_.get_tier_param != nullptr) {
        auto csv = tier_res_.get_tier_param(
            ctx.locked_tier, "allowed_tools", tier_res_.user_data);
        if (!csv.empty()) { allowed = split_csv(csv); }
    }
    // With none callable (configure refuses that; only a direct engine
    // caller reaches it), name the tools the tier has (gh#121).
    auto named = callable_concluding_tools(allowed);
    if (named.empty() && allowed) { named = *allowed; }
    std::string tools_hint;
    for (const auto& t : named) {
        tools_hint += (tools_hint.empty() ? "(" : ", ") + t;
    }
    tools_hint += tools_hint.empty() ? "" : ")";
    return owes_call
        ? "[SYSTEM] Your previous response contained no tool call. "
          "You must end every turn with exactly one tool call "
          + tools_hint + ". Make it an actual tool call, not as text or "
          "JSON in your reply. Retry."
        : std::string("[SYSTEM] Your previous response was empty: it gave "
          "no answer and made no tool call. Answer the user's last "
          "request, or call a tool. Retry.");
}

/**
 * @brief Retry, then fail, a turn that owes more than it delivered.
 *
 * P1-6 (2.0.6-rc16): a tier that requires explicit completion and made no
 * tool call. v2.14.6: ALSO a turn that delivered nothing at all — no
 * content, no tool call — whatever the tier's contract. test-e7 on E4B
 * ended a turn inside an unterminated thinking block and the engine
 * accepted the empty result as COMPLETE, so the lead never acted. Both
 * share one bounded allowance (max_consecutive_empty_turns, default 3);
 * when it runs out the turn FAILS with a reason naming which it was.
 *
 * @param ctx Loop context (metadata is mutated).
 * @param finish_reason Generation finish reason (for logging).
 * @param content The turn's visible content; non-empty means the forced
 *        retry may only call entropic.complete.
 * @return true if the turn was nudged or failed (caller returns).
 * @req REQ-LOOP-004
 * @version 2.14.6 [reviewed 2]
 */
bool AgentEngine::record_explicit_completion_failure(
    LoopContext& ctx, const std::string& finish_reason,
    const std::string& content) {
    const bool owes_call = tier_requires_explicit_completion(ctx.locked_tier);
    if (!owes_call && !content.empty()) {
        return false;
    }
    auto& retries = ctx.metadata["zero_tool_call_retries"];
    int n = retries.empty() ? 0 : std::atoi(retries.c_str());
    const int ceiling = empty_turn_ceiling(ctx.locked_tier);
    if (n >= ceiling) {
        ctx.metadata["failure_reason"] = owes_call
            ? "zero_tool_calls_with_explicit_completion"
            : (finish_reason == "error" ? "generation_failed"
                                        : "empty_response");
        ctx.metadata["failure_tier"] = ctx.locked_tier;
        logger->error("[DECISION] empty-turn allowance exhausted "
                      "(tier={}, n={}/{}, {}), failing turn", ctx.locked_tier,
                      n, ceiling, ctx.metadata["failure_reason"]);
        set_state(ctx, AgentState::ERROR);
        return true;
    }
    logger->info("[DECISION] tier '{}' {} turn {}/{} (finish_reason={}), "
                 "nudging", ctx.locked_tier,
                 owes_call ? "no-tool-call" : "empty", n + 1, ceiling,
                 finish_reason);
    // v2.14.6: the nudge only ASKED; a stalled model kept emitting
    // thinking-only turns. The retry for a tier that owes a call is forced.
    // A turn that already answered in prose may only conclude: its forced
    // retry is offered entropic.complete alone (e7 re-delegated instead).
    if (owes_call) {
        ctx.metadata["force_tool_call"] = content.empty() ? "1" : "complete";
    }
    Message correction;
    correction.role = "user";
    correction.content = empty_turn_nudge(ctx, owes_call);
    ctx.messages.push_back(std::move(correction));
    retries = std::to_string(n + 1);
    set_state(ctx, AgentState::EXECUTING);
    return true;
}

/**
 * @brief Check if a tier contractually requires explicit completion.
 *
 * Delegates to the TierResolutionInterface, falling back to false
 * when no resolver is wired (preserves legacy behavior in tests that
 * omit tier metadata).
 *
 * @param tier Tier name.
 * @return true if the tier's explicit_completion flag is set.
 * @req REQ-IDEN-001
 * @version 2.0.6-rc16.1
 */
bool AgentEngine::tier_requires_explicit_completion(
    const std::string& tier) const {
    if (tier_res_.get_tier_param == nullptr) { return false; }
    auto val = tier_res_.get_tier_param(
        tier, "explicit_completion", tier_res_.user_data);
    return val == "true" || val == "1";
}

/**
 * @brief Detect delegation cycles via ancestor chain check.
 *
 * Targets already present in delegation_ancestor_tiers or matching
 * the active locked_tier would re-enter an ancestor loop, which the
 * depth cap only catches after repeated waste. (P1-9, 2.0.6-rc16)
 *
 * @param ctx Loop context.
 * @param target Pending delegation target tier name.
 * @return true if target would close a cycle.
 * @req REQ-DELEG-001
 * @version 2.0.6-rc16
 */
bool AgentEngine::is_delegation_cycle(
    const LoopContext& ctx, const std::string& target) const {
    if (target == ctx.locked_tier) { return true; }
    for (const auto& anc : ctx.delegation_ancestor_tiers) {
        if (anc == target) { return true; }
    }
    return false;
}

/**
 * @brief gh#64: predicate for the consecutive-failure cap. See header.
 * @return true when the target matches the last failed delegation target
 *         and the consecutive-failure cap has been reached.
 * @req REQ-DELEG-001
 * @version 2.3.0
 */
bool AgentEngine::is_delegation_repeat_blocked(
    const LoopContext& ctx, const std::string& target) const {
    return target == ctx.last_failed_delegation_target
        && ctx.consecutive_failed_delegations
               >= loop_config_.max_consecutive_failed_delegations;
}

/**
 * @brief Key for the gh#187 per-pair counters.
 * @param target Target tier.
 * @param task Task text.
 * @return "target\ntask".
 * @utility
 * @version 2.14.7
 */
static std::string delegation_pair_key(const std::string& target,
                                       const std::string& task) {
    return target + "\n" + task;
}

/**
 * @brief gh#187: the earlier failure when this exact delegation keeps failing.
 * @return The latest failure summary at or past the cap; "" otherwise.
 * @req REQ-DELEG-001
 * @version 2.14.7
 */
std::string AgentEngine::delegation_pair_block_reason(
    const LoopContext& ctx, const std::string& target,
    const std::string& task) const {
    const auto key = delegation_pair_key(target, task);
    auto it = ctx.delegation_pair_failures.find(key);
    const bool blocked = it != ctx.delegation_pair_failures.end()
        && it->second >= loop_config_.max_consecutive_failed_delegations;
    auto why = ctx.delegation_pair_reasons.find(key);
    return (!blocked || why == ctx.delegation_pair_reasons.end())
        ? std::string{} : why->second;
}

/**
 * @brief Record a finished delegation for the gh#64 and gh#187 guards.
 * @req REQ-DELEG-001
 * @version 2.14.7
 */
void AgentEngine::record_delegation_outcome(
    LoopContext& ctx, const std::string& target, const std::string& task,
    const DelegationResult& result) const {
    const auto key = delegation_pair_key(target, task);
    if (result.success) {
        ctx.last_failed_delegation_target.clear();
        ctx.consecutive_failed_delegations = 0;
        ctx.delegation_pair_failures.erase(key);
        ctx.delegation_pair_reasons.erase(key);
        return;
    }
    ctx.consecutive_failed_delegations =
        target == ctx.last_failed_delegation_target
            ? ctx.consecutive_failed_delegations + 1 : 1;
    ctx.last_failed_delegation_target = target;
    ++ctx.delegation_pair_failures[key];
    ctx.delegation_pair_reasons[key] =
        result.summary.empty() ? std::string("(no summary)") : result.summary;
}

/**
 * @brief gh#68 fold logic — see header.
 * @return true when the completion summary was folded into a trailing
 *         empty assistant message; false when the tool result was not
 *         entropic.complete or the turn was not foldable.
 * @req REQ-LOOP-007
 * @version 2.3.7
 */
bool AgentEngine::fold_complete_into_assistant(
    LoopContext& ctx, const Message& tool_result_msg) const {
    auto tn_it = tool_result_msg.metadata.find("tool_name");
    bool is_complete = tn_it != tool_result_msg.metadata.end()
        && tn_it->second == "entropic.complete";
    if (!is_complete || ctx.messages.empty()) { return false; }
    auto& last = ctx.messages.back();
    auto sum_it = ctx.metadata.find("explicit_completion_summary");
    bool foldable = last.role == "assistant" && last.content.empty()
        && sum_it != ctx.metadata.end();
    if (!foldable) { return false; }
    last.content = sum_it->second;
    return true;
}

/**
 * @brief gh#35: idle accessor. See header.
 * @utility
 * @version 2.3.0
 */
int64_t AgentEngine::seconds_since_last_activity() const {
    auto last = last_activity_epoch_s_.load();
    if (last == 0) { return 0; }
    auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return now > last ? (now - last) : 0;
}

/**
 * @brief Check if loop should stop.
 * @param ctx Loop context.
 * @return true if termination condition met.
 * @req REQ-LOOP-002
 * @version 2.3.28
 */
bool AgentEngine::should_stop(const LoopContext& ctx) const {
    bool at_limit = ctx.metrics.iterations >= resolve_max_iterations(ctx)
                 || ctx.consecutive_duplicate_attempts >= 3;
    return is_terminal_state(ctx) || at_limit;
}

/**
 * @brief Terminal-state predicate (COMPLETE / ERROR / INTERRUPTED).
 *
 * Distinct from should_stop, which folds in iteration and duplicate
 * limits. Use this when a caller wants to honor a terminal state set
 * by a sibling tool call without also short-circuiting on budget.
 * gh#77 was filed against the prior absence of this guard in the
 * process_generation_result post-tool-results branch.
 *
 * @param ctx Loop context.
 * @return true if state is one of the three terminals.
 * @req REQ-LOOP-001
 * @version 2.3.28
 */
bool AgentEngine::is_terminal_state(const LoopContext& ctx) {
    return ctx.state == AgentState::COMPLETE
        || ctx.state == AgentState::ERROR
        || ctx.state == AgentState::INTERRUPTED;
}

/**
 * @brief Set agent state and fire callback.
 * @param ctx Loop context.
 * @param state New state.
 * @req REQ-LOOP-001
 * @req REQ-HOOK-002
 * @version 2.1.10
 */
void AgentEngine::set_state(LoopContext& ctx, AgentState state) {
    auto prev = ctx.state;
    ctx.state = state;
    logger->info("State: {}", agent_state_name(state));
    if (callbacks_.on_state_change != nullptr) {
        callbacks_.on_state_change(
            static_cast<int>(state), callbacks_.user_data);
    }
    // Persistent slot (gh#40 fallout, v2.1.10): the streaming entry
    // points overwrite callbacks_ via set_callbacks(), so the legacy
    // on_state_change is silent for streaming runs. The persistent
    // slot is unaffected by that shuffle.
    if (state_observer_ != nullptr) {
        state_observer_(static_cast<int>(state), state_observer_data_);
    }

    // Hook: ON_STATE_CHANGE (v1.9.1)
    {
        std::string json = "{\"previous\":\""
            + std::string(agent_state_name(prev))
            + "\",\"current\":\""
            + std::string(agent_state_name(state)) + "\"}";
        fire_hook_info(hooks_, ENTROPIC_HOOK_ON_STATE_CHANGE, json.c_str());
    }

    // Hook: ON_ERROR when entering ERROR state (v1.9.1)
    if (state == AgentState::ERROR) {
        std::string json = "{\"error_code\":\"STATE_ERROR\""
            ",\"iteration\":"
            + std::to_string(ctx.metrics.iterations)
            + ",\"consecutive\":" + std::to_string(ctx.consecutive_errors)
            + "}";
        fire_hook_info(hooks_, ENTROPIC_HOOK_ON_ERROR, json.c_str());
    }
}

/**
 * @brief Interrupt the running loop.
 *
 * Callable from any thread and polled per-token on the generation
 * path, so interrupt() runs many times for a single Ctrl+C. Log only
 * on the 0→1 transition to avoid flooding the session log.
 * (P1-4, 2.0.6-rc16)
 *
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
void AgentEngine::interrupt() {
    // gh#158 (v2.13.0): `interrupt()` means EVERY run on this handle and
    // keeps that meaning. Each in-flight run carries its own token now, so
    // the handle-wide flag alone would not reach a run that started before
    // it was set and polls its own. Fan out explicitly.
    {
        std::lock_guard<std::mutex> guard(runs_mutex_);
        for (auto& [key, run] : active_runs_) {
            (void)key;
            run->interrupt.store(true, std::memory_order_release);
        }
    }
    if (!interrupt_flag_.exchange(true)) {
        logger->info("Engine interrupted");
        // P1-10: propagate to external MCP transports so in-flight
        // tool calls abort alongside the generation loop. This is the
        // handle-wide latch and stays handle-wide: `interrupt_session`
        // deliberately does NOT fire it (see its declaration).
        if (external_interrupt_cb_ != nullptr) {
            external_interrupt_cb_(external_interrupt_data_);
        }
    }
    pause_flag_.store(false);
}

/**
 * @brief Whether the run on THIS thread should stop (gh#158).
 *
 * The handle-wide flag ("all runs") OR this run's own token ("that one").
 * Pre-gh#158 every poll site read the handle flag directly, which was
 * correct only because a handle ran one turn at a time.
 *
 * @return true when the current run is interrupted.
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::run_interrupted() const {
    return interrupt_flag_.load() || current_run_cancelled();
}

/**
 * @brief Register external transport interrupt callback.
 *
 * Facade wires this to ServerManager::interrupt_external_tools so
 * AgentEngine::interrupt() unwinds tool dispatches within ~100ms.
 * (P1-10, 2.0.6-rc16)
 *
 * @param cb Callback (nullable).
 * @param user_data Forwarded to cb.
 * @req REQ-LOOP-006
 * @version 2.0.6-rc16
 */
void AgentEngine::set_external_interrupt(void (*cb)(void*),
                                         void* user_data) {
    external_interrupt_cb_ = cb;
    external_interrupt_data_ = user_data;
}

/**
 * @brief Register external transport interrupt-release callback.
 *
 * Facade wires this to ServerManager::clear_external_tool_interrupts so
 * AgentEngine::reset_interrupt() releases what interrupt() suppressed.
 * (gh#150)
 *
 * @param cb Callback (nullable).
 * @param user_data Forwarded to cb.
 * @req REQ-LOOP-006
 * @version 2.12.1
 */
void AgentEngine::set_external_reset(void (*cb)(void*),
                                     void* user_data) {
    external_reset_cb_ = cb;
    external_reset_data_ = user_data;
}

/**
 * @brief Reset interrupt flag.
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
void AgentEngine::reset_interrupt() {
    interrupt_flag_.store(false);
    // gh#158: a run's own token is what its decode and its MCP transport
    // poll, so clearing only the handle flag would leave a re-used run
    // state latched — the same shape of bug gh#150 fixed one layer up.
    if (auto run = this_thread_run()) {
        run->interrupt.store(false, std::memory_order_release);
    }
    // gh#150: an interrupt is scoped to a RUN, not to the process. This
    // used to clear the engine's flag and stop, leaving every external
    // MCP transport latched shut with no path in the tree that could
    // reopen it — so the first Ctrl+C, or the first bridge client to
    // disconnect, silently disabled external tools until restart.
    if (external_reset_cb_ != nullptr) {
        external_reset_cb_(external_reset_data_);
    }
}

/**
 * @brief Pause generation.
 * @req REQ-LOOP-006
 * @version 1.8.4
 */
void AgentEngine::pause() {
    logger->info("Engine paused");
    pause_flag_.store(true);
}

/**
 * @brief Cancel pause and interrupt.
 * @req REQ-LOOP-006
 * @version 1.8.4
 */
void AgentEngine::cancel_pause() {
    logger->info("Pause cancelled, interrupting");
    pause_flag_.store(false);
    interrupt_flag_.store(true);
}

/**
 * @brief Get context usage.
 * @param messages Message list.
 * @return (tokens_used, max_tokens).
 * @req REQ-COMPACT-001
 * @version 1.8.4
 */
std::pair<int, int> AgentEngine::context_usage(
    const std::vector<Message>& messages) const {
    int used = token_counter_.count_messages(messages);
    return {used, token_counter_.max_tokens};
}

/**
 * @brief The key a loop's anchors live under (gh#177, v2.14.8).
 * @param ctx Loop context.
 * @return The child's own state scope, else the session key.
 * @utility
 * @version 2.14.8
 */
static const std::string& anchor_scope(const LoopContext& ctx) {
    return ctx.state_scope.empty() ? ctx.session_key : ctx.state_scope;
}

/**
 * @brief Reinject all cached context anchors.
 *
 * gh#158 (v2.13.0): iterates a SNAPSHOT taken under `anchors_mutex_`, not
 * the live map. Two reasons, and both are required. A concurrent run's
 * `context_anchor` directive inserts into the map, and an insert that
 * rehashes invalidates the iterators this loop is holding. And `dir_anchor`
 * — which this calls per entry — takes the same mutex, so holding it across
 * the loop would self-deadlock on a non-recursive lock.
 *
 * v2.14.7: only THIS session's anchors. The map was handle-wide, so one
 * session's todo anchor reached every other session's turn.
 *
 * @param ctx Loop context.
 * @req REQ-COMPACT-002
 * @version 2.14.8
 */
void AgentEngine::reinject_context_anchors(LoopContext& ctx) {
    std::unordered_map<std::string, std::string> snapshot;
    {
        std::lock_guard<std::mutex> guard(anchors_mutex_);
        auto it = context_anchors_.find(anchor_scope(ctx));
        if (it != context_anchors_.end()) { snapshot = it->second; }
    }
    for (const auto& [key, content] : snapshot) {
        ContextAnchorDirective d(key, content);
        DirectiveResult r;
        dir_anchor(ctx, d, r);
    }
}

// ── Directive handler registration ───────────────────────

/**
 * @brief Register all 11 directive handlers.
 * @utility
 * @version 1.8.4
 */
void AgentEngine::register_directive_handlers() {
    auto reg = [this](entropic_directive_type_t t, auto fn) {
        directive_processor_.register_handler(t,
            [this, fn](LoopContext& c, const Directive& d,
                       DirectiveResult& r) {
                (this->*fn)(c, d, r);
            });
    };
    reg(ENTROPIC_DIRECTIVE_STOP_PROCESSING, &AgentEngine::dir_stop);
    reg(ENTROPIC_DIRECTIVE_TIER_CHANGE,     &AgentEngine::dir_tier_change);
    reg(ENTROPIC_DIRECTIVE_DELEGATE,        &AgentEngine::dir_delegate);
    reg(ENTROPIC_DIRECTIVE_PIPELINE,        &AgentEngine::dir_pipeline);
    reg(ENTROPIC_DIRECTIVE_COMPLETE,        &AgentEngine::dir_complete);
    reg(ENTROPIC_DIRECTIVE_CLEAR_SELF_TODOS,&AgentEngine::dir_clear_todos);
    reg(ENTROPIC_DIRECTIVE_INJECT_CONTEXT,  &AgentEngine::dir_inject);
    reg(ENTROPIC_DIRECTIVE_PRUNE_MESSAGES,  &AgentEngine::dir_prune);
    reg(ENTROPIC_DIRECTIVE_CONTEXT_ANCHOR,  &AgentEngine::dir_anchor);
    reg(ENTROPIC_DIRECTIVE_PHASE_CHANGE,    &AgentEngine::dir_phase);
    reg(ENTROPIC_DIRECTIVE_NOTIFY_PRESENTER,&AgentEngine::dir_notify);
}

// ── Directive handlers ───────────────────────────────────

/**
 * @brief Handle stop_processing directive.
 * @req REQ-MCP-024
 * @version 1.8.4
 */
void AgentEngine::dir_stop(
    LoopContext&, const Directive&, DirectiveResult& r) {
    logger->info("[DIRECTIVE] stop_processing");
    r.stop_processing = true;
}

/**
 * @brief Handle tier_change directive.
 *
 * v2.14.8 (gh#185): re-applies the new tier's identity loop limits.
 *
 * @req REQ-IDEN-003
 * @version 2.14.8
 */
void AgentEngine::dir_tier_change(
    LoopContext& ctx, const Directive& d, DirectiveResult& r) {
    const auto& tc = static_cast<const TierChangeDirective&>(d);
    ctx.locked_tier = tc.tier;
    r.tier_changed = true;
    logger->info("[DIRECTIVE] tier_change: {}", tc.tier);
    sync_identity_overrides(ctx);  // gh#185: re-scope the loop limits
}

/**
 * @brief Handle delegate directive (store pending).
 * @req REQ-DELEG-002
 * @version 2.13.0
 */
void AgentEngine::dir_delegate(
    LoopContext& ctx, const Directive& d, DirectiveResult& r) {
    const auto& dl = static_cast<const DelegateDirective&>(d);
    ctx.pending_delegation = PendingDelegation{
        dl.target, dl.task, dl.max_turns,
        dl.resume_from_delegation_id,
        dl.context,            // gh#162 (v2.13.0)
        dl.resume_by_target};  // gh#162 (v2.13.0)
    r.stop_processing = true;
    if (dl.resume_from_delegation_id.empty()) {
        logger->info("[DIRECTIVE] delegate: target={} task='{}'",
                     dl.target, dl.task);
    } else {
        // gh#32 (v2.1.6): target will be resolved from storage later.
        logger->info("[DIRECTIVE] resume_delegation: id={} task='{}'",
                     dl.resume_from_delegation_id, dl.task);
    }
}

/**
 * @brief Handle pipeline directive (store pending).
 * @req REQ-DELEG-004
 * @version 2.13.0
 */
void AgentEngine::dir_pipeline(
    LoopContext& ctx, const Directive& d, DirectiveResult& r) {
    const auto& pl = static_cast<const PipelineDirective&>(d);
    ctx.pending_pipeline = PendingPipeline{pl.stages, pl.task, pl.context};
    r.stop_processing = true;
    logger->info("[DIRECTIVE] pipeline: {} stages", pl.stages.size());
}

/**
 * @brief Handle complete directive.
 *
 * Issue #10 (v2.1.4): also persists coverage_gap / gap_description /
 * suggested_files into ctx.metadata so DelegationManager can hoist
 * them onto the typed DelegationResult that flows back to the parent.
 *
 * @req REQ-HOOK-002
 * @req REQ-DELEG-003
 * @version 2.1.4
 */
void AgentEngine::dir_complete(
    LoopContext& ctx, const Directive& d, DirectiveResult& r) {
    const auto& cd = static_cast<const CompleteDirective&>(d);

    // P1-5 follow-up (2.0.6-rc16.2): signal validating phase so async
    // subscribers can progress queued/running/running:<tier> → validating.
    auto prior_state = ctx.state;
    set_state(ctx, AgentState::VERIFYING);

    // Fire ON_COMPLETE pre-hook — application can validate/reject
    if (fire_complete_hook(cd.summary, ctx)) {
        logger->info("[DIRECTIVE] complete REJECTED by hook → revising");
        // Revision path: inform subscribers the validator is rewriting.
        ctx.metadata["validator_phase"] = "revising";
        set_state(ctx, prior_state);
        r.stop_processing = false;  // don't stop — model should retry
        return;
    }

    ctx.metadata["explicit_completion_summary"] = cd.summary;
    // Issue #10 (v2.1.4): persist coverage_gap signal in metadata so
    // delegation.cpp::build_child_result can hoist it onto the
    // DelegationResult that flows back to the parent. The metadata
    // path is the only channel that survives between the child loop
    // (which sees the directive) and the parent's
    // finalize_delegation_result (which reads the result).
    if (cd.coverage_gap) {
        ctx.metadata["coverage_gap"] = "true";
        ctx.metadata["gap_description"] = cd.gap_description;
        nlohmann::json files_arr = cd.suggested_files;
        ctx.metadata["suggested_files_json"] = files_arr.dump();
    }
    set_state(ctx, AgentState::COMPLETE);
    r.stop_processing = true;
    logger->info("[DIRECTIVE] complete coverage_gap={}",
                 cd.coverage_gap);
}

/**
 * @brief Handle clear_self_todos directive (no-op).
 * @req REQ-MCP-024
 * @version 1.8.4
 */
void AgentEngine::dir_clear_todos(
    LoopContext&, const Directive&, DirectiveResult&) {
    logger->debug("[DIRECTIVE] clear_self_todos (no-op)");
}

/**
 * @brief Handle inject_context directive.
 * @req REQ-MCP-024
 * @version 1.8.4
 */
void AgentEngine::dir_inject(
    LoopContext&, const Directive& d, DirectiveResult& r) {
    const auto& ic = static_cast<const InjectContextDirective&>(d);
    if (!ic.content.empty()) {
        Message msg;
        msg.role = ic.role;
        msg.content = ic.content;
        r.injected_messages.push_back(std::move(msg));
        logger->info("[DIRECTIVE] inject_context");
    }
}

/**
 * @brief Handle prune_messages directive.
 * @req REQ-COMPACT-002
 * @version 1.8.4
 */
void AgentEngine::dir_prune(
    LoopContext& ctx, const Directive& d, DirectiveResult&) {
    const auto& pm = static_cast<const PruneMessagesDirective&>(d);
    auto [pruned, freed] = context_manager_.prune_tool_results(
        ctx, pm.keep_recent);
    logger->info("[DIRECTIVE] prune: {} results, {} chars", pruned, freed);
}

/**
 * @brief Handle context_anchor directive.
 *
 * gh#158 (v2.13.0): `context_anchors_` is handle-wide and mutated from
 * inside the loop, so two concurrent runs both emitting an anchor directive
 * raced on the map. The lock is held for the map operation only — never
 * across `remove_anchor_messages`, which walks the run's own messages.
 *
 * v2.14.7: stored under the run's session key (see reinject_context_anchors).
 *
 * @req REQ-COMPACT-002
 * @version 2.14.8
 */
void AgentEngine::dir_anchor(
    LoopContext& ctx, const Directive& d, DirectiveResult&) {
    const auto& ca = static_cast<const ContextAnchorDirective&>(d);
    if (ca.content.empty()) {
        {
            std::lock_guard<std::mutex> guard(anchors_mutex_);
            context_anchors_[anchor_scope(ctx)].erase(ca.key);
        }
        remove_anchor_messages(ctx, ca.key);
        logger->info("Removed anchor: {}", ca.key);
        return;
    }
    {
        std::lock_guard<std::mutex> guard(anchors_mutex_);
        context_anchors_[anchor_scope(ctx)][ca.key] = ca.content;
    }
    remove_anchor_messages(ctx, ca.key);
    Message anchor;
    anchor.role = "user";
    anchor.content = ca.content;
    anchor.metadata["is_context_anchor"] = "true";
    anchor.metadata["anchor_key"] = ca.key;
    ctx.messages.push_back(std::move(anchor));
    logger->info("Updated anchor: {}", ca.key);
}

/**
 * @brief Handle phase_change directive.
 *
 * v2.14.8 (gh#255): the phase must be "default" or one the locked tier
 * declares; ResponseGenerator applies it to every later generation. An
 * undeclared phase is refused rather than set, because a set but unknown
 * phase would silently change nothing.
 *
 * @req REQ-IDEN-004
 * @version 2.14.8
 */
void AgentEngine::dir_phase(
    LoopContext& ctx, const Directive& d, DirectiveResult& result) {
    const auto& pc = static_cast<const PhaseChangeDirective&>(d);
    bool known = pc.phase == "default"
              || resolve_phase(ctx.locked_tier, pc.phase).has_value();
    if (!known) {
        refuse_phase_change(ctx, pc.phase, result);
        return;
    }
    logger->info("[DIRECTIVE] phase_change: tier '{}' {} -> {}",
                 ctx.locked_tier, ctx.active_phase, pc.phase);
    ctx.active_phase = pc.phase;
}

/**
 * @brief Refuse a phase the locked tier does not declare (gh#255).
 * @param ctx Loop context.
 * @param phase Requested phase.
 * @param result Directive result (receives the message).
 * @req REQ-IDEN-004
 * @version 2.14.8
 */
void AgentEngine::refuse_phase_change(const LoopContext& ctx,
                                      const std::string& phase,
                                      DirectiveResult& result) const {
    auto names = declared_phases(ctx.locked_tier);
    std::string list;
    for (const auto& n : names) { list += (list.empty() ? "" : ", ") + n; }
    if (list.empty()) { list = "default (none declared)"; }
    logger->error("[DIRECTIVE] phase_change refused: tier '{}' does not "
                  "declare phase '{}' (declared: {}); '{}' stays active",
                  ctx.locked_tier, phase, list, ctx.active_phase);
    Message m;
    m.role = "user";
    m.content = "[PHASE] phase '" + phase + "' is not declared for tier '"
              + ctx.locked_tier + "'. Declared phases: " + list
              + ". The active phase is still '" + ctx.active_phase + "'.";
    result.injected_messages.push_back(std::move(m));
}

/**
 * @brief Handle notify_presenter directive.
 * @req REQ-MCP-024
 * @version 1.8.4
 */
void AgentEngine::dir_notify(
    LoopContext&, const Directive& d, DirectiveResult&) {
    const auto& np = static_cast<const NotifyPresenterDirective&>(d);
    if (callbacks_.on_presenter_notify != nullptr) {
        callbacks_.on_presenter_notify(
            np.key.c_str(), np.data_json.c_str(),
            callbacks_.user_data);
    }
}

// ── Tool call parsing (v1.8.5) ───────────────────────────

/**
 * @brief Parse tool calls from raw model output.
 * @param raw_content Raw model output.
 * @return (cleaned content, parsed tool calls).
 * @utility
 * @version 1.8.5
 */
/**
 * @brief Build one ToolCall from a parsed JSON object.
 * @param obj JSON object with "name" and optional "arguments".
 * @param tc_str Original JSON string (used in id hash).
 * @return Populated ToolCall.
 * @utility
 * @version 2.0.2
 */
static ToolCall build_tool_call_from_json(
    const nlohmann::json& obj, const std::string& tc_str) {
    ToolCall tc;
    tc.name = obj.value("name", "");
    tc.id = "tc-" + std::to_string(
        std::hash<std::string>{}(tc.name + tc_str) & 0xFFFF);
    if (obj.contains("arguments") && obj["arguments"].is_object()) {
        tc.arguments_json = obj["arguments"].dump();
        for (auto& [k, v] : obj["arguments"].items()) {
            tc.arguments[k] = v.is_string()
                ? v.get<std::string>() : v.dump();
        }
    }
    return tc;
}

/**
 * @brief Decode a JSON tool-calls array string into ToolCall vector.
 * @param tc_str JSON array string ("[]" or "" yields empty result).
 * @return Parsed ToolCall vector (empty on parse failure or empty input).
 * @utility
 * @version 2.0.2
 */
static std::vector<ToolCall> decode_tool_calls_json(
    const std::string& tc_str) {
    std::vector<ToolCall> calls;
    if (tc_str == "[]" || tc_str.empty()) { return calls; }
    auto arr = nlohmann::json::parse(tc_str, nullptr, false);
    if (!arr.is_array()) { return calls; }
    for (const auto& obj : arr) {
        calls.push_back(build_tool_call_from_json(obj, tc_str));
    }
    return calls;
}

/**
 * @brief Parse tool calls from raw model output via adapter.
 *
 * Delegates raw extraction to the adapter's parse_tool_calls callback,
 * then fully parses the resulting JSON array into individual ToolCall
 * objects with populated name, id, and arguments fields.
 *
 * @param raw_content Raw model output string.
 * @return Pair of (cleaned content, fully-parsed tool call vector), both
 *         guaranteed valid UTF-8 (gh#111 sanitize boundary).
 * @req REQ-LOOP-003
 * @version 2.9.8
 */
std::pair<std::string, std::vector<ToolCall>>
AgentEngine::parse_tool_calls(const std::string& raw_content) {
    if (inference_.parse_tool_calls == nullptr) {
        return {raw_content, {}};
    }

    char* cleaned = nullptr;
    char* tc_json = nullptr;
    int rc = inference_.parse_tool_calls(
        raw_content.c_str(), &cleaned, &tc_json,
        inference_.adapter_data);

    // gh#111 (v2.9.8): the tool-call parse callback is a SEPARATE inbound
    // boundary from response_generator's content sanitize. The backend derives
    // both `*cleaned` and `*tool_calls_json` from its own parse of the RAW
    // generation (common_chat / adapter parse_response), so a split multi-byte
    // UTF-8 codepoint — routine under MTP speculative decode — arrives here as
    // invalid bytes EVEN THOUGH result.content was already sanitized upstream
    // (response_generator.cpp:470). Both outputs cross into engine-owned state
    // at this one function:
    //   cleaned_str -> assistant Message.content -> (delegation) extract_summary
    //                  fallback -> DelegationResult.summary
    //                  -> fire_delegate_complete_hook j.dump()  [the gh#111 throw]
    //   tc_str      -> decode_tool_calls_json -> build_tool_call_from_json
    //                  obj["arguments"].dump() + CompleteTool result.dump()
    // v2.9.7 patched only the plugin-revised (out!=null) hook branches, which
    // never run on the headless path — so the raw summary still reached the
    // dump. Sanitize BOTH channels at this single boundary (the tool-call-channel
    // sibling of the content sanitize) so no downstream nlohmann::json::dump()
    // can throw type_error.316. (gh#3 recurrence.)
    std::string cleaned_str =
        mcp::sanitize_utf8(cleaned ? cleaned : raw_content);
    std::string tc_str = mcp::sanitize_utf8(tc_json ? tc_json : "[]");

    if (inference_.free_fn != nullptr) {
        if (cleaned != nullptr) { inference_.free_fn(cleaned); }
        if (tc_json != nullptr) { inference_.free_fn(tc_json); }
    }

    if (rc != 0) { return {cleaned_str, {}}; }
    auto calls = decode_tool_calls_json(tc_str);
    if (!calls.empty()) {
        logger->info("Parsed tool calls from model output");
    }
    return {cleaned_str, std::move(calls)};
}

/**
 * @brief gh#88 de-fang logic — see header.
 * @req REQ-LOOP-007
 * @version 2.7.1
 */
void AgentEngine::defang_meta_action_envelope(Message& msg) const {
    auto tn = msg.metadata.find("tool_name");
    bool is_meta = tn != msg.metadata.end()
        && tn->second.rfind("entropic.", 0) == 0;
    if (!is_meta) { return; }
    auto j = nlohmann::json::parse(msg.content, nullptr, false);
    bool is_envelope = j.is_object() && j.contains("action")
        && j["action"].is_string();
    if (!is_envelope) { return; }
    msg.content = "(engine: " + j["action"].get<std::string>()
        + " directive accepted)";
}

/**
 * @brief Whether a tool result is an entropic.complete the hook rejected.
 *
 * dir_complete leaves the state short of COMPLETE when the ON_COMPLETE
 * hook rejects, so a complete result seen after the calls ran while the
 * loop is not complete is a rejection (v2.14.7).
 *
 * @param ctx Loop context, after the calls ran.
 * @param msg Tool-result message.
 * @return true for a rejected completion's result.
 * @utility
 * @version 2.14.7
 */
static bool is_rejected_completion(const LoopContext& ctx,
                                   const Message& msg) {
    auto tn = msg.metadata.find("tool_name");
    return tn != msg.metadata.end() && tn->second == "entropic.complete"
        && ctx.state != AgentState::COMPLETE;
}

/**
 * @brief Whether a tool result counts as progress (gh#84, v2.5.1).
 * @param msg Tool-result message.
 * @return true for result_kind ok / ok_empty.
 * @utility
 * @version 2.14.7
 */
static bool is_progress_result(const Message& msg) {
    auto it = msg.metadata.find("result_kind");
    return it != msg.metadata.end()
        && (it->second == "ok" || it->second == "ok_empty");
}

/**
 * @brief Shape one tool result for the transcript (v2.14.7).
 * @param engine Engine (for the fold and the envelope de-fang).
 * @param ctx Loop context.
 * @param msg Tool-result message (content may be rewritten).
 * @return false when the result was folded into the assistant message and
 *         must not be shown on its own.
 * @utility
 * @version 2.14.7
 */
static bool shape_tool_result(AgentEngine& engine, LoopContext& ctx,
                              Message& msg) {
    bool show = true;
    if (is_rejected_completion(ctx, msg)) {
        msg.content = "(engine: entropic.complete was rejected by the host's "
                      "review; the turn is not finished. Revise using its "
                      "feedback, then call entropic.complete again.)";
    } else if (engine.fold_complete_into_assistant(ctx, msg)) {
        show = false;  // gh#68: folded; no JSON user message
    } else {
        engine.defang_meta_action_envelope(msg);  // gh#88
    }
    return show;
}

/**
 * @brief Insert @p items into @p messages at @p pos (clamped to the end).
 * @param messages Transcript (mutated).
 * @param pos Insertion index.
 * @param items Messages to insert, in order.
 * @utility
 * @version 2.14.7
 */
static void insert_at(std::vector<Message>& messages, size_t pos,
                      std::vector<Message> items) {
    auto at = messages.begin()
        + static_cast<std::ptrdiff_t>(std::min(pos, messages.size()));
    messages.insert(at, std::make_move_iterator(items.begin()),
                    std::make_move_iterator(items.end()));
}

/**
 * @brief Process tool call results and directives.
 *
 * v2.14.7: a rejected completion's result says so, where it was relabelled
 * "(engine: complete directive accepted)". The results are also inserted
 * where the calls left the transcript, ahead of anything a directive added
 * while they ran (the ON_COMPLETE feedback), so each result stays next to
 * its call and the feedback follows the rejection it explains.
 *
 * @param ctx Loop context.
 * @param tool_calls Parsed tool calls.
 * @return True if any tool genuinely executed (gh#84, v2.5.1).
 * @req REQ-LOOP-003
 * @req REQ-LOOP-007
 * @version 2.14.7
 */
bool AgentEngine::process_tool_results(
    LoopContext& ctx,
    const std::vector<ToolCall>& tool_calls) {
    set_state(ctx, AgentState::WAITING_TOOL);
    const size_t before = ctx.messages.size();

    auto results = tool_exec_.process_tool_calls(
        ctx, tool_calls, tool_exec_.user_data);

    logger->info("[TOOLS] {} call(s) -> {} result message(s)",
                 tool_calls.size(), results.size());

    // gh#84 (v2.5.1): "progress" = at least one tool genuinely
    // executed (result_kind ok / ok_empty), not merely parsed. The
    // thinking budget resets only on progress so a duplicate/rejected
    // -spam spiral (rejected_duplicate, rejected_schema, anti-spiral)
    // can no longer keep its budget perpetually fresh.
    bool made_progress = false;
    std::vector<Message> shown;
    for (auto& msg : results) {
        made_progress = made_progress || is_progress_result(msg);
        if (shape_tool_result(*this, ctx, msg)) {
            shown.push_back(std::move(msg));
        }
    }
    insert_at(ctx.messages, before, std::move(shown));

    ctx.has_pending_tool_results = true;
    // Don't overwrite terminal states set by directive handlers
    if (!is_terminal_state(ctx)) {
        set_state(ctx, AgentState::EXECUTING);
    }
    return made_progress;
}

// ── Anchor helper ────────────────────────────────────────

/**
 * @brief Remove messages with a specific anchor key.
 * @param ctx Loop context.
 * @param key Anchor key to remove.
 * @req REQ-COMPACT-002
 * @version 1.8.4
 */
static void remove_anchor_messages(LoopContext& ctx,
                                    const std::string& key) {
    auto& msgs = ctx.messages;
    msgs.erase(
        std::remove_if(msgs.begin(), msgs.end(),
            [&key](const Message& m) {
                auto it = m.metadata.find("anchor_key");
                return it != m.metadata.end() && it->second == key;
            }),
        msgs.end());
}

// ── Hook helpers (v1.9.1) ────────────────────────────────

/**
 * @brief Fire a pre-hook, returning true if cancelled.
 * @param point Hook point.
 * @param iteration Current iteration.
 * @return true if cancelled.
 * @req REQ-HOOK-002
 * @req REQ-LOOP-003
 * @version 1.9.1
 */
bool AgentEngine::fire_pre_hook(
    entropic_hook_point_t point, int iteration) {
    if (hooks_.fire_pre == nullptr) {
        return false;
    }
    std::string json = "{\"iteration\":"
        + std::to_string(iteration) + "}";
    char* modified = nullptr;
    int rc = hooks_.fire_pre(hooks_.registry,
        point, json.c_str(), &modified);
    free(modified);
    return rc != 0;
}

/**
 * @brief 256-entry table mapping bytes to JSON escape sequences.
 *
 * Non-null entries replace the input byte with the escape string.
 * Null entries pass the byte through unchanged.
 *
 * @return Reference to static lookup table.
 * @utility
 * @version 2.0.7
 */
static const std::array<const char*, 256>& json_escape_table() {
    static const auto tbl = []() {
        std::array<const char*, 256> t{};
        t[static_cast<unsigned char>('"')]  = "\\\"";
        t[static_cast<unsigned char>('\\')] = "\\\\";
        t[static_cast<unsigned char>('\n')] = "\\n";
        t[static_cast<unsigned char>('\r')] = "\\r";
        t[static_cast<unsigned char>('\t')] = "\\t";
        return t;
    }();
    return tbl;
}

/**
 * @brief JSON-escape a string (no surrounding quotes).
 * @param s Raw string.
 * @return Escaped string safe for JSON embedding.
 * @utility
 * @version 2.0.7
 */
static std::string json_escape_engine(const std::string& s) {
    const auto& tbl = json_escape_table();
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        const char* esc = tbl[static_cast<unsigned char>(c)];
        if (esc) { out += esc; }
        else     { out += c; }
    }
    return out;
}

/**
 * @brief Build tool call manifest from conversation messages.
 *
 * Scans for messages with metadata["tool_name"] (tool results stored
 * by ToolExecutor) and builds a human-readable summary line per call.
 *
 * @param messages Conversation messages.
 * @return Manifest string, empty if no tool calls.
 * @req REQ-HOOK-002
 * @version 2.1.3
 */
static std::string build_tool_manifest(
    const std::vector<Message>& messages) {
    std::string manifest;
    for (const auto& msg : messages) {
        auto it = msg.metadata.find("tool_name");
        if (it == msg.metadata.end() || it->second.empty()) {
            continue;
        }
        // Issue #5 (v2.1.3): when prune has stubbed this message, the
        // original (pre-stub) content size is preserved in
        // metadata["original_content"]. Report the real size so the
        // validator sees accurate evidence sizes instead of the stub
        // length (which is always ~50 chars regardless of original).
        auto orig = msg.metadata.find("original_content");
        size_t real_size = (orig != msg.metadata.end())
                         ? orig->second.size()
                         : msg.content.size();
        manifest += "- " + it->second
            + " \xe2\x86\x92 " + std::to_string(real_size)
            + " chars\n";
    }
    return manifest;
}

/**
 * @brief Format one tool-result message for the evidence block.
 * @param msg Tool-result message.
 * @param chars_per_result Per-result truncation budget.
 * @return Formatted "## <tool> [iter N]\n<src|truncated>\n\n" entry.
 * @utility
 * @version 2.3.7
 */
static std::string format_tool_evidence_entry(const Message& msg,
                                              size_t chars_per_result) {
    auto orig = msg.metadata.find("original_content");
    const std::string& src = (orig != msg.metadata.end())
                           ? orig->second
                           : msg.content;
    auto iter = msg.metadata.find("added_at_iteration");
    std::string out = "## ";
    out += msg.metadata.at("tool_name");
    if (iter != msg.metadata.end()) {
        out += " [iter " + iter->second + "]";
    }
    out += "\n";
    if (src.size() <= chars_per_result) {
        out += src;
    } else {
        out += src.substr(0, chars_per_result);
        out += "\n[... truncated, "
             + std::to_string(src.size() - chars_per_result)
             + " more chars]";
    }
    out += "\n\n";
    return out;
}

/**
 * @brief Build un-pruned tool-result evidence for the validator.
 *
 * Issue #5 (v2.1.3): the validator's critique prompt previously
 * received only a manifest (tool name + result size). For long
 * delegations whose tool results had been pruned, the validator had
 * no way to verify ``file:line`` citations against actual evidence
 * — and false-flagged valid citations as hallucinated. This builds
 * a separate evidence block that surfaces the un-pruned content (or
 * the still-live content for un-pruned messages), bounded so the
 * critique prompt doesn't blow up on a long delegation:
 *
 *   - Most-recent ``max_results`` tool-result messages only
 *   - Each entry truncated to ``chars_per_result`` characters
 *   - Older messages aggregated into a tail "(N earlier results
 *     elided)" line so the validator knows evidence is bounded
 *
 * Format is human-readable (mirrors ``build_tool_manifest``) since
 * it lands in a critique prompt consumed by the model.
 *
 * @param messages Conversation messages.
 * @param max_results Most-recent N tool-result messages to include.
 * @param chars_per_result Per-result truncation budget.
 * @return Evidence block, empty if no tool results in messages.
 * @req REQ-HOOK-002
 * @version 2.3.7
 */
static std::string build_tool_evidence(
    const std::vector<Message>& messages,
    size_t max_results,
    size_t chars_per_result) {
    std::vector<const Message*> tool_msgs;
    for (const auto& msg : messages) {
        auto it = msg.metadata.find("tool_name");
        if (it == msg.metadata.end() || it->second.empty()) {
            continue;
        }
        tool_msgs.push_back(&msg);
    }
    if (tool_msgs.empty()) { return {}; }

    size_t elided = (tool_msgs.size() > max_results)
                  ? (tool_msgs.size() - max_results) : 0;
    size_t start = elided;
    std::string out;
    if (elided > 0) {
        out += "(" + std::to_string(elided)
             + " earlier tool results elided for length)\n";
    }
    for (size_t i = start; i < tool_msgs.size(); ++i) {
        out += format_tool_evidence_entry(*tool_msgs[i], chars_per_result);
    }
    return out;
}

/**
 * @brief Append executor history (if any) to the tool manifest.
 *
 * Enriches the validator revision prompt with iteration numbers and
 * elapsed times pulled from ToolExecutor's ToolCallHistory ring
 * buffer via the ToolExecutionInterface::history_json callback.
 * (P1-11, 2.0.6-rc16)
 *
 * @param base Existing manifest from messages.
 * @param tool_exec Tool execution interface.
 * @return Enriched manifest (base + history lines if available).
 * @utility
 * @version 2.0.6-rc16
 */
static std::string enrich_manifest_with_history(
    const std::string& base,
    const ToolExecutionInterface& tool_exec) {
    if (tool_exec.history_json == nullptr) { return base; }
    char* js = tool_exec.history_json(20, tool_exec.user_data);
    if (js == nullptr) { return base; }
    std::string out = base + "prior-iteration history: " + js + "\n";
    if (tool_exec.free_fn != nullptr) { tool_exec.free_fn(js); }
    return out;
}

/**
 * @brief Extract the first system message content from messages.
 * @param messages Conversation messages.
 * @return System prompt text, or empty string if none found.
 * @utility
 * @version 2.0.7
 */
static std::string extract_system_prompt(
    const std::vector<Message>& messages) {
    for (const auto& msg : messages) {
        if (msg.role == "system") { return msg.content; }
    }
    return {};
}

/**
 * @brief Fire POST_GENERATE hook with full context.
 *
 * Builds context JSON including content, tier, tool call manifest
 * (tool names + result sizes from messages), and the tier's system
 * prompt. The constitutional validator uses these to distinguish
 * grounded responses from ungrounded ones and to preserve identity
 * during revision.
 *
 * @param result Generation result (mutable — hook may revise content).
 * @param tier Active tier name at the time of generation.
 * @param messages Current conversation messages.
 * @req REQ-HOOK-002
 * @version 2.9.7
 */
void AgentEngine::fire_post_generate_hook(
    GenerateResult& result,
    const std::string& tier,
    const std::vector<Message>& messages) {
    if (hooks_.fire_post == nullptr) {
        return;
    }
    auto manifest = build_tool_manifest(messages);
    manifest = enrich_manifest_with_history(manifest, tool_exec_);
    auto sys = extract_system_prompt(messages);
    // Issue #5 (v2.1.3): include un-pruned tool-result evidence so the
    // constitutional validator can verify file:line citations against
    // actual content rather than the stubs that prune leaves behind.
    // Bounded at 20 most-recent results × 800 chars each (~16KB max
    // evidence), well within any sane critique-prompt budget. The
    // field is OPTIONAL on the hook contract — pre-2.1.3 consumers
    // ignore it; v2.1.3 validator augments its critique prompt.
    auto evidence = build_tool_evidence(messages, 20, 800);
    std::string json =
        "{\"finish_reason\":\"" + result.finish_reason
        + "\",\"content\":\""    + json_escape_engine(result.content)
        + "\",\"tier\":\""       + tier
        + "\",\"tool_context\":\"" + json_escape_engine(manifest)
        + "\",\"tool_evidence\":\"" + json_escape_engine(evidence)
        + "\",\"system_prompt\":\"" + json_escape_engine(sys) + "\"}";
    char* out = nullptr;
    hooks_.fire_post(hooks_.registry,
        ENTROPIC_HOOK_POST_GENERATE, json.c_str(), &out);
    if (out != nullptr) {
        // gh#3 recurrence (v2.9.6): a hook's revised content is an
        // inbound boundary crossing a plugin .so, same class as the
        // MCP tool-result boundary — sanitize before it re-enters the
        // engine so downstream json::dump() (delegate-complete hook,
        // facade serialization, storage) cannot throw type_error 316.
        result.content = mcp::sanitize_utf8(out);
        logger->info("POST_GENERATE hook revised content");
        free(out);
    }
}

/**
 * @brief Pull rejection text from validation_provider_ into
 *        ctx.pending_validation_feedback for the next turn.
 *
 * Demo ask #2 (v2.1.0). Called once per iteration after
 * fire_post_generate_hook. Parses the validation provider's JSON
 * payload; when verdict starts with "rejected", joins the violations
 * into a one-line reminder. ResponseGenerator picks it up on the
 * next turn via inject_engine_state_reminder, then the engine
 * clears the field at the top of the iteration that consumes it.
 *
 * @param ctx Loop context (writes pending_validation_feedback).
 * @utility
 * @version 2.1.1-rc1
 */
/**
 * @brief Per-iteration post-generate bookkeeping bundle.
 * @req REQ-HOOK-002
 * @req REQ-LOOP-003
 * @version 2.1.1-rc1
 */
void AgentEngine::dispatch_post_generate(
    LoopContext& ctx, GenerateResult& result) {
    // The per-turn reminders built from pending_validation_feedback
    // and pending_anti_spiral_warning were just consumed by
    // generate_response — clear both so neither leaks into a later
    // iteration. (#42, #45 — both one-shot.)
    ctx.pending_validation_feedback.clear();
    ctx.pending_anti_spiral_warning.clear();
    fire_post_generate_hook(result, ctx.locked_tier, ctx.messages);
    // After POST_GENERATE the validator may have rejected — stash
    // its reason for the NEXT iteration's system prompt.
    capture_validation_feedback(ctx);
}

/**
 * @brief Stash next-turn rejection text on ctx.pending_validation_feedback.
 * @req REQ-LOOP-007
 * @version 2.1.1-rc1
 */
void AgentEngine::capture_validation_feedback(LoopContext& ctx) {
    if (validation_provider_ == nullptr) { return; }
    char* v = validation_provider_(validation_provider_data_);
    if (v == nullptr) { return; }
    std::string raw(v);
    free(v);
    try {
        auto j = nlohmann::json::parse(raw);
        auto verdict = j.value("verdict", "");
        if (verdict.rfind("rejected", 0) != 0) { return; }
        std::string joined;
        if (j.contains("violations") && j["violations"].is_array()) {
            for (const auto& vio : j["violations"]) {
                if (!joined.empty()) { joined += "; "; }
                joined += vio.is_string()
                    ? vio.get<std::string>()
                    : vio.dump();
            }
        }
        if (joined.empty()) { joined = verdict; }
        ctx.pending_validation_feedback = joined;
    } catch (const nlohmann::json::exception&) {
        // Malformed provider output is non-fatal; just skip.
    }
}

/**
 * @brief Build a JSON array of tool results from context messages.
 *
 * Extracts messages with metadata["tool_name"] and serializes them
 * as [{"name":"...", "content":"..."}] for the ON_COMPLETE hook.
 *
 * @param messages Conversation messages.
 * @return JSON array string.
 * @req REQ-HOOK-002
 * @version 2.0.10
 */
static std::string build_tool_results_json(
    const std::vector<Message>& messages) {
    std::string arr = "[";
    bool first = true;
    for (const auto& msg : messages) {
        auto it = msg.metadata.find("tool_name");
        if (it == msg.metadata.end() || it->second.empty()) {
            continue;
        }
        if (!first) { arr += ","; }
        arr += "{\"name\":\"" + json_escape_engine(it->second)
            + "\",\"content\":\"" + json_escape_engine(msg.content)
            + "\"}";
        first = false;
    }
    arr += "]";
    return arr;
}

/**
 * @brief Fire ON_COMPLETE pre-hook for citation/summary validation.
 *
 * Builds context JSON with all guaranteed ON_COMPLETE schema fields:
 *   summary      — entropic.complete summary text
 *   tier         — active tier that called complete
 *   tool_results — [{name, content}] from conversation messages
 *   iteration    — loop iteration count at completion time
 *   validation   — null, or {ran, verdict, violations, revisions_applied}
 *                  populated from the registered validation provider
 *
 * The application's hook handler can validate citations, check format,
 * etc. Returns true if the hook rejected the completion. (P2-12, E3)
 *
 * @param summary The entropic.complete summary text.
 * @param ctx Loop context with tool results in messages.
 * @return true if hook cancelled (completion rejected).
 * @req REQ-HOOK-002
 * @version 2.9.7
 */
bool AgentEngine::fire_complete_hook(
    const std::string& summary,
    const LoopContext& ctx) {
    if (hooks_.fire_pre == nullptr) { return false; }

    auto tool_results = build_tool_results_json(ctx.messages);
    // E3 (2.0.6-rc17): splice validator verdict/violations so
    // ON_COMPLETE consumers can distinguish clean pass from
    // reverted-for-length / max-revisions-exhausted.
    std::string validation_block = ",\"validation\":null";
    if (validation_provider_ != nullptr) {
        char* v = validation_provider_(validation_provider_data_);
        if (v != nullptr) {
            validation_block = ",\"validation\":" + std::string(v);
            free(v);
        }
    }
    std::string json =
        "{\"summary\":\"" + json_escape_engine(summary)
        + "\",\"tier\":\"" + ctx.locked_tier
        + "\",\"tool_results\":" + tool_results
        + ",\"iteration\":" + std::to_string(ctx.metrics.iterations)
        + validation_block
        + "}";
    char* modified = nullptr;
    int rc = hooks_.fire_pre(hooks_.registry,
        ENTROPIC_HOOK_ON_COMPLETE, json.c_str(), &modified);
    if (modified != nullptr) {
        // Hook provided rejection feedback — inject as user message.
        // Same inbound-boundary gap as fire_post_generate_hook above:
        // sanitize the hook's returned bytes before they enter a
        // Message that later flows to json::dump() call sites.
        Message feedback;
        feedback.role = "user";
        feedback.content =
            std::string("[CITATION VALIDATION] ") + mcp::sanitize_utf8(modified);
        const_cast<LoopContext&>(ctx).messages.push_back(
            std::move(feedback));
        free(modified);
    }
    return rc != 0;
}

/**
 * @brief Fire ON_DELEGATE pre-hook.
 * @param pending Delegation info.
 * @param depth Delegation depth.
 * @return true if cancelled.
 * @req REQ-HOOK-002
 * @req REQ-DELEG-002
 *
 * v2.15.0: the payload is serialized, so a task with quotes stays valid JSON.
 * @version 2.15.0
 */
bool AgentEngine::fire_delegate_pre_hook(
    const PendingDelegation& pending, int depth) {
    if (hooks_.fire_pre == nullptr) {
        return false;
    }
    // v2.15.0: serialized, not concatenated. A task holding a quote or a
    // backslash made the payload invalid JSON.
    nlohmann::json j;
    j["target_tier"] = pending.target;
    j["task"] = mcp::sanitize_utf8(pending.task);
    j["depth"] = depth;
    const std::string json = j.dump();
    char* modified = nullptr;
    int rc = hooks_.fire_pre(hooks_.registry,
        ENTROPIC_HOOK_ON_DELEGATE, json.c_str(), &modified);
    free(modified);
    return rc != 0;
}

// ── detail::build_delegate_complete_json (gh#113, v2.9.9) ──────────────────
// Extracted from fire_delegate_complete_hook so it can be driven directly in
// unit tests with a bad-UTF8 summary (simulating gh#112 storage-load path).

/**
 * @brief Build and dump the ON_DELEGATE_COMPLETE JSON payload.
 *
 * v2.9.9 sink guard: summary is sanitized here before j.dump(). Without the
 * fix, a split MTP codepoint that arrived via storage-loaded context (gh#112
 * interaction — SQLite loads messages without sanitize; bytes survive
 * extract_summary into DelegationResult.summary) would throw type_error.316.
 * v2.9.8 guarded the parse-channel boundary (engine.cpp parse_tool_calls)
 * but left this dump sink unguarded.
 *
 * @return Compact JSON string safe for hook dispatch.
 * @utility
 * @version 2.9.9
 */
std::string entropic::detail::build_delegate_complete_json(
    const std::string& target,
    bool success,
    const std::string& summary) {
    nlohmann::json j;
    j["target_tier"] = target;
    j["success"] = success;
    j["result_kind"] = result_kind_to_string(success
        ? ToolResultKind::ok
        : ToolResultKind::delegation_failed);
    j["summary"] = mcp::sanitize_utf8(summary);
    return j.dump();
}

/**
 * @brief Fire ON_DELEGATE_COMPLETE post-hook.
 *
 * Issue #7 (v2.1.4): JSON context now includes a typed `result_kind`
 * ("ok" or "delegation_failed") so consumers no longer need to
 * content-prefix-match `[DELEGATION FAILED:]` from the model context.
 * Adds `summary` so the consumer can surface the failure reason
 * without parsing the user message.
 *
 * @param target Target tier.
 * @param success Whether delegation succeeded.
 * @param summary Child-loop-produced summary or terminal_reason (verbatim).
 * @req REQ-HOOK-002
 * @version 2.9.9.1
 */
void AgentEngine::fire_delegate_complete_hook(
    const std::string& target, bool success,
    const std::string& summary) {
    if (hooks_.fire_post == nullptr) {
        return;
    }
    std::string json = detail::build_delegate_complete_json(
        target, success, summary);
    char* out = nullptr;
    hooks_.fire_post(hooks_.registry,
        ENTROPIC_HOOK_ON_DELEGATE_COMPLETE, json.c_str(), &out);
    free(out);
}

/**
 * @brief ON_DELEGATE for one pipeline stage (gh#246). See header.
 * @param target Stage tier.
 * @param task Stage task.
 * @param depth Delegation depth.
 * @param ud AgentEngine pointer.
 * @return true when the hook cancelled the stage.
 * @callback
 * @version 2.15.0
 */
bool AgentEngine::stage_start_hook(const std::string& target,
                                   const std::string& task, int depth,
                                   void* ud) {
    PendingDelegation pending;
    pending.target = target;
    pending.task = task;
    return static_cast<AgentEngine*>(ud)->fire_delegate_pre_hook(pending, depth);
}

/**
 * @brief ON_DELEGATE_COMPLETE for one pipeline stage (gh#246). See header.
 * @param target Stage tier.
 * @param success Whether the stage succeeded.
 * @param summary Stage summary.
 * @param ud AgentEngine pointer.
 * @callback
 * @version 2.15.0
 */
void AgentEngine::stage_complete_hook(const std::string& target, bool success,
                                      const std::string& summary, void* ud) {
    static_cast<AgentEngine*>(ud)->fire_delegate_complete_hook(
        target, success, summary);
}

// ── Delegation execution (v1.8.6) ────────────────────────

/**
 * @brief Trampoline for DelegationManager to call engine loop.
 * @param ctx Child loop context.
 * @param user_data AgentEngine pointer.
 * @utility
 * @version 2.4.3
 */
static void run_child_loop_trampoline(LoopContext& ctx, void* user_data) {
    auto* engine = static_cast<AgentEngine*>(user_data);
    // gh#81 (v2.4.3): inherit the parent's interrupt — a child loop
    // must not clear a parent interrupt raised at/just-before dispatch.
    engine->run_loop(ctx, /*inherit_interrupt=*/true);
}

/**
 * @brief Append a delegation rejection message to the loop context.
 * @param ctx Loop context.
 * @req REQ-DELEG-001
 * @version 2.0.2
 */
static void push_delegation_rejected(LoopContext& ctx) {
    Message reject;
    reject.role = "user";
    reject.content = "[DELEGATION REJECTED] Maximum delegation "
                     "depth (" + std::to_string(
                         AgentEngine::MAX_DELEGATION_DEPTH) +
                     ") reached.";
    ctx.messages.push_back(std::move(reject));
}

/**
 * @brief Append a structured cycle-rejection message to the loop
 *        context so the model can recover. Names the offending tier
 *        and the ancestor chain. (P1-9, 2.0.6-rc16)
 *
 * @param ctx Loop context.
 * @param target Target tier that would have closed the cycle.
 * @req REQ-DELEG-001
 * @version 2.0.6-rc16
 */
static void push_delegation_cycle_rejected(
    LoopContext& ctx, const std::string& target) {
    std::string chain;
    for (const auto& anc : ctx.delegation_ancestor_tiers) {
        chain += anc + " -> ";
    }
    chain += ctx.locked_tier + " -> " + target;

    Message reject;
    reject.role = "user";
    reject.content = "[DELEGATION REJECTED] Circular delegation "
                     "detected: tier '" + target +
                     "' already in the active delegation chain "
                     "(" + chain + "). Choose a different target.";
    ctx.metadata["failure_reason"] = "delegation_cycle";
    ctx.metadata["failure_target"] = target;
    ctx.messages.push_back(std::move(reject));
}

/**
 * @brief Append a delegation result message to the loop context.
 * @param ctx Loop context.
 * @param target Target tier name.
 * @param result Delegation result.
 * @req REQ-DELEG-002
 * @version 2.0.2
 */
static void push_delegation_result(LoopContext& ctx,
    const std::string& target, const DelegationResult& result) {
    std::string tag = result.success ? "COMPLETE" : "FAILED";
    Message msg;
    msg.role = "user";
    msg.content = "[DELEGATION " + tag + ": " + target + "] " + result.summary;
    ctx.messages.push_back(std::move(msg));
}

/**
 * @brief Append a "stop retrying same target" reject message (gh#64).
 *
 * Triggered when the lead emits a delegation to a target that has
 * just failed `max_consecutive_failed_delegations` times in a row.
 * The lead is told concretely what to do next: respond to the user
 * or try a different target.
 *
 * @req REQ-DELEG-001
 * @version 2.3.0
 */
static void push_delegation_repeat_blocked(
    LoopContext& ctx, const std::string& target, int n) {
    Message reject;
    reject.role = "user";
    reject.content = "[DELEGATION REJECTED] '" + target
        + "' has just failed " + std::to_string(n)
        + " times in a row. Stop retrying this target. Either "
          "respond to the user with what you have, or delegate to "
          "a different tier.";
    ctx.metadata["failure_reason"] = "delegation_repeat_blocked";
    ctx.metadata["failure_target"] = target;
    ctx.messages.push_back(std::move(reject));
}

/**
 * @brief Append the "this exact task keeps failing" reject (gh#187).
 * @param ctx Loop context.
 * @param target Target tier.
 * @param why The latest failure summary.
 * @req REQ-DELEG-001
 * @version 2.14.7
 */
static void push_delegation_pair_blocked(LoopContext& ctx,
                                         const std::string& target,
                                         const std::string& why) {
    Message reject;
    reject.role = "user";
    reject.content = "[DELEGATION REJECTED] This exact task has already "
        "failed on '" + target + "' and was not run again. Last time: "
        + why + "\nDo not delegate it again unchanged. Change the task, "
        "delegate to a different tier, or answer with what you have.";
    ctx.metadata["failure_reason"] = "delegation_pair_repeat_blocked";
    ctx.metadata["failure_target"] = target;
    ctx.messages.push_back(std::move(reject));
}

/**
 * @brief Append the "isolation cannot be honoured" reject message (gh#160).
 *
 * An external MCP server is a separate process with its own cwd; the
 * engine cannot move it into the sandbox. If the child can call one that
 * does not declare `readOnlyHint: true`, the containment the consumer
 * asked for is not in force — so the delegation is refused LOUDLY rather
 * than run with a guarantee that is quietly false (the fail-fast rule
 * decision #66's audit settled on).
 *
 * @param ctx Loop context (message + failure metadata land here).
 * @param target Target tier name.
 * @param tools Offending fully-qualified tool names.
 * @req REQ-DELEG-001
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
static void push_delegation_isolation_unsafe(
    LoopContext& ctx, const std::string& target,
    const std::vector<std::string>& tools) {
    std::string names;
    for (const auto& t : tools) {
        if (!names.empty()) { names += ", "; }
        names += t;
    }
    Message reject;
    reject.role = "user";
    reject.content =
        "[DELEGATION REJECTED] delegation.isolation is 'sandbox', but '"
        + target + "' can reach external MCP tools that are not declared "
          "read-only (" + names + "). An external server runs in its own "
          "process and cannot be moved into the sandbox, so its writes "
          "would escape it. Either restrict the tier's allowed_tools to "
          "read-only tools, have the server declare readOnlyHint, or set "
          "delegation.isolation: none.";
    ctx.metadata["failure_reason"] = "delegation_isolation_unsafe";
    ctx.metadata["failure_target"] = target;
    ctx.messages.push_back(std::move(reject));
}

/**
 * @brief Apply the pre-run delegation guards (depth/cycle/repeat/isolation).
 * v2.14.7 (gh#187): also refuses a (target, task) pair that keeps failing.
 *
 * @param ctx Loop context.
 * @param pending The delegation about to run.
 * @return true if rejected (rejection message already pushed).
 * @req REQ-DELEG-001
 * @version 2.14.7
 */
bool AgentEngine::reject_delegation_if_guarded(
    LoopContext& ctx, const PendingDelegation& pending) {
    bool rejected = true;
    if (ctx.delegation_depth >= MAX_DELEGATION_DEPTH) {
        logger->warn("Delegation rejected: depth {} >= max {}",
                     ctx.delegation_depth, MAX_DELEGATION_DEPTH);
        push_delegation_rejected(ctx);
    } else if (is_delegation_cycle(ctx, pending.target)) {
        // P1-9: reject A→B→A and longer cycles before running a child.
        logger->warn("Delegation rejected: cycle on target tier '{}'",
                     pending.target);
        push_delegation_cycle_rejected(ctx, pending.target);
    } else if (auto unsafe = isolation_unsafe_tools(ctx, pending.target);
               !unsafe.empty()) {
        // gh#160: refuse rather than silently run uncontained.
        logger->error("Delegation rejected: isolation is on but '{}' can "
                      "reach {} non-read-only external tool(s)",
                      pending.target, unsafe.size());
        push_delegation_isolation_unsafe(ctx, pending.target, unsafe);
    } else {
        rejected = reject_repeated_delegation(ctx, pending);
    }
    return rejected;
}

/**
 * @brief The gh#64 and gh#187 repeat guards, split out for the nesting gate.
 * @param ctx Loop context (reject message + failure metadata land here).
 * @param pending Pending delegation.
 * @return true when the delegation was refused.
 * @req REQ-DELEG-001
 * @version 2.14.7
 */
bool AgentEngine::reject_repeated_delegation(
    LoopContext& ctx, const PendingDelegation& pending) {
    const auto why = delegation_pair_block_reason(ctx, pending.target,
                                                  pending.task);
    const bool target_blocked =
        is_delegation_repeat_blocked(ctx, pending.target);
    if (target_blocked) {
        // gh#64: refuse re-delegation to a target that has just failed
        // N times in a row. Pre-fix, a lead retrying a Q4 specialist
        // that couldn't emit a tool call would burn 30+ identical
        // delegations before its own iteration cap stopped it.
        logger->warn("Delegation rejected: '{}' failed {}x in a row "
                     "(>= max_consecutive_failed_delegations={})",
                     pending.target,
                     ctx.consecutive_failed_delegations,
                     loop_config_.max_consecutive_failed_delegations);
        push_delegation_repeat_blocked(
            ctx, pending.target, ctx.consecutive_failed_delegations);
    } else if (!why.empty()) {
        logger->warn("Delegation rejected: the same task to '{}' already "
                     "failed {}x (gh#187)", pending.target,
                     loop_config_.max_consecutive_failed_delegations);
        push_delegation_pair_blocked(ctx, pending.target, why);
    }
    return target_blocked || !why.empty();
}

/**
 * @brief Execute a pending delegation from the tool result directives.
 *
 * On successful delegation the state transitions to COMPLETE unless the
 * tier's "explicit_completion" parameter is set, in which case the state
 * returns to EXECUTING so the parent loop continues.  On failure or
 * rejection the state is always EXECUTING.
 *
 * v2.14.7 (gh#187): outcomes go through record_delegation_outcome.
 *
 * @param ctx Loop context with pending delegation.
 * @req REQ-DELEG-002
 * @req REQ-LOOP-003
 * @version 2.14.7
 */
void AgentEngine::execute_pending_delegation(LoopContext& ctx) {
    auto pending = std::move(*ctx.pending_delegation);
    ctx.pending_delegation.reset();

    if (reject_delegation_if_guarded(ctx, pending)) { return; }

    set_state(ctx, AgentState::DELEGATING);

    // gh#32 (v2.1.6): resume_delegation tool emits a directive with
    // resume_from_delegation_id set; the target tier is unknown to the
    // tool and must be resolved from storage. Failure to load (unknown
    // id, no storage) surfaces a typed error to the lead.
    //
    // The pre-hook gate is interleaved with resume so both share a
    // single early-exit (knots returns gate).
    std::vector<Message> resume_history;
    bool blocked = false;
    // gh#162 (v2.13.0): `resume_by_target` is the second way in — the id is
    // empty precisely because the lead did not have to look it up.
    const bool is_resume = !pending.resume_from_delegation_id.empty()
                           || pending.resume_by_target;
    if (is_resume
        && !resolve_resume_delegation(ctx, pending, resume_history)) {
        blocked = true;
    } else if (fire_delegate_pre_hook(pending, ctx.delegation_depth)) {
        logger->info("ON_DELEGATE hook cancelled delegation");
        blocked = true;
    }
    if (blocked) {
        set_state(ctx, AgentState::EXECUTING);
        return;
    }

    fire_delegation_start(ctx, pending.target, pending.task);
    auto result = run_pending_delegation(
        ctx, pending, std::move(resume_history));
    push_delegation_result(ctx, pending.target, result);
    record_delegation_outcome(ctx, pending.target, pending.task, result);

    fire_delegation_complete(ctx, pending.target, result);
    fire_delegate_complete_hook(pending.target, result.success,
                                result.summary);

    finalize_delegation_result(ctx, result);
}

/**
 * @brief Shared relay machinery: fire hook, write summary, set COMPLETE.
 *
 * Called by both the normal and budget_exhausted relay paths in
 * finalize_delegation_result. Caller applies any content prefix before
 * passing summary.
 *
 * @param ctx Loop context.
 * @param summary Content to relay.
 * @req REQ-DELEG-003
 * @version 2.1.1-rc1
 */
void AgentEngine::relay_partial_result(
    LoopContext& ctx, const std::string& summary) {
    GenerateResult relay_result;
    relay_result.content = summary;
    relay_result.finish_reason = "stop";
    relay_result.tool_calls_json = "[]";
    fire_post_generate_hook(
        relay_result, ctx.locked_tier, ctx.messages);
    ctx.metadata["explicit_completion_summary"] = relay_result.content;
    set_state(ctx, AgentState::COMPLETE);
}

/**
 * @brief Build the [COVERAGE GAP] message body that goes back to lead
 *        when a relay-tier child returns coverage_gap=true (#10, v2.1.4).
 * @return The [COVERAGE GAP] message body to hand back to the lead tier.
 * @req REQ-DELEG-003
 * @version 2.1.4
 */
static std::string build_coverage_gap_message(
    const std::string& tier, const DelegationResult& result) {
    std::string body =
        "[COVERAGE GAP from " + tier + "]\n"
        "Summary so far: " + result.summary + "\n"
        "What's missing: " + result.gap_description;
    if (!result.suggested_files.empty()) {
        body += "\nSuggested files to inspect:";
        for (const auto& f : result.suggested_files) {
            body += "\n  - " + f;
        }
    }
    return body;
}

/**
 * @brief gh#119 (v2.9.17): fold child summary into the lead's empty delegate turn.
 *
 * push_delegation_result appends [DELEGATION COMPLETE] as a user message.
 * Intermediate executor result messages may sit between it and the lead's
 * empty assistant turn. Searches backward for the last empty assistant
 * message and sets its content to the summary text so extract_final_text
 * (external_bridge) returns the child's answer, not "" → "(no response)".
 * Extracted from finalize_delegation_result to keep ABC under the 20.0 gate.
 *
 * @param ctx Loop context (messages mutated in-place).
 * @param summary Child delegation summary text.
 * @req REQ-LOOP-007
 * @version 2.9.17
 */
static void fold_delegation_summary(
    LoopContext& ctx, const std::string& summary) {
    for (auto rit = ctx.messages.rbegin();
         rit != ctx.messages.rend(); ++rit) {
        if (rit->role == "assistant" && rit->content.empty()) {
            rit->content = summary;
            break;
        }
    }
}

/**
 * @brief Promote relayed delegate output or set next engine state.
 *
 * Handles the relay_single_delegate path (validate + promote), the
 * budget_exhausted relay path (partial tagged relay), and the standard
 * explicit_completion transition. Extracted from execute_pending_delegation
 * to keep that function under the 50-SLOC / 3-return quality gates.
 * (P0-3, P1-9, 2.0.6-rc16; budget_exhausted relay: E2, 2.1.0)
 *
 * Issue #10 (v2.1.4): if the relay-tier child set coverage_gap=true,
 * SUPPRESS auto-relay and instead inject a typed [COVERAGE GAP]
 * message into the lead context (with summary, gap_description,
 * suggested_files), then return to EXECUTING so lead can chain to a
 * follow-up specialist.
 *
 * @param ctx Loop context.
 * @param result Delegation result from DelegationManager.
 * @req REQ-DELEG-003
 * @version 2.9.17
 */
void AgentEngine::finalize_delegation_result(
    LoopContext& ctx, const DelegationResult& result) {
    // delegation.cpp sets success=false when terminal_reason is non-empty,
    // so the two relay branches are disjoint — check them independently.
    const bool in_relay_tier =
        relay_single_delegate_tiers_.count(ctx.locked_tier) > 0;
    if (in_relay_tier && result.coverage_gap) {
        Message gap;
        gap.role = "user";
        gap.content = build_coverage_gap_message(
            result.target_tier, result);
        ctx.messages.push_back(std::move(gap));
        ctx.metadata["relay_status"] = "coverage_gap_suppressed";
        logger->info(
            "[COVERAGE GAP] suppressing auto-relay for tier={} "
            "({} suggested files)",
            result.target_tier, result.suggested_files.size());
        set_state(ctx, AgentState::EXECUTING);
        return;
    }
    if (result.success && in_relay_tier) {
        relay_partial_result(ctx, result.summary);
        log_relay_status(ctx);
        return;
    }
    if (!result.terminal_reason.empty() && in_relay_tier) {
        relay_partial_result(ctx,
            "[partial — budget_exhausted] " + result.summary);
        log_relay_status(ctx, result.terminal_reason);
        return;
    }
    bool needs_explicit = tier_requires_explicit_completion(
        ctx.locked_tier);
    if (result.success && !needs_explicit) {
        fold_delegation_summary(ctx, result.summary);  // gh#119
    }
    set_state(ctx, (result.success && !needs_explicit)
        ? AgentState::COMPLETE : AgentState::EXECUTING);
}

/**
 * @brief Emit a disambiguating log for the relay-took-delegate path.
 *
 * Distinguishes four cases: budget_exhausted partial relay, validation
 * ran and passed, validation was skipped (e.g. lead in skip_tiers), or
 * no validator is configured. Writes ctx.metadata["relay_status"] so
 * downstream (ON_COMPLETE hook context, ask_complete) can render it.
 * (E8, 2.0.6-rc18; budget_exhausted path: E2, 2.1.0)
 *
 * @param ctx Loop context (metadata mutated).
 * @param terminal_reason Non-empty when relaying a budget_exhausted child.
 * @req REQ-DELEG-003
 * @version 2.1.1-rc1
 */
void AgentEngine::log_relay_status(LoopContext& ctx,
                                   const std::string& terminal_reason) {
    std::string verdict;
    if (validation_provider_ != nullptr) {
        char* v = validation_provider_(validation_provider_data_);
        if (v != nullptr) {
            std::string jv(v);
            free(v);
            auto pos = jv.find("\"verdict\":\"");
            if (pos != std::string::npos) {
                pos += 11;
                auto end = jv.find('"', pos);
                if (end != std::string::npos) {
                    verdict = jv.substr(pos, end - pos);
                }
            }
        }
    }
    if (!terminal_reason.empty()) {
        ctx.metadata["relay_status"] = "budget_exhausted_relayed";
        logger->warn(
            "Relay: single-delegate result used "
            "(partial — terminal_reason={}, verdict={})",
            terminal_reason, verdict.empty() ? "none" : verdict);
        return;
    }
    if (verdict == "skipped" || verdict.empty()) {
        ctx.metadata["relay_status"] = "validation_skipped";
        logger->info(
            "Relay: single-delegate result used "
            "(lead validation skipped per config)");
    } else {
        ctx.metadata["relay_status"] = "validated";
        logger->info(
            "Relay: single-delegate result used "
            "(passed lead validation)");
    }
}

/**
 * @brief Apply the pre-run pipeline guards (depth, isolation reach).
 *
 * gh#160 (v2.13.0): a pipeline shares ONE sandbox across its stages, so a
 * single stage able to reach a writable external tool breaks containment
 * for the whole run — every stage is checked before any of them starts.
 *
 * @param ctx Loop context (rejection message lands here).
 * @param pending The pipeline about to run.
 * @return true if rejected (message already pushed).
 * @req REQ-DELEG-001
 * @req REQ-DELEG-004
 * @version 2.13.0
 */
bool AgentEngine::reject_pipeline_if_guarded(
    LoopContext& ctx, const PendingPipeline& pending) {
    if (ctx.delegation_depth >= MAX_DELEGATION_DEPTH) {
        logger->warn("Pipeline rejected: depth {} >= max {}",
                     ctx.delegation_depth, MAX_DELEGATION_DEPTH);
        Message reject;
        reject.role = "user";
        reject.content = "[PIPELINE REJECTED] Maximum delegation "
                         "depth reached.";
        ctx.messages.push_back(std::move(reject));
        return true;
    }
    for (const auto& stage : pending.stages) {
        auto unsafe = isolation_unsafe_tools(ctx, stage);
        if (!unsafe.empty()) {
            logger->error("Pipeline rejected: isolation is on but stage "
                          "'{}' can reach {} non-read-only external "
                          "tool(s)", stage, unsafe.size());
            push_delegation_isolation_unsafe(ctx, stage, unsafe);
            return true;
        }
    }
    return false;
}

/**
 * @brief Hand a DelegationManager this engine's per-delegation wiring.
 *
 * Both delegation entry points built the same wiring by hand. gh#33 /
 * gh#160: the sandbox and root are per SESSION (passed at construction),
 * and the dir-swap callback is passed on, without which every ScopedSandbox
 * took the non-sandboxed branch. gh#29: the delegation callbacks are read
 * through a snapshot under their mutex, so a concurrent
 * set_delegation_callbacks cannot tear the read. gh#177: the todo
 * callbacks release a finished child's own list.
 *
 * @param mgr Manager to configure.
 * @req REQ-DELEG-002
 *
 * v2.15.0 (gh#246): also installs the per-stage pipeline hooks.
 * @version 2.15.0
 */
void AgentEngine::configure_delegation_manager(DelegationManager& mgr) const {
    auto swap = dir_swap_snapshot();
    mgr.set_dir_swap(swap.first, swap.second);
    mgr.set_todo_callbacks(todo_callbacks_);
    // gh#246 (v2.15.0): a pipeline's stages fire the same delegation hooks.
    StageHooks stage;
    stage.on_start = &AgentEngine::stage_start_hook;
    stage.on_complete = &AgentEngine::stage_complete_hook;
    stage.user_data = const_cast<AgentEngine*>(this);
    mgr.set_stage_hooks(stage);
    if (storage_.create_delegation != nullptr) {
        mgr.set_storage(&storage_);
    }
    auto cb_snap = delegation_callbacks_snapshot();
    mgr.set_delegation_callbacks(
        cb_snap.start, cb_snap.complete, cb_snap.user_data);
}

/**
 * @brief Execute a pending pipeline after tool processing.
 * @param ctx Loop context with pending_pipeline set.
 * @req REQ-DELEG-004
 * @req REQ-DELEG-001
 *
 * v2.14.8: the manager wiring is configure_delegation_manager (gh#177).
 * @version 2.14.8
 */
void AgentEngine::execute_pending_pipeline(LoopContext& ctx) {
    auto pending = std::move(*ctx.pending_pipeline);
    ctx.pending_pipeline.reset();

    if (reject_pipeline_if_guarded(ctx, pending)) { return; }

    set_state(ctx, AgentState::DELEGATING);

    DelegationManager mgr(run_child_loop_trampoline, this,
                          tier_res_, resolve_session_root(ctx.session_key),
                          sandbox_for_session(ctx.session_key));
    configure_delegation_manager(mgr);
    std::vector<DelegationResult> stage_log;
    auto result = mgr.execute_pipeline(
        ctx, pending.stages, pending.task, stage_log, pending.context);

    std::string tag = result.success ? "COMPLETE" : "FAILED";
    std::string content = "[PIPELINE " + tag + "]";
    for (size_t i = 0; i < stage_log.size(); ++i) {
        content += "\nStage " + std::to_string(i + 1)
                   + " (" + stage_log[i].target_tier + "): "
                   + stage_log[i].summary;
    }
    content += "\nFinal: " + result.summary;
    Message result_msg;
    result_msg.role = "user";
    result_msg.content = std::move(content);
    ctx.messages.push_back(std::move(result_msg));

    set_state(ctx, AgentState::EXECUTING);
}

/**
 * @brief Fire on_delegation_start callback if set.
 * @param ctx Loop context.
 * @param tier Target tier.
 * @param task Task description.
 * @req REQ-DELEG-002
 * @version 1.8.6
 */
void AgentEngine::fire_delegation_start(
    const LoopContext& /*ctx*/,
    const std::string& tier,
    const std::string& task) {
    if (callbacks_.on_delegation_start != nullptr) {
        callbacks_.on_delegation_start(
            "", tier.c_str(), task.c_str(),
            callbacks_.user_data);
    }
}

/**
 * @brief Fire on_delegation_complete callback if set.
 * @param ctx Loop context.
 * @param tier Target tier.
 * @param result Delegation result.
 * @req REQ-DELEG-002
 * @version 1.8.6
 */
void AgentEngine::fire_delegation_complete(
    const LoopContext& /*ctx*/,
    const std::string& tier,
    const DelegationResult& result) {
    if (callbacks_.on_delegation_complete != nullptr) {
        callbacks_.on_delegation_complete(
            "", tier.c_str(), result.summary.c_str(),
            result.success ? 1 : 0,
            callbacks_.user_data);
    }
}

// ── Auto-chain (v1.8.6) ─────────────────────────────────

/**
 * @brief Check if auto-chain should fire.
 * @param ctx Loop context.
 * @param finish_reason Generation finish reason.
 * @param content Response content.
 * @return true if auto-chain conditions met.
 * @req REQ-IDEN-003
 * @version 1.8.6
 */
bool AgentEngine::should_auto_chain(
    const LoopContext& ctx,
    const std::string& finish_reason,
    const std::string& content) {
    if (ctx.locked_tier.empty() || tier_res_.get_tier_param == nullptr) {
        return false;
    }

    std::string auto_chain = tier_res_.get_tier_param(
        ctx.locked_tier, "auto_chain", tier_res_.user_data);
    if (auto_chain.empty()) {
        return false;
    }

    bool triggered = (finish_reason == "length") ||
        (finish_reason == "stop" &&
         response_generator_.is_response_complete(content, "[]"));
    return triggered;
}

/**
 * @brief Attempt auto-chain: child→COMPLETE, root→TierChange.
 * @param ctx Loop context.
 * @param finish_reason Generation finish reason.
 * @param content Response content.
 * @return true if auto-chain was triggered.
 * @req REQ-IDEN-003
 * @version 1.8.6
 */
bool AgentEngine::try_auto_chain(
    LoopContext& ctx,
    const std::string& finish_reason,
    const std::string& content) {
    if (!should_auto_chain(ctx, finish_reason, content)) {
        return false;
    }

    if (ctx.delegation_depth > 0) {
        logger->info("[AUTO-CHAIN] child depth={}, completing",
                     ctx.delegation_depth);
        set_state(ctx, AgentState::COMPLETE);
        return true;
    }

    // Root: tier change to auto_chain target
    std::string target = tier_res_.get_tier_param(
        ctx.locked_tier, "auto_chain", tier_res_.user_data);

    if (!target.empty()) {
        logger->info("[AUTO-CHAIN] root, tier change to '{}'", target);
        TierChangeDirective tc(target, "auto_chain");
        DirectiveResult r;
        dir_tier_change(ctx, tc, r);
    }
    return !target.empty();
}

// ── Project dir (v2.1.5, gh#29) ─────────────────────────

/**
 * @brief Get the project directory used as sandbox snapshot source.
 *
 * gh#31 (v2.1.6): pre-2.1.6 this method unconditionally cached
 * `std::filesystem::current_path()` on first call and silently
 * ignored the `project_dir` passed to `entropic_configure_dir`.
 * Consumers whose launcher cwd differed from the target repo (the
 * common case for wrapper CLIs and IDE plugins) ended up snapshotting
 * the wrong tree into the sandbox; researcher tiers would then read
 * unrelated source and produce garbage. The configured value now
 * wins; CWD remains the fallback when no override is set so callers
 * that don't use `configure_dir` are unaffected.
 *
 * Cached on first call. No git inspection, no repo initialization,
 * no writes to the user's directory.
 *
 * @return Project directory path.
 * @utility
 * @version 2.13.0
 */
std::filesystem::path AgentEngine::get_repo_dir() {
    std::lock_guard<std::mutex> guard(sandbox_mutex_);
    return get_repo_dir_locked();
}

/**
 * @brief `get_repo_dir` body, with `sandbox_mutex_` already held (gh#158).
 *
 * Split out because `ensure_sandbox_manager` needs the resolved dir while
 * holding the same lock — the lazy manager and the lazy path cache are ONE
 * piece of state (the manager is constructed FROM the path), so two
 * concurrent delegating runs must not be able to observe a half-resolved
 * pair. A recursive mutex would also work and says less.
 *
 * @return Project directory path; empty when none resolves.
 * @utility
 * @version 2.13.0
 */
std::filesystem::path AgentEngine::get_repo_dir_locked() {
    if (repo_dir_checked_) {
        return cached_repo_dir_.value_or(std::filesystem::path{});
    }
    repo_dir_checked_ = true;
    std::filesystem::path resolved;
    if (!project_dir_override_.empty()) {
        resolved = project_dir_override_;
        logger->info("Project dir for sandbox snapshots: {} (configured)",
                     resolved.string());
    } else {
        resolved = std::filesystem::current_path();
        logger->info("Project dir for sandbox snapshots: {} (cwd fallback)",
                     resolved.string());
    }
    cached_repo_dir_ = resolved;
    return resolved;
}

/**
 * @brief Store the project_dir resolved by `entropic_configure_dir`.
 *
 * gh#31 (v2.1.6). See engine.h for rationale. Resets the cache so a
 * subsequent `get_repo_dir()` call picks up the new value even if a
 * previous lookup already settled on the CWD fallback.
 *
 * @param project_dir Project root (empty resets to CWD fallback).
 * @utility
 * @version 2.13.0
 */
void AgentEngine::set_project_dir(const std::filesystem::path& project_dir) {
    std::lock_guard<std::mutex> guard(sandbox_mutex_);
    project_dir_override_ = project_dir;
    cached_repo_dir_.reset();
    repo_dir_checked_ = false;
}

/**
 * @brief Lazy session-scoped SandboxManager accessor (gh#33, v2.1.6).
 *
 * See engine.h for rationale on why this is engine-scoped rather
 * than per-delegation.
 *
 * @return Pointer to engine-owned manager, or nullptr if no repo_dir.
 * @utility
 * @version 2.1.6
 */
/**
 * @brief Build a typed failure message for resume_delegation errors.
 * @req REQ-DELEG-002
 * @version 2.1.6
 */
static void push_resume_failure(
        LoopContext& ctx,
        const std::string& reason,
        const std::string& delegation_id) {
    Message m;
    m.role = "user";
    m.content = "[DELEGATION FAILED: resume_delegation] "
                + reason + " (delegation_id=" + delegation_id + ")";
    ctx.messages.push_back(std::move(m));
}

/**
 * @brief Load + parse the resume payload from storage.
 *
 * Extracted to keep `resolve_resume_delegation` under knots SLOC and
 * returns gates.
 *
 * @param ctx          Parent context (failure messages land here).
 * @param id           Delegation id.
 * @param[out] parsed  JSON payload on success.
 * @return true on success, false (and pushes failure to ctx) otherwise.
 * @req REQ-DELEG-002
 * @version 2.1.6
 */
bool AgentEngine::fetch_resume_payload(
        LoopContext& ctx,
        const std::string& id,
        nlohmann::json& parsed) {
    std::optional<std::string> error;
    std::string raw;
    if (storage_.load_delegation_with_messages == nullptr) {
        error = "storage unavailable";
    } else if (!storage_.load_delegation_with_messages(
                   id.c_str(), raw, storage_.user_data)) {
        error = "unknown delegation_id";
    } else {
        parsed = nlohmann::json::parse(raw, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            error = "malformed storage payload";
        }
    }
    if (error.has_value()) {
        logger->error("resume_delegation '{}': {}", id, *error);
        push_resume_failure(ctx, *error, id);
        return false;
    }
    return true;
}

/**
 * @brief Resolve `resume_by_target` into a concrete delegation id (gh#162).
 *
 * Asks storage for the most recent COMPLETED delegation to that tier. A
 * miss is a typed failure the lead can act on ("delegate cold instead"),
 * not a silent cold start — silently converting a resume into a fresh
 * delegation would hide exactly the cost the lead was trying to avoid.
 *
 * @param ctx Parent loop context (failure message lands here).
 * @param[in,out] pending Resume request; its id is filled on success.
 * @return true when an id was found.
 * @req REQ-DELEG-006
 * @version 2.13.0
 */
bool AgentEngine::resolve_latest_for_target(
        LoopContext& ctx, PendingDelegation& pending) {
    std::string id;
    bool found = storage_.latest_delegation_for_target != nullptr
        && storage_.latest_delegation_for_target(
               pending.target.c_str(), id, storage_.user_data)
        && !id.empty();
    if (!found) {
        push_resume_failure(
            ctx, "no prior delegation to this tier in storage — use "
                 "entropic.delegate instead",
            pending.target);
        return false;
    }
    logger->info("resume_delegation by target '{}' resolved to id '{}'",
                 pending.target, id);
    pending.resume_from_delegation_id = id;
    return true;
}

/// gh#232 (v2.15.0): the task a resumed child is given.
static constexpr const char* kResumeAfterCrashTask =
    "You were interrupted: the process running this task stopped. Continue "
    "the task from where the conversation leaves off. A tool result marked "
    "unknown was not re-run; check its effect before repeating that call.";

/**
 * @brief A call's id and name from its stored JSON (gh#232).
 * @param call One element of the kCalls array.
 * @param[out] name Tool name.
 * @return Call id ("" when absent).
 * @utility
 * @version 2.15.0
 */
static std::string call_id_and_name(const nlohmann::json& call, std::string& name) {
    name = call.value("name", "");
    return call.value("id", "");
}

/**
 * @brief The calls of a history's last assistant turn (gh#232).
 * @param history History.
 * @param[out] last Index of that turn (history.size() when none).
 * @return Its kCalls array; empty when it made none.
 * @utility
 * @version 2.15.0
 */
static nlohmann::json last_turn_calls(const std::vector<Message>& history, size_t& last) {
    last = history.size();
    for (size_t i = history.size(); i > 0 && last == history.size(); --i) {
        if (history[i - 1].role == "assistant") { last = i - 1; }
    }
    nlohmann::json calls = nlohmann::json::array();
    if (last < history.size()) {
        auto it = history[last].metadata.find(tool_meta::kCalls);
        if (it != history[last].metadata.end()) {
            auto parsed = nlohmann::json::parse(it->second, nullptr, false);
            if (parsed.is_array()) { calls = std::move(parsed); }
        }
    }
    return calls;
}

/**
 * @brief A tool result the engine authors, and its POST_TOOL_CALL (v2.15.0).
 *
 * For a call the engine answers itself instead of running it: one in flight
 * at a crash (gh#232, "interrupted"), or one cut off at the output limit
 * ("rejected_truncated"). The host's POST_TOOL_CALL sees the same text the
 * model is given.
 *
 * @param name Tool name.
 * @param id Call id.
 * @param args The call's arguments (JSON).
 * @param text What the model is told.
 * @param kind result_kind for the hook.
 * @return The tool-result message.
 * @utility
 * @version 2.15.0
 */
Message AgentEngine::synthetic_tool_result(const std::string& name, const std::string& id,
                                           const nlohmann::json& args, const std::string& text,
                                           const std::string& kind) const {
    Message r{"user", text};
    r.metadata[tool_meta::kName] = name;
    r.metadata[tool_meta::kCallId] = id;
    r.metadata["result_kind"] = kind;
    nlohmann::json post = {{"tool_name", name}, {"tool_call_id", id}, {"arguments", args},
                           {"result", text}, {"result_kind", kind}, {"elapsed_ms", 0}};
    char* ignored = nullptr;
    if (hooks_.fire_post != nullptr) {
        hooks_.fire_post(hooks_.registry, ENTROPIC_HOOK_POST_TOOL_CALL,
                         post.dump().c_str(), &ignored);
    }
    free(ignored);
    return r;
}

/**
 * @brief Answer the calls of a length-cut generation without running them (v2.15.0).
 *
 * A generation stopped at the output limit inside a call parses leniently
 * into a call with missing or empty arguments. Running it got answers such as
 * "lesson_id and intent are required" for arguments the model DID write
 * (a sassafras-class RC trace, 13 cases). The model is told the call was cut
 * off; the host sees rejected_truncated.
 *
 * @param ctx Loop context (results appended).
 * @param calls The parsed calls.
 * @req REQ-LOOP-003
 * @version 2.15.0
 */
void AgentEngine::reject_truncated_calls(LoopContext& ctx, const std::vector<ToolCall>& calls) {
    for (const auto& c : calls) {
        nlohmann::json args = nlohmann::json::object();
        for (const auto& [k, v] : c.arguments) { args[k] = v; }
        logger->warn("[ITER] tool call {} was cut off at the output limit; not run", c.name);
        ctx.messages.push_back(synthetic_tool_result(
            c.name, c.id, args,
            "[tool call cut off: your call to " + c.name + " was cut off at the output "
            "limit before it closed, so it was NOT run. Send a shorter call: fewer or "
            "shorter arguments.]",
            "rejected_truncated"));
    }
}

/**
 * @brief Mark a resumed history's unanswered calls unknown (gh#232). See header.
 * @param[in,out] history Loaded history.
 * @return Names of the calls marked.
 * @utility
 * @version 2.15.0 [reviewed 2]
 */
std::vector<std::string> AgentEngine::mark_unknown_tool_calls(
        std::vector<Message>& history) const {
    size_t last = 0;
    const auto calls = last_turn_calls(history, last);
    std::vector<std::string> marked;
    std::set<std::string> answered;
    for (size_t i = last + 1; history.size() > i; ++i) {
        auto id = history[i].metadata.find(tool_meta::kCallId);
        if (id != history[i].metadata.end()) { answered.insert(id->second); }
    }
    for (const auto& c : calls) {
        std::string name;
        const std::string id = call_id_and_name(c, name);
        if (answered.count(id) > 0) { continue; }
        history.push_back(synthetic_tool_result(
            name, id, c.value("arguments", nlohmann::json{}),
            "[tool result unknown: " + name + " was in flight when the process "
            "stopped and was not re-run. Check its effect before repeating it.]",
            "interrupted"));
        logger->warn("resume: {} ({}) was in flight at the crash; reported unknown, not re-run",
                     name, id);
        marked.push_back(name);
    }
    return marked;
}

/**
 * @brief Why a delegation cannot be resumed, or "" (gh#232). See header.
 * @param delegation_id Delegation id.
 * @param[out] kind Refusal kind.
 * @return The reason, or "".
 * @utility
 * @version 2.15.0
 */
std::string AgentEngine::resume_refusal(const std::string& delegation_id, std::string& kind) {
    std::string raw;
    const bool found = storage_.load_delegation_with_messages != nullptr
        && storage_.load_delegation_with_messages(delegation_id.c_str(), raw,
                                                  storage_.user_data);
    const auto j = found ? nlohmann::json::parse(raw, nullptr, false) : nlohmann::json{};
    std::string reason;
    if (!found || !j.is_object()) {
        kind = "not_found";
        reason = "unknown delegation_id, or storage unavailable";
    } else if (j.value("status", "") == "running") {
        kind = "running";
        reason = "delegation is still running (its owning process is alive)";
    }
    return reason;
}

/**
 * @brief Resume a delegation a crash interrupted (gh#232). See header.
 * @param delegation_id Delegation id.
 * @param[out] out Result JSON.
 * @return true when the child ran.
 * @req REQ-DELEG-002
 * @version 2.15.0
 */
bool AgentEngine::resume_interrupted_delegation(const std::string& delegation_id,
                                                nlohmann::json& out) {
    std::string kind;
    std::string refusal = resume_refusal(delegation_id, kind);
    LoopContext root;
    root.session_key = active_session_key();
    PendingDelegation pending;
    pending.resume_from_delegation_id = delegation_id;
    pending.task = kResumeAfterCrashTask;
    std::vector<Message> history;
    if (refusal.empty()) {
        init_session_conversation(root);
        if (!resolve_resume_delegation(root, pending, history)) {
            kind = "not_found";
            refusal = "could not load the delegation's conversation";
        }
    }
    if (!refusal.empty()) {
        logger->warn("resume_interrupted_delegation '{}': {}", delegation_id, refusal);
        out = {{"delegation_id", delegation_id}, {"error", refusal}, {"error_kind", kind}};
        return false;
    }
    const auto unknown = mark_unknown_tool_calls(history);
    const bool owns_turn = try_begin_turn();
    auto r = run_pending_delegation(root, pending, std::move(history));
    if (owns_turn) { end_turn(); }
    out = {{"delegation_id", delegation_id}, {"target", pending.target},
           {"success", r.success}, {"summary", r.summary},
           {"unknown_tool_calls", unknown}};
    return true;
}

/**
 * @brief Resolve a resume_delegation request via storage (gh#32, v2.1.6).
 * @param ctx Parent loop context (failure message lands here).
 * @param[in,out] pending Resume request (target rewritten on success).
 * @param[out] out_history Loaded conversation messages.
 * @return true when the stored payload yielded a target tier and seed
 *         history; false on failure, with the reason already pushed
 *         into ctx by push_resume_failure.
 * @req REQ-DELEG-002
 * @req REQ-DELEG-006
 *
 * v2.15.0 (gh#232): restores call / result metadata from storage.
 * @version 2.15.0
 */
bool AgentEngine::resolve_resume_delegation(
        LoopContext& ctx,
        PendingDelegation& pending,
        std::vector<Message>& out_history) {
    // gh#162 (v2.13.0): a lead that remembers the specialist but not the
    // storage id addresses the tier directly; the id is resolved here,
    // because the tool cannot see storage. Two round trips become one.
    // Single-exit accumulator — the knots returns gate is 3.
    nlohmann::json j;
    bool ok = !pending.resume_by_target
              || resolve_latest_for_target(ctx, pending);
    const auto& id = pending.resume_from_delegation_id;
    if (ok) { ok = fetch_resume_payload(ctx, id, j); }
    std::string target;
    if (ok) {
        target = j.value("target_tier", std::string{});
        if (target.empty()) {
            push_resume_failure(ctx, "target_tier missing in storage", id);
            ok = false;
        }
    }
    if (!ok) {
        return false;
    }
    pending.target = target;
    if (j.contains("messages") && j["messages"].is_array()) {
        for (const auto& mj : j["messages"]) {
            // gh#232 (v2.15.0): calls and results come back as tool turns.
            Message m = message_from_storage(mj);
            if (!m.role.empty()) {
                out_history.push_back(std::move(m));
            }
        }
    }
    logger->info("resume_delegation '{}': loaded {} messages, target='{}'",
                 id, out_history.size(), target);
    return true;
}

/**
 * @brief Build a DelegationManager and run the pending delegation.
 *
 * Extracted from `execute_pending_delegation` to keep that function
 * under the knots SLOC + return-count gates. Routes through
 * `execute_resume_delegation` when `resume_history` is non-empty.
 *
 * @param ctx             Parent context (informational).
 * @param pending         Pending delegation request.
 * @param resume_history  Pre-loaded history (empty for cold delegations).
 * @return DelegationResult from the child loop.
 * @req REQ-DELEG-002
 *
 * v2.14.8: the manager wiring is configure_delegation_manager (gh#177).
 * @version 2.14.8
 */
DelegationResult AgentEngine::run_pending_delegation(
        LoopContext& ctx,
        const PendingDelegation& pending,
        std::vector<Message> resume_history) {
    std::optional<int> max_turns;
    if (pending.max_turns > 0) { max_turns = pending.max_turns; }
    DelegationManager mgr(run_child_loop_trampoline, this,
                          tier_res_, resolve_session_root(ctx.session_key),
                          sandbox_for_session(ctx.session_key));
    configure_delegation_manager(mgr);
    if (resume_history.empty()) {
        return mgr.execute_delegation(
            ctx, pending.target, pending.task, max_turns, pending.context);
    }
    return mgr.execute_resume_delegation(
        ctx, pending.target, pending.task,
        std::move(resume_history), max_turns, pending.context);
}

/**
 * @brief Lazy accessor for the engine-scoped SandboxManager (gh#33, v2.1.6).
 *
 * gh#158 (v2.13.0): serialized on `sandbox_mutex_`. Two concurrent runs that
 * both delegate hit this at the same time, and the check-then-emplace is not
 * atomic: both see an empty `optional`, both call `emplace`, and the second
 * DESTROYS the manager the first just handed out — a `SandboxManager*` the
 * caller is about to dereference. That is a use-after-free, not a wasted
 * snapshot. The lock is held only for the construction; the returned pointer
 * is then used outside it, which is safe because the optional is never reset
 * for the life of the engine.
 *
 * @return The engine-scoped SandboxManager, constructed on first use;
 *         nullptr when no repo dir is configured.
 * @req REQ-DELEG-002
 * @version 2.13.0
 */
SandboxManager* AgentEngine::ensure_sandbox_manager(
        const std::filesystem::path& root) {
    if (root.empty()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> guard(sandbox_mutex_);
    auto it = sandbox_mgrs_.find(root);
    if (it != sandbox_mgrs_.end()) {
        return &it->second;
    }
    // piecewise_construct: SandboxManager holds a mutex and an atomic, so it
    // is neither copyable nor movable — the map node must build it in place.
    auto [pos, inserted] = sandbox_mgrs_.emplace(
        std::piecewise_construct,
        std::forward_as_tuple(root),
        std::forward_as_tuple(root));
    (void)inserted;
    return &pos->second;
}

/**
 * @brief Install the facade's session-root seam (gh#160).
 * @param iface Resolver callbacks.
 * @utility
 * @version 2.13.0
 */
void AgentEngine::set_session_root_interface(
        const SessionRootInterface& iface) {
    std::lock_guard<std::mutex> guard(sandbox_mutex_);
    session_root_ = iface;
}

/**
 * @brief Install the tool-directory swap callback (gh#160).
 * @param swap_fn Swap callback (nullptr disables sandbox entry).
 * @param user_data Forwarded to the callback.
 * @utility
 * @version 2.13.0
 */
void AgentEngine::set_dir_swap(ScopedSandbox::SwapDirFn swap_fn,
                               void* user_data) {
    std::lock_guard<std::mutex> guard(sandbox_mutex_);
    swap_dir_fn_ = swap_fn;
    swap_dir_data_ = user_data;
}

/**
 * @brief Install the todo callbacks for child delegations (gh#177).
 * @param callbacks Todo callbacks.
 * @req REQ-DELEG-002
 * @version 2.14.8
 */
void AgentEngine::set_todo_callbacks(const TodoCallbacks& callbacks) {
    todo_callbacks_ = callbacks;
}

/**
 * @brief Read the swap callback pair under `sandbox_mutex_` (gh#160).
 *
 * Wired once at configure and read from every run thread, so the read is
 * locked for the same reason the delegation callbacks are snapshotted:
 * a torn (fn, user_data) pair would call the right function with the
 * wrong handle.
 *
 * @return The installed (callback, user_data) pair.
 * @utility
 * @version 2.13.0
 */
std::pair<ScopedSandbox::SwapDirFn, void*>
AgentEngine::dir_swap_snapshot() const {
    std::lock_guard<std::mutex> guard(sandbox_mutex_);
    return {swap_dir_fn_, swap_dir_data_};
}

/**
 * @brief Resolve the root a session's tools operate in (gh#160).
 * @param session_key Caller-scoped session key.
 * @return The facade's answer, else the configured/CWD project dir.
 * @req REQ-DELEG-002
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
std::filesystem::path AgentEngine::resolve_session_root(
        const std::string& session_key) {
    SessionRootInterface iface;
    {
        std::lock_guard<std::mutex> guard(sandbox_mutex_);
        iface = session_root_;
    }
    if (iface.resolve_root == nullptr) {
        return get_repo_dir();
    }
    auto root = iface.resolve_root(session_key, iface.user_data);
    return root.empty() ? get_repo_dir() : root;
}

/**
 * @brief Sandbox manager for a session, or nullptr when isolation is off.
 * @param session_key Session the delegation belongs to.
 * @return Manager rooted at the session's root, else nullptr.
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
SandboxManager* AgentEngine::sandbox_for_session(
        const std::string& session_key) {
    if (!loop_config_.delegation_isolation) {
        return nullptr;
    }
    return ensure_sandbox_manager(resolve_session_root(session_key));
}

/**
 * @brief External tools a sandboxed child could write through (gh#160).
 * @param ctx Parent loop context (session key).
 * @param target_tier Tier the delegation targets.
 * @return Offending fully-qualified tool names; empty when safe.
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
std::vector<std::string> AgentEngine::isolation_unsafe_tools(
        const LoopContext& ctx, const std::string& target_tier) {
    SessionRootInterface iface;
    {
        std::lock_guard<std::mutex> guard(sandbox_mutex_);
        iface = session_root_;
    }
    if (!loop_config_.delegation_isolation
        || iface.unsafe_external_tools == nullptr) {
        return {};
    }
    auto info = tier_res_.resolve_tier
        ? tier_res_.resolve_tier(target_tier, tier_res_.user_data)
        : ChildContextInfo{};
    return iface.unsafe_external_tools(
        ctx.session_key, info.allowed_tools, iface.user_data);
}

// ── Conversation state (v2.0.2) ─────────────────────────────

/**
 * @brief Set the system prompt for conversation state.
 *
 * gh#158 (v2.13.0): under `prompt_mutex_`. The setter runs on the API
 * thread (which holds `api_mutex`) and every reader runs on a run thread
 * (which, since gh#109, holds nothing) — so `api_mutex` never made this
 * pair safe, and keyed runs add a second concurrent reader.
 *
 * @param prompt Assembled system prompt.
 * @utility
 * @version 2.13.0
 */
void AgentEngine::set_system_prompt(const std::string& prompt) {
    std::lock_guard<std::mutex> guard(prompt_mutex_);
    system_prompt_ = prompt;
}

/**
 * @brief The untiered system prompt for the calling session (gh#158, gh#179).
 *
 * v2.14.0: a session bound to a workspace that has its own prompts gets
 * that workspace's default prompt; every other session gets the handle's.
 *
 * @return A copy taken under `prompt_mutex_`; empty when none is set.
 * @utility
 * @version 2.14.0
 */
std::string AgentEngine::system_prompt_copy() const {
    return session_system_prompt(active_session_key());
}

/**
 * @brief Set session logger for model transcript logging.
 * @param log Non-owning pointer (nullable).
 * @utility
 * @version 2.0.2
 */
void AgentEngine::set_session_logger(SessionLogger* log) {
    session_logger_ = log;
}

/**
 * @brief The conversation this turn belongs to (gh#144, v2.12.0).
 *
 * Resolved once per turn rather than per touch point, so no path can read one
 * session and append to another. `""` is the default session and is
 * constructed in set_active_session / on first use, so this reference is
 * always valid.
 *
 * @return The active session's state.
 * @utility
 * @version 2.13.0 [reviewed]
 */
ConversationState& AgentEngine::active_conversation() {
    const auto key = active_session_key();
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    return conversations_[key];
}

// ── Per-session run registry (gh#158, v2.13.0) ─────────────────

namespace {

/// @brief Session bound to THIS thread by set_active_session (gh#158).
///
/// Empty means "this thread never bound one", which is distinct from binding
/// the DEFAULT session — hence the companion flag rather than a sentinel
/// string, since `""` is a legitimate key a caller may name explicitly.
thread_local std::string t_active_session_key;
thread_local bool t_active_session_bound = false;

/// @brief Session key this thread's `try_begin_turn` claimed (gh#158).
thread_local std::string t_claimed_key;
thread_local bool t_holds_claim = false;

}  // namespace

/**
 * @brief Session bound to this thread, else to the handle (gh#158).
 *
 * A thread that bound a session gets its own answer — two concurrent runs
 * each need one, and a single member field can hold only the last writer's.
 * A thread that never bound one (an API call reading context, a direct
 * engine driver in a test) falls back to the handle field, which is what
 * keeps the legacy unkeyed accessors reading what they read in v2.12.0.
 *
 * Returned BY VALUE, and the handle-wide fallback is read under
 * `session_key_mutex_`: the member is a `std::string` that every starting
 * run assigns, so a caller on another thread reading it unsynchronized —
 * which is precisely what the unkeyed accessors do — was a data race on a
 * string, not merely a stale answer.
 *
 * @return The session key in force on this thread.
 * @utility
 * @version 2.13.0 [reviewed]
 */
std::string AgentEngine::active_session_key() const {
    if (t_active_session_bound) { return t_active_session_key; }
    std::lock_guard<std::mutex> guard(session_key_mutex_);
    return active_session_key_;
}

/**
 * @brief Bind this turn to a caller-scoped session — see header.
 *
 * The conversation entry is created BEFORE the key is published, and that
 * order is load-bearing. Publishing first left a window in which another
 * thread's unkeyed accessor resolved a key that was not yet in
 * `conversations_`; both of those accessors then indexed the map with
 * `.at()` and threw `std::out_of_range` out of a C entry point, aborting
 * the host. The accessors are total now as well, so this ordering is the
 * belt to their braces rather than the only guard.
 *
 * @param key Session key for the turn about to run.
 * @utility
 * @version 2.13.0 [reviewed]
 */
void AgentEngine::set_active_session(const std::string& key) {
    {
        std::lock_guard<std::mutex> guard(conversations_mutex_);
        conversations_[key];  // default-construct on first use
    }
    t_active_session_key = key;
    t_active_session_bound = true;
    std::lock_guard<std::mutex> guard(session_key_mutex_);
    active_session_key_ = key;
}

/**
 * @brief Claim one turn for a named session — see header (gh#158).
 * @param key Session key to claim.
 * @return true when this caller now owns the turn.
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::try_begin_turn(const std::string& key, bool exclusive) {
    {
        std::lock_guard<std::mutex> guard(runs_mutex_);
        // Same key twice is a genuine conflict whatever the configuration:
        // the two runs share one conversation. A DIFFERENT key is refused
        // only while per-session concurrency is off, which is the shipped
        // default and reproduces v2.12.0 exactly.
        // gh#217 (v2.14.6): an EXCLUSIVE claim (model release) needs no run
        // in flight on ANY key, and while held refuses every other claim —
        // unloading frees the context a decode in another session is using.
        const bool blocked = active_runs_.count(key) > 0 || exclusive_turn_
            || ((exclusive || !concurrent_sessions_) && !active_runs_.empty());
        if (blocked) { return false; }
        exclusive_turn_ = exclusive;
        auto claimed = std::make_shared<RunState>();
        claimed->key = key;
        active_runs_[key] = claimed;
        running_flag_.store(true);
    }
    // The claim IS the session binding. Keeping them separate was a defect:
    // the binding is thread-local, so a binding that outlived its run stayed
    // on that thread and silently captured the NEXT unkeyed run — including
    // one on a different handle entirely.
    t_claimed_key = key;
    t_holds_claim = true;
    t_active_session_key = key;
    t_active_session_bound = true;
    return true;
}

/**
 * @brief Release a turn claimed for a named session — see header.
 * @param key Session key that was claimed.
 * @utility
 * @version 2.14.6
 */
void AgentEngine::end_turn(const std::string& key) {
    {
        std::lock_guard<std::mutex> guard(runs_mutex_);
        active_runs_.erase(key);
        running_flag_.store(!active_runs_.empty());
        // gh#217: an exclusive claim admits no other run, so the engine is
        // empty exactly when the exclusive holder releases.
        if (active_runs_.empty()) { exclusive_turn_ = false; }
    }
    // Releasing the claim releases the binding with it — see try_begin_turn.
    // Guarded on the key so a nested release cannot unbind an outer run.
    if (t_holds_claim && t_claimed_key == key) {
        t_holds_claim = false;
        t_active_session_bound = false;
        t_active_session_key.clear();
    }
}

/**
 * @brief Release the turn this thread claimed — see header (gh#158).
 * @utility
 * @version 2.13.0
 */
void AgentEngine::end_turn() {
    // Release by the key claimed on THIS thread. An unkeyed release that
    // assumed `""` would free the wrong session for every pre-gh#158 call
    // site the moment a consumer started naming sessions.
    end_turn(t_holds_claim ? t_claimed_key : active_session_key());
}

/**
 * @brief Runs currently in flight on this handle (gh#158).
 * @return Active run count.
 * @utility
 * @version 2.13.0
 */
std::size_t AgentEngine::active_run_count() const {
    std::lock_guard<std::mutex> guard(runs_mutex_);
    return active_runs_.size();
}

/**
 * @brief Allow distinct session keys to run together — see header.
 * @param enabled true to allow concurrent distinct-key runs.
 * @utility
 * @version 2.13.0
 */
void AgentEngine::set_concurrent_sessions(bool enabled) {
    std::lock_guard<std::mutex> guard(runs_mutex_);
    concurrent_sessions_ = enabled;
    logger->info("Per-session run concurrency {} (gh#158)",
                 enabled ? "ENABLED" : "disabled");
}

/**
 * @brief Whether per-session concurrency is enabled (gh#158).
 * @return true when distinct keys may run together.
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::concurrent_sessions() const {
    std::lock_guard<std::mutex> guard(runs_mutex_);
    return concurrent_sessions_;
}

/**
 * @brief The run this thread owns, if any (gh#158).
 * @return This thread's run state, or nullptr outside a claimed run.
 * @req REQ-LOOP-006
 * @version 2.13.0
 */
std::shared_ptr<AgentEngine::RunState> AgentEngine::this_thread_run() const {
    if (!t_holds_claim) { return nullptr; }
    std::lock_guard<std::mutex> guard(runs_mutex_);
    auto it = active_runs_.find(t_claimed_key);
    return it == active_runs_.end() ? nullptr : it->second;
}

/**
 * @brief Interrupt exactly one session's run — see header (gh#158).
 * @param key Session whose run to interrupt.
 * @return true when a run was found and flagged.
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::interrupt_session(const std::string& key) {
    std::shared_ptr<RunState> run;
    {
        std::lock_guard<std::mutex> guard(runs_mutex_);
        auto it = active_runs_.find(key);
        if (it != active_runs_.end()) { run = it->second; }
    }
    if (!run) {
        logger->info("interrupt_session('{}'): no run in flight", key);
        return false;
    }
    run->interrupt.store(true, std::memory_order_release);
    logger->info("Session '{}' interrupted", key);
    return true;
}

/**
 * @brief Pause one session at its next generation boundary (gh#233).
 * @param key Session key.
 * @req REQ-LOOP-009
 * @version 2.15.0
 */
void AgentEngine::pause_session(const std::string& key) {
    {
        std::lock_guard<std::mutex> guard(pause_mutex_);
        paused_sessions_.insert(key);
    }
    logger->info("Session '{}' paused (takes effect at its next generation)",
                 key);
}

/**
 * @brief Resume a paused session (gh#233).
 * @param key Session key.
 * @return true when it was paused.
 * @req REQ-LOOP-009
 * @version 2.15.0
 */
bool AgentEngine::resume_session(const std::string& key) {
    bool was = false;
    {
        std::lock_guard<std::mutex> guard(pause_mutex_);
        was = paused_sessions_.erase(key) > 0;
    }
    pause_cv_.notify_all();
    logger->info("Session '{}' resume: {}", key, was ? "resumed" : "was not paused");
    return was;
}

/**
 * @brief Whether a session is paused (gh#233).
 * @param key Session key.
 * @return true while paused.
 * @utility
 * @version 2.15.0
 */
bool AgentEngine::is_session_paused(const std::string& key) const {
    std::lock_guard<std::mutex> guard(pause_mutex_);
    return paused_sessions_.count(key) > 0;
}

/**
 * @brief Wait while this run's session is paused (gh#233).
 *
 * Polls in 100 ms steps so an interrupt (handle-wide or this run's own)
 * ends the wait without needing its own notification.
 *
 * @param ctx Loop context.
 * @return true when the wait ended by an interrupt.
 * @utility
 * @version 2.15.0
 */
bool AgentEngine::wait_while_session_paused(LoopContext& ctx) {
    std::unique_lock<std::mutex> lock(pause_mutex_);
    bool logged = false;
    bool interrupted = false;
    while (paused_sessions_.count(ctx.session_key) > 0 && !interrupted) {
        if (!logged) {
            logger->info("Session '{}' paused at a generation boundary",
                         ctx.session_key);
            logged = true;
        }
        pause_cv_.wait_for(lock, std::chrono::milliseconds(100));
        interrupted = interrupt_flag_.load() || run_cancel_flag().load();
    }
    return interrupted;
}

/**
 * @brief Whether a session's in-flight run carries an interrupt (gh#158).
 * @param key Session key.
 * @return true when that run exists and is flagged.
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::session_interrupted(const std::string& key) const {
    std::lock_guard<std::mutex> guard(runs_mutex_);
    auto it = active_runs_.find(key);
    return it != active_runs_.end()
        && it->second->interrupt.load(std::memory_order_acquire);
}

/**
 * @brief The cancel flag of this thread's run — see header (gh#158).
 * @return Reference to this run's cancel flag.
 * @utility
 * @version 2.13.0
 */
std::atomic<bool>& AgentEngine::run_cancel_flag() {
    auto run = this_thread_run();
    return run ? run->interrupt : interrupt_flag_;
}

/**
 * @brief Run a single conversation turn (stateful).
 *
 * gh#40 (v2.1.10): after the agent loop reaches top-level COMPLETE,
 * drains any messages enqueued mid-generation via
 * `queue_user_message` as additional turns under the same call.
 * gh#99 (v2.8.0): the drain loop is shared with run_turn_as via run_drain_loop.
 *
 * @param input User input string.
 * @return Result messages from engine.
 * @req REQ-LOOP-001
 * @version 2.13.0
 */
std::vector<Message> AgentEngine::run_turn(const std::string& input) {
    // gh#40 (v2.1.10): the drain loop turns mid-generation queued user
    // messages into subsequent turns at this single top-level COMPLETE
    // boundary. running_flag_ lets the facade reject
    // entropic_queue_user_message with INVALID_STATE when idle.
    //
    // gh#144 (v2.12.0): claim only if the caller has not already. The
    // facade claims BEFORE calling in, and must keep the claim until it
    // has finished serialising results out of conversation_ — if this
    // function released the flag on its way out, a second thread could
    // start appending to that vector while the first was still reading it.
    // A direct engine caller (tests, embedders) still gets is_running()
    // set for the duration, preserving the gh#40 contract.
    const bool owns_turn = try_begin_turn();
    auto& convo = active_conversation();
    auto prompt = system_prompt_copy();
    if (convo.messages.empty() && !prompt.empty()) {
        Message sys;
        sys.role = "system";
        sys.content = std::move(prompt);
        convo.messages.push_back(std::move(sys));
    }
    auto result = run_drain_loop(input, /*tier_override=*/"");
    if (owns_turn) { end_turn(); }
    return result;
}

/**
 * @brief Run one turn under a named tier's grammar/identity (gh#99).
 *
 * The tier's grammar + samplers apply to THIS call (via the tier_override that
 * pre-locks the tier, skipping routing). The tier's system prompt is seeded
 * only when the conversation is empty (the first call on a fresh handle) — on a
 * stateful handle that interleaves tiers, later calls switch grammar per call
 * but keep the existing system prompt + accumulated history. For isolated
 * per-kind runs (e.g. distinct game-agent identities), clear context between
 * calls or use a fresh handle.
 *
 * @param tier Tier to lock this call to.
 * @param input User input string.
 * @return Result messages.
 * @req REQ-IDEN-001
 * @version 2.12.0
 */
std::vector<Message> AgentEngine::run_turn_as(const std::string& tier,
                                              const std::string& input) {
    // gh#144 (v2.12.0): see run_turn(const std::string&) — claim only if
    // the caller has not already.
    const bool owns_turn = try_begin_turn();
    seed_system_prompt_for_tier(tier);
    auto result = run_drain_loop(input, tier);
    if (owns_turn) { end_turn(); }
    return result;
}

/**
 * @brief Register (or replace) one workspace's assembled prompts (gh#179).
 * @param workspace Workspace name.
 * @param prompts Assembled prompts.
 * @req REQ-MCP-027
 * @version 2.14.0
 */
void AgentEngine::set_workspace_prompts(const std::string& workspace,
                                        WorkspacePrompts prompts) {
    logger->info("[workspace] '{}' prompts set: default {} chars, {} tier(s)",
                 workspace, prompts.default_prompt.size(),
                 prompts.tier_prompts.size());
    std::lock_guard<std::mutex> guard(prompt_mutex_);
    workspace_prompts_[workspace] = std::move(prompts);
}

/**
 * @brief Forget a workspace's prompts (gh#179).
 * @param workspace Workspace name.
 * @req REQ-MCP-027
 * @version 2.14.0
 */
void AgentEngine::clear_workspace_prompts(const std::string& workspace) {
    logger->info("[workspace] '{}' prompts cleared — its sessions use the "
                 "handle's", workspace);
    std::lock_guard<std::mutex> guard(prompt_mutex_);
    workspace_prompts_.erase(workspace);
}

/**
 * @brief Record a session's workspace (gh#179).
 * @param session Session key.
 * @param workspace Workspace name.
 * @req REQ-MCP-027
 * @version 2.14.0
 */
void AgentEngine::bind_session_workspace(const std::string& session,
                                         const std::string& workspace) {
    std::lock_guard<std::mutex> guard(prompt_mutex_);
    session_workspace_[session] = workspace;
}

/**
 * @brief A session's workspace prompt for a tier (gh#179).
 * @param session Session key.
 * @param tier Tier name; "" = untiered default.
 * @return The prompt, or nullopt when unbound or not provided.
 * @utility
 * @version 2.14.0
 */
std::optional<std::string> AgentEngine::workspace_prompt_for(
    const std::string& session, const std::string& tier) const {
    std::lock_guard<std::mutex> guard(prompt_mutex_);
    std::optional<std::string> out;
    auto bound = session_workspace_.find(session);
    auto ws = bound == session_workspace_.end()
        ? workspace_prompts_.end() : workspace_prompts_.find(bound->second);
    if (ws != workspace_prompts_.end() && tier.empty()) {
        out = ws->second.default_prompt;
    } else if (ws != workspace_prompts_.end()) {
        auto t = ws->second.tier_prompts.find(tier);
        if (t != ws->second.tier_prompts.end()) { out = t->second; }
    }
    return out;
}

/**
 * @brief The untiered prompt a fresh conversation in `session` gets (gh#179).
 * @param session Session key.
 * @return The workspace's default prompt when the session is bound to a
 *         workspace that has one, else the handle's system prompt.
 * @req REQ-MCP-027
 * @version 2.14.0
 */
std::string AgentEngine::session_system_prompt(const std::string& session) const {
    auto ws = workspace_prompt_for(session, "");
    std::lock_guard<std::mutex> guard(prompt_mutex_);
    return ws.value_or(system_prompt_);
}

/**
 * @brief Seed a tier's system prompt on an empty conversation (gh#99).
 *
 * Precedence: the session's workspace prompt for the tier (gh#179,
 * v2.14.0), then `tier_info_[tier].system_prompt`, then the session's
 * untiered prompt. No-op once the conversation has started — like
 * run_turn's first-turn seeding, the system prompt is NOT re-seeded
 * mid-session when a later run_turn_as names a different tier (the
 * grammar/samplers still switch; only the prompt persists). See run_turn_as.
 * @param tier Tier whose system prompt to seed.
 * v2.14.7: reads the tier prompt through tier_system_prompt, which locks.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
void AgentEngine::seed_system_prompt_for_tier(const std::string& tier) {
    auto& convo = active_conversation();
    if (!convo.messages.empty()) { return; }
    auto sp = workspace_prompt_for(active_session_key(), tier);
    if (!sp) {
        auto tp = tier_system_prompt(tier);  // locks tier_info_mutex_
        if (!tp.empty()) { sp = std::move(tp); }
    }
    if (!sp) { sp = system_prompt_copy(); }
    if (sp->empty()) { return; }
    Message sys;
    sys.role = "system";
    sys.content = *sp;
    convo.messages.push_back(std::move(sys));
}

/**
 * @brief Shared drain loop for run_turn / run_turn_as (gh#99).
 * @param pending First user turn for this call.
 * @param tier_override Tier to lock the run to ("" = route).
 * @return Result messages from the final turn.
 * @utility
 * @version 2.14.5
 */
std::vector<Message> AgentEngine::run_drain_loop(
    std::string pending, const std::string& tier_override) {
    std::vector<Message> result;
    while (true) {
        Message usr;
        usr.role = "user";
        usr.content = pending;
        auto& convo = active_conversation();
        const size_t turn_begin = convo.messages.size();
        convo.messages.push_back(std::move(usr));

        size_t sent_len = convo.messages.size();
        // copy — run() may mutate
        result = run(convo.messages, tier_override);
        // gh#209/#212: a failed turn is rolled back, and the queue waits —
        // draining on would bury the failure under the next turn's result.
        if (!settle_turn(convo, result, turn_begin, sent_len)) { break; }
        auto next = pop_queued_user_message();
        if (!next.has_value()) { break; }
        fire_queue_consumed(*next, user_message_queue_depth());
        pending = std::move(*next);
    }
    return result;
}

/**
 * @brief Multimodal-aware run_turn overload (gh#37, v2.1.8).
 *
 * Takes a pre-built list of messages and preserves their
 * `content_parts` end-to-end (no string flattening). Each input
 * message is appended verbatim to the engine's conversation history
 * before the agent loop runs. If the conversation is empty and the
 * caller did not supply a system message, the engine's configured
 * `system_prompt_` is prepended first — matching the single-string
 * overload's first-turn behavior.
 *
 * @param new_messages Messages to add this turn.
 * @return Result messages from the loop.
 * @utility
 * @version 2.1.10
 */
/**
 * @brief Prepend the configured system prompt if this turn needs it.
 * @param new_messages The messages the caller is adding this turn.
 * @utility
 * @version 2.13.0
 */
void AgentEngine::seed_system_prompt(
    const std::vector<Message>& new_messages) {
    bool caller_has_system = false;
    for (const auto& m : new_messages) {
        if (m.role == "system") { caller_has_system = true; break; }
    }
    auto& convo = active_conversation();
    auto prompt = system_prompt_copy();
    if (convo.messages.empty() && !prompt.empty()
            && !caller_has_system) {
        Message sys;
        sys.role = "system";
        sys.content = std::move(prompt);
        convo.messages.push_back(std::move(sys));
    }
}

/**
 * @brief Pull the next queued user message into `pending` (gh#40).
 * @param pending Out: cleared and set to the next user turn.
 * @return true if a queued message was dequeued; false if empty.
 * @utility
 * @version 2.3.7
 */
bool AgentEngine::prepare_next_turn(std::vector<Message>& pending) {
    auto next = pop_queued_user_message();
    if (!next.has_value()) { return false; }
    fire_queue_consumed(*next, user_message_queue_depth());
    Message usr;
    usr.role = "user";
    usr.content = std::move(*next);
    pending.clear();
    pending.push_back(std::move(usr));
    return true;
}

/**
 * @brief Run a stateful turn, draining any queued user messages (gh#40).
 * @param new_messages Messages to add this turn.
 * @return Full result messages from the engine loop.
 * @req REQ-LOOP-001
 * @version 2.14.5
 */
std::vector<Message> AgentEngine::run_turn(std::vector<Message> new_messages) {
    // gh#40 (v2.1.10): mirror the single-string overload's drain
    // loop. Queued messages enqueued via entropic_queue_user_message
    // become subsequent plain-text user turns at this top-level
    // boundary (no content_parts — the queue ABI is text-only).
    // gh#144 (v2.12.0): see run_turn(const std::string&).
    const bool owns_turn = try_begin_turn();
    seed_system_prompt(new_messages);
    auto& convo = active_conversation();
    std::vector<Message> pending = std::move(new_messages);
    std::vector<Message> result;
    while (true) {
        const size_t turn_begin = convo.messages.size();
        for (auto& m : pending) {
            convo.messages.push_back(std::move(m));
        }
        size_t sent_len = convo.messages.size();
        result = run(convo.messages);
        // gh#209/#212: see run_drain_loop.
        if (!settle_turn(convo, result, turn_begin, sent_len)
            || !prepare_next_turn(pending)) { break; }
    }
    if (owns_turn) { end_turn(); }
    return result;
}

namespace {

/// @brief What a streaming turn's chunk callback needs (v2.14.0).
struct StreamChunkCtx {
    StreamThinkFilter* filter;  ///< Consumer-facing filter
    int* cancel;                ///< Consumer's cancel flag, nullable
    AgentEngine* engine;        ///< Fallback interrupt target
};

/**
 * @brief Chunk callback shared by both run_streaming overloads.
 *
 * gh#205 (v2.14.0): a set cancel flag stops THIS run only, through
 * cancel_current_run(). Both overloads used to call AgentEngine::interrupt(),
 * which is handle-wide by design (gh#158) — so on a host serving several
 * clients, one client cancelling its stream killed every other client's turn.
 * gh#158 moved the pause-prompt site and missed these two, which were also
 * byte-identical copies of each other. The handle-wide interrupt remains the
 * fallback only when no run scope is installed on this thread.
 *
 * @param t Chunk text.
 * @param l Chunk length.
 * @param ud StreamChunkCtx.
 * @callback
 * @version 2.14.0
 */
void on_stream_chunk(const char* t, size_t l, void* ud) {
    auto* c = static_cast<StreamChunkCtx*>(ud);
    if (c->cancel != nullptr && *c->cancel != 0) {
        if (!entropic::cancel_current_run()) { c->engine->interrupt(); }
        return;
    }
    c->filter->on_token(t, l);
}

}  // namespace

/**
 * @brief Run a streaming conversation turn (stateful).
 * @param input User input.
 * @param on_token Consumer callback (filtered, UTF-8 aligned).
 * @param user_data Consumer context.
 * @param cancel_flag Polled per-token, nullable.
 * @param tier Tier or identity to lock this turn to; "" routes
 *             as usual (gh#205, v2.14.0).
 * @return 0=OK, 1=cancelled, 2=error.
 * @req REQ-LOOP-001
 * @req REQ-LOOP-008
 * @version 2.14.2
 */
int AgentEngine::run_streaming(
    const std::string& input,
    TokenCallback on_token,
    void* user_data,
    int* cancel_flag,
    const std::string& tier)
{
    if (session_logger_) {
        session_logger_->log_user_input(input);
    }

    StreamThinkFilter filter(on_token, user_data);
    if (session_logger_ && session_logger_->is_open()) {
        filter.set_raw_callback(
            SessionLogger::raw_token_callback,
            session_logger_);
    }

    StreamChunkCtx sctx{&filter, cancel_flag, this};
    // gh#208 (v2.14.2): this run's sink, published to this run's thread. It
    // was stored in the handle-wide callbacks_ slot, where a concurrent
    // streaming run overwrote it: tokens crossed between clients, and the
    // first run to return left the other streaming into a dead frame.
    RunStreamScope stream_scope(on_stream_chunk, &sctx);

    // gh#205: a tier (or identity) locks this turn exactly as run_turn_as does.
    auto result = tier.empty() ? run_turn(input) : run_turn_as(tier, input);
    filter.flush();

    if (session_logger_) {
        session_logger_->end_turn();
    }
    if (cancel_flag && *cancel_flag) { return 1; }
    return 0;
}

/**
 * @brief Concatenate user-role message text for session-log echo.
 * @param messages Incoming messages for the streaming turn.
 * @return Newline-joined user text (skips system/assistant turns).
 * @utility
 * @version 2.1.8
 */
static std::string concat_user_echo(
    const std::vector<Message>& messages) {
    std::string echo;
    for (const auto& m : messages) {
        if (m.role != "user" || m.content.empty()) { continue; }
        if (!echo.empty()) { echo += '\n'; }
        echo += m.content;
    }
    return echo;
}

/**
 * @brief Multimodal-aware streaming run_turn overload (gh#37, v2.1.8).
 *
 * Mirrors the single-string streaming variant — same stream filter,
 * cancel polling, session logger wiring — but consumes a pre-built
 * message list with `content_parts` preserved.
 *
 * @param new_messages Messages to add this turn.
 * @param on_token Filtered token callback.
 * @param user_data Consumer context.
 * @param cancel_flag Per-token cancel poll, nullable.
 * @return 0=OK, 1=cancelled, 2=error.
 * @req REQ-LOOP-001
 * @req REQ-LOOP-008
 * @version 2.14.2
 */
int AgentEngine::run_streaming(
    std::vector<Message> new_messages,
    TokenCallback on_token,
    void* user_data,
    int* cancel_flag)
{
    if (session_logger_) {
        session_logger_->log_user_input(concat_user_echo(new_messages));
    }

    StreamThinkFilter filter(on_token, user_data);
    if (session_logger_ && session_logger_->is_open()) {
        filter.set_raw_callback(
            SessionLogger::raw_token_callback,
            session_logger_);
    }

    StreamChunkCtx sctx{&filter, cancel_flag, this};
    // gh#208 (v2.14.2): this run's sink, published to this run's thread. It
    // was stored in the handle-wide callbacks_ slot, where a concurrent
    // streaming run overwrote it: tokens crossed between clients, and the
    // first run to return left the other streaming into a dead frame.
    RunStreamScope stream_scope(on_stream_chunk, &sctx);

    auto result = run_turn(std::move(new_messages));
    filter.flush();

    if (session_logger_) {
        session_logger_->end_turn();
    }
    if (cancel_flag && *cancel_flag) { return 1; }
    return 0;
}

/**
 * @brief Clear conversation history.
 * @utility
 * @version 2.12.0
 */
void AgentEngine::clear_conversation() {
    active_conversation().clear();
    logger->info("conversation cleared");
}

/**
 * @brief Get conversation message count.
 *
 * TOTAL over keys (gh#158): an active key that is not in the map answers 0
 * rather than throwing. `.at()` here reached the C ABI through
 * `entropic_context_count`, where an escaping `std::out_of_range` is a
 * `std::terminate` — the host dies because it asked how long a
 * conversation was. Two ordinary sequences produce an absent key: dropping
 * the session that is still the active one, and a concurrent run
 * publishing its key (see `set_active_session`).
 *
 * @return Number of messages, or 0 when the active session is unknown.
 * @utility
 * @version 2.13.0 [reviewed]
 */
size_t AgentEngine::message_count() const {
    const auto key = active_session_key();
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    auto it = conversations_.find(key);
    return it == conversations_.end() ? 0 : it->second.count();
}

// ── Keyed conversation accessors (gh#144; locked for gh#165) ───

/**
 * @brief Messages held by a named session — see header.
 * @param key Session key.
 * @return That session's messages; empty when the key is unknown.
 * @utility
 * @version 2.13.0
 */
std::vector<Message> AgentEngine::messages_for(const std::string& key) const {
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    auto it = conversations_.find(key);
    return it == conversations_.end() ? std::vector<Message>{}
                                      : it->second.messages;
}

/**
 * @brief Message count for a named session — see header.
 * @param key Session key.
 * @return Count, or 0 when the key is unknown.
 * @utility
 * @version 2.13.0
 */
std::size_t AgentEngine::message_count_for(const std::string& key) const {
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    auto it = conversations_.find(key);
    return it == conversations_.end() ? 0 : it->second.count();
}

/**
 * @brief Clear one session's history, keeping the session — see header.
 * @param key Session key.
 * @utility
 * @version 2.13.0
 */
void AgentEngine::clear_conversation_for(const std::string& key) {
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    auto it = conversations_.find(key);
    if (it != conversations_.end()) { it->second.clear(); }
}

/**
 * @brief Forget a session entirely — see header.
 * @param key Session key.
 * @return true when a session was dropped or cleared.
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::drop_session(const std::string& key) {
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    if (key.empty()) {
        conversations_[key].clear();
        return true;
    }
    return conversations_.erase(key) > 0;
}

/**
 * @brief Keys of every session the engine holds — see header.
 * @return Session keys, unordered.
 * @utility
 * @version 2.13.0
 */
std::vector<std::string> AgentEngine::session_keys() const {
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    std::vector<std::string> keys;
    keys.reserve(conversations_.size());
    for (const auto& [k, v] : conversations_) { keys.push_back(k); }
    return keys;
}

/**
 * @brief Replace one session's conversation wholesale (gh#165) — see header.
 *
 * Refuses the RUNNING session and only that one. "Busy handle" would be the
 * wrong rule: the conversation a turn appends to is the one that must not be
 * swapped under it, and every other session is inert from that turn's point
 * of view.
 *
 * @param key Session key.
 * @param messages Replacement conversation.
 * @return true when replaced; false when a run on that key is in flight.
 * @req REQ-LOOP-010
 * @utility
 * @version 2.13.0
 */
bool AgentEngine::set_session_messages(const std::string& key,
                                       std::vector<Message> messages) {
    {
        std::lock_guard<std::mutex> guard(runs_mutex_);
        if (active_runs_.count(key) > 0) {
            logger->warn("session_context_set('{}') refused: a run on that "
                         "session is in flight", key);
            return false;
        }
    }
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    auto& convo = conversations_[key];
    convo.messages = std::move(messages);
    logger->info("Session '{}' conversation restored: {} messages", key,
                 convo.messages.size());
    return true;
}

/**
 * @brief Get conversation messages.
 * @return Const reference to messages.
 * @utility
 * @version 2.13.0 [reviewed]
 */
const std::vector<Message>& AgentEngine::get_messages() const {
    static const std::vector<Message> kNoMessages;
    const auto key = active_session_key();
    // The lock guards the LOOKUP, not the returned reference — an
    // `unordered_map` insert on another thread rehashes the bucket array,
    // and traversing it mid-rehash is undefined behaviour whatever the
    // caller does afterwards. Mapped values do not move on rehash, which is
    // why this container was chosen (see the member's doc), so the
    // reference stays valid for as long as the entry does. A caller that
    // needs more than that wants the keyed sibling `messages_for`, which
    // returns by value; this overload survives for pre-v2.12.0 callers.
    std::lock_guard<std::mutex> guard(conversations_mutex_);
    auto it = conversations_.find(key);
    return it == conversations_.end() ? kNoMessages : it->second.messages;
}

// ── Mid-generation user-message queue (gh#40, v2.1.10) ─────────

/**
 * @brief Enqueue a user message subject to the configured cap.
 * @utility
 * @version 2.1.10
 */
bool AgentEngine::queue_user_message(const std::string& message) {
    std::lock_guard lock(queue_mutex_);
    int cap = loop_config_.message_queue_capacity;
    if (cap < 0) { cap = 0; }
    if (user_message_queue_.size()
            >= static_cast<size_t>(cap)) {
        return false;
    }
    user_message_queue_.push_back(message);
    logger->info("queued mid-gen user message: depth={}",
                 user_message_queue_.size());
    return true;
}

/**
 * @brief Read queue depth under the queue mutex.
 * @utility
 * @version 2.1.10
 */
size_t AgentEngine::user_message_queue_depth() const {
    std::lock_guard lock(queue_mutex_);
    return user_message_queue_.size();
}

/**
 * @brief Drop all queued messages atomically.
 * @utility
 * @version 2.1.10
 */
void AgentEngine::clear_user_message_queue() {
    std::lock_guard lock(queue_mutex_);
    size_t dropped = user_message_queue_.size();
    user_message_queue_.clear();
    if (dropped > 0) {
        logger->info("cleared mid-gen queue: dropped={}", dropped);
    }
}

/**
 * @brief Update the runtime cap (in-place on LoopConfig).
 * @utility
 * @version 2.1.10
 */
void AgentEngine::set_message_queue_capacity(int cap) {
    std::lock_guard lock(queue_mutex_);
    loop_config_.message_queue_capacity = cap < 0 ? 0 : cap;
}

/**
 * @brief Pop the head of the queue if non-empty (FIFO).
 * @utility
 * @version 2.1.10
 */
std::optional<std::string>
AgentEngine::pop_queued_user_message() {
    std::lock_guard lock(queue_mutex_);
    if (user_message_queue_.empty()) {
        return std::nullopt;
    }
    std::string front = std::move(user_message_queue_.front());
    user_message_queue_.pop_front();
    return front;
}

/**
 * @brief Notify the consumer that a queued message is being injected.
 * @utility
 * @version 2.1.10
 */
void AgentEngine::fire_queue_consumed(const std::string& consumed,
                                      size_t remaining) {
    if (queue_observer_ != nullptr) {
        queue_observer_(
            consumed.c_str(), remaining, queue_observer_data_);
    }
}

/**
 * @brief Persistent slot setter; survives set_callbacks() shuffles.
 * @utility
 * @version 2.1.10
 */
void AgentEngine::set_queue_observer(
    void (*observer)(const char*, size_t, void*),
    void* user_data) {
    queue_observer_ = observer;
    queue_observer_data_ = user_data;
}

/**
 * @brief Wire the persistent state-observer slot.
 *
 * Forwarded to ResponseGenerator so the PAUSED transition that
 * ResponseGenerator emits during handle_pause also reaches the
 * persistent slot. The legacy `EngineCallbacks::on_state_change`
 * remains supported in parallel for in-tree callers (tests etc.).
 *
 * @req REQ-LOOP-001
 * @version 2.1.10
 */
void AgentEngine::set_state_observer(
    void (*observer)(int, void*),
    void* user_data) {
    state_observer_ = observer;
    state_observer_data_ = user_data;
    response_generator_.set_state_observer(observer, user_data);
}

// ── Directive hooks (v2.0.2) ────────────────────────────────

/**
 * @brief Build ToolExecutorHooks wired to this engine's DirectiveProcessor.
 * @return Configured hooks.
 * @utility
 * @version 2.0.2
 */
ToolExecutorHooks AgentEngine::build_directive_hooks() {
    ToolExecutorHooks hooks;
    hooks.process_directives = [](
        LoopContext& ctx,
        const std::vector<const Directive*>& dirs,
        void* ud) -> DirectiveResult {
        return static_cast<AgentEngine*>(ud)
            ->directive_processor().process(ctx, dirs);
    };
    hooks.user_data = this;
    return hooks;
}

// ── Tier resolution (v2.0.2) ────────────────────────────────

/**
 * @brief Store pre-resolved tier context info.
 * @param name Tier name.
 * @param info Context info.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
void AgentEngine::set_tier_info(
    const std::string& name,
    const ChildContextInfo& info)
{
    std::unique_lock lock(tier_info_mutex_);
    tier_info_[name] = info;
}

/**
 * @brief Forget a tier's context info (gh#225).
 * @param name Tier name.
 * @req REQ-IDEN-002
 * @version 2.14.7
 */
void AgentEngine::remove_tier_info(const std::string& name) {
    std::unique_lock lock(tier_info_mutex_);
    tier_info_.erase(name);
}

/**
 * @brief Whether a tier name is known (gh#99).
 * @param name Tier name.
 * @return true if the tier has resolved context info.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
bool AgentEngine::has_tier(const std::string& name) const {
    std::shared_lock lock(tier_info_mutex_);
    return tier_info_.count(name) > 0;
}

/**
 * @brief Return allowed tool names for a tier (gh#121 regression test hook).
 * @param name Tier name.
 * @return Allowed tools, empty when tier unknown or no filter registered.
 * @req REQ-IDEN-001
 * @req REQ-LOOP-004
 * @version 2.14.7
 */
std::vector<std::string> AgentEngine::get_tier_allowed_tools(
    const std::string& name) const {
    std::shared_lock lock(tier_info_mutex_);
    auto it = tier_info_.find(name);
    if (it == tier_info_.end()) { return {}; }
    return it->second.allowed_tools;
}

/**
 * @brief A tier's resolved system prompt (gh#98).
 * @param name Tier name.
 * @return The tier's system prompt, or "" if unknown.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
std::string AgentEngine::tier_system_prompt(
    const std::string& name) const {
    std::shared_lock lock(tier_info_mutex_);
    auto it = tier_info_.find(name);
    return it == tier_info_.end() ? std::string{} : it->second.system_prompt;
}

/**
 * @brief A tier's settings for one phase (gh#255).
 * @param tier Tier name.
 * @param phase Phase name.
 * @return The phase, or nullopt when the tier does not declare it.
 * @req REQ-IDEN-004
 * @version 2.14.8
 */
std::optional<PhaseConfig> AgentEngine::resolve_phase(
    const std::string& tier, const std::string& phase) const {
    std::shared_lock lock(tier_info_mutex_);
    std::optional<PhaseConfig> out;
    auto it = tier_info_.find(tier);
    if (it != tier_info_.end()) {
        auto p = it->second.phases.find(phase);
        if (p != it->second.phases.end()) { out = p->second; }
    }
    return out;
}

/**
 * @brief The phases a tier declares, sorted (gh#255).
 * @param tier Tier name.
 * @return Phase names; empty for an unknown tier or one with none.
 * @req REQ-IDEN-004
 * @version 2.14.8
 */
std::vector<std::string> AgentEngine::declared_phases(
    const std::string& tier) const {
    std::shared_lock lock(tier_info_mutex_);
    std::vector<std::string> names;
    auto it = tier_info_.find(tier);
    if (it != tier_info_.end()) {
        for (const auto& kv : it->second.phases) { names.push_back(kv.first); }
    }
    std::sort(names.begin(), names.end());
    return names;
}

/**
 * @brief The bash_commands in force for (tier, phase) (gh#257).
 * @param tier Tier name.
 * @param phase Active phase.
 * @return The phase's list when it sets one, else the tier's; nullopt
 *         when neither declares one.
 * @req REQ-MCP-028
 * @version 2.14.8
 */
std::optional<std::vector<std::string>> AgentEngine::resolve_bash_commands(
    const std::string& tier, const std::string& phase) const {
    std::shared_lock lock(tier_info_mutex_);
    std::optional<std::vector<std::string>> out;
    auto it = tier_info_.find(tier);
    if (it != tier_info_.end()) {
        auto p = it->second.phases.find(phase);
        bool phase_sets = p != it->second.phases.end()
                       && p->second.bash_commands.has_value();
        out = phase_sets ? p->second.bash_commands : it->second.bash_commands;
    }
    return out;
}

/**
 * @brief Mark a tier as relay-on-single-delegate.
 * @param name Tier name.
 * @req REQ-DELEG-003
 * @version 2.0.11
 */
void AgentEngine::set_relay_single_delegate(const std::string& name) {
    relay_single_delegate_tiers_.insert(name);
}

/**
 * @brief Store handoff rules.
 * @param rules Source tier → valid targets.
 * @req REQ-IDEN-003
 * @req REQ-IDEN-001
 * @version 2.0.2
 */
void AgentEngine::set_handoff_rules(
    const std::unordered_map<std::string,
        std::vector<std::string>>& rules)
{
    handoff_rules_ = rules;
    wire_internal_tier_resolution();
}

/**
 * @brief Wire internal TierResolutionInterface from stored data.
 *
 * v2.14.0 (gh#179): a child delegated from a workspace-bound session gets
 * the workspace's prompt for its tier, so the project context a session
 * runs under follows its delegations.
 *
 * @return ChildContextInfo for the named tier, resolved from the
 *         engine's stored tier data; info.valid is false when unknown.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
ChildContextInfo AgentEngine::tri_resolve_tier(
    const std::string& name, void* ud) {
    auto* self = static_cast<AgentEngine*>(ud);
    ChildContextInfo info;
    bool known = false;
    {
        std::shared_lock lock(self->tier_info_mutex_);
        auto it = self->tier_info_.find(name);
        known = it != self->tier_info_.end();
        if (known) { info = it->second; }
    }
    if (!known) {
        info.valid = false;
    } else {
        info.system_prompt = self->workspace_prompt_for(
                                 self->active_session_key(), name)
                                 .value_or(info.system_prompt);
    }
    return info;
}

/**
 * @brief Check if a tier exists in the tier info map.
 * @param name Tier name.
 * @param ud AgentEngine pointer.
 * @return true if tier exists.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
bool AgentEngine::tri_tier_exists(const std::string& name, void* ud) {
    return static_cast<AgentEngine*>(ud)->has_tier(name);
}

/**
 * @brief Get handoff targets for a tier.
 * @param name Source tier name.
 * @param ud AgentEngine pointer.
 * @return List of target tier names.
 * @req REQ-IDEN-001
 * @req REQ-IDEN-003
 * @version 2.0.2
 */
std::vector<std::string> AgentEngine::tri_get_handoff_targets(
    const std::string& name, void* ud) {
    auto* self = static_cast<AgentEngine*>(ud);
    auto it = self->handoff_rules_.find(name);
    std::vector<std::string> result;
    if (it != self->handoff_rules_.end()) { result = it->second; }
    return result;
}

/**
 * @brief Join a vector of strings with comma separators.
 * @param v Strings to join.
 * @return CSV string.
 * @utility
 * @version 2.9.18
 */
static std::string join_csv(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) {
        if (!out.empty()) { out += ','; }
        out += s;
    }
    return out;
}

/**
 * @brief Get a named parameter for a tier.
 * @param name Tier name.
 * @param param Parameter name.
 * @param ud AgentEngine pointer.
 * @return Parameter value string.
 * @utility
 * @version 2.0.2
 */
/**
 * @brief Look up named tier parameter (TierResolutionInterface trampoline).
 *
 * Surfaces explicit_completion, max_iterations, max_tool_calls_per_turn,
 * max_consecutive_empty_turns, and allowed_tools from pre-resolved
 * ChildContextInfo. Returns empty string when tier or param is not found,
 * or when a numeric override is unset (-1).
 *
 * @param name Tier name.
 * @param param Parameter key.
 * @param ud Untyped AgentEngine* pointer.
 * @return String value, empty if tier or param unknown.
 * @req REQ-IDEN-001
 * @version 2.14.7
 */
std::string AgentEngine::tri_get_tier_param(const std::string& name,
    const std::string& param, void* ud) {
    auto* self = static_cast<AgentEngine*>(ud);
    std::shared_lock lock(self->tier_info_mutex_);
    auto it = self->tier_info_.find(name);
    if (it == self->tier_info_.end()) { return ""; }
    const auto& info = it->second;
    std::string result;
    if (param == "explicit_completion") {
        result = info.explicit_completion ? "true" : "false";
    }
    if (param == "max_iterations" && info.max_iterations_override >= 0) {
        result = std::to_string(info.max_iterations_override);
    }
    if (param == "max_tool_calls_per_turn"
        && info.max_tool_calls_per_turn_override >= 0) {
        result = std::to_string(info.max_tool_calls_per_turn_override);
    }
    if (param == "max_consecutive_empty_turns"
        && info.max_consecutive_empty_turns_override >= 0) {
        result = std::to_string(info.max_consecutive_empty_turns_override);
    }
    if (param == "allowed_tools" && !info.allowed_tools.empty()) {
        result = join_csv(info.allowed_tools);
    }
    return result;
}

/**
 * @brief Wire internal tier resolution callbacks into the delegation manager.
 * @req REQ-IDEN-001
 * @version 2.0.2
 */
void AgentEngine::wire_internal_tier_resolution() {
    TierResolutionInterface tri;
    tri.resolve_tier = &AgentEngine::tri_resolve_tier;
    tri.tier_exists = &AgentEngine::tri_tier_exists;
    tri.get_handoff_targets = &AgentEngine::tri_get_handoff_targets;
    tri.get_tier_param = &AgentEngine::tri_get_tier_param;
    tri.user_data = this;
    set_tier_resolution(tri);
}

} // namespace entropic
