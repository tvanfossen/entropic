// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2147_length_loop.cpp
 * @brief Model test — an agent-loop turn that hits max_tokens (gh#245).
 *
 * Parked in v2.14.6, when it showed the engine never saw "length": the
 * backend logged `finish=length` 8 times, the engine `finish=stop` 8 times,
 * and both turns burnt the nudge ladder on forced `entropic.complete` calls
 * cut at the same 64 tokens. gh#245 carries the finish reason across
 * InferenceInterface, and decision (c) fails a cut turn as
 * `output_budget_exhausted`.
 *
 * The lead's output budget is 128 tokens, under the production lead
 * contract (`explicit_completion`, offered `entropic.complete`). Turn 1
 * asks for far more than fits and must fail typed after ONE generation.
 * Turn 2, in the same conversation, asks for one word and must conclude
 * through a real `entropic.complete`.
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

namespace {

/// Output budget small enough that the request below cannot fit one turn.
// v2.14.7 gate (user decision 2026-11-27): 128, not 64. At 64, E4B
// sometimes ignored "in one word" on turn 2 and wrote ~80 tokens of prose,
// so the recovery turn overran too (the engine failed it correctly). Turn 1's
// six-paragraph request still overruns 128, so the typed failure is still
// exercised, and turn 2's short answer fits.
constexpr int kOutputBudget = 128;

/**
 * @brief The shared model with a small output budget on the lead tier.
 * @version 2.14.7
 */
class LengthBudgetListener : public ModelTestListener {
public:
    using ModelTestListener::ModelTestListener;

protected:
    /**
     * @brief Cap the default tier's output tokens.
     * @param ctx Harness context.
     * @utility
     * @version 2.14.7
     */
    void adjust_config(ModelTestContext& ctx) override {
        auto& tier = ctx.config.models.tiers[ctx.config.models.default_tier];
        tier.max_output_tokens = kOutputBudget;
        // Turn 2 asks for one word and must fit. With thinking on, the model
        // spends all its tokens in an unclosed <|channel>thought block even
        // for that (first v2.14.7 run: both turns cut), so no reply could
        // ever fit and the premise of turn 2 would be false. Turn 1 still
        // overflows on its answer alone.
        tier.enable_thinking = false;
        spdlog::info("length_loop: tier '{}' max_output_tokens -> {}",
                     ctx.config.models.default_tier, kOutputBudget);
    }
};

} // namespace

CATCH_REGISTER_LISTENER(LengthBudgetListener)

SCENARIO("v2.14.7: a loop turn cut at max_tokens fails typed, and the next "
         "turn still concludes",
         "[model][engine][length][explicit_completion][2.14.7]")
{
    namespace fs = std::filesystem;
    GIVEN("a lead with explicit_completion, entropic.complete, and a 128-token "
          "output budget") {
        REQUIRE(g_ctx.initialized);
        const std::string log_name = "v2147_length_loop";
        start_test_log(log_name);

        auto project = fs::temp_directory_path() /
                       ("entropic_v2147_length_" + std::to_string(::getpid()));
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
                                       {"entropic.complete"});
        REQUIRE(nlohmann::json::parse(menu).size() == 1);  // fixture self-check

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

        CallbackState state;
        EngineCallbacks cbs{};
        wire_callbacks(cbs, state);
        engine.set_callbacks(cbs);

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
            tier_allowed{{g_ctx.default_tier, {"entropic.complete"}}};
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

        WHEN("it is asked for far more than 128 tokens, then asked a follow-up") {
            auto messages = make_messages(
                "You are a helpful engineer. Finish every answer by calling "
                "entropic.complete with your answer as the summary.",
                "Explain in detail, in at least six paragraphs, how a "
                "suspension bridge carries its load from the deck to the "
                "ground.");
            auto after_turn1 = engine.run(std::move(messages));
            const std::string why1 = engine.last_turn_failure();
            const int gens_turn1 = count_log_lines(log_name,
                                                   "Generate complete (");
            const int completes_turn1 =
                count_log_lines(log_name, "[EXECUTE] entropic.complete");

            Message follow;
            follow.role = "user";
            follow.content = "Name the main cable's usual material in one "
                             "word.";
            after_turn1.push_back(follow);
            auto after_turn2 = engine.run(std::move(after_turn1));
            const std::string why2 = engine.last_turn_failure();

            THEN("turn 1 failed as output_budget_exhausted after one "
                 "generation, and turn 2 concluded") {
                const int completes =
                    count_log_lines(log_name, "[EXECUTE] entropic.complete");
                INFO("turn1 failure=[" << why1 << "] gens turn1=" << gens_turn1
                     << " turn2 failure=[" << why2 << "] completes turn1="
                     << completes_turn1 << " total=" << completes
                     << " last message=[" << after_turn2.back().content << "]");
                // Engagement: the budget binds, and the engine SEES length.
                REQUIRE(test_log_contains(log_name,
                                          "max_output_tokens applied: 128"));
                REQUIRE(test_log_contains(log_name, "finish=length"));
                CHECK(test_log_contains(log_name,
                                        "hit max_output_tokens before it "
                                        "finished"));
                CHECK(why1.find("output_budget_exhausted") != std::string::npos);
                CHECK(gens_turn1 == 1);  // no nudge ladder on a cut reply
                CHECK_FALSE(test_log_contains(log_name,
                                              "[DECISION] length, continuing"));
                // Turn 2 fits, and ends through a real completion.
                CHECK(why2.empty());
                CHECK(completes >= completes_turn1 + 1);
                CHECK_FALSE(after_turn2.back().content.empty());
                end_test_log();
            }
        }
        fs::remove_all(project);
    }
}
