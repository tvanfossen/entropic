// SPDX-License-Identifier: Apache-2.0
/**
 * @file directive_wiring_test.cpp
 * @brief Every directive a tool emits reaches its engine handler (gh#253).
 *
 * The envelope carried only each directive's type, servers returned base
 * Directive values (a derived struct's fields would be sliced), and
 * build_directive rebuilt only stop_processing, delegate, complete and
 * pipeline. The other seven were dropped without a log line, so the todo
 * anchor, the presenter notification, entropic.prune_context and any
 * plugin's inject_context never took effect. These run the real path:
 * scripted model → ToolExecutor → server → envelope → build_directive →
 * engine handler.
 *
 * @version 2.14.7
 */

#include "engine_loop_rig.h"

#include <entropic/mcp/server_base.h>
#include <entropic/mcp/tool_base.h>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace entropic;

namespace {

/**
 * @brief Index of the first prompt the model saw that contains @p needle.
 * @param seen Prompts, in order.
 * @param needle Text to find.
 * @return Index, or -1.
 * @utility
 * @version 2.14.7
 */
int first_prompt_with(const std::vector<std::string>& seen,
                      const std::string& needle) {
    int found = -1;
    for (size_t i = 0; i < seen.size() && found < 0; ++i) {
        if (seen[i].find(needle) != std::string::npos) {
            found = static_cast<int>(i);
        }
    }
    return found;
}

/// @brief Presenter notifications received.
struct Notes {
    std::vector<std::string> keys;
};

/// @brief A plugin-style tool that asks the engine to inject a message.
class InjectTool : public ToolBase {
public:
    /**
     * @brief Construct with an inline definition.
     * @utility
     * @version 2.14.7
     */
    InjectTool() : ToolBase(definition()) {}

    /**
     * @brief Emit an inject_context directive.
     * @return Response with the directive.
     * @utility
     * @version 2.14.7
     */
    ServerResponse execute(const std::string& /*args_json*/) override {
        Directive d;
        d.type = ENTROPIC_DIRECTIVE_INJECT_CONTEXT;
        d.params_json = R"({"content":"[NOTE] the bridge closes at 6pm",)"
                        R"("role":"user"})";
        return {"noted", {d}};
    }

private:
    /**
     * @brief The tool's definition.
     * @return Definition.
     * @utility
     * @version 2.14.7
     */
    static ToolDefinition definition() {
        ToolDefinition def;
        def.name = "note";
        def.description = "Leave a note for the model.";
        def.input_schema = R"({"type":"object","properties":{}})";
        return def;
    }
};

/// @brief Server holding InjectTool.
class InjectServer : public MCPServerBase {
public:
    /**
     * @brief Register the tool.
     * @utility
     * @version 2.14.7
     */
    InjectServer() : MCPServerBase("plug") { register_tool(&tool_); }

private:
    InjectTool tool_;  ///< Registered by pointer; owned here
};

}  // namespace

SCENARIO("v2.14.7: the todo tool's anchor and notification reach the engine",
         "[mcp][directives][2.14.7][REQ-MCP-024]") {
    test::EngineLoopRig rig;
    rig.mock.tool_calls_queue = {
        R"([{"name":"entropic.todo","arguments":{"action":"add",)"
        R"("content":"measure the span","status":"pending"}}])"};
    rig.mock.response = "";
    Notes notes;
    rig.callbacks.on_presenter_notify = [](const char* key, const char*,
                                           void* ud) {
        static_cast<Notes*>(ud)->keys.emplace_back(key);
    };
    rig.callbacks.user_data = &notes;
    rig.wire();
    rig.run("Plan the bridge survey.");

    THEN("the next prompt carries the todo anchor") {
        INFO("prompts: " << rig.mock.seen_messages.size());
        CHECK(first_prompt_with(rig.mock.seen_messages, "[TODO STATE]") == 1);
        CHECK(first_prompt_with(rig.mock.seen_messages, "measure the span")
              == 1);
    }
    THEN("the presenter is notified") {
        CHECK(notes.keys == std::vector<std::string>{"todo_update"});
    }
}

SCENARIO("v2.14.7: a plugin's inject_context message reaches the model",
         "[mcp][directives][2.14.7][REQ-MCP-024]") {
    test::EngineLoopRig rig;
    rig.mgr.register_server(std::make_unique<InjectServer>());
    rig.mock.tool_calls_queue = {R"([{"name":"plug.note","arguments":{}}])"};
    rig.mock.response = "";
    rig.wire();
    rig.run("When does the bridge close?");
    THEN("the injected note is in the next prompt, after the tool result") {
        const auto& seen = rig.mock.seen_messages;
        REQUIRE(seen.size() >= 2);
        INFO("second prompt: " << seen[1]);
        auto note = seen[1].find("the bridge closes at 6pm");
        auto result = seen[1].find("noted");
        CHECK(note != std::string::npos);
        CHECK(result < note);
    }
}

SCENARIO("v2.14.7: entropic.prune_context prunes old tool results",
         "[mcp][directives][2.14.7][REQ-MCP-024]") {
    test::EngineLoopRig rig;
    const std::string todo =
        R"([{"name":"entropic.todo","arguments":{"action":"add",)"
        R"("content":"step","status":"pending"}}])";
    rig.mock.tool_calls_queue = {
        todo, todo, todo,
        R"([{"name":"entropic.prune_context","arguments":{"keep_recent":1}}])"};
    rig.mock.response = "";
    rig.lc.max_iterations = 8;
    rig.wire();
    rig.run("Plan three steps, then tidy up.");
    THEN("the prompt after the prune shows the older results as stubs") {
        const auto& seen = rig.mock.seen_messages;
        REQUIRE(seen.size() >= 5);
        INFO("after prune: " << seen[4]);
        CHECK(seen[3].find("[Previous: entropic.todo result") ==
              std::string::npos);
        CHECK(seen[4].find("[Previous: entropic.todo result") !=
              std::string::npos);
    }
}

// v2.14.7: context_anchors_ was one map for the whole handle, re-injected at
// every run's start. That was harmless while build_directive dropped
// context_anchor; #253 delivers it, so one session's [TODO STATE] reached
// every other session's turn on the same handle (gh#177 audit note).
SCENARIO("v2.14.7: a session's context anchor does not reach another session",
         "[mcp][directives][anchors][2.14.7][REQ-COMPACT-002]") {
    test::EngineLoopRig rig;
    rig.mock.tool_calls_queue = {
        R"([{"name":"entropic.todo","arguments":{"action":"add",)"
        R"("content":"session-a secret item","status":"pending"}}])",
        "[]", "[]"};
    rig.mock.response = "done";
    rig.wire();
    rig.engine().set_active_session("a");
    rig.run("plan in session a");
    REQUIRE(first_prompt_with(rig.mock.seen_messages, "session-a secret item")
            >= 0);  // engagement: a's anchor was delivered in a
    const size_t before_b = rig.mock.seen_messages.size();
    rig.engine().set_active_session("b");
    rig.run("hello from session b");
    REQUIRE(rig.mock.seen_messages.size() > before_b);
    for (size_t i = before_b; rig.mock.seen_messages.size() > i; ++i) {
        INFO("prompt " << i);
        CHECK(rig.mock.seen_messages[i].find("session-a secret item")
              == std::string::npos);
    }
}
