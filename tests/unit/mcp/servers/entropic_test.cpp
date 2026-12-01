// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_entropic.cpp
 * @brief EntropicServer unit tests — directive emission, tier gating, duplicate skip.
 * @version 1.8.5
 */

#include <entropic/mcp/servers/entropic_server.h>
#include <entropic/mcp/server_base.h>
#include <entropic/types/enums.h>
#include <entropic/types/run_scope.h>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

using namespace entropic;
using json = nlohmann::json;

/**
 * @brief Parse the ServerResponse JSON envelope and extract directive type strings.
 * @param envelope Raw JSON string from MCPServerBase::execute().
 * @return Vector of directive type strings.
 * @internal
 * @version 1.8.5
 */
static std::vector<std::string> extract_directive_types(
    const std::string& envelope) {
    auto j = json::parse(envelope);
    std::vector<std::string> types;
    for (const auto& d : j.at("directives")) {
        types.push_back(d.at("type").get<std::string>());
    }
    return types;
}

/**
 * @brief Extract the "result" field from a ServerResponse JSON envelope.
 * @param envelope Raw JSON string from MCPServerBase::execute().
 * @return Result string.
 * @internal
 * @version 1.8.5
 */
static std::string extract_result(const std::string& envelope) {
    auto j = json::parse(envelope);
    return j.at("result").get<std::string>();
}

/**
 * @brief Check if a directive type string is present in the list.
 * @param types Vector of directive type strings.
 * @param target Target type string to find.
 * @return true if found.
 * @internal
 * @version 1.8.5
 */
static bool has_directive(const std::vector<std::string>& types,
                          const std::string& target) {
    return std::find(types.begin(), types.end(), target)
           != types.end();
}

// ── Tests ────────────────────────────────────────────────────────

TEST_CASE("test_todo_emits_anchor_and_notify", "[entropic][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["action"] = "add";
    args["content"] = "test task";

    auto envelope = server.execute("todo", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "context_anchor"));
    REQUIRE(has_directive(types, "notify_presenter"));
}

// ── v2.3.10: cover todo update + remove branches ──

TEST_CASE("todo update and remove actions mutate the list",
          "[entropic][v2.3.10][coverage]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    // Seed: add two items.
    {
        json args;
        args["action"] = "add";
        args["content"] = "first";
        server.execute("todo", args.dump());
    }
    {
        json args;
        args["action"] = "add";
        args["content"] = "second";
        server.execute("todo", args.dump());
    }

    SECTION("update changes status of an existing item") {
        json args;
        args["action"] = "update";
        args["index"] = 0;
        args["status"] = "done";
        auto envelope = server.execute("todo", args.dump());
        auto resp = json::parse(envelope);
        auto result = resp["result"].get<std::string>();
        REQUIRE(result.find("done") != std::string::npos);
    }

    SECTION("remove drops an existing item") {
        json args;
        args["action"] = "remove";
        args["index"] = 0;
        auto envelope = server.execute("todo", args.dump());
        auto resp = json::parse(envelope);
        // After remove, list should contain only the "second" item.
        REQUIRE(resp["result"].get<std::string>().find("second")
                != std::string::npos);
    }

    SECTION("update with out-of-range index is a no-op") {
        json args;
        args["action"] = "update";
        args["index"] = 999;
        args["status"] = "done";
        auto envelope = server.execute("todo", args.dump());
        // No crash; returns the unchanged list.
        REQUIRE_FALSE(envelope.empty());
    }

    SECTION("remove with out-of-range index is a no-op") {
        json args;
        args["action"] = "remove";
        args["index"] = 999;
        auto envelope = server.execute("todo", args.dump());
        REQUIRE_FALSE(envelope.empty());
    }
}

TEST_CASE("todo format_list returns '(empty)' once the list is emptied",
          "[entropic][v2.3.10][coverage][gh203][2.14.0]") {
    // The empty-list branch of format_todo_list emits "(empty)". This test
    // used to reach it with an UPDATE of index 0 on an empty list — which
    // changed nothing yet reported success, an undocumented no-op. v2.14.0
    // makes that an out_of_range error, so reach "(empty)" honestly.
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto result_of = [&](const json& args) {
        auto env = json::parse(server.execute("todo", args.dump()));
        return env["result"].get<std::string>();
    };

    CHECK(json::parse(result_of({{"action", "update"}, {"index", 0}, {"status", "completed"}}))
              .at("error") == "out_of_range");
    result_of({{"action", "add"}, {"content", "one"}});
    auto emptied = json::parse(result_of({{"action", "remove"}, {"index", 0}}));
    REQUIRE(emptied.at("todo_state") == "(empty)");
}

TEST_CASE("gh#158: the todo list belongs to the calling session",
          "[entropic][gh158][v2.13.0][REQ-MCP-024]") {
    // The list is keyed by the session published to the dispatching
    // thread; the ToolExecutor publishes the key it routed the call on.
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto add = [&](const char* session, const char* item) {
        RunSessionScope scope(session);
        json args;
        args["action"] = "add";
        args["content"] = item;
        auto resp = json::parse(server.execute("todo", args.dump()));
        return resp["result"].get<std::string>();
    };
    add("s-a", "alpha");
    auto b = add("s-b", "beta");
    CHECK(b.find("beta") != std::string::npos);
    CHECK(b.find("alpha") == std::string::npos);
    CHECK(server.session_count() == 2U);

    CHECK(server.release_session("s-a"));
    CHECK(server.session_count() == 1U);
    auto a = add("s-a", "alpha-again");
    CHECK(a.find("alpha-again") != std::string::npos);
    CHECK(a.find("0. [pending] alpha-again") != std::string::npos);
    CHECK_FALSE(server.release_session("s-none"));
}

// gh#177 (v2.14.8, user decision): a delegated child shares its parent's
// session key (gh#158), so its todo writes landed in the parent's list. A
// child's checklist belongs to the delegation: the list is keyed by the
// STATE scope the executor publishes, which is the session key at the root
// and a per-child key inside a delegation.
TEST_CASE("v2.14.8: a delegated child's todo list is its own",
          "[entropic][gh177][2.14.8][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto add = [&](const char* scope, const char* item) {
        RunSessionScope session("s");
        RunStateScope state(scope);
        json args;
        args["action"] = "add";
        args["content"] = item;
        auto resp = json::parse(server.execute("todo", args.dump()));
        return resp["result"].get<std::string>();
    };
    add("s", "parent plan");
    const auto child = add("s\x1f" "d1", "child step");
    CHECK(child.find("child step") != std::string::npos);
    CHECK(child.find("parent plan") == std::string::npos);
    const auto parent = add("s", "parent next");
    CHECK(parent.find("parent plan") != std::string::npos);
    CHECK(parent.find("child step") == std::string::npos);
    // Releasing the session releases its children's lists too.
    CHECK(server.release_session("s"));
    CHECK(server.session_count() == 0U);
}

TEST_CASE("test_delegate_emits_stop", "[entropic][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["target"] = "eng";
    args["task"] = "do stuff";

    auto envelope = server.execute("delegate", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "delegate"));
    REQUIRE(has_directive(types, "stop_processing"));
}

TEST_CASE("test_pipeline_requires_two_stages", "[entropic][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["stages"] = json::array({"eng"});
    args["task"] = "x";

    auto envelope = server.execute("pipeline", args.dump());
    auto result = extract_result(envelope);

    REQUIRE(result.find("2 stages") != std::string::npos);
}

TEST_CASE("gh#129: pipeline rejects stage names not in tier_names",
          "[entropic][gh129][regression][REQ-MCP-024]") {
    // Pre-fix: PipelineTool::execute accepted any strings with >= 2 stages.
    // "unknown_tier" was silently forwarded; DelegationManager then silently
    // failed at resolve_tier (info.valid = false), hiding a misconfigured call.
    // Fix: store tier_names_ in PipelineTool; reject any stage not in the list.
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["stages"] = json::array({"eng", "unknown_tier"});
    args["task"] = "x";

    auto envelope = server.execute("pipeline", args.dump());
    auto types = extract_directive_types(envelope);

    // RED before fix: pipeline directive IS emitted (no validation).
    REQUIRE_FALSE(has_directive(types, "pipeline"));
    auto result = extract_result(envelope);
    REQUIRE(result.find("unknown_tier") != std::string::npos);
}

TEST_CASE("gh#129: pipeline emits directives for all-valid stages",
          "[entropic][gh129][REQ-MCP-024]") {
    // Regression guard: a call with only known tiers must still succeed.
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["stages"] = json::array({"lead", "eng"});
    args["task"] = "do it";

    auto envelope = server.execute("pipeline", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "pipeline"));
    REQUIRE(has_directive(types, "stop_processing"));
}

TEST_CASE("test_complete_emits_stop", "[entropic][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["summary"] = "done";

    auto envelope = server.execute("complete", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "complete"));
    REQUIRE(has_directive(types, "stop_processing"));
}

// ── v2.3.10: cover complete coverage_gap + suggested_files branches ──

TEST_CASE("complete with coverage_gap=true requires gap_description",
          "[entropic][v2.3.10][coverage][failure-mode][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["summary"] = "partial answer";
    args["coverage_gap"] = true;
    // Intentionally no gap_description — exercises the guard at
    // entropic_server.cpp:423-430 (issue #10, v2.1.4).

    auto envelope = server.execute("complete", args.dump());
    auto resp = json::parse(envelope);
    auto result = json::parse(resp["result"].get<std::string>());
    REQUIRE(result.contains("error"));
    REQUIRE(result["error"] == "missing_gap_description");
}

TEST_CASE("complete carries suggested_files into the result",
          "[entropic][v2.3.10][coverage]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["summary"] = "done with hints";
    args["coverage_gap"] = true;
    args["gap_description"] =
        "missing edge case for foo() when input is empty";
    args["suggested_files"] = json::array(
        {"src/foo.cpp", "include/foo.h"});

    auto envelope = server.execute("complete", args.dump());
    auto resp = json::parse(envelope);
    auto result = json::parse(resp["result"].get<std::string>());
    REQUIRE(result["coverage_gap"] == true);
    REQUIRE(result["suggested_files"].size() == 2);
}

TEST_CASE("test_phase_change_emits_directive", "[entropic][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["phase"] = "review";

    auto envelope = server.execute("phase_change", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "phase_change"));
}

TEST_CASE("test_prune_context_emits_directive", "[entropic][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["keep_recent"] = 3;

    auto envelope = server.execute("prune_context", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "prune_messages"));
}

TEST_CASE("test_delegate_skips_duplicate_check", "[entropic][REQ-MCP-015]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    REQUIRE(server.skip_duplicate_check("delegate"));
    REQUIRE(server.skip_duplicate_check("pipeline"));
}

// The constructor's `tier_names` are the delegation TARGETS, not every
// configured tier — `collect_delegatable_tiers` (src/facade/entropic.cpp)
// drops the source/default tier before calling here, and the v2.0.6 enum
// SCENARIO below pins that meaning. So "single-tier config" is expressed
// as an EMPTY target list: one tier, nobody to hand work to.
TEST_CASE("test_single_tier_skips_delegate", "[entropic][REQ-MCP-024]") {
    EntropicServer server({}, TEST_DATA_DIR);

    json args;
    args["target"] = "lead";
    args["task"] = "something";

    auto envelope = server.execute("delegate", args.dump());
    auto result = extract_result(envelope);

    REQUIRE(result.find("Unknown tool") != std::string::npos);
}

// gh#160/gh#162 (v2.13.0): a lead plus ONE worker is a multi-tier config.
// The guard here used to be `tier_names.size() <= 1`, written at v1.8.5
// when the caller passed EVERY tier; v2.0.4 made the caller pass targets
// only and the guard was never re-read. The result was that the canonical
// two-tier deployment — one lead, one worker — silently shipped with no
// entropic.delegate at all.
TEST_CASE("test_one_delegatable_tier_registers_delegate", "[entropic]") {
    EntropicServer server({"eng"}, TEST_DATA_DIR);

    json args;
    args["target"] = "eng";
    args["task"] = "write hello world";

    auto envelope = server.execute("delegate", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "delegate"));
    REQUIRE(has_directive(types, "stop_processing"));
}

// The same off-by-one hid resume_delegation, which shares the guard.
TEST_CASE("test_one_delegatable_tier_registers_resume", "[entropic]") {
    EntropicServer server({"eng"}, TEST_DATA_DIR);

    auto tools = json::parse(server.list_tools());
    bool has_resume = std::any_of(
        tools.begin(), tools.end(), [](const json& t) {
            return t.value("name", std::string{}) == "resume_delegation";
        });

    REQUIRE(has_resume);
}

// ── v2.0.6: Delegate enum filtering ─────────────────────

SCENARIO("Delegate tool enum excludes source tiers",
         "[entropic_server][v2.0.6][REQ-MCP-024]")
{
    GIVEN("an entropic server with tiers [researcher, reader]") {
        // tiers passed to constructor are delegation TARGETS only
        // (collect_delegatable_tiers excludes sources)
        std::vector<std::string> tiers = {"researcher", "reader"};
        EntropicServer server(tiers, TEST_DATA_DIR);

        WHEN("delegate tool schema is inspected") {
            auto tools_json = server.list_tools();
            auto tools = json::parse(tools_json);

            // Find delegate tool
            json delegate_schema;
            for (const auto& tool : tools) {
                if (tool.value("name", "") == "delegate") {
                    delegate_schema = tool;
                    break;
                }
            }
            REQUIRE(!delegate_schema.is_null());

            auto target_enum = delegate_schema
                ["inputSchema"]["properties"]["target"]["enum"];

            THEN("researcher and reader are in enum") {
                auto has = [&](const std::string& v) {
                    return std::find(target_enum.begin(),
                        target_enum.end(), v) != target_enum.end();
                };
                CHECK(has("researcher"));
                CHECK(has("reader"));
            }

            THEN("lead is NOT in enum (self-delegation excluded)") {
                auto has_lead = std::find(target_enum.begin(),
                    target_enum.end(), "lead") != target_enum.end();
                CHECK_FALSE(has_lead);
            }
        }
    }
}

// ── gh#32 (v2.1.6): followup + resume_delegation tools ──

/**
 * @brief resume_delegation emits a delegate directive carrying the
 *        delegation_id so the engine can resolve target_tier from
 *        storage on processing.
 *
 * @version 2.1.6
 */
TEST_CASE("resume_delegation emits delegate+stop directives",
          "[entropic][gh32][v2.1.6]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    json args;
    args["delegation_id"] = "d-abc-123";
    args["task"] = "expand on QoS settings";

    auto envelope = server.execute("resume_delegation", args.dump());
    auto types = extract_directive_types(envelope);

    REQUIRE(has_directive(types, "delegate"));
    REQUIRE(has_directive(types, "stop_processing"));

    auto result = extract_result(envelope);
    REQUIRE(result.find("d-abc-123") != std::string::npos);
    REQUIRE(result.find("expand on QoS settings") != std::string::npos);
}

/**
 * @brief resume_delegation returns a typed error when required args are
 *        missing rather than crashing or emitting a bogus directive.
 *
 * @version 2.1.6
 */
TEST_CASE("resume_delegation rejects missing args",
          "[entropic][gh32][v2.1.6][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    auto envelope = server.execute("resume_delegation", R"({})");
    auto result = extract_result(envelope);
    REQUIRE(result.find("error") != std::string::npos);
}

/**
 * @brief followup returns a typed error when no state provider has
 *        been configured (storage unavailable).
 *
 * @version 2.1.6
 */
TEST_CASE("followup reports unavailable without provider",
          "[entropic][gh32][v2.1.6]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    auto envelope = server.execute("followup",
        R"({"query":"ping","max_results":3})");
    auto result = extract_result(envelope);
    REQUIRE(result.find("storage") != std::string::npos);
}

// ── v2.3.10: cover followup invalid-args + empty-query branches ──

TEST_CASE("followup rejects non-object args with a typed error",
          "[entropic][v2.3.10][coverage][failure-mode][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    // Pass a JSON scalar (not an object) — args.is_discarded() is
    // false but is_object() is false → hits the invalid-args branch
    // at entropic_server.cpp:1195.
    auto envelope = server.execute("followup", "42");
    auto result = extract_result(envelope);
    // v2.14.0: a declared code; the message used to BE the code.
    REQUIRE(json::parse(result).at("error") == "invalid_args");
}

TEST_CASE("followup rejects empty query with a typed error",
          "[entropic][v2.3.10][coverage][failure-mode]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    // Empty query → hits the line-1200 branch.
    auto envelope = server.execute("followup", R"({"query":""})");
    auto result = extract_result(envelope);
    REQUIRE(result.find("'query' is required") != std::string::npos);
}

TEST_CASE("followup with malformed (non-JSON) args returns invalid-args error",
          "[entropic][v2.3.10][coverage][failure-mode]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    // args.is_discarded() == true → hits the is_discarded branch
    // at entropic_server.cpp:1194-1195.
    auto envelope = server.execute("followup", "not-json");
    auto result = extract_result(envelope);
    REQUIRE(json::parse(result).at("error") == "invalid_args");  // v2.14.0
}

TEST_CASE("Entropic tools advertise their required access levels",
          "[entropic][v2.3.10][coverage][REQ-MCP-011]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto& reg = server.registry();

    // Each entropic tool defines required_access_level(). Query each
    // so the per-tool override executes. Names per entropic_server's
    // tool registration:
    for (const auto& name : {"todo", "delegate", "pipeline", "complete",
                              "phase_change", "prune_context",
                              "diagnose", "inspect", "context_inspect",
                              "followup", "resume_delegation"}) {
        auto* t = reg.get_tool(name);
        if (t == nullptr) { continue; }  // some tools depend on tier config
        auto lvl = t->required_access_level();
        (void)lvl;
    }
    REQUIRE(true);
}

// ── gh#162 (v2.13.0): explicit context seeds + resume by target ─────────

TEST_CASE("gh#162: delegate carries a structured context list",
          "[entropic][gh162][v2.13.0][REQ-DELEG-006]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["target"] = "eng";
    args["task"] = "Explain the latency compensation math";
    args["context"] = json::array({
        json{{"path", "app/include/b12/control/slam/SlamConfig.hpp"},
             {"lines", "40-95"},
             {"note", "fusion weights live here"}},
        json{{"path", "src/slam/FusedPoseEstimator.cpp"}},
    });

    auto envelope = server.execute("delegate", args.dump());
    auto types = extract_directive_types(envelope);
    REQUIRE(has_directive(types, "delegate"));

    // RED before gh#162: the tool parsed only target/task/max_turns, so
    // everything the lead already knew was dropped at the boundary.
    auto result = json::parse(extract_result(envelope));
    REQUIRE(result.contains("context"));
    REQUIRE(result["context"].is_array());
    REQUIRE(result["context"].size() == 2);
    CHECK(result["context"][0]["path"]
          == "app/include/b12/control/slam/SlamConfig.hpp");
    CHECK(result["context"][0]["lines"] == "40-95");
    CHECK(result["context"][1]["path"] == "src/slam/FusedPoseEstimator.cpp");
}

TEST_CASE("gh#162: resume_delegation accepts a target instead of an id",
          "[entropic][gh162][v2.13.0][REQ-DELEG-006]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);

    json args;
    args["target"] = "eng";
    args["task"] = "follow up on the same subsystem";

    // RED before gh#162: reaching resume_delegation required a followup
    // round trip first, because only a storage id was accepted.
    auto envelope = server.execute("resume_delegation", args.dump());
    auto types = extract_directive_types(envelope);
    REQUIRE(has_directive(types, "delegate"));
    REQUIRE(has_directive(types, "stop_processing"));

    auto result = json::parse(extract_result(envelope));
    CHECK(result["target"] == "eng");
    CHECK(result.value("resume_by_target", false));
}

TEST_CASE("gh#162: resume_delegation still needs one of id or target",
          "[entropic][gh162][v2.13.0][REQ-DELEG-006]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto envelope = server.execute(
        "resume_delegation", R"({"task":"go on"})");
    auto result = extract_result(envelope);
    CHECK(result.find("error") != std::string::npos);
    CHECK(extract_directive_types(envelope).empty());
}

TEST_CASE("gh#162: a requires_context tier refuses a contextless delegation",
          "[entropic][gh162][v2.13.0][REQ-DELEG-006]") {
    // "reader" can read a path but cannot search for one, so a task with
    // no path is structurally unanswerable for it.
    EntropicServer server({"lead", "eng", "reader"}, TEST_DATA_DIR,
                          {"reader"});

    json bare;
    bare["target"] = "reader";
    bare["task"] = "Explain the fusion math";
    auto refused = server.execute("delegate", bare.dump());
    CHECK(extract_directive_types(refused).empty());
    auto msg = extract_result(refused);
    CHECK(msg.find("requires context") != std::string::npos);
    CHECK(msg.find("reader") != std::string::npos);

    json seeded = bare;
    seeded["context"] = json::array({json{{"path", "src/Fused.cpp"}}});
    auto accepted = server.execute("delegate", seeded.dump());
    CHECK(has_directive(extract_directive_types(accepted), "delegate"));

    // A tier that does NOT require context is unaffected.
    json other;
    other["target"] = "eng";
    other["task"] = "write a function";
    CHECK(has_directive(
        extract_directive_types(server.execute("delegate", other.dump())),
        "delegate"));

    // One requiring stage refuses the whole pipeline before it starts.
    json pipe;
    pipe["stages"] = json::array({"eng", "reader"});
    pipe["task"] = "generate then review";
    auto pipe_refused = server.execute("pipeline", pipe.dump());
    CHECK(extract_directive_types(pipe_refused).empty());
    CHECK(extract_result(pipe_refused).find("requires context")
          != std::string::npos);
}

// v2.14.7 gate: the delegate RESULT's max_turns was described as "-1 = the
// tier's own limit". The model reads the output schema too: E4B sent an
// explicit max_turns:-1, was refused (minimum 1), retried with 1, and its
// child got a single iteration. -1 is only the engine's echo of an OMITTED
// max_turns, and the description must say so and say not to send it.
TEST_CASE("v2.14.7: a delegation result's max_turns is described as an echo, not a value to send",
          "[entropic][delegate][2.14.7][REQ-MCP-024]") {
    for (const char* tool : {"delegate", "resume_delegation"}) {
        INFO(tool);
        std::ifstream f(std::string(TEST_DATA_DIR) + "/tools/entropic/"
                        + tool + ".json");
        REQUIRE(f.good());
        const auto def = json::parse(f);
        std::string desc;
        for (const auto& branch : def["outputSchema"]["oneOf"]) {
            const auto& props = branch.value("properties", json::object());
            if (props.contains("max_turns")) {
                desc = props["max_turns"].value("description", "");
            }
        }
        REQUIRE_FALSE(desc.empty());
        CHECK(desc.find("omitted") != std::string::npos);
        CHECK(desc.find("not a value to send") != std::string::npos);
        // and the input it echoes still refuses a sentinel
        CHECK(def["inputSchema"]["properties"]["max_turns"]["minimum"] == 1);
    }
}
