// SPDX-License-Identifier: Apache-2.0
/**
 * @file response_generator_test.cpp
 * @brief BDD tests for ResponseGenerator.
 * @version 2.0.6-rc16
 */

#include <catch2/catch_test_macros.hpp>
#include <entropic/core/response_generator.h>
#include <entropic/core/engine_types.h>
#include <entropic/types/error.h>  // ENTROPIC_ERROR_CANCELLED (gh#20)

#include <atomic>
#include <cstring>
#include <string>

using namespace entropic;

// ── Mock inference helpers ───────────────────────────────

/**
 * @brief Null-op generate returning canned content.
 * @version 1.10.0
 * @internal
 */
static int mock_generate(
    const char* /*msgs*/, const char* /*params*/,
    char** result_json, void* /*data*/)
{
    *result_json = strdup("Hello from mock");
    return 0;
}

/**
 * @brief Mock free for strdup'd results.
 * @version 1.10.0
 * @internal
 */
static void mock_free(void* ptr)
{
    free(ptr);
}

/**
 * @brief Mock route that returns "eng" tier.
 * @version 1.10.0
 * @internal
 */
static int mock_route(
    const char* /*msgs*/, char** result, void* /*data*/)
{
    *result = strdup("eng");
    return 0;
}

/**
 * @brief Mock is_response_complete that returns true for non-empty content.
 * @version 1.10.0
 * @internal
 */
static int mock_is_complete(
    const char* content, const char* /*tool_calls*/, void* /*data*/)
{
    return (content != nullptr && content[0] != '\0') ? 1 : 0;
}

/**
 * @brief Build an InferenceInterface with mock functions.
 * @return Populated interface struct.
 * @version 1.10.0
 * @internal
 */
static InferenceInterface make_mock_inference()
{
    InferenceInterface iface{};
    iface.generate = mock_generate;
    iface.free_fn = mock_free;
    iface.route = mock_route;
    iface.is_response_complete = mock_is_complete;
    return iface;
}

/**
 * @brief Build a minimal LoopConfig.
 * @return Default loop config.
 * @version 1.10.0
 * @internal
 */
static LoopConfig make_loop_config()
{
    LoopConfig cfg{};
    cfg.max_iterations = 15;
    cfg.max_consecutive_errors = 3;
    cfg.stream_output = false;
    return cfg;
}

// ── Tests ────────────────────────────────────────────────

SCENARIO("ResponseGenerator batch generation", "[core][response_generator]") {
    GIVEN("a ResponseGenerator with mock inference") {
        auto iface = make_mock_inference();
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        Message msg;
        msg.role = "user";
        msg.content = "Hello";
        ctx.messages.push_back(std::move(msg));

        WHEN("generate_response is called") {
            auto result = gen.generate_response(ctx);
            THEN("it returns content from the mock") {
                REQUIRE(result.content == "Hello from mock");
                REQUIRE(result.finish_reason == "stop");
            }
        }
    }
}

SCENARIO("ResponseGenerator locks tier via routing",
         "[core][response_generator]") {
    GIVEN("a context with no locked tier") {
        auto iface = make_mock_inference();
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        Message msg;
        msg.role = "user";
        msg.content = "test";
        ctx.messages.push_back(std::move(msg));

        WHEN("generate_response is called") {
            gen.generate_response(ctx);
            THEN("tier is locked to router result") {
                REQUIRE(ctx.locked_tier == "eng");
            }
        }
    }

    GIVEN("a context with a pre-locked tier") {
        auto iface = make_mock_inference();
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "arch";
        Message msg;
        msg.role = "user";
        msg.content = "test";
        ctx.messages.push_back(std::move(msg));

        WHEN("generate_response is called") {
            gen.generate_response(ctx);
            THEN("tier remains unchanged") {
                REQUIRE(ctx.locked_tier == "arch");
            }
        }
    }
}

SCENARIO("ResponseGenerator defaults tier when no router",
         "[core][response_generator]") {
    GIVEN("an inference interface with no route function") {
        auto iface = make_mock_inference();
        iface.route = nullptr;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        Message msg;
        msg.role = "user";
        msg.content = "test";
        ctx.messages.push_back(std::move(msg));

        WHEN("generate_response is called") {
            gen.generate_response(ctx);
            THEN("tier defaults to 'default'") {
                REQUIRE(ctx.locked_tier == "default");
            }
        }
    }
}

SCENARIO("is_response_complete delegates to inference interface",
         "[core][response_generator]") {
    GIVEN("a ResponseGenerator with mock is_complete") {
        auto iface = make_mock_inference();
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        WHEN("called with non-empty content") {
            bool complete = gen.is_response_complete("Hello", "[]");
            THEN("it returns true") {
                REQUIRE(complete);
            }
        }

        WHEN("called with empty content") {
            bool complete = gen.is_response_complete("", "[]");
            THEN("it returns false") {
                REQUIRE_FALSE(complete);
            }
        }
    }

    GIVEN("a ResponseGenerator with no is_complete callback") {
        auto iface = make_mock_inference();
        iface.is_response_complete = nullptr;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        WHEN("called with non-empty content") {
            bool complete = gen.is_response_complete("Hello", "[]");
            THEN("it falls back to non-empty check") {
                REQUIRE(complete);
            }
        }
    }
}

SCENARIO("stream observer fires for batch generation path",
         "[core][response_generator][observer]") {
    GIVEN("a ResponseGenerator with a registered observer") {
        auto iface = make_mock_inference();
        auto loop_cfg = make_loop_config();  // stream_output=false
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        struct Sink {
            std::string buf;
            int calls = 0;
        } sink;
        gen.set_stream_observer(
            [](const char* t, size_t n, void* ud) {
                auto* s = static_cast<Sink*>(ud);
                s->buf.append(t, n);
                s->calls++;
            }, &sink);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "default";
        Message msg;
        msg.role = "user";
        msg.content = "ping";
        ctx.messages.push_back(std::move(msg));

        WHEN("generate_response runs the batch fallback") {
            auto result = gen.generate_response(ctx);
            THEN("observer receives the full content exactly once") {
                REQUIRE(result.content == "Hello from mock");
                REQUIRE(sink.buf == "Hello from mock");
                REQUIRE(sink.calls == 1);
            }
        }
    }
}

SCENARIO("stream observer getters reflect registration",
         "[core][response_generator][observer]") {
    GIVEN("a freshly constructed ResponseGenerator") {
        auto iface = make_mock_inference();
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        THEN("observer is unset by default") {
            REQUIRE(gen.stream_observer() == nullptr);
            REQUIRE(gen.stream_observer_data() == nullptr);
        }

        WHEN("an observer is registered and then cleared") {
            int sentinel = 0;
            auto cb = [](const char*, size_t, void*) {};
            gen.set_stream_observer(cb, &sentinel);
            REQUIRE(gen.stream_observer() == cb);
            REQUIRE(gen.stream_observer_data() == &sentinel);

            gen.set_stream_observer(nullptr, nullptr);
            THEN("getters report the cleared state") {
                REQUIRE(gen.stream_observer() == nullptr);
                REQUIRE(gen.stream_observer_data() == nullptr);
            }
        }
    }
}

SCENARIO("generate_batch returns error on null generate function",
         "[core][response_generator]") {
    GIVEN("an inference interface with no generate function") {
        auto iface = make_mock_inference();
        iface.generate = nullptr;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "default";
        Message msg;
        msg.role = "user";
        msg.content = "test";
        ctx.messages.push_back(std::move(msg));

        WHEN("generate_response is called") {
            auto result = gen.generate_response(ctx);
            THEN("finish_reason is error") {
                REQUIRE(result.finish_reason == "error");
            }
        }
    }
}

// ── P3-19: Partial-result preservation across mid-stream crash ────

namespace {

/**
 * @brief Shared control block for streaming mock behaviour.
 * @internal
 * @version 2.0.6-rc16
 */
struct StreamControl {
    std::string emit_content;
    int return_code = 0;
};

/**
 * @brief Mock streaming function that emits content then returns rc.
 * @version 2.0.6-rc16
 * @internal
 */
static int mock_generate_stream_impl(
    const char* /*msgs*/,
    const char* /*params*/,
    void (*on_token)(const char*, size_t, void*),
    void* cb_data,
    int* /*cancel*/,
    void* user_data)
{
    auto* ctrl = static_cast<StreamControl*>(user_data);
    if (on_token && !ctrl->emit_content.empty()) {
        on_token(ctrl->emit_content.c_str(),
                 ctrl->emit_content.size(), cb_data);
    }
    return ctrl->return_code;
}

} // namespace

SCENARIO("generate_streaming preserves partial content on non-zero rc",
         "[core][response_generator][P3-19][2.0.6-rc16][REQ-LOOP-006]")
{
    GIVEN("a ResponseGenerator backed by a streaming mock") {
        StreamControl ctrl;
        auto iface = make_mock_inference();
        iface.generate_stream = mock_generate_stream_impl;
        iface.backend_data = &ctrl;
        auto loop_cfg = make_loop_config();
        loop_cfg.stream_output = true;
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "default";
        Message msg;
        msg.role = "user";
        msg.content = "test";
        ctx.messages.push_back(std::move(msg));

        WHEN("backend emits partial tokens then returns non-zero") {
            ctrl.emit_content = "partial response";
            ctrl.return_code = 1;
            auto result = gen.generate_response(ctx);

            THEN("finish_reason is 'partial' and content is preserved") {
                REQUIRE(result.finish_reason == "partial");
                REQUIRE(result.content == "partial response");
            }
        }

        WHEN("backend returns non-zero with no tokens emitted") {
            ctrl.emit_content = "";
            ctrl.return_code = 1;
            auto result = gen.generate_response(ctx);

            THEN("finish_reason is 'error' and content is empty") {
                REQUIRE(result.finish_reason == "error");
                REQUIRE(result.content.empty());
            }
        }

        WHEN("backend returns 0 (success path)") {
            ctrl.emit_content = "full response";
            ctrl.return_code = 0;
            auto result = gen.generate_response(ctx);

            THEN("finish_reason is 'stop'") {
                REQUIRE(result.finish_reason == "stop");
                REQUIRE(result.content == "full response");
            }
        }
    }
}


// ── Demo ask #1 (v2.1.0): engine state reminder injection ──

/// @brief Module-static capture buffer for the iteration-reminder
/// SCENARIO; mock_generate_capturing writes the JSON-serialized
/// messages here so the test can grep for the reminder line.
static std::string g_captured_msgs;

/**
 * @brief Mock generate that records its msgs argument before returning.
 * @internal
 * @callback
 * @version 2.1.0
 */
static int mock_generate_capturing(
    const char* msgs, const char* /*params*/,
    char** result_json, void* /*data*/)
{
    g_captured_msgs = msgs != nullptr ? std::string(msgs) : std::string();
    *result_json = strdup("ok");
    return 0;
}

SCENARIO("ResponseGenerator injects iteration / budget reminder as user message",
         "[core][response_generator][2.1.4][issue-16][REQ-LOOP-007]")
{
    GIVEN("a ResponseGenerator and a LoopContext at iteration 48/50, 12 tool calls") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        loop_cfg.max_iterations = 50;
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "lead";
        // v2.14.6: within the final 3 iterations, where the counter shows.
        ctx.metrics.iterations = 48;
        ctx.metrics.tool_calls = 12;
        Message sys{"system", "you are a helpful agent"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "do the thing"};
        ctx.messages.push_back(std::move(user));

        g_captured_msgs.clear();

        WHEN("generate_response runs") {
            gen.generate_response(ctx);

            THEN("the captured messages contain the iteration reminder line") {
                CHECK(g_captured_msgs.find("[engine] iteration 48/50")
                      != std::string::npos);
                CHECK(g_captured_msgs.find("tool calls so far: 12")
                      != std::string::npos);
            }
            AND_THEN("the original system content is preserved") {
                CHECK(g_captured_msgs.find("you are a helpful agent")
                      != std::string::npos);
            }
            AND_THEN("ctx.messages itself is not mutated with the reminder") {
                // The reminder is per-turn; persistent ctx.messages must
                // not accumulate iteration tags across turns.
                CHECK(ctx.messages.front().content
                      == "you are a helpful agent");
            }
        }
    }
}

SCENARIO("v2.14.6: no engine note on an ordinary turn — only when it matters",
         "[core][response_generator][2.14.6][REQ-LOOP-007]")
{
    // The model answered the per-turn "[engine] iteration 2/15, tool calls
    // so far: 1." note as if it were the user's request ("I see you've
    // provided a status update") — test-v2141 on E4B. The counter now shows
    // only in the final 3 iterations; one-shot feedback still always shows.
    InferenceInterface iface{};
    iface.generate = mock_generate_capturing;
    iface.free_fn = mock_free;
    iface.is_response_complete = mock_is_complete;
    auto loop_cfg = make_loop_config();
    loop_cfg.max_iterations = 15;
    EngineCallbacks callbacks{};
    GenerationEvents events{};
    ResponseGenerator gen(iface, loop_cfg, callbacks, events);
    LoopContext ctx{};
    ctx.state = AgentState::EXECUTING;
    ctx.locked_tier = "lead";
    ctx.metrics.iterations = 2;
    ctx.messages.push_back(Message{"system", "sys"});
    ctx.messages.push_back(Message{"user", "do the thing"});

    WHEN("an early iteration has nothing one-shot to report") {
        g_captured_msgs.clear();
        gen.generate_response(ctx);
        THEN("no engine note is sent") {
            CHECK(g_captured_msgs.find("[engine]") == std::string::npos);
        }
    }
    WHEN("an early iteration carries validation feedback") {
        ctx.pending_validation_feedback = "cite the line";
        g_captured_msgs.clear();
        gen.generate_response(ctx);
        THEN("the feedback is sent, without the counter") {
            CHECK(g_captured_msgs.find("previous turn rejected: cite the line")
                  != std::string::npos);
            CHECK(g_captured_msgs.find("iteration 2/15") == std::string::npos);
        }
    }
}

SCENARIO("Engine state reminder honors per-identity max_iterations override",
         "[core][response_generator][2.1.0][demo-ask-1][REQ-IDEN-001]")
{
    GIVEN("a ResponseGenerator and a context with effective_max_iterations=200") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        loop_cfg.max_iterations = 15;  // global default
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "researcher";
        ctx.metrics.iterations = 198;  // v2.14.6: near the budget
        ctx.effective_max_iterations = 200;
        Message sys{"system", "researcher prompt"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "lookup X"};
        ctx.messages.push_back(std::move(user));

        g_captured_msgs.clear();

        WHEN("generate_response runs") {
            gen.generate_response(ctx);

            THEN("reminder uses the per-identity override, not the global default") {
                CHECK(g_captured_msgs.find("iteration 198/200")
                      != std::string::npos);
                CHECK(g_captured_msgs.find("/15") == std::string::npos);
            }
        }
    }
}

SCENARIO("Engine state reminder surfaces pending validation feedback",
         "[core][response_generator][2.1.0][demo-ask-2][REQ-LOOP-007]")
{
    GIVEN("a context with pending_validation_feedback set") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "researcher";
        ctx.metrics.iterations = 5;
        ctx.pending_validation_feedback =
            "every codebase claim must cite file:line";
        Message sys{"system", "researcher prompt"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "summarize"};
        ctx.messages.push_back(std::move(user));

        g_captured_msgs.clear();

        WHEN("generate_response runs") {
            gen.generate_response(ctx);

            THEN("the previous-turn rejection line appears in the system prompt") {
                CHECK(g_captured_msgs.find(
                          "previous turn rejected: every codebase claim must cite file:line")
                      != std::string::npos);
            }
            AND_THEN("the counter is not sent this far from the budget (v2.14.6)") {
                CHECK(g_captured_msgs.find("iteration 5/")
                      == std::string::npos);
            }
        }
    }

    GIVEN("a context with empty pending_validation_feedback") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.metrics.iterations = 3;
        Message sys{"system", "prompt"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "go"};
        ctx.messages.push_back(std::move(user));

        g_captured_msgs.clear();

        WHEN("generate_response runs") {
            gen.generate_response(ctx);

            THEN("no rejection line is emitted") {
                CHECK(g_captured_msgs.find("previous turn rejected")
                      == std::string::npos);
            }
        }
    }
}

SCENARIO("Engine state reminder surfaces anti-spiral warning",
         "[core][response_generator][2.1.0][demo-ask-5][REQ-LOOP-007]")
{
    GIVEN("a context with pending_anti_spiral_warning set") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "researcher";
        ctx.metrics.iterations = 8;
        ctx.pending_anti_spiral_warning =
            "filesystem.grep has been called 5 times consecutively; "
            "pivot to a different tool or complete the task next turn.";
        Message sys{"system", "researcher prompt"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "find foo"};
        ctx.messages.push_back(std::move(user));

        g_captured_msgs.clear();

        WHEN("generate_response runs") {
            gen.generate_response(ctx);

            THEN("the anti-spiral line appears in the system prompt") {
                CHECK(g_captured_msgs.find(
                          "anti-spiral: filesystem.grep has been called 5 times")
                      != std::string::npos);
            }
            AND_THEN("the counter is not sent this far from the budget (v2.14.6)") {
                CHECK(g_captured_msgs.find("iteration 8/")
                      == std::string::npos);
            }
        }
    }

    GIVEN("a context with both validation feedback AND anti-spiral pending") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.metrics.iterations = 4;
        ctx.pending_validation_feedback =
            "every claim cites file:line";
        ctx.pending_anti_spiral_warning =
            "lookup_function has been called 5 times consecutively; "
            "pivot to a different tool or complete the task next turn.";
        Message sys{"system", "prompt"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "go"};
        ctx.messages.push_back(std::move(user));

        g_captured_msgs.clear();

        WHEN("generate_response runs") {
            gen.generate_response(ctx);

            THEN("both reminder lines appear in the system prompt") {
                CHECK(g_captured_msgs.find("previous turn rejected")
                      != std::string::npos);
                CHECK(g_captured_msgs.find("anti-spiral")
                      != std::string::npos);
            }
        }
    }
}

/**
 * @brief Pull the system message content out of the captured messages JSON.
 *
 * The mock_generate_capturing callback stores the JSON-serialized message
 * array in g_captured_msgs. Each message is encoded as
 *     {"role":"system","content":"...","tool_calls":[]}
 * (the tool_calls field is added by the engine's serializer). We only care
 * about the system one for cache-stability assertions.
 *
 * @param msgs_json Captured JSON.
 * @return System message content, or empty if not found / parse error.
 * @utility
 * @version 2.1.4
 */
static std::string extract_system_content(const std::string& msgs_json) {
    std::string out;
    auto sys_pos = msgs_json.find("\"role\":\"system\"");
    auto content_pos = (sys_pos == std::string::npos)
        ? std::string::npos
        : msgs_json.find("\"content\":\"", sys_pos);
    if (content_pos != std::string::npos) {
        content_pos += std::string("\"content\":\"").size();
        out.reserve(64);
        for (size_t i = content_pos;
             i < msgs_json.size() && msgs_json[i] != '"';
             ++i) {
            char c = msgs_json[i];
            if (c == '\\' && i + 1 < msgs_json.size()) {
                out.push_back(c);
                out.push_back(msgs_json[i + 1]);
                ++i;
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

SCENARIO("System message stays bit-stable across turns (prompt cache)",
         "[core][response_generator][2.1.4][issue-16][REQ-LOOP-007]")
{
    // Issue #16 cache-correctness invariant: per-turn engine reminders
    // must NOT mutate the system message; otherwise PromptCache key and
    // prefix_tokens vary every turn → 100% cache miss + 179MB eviction.
    GIVEN("two consecutive generate_response calls with different metrics") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        auto loop_cfg = make_loop_config();
        // v2.14.6: the counter shows only in the final 3 iterations; a
        // budget of 3 keeps both turns inside that window.
        loop_cfg.max_iterations = 3;
        EngineCallbacks callbacks{};
        GenerationEvents events{};
        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "lead";
        Message sys{"system", "you are a helpful agent"};
        ctx.messages.push_back(std::move(sys));
        Message user{"user", "do the thing"};
        ctx.messages.push_back(std::move(user));

        WHEN("turn 1 fires (iteration=1) and turn 2 fires (iteration=2)") {
            ctx.metrics.iterations = 1;
            ctx.metrics.tool_calls = 0;
            g_captured_msgs.clear();
            gen.generate_response(ctx);
            std::string sys_t1 = extract_system_content(g_captured_msgs);

            ctx.metrics.iterations = 2;
            ctx.metrics.tool_calls = 1;
            g_captured_msgs.clear();
            gen.generate_response(ctx);
            std::string sys_t2 = extract_system_content(g_captured_msgs);

            THEN("system content is byte-identical across the two turns") {
                CHECK_FALSE(sys_t1.empty());
                CHECK(sys_t1 == sys_t2);
            }
            AND_THEN("system content does NOT contain per-turn iteration text") {
                CHECK(sys_t1.find("iteration 1/") == std::string::npos);
                CHECK(sys_t2.find("iteration 2/") == std::string::npos);
            }
            AND_THEN("the per-turn reminder still reaches the model "
                     "(as a separate user message)") {
                CHECK(g_captured_msgs.find("iteration 2/")
                      != std::string::npos);
                CHECK(g_captured_msgs.find("tool calls so far: 1")
                      != std::string::npos);
            }
        }
    }
}

// ── gh#20 (v2.1.5): cancel-branch regression test ─────────

namespace {

/**
 * @brief Mock streaming state for the cancel-branch scenario.
 *
 * The mock emits two tokens. The first token is plain content; the
 * second is emitted only after `interrupt_flag->store(true)` runs,
 * simulating an external Ctrl-C arriving between tokens. The mock
 * captures whether the engine's token callback flipped `*cancel`
 * to 1 (the gh#20 fix path) before the mock returned. If `*cancel`
 * was raised, the mock returns ENTROPIC_ERROR_CANCELLED to mirror
 * what llama_cpp_backend does when its cancel atomic fires.
 *
 * @internal
 * @version 2.1.5
 */
struct CancelMockState {
    std::atomic<bool>* interrupt_flag = nullptr;
    bool cancel_observed = false;
    int return_code = 0;
};

static int mock_cancel_branch_stream(
    const char* /*msgs*/,
    const char* /*params*/,
    void (*on_token)(const char*, size_t, void*),
    void* cb_data,
    int* cancel,
    void* user_data) {
    auto* st = static_cast<CancelMockState*>(user_data);
    if (on_token != nullptr) {
        on_token("alpha ", 6, cb_data);
        // Simulate an external interrupt arriving between tokens.
        if (st->interrupt_flag != nullptr) {
            st->interrupt_flag->store(true);
        }
        on_token("beta", 4, cb_data);
    }
    // After the second token, the engine's token callback should
    // have raised the backend's cancel flag.
    if (cancel != nullptr && *cancel != 0) {
        st->cancel_observed = true;
        st->return_code = ENTROPIC_ERROR_CANCELLED;
    }
    return st->return_code;
}

} // namespace

// ── v2.3.10: backstop coverage for serializer, tool-prompt injection,
//             routing failures, batch error paths, observer slots ───

static int mock_get_tool_prompt_ok(const char*, char** r, void*) {
    *r = strdup("[tools]\n- foo"); return 0;
}
static int mock_get_tool_prompt_none(const char*, char** r, void*) {
    *r = nullptr; return 1;
}
static int mock_route_failing(const char*, char**, void*) { return 1; }
static int mock_generate_failing(const char*, const char*, char**, void*) {
    return 1;
}
static int mock_generate_empty(
    const char*, const char*, char** r, void*) { *r = strdup(""); return 0; }
static std::string g_captured_params;
static int mock_generate_capturing_params(
    const char*, const char* params, char** r, void*) {
    g_captured_params = params != nullptr ? std::string(params) : "";
    *r = strdup("ok"); return 0;
}
namespace {
LoopContext make_ctx_for_gen(const std::string& tier = "default") {
    LoopContext ctx{}; ctx.state = AgentState::EXECUTING;
    ctx.locked_tier = tier;
    ctx.messages.push_back({"user", "x"});
    return ctx;
}
InferenceInterface make_capturing_iface() {
    InferenceInterface iface{};
    iface.generate = mock_generate_capturing;
    iface.free_fn = mock_free;
    iface.is_response_complete = mock_is_complete;
    return iface;
}
} // namespace

TEST_CASE("Routing fallback + tier callback + tool prompt branches "
          "[v2.3.10][core][response_generator_coverage]",
          "[core][response_generator]") {
    EngineCallbacks cb{}; GenerationEvents ev{};

    SECTION("route() failure falls back to 'default'") {
        auto iface = make_mock_inference();
        iface.route = mock_route_failing;
        ResponseGenerator gen(iface, make_loop_config(), cb, ev);
        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.messages.push_back({"user", "t"});
        gen.generate_response(ctx);
        REQUIRE(ctx.locked_tier == "default");
    }
    SECTION("pre-locked ctx fires on_tier_selected callback") {
        struct Cap { std::string tier; } cap;
        auto iface = make_mock_inference();
        EngineCallbacks cb2{};
        cb2.on_tier_selected = [](const char* t, void* ud) {
            static_cast<Cap*>(ud)->tier = t;
        };
        cb2.user_data = &cap;
        ResponseGenerator gen(iface, make_loop_config(), cb2, ev);
        auto ctx = make_ctx_for_gen("arch");
        gen.generate_response(ctx);
        REQUIRE(cap.tier == "arch");
    }
    // gh#87 (v2.7.0): tool defs flow via params.tools (for common_chat
    // rendering), NOT injected into the system message. These sections
    // assert the new contract: tools land in the captured params_json,
    // and the system message is left untouched.
    SECTION("get_tool_prompt returns tools -> params.tools carries them") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing_params;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        iface.get_tool_prompt = mock_get_tool_prompt_ok;
        ResponseGenerator gen(iface, make_loop_config(), cb, ev);
        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "lead";
        ctx.messages.push_back({"system", "base prompt"});
        ctx.messages.push_back({"user", "go"});
        g_captured_params.clear();
        gen.generate_response(ctx);
        REQUIRE(g_captured_params.find("\"tools\"") != std::string::npos);
        REQUIRE(g_captured_params.find("[tools]") != std::string::npos);
        REQUIRE(ctx.messages[0].content == "base prompt");
    }
    SECTION("get_tool_prompt rc != 0 -> no tools in params") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing_params;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        iface.get_tool_prompt = mock_get_tool_prompt_none;
        ResponseGenerator gen(iface, make_loop_config(), cb, ev);
        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "lead";
        ctx.messages.push_back({"system", "base prompt"});
        ctx.messages.push_back({"user", "go"});
        g_captured_params.clear();
        gen.generate_response(ctx);
        REQUIRE(g_captured_params.find("\"tools\"") == std::string::npos);
    }
}

TEST_CASE("Serializer: JSON-escape, multimodal parts, tier params "
          "[v2.3.10][core][response_generator_coverage]",
          "[core][response_generator]") {
    EngineCallbacks cb{}; GenerationEvents ev{};
    auto cfg = make_loop_config();

    SECTION("special characters JSON-escaped") {
        auto iface = make_capturing_iface();
        ResponseGenerator gen(iface, cfg, cb, ev);
        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING; ctx.locked_tier = "lead";
        ctx.messages.push_back({"system", "\"hi\"\nx\ty\\z\rd"});
        g_captured_msgs.clear();
        gen.generate_response(ctx);
        for (const char* s : {"\\\"hi\\\"", "\\n", "\\t", "\\\\", "\\r"}) {
            REQUIRE(g_captured_msgs.find(s) != std::string::npos);
        }
    }
    SECTION("TEXT + IMAGE content_parts emitted as OpenAI array (gh#37)") {
        auto iface = make_capturing_iface();
        ResponseGenerator gen(iface, cfg, cb, ev);
        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING; ctx.locked_tier = "lead";
        Message m; m.role = "user";
        ContentPart t; t.type = ContentPartType::TEXT; t.text = "see:";
        m.content_parts.push_back(std::move(t));
        ContentPart i; i.type = ContentPartType::IMAGE;
        i.image_path = "/tmp/x.png"; i.image_url = "data:png;base64,X";
        m.content_parts.push_back(std::move(i));
        ctx.messages.push_back(std::move(m));
        g_captured_msgs.clear();
        gen.generate_response(ctx);
        for (const char* s : {"\"type\":\"text\"", "see:",
                              "\"type\":\"image\"", "/tmp/x.png",
                              "base64,X"}) {
            REQUIRE(g_captured_msgs.find(s) != std::string::npos);
        }
    }
    SECTION("build_params_json embeds the locked tier") {
        InferenceInterface iface{};
        iface.generate = mock_generate_capturing_params;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        ResponseGenerator gen(iface, cfg, cb, ev);
        auto ctx = make_ctx_for_gen("researcher");
        g_captured_params.clear();
        gen.generate_response(ctx);
        REQUIRE(g_captured_params.find("\"tier\":\"researcher\"")
                != std::string::npos);
    }
}

TEST_CASE("generate_batch error/empty paths + setter round-trips "
          "[v2.3.10][core][response_generator_coverage]",
          "[core][response_generator]") {
    EngineCallbacks cb{}; GenerationEvents ev{};
    auto cfg = make_loop_config();

    SECTION("generate returns non-zero -> finish_reason 'error'") {
        InferenceInterface iface{};
        iface.generate = mock_generate_failing;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        ResponseGenerator gen(iface, cfg, cb, ev);
        auto ctx = make_ctx_for_gen();
        auto r = gen.generate_response(ctx);
        REQUIRE(r.finish_reason == "error");
        REQUIRE(r.content.empty());
    }
    SECTION("empty content -> observer NOT fired") {
        InferenceInterface iface{};
        iface.generate = mock_generate_empty;
        iface.free_fn = mock_free;
        iface.is_response_complete = mock_is_complete;
        ResponseGenerator gen(iface, cfg, cb, ev);
        struct S { int calls = 0; } sink;
        gen.set_stream_observer(
            [](const char*, size_t, void* ud) {
                static_cast<S*>(ud)->calls++;
            }, &sink);
        auto ctx = make_ctx_for_gen();
        auto r = gen.generate_response(ctx);
        REQUIRE(r.finish_reason == "stop");
        REQUIRE(r.content.empty());
        REQUIRE(sink.calls == 0);
    }
    SECTION("set_state_observer + set_hooks setters round-trip") {
        auto iface = make_mock_inference();
        ResponseGenerator gen(iface, cfg, cb, ev);
        int sentinel = 0;
        gen.set_state_observer([](int, void*) {}, &sentinel);
        gen.set_hooks(HookInterface{});
        auto ctx = make_ctx_for_gen();
        REQUIRE(gen.generate_response(ctx).finish_reason == "stop");
    }
}

TEST_CASE("Streaming null-fn falls back to batch path "
          "[v2.3.10][core][response_generator_coverage]",
          "[core][response_generator]") {
    EngineCallbacks cb{}; GenerationEvents ev{};
    auto cfg = make_loop_config(); cfg.stream_output = true;
    auto iface = make_mock_inference();
    iface.generate_stream = nullptr;
    ResponseGenerator gen(iface, cfg, cb, ev);
    auto ctx = make_ctx_for_gen();
    auto r = gen.generate_response(ctx);
    REQUIRE(r.content == "Hello from mock");
    REQUIRE(r.finish_reason == "stop");
}

SCENARIO("generate_streaming preserves content on backend-cancel "
         "and reports finish_reason=interrupted",
         "[core][response_generator][gh20][v2.1.5]") {
    GIVEN("a streaming mock and an interrupt atomic wired through "
          "GenerationEvents") {
        std::atomic<bool> interrupt_flag{false};
        CancelMockState state;
        state.interrupt_flag = &interrupt_flag;

        auto iface = make_mock_inference();
        iface.generate_stream = mock_cancel_branch_stream;
        iface.backend_data = &state;

        auto loop_cfg = make_loop_config();
        loop_cfg.stream_output = true;

        EngineCallbacks callbacks{};
        GenerationEvents events{};
        events.interrupt = &interrupt_flag;

        ResponseGenerator gen(iface, loop_cfg, callbacks, events);

        LoopContext ctx{};
        ctx.state = AgentState::EXECUTING;
        ctx.locked_tier = "default";
        Message msg;
        msg.role = "user";
        msg.content = "test";
        ctx.messages.push_back(std::move(msg));

        WHEN("the interrupt fires between tokens") {
            auto result = gen.generate_response(ctx);

            THEN("the engine raised the backend's cancel flag") {
                CHECK(state.cancel_observed);
            }
            THEN("finish_reason is 'interrupted'") {
                CHECK(result.finish_reason == "interrupted");
            }
            THEN("accumulated content is preserved across the interrupt") {
                // Both tokens must be present — the pre-2.1.5 bug
                // dropped the post-interrupt token (gh#20 case B).
                CHECK(result.content == "alpha beta");
            }
        }
    }
}
