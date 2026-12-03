// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2147_complete_rejection.cpp
 * @brief Model test — a host's completion review rejects, the model revises
 *        with the feedback, and the retry concludes (gh#251, gh#252).
 *
 * sassafras-class on 2.14.6: an ON_COMPLETE hook rejected entropic.complete
 * with ~480 chars of feedback. The model never saw it (the registry freed a
 * cancelling handler's text; the rejected call was relabelled "accepted"),
 * and every identical retry was answered from the duplicate cache without
 * asking the hook again. Here a real model, with the registry wired as the
 * facade wires it, must see the feedback, call entropic.complete again, and
 * have that retry put to the hook and accepted. Two turns in one persistent
 * conversation.
 *
 * @version 2.14.7
 */

#include "engine_test_helpers.h"

#include <entropic/core/hook_registry.h>

#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/tool_executor.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

/// @brief The host's review: reject each turn's first completion.
struct Review {
    int calls = 0;            ///< Completions put to the hook
    int rejected = 0;         ///< Rejections issued
    bool reject_next = true;  ///< Reset per turn
};

/**
 * @brief ON_COMPLETE: reject the first completion of a turn with feedback.
 * @param out Feedback (malloc'd; the registry owns it).
 * @param ud Review state.
 * @return 1 to reject, 0 to accept.
 * @callback
 * @version 2.14.7
 */
int review_cb(entropic_hook_point_t, const char*, char** out, void* ud) {
    auto* r = static_cast<Review*>(ud);
    ++r->calls;
    if (!r->reject_next) { return 0; }
    r->reject_next = false;
    ++r->rejected;
    static const char kWhy[] =
        "Rejected: the summary must end with the word REVIEWED in capitals. "
        "Call entropic.complete again with the same answer plus REVIEWED.";
    *out = static_cast<char*>(std::malloc(sizeof kWhy));
    std::memcpy(*out, kWhy, sizeof kWhy);
    return 1;
}

/**
 * @brief HookInterface over a HookRegistry, as the facade builds it.
 * @param reg Registry.
 * @return Interface.
 * @utility
 * @version 2.14.7
 */
HookInterface registry_hooks(entropic::HookRegistry& reg) {
    HookInterface hi;
    hi.registry = &reg;
    hi.fire_pre = [](void* r, entropic_hook_point_t pt, const char* json,
                     char** out) -> int {
        return static_cast<entropic::HookRegistry*>(r)->fire_pre(pt, json,
                                                                 out);
    };
    hi.fire_post = [](void* r, entropic_hook_point_t pt, const char* json,
                      char** out) {
        static_cast<entropic::HookRegistry*>(r)->fire_post(pt, json, out);
    };
    hi.fire_info = [](void* r, entropic_hook_point_t pt, const char* json) {
        static_cast<entropic::HookRegistry*>(r)->fire_info(pt, json);
    };
    return hi;
}

} // namespace

CATCH_REGISTER_LISTENER(ModelTestListener)

SCENARIO("v2.14.7: a rejected completion is revised with the host's feedback "
         "and the retry concludes",
         "[model][engine][hooks][explicit_completion][2.14.7]")
{
    namespace fs = std::filesystem;
    GIVEN("a lead with explicit_completion whose host rejects each turn's "
          "first entropic.complete") {
        REQUIRE(g_ctx.initialized);
        const std::string log_name = "v2147_complete_rejection";
        start_test_log(log_name);

        auto project = fs::temp_directory_path() /
                       ("entropic_v2147_review_" + std::to_string(::getpid()));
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
        REQUIRE(nlohmann::json::parse(menu).size() == 1);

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

        entropic::HookRegistry reg;
        Review review;
        reg.register_hook(ENTROPIC_HOOK_ON_COMPLETE, review_cb, &review, 0);
        auto hooks = registry_hooks(reg);
        engine.set_hooks(hooks);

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
        executor.set_hooks(hooks);
        ToolExecutionInterface tei;
        tei.process_tool_calls = [](LoopContext& ctx,
                                    const std::vector<ToolCall>& calls,
                                    void* ud) {
            return static_cast<entropic::ToolExecutor*>(ud)
                ->process_tool_calls(ctx, calls);
        };
        tei.user_data = &executor;
        engine.set_tool_executor(tei);

        WHEN("it answers two questions in one conversation") {
            auto messages = make_messages(
                "You are a helpful engineer. Finish every answer by calling "
                "entropic.complete with your answer as the summary.",
                "In one sentence: what does the main cable of a suspension "
                "bridge carry?");
            auto after_turn1 = engine.run(std::move(messages));
            const std::string why1 = engine.last_turn_failure();
            review.reject_next = true;
            Message follow;
            follow.role = "user";
            follow.content = "In one sentence: what do the towers carry?";
            after_turn1.push_back(follow);
            auto after_turn2 = engine.run(std::move(after_turn1));
            const std::string why2 = engine.last_turn_failure();

            THEN("each turn's rejection reached the model and its retry "
                 "was put to the hook and accepted") {
                INFO("hook calls=" << review.calls << " rejected="
                     << review.rejected << " turn1=[" << why1 << "] turn2=["
                     << why2 << "] last=[" << after_turn2.back().content
                     << "]");
                CHECK(review.rejected == 2);
                CHECK(review.calls >= 4);  // >=2 per turn: reject + accept
                CHECK(test_log_contains(log_name, "[CITATION VALIDATION]"));
                // v2.14.7 gate (user decision 2026-11-29): gh#252's contract
                // is that a REJECTED completion is never relabelled accepted.
                // An ACCEPTED one legitimately reads "complete directive
                // accepted", and the log-wide check failed whenever turn 1's
                // accepted result was printed in turn 2's prompt. So count
                // the transcript's results: every rejection says rejected,
                // and "accepted" never outnumbers the hook's accepts.
                int said_rejected = 0;
                int said_accepted = 0;
                for (const auto& m : after_turn2) {
                    if (m.content.find("was rejected by the host's review")
                        != std::string::npos) { ++said_rejected; }
                    if (m.content == "(engine: complete directive accepted)") {
                        ++said_accepted;
                    }
                }
                INFO("results: rejected=" << said_rejected << " accepted="
                     << said_accepted);
                CHECK(said_rejected == review.rejected);
                CHECK(said_accepted <= review.calls - review.rejected);
                CHECK_FALSE(test_log_contains(log_name,
                                              "kind=rejected_duplicate"));
                CHECK(why1.empty());
                CHECK(why2.empty());
                CHECK(after_turn2.back().content.find("REVIEWED")
                      != std::string::npos);
                end_test_log();
            }
        }
        fs::remove_all(project);
    }
}
