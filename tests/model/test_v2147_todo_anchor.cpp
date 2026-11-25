// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2147_todo_anchor.cpp
 * @brief Model test — the todo list reaches the model as a context anchor
 *        across turns (gh#253).
 *
 * Seven directive types never reached their handlers: the envelope carried
 * only the type, and build_directive rebuilt four. The todo tool's
 * context_anchor and presenter notification were among them, so a model
 * that planned with entropic.todo never saw its list again. Here a real
 * model plans with entropic.todo, then in the next turn updates the list.
 * Each turn's later prompts must carry the "[TODO STATE]" anchor.
 *
 * @version 2.14.7
 */

#include "engine_test_helpers.h"


#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/tool_executor.h>

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>


CATCH_REGISTER_LISTENER(ModelTestListener)

SCENARIO("v2.14.7: the todo list reaches the model as an anchor across turns",
         "[model][engine][directives][todo][2.14.7]")
{
    namespace fs = std::filesystem;
    GIVEN("a lead with entropic.todo and entropic.complete") {
        REQUIRE(g_ctx.initialized);
        const std::string log_name = "v2147_todo_anchor";
        start_test_log(log_name);

        auto project = fs::temp_directory_path() /
                       ("entropic_v2147_todo_" + std::to_string(::getpid()));
        fs::remove_all(project);
        fs::create_directories(project);

        entropic::PermissionsConfig perms;
        perms.allow = {"*"};
        entropic::ServerManager servers(perms, project);
        entropic::MCPConfig mcp_cfg;
        servers.init_builtins(mcp_cfg, {"eng"},
                              (fs::path(MODEL_PATH) / "data").string());
        servers.initialize();
        std::string menu = tools_named(servers.list_tools(),
                                       {"entropic.todo", "entropic.complete"});
        REQUIRE(nlohmann::json::parse(menu).size() == 2);

        auto iface = make_real_interface();
        iface.get_tool_prompt = lead_tool_prompt;
        iface.tool_prompt_data = &menu;
        LoopConfig lc;
        lc.max_iterations = 10;
        lc.stream_output = false;
        lc.auto_approve_tools = true;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_project_dir(project);

        TierResolutionInterface tri;
        tri.resolve_tier = mock_resolve_tier;
        tri.tier_exists = mock_tier_exists;
        tri.get_tier_param = [](const std::string& tier, const std::string& param,
                                void* /*ud*/) -> std::string {
            return (tier == g_ctx.default_tier && param == "explicit_completion")
                ? "true" : "";
        };
        engine.set_tier_resolution(tri);

        const std::unordered_map<std::string, std::vector<std::string>>
            tier_allowed{{g_ctx.default_tier, {"entropic.todo",
                                               "entropic.complete"}}};
        entropic::ToolExecutor executor(
            servers, engine.loop_config(), engine.callbacks(),
            engine.build_directive_hooks());
        executor.set_tier_allowed_tools(&tier_allowed);
        ToolExecutionInterface tei;
        tei.process_tool_calls = [](LoopContext& ctx,
                                    const std::vector<ToolCall>& calls,
                                    void* ud) {
            return static_cast<entropic::ToolExecutor*>(ud)
                ->process_tool_calls(ctx, calls);
        };
        tei.user_data = &executor;
        engine.set_tool_executor(tei);

        WHEN("it plans with the todo tool, then updates the plan") {
            auto messages = make_messages(
                "You are a helpful engineer. Track your plan with the "
                "entropic.todo tool. Finish every answer by calling "
                "entropic.complete with your answer as the summary.",
                "Plan a bridge inspection: add two todo items, 'inspect the "
                "cables' and 'inspect the towers', each with status pending, "
                "then complete with a one-line summary of the plan.");
            auto after_turn1 = engine.run(std::move(messages));
            // "Updated anchor" is dir_anchor's own line, so it counts
            // deliveries. The prompt log prints a message's text only on
            // first sight, which made a "[TODO STATE]" count measure log
            // de-duplication instead (first v2.14.7 run).
            const int anchors_turn1 =
                count_log_lines(log_name, "Updated anchor: todo_state");
            Message follow;
            follow.role = "user";
            follow.content = "The cables are done: update item 0 to "
                             "completed with entropic.todo, then complete "
                             "with what is left to do.";
            after_turn1.push_back(follow);
            auto after_turn2 = engine.run(std::move(after_turn1));

            THEN("the todo anchor reached the model in both turns") {
                const int todo_calls =
                    count_log_lines(log_name, "[EXECUTE] entropic.todo");
                const int anchors =
                    count_log_lines(log_name, "Updated anchor: todo_state");
                INFO("todo calls=" << todo_calls << " anchor lines turn1="
                     << anchors_turn1 << " total=" << anchors << " last=["
                     << after_turn2.back().content << "]");
                REQUIRE(todo_calls >= 2);  // engagement: the tool was used
                CHECK(anchors_turn1 >= 1);
                CHECK(anchors > anchors_turn1);  // delivered in turn 2 too
                CHECK(test_log_contains(log_name, "[TODO STATE]"));
                CHECK_FALSE(test_log_contains(log_name, "unknown directive"));
                CHECK(engine.last_turn_failure().empty());
                end_test_log();
            }
        }
        fs::remove_all(project);
    }
}
