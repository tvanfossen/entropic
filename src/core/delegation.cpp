// SPDX-License-Identifier: Apache-2.0
/**
 * @file delegation.cpp
 * @brief DelegationManager implementation.
 *
 * Ports Python's DelegationManager. Child loop creation, sandbox
 * lifecycle, pipeline execution, todo list save/restore.
 *
 * v2.1.5 (gh#29): sandbox replaces worktree. The engine no longer
 * touches the user's git repo. Delegation output flows back via a
 * unified-diff patch produced by SandboxManager::finalize_sandbox().
 *
 * @version 2.1.5
 */

#include <entropic/core/delegation.h>
#include <entropic/types/run_scope.h>  // kStateScopeSep (gh#177)

#include <atomic>
#include <cstdint>
#include <entropic/core/engine_types.h>
#include <entropic/mcp/utf8_sanitize.h>
#include <entropic/types/logging.h>

#include "message_json.h"
#include "turn_failure.h"

#include <nlohmann/json.hpp>

#include <algorithm>

static auto logger = entropic::log::get("core.delegation");

namespace entropic {

// ── Construction ─────────────────────────────────────────

/**
 * @brief Construct with engine loop callback and tier resolution.
 * @param run_child Callback to run child engine loop.
 * @param run_child_data Opaque pointer for run_child.
 * @param tier_resolution Tier resolution interface.
 * @param repo_dir Optional project root (informational metadata).
 * @param sandbox_mgr Non-owning, engine-scoped sandbox manager.
 * @utility
 * @version 2.1.6
 */
DelegationManager::DelegationManager(
    RunChildLoopFn run_child,
    void* run_child_data,
    const TierResolutionInterface& tier_resolution,
    const std::filesystem::path& repo_dir,
    SandboxManager* sandbox_mgr)
    : run_child_fn_(run_child),
      run_child_data_(run_child_data),
      tier_res_(tier_resolution),
      sandbox_mgr_(sandbox_mgr),
      repo_dir_(repo_dir) {
}

/**
 * @brief Set todo list save/restore callbacks.
 * @param callbacks Todo callbacks.
 * @utility
 * @version 1.8.6
 */
void DelegationManager::set_todo_callbacks(const TodoCallbacks& callbacks) {
    todo_callbacks_ = callbacks;
}

/**
 * @brief Install the per-stage pipeline hooks (gh#246).
 * @param hooks Stage hooks.
 * @req REQ-DELEG-004
 * @version 2.15.0
 */
void DelegationManager::set_stage_hooks(const StageHooks& hooks) {
    stage_hooks_ = hooks;
}

/**
 * @brief Set directory swap callback for ScopedSandbox.
 * @param swap_fn Directory swap callback.
 * @param user_data Opaque pointer for swap_fn.
 * @utility
 * @version 2.1.5
 */
void DelegationManager::set_dir_swap(
    ScopedSandbox::SwapDirFn swap_fn, void* user_data) {
    swap_dir_fn_ = swap_fn;
    swap_dir_data_ = user_data;
}

/**
 * @brief Set storage interface for delegation record persistence.
 * @param storage Storage callbacks (nullable).
 * @utility
 * @version 1.8.8
 */
void DelegationManager::set_storage(const StorageInterface* storage) {
    storage_ = storage;
}

/**
 * @brief Mint a sandbox/delegation id unique across siblings (gh#160).
 *
 * Falls back to the bare prefix when no sandbox manager is configured —
 * with isolation off there is no sandbox directory and no pending patch
 * to collide, so the id stays exactly what it has always been and the
 * logs a consumer greps for do not move.
 *
 * @param prefix Depth-derived stem ("d1", "d1r", "pipeline").
 * @return Unique id when sandboxed, `prefix` verbatim otherwise.
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
std::string DelegationManager::mint_delegation_id(
    const std::string& prefix) {
    if (sandbox_mgr_ == nullptr) {
        return prefix;
    }
    return sandbox_mgr_->next_delegation_id(prefix);
}

/**
 * @brief The directory a finishing delegation must restore (gh#160).
 *
 * The parent's ACTIVE root, not the project root: a delegation nested
 * inside another one must hand the tools back to the OUTER sandbox, or
 * the outer child's remaining turns write into the user's working tree
 * — precisely the guarantee gh#29 states and gh#160 found unwired.
 *
 * @param parent_ctx Context of the loop that issued this delegation.
 * @return Parent's active root, or `repo_dir_` at the top level.
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
std::filesystem::path DelegationManager::restore_root_for(
    const LoopContext& parent_ctx) const {
    if (!parent_ctx.active_root.empty()) {
        return std::filesystem::path(parent_ctx.active_root);
    }
    return repo_dir_;
}

/**
 * @brief Set delegation start/complete callbacks.
 * @param on_start Pre-delegation gate (nullable).
 * @param on_complete Post-delegation result (nullable).
 * @param user_data Forwarded to both callbacks.
 * @req REQ-DELEG-002
 * @version 2.1.5
 */
void DelegationManager::set_delegation_callbacks(
    ent_decision_t (*on_start)(const ent_delegation_request_t*, void*),
    ent_decision_t (*on_complete)(const ent_delegation_result_t*, void*),
    void* user_data) {
    delegation_start_cb_ = on_start;
    delegation_complete_cb_ = on_complete;
    delegation_cb_data_ = user_data;
}

/**
 * @brief Invoke `delegation_start_cb_` if registered.
 *
 * Builds the request descriptor and dispatches. Null callback defaults
 * to ACCEPT — the engine never refuses delegations without explicit
 * consumer opt-in.
 *
 * @param delegation_id Short id.
 * @param target_tier   Tier name.
 * @param task          Task description.
 * @param depth         Delegation depth.
 * @param is_pipeline   True for pipeline stages.
 * @return Decision from callback (or ACCEPT if null).
 * @req REQ-DELEG-002
 * @req REQ-DELEG-004
 * @version 2.1.6
 */
ent_decision_t DelegationManager::fire_start_cb(
    const std::string& delegation_id,
    const std::string& target_tier,
    const std::string& task,
    int depth,
    bool is_pipeline) {
    if (delegation_start_cb_ == nullptr) {
        return ENT_DECISION_ACCEPT;
    }
    ent_delegation_request_t req{};
    req.delegation_id = delegation_id.c_str();
    req.target_tier  = target_tier.c_str();
    req.task         = task.c_str();
    req.depth        = depth;
    req.is_pipeline  = is_pipeline ? 1 : 0;
    // Exception shield: per docs/architecture-cpp.md design rule #6,
    // exceptions do not cross .so boundaries. A buggy consumer
    // throwing a C++ exception out of the callback would otherwise
    // unwind through the engine's stack with undefined cleanup. Fail
    // safe by treating a throw as REJECT (gh#29 hardening).
    try {
        return delegation_start_cb_(&req, delegation_cb_data_);
    } catch (...) {
        logger->warn("delegation_start_cb threw for {}; treating as "
                     "REJECT (gh#29 exception shield)",
                     delegation_id);
        return ENT_DECISION_REJECT;
    }
}

/**
 * @brief Deliver a finalized patch to consumer or pending/.
 *
 * The complete callback is null-tolerant (default-deny → pending/).
 * If the callback returns REJECT the patch is also persisted to
 * pending/ for the consumer to recover later. The sandbox directory
 * is removed by the caller (`finalize_sandbox_for`) after this call
 * returns — independent of the consumer's decision (gh#29: engine
 * never retains writable state).
 *
 * @param sb_info        Sandbox identity.
 * @param sandbox_result Patch artifact.
 * @param result         Original delegation result.
 * @utility
 * @version 2.3.7
 */
/**
 * @brief Fill the C-ABI delegation-result struct from C++ values.
 * @param sb_info Sandbox identity.
 * @param sandbox_result Patch artifact.
 * @param result Original delegation result.
 * @param files_c NULL-terminated touched-files array (must outlive use).
 * @param files_len Number of touched files.
 * @return Filled ent_delegation_result_t (borrows the inputs).
 * @utility
 * @version 2.3.7
 */
static ent_delegation_result_t build_delegation_result_struct(
    const SandboxInfo& sb_info, const SandboxResult& sandbox_result,
    const DelegationResult& result,
    const std::vector<const char*>& files_c, size_t files_len) {
    ent_delegation_result_t res{};
    res.delegation_id     = sb_info.delegation_id.c_str();
    res.target_tier       = result.target_tier.c_str();
    res.success           = result.success ? 1 : 0;
    res.summary           = result.summary.c_str();
    res.patch             = sandbox_result.patch.c_str();
    res.patch_len         = sandbox_result.patch.size();
    res.files_touched     = files_c.data();
    res.files_touched_len = files_len;
    return res;
}

/**
 * @brief Deliver a finished sandbox patch to the completion callback.
 * @utility
 * @version 2.3.7
 */
void DelegationManager::deliver_sandbox_result(
    const SandboxInfo& sb_info,
    const SandboxResult& sandbox_result,
    const DelegationResult& result) {

    if (delegation_complete_cb_ == nullptr) {
        persist_pending_patch(sb_info, sandbox_result,
                              "no complete callback registered");
        return;
    }

    std::vector<std::string> files_owned;
    files_owned.reserve(sandbox_result.files_touched.size());
    for (const auto& p : sandbox_result.files_touched) {
        files_owned.push_back(p.string());
    }
    std::vector<const char*> files_c;
    files_c.reserve(files_owned.size() + 1);
    for (const auto& s : files_owned) { files_c.push_back(s.c_str()); }
    files_c.push_back(nullptr);

    ent_delegation_result_t res = build_delegation_result_struct(
        sb_info, sandbox_result, result, files_c, files_owned.size());

    ent_decision_t decision =
        invoke_complete_cb(res, sb_info.delegation_id);
    if (decision == ENT_DECISION_REJECT) {
        persist_pending_patch(sb_info, sandbox_result,
                              "consumer REJECTED");
    } else {
        logger->info("Delegation {}: consumer ACCEPTED ({} files, "
                     "{} bytes)",
                     sb_info.delegation_id,
                     sandbox_result.files_touched.size(),
                     sandbox_result.patch.size());
    }
}

/**
 * @brief Invoke delegation_complete_cb_ under an exception shield.
 * @param res Filled result struct.
 * @param delegation_id For the warn log on throw.
 * @return Consumer decision (REJECT on throw, gh#29).
 * @req REQ-DELEG-002
 * @version 2.3.7
 */
ent_decision_t DelegationManager::invoke_complete_cb(
    const ent_delegation_result_t& res, const std::string& delegation_id) {
    // Exception shield: a buggy consumer must never unwind through the
    // engine. Treat throw as REJECT so the patch is preserved on disk
    // for inspection (gh#29 hardening — same policy as fire_start_cb).
    try {
        return delegation_complete_cb_(&res, delegation_cb_data_);
    } catch (...) {
        logger->warn("delegation_complete_cb threw for {}; treating as "
                     "REJECT (patch preserved to pending/)", delegation_id);
        return ENT_DECISION_REJECT;
    }
}

/**
 * @brief Persist a patch to pending/ + log WARN.
 * @utility
 * @version 2.1.5
 */
void DelegationManager::persist_pending_patch(
    const SandboxInfo& sb_info,
    const SandboxResult& sandbox_result,
    const char* reason) {
    auto path = sandbox_mgr_->write_pending_patch(
        sb_info.delegation_id, sandbox_result.patch);
    if (path) {
        logger->warn("Delegation {}: {}; patch saved to {} "
                     "({} files, {} bytes)",
                     sb_info.delegation_id, reason, path->string(),
                     sandbox_result.files_touched.size(),
                     sandbox_result.patch.size());
    }
}

// ── Single delegation ────────────────────────────────────

/**
 * @brief Run a child inference loop for the target tier.
 * @param parent_ctx Parent loop context.
 * @param target_tier Tier name to delegate to.
 * @param task Task description for the child.
 * @param max_turns Optional iteration limit.
 * @return DelegationResult.
 * @utility
 * @version 2.1.6
 */
/**
 * @brief Run the three pre-flight checks for a single delegation.
 *
 * Returns either a populated `DelegationResult` (caller should
 * early-return) or `nullopt` (proceed with run_child). Extracted to
 * keep `execute_delegation` under the knots SLOC + returns gate.
 *
 * Side effect: on success, populates `sb_info` with a freshly created
 * sandbox when a sandbox manager is configured.
 *
 * @return Populated DelegationResult when a check fails and the caller
 *         must early-return; nullopt when all checks pass.
 * @req REQ-DELEG-002
 * @version 2.13.0
 */
std::optional<DelegationResult>
DelegationManager::check_delegation_preconditions(
    const ChildContextInfo& info,
    const std::string& target_tier,
    const std::string& task,
    const std::string& del_id,
    int depth,
    std::optional<SandboxInfo>& sb_info) {
    std::optional<DelegationResult> early;
    if (!info.valid) {
        logger->error("Tier '{}' not found", target_tier);
        early = DelegationResult{
            "Unknown tier: " + target_tier, false, target_tier, task};
    } else if (fire_start_cb(del_id, target_tier, task, depth, false)
               == ENT_DECISION_REJECT) {
        logger->info("Delegation {} ({}) rejected by start callback",
                     del_id, target_tier);
        early = DelegationResult{
            "Delegation rejected by consumer", false, target_tier, task};
    } else if (sandbox_mgr_ != nullptr) {
        sb_info = sandbox_mgr_->create_sandbox(del_id);
        // gh#160: `del_id` is already unique per sibling (see
        // `mint_delegation_id`); the sandbox dir and the pending patch
        // therefore no longer collide between two delegations at one depth.
        if (!sb_info.has_value()) {
            // gh#33 bug 2 (v2.1.6): pre-2.1.6 a failed create_sandbox
            // silently fell through to running the child against the
            // parent's cwd and surfaced an opaque
            // "(No response from delegate)" on later failure. The
            // sandbox-unavailable mode is now consumer-visible.
            logger->error(
                "Delegation {} ({}): session sandbox unavailable",
                del_id, target_tier);
            early = DelegationResult{
                "(DELEGATION FAILED: session sandbox unavailable)",
                false, target_tier, task};
        }
    }
    return early;
}

/**
 * @brief Run a child inference loop for the target tier.
 * @param parent_ctx Parent loop context.
 * @param target_tier Tier name to delegate to.
 * @param task Task description for the child.
 * @param max_turns Optional iteration limit.
 * @return DelegationResult.
 * @req REQ-DELEG-002
 * @version 2.13.0
 */
DelegationResult DelegationManager::execute_delegation(
    LoopContext& parent_ctx,
    const std::string& target_tier,
    const std::string& task,
    std::optional<int> max_turns,
    const std::vector<ContextRef>& context) {

    logger->info("Delegation: target_tier='{}', task='{}', depth={}",
                 target_tier, task,
                 parent_ctx.delegation_depth + 1);
    auto info = tier_res_.resolve_tier
        ? tier_res_.resolve_tier(target_tier, tier_res_.user_data)
        : ChildContextInfo{};

    std::string del_id = mint_delegation_id(
        "d" + std::to_string(parent_ctx.delegation_depth + 1));
    std::optional<SandboxInfo> sb_info;
    if (auto early = check_delegation_preconditions(
            info, target_tier, task, del_id,
            parent_ctx.delegation_depth + 1, sb_info)) {
        return *early;
    }

    auto child_ctx = build_child_context(parent_ctx, info, task, context);
    child_ctx.locked_tier = target_tier;

    // gh#162: the storage record keeps what the child was actually given,
    // so "what did this child know" is answerable after the fact.
    const std::string recorded = format_context_block(context) + task;
    DelegationResult result;

    if (sb_info && swap_dir_fn_ != nullptr) {
        child_ctx.active_root = sb_info->path.string();
        ScopedSandbox scope(swap_dir_fn_, swap_dir_data_,
                            parent_ctx.session_key, sb_info->path,
                            restore_root_for(parent_ctx));
        result = run_child(child_ctx, target_tier, recorded, max_turns);
    } else {
        result = run_child(child_ctx, target_tier, recorded, max_turns);
    }

    finalize_sandbox_for(sb_info, result);
    return result;
}

/**
 * @brief Resume a delegation with pre-loaded conversation history.
 *
 * gh#32 (v2.1.6). Skips the normal `build_child_context` that builds a
 * fresh {system, user} pair from the tier's identity prompt: the seed
 * history already encodes the prior delegation's full state. Appends
 * the new task as a user message before running the child loop. Reuses
 * the precondition checks (tier validity, consumer gate, sandbox) via
 * `check_delegation_preconditions` so the resume path enforces the
 * same gates as a cold delegate.
 *
 * @utility
 * @version 2.1.6
 */
/**
 * @brief Build a resumed child context from seed history + new task.
 *
 * Extracted from `execute_resume_delegation` to keep that function
 * under the knots SLOC gate.
 *
 * @return Child LoopContext carrying the seed history, the tier system
 *         prompt, and the new task as a trailing user message.
 * @req REQ-DELEG-002
 * @version 2.13.0 [reviewed]
 */
LoopContext DelegationManager::build_resumed_child_context(
        const LoopContext& parent_ctx,
        const ChildContextInfo& info,
        const std::string& target_tier,
        const std::string& task,
        std::vector<Message> seed_history) {
    LoopContext child_ctx;
    child_ctx.delegation_depth = parent_ctx.delegation_depth + 1;
    child_ctx.delegation_ancestor_tiers =
        parent_ctx.delegation_ancestor_tiers;
    child_ctx.delegation_ancestor_tiers.push_back(target_tier);
    child_ctx.parent_conversation_id = parent_ctx.conversation_id;
    // gh#158: see build_child_context — both builders inherit the key, or
    // the resumed path reintroduces the shared-bucket collision on its own.
    child_ctx.session_key = parent_ctx.session_key;
    child_ctx.active_phase = "default";
    child_ctx.locked_tier = target_tier;
    child_ctx.messages = std::move(seed_history);
    bool has_system = !child_ctx.messages.empty()
                       && child_ctx.messages.front().role == "system";
    if (!has_system && !info.system_prompt.empty()) {
        Message sys;
        sys.role = "system";
        sys.content = info.system_prompt;
        child_ctx.messages.insert(child_ctx.messages.begin(),
                                  std::move(sys));
    }
    Message user;
    user.role = "user";
    user.content = task;
    if (!info.completion_instructions.empty()) {
        user.content += "\n\n" + info.completion_instructions;
    }
    child_ctx.messages.push_back(std::move(user));
    return child_ctx;
}

/**
 * @brief Run a resumed child delegation with seed history (gh#32, v2.1.6).
 * @return DelegationResult for the resumed child run, or the early
 *         result produced when a precondition check fails.
 * @req REQ-DELEG-002
 * @version 2.13.0
 */
DelegationResult DelegationManager::execute_resume_delegation(
    LoopContext& parent_ctx,
    const std::string& target_tier,
    const std::string& task,
    std::vector<Message> seed_history,
    std::optional<int> max_turns,
    const std::vector<ContextRef>& context) {

    logger->info("Resume delegation: target_tier='{}' task='{}' "
                 "history_messages={}",
                 target_tier, task, seed_history.size());
    auto info = tier_res_.resolve_tier
        ? tier_res_.resolve_tier(target_tier, tier_res_.user_data)
        : ChildContextInfo{};

    std::string del_id = mint_delegation_id(
        "d" + std::to_string(parent_ctx.delegation_depth + 1) + "r");
    std::optional<SandboxInfo> sb_info;
    if (auto early = check_delegation_preconditions(
            info, target_tier, task, del_id,
            parent_ctx.delegation_depth + 1, sb_info)) {
        return *early;
    }

    const std::string recorded = format_context_block(context) + task;
    auto child_ctx = build_resumed_child_context(
        parent_ctx, info, target_tier, recorded,  // gh#162
        std::move(seed_history));

    DelegationResult result;
    if (sb_info && swap_dir_fn_ != nullptr) {
        child_ctx.active_root = sb_info->path.string();
        ScopedSandbox scope(swap_dir_fn_, swap_dir_data_,
                            parent_ctx.session_key, sb_info->path,
                            restore_root_for(parent_ctx));
        result = run_child(child_ctx, target_tier, recorded, max_turns);
    } else {
        result = run_child(child_ctx, target_tier, recorded, max_turns);
    }
    finalize_sandbox_for(sb_info, result);
    return result;
}

// ── Pipeline ─────────────────────────────────────────────

/**
 * @brief Build pipeline context prefix for a stage.
 *
 * Issue #11 (v2.1.4): the optional `prior_output` argument carries
 * the previous stage's result forward as part of the next stage's
 * task message. Pre-2.1.4 each stage ran in isolation against the
 * ORIGINAL task only — surprising for prompt authors who reasonably
 * expected `pipeline` to mean "Unix-style chained pipeline" and
 * caused the multi-stage flow (e.g. researcher → reader) to lose
 * intermediate output. The intent was always forward-carry; the
 * isolation behavior was a bug.
 *
 * @param stage_idx Zero-based stage index.
 * @param total Total number of stages.
 * @param stages Stage tier names.
 * @param prior_output Previous stage's summary/result (empty for
 *                    stage 0).
 * @return Context string prepended to the task.
 * @req REQ-DELEG-004
 * @version 2.1.4
 */
static std::string pipeline_context(
    size_t stage_idx, size_t total,
    const std::vector<std::string>& stages,
    const std::string& prior_output) {
    std::string ctx = "[PIPELINE CONTEXT]\n";
    ctx += "Stage " + std::to_string(stage_idx + 1) +
           " of " + std::to_string(total) + "\n";
    ctx += "Role: " + stages[stage_idx] + "\n";
    ctx += "Stay within your role. Do not perform work "
           "outside your stage's responsibility.\n";
    if (!prior_output.empty()) {
        ctx += "\n[PRIOR STAGE OUTPUT]\n";
        ctx += prior_output;
        ctx += "\n";
    }
    ctx += "\n";
    return ctx;
}

/**
 * @brief Run a multi-stage delegation pipeline sequentially.
 *
 * Issue #11 (v2.1.4): each stage now receives the prior stage's
 * output as a `[PRIOR STAGE OUTPUT]` block in its task message
 * (forward-carry semantics — the original intent that pre-2.1.4
 * was lost to per-stage isolation).
 *
 * @param parent_ctx Parent loop context.
 * @param stages Ordered list of tier names.
 * @param task Task description.
 * @param stage_log [out] Per-stage results appended in order.
 * @return DelegationResult from the final stage.
 * @req REQ-DELEG-004
 * @version 2.13.0
 */
DelegationResult DelegationManager::execute_pipeline(
    LoopContext& parent_ctx,
    const std::vector<std::string>& stages,
    const std::string& task,
    std::vector<DelegationResult>& stage_log,
    const std::vector<ContextRef>& context) {

    logger->info("Pipeline: {} stages, task='{}'", stages.size(), task);

    // gh#29 (v2.1.5): single pre-flight gate for the whole pipeline.
    auto first = stages.empty() ? std::string{} : stages.front();
    if (fire_start_cb("pipeline", first, task,
                      parent_ctx.delegation_depth + 1, true)
        == ENT_DECISION_REJECT) {
        logger->info("Pipeline rejected by start callback");
        return {"Pipeline rejected by consumer", false, first, task};
    }

    // Shared sandbox for the entire pipeline (gh#29). Each stage runs
    // inside the same directory so later stages observe earlier stages'
    // file edits — preserving the v2.1.4 forward-carry behavior.
    std::optional<SandboxInfo> shared_sb;
    if (sandbox_mgr_ != nullptr) {
        shared_sb = sandbox_mgr_->create_sandbox(
            mint_delegation_id("pipeline"));
        if (!shared_sb.has_value()) {
            // gh#33 bug 2 (v2.1.6): see execute_delegation comment.
            logger->error(
                "Pipeline ({} stages): session sandbox unavailable",
                stages.size());
            return {"(DELEGATION FAILED: session sandbox unavailable)",
                    false, first, task};
        }
    }

    DelegationResult last_result;
    last_result.task = task;

    for (size_t i = 0; i < stages.size(); ++i) {
        // gh#162: every stage opens with the same seeded references.
        if (!run_pipeline_stage(parent_ctx, stages, i,
                                format_context_block(context) + task,
                                shared_sb, stage_log, last_result)) {
            break;
        }
    }

    finalize_sandbox_for(shared_sb, last_result);
    return last_result;
}

/**
 * @brief Run one pipeline stage's child, inside the shared sandbox if any.
 * @param parent_ctx Parent context (for the restore root).
 * @param child_ctx Stage's child context.
 * @param tier_name Stage tier.
 * @param stage_task Stage task.
 * @param shared_sb Shared pipeline sandbox (optional).
 * @return The stage's result.
 * @utility
 * @version 2.15.0
 */
DelegationResult DelegationManager::run_stage_child(
    LoopContext& parent_ctx, LoopContext& child_ctx,
    const std::string& tier_name, const std::string& stage_task,
    const std::optional<SandboxInfo>& shared_sb) {
    if (shared_sb && swap_dir_fn_ != nullptr) {
        child_ctx.active_root = shared_sb->path.string();
        ScopedSandbox scope(swap_dir_fn_, swap_dir_data_,
                            parent_ctx.session_key, shared_sb->path,
                            restore_root_for(parent_ctx));
        return run_child(child_ctx, tier_name, stage_task, std::nullopt);
    }
    return run_child(child_ctx, tier_name, stage_task, std::nullopt);
}

/**
 * @brief Run one stage of an `execute_pipeline` loop.
 *
 * Extracted to keep `execute_pipeline` under the SLOC gate. Returns
 * false on tier-not-found or stage failure so the caller can break
 * the outer loop.
 *
 * @param parent_ctx  Parent loop context.
 * @param stages      Full stage list.
 * @param stage_idx   Index of the stage to run.
 * @param task        Original task text.
 * @param shared_sb   Shared pipeline sandbox (may be empty).
 * @param stage_log   [out] Accumulator — completed stage result appended.
 * @param last_result In/out: previous-stage result on entry,
 *                    this stage's result on return.
 * @return true to continue to the next stage, false to break.
 * @req REQ-DELEG-004
 *
 * v2.15.0 (gh#246): fires the stage hooks around the stage.
 * @version 2.15.0
 */
bool DelegationManager::run_pipeline_stage(
    LoopContext& parent_ctx,
    const std::vector<std::string>& stages,
    size_t stage_idx,
    const std::string& task,
    const std::optional<SandboxInfo>& shared_sb,
    std::vector<DelegationResult>& stage_log,
    DelegationResult& last_result) {

    const auto& tier_name = stages[stage_idx];
    std::string prior = (stage_idx == 0) ? std::string{} : last_result.summary;
    std::string stage_task =
        pipeline_context(stage_idx, stages.size(), stages, prior) + task;

    auto info = tier_res_.resolve_tier
        ? tier_res_.resolve_tier(tier_name, tier_res_.user_data)
        : ChildContextInfo{};

    if (!info.valid) {
        logger->error("Pipeline stage {}: tier '{}' not found",
                      stage_idx, tier_name);
        last_result.success = false;
        last_result.summary = "Unknown tier: " + tier_name;
        return false;
    }

    // gh#246 (v2.15.0): ON_DELEGATE for this stage; a cancel stops here.
    if (stage_hooks_.on_start != nullptr
        && stage_hooks_.on_start(tier_name, stage_task,
                                 parent_ctx.delegation_depth + 1,
                                 stage_hooks_.user_data)) {
        logger->info("Pipeline stage {} ({}) cancelled by ON_DELEGATE",
                     stage_idx, tier_name);
        last_result.success = false;
        last_result.summary = "Pipeline stage cancelled by hook: " + tier_name;
        return false;
    }
    auto child_ctx = build_child_context(parent_ctx, info, stage_task);
    child_ctx.locked_tier = tier_name;
    last_result = run_stage_child(parent_ctx, child_ctx, tier_name,
                                  stage_task, shared_sb);
    if (stage_hooks_.on_complete != nullptr) {  // gh#246
        stage_hooks_.on_complete(tier_name, last_result.success,
                                 last_result.summary, stage_hooks_.user_data);
    }

    stage_log.push_back(last_result);
    logger->info("Pipeline stage {} ({}): {}", stage_idx, tier_name,
                 last_result.success ? "complete" : "failed");
    return last_result.success;
}

// ── Child context ────────────────────────────────────────

/**
 * @brief Build a fresh LoopContext for the child delegation.
 * @param parent_ctx Parent context.
 * @param info Resolved tier info.
 * @param task Task description.
 * @return Fresh child context.
 * @req REQ-DELEG-002
 * @version 2.13.0 [reviewed]
 */
LoopContext DelegationManager::build_child_context(
    const LoopContext& parent_ctx,
    const ChildContextInfo& info,
    const std::string& task,
    const std::vector<ContextRef>& context) {

    LoopContext child;
    child.delegation_depth = parent_ctx.delegation_depth + 1;
    // gh#48 (regression fix, v2.7.4): propagate the parent conversation id so
    // the storage create_delegation INSERT satisfies the delegations→
    // conversations FK. Without this the row is rejected, the delegations
    // table stays empty, and entropic.followup returns the no-matches
    // sentinel. (Present in build_resumed_child_context; lost here when the
    // child-context builders were extracted.)
    child.parent_conversation_id = parent_ctx.conversation_id;
    // gh#158 (v2.13.0, also gh#162): children inherit the parent's session
    // key. It was left "" here, so every delegated child of every parent ran
    // under the DEFAULT session — one shared KV slot and one shared bucket.
    // Harmless while a handle ran one turn at a time; with concurrent runs
    // two parents' children would collide in that single bucket.
    child.session_key = parent_ctx.session_key;
    // P1-9: propagate ancestor chain + append parent tier so the
    // child can reject cycles (A→B→A) before executing.
    child.delegation_ancestor_tiers = parent_ctx.delegation_ancestor_tiers;
    if (!parent_ctx.locked_tier.empty()) {
        child.delegation_ancestor_tiers.push_back(parent_ctx.locked_tier);
    }
    child.locked_tier = info.system_prompt.empty()
        ? parent_ctx.locked_tier : "";
    child.active_phase = "default";

    // System prompt as first message
    Message sys;
    sys.role = "system";
    sys.content = info.system_prompt;
    child.messages.push_back(std::move(sys));

    // Task as user message (context references, then task, then any
    // completion instructions). gh#162: the block comes FIRST because a
    // small model that reads the task and starts searching has already
    // spent the turn the references were meant to save.
    std::string user_content = format_context_block(context) + task;
    if (!info.completion_instructions.empty()) {
        user_content += "\n\n" + info.completion_instructions;
    }
    Message user;
    user.role = "user";
    user.content = std::move(user_content);
    child.messages.push_back(std::move(user));

    return child;
}

/**
 * @brief Render seeded references as a `[CONTEXT]` block (gh#162).
 * @param context Seeded references (may be empty).
 * @return Block text ending in a blank line, or "" when empty.
 * @req REQ-DELEG-006
 * @version 2.13.0
 */
std::string DelegationManager::format_context_block(
    const std::vector<ContextRef>& context) {
    if (context.empty()) {
        return "";
    }
    std::string block =
        "[CONTEXT] The lead already located these files. Read them "
        "directly instead of searching:\n";
    for (const auto& ref : context) {
        block += "- " + ref.path;
        if (!ref.lines.empty()) { block += " (lines " + ref.lines + ")"; }
        if (!ref.note.empty()) { block += " — " + ref.note; }
        block += "\n";
    }
    block += "\n";
    return block;
}

/**
 * @brief Extract the delegation summary from child context.
 * @param child_ctx Completed child context.
 * @return Summary text.
 * @req REQ-DELEG-002
 * @version 2.9.10
 */
std::string DelegationManager::extract_summary(
    const LoopContext& child_ctx) const {
    // Prefer explicit completion summary
    auto it = child_ctx.metadata.find("explicit_completion_summary");
    if (it != child_ctx.metadata.end() && !it->second.empty()) {
        return mcp::sanitize_utf8(it->second);
    }

    // Fall back to last assistant message
    for (auto rit = child_ctx.messages.rbegin();
         rit != child_ctx.messages.rend(); ++rit) {
        if (rit->role == "assistant" && !rit->content.empty()) {
            return mcp::sanitize_utf8(rit->content);
        }
    }

    return "(No response from delegate)";
}

/**
 * @brief Run child loop with todo save/restore.
 * @param child_ctx Child context to execute.
 * @param target_tier Tier name.
 * @param task Task description.
 * @param max_turns Optional turn limit.
 * @return DelegationResult.
 * @utility
 * @version 1.8.6
 */
/**
 * @brief Create delegation storage record if storage is available.
 * @param child_ctx Child context (conversation_id set on success).
 * @param target_tier Target tier.
 * @param task Task description.
 * @param max_turns Turn limit.
 * @return Delegation ID (empty if no storage).
 * @req REQ-DELEG-002
 * @version 1.8.8
 */
std::string DelegationManager::create_storage_record(
    LoopContext& child_ctx, const std::string& target_tier,
    const std::string& task, std::optional<int> max_turns) {
    if (!storage_ || !storage_->create_delegation) {
        return "";
    }
    std::string del_id, child_conv_id;
    auto src_tier = child_ctx.locked_tier.empty()
        ? "root" : child_ctx.locked_tier.c_str();
    storage_->create_delegation(
        child_ctx.parent_conversation_id.c_str(),
        src_tier, target_tier.c_str(), task.c_str(),
        max_turns.value_or(0), del_id, child_conv_id,
        storage_->user_data);
    child_ctx.conversation_id = child_conv_id;
    return del_id;
}

/**
 * @brief Persist a finished child's messages to its conversation (gh#224).
 *
 * v2.14.7: StorageInterface::save_conversation had no caller, so a
 * delegation's child conversation stayed empty and resume_delegation
 * loaded no history. Saved once, after the child loop, before the result
 * takes the messages.
 *
 * @param child_ctx Finished child context.
 * @req REQ-DELEG-002
 * @version 2.14.7
 */
void DelegationManager::save_child_conversation(
    const LoopContext& child_ctx) const {
    if (!storage_ || !storage_->save_conversation
        || child_ctx.conversation_id.empty()) {
        return;
    }
    const bool ok = storage_->save_conversation(
        child_ctx.conversation_id.c_str(),
        messages_to_storage_json(child_ctx.messages).c_str(),
        storage_->user_data);
    if (ok) {
        logger->info("Saved child conversation {} ({} messages)",
                     child_ctx.conversation_id, child_ctx.messages.size());
    } else {
        logger->error("Saving child conversation {} failed; "
                      "resume_delegation will not see its history",
                      child_ctx.conversation_id);
    }
}

/**
 * @brief Complete delegation storage record.
 * @param delegation_id Delegation ID.
 * @param result Delegation result.
 * @req REQ-DELEG-002
 * @version 1.8.8
 */
void DelegationManager::complete_storage_record(
    const std::string& delegation_id,
    const DelegationResult& result) {
    if (!storage_ || !storage_->complete_delegation
        || delegation_id.empty()) {
        return;
    }
    const char* status = result.success ? "completed" : "failed";
    storage_->complete_delegation(
        delegation_id.c_str(), status,
        result.summary.c_str(), storage_->user_data);
}

/**
 * @brief A process-wide unique number for a child's state scope (gh#177).
 *
 * Uniqueness is all it carries, so one counter for the process is safe
 * across handles (it holds no handle's state).
 *
 * @return The next id, starting at 1.
 * @utility
 * @version 2.14.8
 */
static uint64_t next_child_scope_id() {
    static std::atomic<uint64_t> next{0};
    return ++next;
}

/**
 * @brief A child's own state scope (gh#177, v2.14.8, user decision).
 *
 * The child keeps its parent's session key (sandbox, KV slot, read
 * tracker), but its todo list and anchors live under this key. The id is
 * process-wide: the engine builds a DelegationManager per delegation, and
 * a grandchild's manager must not reuse its parent's id.
 *
 * @param session_key The shared session key.
 * @return session_key + kStateScopeSep + "d" + a unique id.
 * @utility
 * @version 2.14.8
 */
static std::string child_state_scope(const std::string& session_key) {
    return session_key + kStateScopeSep + "d"
        + std::to_string(next_child_scope_id());
}

/**
 * @brief Release a finished child's state scope through the facade (gh#177).
 * @param scope The child's state scope.
 * @utility
 * @version 2.14.8
 */
void DelegationManager::release_child_scope(const std::string& scope) const {
    if (todo_callbacks_.release_scope != nullptr) {
        todo_callbacks_.release_scope(scope, todo_callbacks_.user_data);
    }
}

/**
 * @brief Run child loop with todo save/restore and storage records.
 * @param child_ctx Child context to execute.
 * @param target_tier Tier name.
 * @param task Task description.
 * @param max_turns Optional turn limit the MODEL asked for (gh#182). It
 *        is recorded AND carried onto the child context, where
 *        AgentEngine::resolve_max_iterations resolves it against the
 *        operator's limit and keeps the stricter of the two.
 * @return DelegationResult.
 * @req REQ-DELEG-002
 *
 * gh#177 (v2.14.8): gives the child its own state scope and releases it.
 * @version 2.14.8
 */
DelegationResult DelegationManager::run_child(
    LoopContext& child_ctx,
    const std::string& target_tier,
    const std::string& task,
    std::optional<int> max_turns) {

    child_ctx.state_scope = child_state_scope(child_ctx.session_key);

    // Save parent todo list
    std::string saved_todo;
    if (todo_callbacks_.save != nullptr) {
        saved_todo = todo_callbacks_.save(todo_callbacks_.user_data);
    }
    if (todo_callbacks_.install_fresh != nullptr) {
        todo_callbacks_.install_fresh(todo_callbacks_.user_data);
    }

    auto delegation_id = create_storage_record(
        child_ctx, target_tier, task, max_turns);

    // gh#182 (v2.13.0): until now `max_turns` reached the storage row and
    // stopped — `run_child_fn_` takes no limit, so an argument the model is
    // SHOWN in delegate.json (minimum 1, maximum 30) and allowed to set
    // bounded nothing. Carrying it on the child context is what lets
    // AgentEngine::resolve_max_iterations see it; that resolver takes the
    // stricter of this and the operator's own limit, so a request larger
    // than the tier or engine allows still cannot raise the bound.
    if (max_turns.has_value() && *max_turns > 0) {
        child_ctx.delegated_max_turns = *max_turns;
        logger->info("Child loop bound requested by model: tier={} "
                     "max_turns={}", target_tier, *max_turns);
    }

    logger->info("Running child loop: tier={} depth={} msgs={} "
                 "system_hash={:016x}",
                 target_tier, child_ctx.delegation_depth,
                 child_ctx.messages.size(),
                 std::hash<std::string>{}(
                     child_ctx.messages.empty()
                         ? std::string{}
                         : child_ctx.messages[0].content));

    if (run_child_fn_ != nullptr) {
        run_child_fn_(child_ctx, run_child_data_);
    }
    save_child_conversation(child_ctx);  // gh#224

    // Restore parent todo list
    if (todo_callbacks_.restore != nullptr && !saved_todo.empty()) {
        todo_callbacks_.restore(saved_todo, todo_callbacks_.user_data);
    }
    release_child_scope(child_ctx.state_scope);  // gh#177

    auto result = build_child_result(
        target_tier, task, child_ctx);
    complete_storage_record(delegation_id, result);
    log_child_result(result);
    return result;
}

/**
 * @brief Build DelegationResult from a terminated child loop context.
 *
 * Reads terminal_reason metadata (E7) and sets success=true only when
 * the child reached COMPLETE via a real entropic.complete — never for
 * a synthetic budget_exhausted termination. Keeps run_child under the
 * 50-SLOC complexity gate. (2.0.6-rc18)
 *
 * Issue #10 (v2.1.4): also hoists coverage_gap / gap_description /
 * suggested_files from child metadata onto the typed
 * DelegationResult so the parent's finalize_delegation_result can
 * branch on it.
 *
 * gh#222 (v2.14.7): a child that ended in ERROR is summarised by the
 * failed-turn sentence (turn_failure.h), not its last raw output.
 *
 * @param target_tier Tier that executed.
 * @param task Task text.
 * @param child_ctx Terminated child context (messages moved out).
 * @return Fully-populated DelegationResult.
 * @req REQ-DELEG-002
 * @req REQ-DELEG-003
 * @version 2.14.7
 */
DelegationResult DelegationManager::build_child_result(
    const std::string& target_tier,
    const std::string& task,
    LoopContext& child_ctx) {
    DelegationResult result;
    result.target_tier = target_tier;
    result.task = task;
    auto tr = child_ctx.metadata.find("terminal_reason");
    if (tr != child_ctx.metadata.end()) {
        result.terminal_reason = tr->second;
    }
    result.success = (child_ctx.state == AgentState::COMPLETE
                      && result.terminal_reason.empty());
    result.turns_used = child_ctx.metrics.iterations;
    // gh#222 (v2.14.7): a failed child reports why, as a sentence. Its last
    // output was the raw failing completion (call markup), which the lead
    // could neither act on nor repeat to anyone.
    result.summary = child_ctx.state == AgentState::ERROR
        ? "the delegate's turn failed: " + describe_turn_failure(child_ctx)
        : extract_summary(child_ctx);
    // Issue #10 (v2.1.4): hoist coverage_gap signal from child
    // metadata onto DelegationResult so the parent's
    // finalize_delegation_result can branch on it without re-parsing
    // ctx.metadata. dir_complete writes these keys when the child
    // calls entropic.complete with coverage_gap=true.
    auto cg = child_ctx.metadata.find("coverage_gap");
    if (cg != child_ctx.metadata.end() && cg->second == "true") {
        result.coverage_gap = true;
        auto gd = child_ctx.metadata.find("gap_description");
        if (gd != child_ctx.metadata.end()) {
            result.gap_description = gd->second;
        }
        auto sf = child_ctx.metadata.find("suggested_files_json");
        if (sf != child_ctx.metadata.end()) {
            auto parsed = nlohmann::json::parse(
                sf->second, nullptr, false);
            if (parsed.is_array()) {
                result.suggested_files =
                    parsed.get<std::vector<std::string>>();
            }
        }
    }
    result.child_messages = std::move(child_ctx.messages);
    return result;
}

/**
 * @brief Emit the "Child loop done:" log with branch on terminal_reason.
 * @param result Delegation result with terminal_reason populated.
 * @utility
 * @version 2.0.6-rc18
 */
void DelegationManager::log_child_result(
    const DelegationResult& result) {
    if (result.terminal_reason.empty()) {
        logger->info("Child loop done: tier={} success={} turns={}",
                     result.target_tier, result.success,
                     result.turns_used);
    } else {
        logger->warn("Child loop done: tier={} success=false "
                     "turns={} reason={}",
                     result.target_tier, result.turns_used,
                     result.terminal_reason);
    }
}

/**
 * @brief Finalize sandbox based on delegation result.
 *
 * On success, generates a unified-diff patch and routes it to the
 * registered complete callback. ACCEPT means the consumer applied the
 * patch (engine discards the sandbox); REJECT or null-callback means
 * the engine persists the patch to `<session>/pending/<id>.patch` for
 * later inspection. The sandbox directory is removed unconditionally
 * — the engine never retains writable state (gh#29).
 *
 * @param sb_info Sandbox to finalize.
 * @param result Delegation result.
 * @utility
 * @version 2.1.6
 */
void DelegationManager::finalize_sandbox_for(
    const std::optional<SandboxInfo>& sb_info,
    const DelegationResult& result) {
    if (!sb_info || !sandbox_mgr_) {
        return;
    }

    if (result.success) {
        auto patch_result = sandbox_mgr_->finalize_sandbox(*sb_info);
        if (patch_result) {
            deliver_sandbox_result(*sb_info, *patch_result, result);
        } else {
            logger->error("Delegation {}: finalize_sandbox failed; "
                          "no patch delivered", sb_info->delegation_id);
        }
    } else {
        logger->info("Delegation {} failed: discarding sandbox without "
                     "generating patch", sb_info->delegation_id);
    }
    sandbox_mgr_->discard_sandbox(*sb_info);
}

} // namespace entropic
