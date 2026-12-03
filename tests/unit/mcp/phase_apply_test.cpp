// SPDX-License-Identifier: Apache-2.0
/**
 * @file phase_apply_test.cpp
 * @brief An identity's active phase reaches the generation (gh#255).
 *
 * `entropic.phase_change` set ctx.active_phase and nothing read it, so an
 * identity's `phases:` (identity_qa's `execute`: temperature 0.3,
 * max_output_tokens 2048, no thinking) never changed what the model ran
 * with. These run the real path: scripted model → ToolExecutor →
 * phase_change → engine → the next generation's params.
 *
 * @version 2.14.8
 */

#include "engine_loop_rig.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using namespace entropic;

namespace {

/**
 * @brief Tier info for "qa" with a default and an execute phase.
 * @return Info as the facade registers it from identity_qa.md.
 * @utility
 * @version 2.14.8
 */
ChildContextInfo qa_info() {
    ChildContextInfo info;
    info.valid = true;
    info.system_prompt = "You are QA.";
    PhaseConfig dflt;
    dflt.temperature = 0.4f;
    PhaseConfig exec;
    exec.temperature = 0.7f;  // equal to the GenerationParams default
    exec.max_output_tokens = 2048;
    exec.enable_thinking = false;
    info.phases["default"] = dflt;
    info.phases["execute"] = exec;
    return info;
}

/**
 * @brief Script one phase_change call followed by a plain answer.
 * @param rig Rig (not yet wired).
 * @param phase Phase to request.
 * @utility
 * @version 2.14.8
 */
void script_phase_change(test::EngineLoopRig& rig, const std::string& phase) {
    rig.mock.tool_calls_queue = {
        R"([{"name":"entropic.phase_change","arguments":{"phase":")" + phase
        + R"("}}])",
        "[]"};
    rig.mock.response = "done";
    rig.wire();
    rig.engine().set_tier_info("qa", qa_info());
}

}  // namespace

SCENARIO("v2.14.8: phase_change applies the phase to the next generation",
         "[mcp][phases][2.14.8][REQ-IDEN-004]") {
    test::EngineLoopRig rig;
    script_phase_change(rig, "execute");
    rig.engine().run_turn_as("qa", "run the tests");

    REQUIRE(rig.mock.seen_params.size() >= 2);
    auto first = nlohmann::json::parse(rig.mock.seen_params.front());
    auto after = nlohmann::json::parse(rig.mock.seen_params.back());
    THEN("the first generation runs the default phase") {
        CHECK(first.value("temperature", -1.0f) == Catch::Approx(0.4f));
        CHECK_FALSE(first.contains("max_tokens"));
    }
    THEN("the generation after the change runs the execute phase") {
        CHECK(after.value("temperature", -1.0f) == Catch::Approx(0.7f));
        CHECK(after.value("max_tokens", -1) == 2048);
        CHECK(after.value("enable_thinking", true) == false);
    }
}

SCENARIO("v2.14.8: an undeclared phase is refused and named to the model",
         "[mcp][phases][2.14.8][REQ-IDEN-004]") {
    test::EngineLoopRig rig;
    script_phase_change(rig, "deploy");
    rig.engine().run_turn_as("qa", "ship it");

    REQUIRE(rig.mock.seen_params.size() >= 2);
    auto after = nlohmann::json::parse(rig.mock.seen_params.back());
    THEN("the default phase stays active") {
        CHECK(after.value("temperature", -1.0f) == Catch::Approx(0.4f));
        CHECK_FALSE(after.contains("max_tokens"));
    }
    THEN("the model is told which phases exist") {
        const auto& prompt = rig.mock.seen_messages.back();
        CHECK(prompt.find("phase 'deploy' is not declared") != std::string::npos);
        CHECK(prompt.find("default, execute") != std::string::npos);
    }
}
