// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_delegation_manager.cpp
 * @brief DelegationManager unit tests.
 * @version 1.8.6
 */

#include <entropic/core/delegation.h>
#include <entropic/core/engine_types.h>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using namespace entropic;

// ── Mock tier resolution ─────────────────────────────────

/**
 * @brief Mock tier resolution state.
 * @internal
 * @version 1.8.6
 */
struct MockTierResolution {
    bool tier_valid = true;
    std::string system_prompt = "You are an engineer.";
    bool explicit_completion = true;
    std::string completion_instructions = "Use entropic.complete when done.";
};

/**
 * @brief Mock resolve_tier callback.
 * @internal
 * @version 1.8.6
 */
static ChildContextInfo mock_resolve_tier(
    const std::string& tier_name, void* ud) {
    auto* mock = static_cast<MockTierResolution*>(ud);
    ChildContextInfo info;
    info.valid = mock->tier_valid;
    info.system_prompt = mock->system_prompt;
    info.explicit_completion = mock->explicit_completion;
    info.completion_instructions = mock->completion_instructions;
    (void)tier_name;
    return info;
}

/**
 * @brief Mock tier_exists callback.
 * @internal
 * @version 1.8.6
 */
static bool mock_tier_exists(
    const std::string& /*tier_name*/, void* ud) {
    auto* mock = static_cast<MockTierResolution*>(ud);
    return mock->tier_valid;
}

/**
 * @brief Build a mock TierResolutionInterface.
 * @param mock Mock state.
 * @return Wired interface.
 * @internal
 * @version 1.8.6
 */
static TierResolutionInterface make_mock_tier_res(
    MockTierResolution& mock) {
    TierResolutionInterface res;
    res.resolve_tier = mock_resolve_tier;
    res.tier_exists = mock_tier_exists;
    res.user_data = &mock;
    return res;
}

// ── Mock child loop ──────────────────────────────────────

/**
 * @brief Mock child loop state — tracks calls and sets result.
 * @internal
 * @version 1.8.6
 */
struct MockChildLoop {
    int call_count = 0;
    bool complete = true;
    std::string response = "Task completed successfully.";
};

/**
 * @brief Mock run_child_loop callback.
 * @internal
 * @version 1.8.6
 */
static void mock_run_child(LoopContext& ctx, void* ud) {
    auto* mock = static_cast<MockChildLoop*>(ud);
    mock->call_count++;

    Message assistant;
    assistant.role = "assistant";
    assistant.content = mock->response;
    ctx.messages.push_back(std::move(assistant));

    if (mock->complete) {
        ctx.state = AgentState::COMPLETE;
    }
    ctx.metrics.iterations = 3;
}

// ── Tests ────────────────────────────────────────────────

TEST_CASE("execute_delegation returns error for unknown tier",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    tier_mock.tier_valid = false;
    auto tier_res = make_mock_tier_res(tier_mock);

    MockChildLoop loop_mock;

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(parent, "unknown", "do stuff");
    REQUIRE_FALSE(result.success);
    REQUIRE(result.summary.find("Unknown tier") != std::string::npos);
    REQUIRE(loop_mock.call_count == 0);
}

TEST_CASE("child context has correct depth",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    int child_depth = -1;
    auto capture_loop = [](LoopContext& ctx, void* ud) {
        auto* depth = static_cast<int*>(ud);
        *depth = ctx.delegation_depth;
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
    };

    DelegationManager mgr(capture_loop, &child_depth, tier_res);

    LoopContext parent;
    parent.delegation_depth = 0;

    mgr.execute_delegation(parent, "eng", "build it");
    REQUIRE(child_depth == 1);
}

TEST_CASE("a delegated child is locked to its target tier — the key the "
          "dispatch allowlist reads",
          "[delegation][v2.13.0][childtools][REQ-DELEG-002]") {
    // v2.13.0 deleted ChildContextInfo::tools and LoopContext::all_tools.
    // The facade never populated the first and nothing in src/ or include/
    // ever read the second, so a test asserting on them claimed a
    // restriction no code enforced. What actually restricts a child is the
    // tier allowlist: ToolExecutor::check_tier_allowed, keyed on
    // ctx.locked_tier (the gate itself is covered by the gh#83 cases in
    // tests/unit/mcp/tool_executor_test.cpp).
    //
    // That key is fragile in a way nothing pinned. build_child_context sets
    // locked_tier to "" whenever the tier supplies a system prompt — the
    // normal case — and it is execute_delegation's immediate overwrite that
    // makes it correct. `check_tier_allowed` returns EARLY on an empty
    // locked_tier, so losing that one line would leave every delegated
    // child silently unrestricted: green tests, no enforcement. This is the
    // characterization test that makes that regression loud.
    MockTierResolution tier_mock;  // supplies a non-empty system_prompt
    auto tier_res = make_mock_tier_res(tier_mock);

    std::string child_tier = "<unset>";
    auto capture_loop = [](LoopContext& ctx, void* ud) {
        *static_cast<std::string*>(ud) = ctx.locked_tier;
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
    };

    DelegationManager mgr(capture_loop, &child_tier, tier_res);

    LoopContext parent;
    parent.locked_tier = "lead";
    mgr.execute_delegation(parent, "eng", "build it");

    REQUIRE(child_tier == "eng");
}

TEST_CASE("child context has fresh messages",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    int child_msg_count = -1;
    auto capture_loop = [](LoopContext& ctx, void* ud) {
        auto* count = static_cast<int*>(ud);
        *count = static_cast<int>(ctx.messages.size());
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
    };

    DelegationManager mgr(capture_loop, &child_msg_count, tier_res);

    LoopContext parent;
    // Add some parent history
    Message pm;
    pm.role = "user";
    pm.content = "parent message";
    parent.messages.push_back(pm);
    parent.messages.push_back(pm);

    mgr.execute_delegation(parent, "eng", "build it");
    // Child should have only system + user (2 messages)
    REQUIRE(child_msg_count == 2);
}

TEST_CASE("completion instructions injected for explicit_completion",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    tier_mock.explicit_completion = true;
    tier_mock.completion_instructions = "Use entropic.complete.";
    auto tier_res = make_mock_tier_res(tier_mock);

    std::string user_content;
    auto capture_loop = [](LoopContext& ctx, void* ud) {
        auto* content = static_cast<std::string*>(ud);
        for (const auto& m : ctx.messages) {
            if (m.role == "user") {
                *content = m.content;
            }
        }
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
    };

    DelegationManager mgr(capture_loop, &user_content, tier_res);
    LoopContext parent;

    mgr.execute_delegation(parent, "eng", "build it");
    REQUIRE(user_content.find("entropic.complete") !=
            std::string::npos);
}

TEST_CASE("extract_summary prefers explicit completion summary",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        ctx.metadata["explicit_completion_summary"] = "Explicit done";
        Message m;
        m.role = "assistant";
        m.content = "This is the assistant content";
        ctx.messages.push_back(std::move(m));
        ctx.state = AgentState::COMPLETE;
    };

    int dummy = 0;
    DelegationManager mgr(loop_fn, &dummy, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(parent, "eng", "task");
    REQUIRE(result.summary == "Explicit done");
}

TEST_CASE("extract_summary falls back to last assistant message",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        Message m;
        m.role = "assistant";
        m.content = "Fallback summary";
        ctx.messages.push_back(std::move(m));
        ctx.state = AgentState::COMPLETE;
    };

    int dummy = 0;
    DelegationManager mgr(loop_fn, &dummy, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(parent, "eng", "task");
    REQUIRE(result.summary == "Fallback summary");
}

// gh#222 (v2.14.7): a child whose turn failed handed its last raw output to
// the lead as the failure reason. Here that was call markup,
// "<|tool_call>call:sassafras.update_lesson{...", which told the lead
// nothing it could repeat to the parent. The reason is now the sentence
// the engine already writes for a failed turn.
SCENARIO("v2.14.7: a failed delegation reports why, not the child's raw "
         "output", "[delegation][2.14.7][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        Message m;
        m.role = "assistant";
        m.content = "<|tool_call>call:sassafras.update_lesson{description:"
                    "<|\"|>Halves<|\"|>}<tool_call|>";
        ctx.messages.push_back(std::move(m));
        ctx.metadata["failure_reason"] =
            "zero_tool_calls_with_explicit_completion";
        ctx.metadata["failure_tier"] = "curriculum";
        ctx.state = AgentState::ERROR;
    };
    int dummy = 0;
    DelegationManager mgr(loop_fn, &dummy, tier_res);
    LoopContext parent;
    auto result = mgr.execute_delegation(parent, "curriculum", "update lesson 3");
    THEN("the summary is the failure sentence") {
        INFO("summary: " << result.summary);
        CHECK_FALSE(result.success);
        CHECK(result.summary.find("<|tool_call>") == std::string::npos);
        CHECK(result.summary.find("zero_tool_calls_with_explicit_completion")
              != std::string::npos);
        CHECK(result.summary.find("must end every turn with a tool call")
              != std::string::npos);
    }
}

TEST_CASE("extract_summary returns placeholder when no response",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        ctx.state = AgentState::COMPLETE;
    };

    int dummy = 0;
    DelegationManager mgr(loop_fn, &dummy, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(parent, "eng", "task");
    REQUIRE(result.summary == "(No response from delegate)");
}

TEST_CASE("todo list saved and restored across delegation",
          "[delegation][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    struct TodoState {
        std::string saved;
        bool fresh_installed = false;
        bool restored = false;
        std::string restored_with;
    };

    TodoState todo;

    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
    };

    int dummy = 0;
    DelegationManager mgr(loop_fn, &dummy, tier_res);

    TodoCallbacks tc;
    tc.save = [](void* ud) -> std::string {
        static_cast<TodoState*>(ud)->saved = "parent_todos";
        return "parent_todos";
    };
    tc.install_fresh = [](void* ud) {
        static_cast<TodoState*>(ud)->fresh_installed = true;
    };
    tc.restore = [](const std::string& s, void* ud) {
        auto* st = static_cast<TodoState*>(ud);
        st->restored = true;
        st->restored_with = s;
    };
    tc.user_data = &todo;
    mgr.set_todo_callbacks(tc);

    LoopContext parent;
    mgr.execute_delegation(parent, "eng", "task");

    REQUIRE(todo.fresh_installed);
    REQUIRE(todo.restored);
    REQUIRE(todo.restored_with == "parent_todos");
}

// gh#177 (v2.14.8): each child runs in its own state scope (todo list and
// context anchors), derived from the parent's, and the scope is released
// through the facade's callback when the child finishes.
TEST_CASE("v2.14.8: a delegated child gets its own state scope, released after",
          "[delegation][gh177][2.14.8][REQ-DELEG-002]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    struct Seen {
        std::vector<std::string> child_scopes;
        std::vector<std::string> child_sessions;
        std::vector<std::string> released;
    } seen;
    auto loop_fn = [](LoopContext& ctx, void* ud) {
        auto* s = static_cast<Seen*>(ud);
        s->child_scopes.push_back(ctx.state_scope);
        s->child_sessions.push_back(ctx.session_key);
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
    };
    DelegationManager mgr(loop_fn, &seen, tier_res);
    TodoCallbacks tc;
    tc.release_scope = [](const std::string& scope, void* ud) {
        static_cast<Seen*>(ud)->released.push_back(scope);
    };
    tc.user_data = &seen;
    mgr.set_todo_callbacks(tc);
    LoopContext parent;
    parent.session_key = "s";
    mgr.execute_delegation(parent, "eng", "first");
    mgr.execute_delegation(parent, "eng", "second");
    REQUIRE(seen.child_scopes.size() == 2);
    CHECK(seen.child_sessions[0] == "s");  // the session is still shared
    CHECK_FALSE(seen.child_scopes[0].empty());
    CHECK(seen.child_scopes[0] != "s");
    CHECK(seen.child_scopes[0].rfind("s\x1f", 0) == 0);  // under the session
    CHECK(seen.child_scopes[0] != seen.child_scopes[1]);
    // The engine builds a manager per delegation: a second manager (a
    // grandchild's) must not reuse a scope the first handed out.
    DelegationManager other(loop_fn, &seen, tier_res);
    other.execute_delegation(parent, "eng", "nested");
    REQUIRE(seen.child_scopes.size() == 3);
    CHECK(seen.child_scopes[2] != seen.child_scopes[0]);
    CHECK(seen.child_scopes[2] != seen.child_scopes[1]);
    CHECK(seen.released.size() == 2);  // `other` has no release callback
    CHECK(seen.released[0] == seen.child_scopes[0]);
    CHECK(seen.released[1] == seen.child_scopes[1]);
}

// gh#246 (v2.15.0): entropic.pipeline fired no ON_DELEGATE for its stages,
// while entropic.delegate did. The engine's stage hooks now run once per
// stage, before (cancellable) and after, as for a delegation.
TEST_CASE("v2.15.0: each pipeline stage fires the delegation hooks",
          "[delegation][gh246][2.15.0][REQ-DELEG-004]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "stage done";
        ctx.messages.push_back(std::move(m));
    };
    struct Seen {
        std::vector<std::string> started;
        std::vector<std::string> tasks;
        std::vector<std::string> completed;
        bool cancel_second = false;
    } seen;
    int dummy = 0;
    DelegationManager mgr(loop_fn, &dummy, tier_res);
    StageHooks hooks;
    hooks.on_start = [](const std::string& target, const std::string& task,
                        int /*depth*/, void* ud) {
        auto* s = static_cast<Seen*>(ud);
        s->started.push_back(target);
        s->tasks.push_back(task);
        return s->cancel_second && s->started.size() == 2;
    };
    hooks.on_complete = [](const std::string& target, bool /*ok*/,
                           const std::string& /*summary*/, void* ud) {
        static_cast<Seen*>(ud)->completed.push_back(target);
    };
    hooks.user_data = &seen;
    mgr.set_stage_hooks(hooks);
    LoopContext parent;
    std::vector<DelegationResult> log;
    mgr.execute_pipeline(parent, {"eng", "qa"}, "build it", log);
    CHECK(seen.started == std::vector<std::string>{"eng", "qa"});
    CHECK(seen.completed == std::vector<std::string>{"eng", "qa"});
    REQUIRE(seen.tasks.size() == 2);
    CHECK(seen.tasks[0].find("build it") != std::string::npos);

    // A cancelling ON_DELEGATE stops the pipeline at that stage.
    seen = Seen{};
    seen.cancel_second = true;
    std::vector<DelegationResult> log2;
    auto r = mgr.execute_pipeline(parent, {"eng", "qa"}, "build it", log2);
    CHECK(seen.started.size() == 2);
    CHECK(seen.completed == std::vector<std::string>{"eng"});
    CHECK_FALSE(r.success);
}

TEST_CASE("pipeline executes stages sequentially",
          "[delegation][REQ-DELEG-004]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    std::vector<std::string> executed_tiers;
    auto loop_fn = [](LoopContext& ctx, void* ud) {
        auto* tiers = static_cast<std::vector<std::string>*>(ud);
        tiers->push_back(ctx.locked_tier.empty()
            ? "resolved" : ctx.locked_tier);
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "stage done";
        ctx.messages.push_back(std::move(m));
    };

    DelegationManager mgr(loop_fn, &executed_tiers, tier_res);
    LoopContext parent;

    std::vector<DelegationResult> sl0;
    auto result = mgr.execute_pipeline(
        parent, {"eng", "qa"}, "build and test", sl0);

    REQUIRE(result.success);
    REQUIRE(executed_tiers.size() == 2);
}

TEST_CASE("delegation result captures turn count",
          "[delegation]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    MockChildLoop loop_mock;
    loop_mock.complete = true;
    loop_mock.response = "done in 3 turns";

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(parent, "eng", "task");
    REQUIRE(result.success);
    REQUIRE(result.turns_used == 3);
    REQUIRE(result.target_tier == "eng");
}

// ── Issue #11 (v2.1.4): pipeline forwards stage output ───

TEST_CASE("pipeline forwards prior stage output as context",
          "[delegation][2.1.4][issue-11][REQ-DELEG-004]") {
    // Stage 0 records "stage 0 output" as its summary; stage 1's
    // task should now contain "[PRIOR STAGE OUTPUT]" + "stage 0
    // output" — verifying the new forward-carry semantics.
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    struct PipelineCapture {
        int stage = 0;
        std::vector<std::string> seen_user_content;
    } cap;

    auto loop_fn = [](LoopContext& ctx, void* ud) {
        auto* c = static_cast<PipelineCapture*>(ud);
        for (const auto& m : ctx.messages) {
            if (m.role == "user") {
                c->seen_user_content.push_back(m.content);
            }
        }
        Message a;
        a.role = "assistant";
        a.content = "stage " + std::to_string(c->stage)
            + " output";
        ctx.metadata["explicit_completion_summary"] = a.content;
        ctx.messages.push_back(std::move(a));
        ctx.state = AgentState::COMPLETE;
        ++c->stage;
    };

    DelegationManager mgr(loop_fn, &cap, tier_res);
    LoopContext parent;
    std::vector<DelegationResult> sl1;
    auto result = mgr.execute_pipeline(
        parent, {"eng", "qa"}, "do the thing", sl1);

    REQUIRE(result.success);
    REQUIRE(cap.seen_user_content.size() == 2);
    // Stage 0 sees the original task without prior output.
    CHECK(cap.seen_user_content[0].find("[PIPELINE CONTEXT]") !=
          std::string::npos);
    CHECK(cap.seen_user_content[0].find("[PRIOR STAGE OUTPUT]") ==
          std::string::npos);
    CHECK(cap.seen_user_content[0].find("do the thing") !=
          std::string::npos);
    // Stage 1 sees the prior stage's output.
    CHECK(cap.seen_user_content[1].find("[PRIOR STAGE OUTPUT]") !=
          std::string::npos);
    CHECK(cap.seen_user_content[1].find("stage 0 output") !=
          std::string::npos);
}

// ── Issue #10 (v2.1.4): coverage_gap propagation ─────────

TEST_CASE("coverage_gap signal propagates from child metadata to "
          "DelegationResult",
          "[delegation][2.1.4][issue-10]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    auto loop_fn = [](LoopContext& ctx, void*) {
        // Simulate dir_complete writing the metadata keys.
        ctx.metadata["explicit_completion_summary"] =
            "researched the docs but need source inspection";
        ctx.metadata["coverage_gap"] = "true";
        ctx.metadata["gap_description"] =
            "docs only describe the API; the bug is in the impl";
        ctx.metadata["suggested_files_json"] =
            R"(["src/foo.cpp","include/foo.h"])";
        Message a;
        a.role = "assistant";
        a.content = "researched the docs but need source inspection";
        ctx.messages.push_back(std::move(a));
        ctx.state = AgentState::COMPLETE;
    };

    DelegationManager mgr(loop_fn, nullptr, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(
        parent, "researcher", "investigate bug");
    REQUIRE(result.success);
    CHECK(result.coverage_gap);
    CHECK(result.gap_description.find("bug is in the impl") !=
          std::string::npos);
    REQUIRE(result.suggested_files.size() == 2);
    CHECK(result.suggested_files[0] == "src/foo.cpp");
    CHECK(result.suggested_files[1] == "include/foo.h");
}

TEST_CASE("coverage_gap absent → result fields stay default",
          "[delegation][2.1.4][issue-10][REQ-DELEG-003]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    MockChildLoop loop_mock;
    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    LoopContext parent;

    auto result = mgr.execute_delegation(parent, "eng", "task");
    CHECK_FALSE(result.coverage_gap);
    CHECK(result.gap_description.empty());
    CHECK(result.suggested_files.empty());
}

// ── gh#29 (v2.1.5): delegation callback tests ────────────

#include <entropic/core/sandbox.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace gh29_cb_tests {
namespace fs = std::filesystem;

/**
 * @brief Override $HOME so SandboxManager places sessions under a tmp dir.
 * @internal
 * @version 2.1.5
 */
struct ScopedHomeDeleg {
    std::string original;
    fs::path tmp_home;
    ScopedHomeDeleg() {
        const char* h = std::getenv("HOME");
        original = h ? h : "";
        tmp_home = fs::temp_directory_path() /
                   ("entropic_dh_" + std::to_string(::getpid()) + "_" +
                    std::to_string(std::rand()));
        fs::create_directories(tmp_home);
        ::setenv("HOME", tmp_home.string().c_str(), 1);
    }
    ~ScopedHomeDeleg() {
        if (!original.empty()) { ::setenv("HOME", original.c_str(), 1); }
        else { ::unsetenv("HOME"); }
        std::error_code ec;
        fs::remove_all(tmp_home, ec);
    }
};

/**
 * @brief Build a small temp project (non-git, no .gitignore overhead).
 * @internal
 * @version 2.1.5
 */
static fs::path make_project() {
    auto p = fs::temp_directory_path() /
             ("entropic_proj_" + std::to_string(::getpid()) + "_" +
              std::to_string(std::rand()));
    fs::create_directories(p);
    std::ofstream(p / "a.txt") << "hello\n";
    return p;
}

/**
 * @brief Child loop that edits a sandbox file then completes.
 * @internal
 * @version 2.1.5
 */
static void edit_loop(LoopContext& ctx, void* /*ud*/) {
    auto cwd = fs::current_path();
    std::ofstream(cwd / "a.txt") << "world\n";
    Message m;
    m.role = "assistant";
    m.content = "edited";
    ctx.messages.push_back(std::move(m));
    ctx.state = AgentState::COMPLETE;
}

} // namespace gh29_cb_tests

TEST_CASE("start_cb ACCEPT lets delegation proceed",
          "[delegation][gh29][v2.1.5][REQ-DELEG-002]") {
    using namespace gh29_cb_tests;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockChildLoop loop_mock;

    int fired = 0;
    auto start = [](const ent_delegation_request_t* /*r*/, void* ud) {
        *static_cast<int*>(ud) += 1;
        return ENT_DECISION_ACCEPT;
    };

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    mgr.set_delegation_callbacks(start, nullptr, &fired);

    LoopContext parent;
    auto result = mgr.execute_delegation(parent, "eng", "task");
    CHECK(fired == 1);
    CHECK(loop_mock.call_count == 1);
    CHECK(result.success);
}

TEST_CASE("start_cb REJECT aborts delegation before child loop runs",
          "[delegation][gh29][v2.1.5][REQ-DELEG-002]") {
    using namespace gh29_cb_tests;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockChildLoop loop_mock;

    auto start = [](const ent_delegation_request_t* /*r*/, void* /*ud*/) {
        return ENT_DECISION_REJECT;
    };

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    mgr.set_delegation_callbacks(start, nullptr, nullptr);

    LoopContext parent;
    auto result = mgr.execute_delegation(parent, "eng", "task");
    CHECK_FALSE(result.success);
    CHECK(loop_mock.call_count == 0);
    CHECK(result.summary.find("rejected") != std::string::npos);
}

TEST_CASE("start_cb receives correct request fields",
          "[delegation][gh29][v2.1.5]") {
    using namespace gh29_cb_tests;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockChildLoop loop_mock;

    struct Captured {
        std::string id, tier, task;
        int depth = -1, is_pipeline = -1;
    } cap;
    auto start = [](const ent_delegation_request_t* r, void* ud) {
        auto* c = static_cast<Captured*>(ud);
        c->id = r->delegation_id;
        c->tier = r->target_tier;
        c->task = r->task;
        c->depth = r->depth;
        c->is_pipeline = r->is_pipeline;
        return ENT_DECISION_ACCEPT;
    };

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    mgr.set_delegation_callbacks(start, nullptr, &cap);

    LoopContext parent;
    parent.delegation_depth = 2;
    mgr.execute_delegation(parent, "researcher", "investigate X");
    CHECK(cap.id == "d3");
    CHECK(cap.tier == "researcher");
    CHECK(cap.task == "investigate X");
    CHECK(cap.depth == 3);
    CHECK(cap.is_pipeline == 0);
}

TEST_CASE("pipeline start_cb fires once with is_pipeline=1",
          "[delegation][gh29][v2.1.5][REQ-DELEG-004]") {
    using namespace gh29_cb_tests;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockChildLoop loop_mock;

    struct State { int count = 0; int is_pipeline = 0; std::string id; } s;
    auto start = [](const ent_delegation_request_t* r, void* ud) {
        auto* st = static_cast<State*>(ud);
        st->count += 1;
        st->is_pipeline = r->is_pipeline;
        st->id = r->delegation_id;
        return ENT_DECISION_ACCEPT;
    };

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    mgr.set_delegation_callbacks(start, nullptr, &s);

    LoopContext parent;
    std::vector<std::string> stages{"researcher", "reader"};
    std::vector<DelegationResult> sl2;
    mgr.execute_pipeline(parent, stages, "investigate", sl2);
    CHECK(s.count == 1);
    CHECK(s.is_pipeline == 1);
    CHECK(s.id == "pipeline");
    // Both child stages ran
    CHECK(loop_mock.call_count == 2);
}

TEST_CASE("pipeline start_cb REJECT skips all stages",
          "[delegation][gh29][v2.1.5][REQ-DELEG-004]") {
    using namespace gh29_cb_tests;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockChildLoop loop_mock;

    auto start = [](const ent_delegation_request_t* /*r*/, void* /*ud*/) {
        return ENT_DECISION_REJECT;
    };

    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    mgr.set_delegation_callbacks(start, nullptr, nullptr);

    LoopContext parent;
    std::vector<std::string> stages{"a", "b"};
    std::vector<DelegationResult> sl3;
    auto result = mgr.execute_pipeline(parent, stages, "task", sl3);
    CHECK_FALSE(result.success);
    CHECK(loop_mock.call_count == 0);
}

TEST_CASE("complete_cb receives patch and files_touched",
          "[delegation][gh29][v2.1.5]") {
    using namespace gh29_cb_tests;
    ScopedHomeDeleg home;
    auto project = make_project();

    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    struct Captured {
        std::string id, tier, summary, patch;
        int success = -1;
        std::vector<std::string> files;
    } cap;
    auto complete = [](const ent_delegation_result_t* r, void* ud) {
        auto* c = static_cast<Captured*>(ud);
        c->id = r->delegation_id;
        c->tier = r->target_tier;
        c->summary = r->summary;
        c->patch = std::string(r->patch, r->patch_len);
        c->success = r->success;
        for (size_t i = 0; i < r->files_touched_len; ++i) {
            c->files.emplace_back(r->files_touched[i]);
        }
        return ENT_DECISION_ACCEPT;
    };

    // gh#33 (v2.1.6): SandboxManager is engine-scoped; tests now build
    // their own and pass a non-owning pointer.
    SandboxManager sandbox(project);
    DelegationManager mgr(edit_loop, nullptr, tier_res, project, &sandbox);
    // Need a dir-swap that actually chdirs (so edit_loop writes in
    // the sandbox, not the project).
    auto chdir_fn = +[](const std::string& /*key*/, const fs::path& p,
                        bool /*entering*/, void* /*ud*/) {
        std::error_code ec;
        fs::current_path(p, ec);
    };
    mgr.set_dir_swap(chdir_fn, nullptr);
    mgr.set_delegation_callbacks(nullptr, complete, &cap);

    LoopContext parent;
    auto saved_cwd = fs::current_path();
    mgr.execute_delegation(parent, "eng", "edit a.txt");
    fs::current_path(saved_cwd);  // restore before assertions

    CHECK(cap.success == 1);
    // gh#160 (v2.13.0): ids are minted per delegation ("d<depth>_<n>")
    // so siblings cannot share a sandbox dir or a pending patch file.
    CHECK(cap.id.rfind("d1", 0) == 0);
    CHECK(cap.id != "d1");
    CHECK(cap.tier == "eng");
    CHECK(cap.files.size() == 1);
    CHECK(cap.files[0] == "a.txt");
    CHECK(cap.patch.find("hello") != std::string::npos);
    CHECK(cap.patch.find("world") != std::string::npos);

    // Project unchanged (the entire point of gh#29)
    std::ifstream in(project / "a.txt");
    std::string content((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
    CHECK(content == "hello\n");
    fs::remove_all(project);
}

TEST_CASE("null complete_cb writes patch to pending/<id>.patch",
          "[delegation][gh29][v2.1.5]") {
    using namespace gh29_cb_tests;
    ScopedHomeDeleg home;
    auto project = make_project();

    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    SandboxManager sandbox(project);  // gh#33 (v2.1.6)
    DelegationManager mgr(edit_loop, nullptr, tier_res, project, &sandbox);
    auto chdir_fn = +[](const std::string& /*key*/, const fs::path& p,
                        bool /*entering*/, void* /*ud*/) {
        std::error_code ec;
        fs::current_path(p, ec);
    };
    mgr.set_dir_swap(chdir_fn, nullptr);
    // No callbacks registered — default-deny path.

    LoopContext parent;
    auto saved_cwd = fs::current_path();
    mgr.execute_delegation(parent, "eng", "edit a.txt");
    fs::current_path(saved_cwd);

    // Find any pending patch under $HOME/.entropic/sandbox/*/pending/
    bool found = false;
    auto sb_root = home.tmp_home / ".entropic" / "sandbox";
    if (fs::exists(sb_root)) {
        for (auto& sess : fs::directory_iterator(sb_root)) {
            auto pending = sess.path() / "pending";
            if (!fs::exists(pending)) { continue; }
            // gh#160: the basename is now "d1_<n>.patch".
            for (const auto& entry : fs::directory_iterator(pending)) {
                std::ifstream in(entry.path());
                std::string content((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
                if (content.find("hello") != std::string::npos &&
                    content.find("world") != std::string::npos) {
                    found = true;
                }
            }
        }
    }
    CHECK(found);
    fs::remove_all(project);
}

TEST_CASE("complete_cb REJECT writes patch to pending/<id>.patch",
          "[delegation][gh29][v2.1.5]") {
    using namespace gh29_cb_tests;
    ScopedHomeDeleg home;
    auto project = make_project();

    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    auto complete = [](const ent_delegation_result_t* /*r*/, void* /*ud*/) {
        return ENT_DECISION_REJECT;
    };

    SandboxManager sandbox(project);  // gh#33 (v2.1.6)
    DelegationManager mgr(edit_loop, nullptr, tier_res, project, &sandbox);
    auto chdir_fn = +[](const std::string& /*key*/, const fs::path& p,
                        bool /*entering*/, void* /*ud*/) {
        std::error_code ec;
        fs::current_path(p, ec);
    };
    mgr.set_dir_swap(chdir_fn, nullptr);
    mgr.set_delegation_callbacks(nullptr, complete, nullptr);

    LoopContext parent;
    auto saved_cwd = fs::current_path();
    mgr.execute_delegation(parent, "eng", "edit a.txt");
    fs::current_path(saved_cwd);

    bool found = false;
    auto sb_root = home.tmp_home / ".entropic" / "sandbox";
    if (fs::exists(sb_root)) {
        for (auto& sess : fs::directory_iterator(sb_root)) {
            auto pending = sess.path() / "pending";
            // gh#160: "d1_<n>.patch" — any pending patch proves delivery.
            if (fs::exists(pending)
                && fs::directory_iterator(pending) != fs::directory_iterator{}) {
                found = true;
            }
        }
    }
    CHECK(found);
    fs::remove_all(project);
}

// ── v2.3.10: backstop coverage scenarios (gh#23) ─────────
// Resume delegation (gh#32), storage records, exception shields,
// log_child_result warn branch, and mid-pipeline failure paths.

#include <stdexcept>

namespace v2310 {

/// Capture child context state on entry to the loop.
struct CapturedCtx {
    std::vector<Message> seen;
    int call_count = 0;
};

static void capture_loop(LoopContext& ctx, void* ud) {
    auto* c = static_cast<CapturedCtx*>(ud);
    c->seen = ctx.messages;
    c->call_count++;
    Message a;
    a.role = "assistant";
    a.content = "done";
    ctx.messages.push_back(std::move(a));
    ctx.state = AgentState::COMPLETE;
}

/// Build a simple two-message seed history.
static std::vector<Message> seed_history(bool with_system) {
    std::vector<Message> seed;
    if (with_system) {
        Message s; s.role = "system"; s.content = "PRIOR SYSTEM";
        seed.push_back(s);
    }
    Message u; u.role = "user"; u.content = "earlier turn";
    seed.push_back(u);
    Message a; a.role = "assistant"; a.content = "earlier reply";
    seed.push_back(a);
    return seed;
}

/// Mock storage capturing delegation lifecycle events.
struct MockStorage {
    int create_called = 0;
    int complete_called = 0;
    std::string parent_id, delegating_tier, target_tier, task;
    std::string status, summary;
    std::string saved_conversation_id;  ///< gh#224 (v2.14.7)
    std::string saved_messages_json;    ///< gh#224 (v2.14.7)
};

/**
 * @brief Mock save_conversation: record what was persisted (gh#224).
 * @internal
 * @version 2.14.7
 */
static bool mock_save_conversation(const char* cid, const char* mj,
                                   void* ud) {
    auto* m = static_cast<MockStorage*>(ud);
    m->saved_conversation_id = cid ? cid : "";
    m->saved_messages_json = mj ? mj : "";
    return true;
}

static bool mock_create_delegation(
    const char* pid, const char* dt, const char* tt, const char* tk,
    int /*mt*/, std::string& did, std::string& ccid, void* ud) {
    auto* m = static_cast<MockStorage*>(ud);
    m->create_called++;
    m->parent_id = pid ? pid : "";
    m->delegating_tier = dt ? dt : "";
    m->target_tier = tt ? tt : "";
    m->task = tk ? tk : "";
    did = "del-1";
    ccid = "child-conv-1";
    return true;
}

static bool mock_complete_delegation(
    const char* /*did*/, const char* st, const char* sm, void* ud) {
    auto* m = static_cast<MockStorage*>(ud);
    m->complete_called++;
    m->status = st ? st : "";
    m->summary = sm ? sm : "";
    return true;
}

} // namespace v2310

TEST_CASE("execute_resume_delegation handles seed history variants",
          "[v2.3.10][core][delegation_coverage][REQ-DELEG-002]") {
    using namespace v2310;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    CapturedCtx cap;
    DelegationManager mgr(capture_loop, &cap, tier_res);
    LoopContext parent;

    SECTION("no system in seed -> tier system prompt prepended") {
        cap = {};
        mgr.execute_resume_delegation(
            parent, "researcher", "follow up", seed_history(false));
        REQUIRE(cap.seen.size() == 4);  // sys + 2 seed + new user
        CHECK(cap.seen.front().role == "system");
        CHECK(cap.seen.back().role == "user");
        CHECK(cap.seen.back().content.find("follow up")
              != std::string::npos);
    }
    SECTION("seed already has system -> preserved") {
        cap = {};
        mgr.execute_resume_delegation(
            parent, "eng", "next", seed_history(true));
        REQUIRE(cap.seen.size() == 4);  // system + user + assistant + new user
        CHECK(cap.seen.front().content == "PRIOR SYSTEM");
    }
}

TEST_CASE("execute_resume_delegation precondition rejections",
          "[v2.3.10][core][delegation_coverage][REQ-DELEG-002]") {
    MockChildLoop loop_mock;

    SECTION("unknown tier short-circuits") {
        MockTierResolution tier_mock;
        tier_mock.tier_valid = false;
        auto tier_res = make_mock_tier_res(tier_mock);
        DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
        LoopContext parent;
        auto result = mgr.execute_resume_delegation(
            parent, "ghost", "task", {});
        CHECK_FALSE(result.success);
        CHECK(result.summary.find("Unknown tier") != std::string::npos);
        CHECK(loop_mock.call_count == 0);
    }
    SECTION("start_cb REJECT short-circuits") {
        MockTierResolution tier_mock;
        auto tier_res = make_mock_tier_res(tier_mock);
        DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
        auto rej = [](const ent_delegation_request_t*, void*) {
            return ENT_DECISION_REJECT;
        };
        mgr.set_delegation_callbacks(rej, nullptr, nullptr);
        LoopContext parent;
        auto result = mgr.execute_resume_delegation(
            parent, "eng", "task", {});
        CHECK_FALSE(result.success);
        CHECK(loop_mock.call_count == 0);
    }
}

// gh#224 (v2.14.7): StorageInterface::save_conversation had no caller, so
// a delegation's child conversation row stayed empty and
// entropic.resume_delegation, which promises "full conversation state
// loaded", resumed with no history at all.
SCENARIO("v2.14.7: a delegation persists its child conversation",
         "[delegation][storage][2.14.7][REQ-DELEG-002]") {
    using namespace v2310;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockStorage mock_storage;
    StorageInterface storage_iface{};
    storage_iface.create_delegation = mock_create_delegation;
    storage_iface.complete_delegation = mock_complete_delegation;
    storage_iface.save_conversation = mock_save_conversation;
    storage_iface.user_data = &mock_storage;
    MockChildLoop loop_mock;
    loop_mock.response = "Measured the span: 412 m.";
    DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
    mgr.set_storage(&storage_iface);
    LoopContext parent;
    parent.conversation_id = "root-conv-1";
    mgr.execute_delegation(parent, "eng", "measure the span");
    THEN("the child's messages are saved under its own conversation") {
        CHECK(mock_storage.saved_conversation_id == "child-conv-1");
        auto j = nlohmann::json::parse(mock_storage.saved_messages_json,
                                       nullptr, false);
        REQUIRE(j.is_array());
        CHECK(mock_storage.saved_messages_json.find("Measured the span")
              != std::string::npos);
        CHECK(mock_storage.saved_messages_json.find("measure the span")
              != std::string::npos);  // the task the child was given
    }
}

TEST_CASE("Storage interface lifecycle integration",
          "[v2.3.10][core][delegation_coverage][REQ-DELEG-002]") {
    using namespace v2310;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    MockStorage mock_storage;
    StorageInterface storage_iface{};
    storage_iface.create_delegation = mock_create_delegation;
    storage_iface.complete_delegation = mock_complete_delegation;
    storage_iface.user_data = &mock_storage;

    // Note on `delegating_tier`: backend.h documents this argument as the
    // tier that *initiated* the delegation (parent), but the implementation
    // in delegation.cpp derives `src_tier` from `child_ctx.locked_tier`,
    // which is set to the *target* tier just before the create call. The
    // tests below pin the current behavior (target tier passed) — the
    // doc/code mismatch is tracked separately, out of v2.3.10 scope.

    SECTION("success path -> create + complete with completed status") {
        MockChildLoop loop_mock;
        DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
        mgr.set_storage(&storage_iface);
        LoopContext parent;
        auto result = mgr.execute_delegation(parent, "eng", "ship it");
        CHECK(result.success);
        CHECK(mock_storage.create_called == 1);
        CHECK(mock_storage.complete_called == 1);
        CHECK(mock_storage.delegating_tier == "eng");
        CHECK(mock_storage.target_tier == "eng");
        CHECK(mock_storage.task == "ship it");
        CHECK(mock_storage.status == "completed");
    }
    SECTION("gh#48 regression: parent_conversation_id reaches create_delegation") {
        // gh#48 (regressed on 2.7.x): build_child_context() dropped the
        // `child.parent_conversation_id = parent_ctx.conversation_id` line
        // (kept only in build_resumed_child_context). A normal delegation then
        // passes an EMPTY parent to storage_->create_delegation — which the
        // real SqliteStorageBackend FK guard rejects, so the delegations table
        // stays empty and entropic.followup always returns the no-matches
        // sentinel. This asserts the parent propagates through the production
        // path (build_child_context -> create_storage_record -> create_delegation).
        MockChildLoop loop_mock;
        DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
        mgr.set_storage(&storage_iface);
        LoopContext parent;
        parent.conversation_id = "root-conv-1";  // root conv (gh#48 v2.1.12)
        auto result = mgr.execute_delegation(parent, "eng", "task");
        CHECK(result.success);
        REQUIRE(mock_storage.create_called == 1);
        CHECK(mock_storage.parent_id == "root-conv-1");
    }
    SECTION("failed loop -> status=failed (delegating_tier = target)") {
        auto stuck_loop = [](LoopContext& ctx, void*) {
            ctx.state = AgentState::IDLE;
        };
        DelegationManager mgr(stuck_loop, nullptr, tier_res);
        mgr.set_storage(&storage_iface);
        LoopContext parent;
        parent.locked_tier = "lead";
        auto result = mgr.execute_delegation(parent, "eng", "task");
        CHECK_FALSE(result.success);
        CHECK(mock_storage.delegating_tier == "eng");
        CHECK(mock_storage.status == "failed");
    }
    SECTION("NULL storage callbacks are a no-op") {
        MockChildLoop loop_mock;
        DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
        StorageInterface empty{};
        mgr.set_storage(&empty);
        LoopContext parent;
        CHECK(mgr.execute_delegation(parent, "eng", "task").success);
    }
}

TEST_CASE("log_child_result emits warn branch for terminal_reason",
          "[v2.3.10][core][delegation_coverage]") {
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);
    auto loop_fn = [](LoopContext& ctx, void*) {
        ctx.metadata["terminal_reason"] = "budget_exhausted";
        Message m; m.role = "assistant"; m.content = "synth";
        ctx.messages.push_back(std::move(m));
        ctx.state = AgentState::COMPLETE;
    };
    DelegationManager mgr(loop_fn, nullptr, tier_res);
    LoopContext parent;
    auto result = mgr.execute_delegation(parent, "eng", "task");
    // COMPLETE + non-empty terminal_reason -> success=false (warn branch).
    CHECK_FALSE(result.success);
    CHECK(result.terminal_reason == "budget_exhausted");
}

TEST_CASE("Exception shields treat throwing callbacks as REJECT",
          "[v2.3.10][core][delegation_coverage][REQ-DELEG-002]") {
    using namespace gh29_cb_tests;
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    SECTION("throwing start_cb -> delegation rejected, child not run") {
        MockChildLoop loop_mock;
        DelegationManager mgr(mock_run_child, &loop_mock, tier_res);
        auto throw_start =
            [](const ent_delegation_request_t*, void*) -> ent_decision_t {
            throw std::runtime_error("buggy");
        };
        mgr.set_delegation_callbacks(throw_start, nullptr, nullptr);
        LoopContext parent;
        auto result = mgr.execute_delegation(parent, "eng", "task");
        CHECK_FALSE(result.success);
        CHECK(result.summary.find("rejected") != std::string::npos);
        CHECK(loop_mock.call_count == 0);
    }
    SECTION("throwing complete_cb -> patch persisted to pending/") {
        ScopedHomeDeleg home;
        auto project = make_project();
        auto throw_complete =
            [](const ent_delegation_result_t*, void*) -> ent_decision_t {
            throw std::runtime_error("buggy");
        };
        SandboxManager sandbox(project);
        DelegationManager mgr(edit_loop, nullptr, tier_res, project,
                              &sandbox);
        auto chdir_fn = +[](const std::string&,
                            const std::filesystem::path& p, bool, void*) {
            std::error_code ec;
            std::filesystem::current_path(p, ec);
        };
        mgr.set_dir_swap(chdir_fn, nullptr);
        mgr.set_delegation_callbacks(nullptr, throw_complete, nullptr);
        LoopContext parent;
        auto saved = std::filesystem::current_path();
        mgr.execute_delegation(parent, "eng", "edit a.txt");
        std::filesystem::current_path(saved);

        bool found = false;
        auto sb_root = home.tmp_home / ".entropic" / "sandbox";
        if (std::filesystem::exists(sb_root)) {
            for (auto& sess :
                     std::filesystem::directory_iterator(sb_root)) {
                auto pending = sess.path() / "pending";
                if (std::filesystem::exists(pending)
                    && std::filesystem::directory_iterator(pending)
                       != std::filesystem::directory_iterator{}) {
                    found = true;
                }
            }
        }
        CHECK(found);
        std::filesystem::remove_all(project);
    }
}

TEST_CASE("Pipeline mid-stream failure paths break the loop",
          "[v2.3.10][core][delegation_coverage][REQ-DELEG-004]") {
    SECTION("unknown tier on stage 1 stops after stage 0") {
        auto resolve =
            [](const std::string& name, void*) -> ChildContextInfo {
            ChildContextInfo info;
            info.valid = (name == "a");
            info.system_prompt = "sys";
            return info;
        };
        TierResolutionInterface tier_res{};
        tier_res.resolve_tier = resolve;

        int call_count = 0;
        auto loop_fn = [](LoopContext& ctx, void* ud) {
            (*static_cast<int*>(ud))++;
            Message m; m.role = "assistant"; m.content = "ok";
            ctx.messages.push_back(std::move(m));
            ctx.state = AgentState::COMPLETE;
        };
        DelegationManager mgr(loop_fn, &call_count, tier_res);
        LoopContext parent;
        std::vector<DelegationResult> sl4;
        auto result = mgr.execute_pipeline(parent, {"a", "b"}, "do it", sl4);
        CHECK_FALSE(result.success);
        CHECK(result.summary.find("Unknown tier") != std::string::npos);
        CHECK(call_count == 1);
    }
    SECTION("non-COMPLETE child state breaks pipeline after first stage") {
        MockTierResolution tier_mock;
        auto tier_res = make_mock_tier_res(tier_mock);
        int call_count = 0;
        auto stuck_loop = [](LoopContext& ctx, void* ud) {
            (*static_cast<int*>(ud))++;
            ctx.state = AgentState::IDLE;
        };
        DelegationManager mgr(stuck_loop, &call_count, tier_res);
        LoopContext parent;
        std::vector<DelegationResult> sl5;
        auto result = mgr.execute_pipeline(
            parent, {"a", "b", "c"}, "task", sl5);
        CHECK_FALSE(result.success);
        CHECK(call_count == 1);
    }
}

// ── gh#125 (v2.10.0): per-stage {tier, task} accumulated in stage_log ────────

TEST_CASE("gh#125: execute_pipeline populates stage_log with per-stage results",
          "[delegation][gh125][regression][REQ-DELEG-004]") {
    // Pre-fix: execute_pipeline takes 3 parameters; no stage log is
    // accumulated. The caller in execute_pending_pipeline only has the
    // final-stage DelegationResult and cannot produce per-stage output.
    // Fix: add std::vector<DelegationResult>& stage_log out-parameter.
    // run_pipeline_stage pushes a copy of last_result after run_child.
    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    auto loop_fn = [](LoopContext& ctx, void* /*ud*/) {
        ctx.state = AgentState::COMPLETE;
        Message m;
        m.role = "assistant";
        m.content = "done for " + ctx.locked_tier;
        ctx.messages.push_back(std::move(m));
    };

    DelegationManager mgr(loop_fn, nullptr, tier_res);
    LoopContext parent;

    // RED before fix: execute_pipeline(parent, stages, task, stage_log) does
    // not compile — there is no 4th parameter.
    std::vector<DelegationResult> stage_log;
    auto result = mgr.execute_pipeline(
        parent, {"eng", "qa"}, "build and test", stage_log);

    REQUIRE(result.success);
    REQUIRE(stage_log.size() == 2);
    CHECK(stage_log[0].target_tier == "eng");
    CHECK(stage_log[1].target_tier == "qa");
}

// ── gh#160 (v2.13.0): opt-in sandbox isolation, wired ────────────────────────

namespace gh160_tests {
namespace fs = std::filesystem;
using gh29_cb_tests::ScopedHomeDeleg;
using gh29_cb_tests::make_project;

/**
 * @brief Child loop that writes one file named after its task.
 * @internal
 * @version 2.13.0
 */
static void write_task_file_loop(LoopContext& ctx, void* /*ud*/) {
    std::string name = "unnamed";
    for (auto rit = ctx.messages.rbegin(); rit != ctx.messages.rend(); ++rit) {
        if (rit->role == "user") { name = rit->content.substr(0, 6); break; }
    }
    std::ofstream(fs::current_path() / (name + ".txt")) << name << "\n";
    Message m;
    m.role = "assistant";
    m.content = "wrote " + name;
    ctx.messages.push_back(std::move(m));
    ctx.state = AgentState::COMPLETE;
}

/**
 * @brief Records every dir-swap the manager performs, in order.
 * @internal
 * @version 2.13.0
 */
struct SwapLog {
    std::vector<std::string> paths;   ///< Each path the swap was asked for
    std::vector<std::string> keys;    ///< Session key seen on each swap
};

} // namespace gh160_tests

TEST_CASE("gh#160: sibling delegations get distinct sandbox ids",
          "[delegation][gh160][v2.13.0][REQ-DELEG-005]") {
    using namespace gh160_tests;
    ScopedHomeDeleg home;
    auto project = make_project();

    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    SandboxManager sandbox(project);
    DelegationManager mgr(write_task_file_loop, nullptr, tier_res,
                          project, &sandbox);
    auto chdir_fn = +[](const std::string& /*session_key*/,
                        const fs::path& p, bool /*entering*/, void* /*ud*/) {
        std::error_code ec;
        fs::current_path(p, ec);
    };
    mgr.set_dir_swap(chdir_fn, nullptr);

    // No complete callback → every patch lands in pending/<id>.patch.
    // Two siblings sharing an id means the second overwrites the first.
    LoopContext parent;
    auto saved_cwd = fs::current_path();
    mgr.execute_delegation(parent, "eng", "alpha");
    mgr.execute_delegation(parent, "eng", "bravo");
    fs::current_path(saved_cwd);

    auto pending = sandbox.session_base() / "pending";
    std::vector<std::string> patches;
    for (const auto& e : fs::directory_iterator(pending)) {
        patches.push_back(e.path().filename().string());
    }
    // RED before gh#160: both delegations mint "d1", so pending/ holds
    // exactly one file and alpha's patch is gone.
    CHECK(patches.size() == 2);
    fs::remove_all(project);
}

TEST_CASE("gh#160: a nested delegation restores its parent's sandbox",
          "[delegation][gh160][v2.13.0][REQ-DELEG-005]") {
    using namespace gh160_tests;
    ScopedHomeDeleg home;
    auto project = make_project();

    MockTierResolution tier_mock;
    auto tier_res = make_mock_tier_res(tier_mock);

    SwapLog log;
    SandboxManager sandbox(project);

    // The child delegates once more, so two ScopedSandbox scopes nest.
    struct Nested {
        DelegationManager* mgr = nullptr;
        int depth_seen = 0;
    } nested;

    auto child_loop = +[](LoopContext& ctx, void* ud) {
        auto* n = static_cast<Nested*>(ud);
        if (ctx.delegation_depth == 1) {
            n->depth_seen = 1;
            n->mgr->execute_delegation(ctx, "eng", "inner");
        }
        Message m;
        m.role = "assistant";
        m.content = "done";
        ctx.messages.push_back(std::move(m));
        ctx.state = AgentState::COMPLETE;
    };

    DelegationManager mgr(child_loop, &nested, tier_res, project, &sandbox);
    nested.mgr = &mgr;

    auto swap_fn = +[](const std::string& key, const fs::path& p,
                       bool /*entering*/, void* ud) {
        auto* l = static_cast<SwapLog*>(ud);
        l->paths.push_back(p.string());
        l->keys.push_back(key);
    };
    mgr.set_dir_swap(swap_fn, &log);

    LoopContext parent;
    parent.session_key = "ws-a";
    mgr.execute_delegation(parent, "eng", "outer");

    REQUIRE(nested.depth_seen == 1);
    REQUIRE(log.paths.size() == 4);          // in(d1) in(d2) out(d2) out(d1)
    // RED before gh#160: the inner scope restores to the repo root, so the
    // outer delegation's remaining turns write into the user's project.
    CHECK(log.paths[2] == log.paths[0]);
    CHECK(log.paths[3] == project.string());
    // RED before gh#160: the swap carries no session key at all.
    CHECK(log.keys[0] == "ws-a");
    fs::remove_all(project);
}

// ── gh#162 (v2.13.0): explicit context seeds ───────────────────────────

TEST_CASE("gh#162: seeded context reaches the child's opening message",
          "[delegation][gh162][v2.13.0][REQ-DELEG-006]") {
    MockTierResolution tier_mock;
    tier_mock.completion_instructions = "Call entropic.complete when done.";
    auto tier_res = make_mock_tier_res(tier_mock);

    struct Seen {
        std::string opening;   ///< Child's first user message
        std::string system;    ///< Child's system message
    } seen;

    auto capture_loop = +[](LoopContext& ctx, void* ud) {
        auto* s = static_cast<Seen*>(ud);
        for (const auto& m : ctx.messages) {
            if (m.role == "system") { s->system = m.content; }
            if (m.role == "user") { s->opening = m.content; }
        }
        Message m;
        m.role = "assistant";
        m.content = "ok";
        ctx.messages.push_back(std::move(m));
        ctx.state = AgentState::COMPLETE;
    };

    DelegationManager mgr(capture_loop, &seen, tier_res);
    LoopContext parent;

    std::vector<ContextRef> context = {
        {"app/include/slam/SlamConfig.hpp", "40-95", "fusion weights"},
        {"src/slam/FusedPoseEstimator.cpp", "", ""},
    };
    auto result = mgr.execute_delegation(
        parent, "reader", "Explain the latency compensation math",
        std::nullopt, context);

    REQUIRE(result.success);
    // RED before gh#162: nothing carried the lead's paths, so the child's
    // opening message was the prose task alone and it searched blind.
    CHECK(seen.opening.find("app/include/slam/SlamConfig.hpp")
          != std::string::npos);
    CHECK(seen.opening.find("lines 40-95") != std::string::npos);
    CHECK(seen.opening.find("fusion weights") != std::string::npos);
    CHECK(seen.opening.find("src/slam/FusedPoseEstimator.cpp")
          != std::string::npos);
    // References, never excerpts — the child opens the files itself.
    CHECK(seen.opening.find("Read them directly") != std::string::npos);
    // The task itself still arrives, after the block.
    CHECK(seen.opening.find("latency compensation") != std::string::npos);
    // ...and the record keeps what the child was given.
    CHECK(result.task.find("SlamConfig.hpp") != std::string::npos);
}

TEST_CASE("gh#162: no context means a byte-identical opening message",
          "[delegation][gh162][v2.13.0][REQ-DELEG-006]") {
    MockTierResolution tier_mock;
    tier_mock.completion_instructions = "";
    auto tier_res = make_mock_tier_res(tier_mock);

    std::string opening;
    auto capture_loop = +[](LoopContext& ctx, void* ud) {
        auto* s = static_cast<std::string*>(ud);
        for (const auto& m : ctx.messages) {
            if (m.role == "user") { *s = m.content; }
        }
        ctx.state = AgentState::COMPLETE;
    };

    DelegationManager mgr(capture_loop, &opening, tier_res);
    LoopContext parent;
    mgr.execute_delegation(parent, "eng", "do the thing");
    CHECK(opening == "do the thing");
}
