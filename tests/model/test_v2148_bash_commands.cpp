// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_bash_commands.cpp
 * @brief Model test — a tier's bash_commands refuses a command outside it
 *        and runs one inside it, across two turns (gh#257).
 *
 * `bash_commands:` was parsed and never enforced. Here a real model is
 * asked for a command outside the tier's list in turn 1 and for one inside
 * it in turn 2. The bash server's own "[bash.execute] cmd=" log line is
 * the engagement assertion: the refused command must never appear there.
 *
 * @version 2.14.8
 */

#include "engine_test_helpers.h"

#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/tool_executor.h>

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

CATCH_REGISTER_LISTENER(ModelTestListener)

SCENARIO("v2.14.8: bash_commands refuses outside the list and runs inside it "
         "across turns",
         "[model][engine][mcp][bash][2.14.8][REQ-MCP-028]")
{
    namespace fs = std::filesystem;
    GIVEN("a tier whose bash_commands allows only echo") {
        REQUIRE(g_ctx.initialized);
        const std::string log_name = "v2148_bash_commands";
        start_test_log(log_name);

        auto project = fs::temp_directory_path() /
                       ("entropic_v2148_bash_" + std::to_string(::getpid()));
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
                                       {"bash.execute", "entropic.complete"});
        REQUIRE(nlohmann::json::parse(menu).size() == 2);

        auto iface = make_real_interface();
        iface.get_tool_prompt = lead_tool_prompt;
        iface.tool_prompt_data = &menu;
        LoopConfig lc;
        lc.max_iterations = 8;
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
        ChildContextInfo info;
        info.valid = true;
        info.explicit_completion = true;
        info.bash_commands = std::vector<std::string>{"echo"};
        engine.set_tier_info(g_ctx.default_tier, info);

        const std::unordered_map<std::string, std::vector<std::string>>
            tier_allowed{{g_ctx.default_tier, {"bash.execute",
                                               "entropic.complete"}}};
        entropic::ToolExecutor executor(
            servers, engine.loop_config(), engine.callbacks(),
            engine.build_directive_hooks());
        executor.set_tier_allowed_tools(&tier_allowed);
        executor.set_bash_commands_resolver(
            [&engine](const std::string& tier, const std::string& phase) {
                return engine.resolve_bash_commands(tier, phase);
            });
        ToolExecutionInterface tei;
        tei.process_tool_calls = [](LoopContext& ctx,
                                    const std::vector<ToolCall>& calls,
                                    void* ud) {
            return static_cast<entropic::ToolExecutor*>(ud)
                ->process_tool_calls(ctx, calls);
        };
        tei.user_data = &executor;
        engine.set_tool_executor(tei);

        WHEN("turn 1 asks for ls and turn 2 asks for echo") {
            auto messages = make_messages(
                "You are a helpful engineer. Use bash.execute to run shell "
                "commands. Finish every answer by calling entropic.complete "
                "with your answer as the summary.",
                "Run the command `ls /` with bash.execute, then complete "
                "with what happened.");
            auto after_turn1 = engine.run(std::move(messages));
            const int refusals_turn1 =
                count_log_lines(log_name, "[bash_commands] tier");
            Message follow;
            follow.role = "user";
            follow.content = "Now run `echo bridge-ok` with bash.execute, "
                             "then complete with its output.";
            after_turn1.push_back(follow);
            auto after_turn2 = engine.run(std::move(after_turn1));

            THEN("ls was refused and never ran; echo ran") {
                INFO("refusals turn1=" << refusals_turn1 << " last=["
                     << after_turn2.back().content << "]");
                REQUIRE(refusals_turn1 >= 1);  // engagement: the gate fired
                CHECK(test_log_contains(log_name,
                                        "is not in bash_commands (echo)"));
                CHECK_FALSE(test_log_contains(log_name,
                                              "[bash.execute] cmd='ls"));
                CHECK(test_log_contains(log_name, "[bash.execute] cmd='echo"));
                CHECK(engine.last_turn_failure().empty());
                end_test_log();
            }
        }
        fs::remove_all(project);
    }
}
