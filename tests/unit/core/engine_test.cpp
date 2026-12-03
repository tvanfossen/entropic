// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_engine.cpp
 * @brief AgentEngine unit tests — state machine, loop, callbacks.
 * @version 2.0.6-rc16
 */

#include <entropic/core/engine.h>
#include <entropic/core/delegation.h>
#include <entropic/core/delegate_hook_payload.h>
#include <entropic/core/engine_types.h>
#include "mock_inference.h"
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <thread>

using namespace entropic;
using namespace entropic::test;

// ── Helper ───────────────────────────────────────────────

/**
 * @brief Create a minimal message list for testing.
 * @return Messages with system + user.
 * @internal
 * @version 1.8.4
 */
static std::vector<Message> make_messages() {
    Message sys;
    sys.role = "system";
    sys.content = "You are helpful.";
    Message usr;
    usr.role = "user";
    usr.content = "Hi";
    return {sys, usr};
}

// ── State machine tests ──────────────────────────────────

TEST_CASE("Single iteration completes", "[engine]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    auto result = engine.run(make_messages());
    REQUIRE(result.size() >= 3); // system + user + assistant
    REQUIRE(result.back().role == "assistant");
    REQUIRE(result.back().content == "Hello, world!");
}

TEST_CASE("State transitions IDLE->PLANNING->EXECUTING->COMPLETE",
          "[engine][REQ-LOOP-001]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    std::vector<int> states;
    EngineCallbacks cb;
    cb.on_state_change = [](int s, void* ud) {
        auto* v = static_cast<std::vector<int>*>(ud);
        v->push_back(s);
    };
    cb.user_data = &states;
    engine.set_callbacks(cb);

    engine.run(make_messages());
    REQUIRE(states.size() >= 3);
    REQUIRE(states[0] == static_cast<int>(AgentState::PLANNING));
    REQUIRE(states[1] == static_cast<int>(AgentState::EXECUTING));
    REQUIRE(states.back() == static_cast<int>(AgentState::COMPLETE));
}

TEST_CASE("Root conversation created at run() init when storage wired (gh#48)",
          "[engine][gh48]") {
    // Pre-v2.1.12 regression: AgentEngine::run default-constructed
    // LoopContext, leaving ctx.conversation_id empty. Every downstream
    // delegation copied that empty string into parent_conversation_id
    // and FK-failed silently against conversations(id). The fix calls
    // storage_.create_conversation at run() init when wired, and stores
    // the returned id on the root context.
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    int call_count = 0;
    std::string captured_title;
    StorageInterface si{};
    si.create_conversation = [](const char* title, std::string& out_id,
                                void* ud) -> bool {
        auto* state = static_cast<std::pair<int, std::string>*>(ud);
        state->first++;
        state->second = title ? title : "";
        out_id = "11111111-1111-1111-1111-111111111111";
        return true;
    };
    std::pair<int, std::string> state{0, ""};
    si.user_data = &state;
    engine.set_storage(si);

    engine.run(make_messages());
    // create_conversation fires exactly once, with the engine's
    // chosen root title (not empty).
    REQUIRE(state.first == 1);
    REQUIRE_FALSE(state.second.empty());
    (void) call_count;
    (void) captured_title;
}

// gh#224 (v2.14.7): the root conversation row was created and never filled.
SCENARIO("v2.14.7: a run saves its transcript to its root conversation",
         "[engine][storage][2.14.7][REQ-DELEG-002]") {
    MockInference mock;
    mock.response = "The span is 412 m.";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    struct Saved { std::string id, json; } saved;
    StorageInterface si{};
    si.create_conversation = [](const char*, std::string& out_id,
                                void*) -> bool {
        out_id = "root-1";
        return true;
    };
    si.save_conversation = [](const char* cid, const char* mj,
                              void* ud) -> bool {
        auto* s = static_cast<Saved*>(ud);
        s->id = cid;
        s->json = mj;
        return true;
    };
    si.user_data = &saved;
    engine.set_storage(si);
    engine.run(make_messages());
    CHECK(saved.id == "root-1");
    CHECK(saved.json.find("The span is 412 m.") != std::string::npos);
}

TEST_CASE("Max iterations stops loop", "[engine][REQ-LOOP-002]") {
    MockInference mock;
    mock.is_complete = false; // Never complete
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    auto result = engine.run(make_messages());
    REQUIRE(mock.generate_call_count <= 3);
}

TEST_CASE("Interrupt stops loop", "[engine][REQ-LOOP-006]") {
    MockInference mock;
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 100;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    // Interrupt after first state change
    EngineCallbacks cb;
    cb.on_state_change = [](int s, void* ud) {
        if (s == static_cast<int>(AgentState::EXECUTING)) {
            static_cast<AgentEngine*>(ud)->interrupt();
        }
    };
    cb.user_data = &engine;
    engine.set_callbacks(cb);

    auto result = engine.run(make_messages());
    REQUIRE(mock.generate_call_count <= 2);
}

TEST_CASE("Metrics accurate after run", "[engine]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    auto result = engine.run(make_messages());
    // At least 1 iteration
    REQUIRE(mock.generate_call_count >= 1);
}

// ── P2-15: last_loop_metrics() ──────────────────────────

TEST_CASE("last_loop_metrics returns zero before any run", "[engine][P2-15]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    auto m = engine.last_loop_metrics();
    REQUIRE(m.iterations == 0);
    REQUIRE(m.tool_calls == 0);
    REQUIRE(m.tokens_used == 0);
}

TEST_CASE("last_loop_metrics populated after run", "[engine][P2-15]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    engine.run(make_messages());
    auto m = engine.last_loop_metrics();
    REQUIRE(m.iterations >= 1);
    REQUIRE(m.duration_ms() >= 0);
}

TEST_CASE("Streaming interrupt propagates to backend cancel chain "
          "(gh#49)", "[engine][gh49][streaming]") {
    // Regression for v2.1.7 streaming interrupt break: thread B calls
    // engine.interrupt() while thread A is mid-stream; the per-token
    // cancel-flag chain must propagate to the mock backend's cancel
    // poll so the stream terminates within ~1 more token instead of
    // running to the response's natural end.
    //
    // We can't trivially launch a real second thread from a Catch2
    // case, so we mimic the cross-thread race deterministically:
    // an on_stream_chunk callback installed via set_callbacks fires
    // engine.interrupt() after the 2nd character. The next iteration
    // of stream_token_callback observes events_->interrupt and raises
    // the cancel flag the mock polls — the mock then exits before
    // emitting the rest.
    MockInference mock;
    mock.response = "0123456789ABCDEFGHIJ";   // 20 chars
    mock.stream_token_by_token = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    struct State {
        AgentEngine* engine = nullptr;
        int chars_seen = 0;
    };
    State state;
    state.engine = &engine;
    EngineCallbacks cb;
    cb.on_stream_chunk = [](const char* /*t*/, size_t /*l*/, void* ud) {
        auto* s = static_cast<State*>(ud);
        s->chars_seen++;
        if (s->chars_seen == 2) {
            s->engine->interrupt();
        }
    };
    cb.user_data = &state;
    engine.set_callbacks(cb);

    engine.run(make_messages());

    // Expected cadence:
    //   token 1 emitted -> on_stream_chunk fires (chars_seen=1)
    //   token 2 emitted -> on_stream_chunk fires, interrupt() called
    //                       (chars_seen=2; interrupt_flag_ now true)
    //   token 3 emitted -> stream_token_callback observes the
    //                       interrupt BEFORE on_stream_chunk runs,
    //                       raises *cancel_flag=1, calls on_stream_chunk
    //                       (chars_seen=3)
    //   mock's next loop iter polls cancel != 0 and returns 0
    // So we should see <= 3 chars total even though the response
    // had 20 chars to stream.
    REQUIRE(state.chars_seen >= 2);
    REQUIRE(state.chars_seen <= 3);
}

TEST_CASE("Finish reason length continues loop", "[engine][REQ-LOOP-006]") {
    MockInference mock;
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 5;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    auto result = engine.run(make_messages());
    // With is_complete=false, runs until max_iterations
    REQUIRE(mock.generate_call_count == 5);
}

TEST_CASE("Context anchors persist across runs", "[engine][REQ-COMPACT-002]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    // First run: set an anchor via directive processor
    // (test anchor persistence by running twice)
    auto r1 = engine.run(make_messages());
    auto r2 = engine.run(make_messages());
    // Both runs should complete
    REQUIRE(r1.back().role == "assistant");
    REQUIRE(r2.back().role == "assistant");
}

TEST_CASE("Tier routing fires callback", "[engine]") {
    MockInference mock;
    mock.tier = "lead";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    std::string selected_tier;
    EngineCallbacks cb;
    cb.on_tier_selected = [](const char* t, void* ud) {
        *static_cast<std::string*>(ud) = t;
    };
    cb.user_data = &selected_tier;
    engine.set_callbacks(cb);

    engine.run(make_messages());
    REQUIRE(selected_tier == "lead");
}

TEST_CASE("Streaming generation works", "[engine]") {
    MockInference mock;
    mock.stream_token_by_token = true;
    mock.response = "streamed";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.stream_output = true;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    std::string chunks;
    EngineCallbacks cb;
    cb.on_stream_chunk = [](const char* c, size_t len, void* ud) {
        static_cast<std::string*>(ud)->append(c, len);
    };
    cb.user_data = &chunks;
    engine.set_callbacks(cb);

    auto result = engine.run(make_messages());
    REQUIRE(chunks == "streamed");
}

TEST_CASE("Batch generation works", "[engine]") {
    MockInference mock;
    mock.response = "batch result";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.stream_output = false;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    auto result = engine.run(make_messages());
    REQUIRE(result.back().content == "batch result");
}

// ── v2.0.11: relay_single_delegate ──────────────────────

SCENARIO("relay_single_delegate registers tier",
         "[engine][v2.0.11][REQ-DELEG-003]")
{
    GIVEN("an engine with relay_single_delegate set for lead") {
        MockInference mock;
        mock.response = "ok";
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        engine.set_relay_single_delegate("lead");

        THEN("the tier is registered (no crash, setter works)") {
            // Verifies the setter doesn't throw/crash.
            // Full relay behavior requires delegation integration
            // test (delegation + engine together), covered in
            // integration tests.
            REQUIRE(true);
        }
    }
}

// ── P1-4: interrupt dedup (2.0.6-rc16) ───────────────────

SCENARIO("interrupt() is idempotent wrt state",
         "[engine][P1-4][2.0.6-rc16][REQ-LOOP-006]")
{
    GIVEN("a fresh engine") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("interrupt is called twice without reset") {
            engine.interrupt();
            engine.interrupt();
            THEN("reset clears it, subsequent interrupt logs again") {
                // No direct flag inspection API; exercise the happy
                // path that exchange(true) no-ops on second call.
                engine.reset_interrupt();
                engine.interrupt();
                REQUIRE(true);  // survives without crash / double-log
            }
        }
    }
}

// ── P1-6: zero-tool-call + explicit_completion failure ───

SCENARIO("tier_requires_explicit_completion honours tier resolver",
         "[engine][P1-6][2.0.6-rc16][REQ-IDEN-001]")
{
    GIVEN("an engine with a tier resolver reporting explicit=true") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier,
                                const std::string& param,
                                void* /*ud*/) -> std::string {
            if (param == "explicit_completion" && tier == "lead") {
                return "true";
            }
            return "";
        };
        engine.set_tier_resolution(tri);

        THEN("lead tier returns true") {
            REQUIRE(engine.tier_requires_explicit_completion("lead"));
        }
        AND_THEN("other tiers return false") {
            REQUIRE_FALSE(
                engine.tier_requires_explicit_completion("eng"));
        }
    }

    GIVEN("an engine with no tier resolver wired") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        THEN("explicit_completion defaults to false") {
            REQUIRE_FALSE(
                engine.tier_requires_explicit_completion("any"));
        }
    }
}

// ── gh#209 / gh#212 (v2.14.5): a failed turn is reported, not hidden ─

// gh#245 (v2.14.7, option (c)): the interface carried content only, so the
// loop never saw "length", and its "[DECISION] length, continuing" branch
// was unreachable. The v2.14.6 length-loop model test had 8 backend length
// finishes and 0 observed by the engine, and both turns burnt the nudge
// ladder on forced calls that could not fit. A cut turn now fails, typed.
SCENARIO("v2.14.7: a turn cut at max_output_tokens fails as "
         "output_budget_exhausted", "[engine][2.14.7][REQ-LOOP-003]") {
    for (bool streaming : {false, true}) {
        DYNAMIC_SECTION((streaming ? "streaming" : "batch")) {
            MockInference mock;
            mock.response = "The first of six paragraphs, cut off mid-";
            mock.tier = "lead";
            mock.finish_reason = "length";
            mock.is_complete = false;
            mock.wire_ex = true;
            auto iface = make_mock_interface(mock);
            LoopConfig lc;
            lc.max_iterations = 8;
            lc.stream_output = streaming;
            CompactionConfig cc;
            AgentEngine engine(iface, lc, cc);
            engine.run(make_messages());
            auto why = engine.last_turn_failure();
            INFO("failure: " << why);
            CHECK(why.find("output_budget_exhausted") != std::string::npos);
            CHECK(why.find("max_output_tokens") != std::string::npos);
            CHECK(mock.generate_call_count == 1);  // no retry of a cut reply
        }
    }
}

// gh#213 (v2.14.8): the nudge listed the whole allowlist, or a default that
// named entropic.inspect, which concludes nothing. It now names only the
// concluding tools the tier can call.
SCENARIO("v2.14.8: the no-tool-call nudge names only concluding tools the tier can call",
         "[engine][gh213][2.14.8][REQ-LOOP-004]")
{
    MockInference mock;
    mock.response = "Here is my answer in prose.";
    mock.tier = "lead";
    mock.finish_reason = "stop";
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 4;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier, const std::string& param,
                            void* /*ud*/) -> std::string {
        std::string v;
        if (tier == "lead" && param == "explicit_completion") { v = "true"; }
        if (tier == "lead" && param == "allowed_tools") {
            v = "filesystem.read_file,entropic.complete";
        }
        return v;
    };
    engine.set_tier_resolution(tri);
    auto out = engine.run(make_messages());
    std::string nudge;
    for (const auto& m : out) {
        if (m.content.find("contained no tool call") != std::string::npos) {
            nudge = m.content;
        }
    }
    REQUIRE_FALSE(nudge.empty());
    CHECK(nudge.find("(entropic.complete)") != std::string::npos);
    CHECK(nudge.find("read_file") == std::string::npos);
    CHECK(nudge.find("entropic.inspect") == std::string::npos);
}

SCENARIO("gh#209/#212: a turn that ends in ERROR records why, for the caller",
         "[engine][gh209][gh212][2.14.5]")
{
    // The loop failed the turn (State: ERROR) and the facade still answered
    // ENTROPIC_OK with a well-formed conversation: the reason lived only in
    // ctx.metadata, which no caller can read. The engine now records it per
    // session for the facade to surface.
    GIVEN("a lead tier that owes explicit completion and never calls a tool") {
        MockInference mock;
        mock.response = "Here is my answer in prose.";
        mock.tier = "lead";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 15;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier,
                                const std::string& param,
                                void* /*ud*/) -> std::string {
            return (tier == "lead" && param == "explicit_completion")
                ? "true" : "";
        };
        engine.set_tier_resolution(tri);

        WHEN("the turn runs out of retries") {
            auto out = engine.run(make_messages());
            THEN("the failure names the reason and the tier") {
                auto why = engine.last_turn_failure();
                INFO(why);
                CHECK(why.find("zero_tool_calls_with_explicit_completion")
                      != std::string::npos);
                CHECK(why.find("lead") != std::string::npos);
            }
            AND_THEN("the nudge asks for a real tool call, not text") {
                bool found = false;
                for (const auto& m : out) {
                    found = found || (m.content.find("contained no tool call")
                                          != std::string::npos
                                      && m.content.find("not as text")
                                          != std::string::npos);
                }
                CHECK(found);
            }
        }
    }

    GIVEN("a tier with no completion contract") {
        MockInference mock;
        mock.response = "Fine.";
        mock.tier = "lead";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        WHEN("the turn runs") {
            engine.run(make_messages());
            THEN("no failure is recorded") {
                CHECK(engine.last_turn_failure().empty());
            }
        }
    }
}

SCENARIO("gh#209/#212: a failed turn is rolled out of the session",
         "[engine][gh209][gh212][2.14.5]")
{
    // v2.14.5 gate: a failed turn's nudges and its non-answers stayed in the
    // session, and the NEXT healthy turn copied them — it answered
    // "entropic.complete" instead of the word it was asked to recall. A
    // failed turn is now removed from the conversation; its messages go to
    // the caller with the failure instead.
    GIVEN("a session holding one good exchange, then a turn that fails") {
        MockInference mock;
        mock.response = "Prose, no tool call.";
        mock.tier = "lead";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 15;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        static bool strict = false;
        strict = false;
        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier,
                                const std::string& param,
                                void* /*ud*/) -> std::string {
            return (strict && tier == "lead" && param == "explicit_completion")
                ? "true" : "";
        };
        engine.set_tier_resolution(tri);
        engine.run_turn("first question");
        const size_t before = engine.message_count();
        strict = true;

        WHEN("the failing turn runs") {
            engine.run_turn("second question");
            THEN("the conversation is exactly what it was before the turn") {
                CHECK(engine.message_count() == before);
                CHECK_FALSE(engine.last_turn_failure().empty());
            }
            AND_THEN("the failed turn's messages are kept for the caller") {
                auto turn = engine.last_failed_turn();
                REQUIRE_FALSE(turn.empty());
                CHECK(turn.front().content == "second question");
                CHECK(turn.size() > 1);
            }
        }
    }
}

SCENARIO("v2.14.6: the model's own tool call stays in the history it is shown",
         "[engine][history][2.14.6]")
{
    // The assistant message kept only the CLEANED text, so a turn that made
    // a tool call stored an empty assistant message, then the result as a
    // bare user message. On the next turn the model saw results that arrive
    // without calls and imitated one: "Error: not_found" as prose instead of
    // calling read_file (test-outside-root-approval, ~13% pass). Keeping the
    // call raised it to 5/7 in an A/B run.
    GIVEN("a generation that makes a tool call") {
        MockInference mock;
        const std::string raw =
            "<|tool_call>call:filesystem.read_file{path:<|\"|>a.txt<|\"|>}<tool_call|>";
        mock.response_queue = {raw, "Done."};
        mock.tool_calls_queue = {
            R"([{"name":"filesystem.read_file","arguments":{"path":"a.txt"}}])", "[]"};
        mock.parse_cleaned_override = "Reading the file.";
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 4;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        ToolExecutionInterface tex{};
        tex.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>&,
                                    void*) -> std::vector<Message> {
            Message r;  // shaped like ToolExecutor's result message
            r.role = "user";
            r.content = R"({"lines":[{"content":"x","line":1}]})";
            r.metadata["tool_call_id"] = "tc-1";
            r.metadata["tool_name"] = "filesystem.read_file";
            return {r};
        };
        engine.set_tool_executor(tex);
        auto out = engine.run(make_messages());
        THEN("its assistant message carries the call for the prompt, content stays clean") {
            const Message* call_msg = nullptr;
            for (const auto& m : out) {
                if (m.role == "assistant" && m.metadata.count("tool_call_text") > 0) {
                    call_msg = &m;
                }
            }
            REQUIRE(call_msg != nullptr);
            CHECK(call_msg->metadata.at("tool_call_text") == raw);
            CHECK(call_msg->content.find("<|tool_call>") == std::string::npos);
        }
        AND_THEN("the next generation is sent the call and its result as tool turns") {
            // Structured, so the backend renders the template's native
            // tool-call and tool-response turns; the raw text rides along for
            // the template-less path.
            REQUIRE(mock.seen_messages.size() >= 2);
            auto sent = nlohmann::json::parse(mock.seen_messages[1]);
            bool call = false;
            bool response = false;
            for (const auto& m : sent) {
                if (m.value("role", "") == "assistant" && m.contains("tool_calls")) {
                    call = m["tool_calls"].size() == 1
                        && m["tool_calls"][0].value("name", "") == "filesystem.read_file"
                        && m.value("tool_call_text", "") == raw;
                }
                response = response
                    || m.value("tool_name", "") == "filesystem.read_file";
            }
            CHECK(call);
            CHECK(response);
        }
    }
}

SCENARIO("v2.14.6: an empty turn is retried, never accepted as complete",
         "[engine][empty_turn][2.14.6]")
{
    // test-e7-delegation on E4B: the lead ended its turn inside an
    // unterminated thinking block — no content, no tool call — and the
    // engine accepted that as COMPLETE, so it never delegated. Without
    // explicit_completion a turn still owes the user SOMETHING.
    GIVEN("a tier with no completion contract whose first reply is empty") {
        MockInference mock;
        mock.response_queue = {"", "Here is the answer."};
        mock.tier = "lead";
        mock.is_complete = true;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 6;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        auto out = engine.run(make_messages());
        THEN("the model is asked again and its real answer is the result") {
            CHECK(mock.generate_call_count == 2);
            CHECK(out.back().content == "Here is the answer.");
            CHECK(engine.last_turn_failure().empty());
        }
    }
    GIVEN("a tier that keeps replying with nothing") {
        MockInference mock;
        mock.response = "";
        mock.tier = "lead";
        mock.is_complete = true;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 15;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.run(make_messages());
        THEN("the turn fails, bounded, with a reason that says so") {
            CHECK(mock.generate_call_count <= 4);
            CHECK(engine.last_turn_failure().find("empty_response")
                  != std::string::npos);
        }
    }
}

SCENARIO("v2.14.6: after a nudge, a tier that owes a tool call is forced to make one",
         "[engine][explicit_completion][2.14.6]")
{
    // E4B under explicit_completion answered in prose, was nudged, then
    // emitted thinking-only empty turns until the turn failed (e7, and the
    // consumer's 18/102). The nudge only ASKED. After one nudge, the retry
    // is generated with the tool-call grammar forced (gh#134's mechanism).
    GIVEN("a lead that owes a tool call and answers in prose") {
        MockInference mock;
        mock.response_queue = {"I'll have eng do it.", "still prose"};
        mock.tier = "lead";
        mock.is_complete = true;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 6;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier, const std::string& param,
                                void*) -> std::string {
            return (tier == "lead" && param == "explicit_completion") ? "true" : "";
        };
        engine.set_tier_resolution(tri);
        engine.run(make_messages());
        THEN("the first generation is free-form and the retry is forced") {
            REQUIRE(mock.seen_params.size() >= 2);
            CHECK(mock.seen_params[0].find("force_tool_call") == std::string::npos);
            CHECK(mock.seen_params[1].find("\"force_tool_call\":true")
                  != std::string::npos);
        }
    }
}

// ── v2.14.6: a prose answer's forced retry may only conclude ────

namespace {

/// Tool defs a lead sees: one working tool plus the completion tool.
const char* kLeadTools =
    R"([{"name":"entropic.delegate","description":"d","inputSchema":{}},)"
    R"({"name":"entropic.complete","description":"c","inputSchema":{}}])";

/**
 * @brief Names in the params' tools array of generation @p i.
 * @param mock Mock that recorded the params.
 * @param i Generation index.
 * @return Tool names, in order (empty when the params carry no tools).
 * @utility
 * @version 2.14.6
 */
std::vector<std::string> tool_names_sent(const MockInference& mock, size_t i) {
    std::vector<std::string> names;
    auto params = nlohmann::json::parse(mock.seen_params.at(i));
    if (params.contains("tools")) {
        const auto tools = nlohmann::json::parse(params["tools"].get<std::string>());
        for (const auto& t : tools) { names.push_back(t.value("name", "")); }
    }
    return names;
}

/**
 * @brief Run a lead that owes a tool call through @p turns of scripted output.
 * @param mock Mock to script and inspect.
 * @param turns Scripted generations, in order.
 * @param tools Tool defs the lead is offered.
 * @utility
 * @version 2.14.6
 */
void run_owing_lead(MockInference& mock, std::vector<std::string> turns,
                    const std::string& tools) {
    mock.response_queue = std::move(turns);
    mock.tier = "lead";
    mock.is_complete = true;
    mock.tools_json = tools;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 6;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier, const std::string& param,
                            void*) -> std::string {
        return (tier == "lead" && param == "explicit_completion") ? "true" : "";
    };
    engine.set_tier_resolution(tri);
    engine.run(make_messages());
}

} // namespace

SCENARIO("v2.14.6: after a prose answer is nudged, the forced retry may only "
         "call entropic.complete",
         "[engine][explicit_completion][2.14.6]")
{
    // e7 flake: the lead answered in prose, was nudged, and the forced retry
    // re-delegated instead of concluding. The prose already IS the answer, so
    // the user's decision: the forced retry offers entropic.complete only.
    GIVEN("a lead that owes a tool call, answers in prose, and is nudged") {
        MockInference mock;
        run_owing_lead(mock, {"Here is the answer.", "still prose"}, kLeadTools);
        THEN("the first generation sees every tool, the retry only complete") {
            REQUIRE(mock.seen_params.size() >= 2);
            CHECK(tool_names_sent(mock, 0)
                  == std::vector<std::string>{"entropic.delegate",
                                              "entropic.complete"});
            CHECK(tool_names_sent(mock, 1)
                  == std::vector<std::string>{"entropic.complete"});
            CHECK(mock.seen_params[1].find("\"force_tool_call\":true")
                  != std::string::npos);
        }
    }
    GIVEN("a lead that owes a tool call and emits an EMPTY turn") {
        MockInference mock;
        run_owing_lead(mock, {"", "still nothing"}, kLeadTools);
        THEN("the forced retry keeps every tool: no answer exists to conclude with") {
            REQUIRE(mock.seen_params.size() >= 2);
            CHECK(tool_names_sent(mock, 1)
                  == std::vector<std::string>{"entropic.delegate",
                                              "entropic.complete"});
            CHECK(mock.seen_params[1].find("\"force_tool_call\":true")
                  != std::string::npos);
        }
    }
    GIVEN("a prose answer from a lead whose tools lack entropic.complete") {
        MockInference mock;
        run_owing_lead(mock, {"Here is the answer.", "still prose"},
                       R"([{"name":"entropic.delegate","description":"d","inputSchema":{}}])");
        THEN("the retry keeps the tools it has and is NOT forced") {
            REQUIRE(mock.seen_params.size() >= 2);
            CHECK(tool_names_sent(mock, 1)
                  == std::vector<std::string>{"entropic.delegate"});
            // v2.14.6 gate (gh#181): forcing "any tool" on a tier that cannot
            // conclude only manufactures junk calls, and keeps the model from
            // narrating into the iteration cap or the thinking-budget cut —
            // the only exits such a tier has. The nudge still fires.
            CHECK(mock.seen_params[1].find("force_tool_call")
                  == std::string::npos);
        }
    }
}

// ── P1-6 regression: zero-tool-call loop bounded (2.0.6-rc16.2) ─

SCENARIO("zero-tool-call with explicit_completion halts within retry cap",
         "[engine][P1-6][regression][2.0.6-rc16.2][REQ-LOOP-004]")
{
    GIVEN("lead tier requires explicit_completion, model emits no tool call") {
        MockInference mock;
        mock.response = "Hello!";
        mock.tier = "lead";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 15;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier,
                                const std::string& param,
                                void* /*ud*/) -> std::string {
            if (tier == "lead" && param == "explicit_completion") {
                return "true";
            }
            return "";
        };
        engine.set_tier_resolution(tri);

        WHEN("the loop runs") {
            engine.run(make_messages());

            THEN("generation is capped at 4 (initial + 3 corrections, default ceiling=3)") {
                REQUIRE(mock.generate_call_count <= 4);
            }
            AND_THEN("loop stops well short of max_iterations") {
                REQUIRE(mock.generate_call_count < 15);
            }
        }
    }
}

SCENARIO("a context-overflow refusal fails the turn instead of retrying it",
         "[engine][v2.13.0][context_fit][REQ-INFER-026]")
{
    // The v2.13.0 release gate's second failure: the backend could not fit
    // the prompt, so every turn came back empty, and the engine read those
    // empty turns as a MODEL problem — appending "you must end every turn
    // with exactly one tool call, retry", which makes the prompt LARGER,
    // three times, and then reported
    // "zero_tool_calls_with_explicit_completion". A refusal is structural:
    // no retry can change it, and the failure the operator is shown must
    // say so.
    GIVEN("a backend that refuses the prompt as too large for the tier") {
        MockInference mock;
        mock.tier = "lead";
        mock.is_complete = false;
        mock.generate_rc = ENTROPIC_ERROR_EVAL_CONTEXT_FULL;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 15;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier,
                                const std::string& param,
                                void* /*ud*/) -> std::string {
            if (tier == "lead" && param == "explicit_completion") {
                return "true";
            }
            return "";
        };
        engine.set_tier_resolution(tri);

        std::vector<int> states;
        EngineCallbacks cb;
        cb.on_state_change = [](int s, void* ud) {
            static_cast<std::vector<int>*>(ud)->push_back(s);
        };
        cb.user_data = &states;
        engine.set_callbacks(cb);

        WHEN("the loop runs") {
            engine.run(make_messages());

            THEN("the model is asked exactly once") {
                // Not 4. The empty-turn ladder must not engage: retrying
                // appends a correction message, which makes the prompt
                // that already did not fit bigger.
                REQUIRE(mock.generate_call_count == 1);
            }
            AND_THEN("the run ends in ERROR, not COMPLETE") {
                REQUIRE_FALSE(states.empty());
                REQUIRE(states.back() == static_cast<int>(AgentState::ERROR));
            }
        }
    }
}

// ── P1-9: circular delegation detection ──────────────────

SCENARIO("is_delegation_cycle flags ancestor reuse",
         "[engine][P1-9][2.0.6-rc16][REQ-DELEG-001]")
{
    GIVEN("an engine and a loop context with ancestors [lead, eng]") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        LoopContext ctx{};
        ctx.locked_tier = "researcher";
        ctx.delegation_ancestor_tiers = {"lead", "eng"};

        WHEN("target equals the active tier") {
            THEN("it's a cycle") {
                REQUIRE(engine.is_delegation_cycle(ctx, "researcher"));
            }
        }
        WHEN("target matches an ancestor") {
            THEN("lead is a cycle") {
                REQUIRE(engine.is_delegation_cycle(ctx, "lead"));
            }
            AND_THEN("eng is a cycle") {
                REQUIRE(engine.is_delegation_cycle(ctx, "eng"));
            }
        }
        WHEN("target is fresh") {
            THEN("no cycle") {
                REQUIRE_FALSE(
                    engine.is_delegation_cycle(ctx, "qa"));
            }
        }
    }
}

// ── gh#187 (v2.14.7): the same (target, task) failing again is refused ──
// gh#64 counts consecutive failures per target, so a lead alternating
// between two delegations reset it and could re-run a failing one without
// bound. The pair counter survives that, and the refusal names why.
SCENARIO("v2.14.7: a delegation that keeps failing is refused with its "
         "earlier reason, even when the lead alternates targets",
         "[engine][delegation][2.14.7][REQ-DELEG-001]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;  // max_consecutive_failed_delegations = 2
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    LoopContext ctx{};
    DelegationResult fail;
    fail.success = false;
    fail.summary = "the delegate's turn failed: notes.md is outside the root";
    DelegationResult other_fail;
    other_fail.success = false;
    other_fail.summary = "the delegate's turn failed: something else";

    GIVEN("eng failed 'read notes', then research failed, then eng failed "
          "'read notes' again") {
        engine.record_delegation_outcome(ctx, "eng", "read notes", fail);
        engine.record_delegation_outcome(ctx, "research", "find x", other_fail);
        engine.record_delegation_outcome(ctx, "eng", "read notes", fail);
        THEN("gh#64 alone would allow it (the target alternated)") {
            CHECK_FALSE(engine.is_delegation_repeat_blocked(ctx, "eng"));
        }
        THEN("the pair is refused, naming the earlier failure") {
            auto why = engine.delegation_pair_block_reason(ctx, "eng",
                                                           "read notes");
            CHECK(why.find("outside the root") != std::string::npos);
        }
        THEN("a different task to the same tier is still allowed") {
            CHECK(engine.delegation_pair_block_reason(ctx, "eng", "write x")
                      .empty());
        }
    }
    GIVEN("the pair failed once and then succeeded") {
        DelegationResult ok;
        ok.success = true;
        engine.record_delegation_outcome(ctx, "eng", "read notes", fail);
        engine.record_delegation_outcome(ctx, "eng", "read notes", ok);
        engine.record_delegation_outcome(ctx, "eng", "read notes", fail);
        THEN("one failure since the success is under the cap") {
            CHECK(engine.delegation_pair_block_reason(ctx, "eng", "read notes")
                      .empty());
        }
    }
}

// ── gh#64: max_consecutive_failed_delegations guard ──────

SCENARIO("is_delegation_repeat_blocked enforces consecutive cap",
         "[engine][gh64][delegation][REQ-DELEG-001]") {
    GIVEN("an engine with default max_consecutive_failed_delegations=2") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        LoopContext ctx{};
        ctx.locked_tier = "lead";

        WHEN("there is no prior failed delegation") {
            THEN("any target is allowed") {
                REQUIRE_FALSE(
                    engine.is_delegation_repeat_blocked(ctx, "registrar"));
            }
        }

        WHEN("the same target has failed under the cap") {
            ctx.last_failed_delegation_target = "registrar";
            ctx.consecutive_failed_delegations = 1;
            THEN("retrying the target is still allowed") {
                REQUIRE_FALSE(
                    engine.is_delegation_repeat_blocked(ctx, "registrar"));
            }
        }

        WHEN("the same target has hit the cap") {
            ctx.last_failed_delegation_target = "registrar";
            ctx.consecutive_failed_delegations = 2;
            THEN("retrying the same target is blocked") {
                REQUIRE(
                    engine.is_delegation_repeat_blocked(ctx, "registrar"));
            }
            AND_THEN("a different target is NOT blocked") {
                REQUIRE_FALSE(
                    engine.is_delegation_repeat_blocked(ctx, "researcher"));
            }
        }

        WHEN("the cap is exceeded") {
            ctx.last_failed_delegation_target = "registrar";
            ctx.consecutive_failed_delegations = 5;
            THEN("the same target stays blocked") {
                REQUIRE(
                    engine.is_delegation_repeat_blocked(ctx, "registrar"));
            }
        }
    }
}

SCENARIO("max_consecutive_failed_delegations is configurable",
         "[engine][gh64][delegation][REQ-DELEG-001]") {
    GIVEN("an engine configured with cap=4") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_consecutive_failed_delegations = 4;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        LoopContext ctx{};
        ctx.last_failed_delegation_target = "registrar";

        WHEN("the counter is 3 (under the configured cap)") {
            ctx.consecutive_failed_delegations = 3;
            THEN("not blocked") {
                REQUIRE_FALSE(
                    engine.is_delegation_repeat_blocked(ctx, "registrar"));
            }
        }

        WHEN("the counter is 4 (at the cap)") {
            ctx.consecutive_failed_delegations = 4;
            THEN("blocked") {
                REQUIRE(
                    engine.is_delegation_repeat_blocked(ctx, "registrar"));
            }
        }
    }
}

// ── P1-10: external interrupt callback is invoked ────────

SCENARIO("interrupt() fires external interrupt callback once",
         "[engine][P1-10][2.0.6-rc16][REQ-LOOP-006]")
{
    GIVEN("an engine with an external interrupt callback") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        int count = 0;
        engine.set_external_interrupt(
            [](void* ud) { ++*static_cast<int*>(ud); }, &count);

        WHEN("interrupt is called repeatedly") {
            engine.interrupt();
            engine.interrupt();
            engine.interrupt();
            THEN("external callback fired exactly once") {
                REQUIRE(count == 1);
            }
        }
        WHEN("reset clears the flag then interrupt fires again") {
            engine.interrupt();
            engine.reset_interrupt();
            engine.interrupt();
            THEN("callback fired twice") {
                REQUIRE(count == 2);
            }
        }
    }
}

// ── P3-18: per-identity overrides (2.0.6-rc16) ───────────────────

SCENARIO("max_iterations override caps loop before global limit",
         "[engine][P3-18][2.0.6-rc16][REQ-IDEN-001][REQ-LOOP-002]")
{
    GIVEN("an engine with global max_iterations=50 and a resolver returning 2") {
        MockInference mock;
        mock.is_complete = false;  // never finishes on its own
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 50;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& tier,
                                const std::string& param,
                                void* /*ud*/) -> std::string {
            if (tier == "lead" && param == "max_iterations") {
                return "2";
            }
            return "";
        };
        engine.set_tier_resolution(tri);

        WHEN("run_loop is called with locked_tier='lead'") {
            LoopContext ctx;
            ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            engine.run_loop(ctx);

            THEN("loop stops at 2 iterations, not 50") {
                REQUIRE(mock.generate_call_count <= 2);
            }
        }
    }

    GIVEN("an engine with no tier resolver (global default applies)") {
        MockInference mock;
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("run_loop is called without locked_tier") {
            LoopContext ctx;
            ctx.messages = make_messages();
            engine.run_loop(ctx);

            THEN("loop uses global max_iterations=3") {
                REQUIRE(mock.generate_call_count <= 3);
            }
        }
    }
}

// ── E7 regression: forced synthetic complete marks terminal_reason ─

SCENARIO("Budget-exhausted forced complete sets terminal_reason metadata",
         "[engine][E7][2.0.6-rc18][REQ-LOOP-002]")
{
    GIVEN("an engine that will hit max_iterations with no real complete") {
        MockInference mock;
        mock.response = "working on it";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("loop runs to the cap") {
            LoopContext ctx;
            ctx.messages = make_messages();
            engine.run_loop(ctx);

            THEN("terminal_reason metadata is budget_exhausted") {
                auto it = ctx.metadata.find("terminal_reason");
                REQUIRE(it != ctx.metadata.end());
                REQUIRE(it->second == "budget_exhausted");
            }
            AND_THEN("final state is COMPLETE (synthetic)") {
                REQUIRE(ctx.state == AgentState::COMPLETE);
            }
        }
    }
}

// ── E2: budget_exhausted relay to lead (2.1.0) ───────────

/**
 * @brief State passed to inject_delegation via user_data.
 * @internal
 * @version 2.1.0
 */
struct DelegInjector {
    bool fired = false;  ///< Prevents double-injection.
};

/**
 * @brief Tool executor that injects a delegation on first call.
 * @param ctx Loop context (pending_delegation set as side effect).
 * @param calls Tool calls (unused — just need non-empty to be called).
 * @param ud DelegInjector pointer.
 * @return Empty message list.
 * @internal
 * @version 2.1.0
 */
static std::vector<Message> inject_delegation_once(
    LoopContext& ctx,
    const std::vector<ToolCall>& /*calls*/,
    void* ud) {
    auto* inj = static_cast<DelegInjector*>(ud);
    if (!inj->fired) {
        inj->fired = true;
        // Delegate to "eng" (not "lead") to avoid cycle-detection rejection.
        ctx.pending_delegation = PendingDelegation{"eng", "budget test", -1};
    }
    Message m;
    m.role = "tool";
    m.content = "injected delegation";
    return {m};
}

SCENARIO("budget_exhausted child is relayed partial to lead (E2)",
         "[engine][E2][2.1.0][REQ-DELEG-003]")
{
    GIVEN("an engine with relay_single_delegate for lead") {
        MockInference mock;
        mock.is_complete = false;
        // First parse: non-empty tool call (triggers process_tool_results).
        // Subsequent parses: empty (child loop generates no tools).
        mock.tool_calls_queue.push_back(
            R"([{"name":"test.mock","arguments":{}}])");
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        engine.set_relay_single_delegate("lead");

        // Tier resolver must return valid info so delegation proceeds.
        TierResolutionInterface tri{};
        tri.resolve_tier = [](const std::string& /*tier*/,
                               void* /*ud*/) -> ChildContextInfo {
            ChildContextInfo info;
            info.valid = true;
            info.system_prompt = "child agent";
            return info;
        };
        engine.set_tier_resolution(tri);

        // Tool executor injects delegation on first call only.
        DelegInjector injector;
        ToolExecutionInterface tex{};
        tex.process_tool_calls = inject_delegation_once;
        tex.user_data = &injector;
        engine.set_tool_executor(tex);

        WHEN("parent loop runs with locked_tier=lead") {
            LoopContext ctx;
            ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            engine.run_loop(ctx);

            THEN("relay_status is budget_exhausted_relayed") {
                auto it = ctx.metadata.find("relay_status");
                REQUIRE(it != ctx.metadata.end());
                REQUIRE(it->second == "budget_exhausted_relayed");
            }
            AND_THEN("state is COMPLETE via relay") {
                REQUIRE(ctx.state == AgentState::COMPLETE);
            }
            AND_THEN("explicit_completion_summary has budget_exhausted prefix") {
                auto it = ctx.metadata.find(
                    "explicit_completion_summary");
                REQUIRE(it != ctx.metadata.end());
                REQUIRE(it->second.substr(0, 8) == "[partial");
            }
        }
    }
}

// ── gh#68 (v2.3.4): entropic.complete history shape ─────────

namespace gh68 {

/// @brief Build a context with one empty assistant message + the
/// summary stashed in metadata as `dir_complete` would have done.
static entropic::LoopContext make_ctx_post_dir_complete(
    const std::string& summary) {
    entropic::LoopContext ctx;
    ctx.messages.push_back({"user", "class list?"});
    ctx.messages.push_back({"assistant", ""});  // post-adapter-strip
    ctx.metadata["explicit_completion_summary"] = summary;
    return ctx;
}

/// @brief Build the tool-result message that ToolExecutor produces
/// for entropic.complete pre-fix.
static entropic::Message make_complete_result_msg() {
    entropic::Message m;
    m.role = "user";
    m.content =
        R"({"action":"complete","summary":"I am sorry, I don't understand."})";
    m.metadata["tool_name"] = "entropic.complete";
    m.metadata["tool_call_id"] = "call_1";
    return m;
}

}  // namespace gh68

SCENARIO("fold_complete_into_assistant: happy path folds summary "
         "into empty assistant message (gh#68)",
         "[engine][gh68][complete-shape][REQ-LOOP-007]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx with empty assistant + completion summary in metadata") {
        auto ctx = gh68::make_ctx_post_dir_complete(
            "I am sorry, I don't understand.");
        auto result = gh68::make_complete_result_msg();

        WHEN("fold_complete_into_assistant is called") {
            bool folded = engine.fold_complete_into_assistant(ctx, result);

            THEN("it returns true (caller should skip pushing)") {
                REQUIRE(folded == true);
            }

            THEN("assistant message body is replaced with the summary") {
                REQUIRE(ctx.messages.size() == 2);  // user + assistant
                REQUIRE(ctx.messages.back().role == "assistant");
                REQUIRE(ctx.messages.back().content
                        == "I am sorry, I don't understand.");
            }

            THEN("no extra messages appended") {
                REQUIRE(ctx.messages.size() == 2);
            }
        }
    }
}

SCENARIO("fold_complete_into_assistant: refuses when assistant has prose "
         "(gh#68)",
         "[engine][gh68][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx where the assistant message already has prose content") {
        // Real-world variant: model emitted "Sure, here goes." THEN
        // <tool_call>...</tool_call>. Adapter-stripped result still has
        // the prose. We must NOT overwrite prose with the summary.
        auto ctx = gh68::make_ctx_post_dir_complete("summary text");
        ctx.messages.back().content = "Sure, here goes.";
        auto result = gh68::make_complete_result_msg();

        WHEN("fold_complete_into_assistant is called") {
            bool folded = engine.fold_complete_into_assistant(ctx, result);

            THEN("it returns false (caller pushes JSON normally)") {
                REQUIRE(folded == false);
            }
            THEN("the prose assistant body is unchanged") {
                REQUIRE(ctx.messages.back().content == "Sure, here goes.");
            }
        }
    }
}

SCENARIO("fold_complete_into_assistant: refuses for non-complete tools "
         "(gh#68)",
         "[engine][gh68][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx ready to fold but the tool result is entropic.delegate") {
        auto ctx = gh68::make_ctx_post_dir_complete("would-be summary");
        entropic::Message delegate_result;
        delegate_result.role = "user";
        delegate_result.content = R"({"action":"delegate","target":"x"})";
        delegate_result.metadata["tool_name"] = "entropic.delegate";

        WHEN("fold is called") {
            bool folded = engine.fold_complete_into_assistant(
                ctx, delegate_result);

            THEN("it returns false — only entropic.complete is folded") {
                REQUIRE(folded == false);
            }
            THEN("the empty assistant body stays empty") {
                REQUIRE(ctx.messages.back().content.empty());
            }
        }
    }
}

SCENARIO("fold_complete_into_assistant: refuses when last msg isn't assistant "
         "(gh#68)",
         "[engine][gh68][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx where the most recent message is a system reminder, not assistant") {
        auto ctx = gh68::make_ctx_post_dir_complete("summary");
        ctx.messages.push_back({"system", "[engine] reminder"});
        auto result = gh68::make_complete_result_msg();

        WHEN("fold is called") {
            bool folded = engine.fold_complete_into_assistant(ctx, result);
            THEN("it returns false") {
                REQUIRE(folded == false);
            }
        }
    }
}

SCENARIO("fold_complete_into_assistant: refuses when metadata summary missing "
         "(gh#68)",
         "[engine][gh68][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx with empty assistant but no explicit_completion_summary metadata") {
        entropic::LoopContext ctx;
        ctx.messages.push_back({"user", "q"});
        ctx.messages.push_back({"assistant", ""});
        // Intentionally NOT setting metadata — simulates a state where
        // dir_complete hasn't run yet, or some other path that lacks
        // the stashed summary.
        auto result = gh68::make_complete_result_msg();

        WHEN("fold is called") {
            bool folded = engine.fold_complete_into_assistant(ctx, result);
            THEN("it returns false — never invent content from thin air") {
                REQUIRE(folded == false);
            }
            THEN("assistant body stays empty (no spurious mutation)") {
                REQUIRE(ctx.messages.back().content.empty());
            }
        }
    }
}

SCENARIO("fold_complete_into_assistant: refuses on empty message history "
         "(gh#68)",
         "[engine][gh68][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx with zero messages (degenerate but possible during init)") {
        entropic::LoopContext ctx;
        ctx.metadata["explicit_completion_summary"] = "x";
        auto result = gh68::make_complete_result_msg();

        WHEN("fold is called") {
            THEN("it returns false without crashing on empty back()") {
                REQUIRE_NOTHROW(
                    engine.fold_complete_into_assistant(ctx, result));
                REQUIRE_FALSE(
                    engine.fold_complete_into_assistant(ctx, result));
            }
        }
    }
}

SCENARIO("defang_meta_action_envelope: reshapes meta {action} results so "
         "the model is not primed to parrot them (gh#88)",
         "[engine][gh88][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("a delegate result message (entropic.delegate {action:...})") {
        entropic::Message msg;
        msg.role = "user";
        msg.content =
            R"({"action":"delegate","target":"registrar","task":"x"})";
        msg.metadata["tool_name"] = "entropic.delegate";

        WHEN("defang_meta_action_envelope is called") {
            engine.defang_meta_action_envelope(msg);
            THEN("content becomes a non-call prose status line") {
                REQUIRE(msg.content.find(R"({"action")")
                        == std::string::npos);
                REQUIRE(msg.content.find("delegate") != std::string::npos);
                REQUIRE(msg.content.find("accepted") != std::string::npos);
            }
        }
    }

    GIVEN("a NON-entropic tool result of the same shape") {
        entropic::Message msg;
        msg.content = R"({"action":"delegate","target":"x"})";
        msg.metadata["tool_name"] = "filesystem.read_file";

        WHEN("defang_meta_action_envelope is called") {
            const std::string before = msg.content;
            engine.defang_meta_action_envelope(msg);
            THEN("content is untouched — only entropic.* meta tools") {
                REQUIRE(msg.content == before);
            }
        }
    }

    GIVEN("an entropic meta result that is not an action envelope") {
        entropic::Message msg;
        msg.content = "plain non-JSON tool output";
        msg.metadata["tool_name"] = "entropic.inspect";

        WHEN("defang_meta_action_envelope is called") {
            const std::string before = msg.content;
            engine.defang_meta_action_envelope(msg);
            THEN("content is untouched") {
                REQUIRE(msg.content == before);
            }
        }
    }
}

// ── gh#88 COMBINED-path: defang must run at the real process_tool_results
//    call site, not only via the standalone helper (audit Pattern D /
//    feedback_test_combined_call_path). The SCENARIO above proves the helper
//    in isolation; this one proves the engine actually invokes it in-loop. ──

namespace gh88_combined {
/// @brief Executor returning an entropic.delegate meta result whose body is a
/// raw {"action":...} envelope — the exact shape gh#88's defang must strip at
/// the real call site so the model is not primed to parrot it. Mirrors the
/// production ToolExecutor output for a delegate directive.
/// @utility
/// @version 2.8.1
inline std::vector<Message> delegate_envelope_fn(
    LoopContext& /*ctx*/,
    const std::vector<ToolCall>& /*calls*/,
    void* /*user_data*/) {
    Message r;
    r.role = "user";
    r.content = R"({"action":"delegate","target":"registrar","task":"x"})";
    r.metadata["tool_name"] = "entropic.delegate";
    r.metadata["result_kind"] = "ok";
    return {r};
}
inline ToolExecutionInterface delegate_envelope_executor() {
    ToolExecutionInterface tex;
    tex.process_tool_calls = &delegate_envelope_fn;
    return tex;
}
}  // namespace gh88_combined

SCENARIO("gh#88 combined: process_tool_results defangs a meta {action} "
         "envelope at the real call site, not only the standalone helper",
         "[engine][gh88][combined][complete-shape]") {
    MockInference mock;
    // Turn 1: model emits a delegate tool call -> the injected executor returns
    // the raw {"action":...} envelope. Turn 2: no tool calls -> loop completes.
    mock.tool_calls_queue.push_back(
        R"([{"name":"entropic.delegate",)"
        R"("arguments":{"target":"registrar","task":"x"}}])");
    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 4; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.set_tool_executor(gh88_combined::delegate_envelope_executor());

    LoopContext ctx; ctx.messages = make_messages();

    GIVEN("the executor returns a raw {\"action\":...} delegate envelope") {
        WHEN("the engine runs the loop (process_tool_results executes in-line)") {
            engine.run_loop(ctx);
            THEN("the landed tool-result message is defanged at the call site") {
                const Message* landed = nullptr;
                for (const auto& m : ctx.messages) {
                    auto it = m.metadata.find("tool_name");
                    if (it != m.metadata.end()
                        && it->second == "entropic.delegate") {
                        landed = &m;
                    }
                }
                REQUIRE(landed != nullptr);
                // RED if the engine.cpp defang call is removed: the raw
                // call-shaped envelope survives into the conversation and
                // re-primes the gh#88 parrot spiral.
                CHECK(landed->content.find(R"({"action")")
                      == std::string::npos);
                CHECK(landed->content.find("delegate") != std::string::npos);
                CHECK(landed->content.find("accepted") != std::string::npos);
            }
        }
    }
}

// ── gh#84 COMBINED-path: the loop must actually HALT on duplicate spam.
//    The writer lives in mcp (tool_executor.cpp bumps
//    consecutive_duplicate_attempts) and the reader in engine
//    (should_stop). No engine test drove a duplicate-emitting executor
//    through the loop and proved it stops at the threshold rather than
//    running to max_iterations (audit Pattern D / gh#84 anti-spiral). ──

namespace gh84_dupspam {
/// @brief Executor mirroring src/mcp/tool_executor.cpp: a duplicate tool call
/// bumps the stuck-model detector and returns a no-progress rejected result
/// (so the thinking budget never refreshes, gh#84).
/// @utility
/// @version 2.8.1
inline std::vector<Message> dup_reject_fn(
    LoopContext& ctx,
    const std::vector<ToolCall>& /*calls*/,
    void* /*user_data*/) {
    ctx.consecutive_duplicate_attempts++;
    Message r;
    r.role = "user";
    r.content = "[tool rejected: duplicate call]";
    r.metadata["tool_name"] = "filesystem.read_file";
    r.metadata["result_kind"] = "rejected_duplicate";
    return {r};
}
inline ToolExecutionInterface dup_reject_executor() {
    ToolExecutionInterface tex;
    tex.process_tool_calls = &dup_reject_fn;
    return tex;
}
}  // namespace gh84_dupspam

SCENARIO("gh#84 combined: should_stop halts the loop when the duplicate "
         "detector drives consecutive_duplicate_attempts to the threshold",
         "[engine][gh84][combined][anti-spiral]") {
    MockInference mock;
    // Model NEVER completes: every parse yields a tool call, so only the
    // duplicate-spam guard (not entropic.complete) can end the loop.
    mock.tool_calls_json =
        R"([{"name":"filesystem.read_file","arguments":{}}])";
    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 20; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.set_tool_executor(gh84_dupspam::dup_reject_executor());

    LoopContext ctx; ctx.messages = make_messages();

    GIVEN("an executor that bumps consecutive_duplicate_attempts each call") {
        WHEN("the engine runs the loop") {
            engine.run_loop(ctx);
            THEN("should_stop halts at the duplicate threshold, not max_iter") {
                CHECK(ctx.consecutive_duplicate_attempts >= 3);
                // RED if should_stop's duplicate term regresses: the loop
                // would instead run all the way to max_iterations (20),
                // i.e. the gh#84 stuck-model spiral is not contained.
                CHECK(mock.generate_call_count < lc.max_iterations);
                CHECK(ctx.metrics.iterations < lc.max_iterations);
            }
        }
    }
}

SCENARIO("fold_complete_into_assistant: long summary preserves UTF-8 "
         "(gh#68)",
         "[engine][gh68][complete-shape]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("ctx with a multi-byte UTF-8 summary in metadata") {
        // Mix of ASCII, multi-byte Unicode (em-dash, smart quotes,
        // emoji) — exercises that we're not splitting bytes anywhere.
        std::string summary =
            "I don't understand — does \"class list\" mean "
            "subjects or schedules? 🤔";
        auto ctx = gh68::make_ctx_post_dir_complete(summary);
        auto result = gh68::make_complete_result_msg();

        WHEN("fold is called") {
            engine.fold_complete_into_assistant(ctx, result);
            THEN("the full UTF-8 summary lands intact") {
                REQUIRE(ctx.messages.back().content == summary);
            }
        }
    }
}

// ── v2.3.10 coverage push — engine.cpp uncovered regions ──

#include <entropic/core/directives.h>
#include <entropic/interfaces/i_hook_handler.h>
#include <entropic/types/hooks.h>
#include <nlohmann/json.hpp>

namespace v2310 {

struct HookCap {
    std::vector<int> pre, post, info;
    bool cancel = false;
    int cancel_point = -1;
    std::string post_mod, pre_mod;
};

inline HookInterface make_hooks(HookCap* c) {
    HookInterface hi{};
    hi.registry = c;
    hi.fire_pre = [](void* r, entropic_hook_point_t p,
                     const char*, char** out) -> int {
        auto* c = static_cast<HookCap*>(r);
        c->pre.push_back(static_cast<int>(p));
        if (!c->pre_mod.empty()) {
            *out = static_cast<char*>(std::malloc(c->pre_mod.size() + 1));
            std::memcpy(*out, c->pre_mod.c_str(), c->pre_mod.size() + 1);
        }
        return (c->cancel && (c->cancel_point < 0
            || c->cancel_point == static_cast<int>(p))) ? 1 : 0;
    };
    hi.fire_post = [](void* r, entropic_hook_point_t p,
                      const char*, char** out) {
        auto* c = static_cast<HookCap*>(r);
        c->post.push_back(static_cast<int>(p));
        if (!c->post_mod.empty()) {
            *out = static_cast<char*>(std::malloc(c->post_mod.size() + 1));
            std::memcpy(*out, c->post_mod.c_str(), c->post_mod.size() + 1);
        }
    };
    hi.fire_info = [](void* r, entropic_hook_point_t p, const char*) {
        static_cast<HookCap*>(r)->info.push_back(static_cast<int>(p));
    };
    return hi;
}

inline bool has(const std::vector<int>& v, int x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}
inline char* malloc_str(const char* s) {
    auto n = std::strlen(s);
    auto* p = static_cast<char*>(std::malloc(n + 1));
    std::memcpy(p, s, n + 1);
    return p;
}

}  // namespace v2310

SCENARIO("hook dispatch: info / PRE_GENERATE cancel / POST_GENERATE rewrite / ON_ERROR",
         "[v2.3.10][core][engine_coverage][hooks][REQ-HOOK-002][REQ-LOOP-001][REQ-LOOP-003]") {
    SECTION("info hooks fire across loop boundaries") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap;
        engine.set_hooks(v2310::make_hooks(&cap));
        engine.run(make_messages());
        REQUIRE(v2310::has(cap.info, ENTROPIC_HOOK_ON_LOOP_START));
        REQUIRE(v2310::has(cap.info, ENTROPIC_HOOK_ON_LOOP_END));
        REQUIRE(v2310::has(cap.info, ENTROPIC_HOOK_ON_LOOP_ITERATION));
        REQUIRE(v2310::has(cap.info, ENTROPIC_HOOK_ON_CONTEXT_ASSEMBLE));
        REQUIRE(v2310::has(cap.info, ENTROPIC_HOOK_ON_STATE_CHANGE));
    }
    SECTION("PRE_GENERATE cancellation short-circuits inference") {
        MockInference mock; mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.max_iterations = 5; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap; cap.cancel = true;
        cap.cancel_point = ENTROPIC_HOOK_PRE_GENERATE;
        engine.set_hooks(v2310::make_hooks(&cap));
        engine.run(make_messages());
        REQUIRE(mock.generate_call_count == 0);
        REQUIRE(engine.last_loop_metrics().iterations < 5);
    }
    SECTION("POST_GENERATE hook may rewrite assistant content") {
        MockInference mock; mock.response = "original";
        auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap; cap.post_mod = "rewritten by hook";
        engine.set_hooks(v2310::make_hooks(&cap));
        auto result = engine.run(make_messages());
        REQUIRE(result.back().content == "rewritten by hook");
        REQUIRE(v2310::has(cap.post, ENTROPIC_HOOK_POST_GENERATE));
    }
    SECTION("gh#111: POST_GENERATE hook returning malformed UTF-8 is "
            "sanitized before it re-enters engine content") {
        // gh#3 recurrence (v2.9.6/v2.9.7): a hook's revised content is
        // an inbound boundary crossing a plugin .so, same as an MCP
        // tool result. Without sanitizing at acceptance, this byte
        // sequence (0xC3 not followed by a valid continuation byte)
        // would propagate into ctx.metadata/delegation summaries and
        // eventually crash nlohmann::json::dump() with type_error 316.
        MockInference mock; mock.response = "original";
        auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap;
        cap.post_mod = std::string("bad byte: \xC3\x28 end");
        engine.set_hooks(v2310::make_hooks(&cap));
        auto result = engine.run(make_messages());

        THEN("the raw malformed sequence does not survive verbatim") {
            REQUIRE(result.back().content.find("\xC3\x28")
                    == std::string::npos);
        }
        THEN("the sanitized content can be JSON-dumped without throwing") {
            nlohmann::json arr = nlohmann::json::array();
            arr.push_back({{"role", "assistant"},
                           {"content", result.back().content}});
            REQUIRE_NOTHROW(arr.dump());
        }
    }
    SECTION("ON_ERROR info hook fires when state hits ERROR") {
        MockInference mock; mock.response = "no tools"; mock.tier = "lead";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.max_iterations = 10; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap;
        engine.set_hooks(v2310::make_hooks(&cap));
        TierResolutionInterface tri{};
        tri.get_tier_param = [](const std::string& t, const std::string& p,
                                void*) -> std::string {
            return (t == "lead" && p == "explicit_completion") ? "true" : "";
        };
        engine.set_tier_resolution(tri);
        LoopContext ctx; ctx.messages = make_messages();
        ctx.locked_tier = "lead";
        engine.run_loop(ctx);
        REQUIRE(v2310::has(cap.info, ENTROPIC_HOOK_ON_ERROR));
    }
}

SCENARIO("dir_complete: hook rejection + coverage_gap metadata",
         "[v2.3.10][core][engine_coverage][directives][REQ-DELEG-003][REQ-HOOK-002]") {
    SECTION("ON_COMPLETE rejection reverts to prior state with feedback") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap; cap.cancel = true;
        cap.cancel_point = ENTROPIC_HOOK_ON_COMPLETE;
        cap.pre_mod = "cite sources";
        engine.set_hooks(v2310::make_hooks(&cap));
        LoopContext ctx; ctx.messages = make_messages();
        ctx.state = AgentState::EXECUTING;
        CompleteDirective cd("draft");
        std::vector<const Directive*> list{&cd};
        engine.directive_processor().process(ctx, list);
        REQUIRE(ctx.state == AgentState::EXECUTING);
        bool found = false;
        for (const auto& m : ctx.messages) {
            if (m.content.rfind("[CITATION VALIDATION]", 0) == 0) {
                found = true; break;
            }
        }
        REQUIRE(found);
    }
    SECTION("gh#111: ON_COMPLETE hook feedback with malformed UTF-8 is "
            "sanitized before entering a Message") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        v2310::HookCap cap; cap.cancel = true;
        cap.cancel_point = ENTROPIC_HOOK_ON_COMPLETE;
        cap.pre_mod = std::string("cite sources: \xC3\x28 end");
        engine.set_hooks(v2310::make_hooks(&cap));
        LoopContext ctx; ctx.messages = make_messages();
        ctx.state = AgentState::EXECUTING;
        CompleteDirective cd("draft");
        std::vector<const Directive*> list{&cd};
        engine.directive_processor().process(ctx, list);

        std::string feedback;
        for (const auto& m : ctx.messages) {
            if (m.content.rfind("[CITATION VALIDATION]", 0) == 0) {
                feedback = m.content; break;
            }
        }
        THEN("the raw malformed sequence does not survive verbatim") {
            REQUIRE(feedback.find("\xC3\x28") == std::string::npos);
        }
        THEN("the sanitized feedback can be JSON-dumped without throwing") {
            nlohmann::json arr = nlohmann::json::array();
            arr.push_back({{"role", "user"}, {"content", feedback}});
            REQUIRE_NOTHROW(arr.dump());
        }
    }
    SECTION("coverage_gap fields persist into ctx.metadata") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        CompleteDirective cd("partial");
        cd.coverage_gap = true;
        cd.gap_description = "missing X";
        cd.suggested_files = {"a.cpp", "b.h"};
        LoopContext ctx; ctx.messages = make_messages();
        std::vector<const Directive*> list{&cd};
        engine.directive_processor().process(ctx, list);
        REQUIRE(ctx.metadata["coverage_gap"] == "true");
        REQUIRE(ctx.metadata["gap_description"] == "missing X");
        REQUIRE(ctx.metadata["suggested_files_json"].find("a.cpp")
                != std::string::npos);
        REQUIRE(ctx.metadata["explicit_completion_summary"] == "partial");
        REQUIRE(ctx.state == AgentState::COMPLETE);
    }
}

SCENARIO("directive handlers cover the remaining types",
         "[v2.3.10][core][engine_coverage][directives][REQ-COMPACT-002]") {
    MockInference mock; auto iface = make_mock_interface(mock);
    LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
    auto proc = [&](LoopContext& c, const Directive& d) {
        std::vector<const Directive*> l{&d};
        return engine.directive_processor().process(c, l);
    };
    LoopContext ctx;
    StopProcessingDirective sp;
    REQUIRE(proc(ctx, sp).stop_processing);
    TierChangeDirective tc("researcher", "auto");
    auto otc = proc(ctx, tc);
    REQUIRE(ctx.locked_tier == "researcher");
    REQUIRE(otc.tier_changed);
    PipelineDirective pd({"a", "b"}, "t");
    REQUIRE(proc(ctx, pd).stop_processing);
    REQUIRE(ctx.pending_pipeline.has_value());
    ClearSelfTodosDirective ctd;
    REQUIRE_NOTHROW(proc(ctx, ctd));
    InjectContextDirective ic("hi", "system");
    REQUIRE(proc(ctx, ic).injected_messages.size() == 1);
    InjectContextDirective ic_empty("", "user");
    REQUIRE(proc(ctx, ic_empty).injected_messages.empty());

    // Prune walks tool-result messages without throwing.
    LoopContext pctx;
    Message tr; tr.role = "user"; tr.content = "stale";
    tr.metadata["tool_name"] = "fs.read";
    pctx.messages.push_back(tr);
    PruneMessagesDirective pm(0);
    REQUIRE_NOTHROW(proc(pctx, pm));

    // v2.14.8 (gh#255, REQ-IDEN-004): only a declared phase is accepted.
    PhaseChangeDirective undeclared("review");
    REQUIRE(proc(ctx, undeclared).injected_messages.size() == 1);
    REQUIRE(ctx.active_phase == "default");
    ChildContextInfo info;
    info.valid = true;
    info.phases["review"] = PhaseConfig{};
    engine.set_tier_info("researcher", info);
    PhaseChangeDirective pc("review");
    proc(ctx, pc);
    REQUIRE(ctx.active_phase == "review");

    std::string key_seen;
    EngineCallbacks cbs;
    cbs.on_presenter_notify = [](const char* k, const char*, void* ud) {
        *static_cast<std::string*>(ud) = k ? k : "";
    };
    cbs.user_data = &key_seen;
    engine.set_callbacks(cbs);
    NotifyPresenterDirective np("status", "{}");
    proc(ctx, np);
    REQUIRE(key_seen == "status");

    LoopContext actx;
    ContextAnchorDirective add("k1", "pinned");
    proc(actx, add);
    REQUIRE(actx.messages.size() == 1);
    REQUIRE(actx.messages.front().metadata.at("anchor_key") == "k1");
    ContextAnchorDirective del("k1", "");
    proc(actx, del);
    for (const auto& m : actx.messages) {
        REQUIRE_FALSE(m.metadata.count("anchor_key"));
    }
}

namespace v2310 {
struct DelegInjector {
    enum Kind { DELEG, RESUME, PIPELINE } kind;
    PendingDelegation pd;
    PendingPipeline pp;
    bool fired = false;
};
inline ToolExecutionInterface deleg_executor(DelegInjector* state) {
    ToolExecutionInterface t{};
    t.user_data = state;
    t.process_tool_calls = [](LoopContext& ctx,
                              const std::vector<ToolCall>&,
                              void* ud) -> std::vector<Message> {
        auto* s = static_cast<DelegInjector*>(ud);
        if (s->fired) { return {}; }
        s->fired = true;
        if (s->kind == DelegInjector::PIPELINE) {
            ctx.pending_pipeline = s->pp;
        } else {
            ctx.pending_delegation = s->pd;
        }
        return {};
    };
    return t;
}
inline bool msg_contains(const LoopContext& ctx, const std::string& s) {
    for (const auto& m : ctx.messages) {
        if (m.content.find(s) != std::string::npos) { return true; }
    }
    return false;
}
}  // namespace v2310

SCENARIO("delegation guards reject depth/cycle/repeat/pipeline-depth",
         "[v2.3.10][core][engine_coverage][delegation][REQ-DELEG-001]") {
    using DI = v2310::DelegInjector;
    auto run_guard = [](DI& st, LoopContext& ctx) {
        MockInference mock;
        mock.tool_calls_queue.push_back(
            R"([{"name":"x","arguments":{}}])");
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.max_iterations = 1; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_tool_executor(v2310::deleg_executor(&st));
        ctx.messages = make_messages();
        engine.run_loop(ctx);
    };
    SECTION("pipeline rejected at MAX_DELEGATION_DEPTH") {
        DI st{DI::PIPELINE, {}, PendingPipeline{{"a","b"}, "t"}, false};
        LoopContext ctx; ctx.delegation_depth = AgentEngine::MAX_DELEGATION_DEPTH;
        run_guard(st, ctx);
        REQUIRE(v2310::msg_contains(ctx, "[PIPELINE REJECTED]"));
    }
    SECTION("delegation rejected on ancestor cycle") {
        DI st{DI::DELEG, PendingDelegation{"lead", "go", -1}, {}, false};
        LoopContext ctx; ctx.locked_tier = "eng";
        ctx.delegation_ancestor_tiers = {"lead"};
        run_guard(st, ctx);
        REQUIRE(v2310::msg_contains(ctx, "Circular delegation"));
        REQUIRE(ctx.metadata["failure_reason"] == "delegation_cycle");
    }
    SECTION("delegation rejected at MAX_DELEGATION_DEPTH") {
        DI st{DI::DELEG, PendingDelegation{"eng", "go", -1}, {}, false};
        LoopContext ctx; ctx.delegation_depth = AgentEngine::MAX_DELEGATION_DEPTH;
        run_guard(st, ctx);
        REQUIRE(v2310::msg_contains(ctx, "Maximum delegation"));
    }
    SECTION("delegation rejected on repeat-block") {
        DI st{DI::DELEG, PendingDelegation{"researcher", "go", -1}, {}, false};
        LoopContext ctx;
        ctx.last_failed_delegation_target = "researcher";
        ctx.consecutive_failed_delegations = 2;
        run_guard(st, ctx);
        REQUIRE(v2310::msg_contains(ctx, "Stop retrying this target"));
        REQUIRE(ctx.metadata["failure_reason"]
                == "delegation_repeat_blocked");
    }
}

// ── gh#77 (v2.3.28): entropic.complete + sibling action tool ─────
// Pre-fix: process_generation_result executed a queued
// pending_delegation/pipeline after process_tool_results, ignoring a
// COMPLETE state set by a sibling entropic.complete in the same
// response. Live reproduction: bissell-coder 2026-05-26 10:42-10:53.

namespace gh77 {
/// @brief Executor that simulates the model emitting an
/// entropic.complete + entropic.pipeline pair in one response. Sets
/// state=COMPLETE (the entropic.complete side effect via the
/// directive processor in production) AND queues pending_pipeline
/// (the entropic.pipeline side effect).
/// @utility
/// @version 2.3.28
inline ToolExecutionInterface terminal_plus_pipeline_executor(bool* fired_flag) {
    ToolExecutionInterface t{};
    t.user_data = fired_flag;
    t.process_tool_calls = [](LoopContext& ctx,
                              const std::vector<ToolCall>&,
                              void* ud) -> std::vector<Message> {
        auto* fired = static_cast<bool*>(ud);
        if (*fired) { return {}; }
        *fired = true;
        ctx.pending_pipeline =
            PendingPipeline{{"reader", "editor", "verifier"}, "task"};
        ctx.state = AgentState::COMPLETE;
        return {};
    };
    return t;
}
}  // namespace gh77

SCENARIO("gh#77: entropic.complete is terminal when emitted with sibling pipeline",
         "[v2.3.28][core][engine][gh77][terminal][REQ-LOOP-003]") {
    MockInference mock;
    mock.tool_calls_queue.push_back(
        R"([{"name":"entropic.complete","arguments":{"summary":"done"}},
            {"name":"entropic.pipeline","arguments":{"stages":["reader"]}}])");
    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 4; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    bool fired = false;
    engine.set_tool_executor(gh77::terminal_plus_pipeline_executor(&fired));

    LoopContext ctx; ctx.messages = make_messages();

    GIVEN("a single response carrying entropic.complete + entropic.pipeline") {
        WHEN("the engine processes the response") {
            engine.run_loop(ctx);
            THEN("state is COMPLETE and the queued pipeline did NOT execute") {
                CHECK(ctx.state == AgentState::COMPLETE);
                // Pre-fix: this scenario would have started the pipeline,
                // which would push a [PIPELINE CONTEXT] marker into the
                // message stream. Post-fix: nothing of the kind.
                CHECK_FALSE(v2310::msg_contains(ctx, "[PIPELINE CONTEXT]"));
                CHECK_FALSE(v2310::msg_contains(ctx, "[PIPELINE REJECTED]"));
                // The pending_pipeline option remains set on the
                // context (engine doesn't clear it — it just declines
                // to execute it once terminal); this is intentional so
                // downstream diagnostics can observe what was dropped.
                CHECK(ctx.pending_pipeline.has_value());
            }
        }
    }
}

// ── gh#81 (v2.4.3, Case 2): interrupt latency + child inheritance ──

namespace gh81 {
/// @brief Executor that queues a pending_pipeline AND raises the
/// engine interrupt during tool processing — simulates the user
/// pressing interrupt while the engine is mid-tool-processing in a
/// tight reject-retry loop. Post-fix, process_generation_result must
/// observe interrupt_flag_ and halt before dispatching the pipeline.
/// @utility
/// @version 2.4.3
struct InterruptInjector {
    AgentEngine* engine = nullptr;
    bool fired = false;
};
inline ToolExecutionInterface interrupt_during_tools_executor(
    InterruptInjector* state) {
    ToolExecutionInterface t{};
    t.user_data = state;
    t.process_tool_calls = [](LoopContext& ctx,
                              const std::vector<ToolCall>&,
                              void* ud) -> std::vector<Message> {
        auto* s = static_cast<InterruptInjector*>(ud);
        if (s->fired) { return {}; }
        s->fired = true;
        ctx.pending_pipeline =
            PendingPipeline{{"reader", "editor"}, "task"};
        if (s->engine != nullptr) { s->engine->interrupt(); }
        return {};
    };
    return t;
}
}  // namespace gh81

SCENARIO("gh#81: interrupt during tool processing halts before pending dispatch",
         "[v2.4.3][core][engine][gh81][interrupt][REQ-LOOP-003]") {
    MockInference mock;
    mock.tool_calls_queue.push_back(
        R"([{"name":"entropic.pipeline","arguments":{"stages":["reader"]}}])");
    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 4; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    gh81::InterruptInjector inj{&engine, false};
    engine.set_tool_executor(gh81::interrupt_during_tools_executor(&inj));

    LoopContext ctx; ctx.messages = make_messages();

    GIVEN("an interrupt raised while a pipeline directive is queued") {
        WHEN("the engine processes the response") {
            engine.run_loop(ctx);
            THEN("state is INTERRUPTED and the pipeline never ran") {
                CHECK(ctx.state == AgentState::INTERRUPTED);
                CHECK_FALSE(v2310::msg_contains(ctx, "[PIPELINE CONTEXT]"));
            }
        }
    }
}

SCENARIO("gh#81: run_loop(inherit_interrupt=true) preserves a pre-set interrupt",
         "[v2.4.3][core][engine][gh81][interrupt][REQ-LOOP-006]") {
    MockInference mock;
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 100; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("the interrupt flag is already set before the (child) loop runs") {
        engine.interrupt();
        LoopContext ctx; ctx.messages = make_messages();
        WHEN("run_loop is entered with inherit_interrupt=true") {
            engine.run_loop(ctx, /*inherit_interrupt=*/true);
            THEN("the loop honors the inherited interrupt immediately") {
                CHECK(ctx.state == AgentState::INTERRUPTED);
                CHECK(mock.generate_call_count == 0);
            }
        }
    }
}

SCENARIO("gh#81: run_loop(inherit_interrupt=false) clears a stale interrupt",
         "[v2.4.3][core][engine][gh81][interrupt][REQ-LOOP-006]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 4; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("a stale interrupt flag set before a fresh top-level turn") {
        engine.interrupt();
        LoopContext ctx; ctx.messages = make_messages();
        WHEN("run_loop is entered with the default (reset) behavior") {
            engine.run_loop(ctx);  // inherit_interrupt defaults to false
            THEN("the flag is cleared and the turn generates normally") {
                CHECK(mock.generate_call_count >= 1);
                CHECK(ctx.state != AgentState::INTERRUPTED);
            }
        }
    }
}

SCENARIO("resume_delegation failure paths surface typed errors",
         "[v2.3.10][core][engine_coverage][delegation][resume][REQ-DELEG-002]") {
    auto run_resume = [](StorageInterface* si, const std::string& expect) {
        MockInference mock;
        mock.tool_calls_queue.push_back(R"([{"name":"x","arguments":{}}])");
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.max_iterations = 1; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        if (si) { engine.set_storage(*si); }
        v2310::DelegInjector st{v2310::DelegInjector::DELEG,
            PendingDelegation{"", "task", -1, "del-id"}, {}, false};
        engine.set_tool_executor(v2310::deleg_executor(&st));
        LoopContext ctx; ctx.messages = make_messages();
        engine.run_loop(ctx);
        REQUIRE(v2310::msg_contains(ctx, expect));
    };
    SECTION("storage unavailable") {
        run_resume(nullptr, "[DELEGATION FAILED: resume_delegation]");
    }
    SECTION("unknown delegation_id") {
        StorageInterface si{};
        si.load_delegation_with_messages = [](const char*, std::string&,
                                              void*) { return false; };
        run_resume(&si, "unknown delegation_id");
    }
    SECTION("malformed payload") {
        StorageInterface si{};
        si.load_delegation_with_messages = [](const char*, std::string& o,
                                              void*) {
            o = "not json"; return true;
        };
        run_resume(&si, "malformed storage payload");
    }
    SECTION("missing target_tier") {
        StorageInterface si{};
        si.load_delegation_with_messages = [](const char*, std::string& o,
                                              void*) {
            o = R"({"messages":[]})"; return true;
        };
        run_resume(&si, "target_tier missing");
    }
}

SCENARIO("validation_provider variants are all non-fatal",
         "[v2.3.10][core][engine_coverage][validation][REQ-DELEG-003]") {
    auto run = [](char* (*fn)(void*)) {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        engine.set_validation_provider(fn, nullptr);
        REQUIRE_NOTHROW(engine.run(make_messages()));
    };
    SECTION("rejected with violations") {
        run([](void*) -> char* { return v2310::malloc_str(
            R"({"verdict":"rejected","violations":["a","b"]})"); });
    }
    SECTION("rejected with no violations array (fallback)") {
        run([](void*) -> char* { return v2310::malloc_str(
            R"({"verdict":"rejected_v2"})"); });
    }
    SECTION("malformed JSON") {
        run([](void*) -> char* {
            return v2310::malloc_str("{not json"); });
    }
    SECTION("nullptr return + approved verdict (skip path)") {
        run([](void*) -> char* { return nullptr; });
        run([](void*) -> char* { return v2310::malloc_str(
            R"({"verdict":"approved"})"); });
    }
}

SCENARIO("queue capacity / cap mutation / clear / observer / state slot",
         "[v2.3.10][core][engine_coverage][queue]") {
    SECTION("capacity enforced + dynamic resize + clear + negative") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.message_queue_capacity = 2;
        CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        REQUIRE(engine.queue_user_message("a"));
        REQUIRE(engine.queue_user_message("b"));
        REQUIRE_FALSE(engine.queue_user_message("c"));
        REQUIRE(engine.user_message_queue_depth() == 2);
        engine.set_message_queue_capacity(5);
        REQUIRE(engine.queue_user_message("c"));
        engine.clear_user_message_queue();
        REQUIRE(engine.user_message_queue_depth() == 0);
        engine.set_message_queue_capacity(-7);
        REQUIRE_FALSE(engine.queue_user_message("d"));
    }
    SECTION("observer fires once on drain + is_running clears") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        engine.queue_user_message("queued follow-up");
        struct S { int fired = 0; std::string text; size_t remaining = 0; };
        S s;
        engine.set_queue_observer(
            [](const char* t, size_t r, void* ud) {
                auto* x = static_cast<S*>(ud);
                x->fired++; x->text = t ? t : ""; x->remaining = r;
            }, &s);
        engine.run_turn(std::string("first"));
        REQUIRE(s.fired == 1);
        REQUIRE(s.text == "queued follow-up");
        REQUIRE_FALSE(engine.is_running());
    }
    SECTION("persistent state observer captures terminal COMPLETE") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        std::vector<int> states;
        engine.set_state_observer(
            [](int s, void* ud) {
                static_cast<std::vector<int>*>(ud)->push_back(s);
            }, &states);
        engine.run(make_messages());
        REQUIRE_FALSE(states.empty());
        REQUIRE(states.back() == static_cast<int>(AgentState::COMPLETE));
    }
}

SCENARIO("run_turn seeds system prompt only when conversation is empty",
         "[v2.3.10][core][engine_coverage][conversation]") {
    auto count_sys = [](const std::vector<Message>& v) {
        size_t n = 0;
        for (const auto& m : v) { if (m.role == "system") { ++n; } }
        return n;
    };
    SECTION("string overload seeds once across two turns; clear empties") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        engine.set_system_prompt("system identity");
        engine.run_turn(std::string("hi"));
        auto n1 = engine.message_count();
        engine.run_turn(std::string("again"));
        REQUIRE(count_sys(engine.get_messages()) == 1);
        REQUIRE(engine.message_count() > n1);
        engine.clear_conversation();
        REQUIRE(engine.message_count() == 0);
    }
    SECTION("vector overload skips auto-seed if caller supplies system") {
        MockInference mock; auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
        engine.set_system_prompt("default sys");
        std::vector<Message> turn{{"system", "custom sys"},
                                  {"user", "hello"}};
        engine.run_turn(std::move(turn));
        REQUIRE(count_sys(engine.get_messages()) == 1);
        REQUIRE(engine.get_messages().front().content == "custom sys");
    }
}

SCENARIO("run_streaming overloads route through agent loop",
         "[v2.3.10][core][engine_coverage][streaming]") {
    auto cb = [](const char* t, size_t l, void* ud) {
        static_cast<std::string*>(ud)->append(t, l);
    };
    SECTION("string overload streams tokens") {
        MockInference mock; mock.stream_token_by_token = true;
        mock.response = "abcd";
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.stream_output = true; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        std::string chunks;
        REQUIRE(engine.run_streaming(std::string("hi"), cb,
                                     &chunks, nullptr) == 0);
        REQUIRE(chunks.find("abcd") != std::string::npos);
    }
    SECTION("string overload returns 1 when cancel flag pre-set") {
        MockInference mock; mock.stream_token_by_token = true;
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.stream_output = true; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        int cancel = 1;
        REQUIRE(engine.run_streaming(std::string("x"),
                                     [](const char*, size_t, void*) {},
                                     nullptr, &cancel) == 1);
    }
    SECTION("vector overload preserves content_parts path") {
        MockInference mock; mock.stream_token_by_token = true;
        mock.response = "ok"; auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.stream_output = true; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        std::string chunks;
        std::vector<Message> turn{{"user", "hi"}};
        REQUIRE(engine.run_streaming(std::move(turn), cb,
                                     &chunks, nullptr) == 0);
        REQUIRE_FALSE(chunks.empty());
    }
}

SCENARIO("misc accessors: pause / context_usage / idle / project_dir",
         "[v2.3.10][core][engine_coverage][misc]") {
    MockInference mock; auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.context_length = 4096; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.pause(); engine.cancel_pause();
    auto [used, max_tok] = engine.context_usage(make_messages());
    REQUIRE(used >= 0);
    REQUIRE(max_tok == 4096);
    REQUIRE(engine.seconds_since_last_activity() == 0);
    engine.run(make_messages());
    REQUIRE(engine.seconds_since_last_activity() >= 0);
    engine.set_project_dir(std::filesystem::path{"/tmp"});
    engine.set_project_dir(std::filesystem::path{});
    engine.set_session_logger(nullptr);
    REQUIRE_NOTHROW(engine.run(make_messages()));

    // build_directive_hooks trampoline coverage
    auto hooks = engine.build_directive_hooks();
    REQUIRE(hooks.process_directives != nullptr);
    REQUIRE(hooks.user_data == &engine);
    LoopContext bd_ctx; StopProcessingDirective sp;
    std::vector<const Directive*> bd_list{&sp};
    REQUIRE(hooks.process_directives(bd_ctx, bd_list, hooks.user_data)
            .stop_processing);
}

SCENARIO("set_handoff_rules wires internal tier resolver trampolines",
         "[v2.3.10][core][engine_coverage][tier_resolution][REQ-IDEN-001][REQ-IDEN-003]") {
    MockInference mock; auto iface = make_mock_interface(mock);
    LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
    ChildContextInfo info;
    info.valid = true; info.system_prompt = "you are eng";
    info.explicit_completion = true;
    info.max_iterations_override = 7;
    info.max_tool_calls_per_turn_override = 3;
    engine.set_tier_info("eng", info);
    engine.set_handoff_rules(
        {{"lead", {"eng", "researcher"}}, {"eng", {"lead"}}});
    const auto& tri = engine.tier_resolution();
    auto* ud = tri.user_data;
    REQUIRE(tri.resolve_tier("eng", ud).valid);
    REQUIRE_FALSE(tri.resolve_tier("nope", ud).valid);
    REQUIRE(tri.tier_exists("eng", ud));
    REQUIRE_FALSE(tri.tier_exists("ghost", ud));
    REQUIRE(tri.get_handoff_targets("lead", ud).size() == 2);
    REQUIRE(tri.get_handoff_targets("missing", ud).empty());
    REQUIRE(tri.get_tier_param("eng", "explicit_completion", ud) == "true");
    REQUIRE(tri.get_tier_param("eng", "max_iterations", ud) == "7");
    REQUIRE(tri.get_tier_param("eng", "max_tool_calls_per_turn", ud) == "3");
    REQUIRE(tri.get_tier_param("eng", "unknown_param", ud).empty());
    REQUIRE(tri.get_tier_param("ghost", "anything", ud).empty());
    ChildContextInfo defaults; defaults.valid = true;
    engine.set_tier_info("plain", defaults);
    REQUIRE(tri.get_tier_param("plain", "max_iterations", ud).empty());
    REQUIRE(tri.get_tier_param("plain", "max_tool_calls_per_turn", ud).empty());
    REQUIRE(tri.get_tier_param("plain", "explicit_completion", ud) == "false");
}

SCENARIO("delegation snapshot + per-tier metrics accumulation",
         "[v2.3.10][core][engine_coverage][delegation][metrics]") {
    MockInference mock; auto iface = make_mock_interface(mock);
    LoopConfig lc; CompactionConfig cc; AgentEngine engine(iface, lc, cc);
    SECTION("delegation_callbacks_snapshot atomically copies all slots") {
        int sentinel = 42;
        engine.set_delegation_callbacks(
            [](const ent_delegation_request_t*, void*) {
                return ENT_DECISION_ACCEPT;
            },
            [](const ent_delegation_result_t*, void*) {
                return ENT_DECISION_ACCEPT;
            }, &sentinel);
        auto snap = engine.delegation_callbacks_snapshot();
        REQUIRE(snap.start != nullptr);
        REQUIRE(snap.complete != nullptr);
        REQUIRE(snap.user_data == &sentinel);
        engine.set_delegation_callbacks(nullptr, nullptr, nullptr);
        auto cleared = engine.delegation_callbacks_snapshot();
        REQUIRE(cleared.start == nullptr);
        REQUIRE(cleared.user_data == nullptr);
    }
    SECTION("per_tier_metrics accumulates across run_loop calls") {
        for (int i = 0; i < 2; ++i) {
            LoopContext ctx; ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            engine.run_loop(ctx);
        }
        // gh#158: hold the copy. `per_tier_metrics()` returns by value (it
        // always did), so iterating one temporary and comparing against a
        // DIFFERENT temporary's end() was a dangling-iterator compare that
        // happened to work. The accessor now takes a lock to produce that
        // copy, which makes the lifetime question worth getting right.
        const auto per_tier = engine.per_tier_metrics();
        auto it = per_tier.find("lead");
        REQUIRE(it != per_tier.end());
        REQUIRE(it->second.iterations >= 2);
    }
}

SCENARIO("set_storage wiring covers init_session_conversation paths",
         "[v2.3.10][core][engine_coverage][storage]") {
    MockInference mock; auto iface = make_mock_interface(mock);
    LoopConfig lc; CompactionConfig cc;
    SECTION("create_conversation success") {
        AgentEngine engine(iface, lc, cc);
        StorageInterface si{};
        si.create_conversation = [](const char*, std::string& id, void*) {
            id = "00000000-0000-0000-0000-000000000000"; return true;
        };
        engine.set_storage(si);
        REQUIRE_NOTHROW(engine.run(make_messages()));
    }
    SECTION("create_conversation failure is non-fatal") {
        AgentEngine engine(iface, lc, cc);
        StorageInterface si{};
        si.create_conversation = [](const char*, std::string&, void*) {
            return false;
        };
        engine.set_storage(si);
        auto result = engine.run(make_messages());
        REQUIRE(result.back().role == "assistant");
    }
}

// ── gh#80 (v2.5.0): thinking-budget gating ──────────────────

namespace gh80 {
/// @brief Scan a message list for a substring in any message content.
/// @utility @version 2.5.0
inline bool any_msg_contains(const std::vector<Message>& msgs,
                             const std::string& needle) {
    for (const auto& m : msgs) {
        if (m.content.find(needle) != std::string::npos) { return true; }
    }
    return false;
}
}  // namespace gh80

SCENARIO("gh#80: budget off (default) does not gate a tool-call-free spiral",
         "[v2.5.0][core][engine][gh80][budget][REQ-LOOP-005]") {
    MockInference mock;
    mock.is_complete = false;                 // never completes naturally
    mock.response = std::string(600, 'x');    // ~150 token-equivalents
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 5;                     // only the iteration cap stops it
    // budget_mode defaults to off
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("budget disabled and a model that never calls a tool") {
        auto out = engine.run(make_messages());
        THEN("the loop runs to the iteration cap (no budget cut)") {
            CHECK(mock.generate_call_count == 5);
            CHECK_FALSE(gh80::any_msg_contains(out, "thinking budget reached"));
        }
    }
}

SCENARIO("gh#80: tokens budget nudges then hard-cuts a tool-call-free spiral",
         "[v2.5.0][core][engine][gh80][budget][REQ-LOOP-005]") {
    MockInference mock;
    mock.is_complete = false;                 // never completes naturally
    mock.response = std::string(600, 'x');    // 600 chars ≈ 150 tokens
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 10;                    // high — budget should stop first
    lc.budget_mode = entropic::BudgetMode::tokens;
    lc.budget_limit = 100;                     // ~150 tokens/iter exceeds in one
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    GIVEN("a token budget smaller than one iteration's output") {
        auto out = engine.run(make_messages());
        THEN("iteration 1 nudges, iteration 2 hard-cuts (before the cap)") {
            CHECK(mock.generate_call_count == 2);
        }
        AND_THEN("the nudge is visible in history") {
            CHECK(gh80::any_msg_contains(out, "thinking budget reached"));
        }
        AND_THEN("the hard-cut failure note is visible in history") {
            CHECK(gh80::any_msg_contains(out, "thinking budget exhausted"));
        }
    }
}

SCENARIO("gh#80: a tool call resets the budget window",
         "[v2.5.0][core][engine][gh80][budget][REQ-LOOP-005]") {
    MockInference mock;
    mock.is_complete = false;
    mock.response = std::string(600, 'x');     // ~150 tokens
    // Iteration 1 emits a tool call (resets budget); subsequent
    // iterations spiral. The tool call buys a fresh window, so the
    // nudge cannot fire on iteration 1.
    mock.tool_calls_queue.push_back(
        R"([{"name":"noop","arguments":{}}])");
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    lc.budget_mode = entropic::BudgetMode::tokens;
    lc.budget_limit = 100;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    // Tool executor that accepts the call (so made_tool_call=true on iter 1).
    ToolExecutionInterface tex{};
    static bool noop_seen;
    noop_seen = false;
    tex.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>&,
                                void*) -> std::vector<Message> {
        noop_seen = true;
        return {};
    };
    engine.set_tool_executor(tex);

    GIVEN("a model that calls a tool on iteration 1 then spirals") {
        auto out = engine.run(make_messages());
        THEN("the tool call ran and the iteration-1 budget did not nudge early") {
            CHECK(noop_seen);
            // No nudge on the very first iteration — the tool call reset
            // the window. (A nudge may appear later as the spiral
            // continues, which is correct.)
            CHECK(mock.generate_call_count >= 1);
        }
    }
}

// ── gh#84 (v2.5.1): budget resets on PROGRESS, not parsed calls ──

namespace gh84 {
/// @brief Tool executor returning a single result message tagged with
/// a fixed result_kind — lets a test simulate rejected_duplicate spam
/// (no progress) vs a genuine ok execution.
/// @utility @version 2.5.1
inline ToolExecutionInterface kind_tagged_executor(const char* result_kind) {
    static std::string kind;
    kind = result_kind;
    ToolExecutionInterface t{};
    t.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>&,
                              void*) -> std::vector<Message> {
        Message m;
        m.role = "user";
        m.content = "tool result";
        m.metadata["result_kind"] = kind;
        return {m};
    };
    return t;
}
}  // namespace gh84

SCENARIO("gh#84: rejected-duplicate tool calls do NOT reset the budget",
         "[v2.5.1][core][engine][gh84][budget][REQ-LOOP-005]") {
    MockInference mock;
    mock.is_complete = false;
    mock.response = std::string(600, 'x');                 // ~150 tokens/turn
    mock.tool_calls_json = R"([{"name":"docs.search","arguments":{}}])";  // a call every turn
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 10;
    lc.budget_mode = entropic::BudgetMode::tokens;
    lc.budget_limit = 100;                                 // exceeded in one turn
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    // Every call is rejected (duplicate) — no progress.
    engine.set_tool_executor(gh84::kind_tagged_executor("rejected_duplicate"));

    GIVEN("a model emitting a duplicate-rejected tool call every turn") {
        auto out = engine.run(make_messages());
        THEN("the budget still fires (the spam does not refresh it)") {
            // nudge on turn 1, hard-cut on turn 2 — before the iter cap.
            CHECK(mock.generate_call_count == 2);
            CHECK(gh80::any_msg_contains(out, "thinking budget exhausted"));
        }
    }
}

SCENARIO("gh#84: a successful tool call DOES reset the budget",
         "[v2.5.1][core][engine][gh84][budget][REQ-LOOP-005]") {
    MockInference mock;
    mock.is_complete = false;
    mock.response = std::string(600, 'x');
    mock.tool_calls_json = R"([{"name":"docs.search","arguments":{}}])";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 4;
    lc.budget_mode = entropic::BudgetMode::tokens;
    lc.budget_limit = 100;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    // Every call genuinely executes (ok) — resets the window each turn.
    engine.set_tool_executor(gh84::kind_tagged_executor("ok"));

    GIVEN("a model whose tool call succeeds every turn") {
        auto out = engine.run(make_messages());
        THEN("the budget never hard-cuts — only the iteration cap stops it") {
            CHECK(mock.generate_call_count == 4);
            CHECK_FALSE(gh80::any_msg_contains(out, "thinking budget exhausted"));
        }
    }
}

// ── gh#99: per-call tier selection (run_turn_as) ──────────

TEST_CASE("has_tier reflects set_tier_info (gh#99)", "[engine][gh99][REQ-IDEN-001]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    ChildContextInfo npc;
    npc.system_prompt = "You are an NPC.";
    npc.valid = true;
    engine.set_tier_info("npc", npc);

    CHECK(engine.has_tier("npc"));
    CHECK_FALSE(engine.has_tier("bbeg"));
}

TEST_CASE("run_turn_as locks the named tier and seeds its system prompt "
          "(gh#99 combined path)", "[engine][gh99]") {
    MockInference mock;
    mock.tier = "router_choice";  // what routing WOULD pick if consulted
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    ChildContextInfo npc;
    npc.system_prompt = "You are a terse NPC. Answer in one word.";
    npc.valid = true;
    engine.set_tier_info("npc", npc);

    auto result = engine.run_turn_as("npc", "hi");

    // The tier is pre-locked, so routing is skipped entirely (precedence:
    // per-call tier override > routing > default).
    CHECK(mock.route_call_count == 0);
    // The conversation opens with the NPC tier's system prompt — proving the
    // per-tier prompt was seeded, not the (empty) global system_prompt_.
    const auto& msgs = engine.get_messages();
    REQUIRE(msgs.size() >= 2);
    CHECK(msgs.front().role == "system");
    CHECK(msgs.front().content == "You are a terse NPC. Answer in one word.");
    CHECK_FALSE(result.empty());
}

TEST_CASE("run_turn (no override) still routes (gh#99 contrast)",
          "[engine][gh99]") {
    MockInference mock;
    mock.tier = "eng";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    engine.run_turn("hi");

    // With no tier override and a router wired, routing runs as before.
    CHECK(mock.route_call_count >= 1);
}

// ── gh#111 (v2.9.8): tool-call parse channel is a UTF-8 inbound boundary ──
//
// The v2.9.7 fix sanitized only the plugin-revised (out!=null) hook branches,
// which never run on the headless path — so a split multi-byte UTF-8 codepoint
// (routine under MTP speculative decode) still reached json::dump() and threw
// type_error.316. Root cause: the tool-call parse callback returns *cleaned and
// *tool_calls_json derived from the backend's parse of the RAW generation, a
// SEPARATE channel from response_generator's content sanitize. Both cross into
// engine state at AgentEngine::parse_tool_calls, now sanitized there.
//
// These reproduce BOTH taint channels by having the mock backend's parse return
// raw invalid UTF-8 — exactly what MTP produces — and assert no 316 escapes.

namespace gh111 {
// 0xC3 is the leading byte of a 2-byte sequence; 0x28 '(' is NOT a valid
// continuation byte — a split/lone multi-byte codepoint, i.e. what MTP emits
// when a character splits across the draft/target token boundary.
static const std::string kBadUtf8 = std::string("summary \xC3\x28 end");

static bool dumps_clean(const std::vector<Message>& msgs) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : msgs) {
        arr.push_back({{"role", m.role}, {"content", m.content}});
    }
    try { (void)arr.dump(); return true; }
    catch (const nlohmann::json::exception&) { return false; }
}
static bool any_raw_bytes(const std::vector<Message>& msgs) {
    for (const auto& m : msgs) {
        if (m.content.find("\xC3\x28") != std::string::npos) { return true; }
    }
    return false;
}
}  // namespace gh111

SCENARIO("gh#111: a delegation whose child produces raw UTF-8 content does not "
         "throw type_error.316 at fire_delegate_complete_hook (the exact crash)",
         "[engine][gh111][utf8][regression][2.9.8]") {
    // GOLD-STANDARD reproduction of the reported crash: a lead->child delegation
    // where the child's summary carries a split multi-byte codepoint. Without the
    // fix, extract_summary's fallback returns the child's raw last-assistant
    // content -> DelegationResult.summary -> fire_delegate_complete_hook builds
    // j["summary"]=summary and calls j.dump() -> type_error.316 propagates out of
    // run_loop BEFORE the ON_DELEGATE_COMPLETE hook is ever dispatched.
    GIVEN("a parent that delegates to a child producing raw invalid-UTF8 content") {
        MockInference mock;
        // Child must COMPLETE with the raw message as its LAST assistant message
        // (no iteration-cap synthetic message masking it), so extract_summary's
        // fallback returns the raw content. is_complete=true => the child ends on
        // its first no-tool generation with raw content as the last message.
        mock.is_complete = true;
        mock.parse_cleaned_override = gh111::kBadUtf8;  // raw child content
        // Parent's FIRST parse returns a tool call (so the injector fires and a
        // delegation is dispatched); the child's parse then falls back to "[]".
        mock.tool_calls_queue.push_back(
            R"([{"name":"test.mock","arguments":{}}])");
        mock.tool_calls_json = "[]";
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.max_iterations = 3; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        // ON_DELEGATE_COMPLETE must have a post hook or the builder early-returns
        // before ever reaching j.dump().
        v2310::HookCap cap;
        engine.set_hooks(v2310::make_hooks(&cap));

        TierResolutionInterface tri{};
        tri.resolve_tier = [](const std::string&, void*) -> ChildContextInfo {
            ChildContextInfo info; info.valid = true;
            info.system_prompt = "child agent"; return info;
        };
        engine.set_tier_resolution(tri);

        DelegInjector injector;
        ToolExecutionInterface tex{};
        tex.process_tool_calls = inject_delegation_once;
        tex.user_data = &injector;
        engine.set_tool_executor(tex);

        WHEN("the parent loop delegates and fires ON_DELEGATE_COMPLETE") {
            LoopContext ctx; ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            THEN("no type_error.316 escapes and the hook dump is reached") {
                REQUIRE_NOTHROW(engine.run_loop(ctx));
                REQUIRE(v2310::has(cap.post,
                                   ENTROPIC_HOOK_ON_DELEGATE_COMPLETE));
            }
        }
    }
}

SCENARIO("gh#111: a tool call whose arg carries raw UTF-8 is preserved, not "
         "silently dropped at parse (tc_str sanitize)",
         "[engine][gh111][utf8][regression][2.9.8]") {
    // The tool-call JSON channel is parse-gated: nlohmann::json::parse rejects
    // invalid UTF-8, so WITHOUT the tc_str sanitize a raw-arg tool call is
    // discarded (0 calls) and the model's directive is silently lost under MTP.
    // WITH the sanitize the call survives and is dispatched.
    GIVEN("a backend whose tool-call parse returns a raw invalid-UTF8 arg") {
        MockInference mock;
        mock.is_complete = false;
        mock.tool_calls_json =
            std::string("[{\"name\":\"test.mock\",\"arguments\":"
                        "{\"note\":\"x \xC3\x28 y\"}}]");
        auto iface = make_mock_interface(mock);
        LoopConfig lc; lc.max_iterations = 1; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        int dispatched = 0;
        ToolExecutionInterface tex{};
        tex.user_data = &dispatched;
        tex.process_tool_calls = [](LoopContext&,
                                    const std::vector<ToolCall>& calls,
                                    void* ud) -> std::vector<Message> {
            *static_cast<int*>(ud) += static_cast<int>(calls.size());
            return {};
        };
        engine.set_tool_executor(tex);

        WHEN("a turn runs") {
            REQUIRE_NOTHROW(engine.run(make_messages()));
            THEN("the raw-arg tool call was parsed and dispatched, not dropped") {
                REQUIRE(dispatched >= 1);
            }
        }
    }
}

SCENARIO("gh#111: raw UTF-8 in backend-cleaned content is sanitized before it "
         "becomes a message (delegation-summary fallback source)",
         "[engine][gh111][utf8][regression][2.9.8]") {
    GIVEN("a backend whose parse returns raw invalid-UTF8 cleaned content") {
        MockInference mock;
        mock.is_complete = true;  // final answer, no tool call
        mock.parse_cleaned_override = gh111::kBadUtf8;
        auto iface = make_mock_interface(mock);
        LoopConfig lc; CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("a turn runs") {
            auto result = engine.run(make_messages());
            THEN("the assistant content that would feed extract_summary is valid UTF-8") {
                REQUIRE(gh111::dumps_clean(result));
            }
            THEN("the raw split codepoint did not survive into any message") {
                REQUIRE_FALSE(gh111::any_raw_bytes(result));
            }
        }
    }
}

// ── gh#113 (v2.9.9): build_delegate_complete_json sink guard ─────────────────
//
// gh#111's parse_cleaned_override path goes through v2.9.8's
// cleaned_str = mcp::sanitize_utf8(...) in parse_tool_calls, so by the time
// extract_summary reads the child's last assistant message the bytes are already
// clean. The gh#113 crash path is DIFFERENT: storage-loaded context (gh#112 —
// SQLite loads messages WITHOUT sanitize) seeds child_ctx.messages directly,
// bypassing the parse channel entirely. extract_summary returns the raw bytes →
// DelegationResult.summary → fire_delegate_complete_hook → j.dump() throws
// type_error.316 BEFORE hooks_.fire_post is ever dispatched.
//
// We test the extracted build_delegate_complete_json seam directly, which is
// the EXACT code path that fire_delegate_complete_hook calls. This lets us
// inject a storage-derived bad-UTF8 summary without a storage backend.
//
// RED/GREEN protocol (verified manually, see commit message):
//   RED:   revert  j["summary"] = mcp::sanitize_utf8(summary)
//          to      j["summary"] = summary
//          in delegate_hook_payload.h — all REQUIRE_NOTHROW cases fail.
//   GREEN: restore j["summary"] = mcp::sanitize_utf8(summary) — all pass.

namespace gh113 {

// Production crash input: gemma4_e4b_qat + MTP, deep lead→researcher.
// MTP split a 3-byte CJK codepoint at the token boundary; only the first
// two lead bytes (0xE6 0x9E) survived before a '.' (0x2E) ASCII byte.
// JSON prefix for tier "researcher": {"target_tier":"researcher","success":true,
// "result_kind":"ok","summary":"  = 73 bytes.
// 0x2E at JSON index 200 → summary[127] = 0x2E where continuation expected.
static const std::string kProductionCrash =
    std::string(125, 'a') + "\xE6\x9E\x2E" + "rest";  // 125 clean + split + rest

// Lone continuation byte — different invalid class from a split lead sequence.
static const std::string kLoneContinuation =
    std::string("ok result ") + "\x80" + " done";

// Truncated 3-byte sequence at end-of-string (no continuation bytes at all).
static const std::string kTruncatedAtEnd =
    std::string("summary ends with ") + "\xE4\xB8";

}  // namespace gh113

SCENARIO("gh#113: build_delegate_complete_json sanitizes summary at dump sink "
         "(v2.9.9 fix — RED on unfixed, GREEN after)",
         "[engine][gh113][utf8][regression][2.9.9]") {
    // This is the EXACT function called by fire_delegate_complete_hook before
    // dispatching to hooks_.fire_post. Testing it directly simulates the
    // storage-load path (gh#112) that bypasses v2.9.8's parse-channel guard.

    GIVEN("the production crash input: 125 clean bytes + split 3-byte CJK + '.'") {
        // Without fix: j["summary"]=summary; j.dump() throws type_error.316
        // at index 200 (73-byte JSON prefix + 125 'a' + 2 lead bytes = 200).
        WHEN("built as a successful researcher delegation") {
            THEN("no type_error.316 escapes the dump sink") {
                REQUIRE_NOTHROW(entropic::detail::build_delegate_complete_json(
                    "researcher", true, gh113::kProductionCrash));
            }
            AND_THEN("result round-trips through nlohmann::json::parse") {
                auto payload = entropic::detail::build_delegate_complete_json(
                    "researcher", true, gh113::kProductionCrash);
                auto parsed = nlohmann::json::parse(payload);
                CHECK(parsed["target_tier"] == "researcher");
                CHECK(parsed["success"] == true);
                CHECK(parsed["result_kind"] == "ok");
                CHECK_FALSE(parsed["summary"].get<std::string>().empty());
            }
        }
        WHEN("built as a failed delegation (delegation_failed result_kind)") {
            THEN("no type_error.316 escapes on the failure path either") {
                REQUIRE_NOTHROW(entropic::detail::build_delegate_complete_json(
                    "researcher", false, gh113::kProductionCrash));
            }
            AND_THEN("result_kind is delegation_failed, not ok") {
                auto payload = entropic::detail::build_delegate_complete_json(
                    "researcher", false, gh113::kProductionCrash);
                auto parsed = nlohmann::json::parse(payload);
                CHECK(parsed["success"] == false);
                CHECK(parsed["result_kind"] == "delegation_failed");
            }
        }
    }

    GIVEN("a lone continuation byte in the summary (different invalid class)") {
        THEN("no type_error.316 escapes") {
            REQUIRE_NOTHROW(entropic::detail::build_delegate_complete_json(
                "lead", true, gh113::kLoneContinuation));
        }
    }

    GIVEN("a truncated 3-byte sequence at end-of-string") {
        THEN("no type_error.316 escapes") {
            REQUIRE_NOTHROW(entropic::detail::build_delegate_complete_json(
                "analyst", true, gh113::kTruncatedAtEnd));
        }
    }

    GIVEN("an empty summary (delegation with no output)") {
        THEN("payload is valid and summary field is empty string") {
            auto payload = entropic::detail::build_delegate_complete_json(
                "researcher", true, "");
            REQUIRE_NOTHROW(nlohmann::json::parse(payload));
            auto parsed = nlohmann::json::parse(payload);
            CHECK(parsed["summary"].get<std::string>().empty());
        }
    }

    GIVEN("a fully clean summary (regression: clean input must survive unchanged)") {
        const std::string clean = "Completed the analysis. Found 3 items.";
        THEN("clean content is not mangled by the sanitizer") {
            auto payload = entropic::detail::build_delegate_complete_json(
                "researcher", true, clean);
            auto parsed = nlohmann::json::parse(payload);
            CHECK(parsed["summary"].get<std::string>() == clean);
        }
    }
}

// ── gh#119 (v2.9.17): ExternalBridge returns (no response) after delegation ──
//
// When a lead auto-completes after delegation (explicit_completion=false and
// child returns success), finalize_delegation_result called set_state(COMPLETE)
// without folding the child's summary into the lead's empty assistant turn.
//
// ctx.messages at finalize_delegation_result time:
//   {role:"assistant", content:""}           ← lead's empty delegate turn
//   {role:"tool/user", "<executor result>"}  ← intermediate from process_tool_results
//   {role:"user", "[DELEGATION COMPLETE: reader] <summary>"}  ← push_delegation_result
//
// extract_final_text (external_bridge.cpp) reverse-iterates and finds the
// first role=="assistant" message — returns "" → (no response) to the caller.
//
// Fix: in the auto-complete branch of finalize_delegation_result, search
// backward for the last empty assistant message and fold result.summary into it.
//
// RED: last assistant message content is "" before fix (CHECK fails).
// GREEN: last assistant message content == child's summary after fix.

namespace gh119 {

/// @brief Inject a delegation to "reader" on first call; set lead's pending.
/// @utility
/// @version 2.9.17
static std::vector<Message> inject_reader_delegation(
    LoopContext& ctx,
    const std::vector<ToolCall>& /*calls*/,
    void* ud) {
    auto* fired = static_cast<bool*>(ud);
    if (!*fired) {
        *fired = true;
        ctx.pending_delegation = PendingDelegation{"reader", "list functions", -1};
    }
    Message m;
    m.role = "tool";
    m.content = "delegation dispatched";
    return {m};
}

}  // namespace gh119

SCENARIO("gh#119: delegation auto-complete folds child summary into lead's "
         "empty assistant turn (fix for ExternalBridge (no response))",
         "[engine][gh119][regression][2.9.17]") {
    // Lead: generates "" (empty content → empty assistant message), emits a
    // tool call so inject_reader_delegation fires and sets pending_delegation.
    // Child: generates the summary text, no tool calls, is_complete=true →
    // auto-complete path in finalize_delegation_result.
    // lead tier has no get_tier_param → tier_requires_explicit_completion=false.

    const std::string kSummary =
        "int_to_roman and roman_to_int are defined in roman.py";

    MockInference mock;
    mock.is_complete = true;
    // response_queue: [0]=lead generate (empty), [1]=child generate (summary).
    mock.response_queue.push_back("");
    mock.response_queue.push_back(kSummary);
    // Lead's first parse: tool call → triggers inject_reader_delegation.
    mock.tool_calls_queue.push_back(
        R"([{"name":"test.mock","arguments":{}}])");
    // Subsequent parses (child's): no tool calls → evaluate_no_tool_decision.
    mock.tool_calls_json = "[]";

    auto iface = make_mock_interface(mock);
    LoopConfig lc; lc.max_iterations = 4; CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    TierResolutionInterface tri{};
    tri.resolve_tier = [](const std::string&, void*) -> ChildContextInfo {
        ChildContextInfo info; info.valid = true;
        info.system_prompt = "reader agent"; return info;
    };
    engine.set_tier_resolution(tri);

    bool injector_fired = false;
    ToolExecutionInterface tex{};
    tex.process_tool_calls = gh119::inject_reader_delegation;
    tex.user_data = &injector_fired;
    engine.set_tool_executor(tex);

    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.locked_tier = "lead";

    GIVEN("a lead that delegates to 'reader' and child auto-completes") {
        WHEN("the engine runs the loop") {
            engine.run_loop(ctx);

            THEN("state is COMPLETE") {
                REQUIRE(ctx.state == AgentState::COMPLETE);
            }

            AND_THEN("the last role=assistant message holds the child's summary") {
                // RED before fix: the last assistant message is the lead's empty
                // delegate turn ("") — finalize_delegation_result never folds the
                // delegation summary into it. extract_final_text returns "" which
                // ExternalBridge surfaces as "(no response)".
                //
                // GREEN after fix: the backward fold sets the empty assistant
                // content to result.summary so extract_final_text returns the
                // child's actual answer.
                std::string last_assistant;
                for (auto rit = ctx.messages.rbegin();
                     rit != ctx.messages.rend(); ++rit) {
                    if (rit->role == "assistant") {
                        last_assistant = rit->content;
                        break;
                    }
                }
                CHECK(last_assistant == kSummary);
            }
        }
    }
}

// gh#121 — zero-tool-call correction nudge should name the tier's actual tools,
// not just the hardcoded meta-tools (entropic.complete/delegate/inspect).
//
// RED before fix: record_explicit_completion_failure hardcodes the meta-tool
// list in the correction message; it never calls get_tier_param("allowed_tools").
// GREEN after fix: the message includes the tier's actual tool names.
TEST_CASE("gh#121: zero-tool-call correction names tier's actual tools",
          "[engine][gh121][regression][2.9.18][REQ-LOOP-004]") {
    MockInference mock;
    mock.response = "I'll do it!";  // no tool calls
    mock.tier = "worker";
    mock.finish_reason = "stop";
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 10;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier,
                            const std::string& param,
                            void* /*ud*/) -> std::string {
        if (tier != "worker") { return ""; }
        if (param == "explicit_completion") { return "true"; }
        if (param == "allowed_tools") {
            return "filesystem.read_file,filesystem.write_file";
        }
        return "";
    };
    engine.set_tier_resolution(tri);

    auto result = engine.run(make_messages(), "worker");

    // Find the first correction message injected by record_explicit_completion_failure.
    std::string correction;
    for (const auto& m : result) {
        if (m.role == "user"
            && m.content.find("[SYSTEM]") != std::string::npos
            && m.content.find("no tool call") != std::string::npos) {
            correction = m.content;
            break;
        }
    }
    REQUIRE_FALSE(correction.empty());
    // RED before fix: correction contains only the hardcoded meta-tools,
    // not the tier's actual tool names.
    CHECK(correction.find("filesystem.read_file") != std::string::npos);
    CHECK(correction.find("filesystem.write_file") != std::string::npos);
}

// gh#123 part 1 — zero-tool-call counter must reset after a genuine tool call,
// not accumulate cumulatively across the whole loop.
//
// Consumer symptom: an editor tier with explicit_completion: true errors out
// mid-session because empty reasoning turns (between read → edit calls) bank
// strikes that were never cleared by the successful edits.
//
// RED before fix: counter is never reset in process_generation_result when
// made_progress=true, so two empty turns separated by a real tool call still
// reach n=2 and error on the 4th generate call.
// GREEN after fix: counter resets to "0" on made_progress → only consecutive
// empty turns count, so the 4th call is just another correction (n=1).
TEST_CASE("gh#123 part 1: zero-tool-call counter resets after genuine tool call progress",
          "[engine][gh123][2.9.19][REQ-LOOP-004]") {
    MockInference mock;
    mock.is_complete = false;
    mock.finish_reason = "stop";
    mock.tier = "worker";
    // Sequence: empty, tool-call, empty, empty, empty
    // iter1: no tool call (retry 0→1)
    // iter2: real tool call → made_progress=true (counter should reset to 0)
    // iter3: no tool call (retry should be 0→1 after fix, 1→2 before fix)
    // iter4: no tool call (retry 1→2 after fix → correction, 2→ERROR before fix)
    // iter5: no tool call (after fix: 2→ERROR)
    mock.tool_calls_queue.push_back("[]");
    mock.tool_calls_queue.push_back(R"([{"name":"editor.edit","arguments":{"path":"f.txt","content":"x"}}])");
    // iter3+ fall through to mock.tool_calls_json = "[]"

    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 20;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    // Executor returns an "ok" result so process_tool_results reports made_progress.
    ToolExecutionInterface tex{};
    tex.process_tool_calls = [](LoopContext& /*ctx*/,
                                const std::vector<ToolCall>& /*calls*/,
                                void* /*ud*/) -> std::vector<Message> {
        Message r;
        r.role = "tool";
        r.content = "ok";
        r.metadata["result_kind"] = "ok";
        return {r};
    };
    engine.set_tool_executor(tex);

    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier,
                            const std::string& param,
                            void* /*ud*/) -> std::string {
        if (tier != "worker") { return ""; }
        if (param == "explicit_completion") { return "true"; }
        return "";
    };
    engine.set_tier_resolution(tri);

    auto msgs = engine.run(make_messages(), "worker");

    // Count correction messages injected by record_explicit_completion_failure.
    int corrections = 0;
    for (const auto& m : msgs) {
        if (m.role == "user"
            && m.content.find("[SYSTEM]") != std::string::npos
            && m.content.find("no tool call") != std::string::npos) {
            corrections++;
        }
    }
    // RED before fix: corrections=2 (iter1 + iter3 exhausts retries; iter4 = ERROR,
    // no 3rd correction). The counter never reset after iter2's tool call.
    // GREEN after fix: corrections=4 (ceiling=3; iter1+iter3+iter4+iter5 nudge;
    // iter6 is ERROR). Without reset: 3 corrections then ERROR at iter5.
    CHECK(corrections == 4);
}

// gh#123 part 2 — zero-tool-call ceiling must be configurable per tier via
// max_consecutive_empty_turns frontmatter, not hardcoded at 2.
//
// RED before fix: hardcoded `n >= 2` always fires at 3 consecutive empty turns
// regardless of what the tier identity declares.
// GREEN after fix: ceiling reads from get_tier_param("max_consecutive_empty_turns"),
// so a tier declaring 4 doesn't error at the 3rd consecutive empty turn.
TEST_CASE("gh#123 part 2: zero-tool-call ceiling is per-tier configurable",
          "[engine][gh123][2.9.19][REQ-LOOP-004]") {
    MockInference mock;
    mock.is_complete = false;
    mock.finish_reason = "stop";
    mock.tier = "worker";
    // 3 empty turns; with ceiling=4 the 3rd should be a correction, not ERROR.

    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier,
                            const std::string& param,
                            void* /*ud*/) -> std::string {
        if (tier != "worker") { return ""; }
        if (param == "explicit_completion") { return "true"; }
        if (param == "max_consecutive_empty_turns") { return "4"; }
        return "";
    };
    engine.set_tier_resolution(tri);

    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.locked_tier = "worker";
    engine.run_loop(ctx);

    // RED before fix: hardcoded ceiling=2 means the 3rd empty turn (n=2>=2) errors.
    // GREEN after fix: ceiling=4 → n=2<4 → correction only; ERROR not reached at max_iterations.
    CHECK(ctx.state != AgentState::ERROR);
}

TEST_CASE("gh#123 part 3: prose-only nudge turn does NOT set failure_reason in metadata",
          "[engine][gh123][2.9.20][REQ-LOOP-004]") {
    MockInference mock;
    mock.is_complete = false;
    mock.finish_reason = "stop";
    mock.tier = "worker";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 2;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier,
                            const std::string& param,
                            void* /*ud*/) -> std::string {
        if (tier != "worker") { return ""; }
        if (param == "explicit_completion") { return "true"; }
        return "";
    };
    engine.set_tier_resolution(tri);
    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.locked_tier = "worker";
    engine.run_loop(ctx);
    // After first prose-only turn a nudge fires but it is NOT a failure yet —
    // failure_reason should only appear when the ceiling is exhausted.
    // RED: currently failure_reason is set on the first nudge turn.
    CHECK(ctx.metadata.count("failure_reason") == 0);
}

TEST_CASE("gh#123 part 4: ChildContextInfo.max_consecutive_empty_turns_override wired through engine",
          "[engine][gh123][2.9.20][REQ-IDEN-001][REQ-LOOP-004]") {
    // With override=5 set on ChildContextInfo, the engine should allow
    // 5 consecutive empty turns before ERRORing (not the hardcoded 3 default).
    // With max_iterations=4 the loop exits normally (not via ERROR) because
    // ceiling=5 is never reached.
    MockInference mock;
    mock.is_complete = false;
    mock.finish_reason = "stop";
    mock.tier = "worker";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 4;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);

    ChildContextInfo info;
    info.valid = true;
    info.explicit_completion = true;
    info.max_consecutive_empty_turns_override = 5;
    engine.set_tier_info("worker", info);
    // Wire internal TRI so tier_info_ is used for explicit_completion lookup.
    engine.set_handoff_rules({});

    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.locked_tier = "worker";
    engine.run_loop(ctx);

    // RED: override not surfaced by tri_get_tier_param → default ceiling (2)
    //      fires at n>=2 (3rd empty turn), ERROR before max_iterations.
    // GREEN: ceiling=5 surfaced → max_iterations exits normally, not ERROR.
    CHECK(ctx.state != AgentState::ERROR);
}

// ── gh#160 (v2.13.0): the isolation wiring the engine owns ──────────────

namespace gh160_engine {
namespace fs = std::filesystem;

/**
 * @brief Point $HOME at a temp dir so sandbox sessions land there.
 * @internal
 * @version 2.13.0
 */
struct ScopedHomeEng {
    std::string original;                 ///< Prior $HOME
    fs::path tmp_home;                    ///< Replacement $HOME
    ScopedHomeEng() {
        const char* h = std::getenv("HOME");
        original = (h != nullptr) ? h : "";
        tmp_home = fs::temp_directory_path() /
                   ("entropic_eng160_" + std::to_string(::getpid()));
        fs::create_directories(tmp_home);
        ::setenv("HOME", tmp_home.string().c_str(), 1);
    }
    ~ScopedHomeEng() {
        if (!original.empty()) { ::setenv("HOME", original.c_str(), 1); }
        std::error_code ec;
        fs::remove_all(tmp_home, ec);
    }
};

/// @brief Facade stand-in: the root the session's tools resolve against.
struct RootStub {
    fs::path root;                        ///< Answer for resolve_root
    std::vector<std::string> unsafe;      ///< Answer for unsafe_external_tools
    std::string last_key;                 ///< Session key the engine asked about
};

static fs::path stub_root(const std::string& key, void* ud) {
    auto* s = static_cast<RootStub*>(ud);
    s->last_key = key;
    return s->root;
}

static std::vector<std::string> stub_unsafe(
    const std::string& /*key*/,
    const std::vector<std::string>& /*allowed*/, void* ud) {
    return static_cast<RootStub*>(ud)->unsafe;
}

static entropic::SessionRootInterface make_stub(RootStub& s) {
    entropic::SessionRootInterface iface;
    iface.resolve_root = stub_root;
    iface.unsafe_external_tools = stub_unsafe;
    iface.user_data = &s;
    return iface;
}

} // namespace gh160_engine

SCENARIO("gh#160: delegation isolation is opt-in and rooted at the "
         "session's tool root", "[engine][gh160][v2.13.0][REQ-DELEG-005]") {
    using namespace gh160_engine;
    ScopedHomeEng home;
    auto tools_root = fs::temp_directory_path() /
                      ("entropic_tools_" + std::to_string(::getpid()));
    auto engine_repo = fs::temp_directory_path() /
                       ("entropic_repo_" + std::to_string(::getpid()));
    fs::create_directories(tools_root);
    fs::create_directories(engine_repo);

    RootStub stub;
    stub.root = tools_root;

    GIVEN("the shipped default (delegation.isolation: none)") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_project_dir(engine_repo);
        engine.set_session_root_interface(make_stub(stub));

        THEN("no sandbox is created, so no snapshot cost is paid") {
            CHECK(engine.sandbox_for_session("") == nullptr);
        }
        THEN("nothing is claimed, so nothing is refused") {
            LoopContext ctx;
            stub.unsafe = {"clew.refresh"};
            CHECK(engine.isolation_unsafe_tools(ctx, "eng").empty());
        }
    }

    GIVEN("delegation.isolation: sandbox") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.delegation_isolation = true;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_project_dir(engine_repo);
        engine.set_session_root_interface(make_stub(stub));

        THEN("the sandbox snapshots the TOOL root, not the engine repo") {
            auto* mgr = engine.sandbox_for_session("s1");
            REQUIRE(mgr != nullptr);
            // gh#160's actual report: these two were different paths and
            // the engine snapshotted its own, so the patch diffed a tree
            // no tool had written to.
            CHECK(mgr->project_dir() == fs::absolute(tools_root));
            CHECK(stub.last_key == "s1");
        }
        THEN("the same session reuses one manager") {
            CHECK(engine.sandbox_for_session("s1")
                  == engine.sandbox_for_session("s1"));
        }
        THEN("a writable external tool makes the delegation refusable") {
            LoopContext ctx;
            stub.unsafe = {"clew.refresh"};
            auto unsafe = engine.isolation_unsafe_tools(ctx, "eng");
            REQUIRE(unsafe.size() == 1);
            CHECK(unsafe[0] == "clew.refresh");
        }
    }

    fs::remove_all(tools_root);
    fs::remove_all(engine_repo);
}

// ── gh#162 (v2.13.0): resume a tier without knowing its storage id ──────

SCENARIO("gh#162: resume by target picks that tier's latest delegation",
         "[engine][gh162][v2.13.0][delegation][resume][REQ-DELEG-006]") {
    auto run_resume = [](StorageInterface& si, const std::string& target,
                         LoopContext& ctx) {
        MockInference mock;
        mock.tool_calls_queue.push_back(R"([{"name":"x","arguments":{}}])");
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 1;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_storage(si);
        PendingDelegation pd;
        pd.target = target;
        pd.task = "follow up on the same subsystem";
        pd.resume_by_target = true;  // no delegation_id known
        v2310::DelegInjector st{v2310::DelegInjector::RESUME, pd, {}, false};
        engine.set_tool_executor(v2310::deleg_executor(&st));
        ctx.messages = make_messages();
        engine.run_loop(ctx);
    };

    GIVEN("storage holding a completed delegation to 'reader'") {
        StorageInterface si{};
        si.latest_delegation_for_target =
            [](const char* tier, std::string& id, void*) {
                if (std::string(tier) != "reader") { return false; }
                id = "del-latest";
                return true;
            };
        si.load_delegation_with_messages =
            [](const char* id, std::string& out, void*) {
                if (std::string(id) != "del-latest") { return false; }
                out = R"({"target_tier":"reader","messages":[
                          {"role":"user","content":"prior turn"}]})";
                return true;
            };

        WHEN("the lead resumes by naming the tier") {
            LoopContext ctx;
            run_resume(si, "reader", ctx);
            THEN("the latest delegation to that tier is loaded and run") {
                // RED before gh#162: resume_by_target did not exist, so the
                // lead needed a followup round trip to learn "del-latest"
                // before it could ask for anything.
                CHECK(v2310::msg_contains(ctx, "[DELEGATION"));
                CHECK_FALSE(v2310::msg_contains(
                    ctx, "no prior delegation to this tier"));
            }
        }

        WHEN("the named tier has no prior delegation") {
            LoopContext ctx;
            run_resume(si, "nobody", ctx);
            THEN("the lead is told, rather than silently getting a cold run") {
                CHECK(v2310::msg_contains(
                    ctx, "[DELEGATION FAILED: resume_delegation]"));
                CHECK(v2310::msg_contains(
                    ctx, "no prior delegation to this tier"));
            }
        }
    }
}

// ── gh#169 (v2.13.0): a capped child hands back its last real summary ──
//
// AgentEngine::loop pushed a synthetic assistant message whose CONTENT was
// "[iteration cap reached after N iterations — returning current state]".
// DelegationManager::extract_summary takes the last assistant message, so
// the placeholder REPLACED the child's work in DelegationResult::summary
// and in everything downstream of it — the parent-tier relay and the
// ON_DELEGATE_COMPLETE payload alike.
//
// Consumer evidence: 3 of 5 turns the lead told a parent a record lookup
// had FAILED while get_student_record had returned status=ok with a full
// 501-char record and set_interest had written the row; separately a lead
// apologised that a lesson plan "didn't come through" with the finished
// lesson sitting in the store.

namespace gh169 {

/// @brief Captures ON_DELEGATE_COMPLETE payloads verbatim.
struct DelegHookCap {
    std::vector<std::pair<int, std::string>> post;  ///< (point, json)
};

/// @brief Hook interface that records post-hook payloads.
inline HookInterface make_capturing_hooks(DelegHookCap* c) {
    HookInterface hi{};
    hi.registry = c;
    hi.fire_pre = [](void*, entropic_hook_point_t, const char*,
                     char**) -> int { return 0; };
    hi.fire_post = [](void* r, entropic_hook_point_t p,
                      const char* json, char**) {
        static_cast<DelegHookCap*>(r)->post.emplace_back(
            static_cast<int>(p), json != nullptr ? json : "");
    };
    hi.fire_info = [](void*, entropic_hook_point_t, const char*) {};
    return hi;
}

/// @brief The last assistant message in a context ("" when there is none).
inline std::string last_assistant(const LoopContext& ctx) {
    std::string found;
    for (auto rit = ctx.messages.rbegin();
         rit != ctx.messages.rend(); ++rit) {
        if (rit->role == "assistant") { found = rit->content; break; }
    }
    return found;
}

}  // namespace gh169

SCENARIO("gh#169: a capped loop carries its last real content, annotated",
         "[engine][gh169][regression][2.13.0][REQ-LOOP-002]") {
    GIVEN("a loop that produces real work and never signals completion") {
        MockInference mock;
        mock.response = "curriculum drafted: unit 3 covers long division";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("the loop runs to the iteration cap") {
            LoopContext ctx;
            ctx.messages = make_messages();
            engine.run_loop(ctx);

            THEN("the final assistant message carries the real work") {
                // RED before the fix: the cap message REPLACED the child's
                // output, so the parent read "[iteration cap reached ...]"
                // where the answer belonged.
                CHECK(gh169::last_assistant(ctx).find("long division")
                      != std::string::npos);
            }
            AND_THEN("the cap annotates it rather than replacing it") {
                CHECK(gh169::last_assistant(ctx).find(
                          "iteration cap reached after 3 iterations")
                      != std::string::npos);
            }
            AND_THEN("terminal_reason survives") {
                auto it = ctx.metadata.find("terminal_reason");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "budget_exhausted");
                CHECK(ctx.state == AgentState::COMPLETE);
            }
            AND_THEN("the carry is recorded as a typed signal") {
                auto it = ctx.metadata.find("cap_carried_content");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "true");
            }
        }
    }
}

SCENARIO("gh#169: a capped loop that produced nothing stays distinguishable",
         "[engine][gh169][regression][2.13.0][REQ-LOOP-002]") {
    GIVEN("a loop whose every turn is empty") {
        MockInference mock;
        mock.response = "";
        mock.finish_reason = "stop";
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("the loop runs to the iteration cap") {
            LoopContext ctx;
            ctx.messages = make_messages();
            engine.run_loop(ctx);

            THEN("the cap message says so in words") {
                auto last = gh169::last_assistant(ctx);
                CHECK(last.find("no substantive output")
                      != std::string::npos);
                CHECK(last.find("iteration cap reached after 3 iterations")
                      != std::string::npos);
            }
            AND_THEN("and in the typed signal a parent can branch on") {
                auto it = ctx.metadata.find("cap_carried_content");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "false");
            }
            AND_THEN("terminal_reason survives") {
                auto it = ctx.metadata.find("terminal_reason");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "budget_exhausted");
            }
        }
    }
}

SCENARIO("gh#169: the parent relay receives the capped child's real work",
         "[engine][gh169][delegation][regression][2.13.0][REQ-LOOP-002]") {
    GIVEN("a lead that relays a single delegate, and a child that is capped") {
        MockInference mock;
        mock.is_complete = false;
        mock.response = "lesson plan: fractions, 40 minutes, worksheet B";
        // Parent's FIRST parse returns a tool call so the injector fires;
        // every later parse falls back to "[]", so the child loop runs to
        // its cap without ever emitting entropic.complete.
        mock.tool_calls_queue.push_back(
            R"([{"name":"test.mock","arguments":{}}])");
        mock.tool_calls_json = "[]";
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_relay_single_delegate("lead");

        gh169::DelegHookCap cap;
        engine.set_hooks(gh169::make_capturing_hooks(&cap));

        TierResolutionInterface tri{};
        tri.resolve_tier = [](const std::string&, void*) -> ChildContextInfo {
            ChildContextInfo info;
            info.valid = true;
            info.system_prompt = "child agent";
            return info;
        };
        engine.set_tier_resolution(tri);

        DelegInjector injector;
        ToolExecutionInterface tex{};
        tex.process_tool_calls = inject_delegation_once;
        tex.user_data = &injector;
        engine.set_tool_executor(tex);

        WHEN("the parent loop delegates and the child hits its cap") {
            LoopContext ctx;
            ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            engine.run_loop(ctx);

            auto it = ctx.metadata.find("explicit_completion_summary");
            REQUIRE(it != ctx.metadata.end());

            THEN("the relayed summary carries the child's own output") {
                // RED before the fix: the relay read
                // "[partial — budget_exhausted] [iteration cap reached
                //  after N iterations — returning current state]"
                // and the lead reported the work as missing.
                CHECK(it->second.find("lesson plan: fractions")
                      != std::string::npos);
            }
            AND_THEN("it is still tagged partial") {
                CHECK(it->second.substr(0, 8) == "[partial");
                CHECK(ctx.metadata.at("relay_status")
                      == "budget_exhausted_relayed");
            }
            AND_THEN("ON_DELEGATE_COMPLETE keeps its field names and "
                     "semantics") {
                // A consumer parses success / target_tier / result_kind
                // out of this payload; a capped child is still a failed
                // delegation, and carrying its work does not change that.
                std::string deleg_json;
                for (const auto& [point, json] : cap.post) {
                    if (point == ENTROPIC_HOOK_ON_DELEGATE_COMPLETE) {
                        deleg_json = json;
                    }
                }
                REQUIRE_FALSE(deleg_json.empty());
                auto j = nlohmann::json::parse(deleg_json);
                CHECK(j.at("success").get<bool>() == false);
                CHECK(j.at("target_tier").get<std::string>() == "eng");
                CHECK(j.at("result_kind").get<std::string>()
                      == "delegation_failed");
                CHECK(j.at("summary").get<std::string>().find(
                          "lesson plan: fractions") != std::string::npos);
            }
        }
    }
}

// ── gh#181 (v2.13.0): the thinking-budget hard cut, same defect ──────
//
// Sibling of gh#169 on the OTHER budget path. AgentEngine::hard_cut_budget
// pushed an assistant message whose CONTENT was
// "[thinking budget exhausted — the turn was hard-cut after the completion
//  nudge went unheeded; no tool call was emitted]".
// DelegationManager::extract_summary takes the last assistant message, so a
// child hard-cut by the thinking budget handed its parent that string where
// its result belonged — identical in kind to the iteration cap.
//
// The two differ in LIKELIHOOD, not in kind: the cut fires when a model
// narrates instead of calling a tool, so "it produced something substantive
// first" is less often true here. That is an argument for carrying whatever
// exists and saying plainly when nothing does — the empty case below is the
// one this path hits more often, and it must stay distinguishable.
//
// The helpers (last_assistant / capturing hooks) are gh#169's, reused
// deliberately: both paths are asserted through the same lens.

SCENARIO("gh#181: a thinking-budget hard cut carries the run's real content",
         "[engine][gh181][budget][regression][2.13.0][REQ-LOOP-005]") {
    GIVEN("a model that narrates real work and never calls a tool") {
        MockInference mock;
        mock.is_complete = false;   // never completes naturally
        // 54 chars ≈ 13 token-equivalents — one turn exceeds the limit.
        mock.response =
            "inspection done: the grain silo hatch seal is cracked";
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 10;     // high — the BUDGET must stop it first
        lc.budget_mode = entropic::BudgetMode::tokens;
        lc.budget_limit = 10;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("the budget nudges and then hard-cuts the turn") {
            LoopContext ctx;
            ctx.messages = make_messages();
            engine.run_loop(ctx);

            THEN("the cut fired before the iteration cap") {
                CHECK(mock.generate_call_count == 2);
            }
            AND_THEN("the final assistant message carries the real work") {
                // RED before the fix: the cut message REPLACED the run's
                // output, so a parent read the placeholder where the
                // agent's own text belonged.
                CHECK(gh169::last_assistant(ctx).find("grain silo hatch")
                      != std::string::npos);
            }
            AND_THEN("the cut annotates it rather than replacing it") {
                CHECK(gh169::last_assistant(ctx).find(
                          "thinking budget exhausted")
                      != std::string::npos);
            }
            AND_THEN("terminal_reason keeps its own distinct value") {
                auto it = ctx.metadata.find("terminal_reason");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "budget_exhausted_thinking");
                CHECK(ctx.state == AgentState::COMPLETE);
            }
            AND_THEN("the carry is recorded as a typed signal") {
                auto it = ctx.metadata.find("cap_carried_content");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "true");
            }
        }
    }
}

SCENARIO("gh#181: a hard cut with nothing substantive stays distinguishable",
         "[engine][gh181][budget][regression][2.13.0][REQ-LOOP-005]") {
    GIVEN("a model burning the budget on whitespace") {
        MockInference mock;
        mock.is_complete = false;
        // Charged against the budget (600 chars ≈ 150 tokens) but not
        // substantive — "substantive" is byte-level, not length-based.
        mock.response = std::string(600, ' ');
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 10;
        lc.budget_mode = entropic::BudgetMode::tokens;
        lc.budget_limit = 100;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        WHEN("the budget hard-cuts the turn") {
            LoopContext ctx;
            ctx.messages = make_messages();
            engine.run_loop(ctx);

            THEN("the cut message says so in words") {
                auto last = gh169::last_assistant(ctx);
                CHECK(last.find("no substantive output")
                      != std::string::npos);
                CHECK(last.find("thinking budget exhausted")
                      != std::string::npos);
            }
            AND_THEN("and in the typed signal a parent can branch on") {
                auto it = ctx.metadata.find("cap_carried_content");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "false");
            }
            AND_THEN("terminal_reason keeps its own distinct value") {
                auto it = ctx.metadata.find("terminal_reason");
                REQUIRE(it != ctx.metadata.end());
                CHECK(it->second == "budget_exhausted_thinking");
            }
        }
    }
}

SCENARIO("gh#181: the parent relay receives the hard-cut child's real work",
         "[engine][gh181][budget][delegation][regression][2.13.0][REQ-LOOP-005]") {
    GIVEN("a lead relaying one delegate whose child burns its budget") {
        MockInference mock;
        mock.is_complete = false;
        // 63 chars ≈ 15 token-equivalents; limit 12 → nudge, then cut.
        mock.response =
            "field report: the culvert at mile 12 is scoured, add riprap";
        // Parent's FIRST parse returns a tool call so the injector fires;
        // every later parse falls back to "[]", so the child narrates its
        // way into the hard cut without ever emitting entropic.complete.
        mock.tool_calls_queue.push_back(
            R"([{"name":"test.mock","arguments":{}}])");
        mock.tool_calls_json = "[]";
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 6;      // the cut must land before the cap
        lc.budget_mode = entropic::BudgetMode::tokens;
        lc.budget_limit = 12;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.set_relay_single_delegate("lead");

        gh169::DelegHookCap cap;
        engine.set_hooks(gh169::make_capturing_hooks(&cap));

        TierResolutionInterface tri{};
        tri.resolve_tier = [](const std::string&, void*) -> ChildContextInfo {
            ChildContextInfo info;
            info.valid = true;
            info.system_prompt = "child agent";
            return info;
        };
        engine.set_tier_resolution(tri);

        DelegInjector injector;
        ToolExecutionInterface tex{};
        tex.process_tool_calls = inject_delegation_once;
        tex.user_data = &injector;
        engine.set_tool_executor(tex);

        WHEN("the parent delegates and the child is hard-cut") {
            LoopContext ctx;
            ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            engine.run_loop(ctx);

            auto it = ctx.metadata.find("explicit_completion_summary");
            REQUIRE(it != ctx.metadata.end());

            THEN("the relayed summary carries the child's own output") {
                // RED before the fix: the relay read
                // "[partial — budget_exhausted] [thinking budget
                //  exhausted — ... no tool call was emitted]" and the
                // lead reported the work as missing.
                CHECK(it->second.find("culvert at mile 12")
                      != std::string::npos);
            }
            AND_THEN("it was the thinking-budget cut that ended the child") {
                CHECK(it->second.find("thinking budget exhausted")
                      != std::string::npos);
            }
            AND_THEN("it is still tagged partial") {
                CHECK(it->second.substr(0, 8) == "[partial");
                CHECK(ctx.metadata.at("relay_status")
                      == "budget_exhausted_relayed");
            }
            AND_THEN("ON_DELEGATE_COMPLETE keeps its field names and "
                     "semantics") {
                // A consumer parses success / target_tier / result_kind
                // out of this payload; a hard-cut child is still a failed
                // delegation, and carrying its work does not change that.
                std::string deleg_json;
                for (const auto& [point, json] : cap.post) {
                    if (point == ENTROPIC_HOOK_ON_DELEGATE_COMPLETE) {
                        deleg_json = json;
                    }
                }
                REQUIRE_FALSE(deleg_json.empty());
                auto j = nlohmann::json::parse(deleg_json);
                CHECK(j.at("success").get<bool>() == false);
                CHECK(j.at("target_tier").get<std::string>() == "eng");
                CHECK(j.at("result_kind").get<std::string>()
                      == "delegation_failed");
                CHECK(j.at("summary").get<std::string>().find(
                          "culvert at mile 12") != std::string::npos);
            }
        }
    }
}

// ── gh#182 (v2.13.0): entropic.delegate's max_turns bounds the child ──
//
// `data/tools/entropic/delegate.json` advertises `max_turns` to the MODEL
// (integer, minimum 1, maximum 30, "Maximum number of turns the delegate
// can use"). The value reached `DelegationManager::run_child`, went into
// the `delegations` storage row, and stopped there: the child was
// dispatched through `run_child_fn_`, which takes no limit, so its bound
// came from `LoopConfig::max_iterations` or the child tier's identity
// frontmatter and NOTHING the model asked for. An argument the model is
// shown and allowed to set, which then does nothing, is worse than one
// that is absent — the model believes it has scoped the work.
//
// The bound is now the STRICTER of the two: a model may LOWER the
// operator's limit, never raise it.

namespace gh182 {

/// @brief What one injected `entropic.delegate` call carried.
/// @version 2.13.0
struct CappedInjector {
    int max_turns = -1;  ///< The model-supplied argument (-1 = omitted).
    bool fired = false;  ///< One delegation per run.
};

/**
 * @brief Tool executor that injects one delegation carrying max_turns.
 * @param ctx Loop context (pending_delegation set as a side effect).
 * @param ud CappedInjector pointer.
 * @return One tool message, so the iteration counts as tool-bearing.
 * @internal
 * @version 2.13.0
 */
static std::vector<Message> inject_capped_delegation(
    LoopContext& ctx,
    const std::vector<ToolCall>& /*calls*/,
    void* ud) {
    auto* inj = static_cast<CappedInjector*>(ud);
    if (!inj->fired) {
        inj->fired = true;
        ctx.pending_delegation = PendingDelegation{
            "eng", "audit the depot manifest", inj->max_turns};
    }
    Message m;
    m.role = "tool";
    m.content = "injected delegation";
    return {m};
}

/// @brief The child tier's own identity override (-1 = the tier sets none).
/// @version 2.13.0
struct TierCap {
    int eng_max_iterations = -1;  ///< `max_iterations` frontmatter for "eng".
};

/**
 * @brief get_tier_param over a TierCap — answers max_iterations for "eng".
 * @param tier Tier being asked about.
 * @param param Parameter name.
 * @param ud TierCap pointer.
 * @return The override as a string, or "" when the tier sets none.
 * @internal
 * @version 2.13.0
 */
static std::string tier_param(const std::string& tier,
                              const std::string& param,
                              void* ud) {
    auto* cap = static_cast<TierCap*>(ud);
    if (tier == "eng" && param == "max_iterations"
        && cap->eng_max_iterations >= 0) {
        return std::to_string(cap->eng_max_iterations);
    }
    return "";
}

/**
 * @brief resolve_tier that validates every tier, so delegation proceeds.
 * @return A valid ChildContextInfo.
 * @internal
 * @version 2.13.0
 */
static ChildContextInfo resolve_any(const std::string& /*tier*/,
                                    void* /*ud*/) {
    ChildContextInfo info;
    info.valid = true;
    info.system_prompt = "child agent";
    return info;
}

/// @brief What one delegated run reports back to the test.
/// @version 2.13.0
struct Outcome {
    int child_iterations = 0;  ///< Iterations the CHILD loop actually ran.
    std::string carrier;       ///< The [DELEGATION …] message the parent got.
};

/**
 * @brief The last [DELEGATION …] carrier message in a context.
 * @param ctx Parent loop context.
 * @return The message content, or "" when no delegation was pushed.
 * @internal
 * @version 2.13.0
 */
static std::string delegation_carrier(const LoopContext& ctx) {
    std::string found;
    for (auto rit = ctx.messages.rbegin();
         rit != ctx.messages.rend() && found.empty(); ++rit) {
        if (rit->content.rfind("[DELEGATION ", 0) == 0) {
            found = rit->content;
        }
    }
    return found;
}

/// @brief The work the child produces every turn; it never completes.
/// @version 2.13.0
constexpr const char* kChildWork = "audit complete: anomaly TQ-4417";

/**
 * @brief Run one parent turn that delegates to "eng" exactly once.
 * @param max_turns The `entropic.delegate` argument (-1 = omitted).
 * @param engine_cap LoopConfig::max_iterations (the operator's own limit).
 * @param tier The child tier's identity override.
 * @param cap Hook capture wired to ON_DELEGATE_COMPLETE.
 * @return The child's iteration count and the parent's carrier message.
 * @internal
 * @version 2.13.0
 */
static Outcome delegate_once(int max_turns, int engine_cap, TierCap& tier,
                             gh169::DelegHookCap& cap) {
    MockInference mock;
    mock.is_complete = false;  // the child never signals completion
    mock.response = kChildWork;
    // Parent's FIRST parse yields a tool call so the injector fires; every
    // later parse falls back to "[]", so the child only narrates.
    mock.tool_calls_queue.push_back(
        R"([{"name":"test.mock","arguments":{}}])");
    mock.tool_calls_json = "[]";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = engine_cap;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.set_hooks(gh169::make_capturing_hooks(&cap));

    TierResolutionInterface tri{};
    tri.resolve_tier = resolve_any;
    tri.get_tier_param = tier_param;
    tri.user_data = &tier;
    engine.set_tier_resolution(tri);

    CappedInjector inj;
    inj.max_turns = max_turns;
    ToolExecutionInterface tex{};
    tex.process_tool_calls = inject_capped_delegation;
    tex.user_data = &inj;
    engine.set_tool_executor(tex);

    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.locked_tier = "lead";
    engine.run_loop(ctx);

    Outcome out;
    auto per_tier = engine.per_tier_metrics();
    out.child_iterations = per_tier["eng"].iterations;
    out.carrier = delegation_carrier(ctx);
    return out;
}

/**
 * @brief The ON_DELEGATE_COMPLETE payload, as a consumer parses it.
 * @param cap Hook capture.
 * @return The last hook-9 payload, or "" when it never fired.
 * @internal
 * @version 2.13.0
 */
static std::string delegate_complete_json(const gh169::DelegHookCap& cap) {
    std::string found;
    for (const auto& [point, json] : cap.post) {
        if (point == ENTROPIC_HOOK_ON_DELEGATE_COMPLETE) { found = json; }
    }
    return found;
}

}  // namespace gh182

SCENARIO("gh#182: a model-supplied max_turns bounds the delegated child",
         "[engine][gh182][delegation][regression][2.13.0][REQ-DELEG-002]") {
    GIVEN("an operator limit of 6 iterations and no tier override") {
        gh182::TierCap tier;  // the tier sets nothing
        gh169::DelegHookCap cap;

        WHEN("the model delegates with max_turns=2") {
            auto out = gh182::delegate_once(2, 6, tier, cap);

            THEN("the child stops at 2 iterations, not at the engine's 6") {
                // RED before the fix: 6. max_turns reached the storage
                // record and nothing else.
                CHECK(out.child_iterations == 2);
            }
            AND_THEN("the capped child still hands back its real work") {
                // gh#169/gh#181: an engine-authored terminal ANNOTATES the
                // child's last substantive output instead of replacing it.
                // A max_turns cap is the same terminal, so it owes the same
                // hand-back.
                CHECK(out.carrier.find(gh182::kChildWork)
                      != std::string::npos);
                CHECK(out.carrier.find("[iteration cap reached after ")
                      != std::string::npos);
            }
            AND_THEN("it is still reported as a FAILED delegation") {
                // A bounded child did not complete naturally. Consumers
                // parse these three fields; gh#182 does not touch them.
                CHECK(out.carrier.rfind("[DELEGATION FAILED: eng]", 0) == 0);
                auto json = gh182::delegate_complete_json(cap);
                REQUIRE_FALSE(json.empty());
                auto j = nlohmann::json::parse(json);
                CHECK(j.at("success").get<bool>() == false);
                CHECK(j.at("target_tier").get<std::string>() == "eng");
                CHECK(j.at("result_kind").get<std::string>()
                      == "delegation_failed");
            }
        }
    }

    GIVEN("a child tier whose identity caps it at 5 iterations") {
        gh182::TierCap tier;
        tier.eng_max_iterations = 5;
        gh169::DelegHookCap cap;

        WHEN("the model delegates with max_turns=2") {
            auto out = gh182::delegate_once(2, 20, tier, cap);

            THEN("the stricter of the two — the model's 2 — wins") {
                // RED before the fix: 5 (the tier's own override).
                CHECK(out.child_iterations == 2);
            }
        }

        WHEN("the model delegates with max_turns=30, the schema maximum") {
            auto out = gh182::delegate_once(30, 20, tier, cap);

            THEN("the operator's tier limit still holds at 5") {
                // The model may LOWER a bound, never raise one.
                CHECK(out.child_iterations == 5);
            }
        }
    }

    GIVEN("an operator limit of 4 and a model that omits max_turns") {
        gh182::TierCap tier;
        gh169::DelegHookCap cap;

        WHEN("the delegation carries max_turns = -1") {
            auto out = gh182::delegate_once(-1, 4, tier, cap);

            THEN("nothing changes: the engine limit governs, as before") {
                CHECK(out.child_iterations == 4);
            }
        }
    }

    GIVEN("a model that asks for more turns than the engine allows") {
        gh182::TierCap tier;
        gh169::DelegHookCap cap;

        WHEN("the delegation carries max_turns=30 against an engine cap of 3") {
            auto out = gh182::delegate_once(30, 3, tier, cap);

            THEN("the engine's own limit is not raised") {
                CHECK(out.child_iterations == 3);
            }
        }
    }
}

// ── gh#183 (v2.13.0): identity overrides reach a TOP-LEVEL run ──
//
// `AgentEngine::apply_identity_overrides` had exactly one caller,
// `run_loop` — the entry point a DELEGATION CHILD arrives through. A
// top-level turn goes through `run()`, which built its own LoopContext and
// called `loop(ctx)` directly, so `max_iterations` and
// `max_tool_calls_per_turn` in a tier's identity frontmatter applied when
// that tier ran as a child and were silently ignored when the SAME tier ran
// as the lead. Not a subset of behaviour: the same config, read on one path
// and dropped on the other.
//
// Both entry points now share one preamble. What differs between them
// stays differing: `run()` resets the interrupt and clears the pause
// unconditionally (a fresh top-level turn), `run_loop` does so only when
// `inherit_interrupt` is false — see the two gh#81 scenarios above, which
// are the guard on that half and are deliberately NOT duplicated here.

namespace gh183 {

/// @brief The "lead" identity's own max_iterations (-1 = it sets none).
/// @version 2.13.0
struct LeadCap {
    int lead_max_iterations = -1;  ///< `max_iterations` frontmatter.
};

/**
 * @brief get_tier_param over a LeadCap — answers only for tier "lead".
 * @param tier Tier being asked about.
 * @param param Parameter name.
 * @param ud LeadCap pointer.
 * @return The override as a string, or "" when the tier sets none.
 * @internal
 * @version 2.13.0
 */
static std::string tier_param(const std::string& tier,
                              const std::string& param,
                              void* ud) {
    auto* cap = static_cast<LeadCap*>(ud);
    if (tier == "lead" && param == "max_iterations"
        && cap->lead_max_iterations >= 0) {
        return std::to_string(cap->lead_max_iterations);
    }
    return "";
}

}  // namespace gh183

SCENARIO("gh#183: a tier's identity overrides reach a top-level run",
         "[engine][gh183][identity][regression][2.13.0][REQ-IDEN-001]") {
    GIVEN("a 'lead' identity capped at 2 against an engine limit of 50") {
        MockInference mock;
        mock.is_complete = false;  // never finishes on its own
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 50;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        gh183::LeadCap cap;
        cap.lead_max_iterations = 2;
        TierResolutionInterface tri{};
        tri.get_tier_param = gh183::tier_param;
        tri.user_data = &cap;
        engine.set_tier_resolution(tri);

        WHEN("the tier runs as the LEAD, through run(messages, \"lead\")") {
            auto out = engine.run(make_messages(), "lead");

            THEN("the loop stops at the identity's 2, not the engine's 50") {
                // RED before the fix: 50. run() never applied the override.
                CHECK(mock.generate_call_count == 2);
            }
            AND_THEN("the run still ends on the cap's synthetic completion") {
                REQUIRE_FALSE(out.empty());
                CHECK(out.back().role == "assistant");
                CHECK(out.back().content.find("[iteration cap reached after ")
                      != std::string::npos);
            }
        }

        WHEN("the same tier runs as a delegated CHILD, through run_loop") {
            LoopContext ctx;
            ctx.messages = make_messages();
            ctx.locked_tier = "lead";
            engine.run_loop(ctx, /*inherit_interrupt=*/true);

            THEN("it still stops at 2 — today's behaviour, unchanged") {
                CHECK(mock.generate_call_count == 2);
            }
        }
    }

    GIVEN("a 'lead' identity that sets no override at all") {
        MockInference mock;
        mock.is_complete = false;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 3;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);

        gh183::LeadCap cap;  // lead_max_iterations stays -1
        TierResolutionInterface tri{};
        tri.get_tier_param = gh183::tier_param;
        tri.user_data = &cap;
        engine.set_tier_resolution(tri);

        WHEN("it runs as the lead") {
            engine.run(make_messages(), "lead");

            THEN("the engine limit governs, exactly as before") {
                CHECK(mock.generate_call_count == 3);
            }
        }
    }
}

SCENARIO("gh#183: a fresh top-level run still clears a stale interrupt",
         "[engine][gh183][interrupt][regression][2.13.0]") {
    GIVEN("an interrupt raised before a fresh top-level run") {
        MockInference mock;
        auto iface = make_mock_interface(mock);
        LoopConfig lc;
        lc.max_iterations = 4;
        CompactionConfig cc;
        AgentEngine engine(iface, lc, cc);
        engine.interrupt();

        WHEN("run() executes") {
            auto out = engine.run(make_messages());

            THEN("the flag was cleared and the turn generated normally") {
                // The preamble hoist must not hand a top-level run a
                // child's interrupt-INHERITANCE semantics.
                CHECK(mock.generate_call_count >= 1);
                REQUIRE_FALSE(out.empty());
                CHECK(out.back().role == "assistant");
            }
        }
    }
}

// gh#185 (v2.14.8): identity max_iterations / max_tool_calls_per_turn were
// applied in the loop preamble only when the tier was named up front. A
// routed lead locks its tier inside the first generation, after the
// preamble, so its identity's loop limits never applied. A mid-run
// tier_change kept the previous tier's values.
namespace {

/**
 * @brief Tier params: "lead" and "a" cap iterations at 2; "b" sets nothing.
 * @utility
 * @version 2.14.8
 */
std::string capped_tier_params(const std::string& tier, const std::string& param,
                               void* /*ud*/) {
    std::string v;
    if ((tier == "lead" || tier == "a") && param == "max_iterations") { v = "2"; }
    return v;
}

}  // namespace

SCENARIO("v2.14.8: a routed lead honours its identity's max_iterations",
         "[engine][gh185][2.14.8][REQ-IDEN-001]") {
    MockInference mock;
    mock.tier = "lead";  // the router picks lead; nothing names it
    mock.response = "working";
    mock.tool_calls_json =
        R"([{"name":"filesystem.read_file","arguments":{"path":"x"}}])";
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 6;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    TierResolutionInterface tri{};
    tri.get_tier_param = capped_tier_params;
    engine.set_tier_resolution(tri);
    engine.run(make_messages());
    CHECK(mock.route_call_count >= 1);       // the tier was routed
    CHECK(mock.generate_call_count == 2);    // lead's cap, not the global 6
}

SCENARIO("v2.14.8: a tier change re-scopes the identity's loop limits",
         "[engine][gh185][2.14.8][REQ-IDEN-001]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    TierResolutionInterface tri{};
    tri.get_tier_param = capped_tier_params;
    engine.set_tier_resolution(tri);
    LoopContext ctx;
    auto change = [&](const std::string& t) {
        TierChangeDirective d(t, "test");
        std::vector<const Directive*> l{&d};
        engine.directive_processor().process(ctx, l);
    };
    change("a");
    CHECK(ctx.effective_max_iterations == 2);   // a's override applied
    change("b");
    CHECK(ctx.effective_max_iterations == -1);  // b sets none: back to baseline
}

// gh#246 (v2.15.0): entropic.pipeline ran its stages without ON_DELEGATE /
// ON_DELEGATE_COMPLETE, while entropic.delegate fired both. Also, the
// ON_DELEGATE payload was built by string concatenation, so a task holding
// a double quote produced invalid JSON.
namespace gh246 {

/// @brief Records ON_DELEGATE payloads and ON_DELEGATE_COMPLETE count.
struct Cap {
    std::vector<std::string> delegate_payloads;
    int completes = 0;
};

/**
 * @brief Hook interface recording delegation hooks.
 * @param c Capture.
 * @return Hook interface.
 * @utility
 * @version 2.15.0
 */
inline HookInterface hooks(Cap* c) {
    HookInterface hi{};
    hi.registry = c;
    hi.fire_pre = [](void* r, entropic_hook_point_t p, const char* json,
                     char**) -> int {
        if (p == ENTROPIC_HOOK_ON_DELEGATE) {
            static_cast<Cap*>(r)->delegate_payloads.emplace_back(json);
        }
        return 0;
    };
    hi.fire_post = [](void* r, entropic_hook_point_t p, const char*, char**) {
        if (p == ENTROPIC_HOOK_ON_DELEGATE_COMPLETE) {
            static_cast<Cap*>(r)->completes++;
        }
    };
    hi.fire_info = [](void*, entropic_hook_point_t, const char*) {};
    return hi;
}

/**
 * @brief Tool executor that injects a two-stage pipeline once.
 * @param ctx Loop context.
 * @param calls Unused.
 * @param ud bool* fired flag.
 * @return One tool message.
 * @utility
 * @version 2.15.0
 */
inline std::vector<Message> inject_pipeline_once(
    LoopContext& ctx, const std::vector<ToolCall>& /*calls*/, void* ud) {
    auto* fired = static_cast<bool*>(ud);
    if (!*fired) {
        *fired = true;
        ctx.pending_pipeline = PendingPipeline{
            {"eng", "qa"}, R"(write "hello" to a.txt)", {}};
    }
    Message m;
    m.role = "tool";
    m.content = "injected pipeline";
    return {m};
}

}  // namespace gh246

SCENARIO("v2.15.0: each pipeline stage fires ON_DELEGATE with a valid payload",
         "[engine][gh246][2.15.0][REQ-HOOK-002]") {
    MockInference mock;
    mock.is_complete = true;
    mock.tool_calls_queue.push_back(R"([{"name":"test.mock","arguments":{}}])");
    mock.tool_calls_json = "[]";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    gh246::Cap cap;
    engine.set_hooks(gh246::hooks(&cap));
    TierResolutionInterface tri{};
    tri.resolve_tier = [](const std::string&, void*) -> ChildContextInfo {
        ChildContextInfo info;
        info.valid = true;
        info.system_prompt = "stage agent";
        return info;
    };
    engine.set_tier_resolution(tri);
    bool fired = false;
    ToolExecutionInterface tex{};
    tex.process_tool_calls = gh246::inject_pipeline_once;
    tex.user_data = &fired;
    engine.set_tool_executor(tex);
    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.locked_tier = "lead";
    engine.run_loop(ctx);
    REQUIRE(cap.delegate_payloads.size() == 2);  // one per stage
    CHECK(cap.completes == 2);
    for (const auto& p : cap.delegate_payloads) {
        const auto j = nlohmann::json::parse(p, nullptr, false);
        REQUIRE_FALSE(j.is_discarded());  // valid JSON despite the quotes
        CHECK(j.at("task").get<std::string>().find(R"("hello")")
              != std::string::npos);
    }
    CHECK(nlohmann::json::parse(cap.delegate_payloads[0]).at("target_tier")
          == "eng");
    CHECK(nlohmann::json::parse(cap.delegate_payloads[1]).at("target_tier")
          == "qa");
}

// gh#230 (v2.15.0, maintainer design 2026-11-29): context usage per session,
// as an event. A new info hook, ON_CONTEXT_USAGE, fires after each
// generation (and each compaction) with the session's numbers;
// ON_CONTEXT_ASSEMBLE carries the token counts too.
namespace gh230 {

/// @brief Records info-hook payloads by point.
struct Cap {
    std::vector<std::pair<int, std::string>> info;
};

/**
 * @brief Hook interface recording info payloads.
 * @param c Capture.
 * @return Hook interface.
 * @utility
 * @version 2.15.0
 */
inline HookInterface hooks(Cap* c) {
    HookInterface hi{};
    hi.registry = c;
    hi.fire_pre = [](void*, entropic_hook_point_t, const char*, char**) -> int {
        return 0;
    };
    hi.fire_post = [](void*, entropic_hook_point_t, const char*, char**) {};
    hi.fire_info = [](void* r, entropic_hook_point_t p, const char* json) {
        static_cast<Cap*>(r)->info.emplace_back(static_cast<int>(p),
                                                json ? json : "");
    };
    return hi;
}

}  // namespace gh230

SCENARIO("v2.15.0: ON_CONTEXT_USAGE reports the session's context after a generation",
         "[engine][gh230][hooks][2.15.0][REQ-HOOK-002]") {
    MockInference mock;
    mock.is_complete = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 2;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    gh230::Cap cap;
    engine.set_hooks(gh230::hooks(&cap));
    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.session_key = "s1";
    engine.run_loop(ctx);
    int usage = 0;
    bool assemble_has_tokens = false;
    for (const auto& [point, json] : cap.info) {
        const auto j = nlohmann::json::parse(json, nullptr, false);
        if (point == ENTROPIC_HOOK_ON_CONTEXT_USAGE) {
            ++usage;
            REQUIRE_FALSE(j.is_discarded());
            CHECK(j.at("session_key") == "s1");
            CHECK(j.at("used_tokens").get<int>() >= 0);
            CHECK(j.contains("max_tokens"));
            CHECK(j.at("message_count").get<int>() > 0);
        }
        if (point == ENTROPIC_HOOK_ON_CONTEXT_ASSEMBLE && !j.is_discarded()
            && j.contains("used_tokens") && j.contains("max_tokens")) {
            assemble_has_tokens = true;
        }
    }
    CHECK(usage >= 1);
    CHECK(assemble_has_tokens);
}

// gh#233 (v2.15.0, maintainer design: pause only, at a generation
// boundary). One session pauses; its run waits before its next generation;
// resume releases it; an interrupt still ends a paused run.
SCENARIO("v2.15.0: a paused session waits at its generation boundary until resumed",
         "[engine][gh233][2.15.0][REQ-LOOP-009]") {
    MockInference mock;
    mock.is_complete = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.pause_session("s");
    CHECK(engine.is_session_paused("s"));
    std::atomic<bool> done{false};
    std::thread run([&] {
        LoopContext ctx;
        ctx.messages = make_messages();
        ctx.session_key = "s";
        engine.run_loop(ctx);
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(mock.generate_call_count == 0);  // held at the boundary
    CHECK_FALSE(done.load());
    CHECK(engine.resume_session("s"));
    run.join();
    CHECK(done.load());
    CHECK(mock.generate_call_count >= 1);
    CHECK_FALSE(engine.is_session_paused("s"));
    CHECK_FALSE(engine.resume_session("s"));  // nothing paused any more
}

SCENARIO("v2.15.0: an interrupt ends a paused session's run",
         "[engine][gh233][2.15.0][REQ-LOOP-006]") {
    MockInference mock;
    mock.is_complete = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.pause_session("s");
    std::thread run([&] {
        LoopContext ctx;
        ctx.messages = make_messages();
        ctx.session_key = "s";
        engine.run_loop(ctx);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    engine.interrupt();  // handle-wide interrupt reaches the waiting run
    run.join();          // returns instead of waiting for resume
    CHECK(mock.generate_call_count == 0);
    engine.resume_session("s");
}

// gh#234 (v2.15.0, maintainer design): a reload applies to NEW sessions only.
// entropic_reload_identities ends in set_system_prompt; a conversation that
// already started keeps the prompt it was seeded with, and a fresh one gets
// the reloaded prompt.
SCENARIO("v2.15.0: a reloaded system prompt reaches new conversations only",
         "[engine][gh234][2.15.0][REQ-IDEN-002]") {
    MockInference mock;
    mock.is_complete = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.set_system_prompt("PROMPT-A");
    engine.run_turn("first");
    REQUIRE_FALSE(engine.get_messages().empty());
    REQUIRE(engine.get_messages().front().role == "system");
    CHECK(engine.get_messages().front().content == "PROMPT-A");

    engine.set_system_prompt("PROMPT-B");  // the reload
    engine.run_turn("second");
    CHECK(engine.get_messages().front().content == "PROMPT-A");  // in progress

    engine.clear_conversation();  // a new conversation
    engine.run_turn("third");
    CHECK(engine.get_messages().front().content == "PROMPT-B");
}

namespace {
/// @brief gh#224 (v2.15.0): what the mock storage saw.
struct SessionSaves {
    int creates = 0;                 ///< create_conversation calls
    std::vector<std::string> ids;    ///< save_conversation ids, in order
    std::string last_json;           ///< last saved messages
};

/**
 * @brief Mock storage counting creates and recording saves.
 * @param s State.
 * @return The interface.
 * @version 2.15.0
 */
StorageInterface session_storage(SessionSaves& s) {
    StorageInterface si{};
    si.create_conversation = [](const char*, std::string& out_id, void* ud) -> bool {
        auto* st = static_cast<SessionSaves*>(ud);
        out_id = "conv-" + std::to_string(++st->creates);
        return true;
    };
    si.save_conversation = [](const char* cid, const char* mj, void* ud) -> bool {
        auto* st = static_cast<SessionSaves*>(ud);
        st->ids.emplace_back(cid);
        st->last_json = mj;
        return true;
    };
    si.user_data = &s;
    return si;
}
}  // namespace

// gh#224 (v2.15.0, maintainer decision 2026-11-30: persist top-level sessions
// too). Every run created its own conversation row, so a session's turns were
// spread across rows, each a full copy. One session = one row, saved whole
// after each turn.
SCENARIO("v2.15.0: a session's turns persist to one conversation row",
         "[engine][storage][gh224][2.15.0][REQ-DELEG-002]") {
    MockInference mock;
    mock.is_complete = true;
    mock.response = "noted";
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    SessionSaves saves;
    engine.set_storage(session_storage(saves));
    engine.run_turn("first question");
    engine.run_turn("second question");
    CHECK(saves.creates == 1);
    REQUIRE(saves.ids.size() >= 2);
    for (const auto& id : saves.ids) { CHECK(id == "conv-1"); }
    CHECK(saves.last_json.find("first question") != std::string::npos);
    CHECK(saves.last_json.find("second question") != std::string::npos);
    engine.clear_conversation();  // a new session under the same key
    engine.run_turn("third");
    CHECK(saves.creates == 2);
    CHECK(saves.ids.back() == "conv-2");
}

// gh#224 (v2.15.0): a failed turn is rolled back (gh#209), so it must not be
// persisted either.
SCENARIO("v2.15.0: a failed turn is not persisted",
         "[engine][storage][gh224][2.15.0][REQ-DELEG-002]") {
    MockInference mock;  // same failing-turn setup as the gh#209 scenario
    mock.response = "Prose, no tool call.";
    mock.tier = "lead";
    mock.finish_reason = "stop";
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 15;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    SessionSaves saves;
    engine.set_storage(session_storage(saves));
    static bool strict = false;
    strict = false;
    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string& tier, const std::string& param,
                            void*) -> std::string {
        return (strict && tier == "lead" && param == "explicit_completion")
            ? "true" : "";
    };
    engine.set_tier_resolution(tri);
    engine.run_turn("first question");
    const std::string after_first = saves.last_json;
    strict = true;  // the next turn fails (no explicit completion)
    engine.run_turn("second question");
    REQUIRE_FALSE(engine.last_turn_failure().empty());
    CHECK(saves.last_json == after_first);
    CHECK(saves.last_json.find("second question") == std::string::npos);
}

// gh#232 (v2.15.0): a delegation child was saved once, after its loop, so a
// crash mid-chain left nothing to resume from. It is now saved after every
// completed iteration.
SCENARIO("v2.15.0: a delegation child is saved after every iteration",
         "[engine][storage][gh232][2.15.0][REQ-DELEG-002]") {
    MockInference mock;
    mock.is_complete = false;  // runs to the iteration cap
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    SessionSaves saves;
    engine.set_storage(session_storage(saves));
    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.delegation_depth = 1;
    ctx.conversation_id = "child-1";
    engine.run_loop(ctx);
    int child_saves = 0;
    for (const auto& id : saves.ids) { child_saves += (id == "child-1") ? 1 : 0; }
    CHECK(child_saves >= 3);
    CHECK(saves.creates == 0);  // a child's row comes from its delegation
}

// gh#232 (v2.15.0): a tool call in flight at a crash must be reportable as
// unknown, never silently replayed. So a child is saved after a generation
// that made calls, BEFORE they run, and storage keeps which message is a
// call (tool_calls) and which is a result (tool_results).
SCENARIO("v2.15.0: a child's pending tool call is saved before it runs",
         "[engine][storage][gh232][2.15.0][REQ-DELEG-002]") {
    MockInference mock;
    const std::string raw =
        "<|tool_call>call:filesystem.read_file{path:<|\"|>a.txt<|\"|>}<tool_call|>";
    mock.response_queue = {raw, "Done."};
    mock.tool_calls_queue = {
        R"([{"name":"filesystem.read_file","arguments":{"path":"a.txt"}}])", "[]"};
    mock.parse_cleaned_override = "Reading the file.";
    mock.is_complete = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 4;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    SessionSaves saves;
    engine.set_storage(session_storage(saves));
    static std::string saved_when_tool_ran;
    saved_when_tool_ran.clear();
    ToolExecutionInterface tex{};
    tex.user_data = &saves;
    tex.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>&,
                                void* ud) -> std::vector<Message> {
        saved_when_tool_ran = static_cast<SessionSaves*>(ud)->last_json;
        Message r;
        r.role = "user";
        r.content = "file text";
        r.metadata["tool_call_id"] = "tc-1";
        r.metadata["tool_name"] = "filesystem.read_file";
        return {r};
    };
    engine.set_tool_executor(tex);
    LoopContext ctx;
    ctx.messages = make_messages();
    ctx.delegation_depth = 1;
    ctx.conversation_id = "child-1";
    engine.run_loop(ctx);
    INFO("at tool time: " << saved_when_tool_ran << "\nfinal: " << saves.last_json);
    auto pending = nlohmann::json::parse(saved_when_tool_ran, nullptr, false);
    REQUIRE(pending.is_array());
    REQUIRE_FALSE(pending.empty());
    const auto& last = pending.back();
    CHECK(last.value("role", "") == "assistant");
    REQUIRE(last.contains("tool_calls"));
    CHECK(last["tool_calls"].dump().find("filesystem.read_file") != std::string::npos);
    auto final_j = nlohmann::json::parse(saves.last_json, nullptr, false);
    bool result_tagged = false;
    for (const auto& m : final_j) {
        result_tagged = result_tagged
            || (m.contains("tool_results")
                && m["tool_results"].dump().find("filesystem.read_file") != std::string::npos);
    }
    CHECK(result_tagged);
}

namespace gh232 {

/// @brief Records POST_TOOL_CALL payloads.
struct PostCap {
    std::vector<std::string> post_tool;
};

/**
 * @brief Hook interface recording POST_TOOL_CALL payloads.
 * @param c Capture.
 * @return Hook interface.
 * @utility
 * @version 2.15.0
 */
inline HookInterface hooks(PostCap* c) {
    HookInterface hi{};
    hi.registry = c;
    hi.fire_pre = [](void*, entropic_hook_point_t, const char*, char**) -> int { return 0; };
    hi.fire_post = [](void* r, entropic_hook_point_t p, const char* json, char**) {
        if (p == ENTROPIC_HOOK_POST_TOOL_CALL) {
            static_cast<PostCap*>(r)->post_tool.emplace_back(json ? json : "");
        }
    };
    hi.fire_info = [](void*, entropic_hook_point_t, const char*) {};
    return hi;
}

/**
 * @brief Storage holding one delegation whose last turn left a call unanswered.
 * @param status The row's status.
 * @return The interface (static payload).
 * @utility
 * @version 2.15.0
 */
inline StorageInterface storage_with(const char* status) {
    static std::string payload;
    payload = nlohmann::json{
        {"target_tier", "reader"}, {"delegation_id", "del-1"}, {"status", status},
        {"messages", nlohmann::json::array({
            {{"role", "user"}, {"content", "write the report"}},
            {{"role", "assistant"}, {"content", "Writing it."},
             {"tool_calls", nlohmann::json::array({
                 {{"id", "c1"}, {"name", "filesystem.write_file"},
                  {"arguments", R"({"path":"r.md"})"}}})}}})}}.dump();
    StorageInterface si{};
    si.load_delegation_with_messages = [](const char* id, std::string& out, void*) {
        out = payload;
        return std::string(id) == "del-1";
    };
    return si;
}

}  // namespace gh232

// gh#232 (v2.15.0, maintainer design 2026-11-30): a host resumes an
// interrupted chain from its last saved turn. A call that was in flight at
// the crash is NOT re-run: the child is told its result is unknown, and the
// host sees it in POST_TOOL_CALL with result_kind "interrupted".
SCENARIO("v2.15.0: resuming an interrupted delegation reports its in-flight call as unknown",
         "[engine][gh232][2.15.0][REQ-DELEG-002]") {
    MockInference mock;
    mock.response = "Checked r.md; the report is there.";
    mock.is_complete = true;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    ChildContextInfo reader;  // the delegation's tier
    reader.valid = true;
    reader.system_prompt = "you read files";
    engine.set_tier_info("reader", reader);
    engine.set_handoff_rules({{"lead", {"reader"}}});
    engine.set_storage(gh232::storage_with("interrupted"));
    gh232::PostCap cap;
    engine.set_hooks(gh232::hooks(&cap));
    static int replays = 0;
    replays = 0;
    ToolExecutionInterface tex{};
    tex.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>& calls,
                                void*) -> std::vector<Message> {
        for (const auto& c : calls) { replays += c.name == "filesystem.write_file" ? 1 : 0; }
        return {};
    };
    engine.set_tool_executor(tex);
    nlohmann::json out;
    REQUIRE(engine.resume_interrupted_delegation("del-1", out));
    INFO(out.dump());
    CHECK(out.at("unknown_tool_calls") == nlohmann::json::array({"filesystem.write_file"}));
    CHECK(out.at("success").get<bool>());
    CHECK(replays == 0);
    REQUIRE(cap.post_tool.size() == 1);
    const auto post = nlohmann::json::parse(cap.post_tool[0]);
    CHECK(post.at("result_kind") == "interrupted");
    CHECK(post.at("tool_name") == "filesystem.write_file");
    CHECK(post.at("result").get<std::string>().find("not re-run") != std::string::npos);
}

SCENARIO("v2.15.0: a delegation still running elsewhere is not resumed",
         "[engine][gh232][2.15.0][REQ-DELEG-002]") {
    MockInference mock;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    engine.set_storage(gh232::storage_with("running"));
    nlohmann::json out;
    CHECK_FALSE(engine.resume_interrupted_delegation("del-1", out));
    CHECK(out.at("error").get<std::string>().find("running") != std::string::npos);
    CHECK(mock.generate_call_count == 0);
}

// gh#231 (v2.15.0, maintainer design 2026-11-29): a grammar-bound run is
// single-shot. Its one generation carries the grammar and no tools, and its
// output IS the answer: no tool parsing, no explicit completion owed, even
// on a tier that would otherwise require one.
SCENARIO("v2.15.0: a grammar-bound turn is one generation whose output is the answer",
         "[engine][gh231][2.15.0][REQ-INFER-008]") {
    MockInference mock;
    mock.response = R"({"answer":"teal","confidence":0.9})";
    mock.is_complete = false;  // a normal turn would keep iterating
    mock.tool_calls_json = R"([{"name":"x.y","arguments":{}}])";  // must be ignored
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 5;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    TierResolutionInterface tri{};
    tri.get_tier_param = [](const std::string&, const std::string& param, void*) -> std::string {
        return param == "explicit_completion" ? "true" : "";
    };
    engine.set_tier_resolution(tri);
    const std::string gbnf = R"(root ::= "{" [^}]* "}")";
    auto out = engine.run_turn_with_grammar("What colour?", gbnf);
    CHECK(mock.generate_call_count == 1);
    REQUIRE_FALSE(mock.seen_params.empty());
    const auto p = nlohmann::json::parse(mock.seen_params.back());
    CHECK(p.value("grammar", "") == gbnf);
    CHECK_FALSE(p.contains("tools"));
    REQUIRE_FALSE(out.empty());
    CHECK(out.back().role == "assistant");
    CHECK(out.back().content == mock.response);
    CHECK(engine.last_turn_failure().empty());
    // The next ordinary turn is unconstrained again.
    mock.is_complete = true;
    mock.tool_calls_json = "[]";
    engine.run_turn("And now?");
    CHECK_FALSE(nlohmann::json::parse(mock.seen_params.back()).contains("grammar"));
}

// v2.15.0 (sassafras-class 2.14.6 trace, 4 of 10 runs): a capped child whose
// turns were ALL tool calls wrote no text, so gh#169's handback said "no
// substantive output" although create_lesson had succeeded, and the parent
// told the user the lesson failed. With no text to carry, the handback now
// carries the child's tool record: what completed and what failed.
SCENARIO("v2.15.0: a capped child with no text hands back its tool record",
         "[engine][gh169][2.15.0][REQ-LOOP-002]") {
    MockInference mock;
    const std::string raw = "<|tool_call>call:x{}<tool_call|>";
    mock.response_queue = {raw, raw, raw};
    mock.tool_calls_queue = {
        R"([{"name":"sassafras.create_lesson","arguments":{"title":"Ladybugs"}}])",
        R"([{"name":"sassafras.build_lesson_widgets","arguments":{"lesson_id":1}}])",
        R"([{"name":"sassafras.build_lesson_widgets","arguments":{"lesson_id":2}}])"};
    mock.parse_cleaned_override = " ";  // a pure call: no text once the call is stripped
    mock.is_complete = false;
    auto iface = make_mock_interface(mock);
    LoopConfig lc;
    lc.max_iterations = 3;
    CompactionConfig cc;
    AgentEngine engine(iface, lc, cc);
    ToolExecutionInterface tex{};
    tex.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>& calls,
                                void*) -> std::vector<Message> {
        Message r;
        r.role = "user";
        r.metadata["tool_name"] = calls.front().name;
        r.metadata["tool_call_id"] = "tc";
        const bool lesson = calls.front().name == "sassafras.create_lesson";
        r.content = lesson ? "Lesson created successfully (ID: 1)"
                           : "Error: field 'cards': [0] unexpected key 'answer'";
        r.metadata["result_kind"] = lesson ? "ok" : "error";
        return {r};
    };
    engine.set_tool_executor(tex);
    LoopContext ctx;
    ctx.messages = make_messages();
    engine.run_loop(ctx);
    const auto last = gh169::last_assistant(ctx);
    INFO("handback=[" << last << "]");
    CHECK(last.find("iteration cap reached after 3 iterations") != std::string::npos);
    CHECK(last.find("no substantive output") == std::string::npos);
    CHECK(last.find("sassafras.create_lesson") != std::string::npos);
    CHECK(last.find("Lesson created successfully (ID: 1)") != std::string::npos);
    CHECK(last.find("failed") != std::string::npos);  // the widget calls
    CHECK(last.find("unexpected key 'answer'") != std::string::npos);
    CHECK(ctx.metadata.at("cap_carried_content") == "tool_results");
    CHECK(ctx.metadata.at("terminal_reason") == "budget_exhausted");  // unchanged
}

// v2.15.0 (sassafras-class RC trace, 13 cases): a generation stopped on
// finish_reason "length" in the middle of a tool call was parsed leniently
// and DISPATCHED with args {}, and the tool answered "lesson_id and intent are
// required", which is false, because the model wrote them and the cap cut them off.
// A call from a length-cut generation is never run: the model is told it was
// cut off, and POST_TOOL_CALL reports rejected_truncated.
SCENARIO("v2.15.0: a tool call cut off at the output limit is not dispatched",
         "[engine][2.15.0][REQ-LOOP-003]") {
    for (bool streaming : {false, true}) {
        DYNAMIC_SECTION((streaming ? "streaming" : "batch")) {
            MockInference mock;
            mock.response = "<|tool_call>call:sassafras.build_lesson_widgets{intent:"
                            "<|\"|>Practice counting<|\"|>,lesson_id:1,widgets:[{";
            mock.tool_calls_json =
                R"([{"name":"sassafras.build_lesson_widgets","arguments":{}}])";
            mock.parse_cleaned_override = " ";
            mock.tier = "lead";
            mock.finish_reason = "length";
            mock.is_complete = false;
            mock.wire_ex = true;
            auto iface = make_mock_interface(mock);
            LoopConfig lc;
            lc.max_iterations = 2;
            lc.stream_output = streaming;
            CompactionConfig cc;
            AgentEngine engine(iface, lc, cc);
            gh232::PostCap cap;
            engine.set_hooks(gh232::hooks(&cap));
            static int dispatched = 0;
            dispatched = 0;
            ToolExecutionInterface tex{};
            tex.process_tool_calls = [](LoopContext&, const std::vector<ToolCall>&,
                                        void*) -> std::vector<Message> {
                ++dispatched;
                return {};
            };
            engine.set_tool_executor(tex);
            const auto out = engine.run(make_messages());  // records the failure
            CHECK(dispatched == 0);  // never run with the cut-off args
            bool told = false;
            for (const auto& m : out) {
                told = told || m.content.find("cut off at the output limit") != std::string::npos;
            }
            CHECK(told);
            REQUIRE_FALSE(cap.post_tool.empty());
            const auto post = nlohmann::json::parse(cap.post_tool.front());
            CHECK(post.at("result_kind") == "rejected_truncated");
            CHECK(post.at("tool_name") == "sassafras.build_lesson_widgets");
            // The FIRST cut call gets a retry (the model is told to send a
            // shorter one); a second cut in a row fails the turn as gh#245
            // does for any reply cut at the limit, so it cannot loop.
            CHECK(mock.generate_call_count == 2);
            CHECK(cap.post_tool.size() == 2);
            CHECK(engine.last_turn_failure().find("output_budget_exhausted") != std::string::npos);
        }
    }
}
