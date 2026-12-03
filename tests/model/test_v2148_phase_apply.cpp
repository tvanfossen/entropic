// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_phase_apply.cpp
 * @brief Model test — a phase switched mid-run reaches the backend for the
 *        rest of that run, and the next run starts in default (gh#255).
 *
 * entropic.phase_change set ctx.active_phase and nothing read it, so an
 * identity's `phases:` never changed a generation. Here a real model
 * switches to an `execute` phase whose max_output_tokens (777) is unlike
 * any other budget in the suite. The backend's own "max_tokens=777" log
 * line is the engagement assertion: it can only appear when the phase
 * reached the sampler through parse_params and the tier precedence.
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

namespace {

/// @brief The phase budget; distinctive so the backend log line is unambiguous.
constexpr int kExecuteBudget = 777;

/**
 * @brief Tier info with a default and an execute phase.
 * @return Info for the default tier.
 * @utility
 * @version 2.14.8
 */
ChildContextInfo phased_info() {
    ChildContextInfo info;
    info.valid = true;
    info.explicit_completion = true;
    PhaseConfig dflt;
    dflt.temperature = 0.3f;
    PhaseConfig exec;
    exec.max_output_tokens = kExecuteBudget;
    exec.enable_thinking = false;
    info.phases["default"] = dflt;
    info.phases["execute"] = exec;
    return info;
}

}  // namespace

SCENARIO("v2.14.8: a phase switched mid-run reaches the backend for the "
         "rest of the run",
         "[model][engine][directives][phases][2.14.8][REQ-IDEN-004]")
{
    namespace fs = std::filesystem;
    GIVEN("a tier with an execute phase and the phase_change tool") {
        REQUIRE(g_ctx.initialized);
        const std::string log_name = "v2148_phase_apply";
        start_test_log(log_name);

        auto project = fs::temp_directory_path() /
                       ("entropic_v2148_phase_" + std::to_string(::getpid()));
        fs::remove_all(project);
        fs::create_directories(project);

        entropic::PermissionsConfig perms;
        perms.allow = {"*"};
        entropic::ServerManager servers(perms, project);
        entropic::MCPConfig mcp_cfg;
        servers.init_builtins(mcp_cfg, {"eng"},
                              (fs::path(MODEL_PATH) / "data").string());
        servers.initialize();
        std::string menu = tools_named(
            servers.list_tools(),
            {"entropic.phase_change", "entropic.complete"});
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
        engine.set_tier_info(g_ctx.default_tier, phased_info());

        const std::unordered_map<std::string, std::vector<std::string>>
            tier_allowed{{g_ctx.default_tier, {"entropic.phase_change",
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

        WHEN("it switches to execute in one run, then answers in the next") {
            const std::string budget_line =
                "max_tokens=" + std::to_string(kExecuteBudget);
            const int budget_before = count_log_lines(log_name, budget_line);
            auto messages = make_messages(
                "You are a helpful engineer. Finish every answer by calling "
                "entropic.complete with your answer as the summary.",
                "First call entropic.phase_change with phase \"execute\". "
                "Then name three types of bridge in one line and call "
                "entropic.complete with that line as the summary.");
            auto after_turn1 = engine.run(std::move(messages));
            const int budget_turn1 = count_log_lines(log_name, budget_line);
            const int switches =
                count_log_lines(log_name, "phase_change: tier");

            Message follow;
            follow.role = "user";
            follow.content = "Now name two famous bridges in one line, then "
                             "complete with that line as the summary.";
            after_turn1.push_back(follow);
            auto after_turn2 = engine.run(std::move(after_turn1));
            const int budget_turn2 = count_log_lines(log_name, budget_line);

            THEN("run 1 generates with the phase budget after the switch, "
                 "and run 2 starts in default") {
                INFO("switches=" << switches << " budget lines before="
                     << budget_before << " turn1=" << budget_turn1
                     << " turn2=" << budget_turn2 << " last=["
                     << after_turn2.back().content << "]");
                REQUIRE(switches >= 1);  // engagement: the switch happened
                CHECK(test_log_contains(
                    log_name, "phase 'execute' applied: max_tokens=777 "
                              "enable_thinking=false"));
                CHECK(budget_turn1 > budget_before);  // reached the backend
                CHECK(budget_turn2 == budget_turn1);  // run 2: default phase
                CHECK(test_log_contains(
                    log_name, "phase 'default' applied: temperature="));
                CHECK_FALSE(test_log_contains(log_name,
                                              "phase_change refused"));
                CHECK(engine.last_turn_failure().empty());
                end_test_log();
            }
        }
        fs::remove_all(project);
    }
}
