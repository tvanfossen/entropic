// SPDX-License-Identifier: Apache-2.0
/**
 * @file complete_rejection_loop_test.cpp
 * @brief An ON_COMPLETE hook's rejection reaches the model (v2.14.7).
 *
 * Wired the way the facade wires it: AgentEngine, a real ToolExecutor over
 * a ServerManager holding the built-in EntropicServer, the engine's
 * directive hooks, and a HookRegistry behind HookInterface. The engine's
 * older ON_COMPLETE tests fire a hand-built HookInterface and skip the
 * registry, which is how both defects below shipped:
 *
 * 1. HookRegistry::fire_pre freed a cancelling handler's text, so the
 *    "[CITATION VALIDATION]" feedback hooks.h promises never existed.
 * 2. The rejected call's own result was relabelled
 *    "(engine: complete directive accepted)", so the model was told the
 *    completion it must revise had succeeded.
 *
 * Reported by sassafras-class on 2.14.6 (bramble-quiz).
 *
 * @version 2.14.7
 */

#include "engine_loop_rig.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <cstring>
#include <string>

using namespace entropic;

namespace {

/// @brief A host's completion review: rejects the first attempt only.
struct Review {
    int calls = 0;
    std::string feedback = "Use the student record: Mia, kindergarten.";
};

/**
 * @brief ON_COMPLETE handler: reject once with feedback, then accept.
 * @param out Feedback text on rejection (malloc'd; the registry owns it).
 * @param ud Review state.
 * @return 1 on the first call (reject), 0 after.
 * @callback
 * @version 2.14.7
 */
int review_cb(entropic_hook_point_t, const char*, char** out, void* ud) {
    auto* r = static_cast<Review*>(ud);
    if (r->calls++ > 0) { return 0; }
    *out = static_cast<char*>(std::malloc(r->feedback.size() + 1));
    std::memcpy(*out, r->feedback.c_str(), r->feedback.size() + 1);
    return 1;
}

}  // namespace

SCENARIO("v2.14.7: an ON_COMPLETE rejection reaches the model as feedback "
         "and the retry concludes the turn",
         "[mcp][hooks][complete][2.14.7][REQ-HOOK-002]") {
    GIVEN("a host whose completion review rejects the first complete") {
        test::EngineLoopRig rig;
        auto& mock = rig.mock;
        mock.response = "";
        const std::string call =
            R"([{"name":"entropic.complete","arguments":)"
            R"({"summary":"quiz written"}}])";
        mock.tool_calls_queue = {call, call};  // identical retry
        Review review;
        rig.reg.register_hook(ENTROPIC_HOOK_ON_COMPLETE, review_cb, &review,
                              0);
        rig.wire();

        WHEN("the model completes, is rejected, and completes again") {
            rig.run("Write a quiz for Mia.");

            THEN("the review ran for both attempts") {
                CHECK(review.calls == 2);
            }
            THEN("the second prompt carries the review's feedback and does "
                 "not claim the first completion was accepted") {
                REQUIRE(mock.seen_messages.size() >= 2);
                const auto& second = mock.seen_messages[1];
                INFO("second prompt: " << second);
                CHECK(second.find("Use the student record: Mia")
                      != std::string::npos);
                CHECK(second.find("complete directive accepted")
                      == std::string::npos);
            }
            THEN("the turn ends after the accepted retry") {
                CHECK(mock.generate_call_count == 2);
            }
        }
    }
}
