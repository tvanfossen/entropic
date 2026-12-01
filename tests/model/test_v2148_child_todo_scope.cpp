// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_child_todo_scope.cpp
 * @brief Model test: a delegated child's todo list is its own, and the
 *        lead's list survives the delegation (gh#177).
 *
 * A child shares its parent's session key (gh#158), so its entropic.todo
 * writes landed in the parent's list, and the parent's [TODO STATE] anchor
 * was re-injected into the child. User decision 2026-11-26: a child's
 * checklist belongs to the delegation. The todo list and the anchors now
 * key on the loop's state scope, and a child's scope is released when it
 * ends.
 *
 * Two turns on one context (multi-turn rule):
 * 1. the lead adds its own item, then delegates planning to 'planner',
 *    which adds its own items;
 * 2. the lead marks its item completed.
 *
 * The lead's [TODO STATE] anchor after turn 2 must hold its item and
 * none of the child's. Engagement: the child's todo calls ran under a child scope
 * (the "[todo] session=" log line carries the child's key).
 *
 * @version 2.14.8
 */

#include "engine_test_helpers.h"

#include <sstream>
#include <set>
#include <regex>
#include <algorithm>
#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/tool_executor.h>

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

CATCH_REGISTER_LISTENER(ModelTestListener)

namespace child_todo {

/**
 * @brief Tool menus per tier: the lead plans and delegates, the child plans.
 * @version 2.14.8
 */
struct Menus {
    std::string lead;     ///< todo + delegate + complete
    std::string planner;  ///< todo + complete
};

/**
 * @brief Tool prompt per tier.
 * @param tier Tier being prompted.
 * @param result Output (allocated).
 * @param ud Menus.
 * @return 0.
 * @callback
 * @version 2.14.8
 */
inline int menu_for(const char* tier, char** result, void* ud) {
    const auto* m = static_cast<const Menus*>(ud);
    const bool child = tier != nullptr && std::string(tier) == "planner";
    *result = alloc_cstr(child ? m->planner : m->lead);
    return 0;
}

/**
 * @brief Tier resolution: the planner is told to plan with entropic.todo.
 * @param tier_name Target tier.
 * @param user_data Unused.
 * @return Child context info.
 * @callback
 * @version 2.14.8
 */
inline ChildContextInfo planner_tier(const std::string& tier_name,
                                     void* /*user_data*/) {
    ChildContextInfo info;
    info.valid = true;
    info.system_prompt =
        "You are " + tier_name + ". Write the plan you are given as items "
        "with the entropic.todo tool (action add, one call per item), then "
        "call entropic.complete with a one-line summary.";
    info.allowed_tools = {"entropic.todo", "entropic.complete"};
    return info;
}

/**
 * @brief The lead's [TODO STATE] anchor in @p messages.
 *
 * The todo tool's result is only "(engine: ... directive accepted)"; the
 * list itself reaches the loop as the todo_state context anchor (gh#253),
 * so that is what the lead sees as its list.
 *
 * @param messages Conversation.
 * @return The anchor's content, or "".
 * @utility
 * @version 2.14.8
 */
inline std::string todo_anchor(const std::vector<Message>& messages) {
    std::string out;
    for (const auto& m : messages) {
        auto it = m.metadata.find("anchor_key");
        if (it != m.metadata.end() && it->second == "todo_state") {
            out = m.content;
        }
    }
    return out;
}

}  // namespace child_todo

namespace {

/**
 * @brief Lower-cased copy.
 * @param s Text.
 * @return Lower case.
 * @utility
 * @version 2.15.0
 */
std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

/**
 * @brief The contents a tier ADDED through entropic.todo, from the tool-call log.
 * @param log_name Test log.
 * @param tier Tier whose calls to read.
 * @return Lower-cased contents.
 * @utility
 * @version 2.15.0
 */
std::set<std::string> todo_add_contents(const std::string& log_name, const std::string& tier) {
    static const std::regex kContent(R"rx("action":"add","content":"([^"]*)")rx");
    std::set<std::string> out;
    for (const auto& line : test_log_lines(log_name, "tier=" + tier + " tool=entropic.todo")) {
        std::smatch m;
        if (std::regex_search(line, m, kContent)) { out.insert(lower(m[1].str())); }
    }
    return out;
}

/**
 * @brief The item texts of a [TODO STATE] anchor ("N. [status] text" lines).
 * @param anchor Anchor text.
 * @return Lower-cased item texts.
 * @utility
 * @version 2.15.0
 */
std::vector<std::string> todo_entries(const std::string& anchor) {
    static const std::regex kItem(R"rx(^\s*\d+\.\s*\[[^\]]*\]\s*(.+?)\s*$)rx");
    std::vector<std::string> out;
    std::istringstream in(anchor);
    for (std::string line; std::getline(in, line);) {
        std::smatch m;
        if (std::regex_match(line, m, kItem)) { out.push_back(lower(m[1].str())); }
    }
    return out;
}

/**
 * @brief Join a set for an INFO line.
 * @param s Set.
 * @return "a | b".
 * @utility
 * @version 2.15.0
 */
std::string join(const std::set<std::string>& s) {
    std::string out;
    for (const auto& x : s) { out += (out.empty() ? "" : " | ") + x; }
    return out;
}

}  // namespace

SCENARIO("v2.14.8: a delegated child's todo list does not touch the lead's",
         "[model][engine][gh177][delegation][todo][2.14.8][REQ-DELEG-002]")
{
    namespace fs = std::filesystem;
    using namespace child_todo;
    REQUIRE(g_ctx.initialized);
    const std::string log_name = "v2148_child_todo_scope";
    start_test_log(log_name);
    auto project = fs::temp_directory_path() /
                   ("entropic_v2148_child_todo_" + std::to_string(::getpid()));
    fs::remove_all(project);
    fs::create_directories(project);

    entropic::PermissionsConfig perms;
    perms.allow = {"*"};
    entropic::ServerManager servers(perms, project);
    entropic::MCPConfig mcp_cfg;
    servers.init_builtins(mcp_cfg, {"planner"},
                          (fs::path(MODEL_PATH) / "data").string());
    servers.initialize();
    const std::string registry = servers.list_tools();
    Menus menus{
        tools_named(registry, {"entropic.todo", "entropic.delegate",
                               "entropic.complete"}),
        tools_named(registry, {"entropic.todo", "entropic.complete"})};
    REQUIRE(nlohmann::json::parse(menus.lead).size() == 3);
    REQUIRE(nlohmann::json::parse(menus.planner).size() == 2);

    auto iface = make_real_interface();
    iface.get_tool_prompt = menu_for;
    iface.tool_prompt_data = &menus;
    LoopConfig lc;
    lc.max_iterations = 12;
    lc.stream_output = false;
    lc.auto_approve_tools = true;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.set_project_dir(project);
    TierResolutionInterface tri;
    tri.resolve_tier = planner_tier;
    tri.tier_exists = mock_tier_exists;
    tri.get_tier_param = [](const std::string& tier, const std::string& param,
                            void* /*ud*/) -> std::string {
        return (tier == g_ctx.default_tier && param == "explicit_completion")
            ? "true" : "";
    };
    engine.set_tier_resolution(tri);
    // As the facade wires it (gh#177): a finished child's list is released.
    entropic::TodoCallbacks todo_cb;
    todo_cb.release_scope = [](const std::string& scope, void* ud) {
        static_cast<entropic::ServerManager*>(ud)->release_session(scope);
    };
    todo_cb.user_data = &servers;
    engine.set_todo_callbacks(todo_cb);

    const std::unordered_map<std::string, std::vector<std::string>> allowed{
        {g_ctx.default_tier, {"entropic.todo", "entropic.delegate",
                              "entropic.complete"}},
        {"planner", {"entropic.todo", "entropic.complete"}}};
    entropic::ToolExecutor executor(servers, engine.loop_config(),
                                    engine.callbacks(),
                                    engine.build_directive_hooks());
    executor.set_tier_allowed_tools(&allowed);
    ToolExecutionInterface tei;
    tei.process_tool_calls = [](LoopContext& ctx,
                                const std::vector<ToolCall>& calls, void* ud) {
        return static_cast<entropic::ToolExecutor*>(ud)
            ->process_tool_calls(ctx, calls);
    };
    tei.user_data = &executor;
    engine.set_tool_executor(tei);

    auto turn1 = engine.run(make_messages(
        "You are a lead. Track YOUR OWN work with entropic.todo. Delegate "
        "planning to the 'planner' tier with entropic.delegate. Finish each "
        "answer with entropic.complete.",
        "First add one todo item for yourself: 'review the bridge plan' "
        "(status pending). Then delegate to planner the task: 'plan a "
        "bridge inspection as two items: inspect the cables, inspect the "
        "towers'. Then complete with a one-line summary."));
    Message follow;
    follow.role = "user";
    follow.content = "Mark your item 0 completed with entropic.todo (action "
                     "update, index 0, status completed), then complete.";
    turn1.push_back(follow);
    auto turn2 = engine.run(std::move(turn1));

    const int child_todo = count_log_lines(log_name, "[todo] session='\x1f" "d");
    const int delegations = count_log_lines(log_name, "Running child loop: tier=planner");
    const std::string lead_list = todo_anchor(turn2);
    INFO("delegations=" << delegations << " child todo calls=" << child_todo
         << "\nlead's todo anchor: " << lead_list);
    REQUIRE(delegations >= 1);  // engagement: a child ran
    REQUIRE(child_todo >= 1);   // and planned under its own scope
    REQUIRE_FALSE(lead_list.empty());
    CHECK(lead_list.find("review the bridge plan") != std::string::npos);
    // v2.15.0 (maintainer-approved 2026-12-01): assert PROVENANCE, not
    // content. The contract is that the child's writes never land in the
    // lead's list. The lead may copy the plan into its own list (the gate
    // saw it do so); then the entries are its own.
    const auto lead_adds = todo_add_contents(log_name, g_ctx.default_tier);
    const auto child_adds = todo_add_contents(log_name, "planner");
    INFO("lead added: " << join(lead_adds) << "\nchild added: " << join(child_adds));
    REQUIRE_FALSE(child_adds.empty());
    for (const auto& entry : todo_entries(lead_list)) {
        INFO("lead list entry: " << entry);
        CHECK(lead_adds.count(entry) == 1);  // added by the lead itself
    }
    CHECK(engine.last_turn_failure().empty());
    end_test_log();
    fs::remove_all(project);
}
