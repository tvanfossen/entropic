// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_adapter_base.cpp
 * @brief Tests for ChatAdapter base class parsing primitives.
 * @version 1.8.2
 */

#include <catch2/catch_test_macros.hpp>
#include <entropic/inference/adapters/adapter_base.h>

namespace {

/**
 * @brief Concrete test adapter exposing base class primitives.
 * @version 1.8.2
 */
class TestAdapter : public entropic::ChatAdapter {
public:
    TestAdapter() : ChatAdapter("test", "test identity") {}

    std::string chat_format() const override { return "chatml"; }

    entropic::ParseResult parse_tool_calls(const std::string& content) const override {
        entropic::ParseResult r;
        r.tool_calls = parse_tagged_tool_calls(content);
        r.cleaned_content = strip_think_blocks(content);
        return r;
    }

    // Expose protected methods for testing
    using ChatAdapter::parse_tagged_tool_calls;
    using ChatAdapter::strip_think_blocks;
    using ChatAdapter::try_recover_json;
};

} // anonymous namespace

// ── Tagged tool call parsing ───────────────────────────────

SCENARIO("Tagged tool call parsing", "[adapter][parsing][REQ-INFER-012]") {
    TestAdapter adapter;

    GIVEN("content with a tagged tool call") {
        std::string content =
            R"(<tool_call>{"name":"fs.read","arguments":{"path":"/"}}</tool_call>)";

        WHEN("parse_tagged_tool_calls is called") {
            auto calls = adapter.parse_tagged_tool_calls(content);
            THEN("one ToolCall is returned") {
                REQUIRE(calls.size() == 1);
                REQUIRE(calls[0].name == "fs.read");
                REQUIRE(calls[0].arguments.count("path") == 1);
            }
        }
    }

    GIVEN("content with multiple tagged tool calls") {
        std::string content =
            R"(<tool_call>{"name":"fs.read","arguments":{"path":"/a"}}</tool_call>)"
            R"(<tool_call>{"name":"fs.write","arguments":{"path":"/b"}}</tool_call>)";

        WHEN("parse_tagged_tool_calls is called") {
            auto calls = adapter.parse_tagged_tool_calls(content);
            THEN("two ToolCalls are returned") {
                REQUIRE(calls.size() == 2);
                REQUIRE(calls[0].name == "fs.read");
                REQUIRE(calls[1].name == "fs.write");
            }
        }
    }
}

// ── Think block handling ───────────────────────────────────

SCENARIO("Think block handling", "[adapter][think][REQ-INFER-011]") {
    TestAdapter adapter;

    GIVEN("content with think block") {
        std::string content = "<think>reasoning here</think>The answer is 42";

        WHEN("strip_think_blocks is called") {
            auto result = adapter.strip_think_blocks(content);
            THEN("think block is removed") {
                REQUIRE(result == "The answer is 42");
            }
        }

        // gh#108 (v2.10.3): the extract_thinking case was removed with the
        // method. It had no production caller anywhere in src/ — the engine
        // only ever strips reasoning, never extracts it (GenerationResult has
        // no field to carry it). A test over an unreachable method was the
        // only thing keeping it alive.
    }

    GIVEN("content with only think block") {
        std::string content = "<think>just thinking</think>";

        WHEN("strip_think_blocks is called") {
            auto result = adapter.strip_think_blocks(content);
            THEN("result is empty") {
                REQUIRE(result.empty());
            }
        }
    }
}

// ── Response completeness ──────────────────────────────────

SCENARIO("Response completeness detection", "[adapter][complete][REQ-INFER-012]") {
    TestAdapter adapter;

    GIVEN("content with only think block and no tool calls") {
        std::string content = "<think>thinking...</think>";

        WHEN("is_response_complete is called") {
            bool complete = adapter.is_response_complete(content, {});
            THEN("returns false (think-only = still working)") {
                REQUIRE_FALSE(complete);
            }
        }
    }

    GIVEN("content with text after think block") {
        std::string content = "<think>done thinking</think>Here is my answer.";

        WHEN("is_response_complete is called") {
            bool complete = adapter.is_response_complete(content, {});
            THEN("returns true") {
                REQUIRE(complete);
            }
        }
    }

    GIVEN("content with unclosed think block") {
        std::string content = "<think>still going...";

        WHEN("is_response_complete is called") {
            bool complete = adapter.is_response_complete(content, {});
            THEN("returns false") {
                REQUIRE_FALSE(complete);
            }
        }
    }

    GIVEN("content with tool calls") {
        entropic::ToolCall tc;
        tc.id = "1";
        tc.name = "fs.read";

        WHEN("is_response_complete is called") {
            bool complete = adapter.is_response_complete("text", {tc});
            THEN("returns false (has tool calls)") {
                REQUIRE_FALSE(complete);
            }
        }
    }
}

// ── JSON recovery ──────────────────────────────────────────

SCENARIO("Malformed JSON recovery", "[adapter][recovery][REQ-INFER-012]") {
    TestAdapter adapter;

    GIVEN("JSON with trailing comma") {
        std::string json = R"({"name": "fs.read", "arguments": {"path": "/",}})";

        WHEN("try_recover_json is called") {
            auto result = adapter.try_recover_json(json);
            THEN("ToolCall is recovered") {
                REQUIRE(result.has_value());
                REQUIRE(result->name == "fs.read");
            }
        }
    }

    GIVEN("JSON with single quotes") {
        std::string json = R"({'name': 'fs.read', 'arguments': {}})";

        WHEN("try_recover_json is called") {
            auto result = adapter.try_recover_json(json);
            THEN("ToolCall is recovered") {
                REQUIRE(result.has_value());
                REQUIRE(result->name == "fs.read");
            }
        }
    }
}

// ── v2.3.10 [adapter_base_topup] ──────────────────────────
// gh#108 (v2.10.3): the parse_bare_json_tool_calls and format_system_prompt
// cases were removed with those methods — both had ZERO callers in src/ and
// existed only here, i.e. false coverage over unreachable code.
// Targets: try_recover_json
// regex/full-miss (379-390, 413-417), format_tools default + malformed
// (422-446), format_content_parts image branches (497-517),
// format_system_prompt prefix extraction + malformed catch (130-141),
// parse_tagged_tool_calls warn branches (263-271).

namespace {

class FormatTestAdapter : public entropic::ChatAdapter {
public:
    FormatTestAdapter() : ChatAdapter("test", "id") {}
    std::string chat_format() const override { return "chatml"; }
    entropic::ParseResult parse_tool_calls(
        const std::string& content) const override {
        entropic::ParseResult r;
        r.tool_calls = parse_tagged_tool_calls(content);
        r.cleaned_content = strip_think_blocks(content);
        return r;
    }
    using ChatAdapter::parse_tagged_tool_calls;
    using ChatAdapter::try_recover_json;
    using ChatAdapter::format_tools;
    using ChatAdapter::format_system_with_vision;
    using ChatAdapter::format_content_parts;
    using ChatAdapter::format_tool_result;
};

}  // namespace

TEST_CASE("try_recover_json regex fallback + full-miss",
          "[v2.3.10][inference][adapter_base_topup]")
{
    FormatTestAdapter adapter;

    // Unparseable after fix-up + has `"name":"..."` substring → regex
    // fallback at lines 379-390 / 413-415 returns just-name ToolCall.
    auto r1 = adapter.try_recover_json(
        R"({"name":"fs.read", garbage missing braces)");
    REQUIRE(r1.has_value());
    REQUIRE(r1->name == "fs.read");
    REQUIRE(r1->arguments.empty());

    // No name substring → nullopt (line 416).
    REQUIRE_FALSE(adapter.try_recover_json("totally broken {{{").has_value());
}

TEST_CASE("format_tools default formatter shape + malformed catch",
          "[v2.3.10][inference][adapter_base_topup]")
{
    FormatTestAdapter adapter;
    std::vector<std::string> tools = {
        R"({"name":"fs.read","description":"R","inputSchema":{"type":"object"}})",
        R"({"name":"fs.write","description":"W","inputSchema":{}})",
        "this is not json at all"  // exercises catch at lines 444-446
    };
    auto out = adapter.format_tools(tools);
    REQUIRE(out.find("## Tools") != std::string::npos);
    REQUIRE(out.find("### fs.read") != std::string::npos);
    REQUIRE(out.find("### fs.write") != std::string::npos);
    REQUIRE(out.find("(malformed tool definition)") != std::string::npos);

    // Empty list → header only.
    auto out2 = adapter.format_tools({});
    REQUIRE(out2.find("## Tools") != std::string::npos);
    REQUIRE(out2.find("###") == std::string::npos);
}

TEST_CASE("format_tool_result default user-message + content_parts shapes",
          "[v2.3.10][inference][adapter_base_topup]")
{
    FormatTestAdapter adapter;
    entropic::ToolCall tc;
    tc.id = "1"; tc.name = "fs.read";
    auto msg = adapter.format_tool_result(tc, "/etc/hosts");
    REQUIRE(msg.role == "user");
    REQUIRE(msg.content.find("fs.read") != std::string::npos);
    REQUIRE(msg.content.find("/etc/hosts") != std::string::npos);
    REQUIRE(msg.content.find("Continue") != std::string::npos);

    // format_content_parts: text + image_path + image_url branches.
    std::vector<entropic::ContentPart> parts;
    entropic::ContentPart txt; txt.type = entropic::ContentPartType::TEXT;
    txt.text = "describe this"; parts.push_back(txt);
    entropic::ContentPart ip; ip.type = entropic::ContentPartType::IMAGE;
    ip.image_path = "/tmp/img.png"; parts.push_back(ip);
    entropic::ContentPart iu; iu.type = entropic::ContentPartType::IMAGE;
    iu.image_url = "https://example.com/i.png"; parts.push_back(iu);
    auto js = adapter.format_content_parts(parts);
    REQUIRE(js.find("describe this") != std::string::npos);
    REQUIRE(js.find("/tmp/img.png") != std::string::npos);
    REQUIRE(js.find("https://example.com/i.png") != std::string::npos);
    REQUIRE(js.find("\"image\"") != std::string::npos);
    REQUIRE(adapter.format_content_parts({}) == "[]");

    // format_system_with_vision returns input unchanged.
    REQUIRE(adapter.format_system_with_vision("base", true) == "base");
    REQUIRE(adapter.format_system_with_vision("base", false) == "base");
}

TEST_CASE("parse_tagged_tool_calls warns on markup substring without match",
          "[v2.3.10][inference][adapter_base_topup]")
{
    FormatTestAdapter adapter;
    // <tool_call> substring + no close → warn branch (263-271).
    REQUIRE(adapter.parse_tagged_tool_calls(
        "noise <tool_call> but no close ever").empty());
    // <|im_start|>tool_call substring + no close → warn branch.
    REQUIRE(adapter.parse_tagged_tool_calls(
        "<|im_start|>tool_call missing close").empty());
    // Tagged block with unrecoverable malformed JSON → matched-but-failed warn.
    REQUIRE(adapter.parse_tagged_tool_calls(
        "<tool_call>}}}garbage no name{{{ </tool_call>").empty());
}

// ── gh#88: action-envelope recovery (free functions) ────────

TEST_CASE("recover_action_envelope_calls maps {action} envelope + name shape",
          "[gh88][inference][adapter_base_topup][REQ-INFER-012]")
{
    // Parroted delegate result envelope → entropic.delegate call, with the
    // remaining fields as arguments and "action" stripped.
    auto d = entropic::recover_action_envelope_calls(
        R"({"action":"delegate","target":"registrar","task":"do it","max_turns":-1})");
    REQUIRE(d.size() == 1);
    REQUIRE(d[0].name == "entropic.delegate");
    REQUIRE(d[0].arguments.count("action") == 0);
    REQUIRE(d[0].arguments.count("target") == 1);
    REQUIRE(d[0].arguments.count("task") == 1);
    REQUIRE(d[0].arguments_json.find("registrar") != std::string::npos);
    REQUIRE(d[0].arguments_json.find("action") == std::string::npos);

    // Canonical {"name":...} shape still recovered (issue mentions both).
    auto n = entropic::recover_action_envelope_calls(
        R"({"name":"fs.read","arguments":{"path":"x"}})");
    REQUIRE(n.size() == 1);
    REQUIRE(n[0].name == "fs.read");

    // Multi-line: delegate + complete envelopes → two calls.
    auto multi = entropic::recover_action_envelope_calls(
        R"({"action":"delegate","target":"a","task":"t"})" "\n"
        R"({"action":"complete","summary":"done"})");
    REQUIRE(multi.size() == 2);
    REQUIRE(multi[0].name == "entropic.delegate");
    REQUIRE(multi[1].name == "entropic.complete");

    // Non-call / noise / non-string action / malformed / empty → nothing.
    REQUIRE(entropic::recover_action_envelope_calls("just prose").empty());
    REQUIRE(entropic::recover_action_envelope_calls(R"({"foo":1})").empty());
    REQUIRE(entropic::recover_action_envelope_calls(R"({"action":123})").empty());
    REQUIRE(entropic::recover_action_envelope_calls("{bad json").empty());
    REQUIRE(entropic::recover_action_envelope_calls("").empty());

    // gh#88 audit: allow-list — only meta-tool action verbs recover. TodoTool
    // sub-actions (add/update/remove) and arbitrary prose must NOT become
    // bogus entropic.<x> calls.
    REQUIRE(entropic::recover_action_envelope_calls(
        R"({"action":"add","item":"x"})").empty());
    REQUIRE(entropic::recover_action_envelope_calls(
        R"({"action":"update","id":1})").empty());
    REQUIRE(entropic::recover_action_envelope_calls(
        R"({"action":"let me reconsider the plan"})").empty());
    // All six known meta-tool verbs DO recover to entropic.<verb>.
    for (const char* verb : {"delegate", "pipeline", "complete",
                             "phase_change", "prune_context",
                             "resume_delegation"}) {
        auto r = entropic::recover_action_envelope_calls(
            std::string(R"({"action":")") + verb + R"("})");
        REQUIRE(r.size() == 1);
        REQUIRE(r[0].name == std::string("entropic.") + verb);
    }
}

// v2.14.7: in the 2026-11-26 gate (test-gh87-backend-common-chat, "thinking
// on, free-form"), gemma-4 A4B answered with this markdown block instead of
// its native <|tool_call>. The call was lost: recovery read single lines only
// and did not accept the "tool" key.
SCENARIO("v2.14.7: a fenced {tool, parameters} JSON block is recovered as one call",
         "[gh88][inference][adapter_base_topup][2.14.7][REQ-INFER-012]")
{
    const std::string content =
        "```json\n{\n  \"tool\": \"read_file\",\n  \"parameters\": {\n"
        "    \"path\": \"/etc/hostname\"\n  }\n}\n```";
    auto calls = entropic::recover_action_envelope_calls(content);
    REQUIRE(calls.size() == 1);
    CHECK(calls[0].name == "read_file");
    REQUIRE(calls[0].arguments.count("path") == 1);
    CHECK(calls[0].arguments.at("path").find("/etc/hostname")
          != std::string::npos);
    WHEN("the block is not a call") {
        CHECK(entropic::recover_action_envelope_calls(
            "```json\n{\n  \"status\": \"ok\"\n}\n```").empty());
    }
    WHEN("one-line envelopes sit beside a fenced block") {
        auto both = entropic::recover_action_envelope_calls(
            R"({"action":"complete","summary":"done"})");
        CHECK(both.size() == 1);  // the single-line path is unchanged
    }
}

// v2.15.1 (gh#264): sassafras RC 2 trace, run 10. The lead opened ONE native
// call, looped inside its summary string until the output limit, and the
// unclosed span was restored to content. Its looped text held fenced
// {"action":"complete"} blocks, and recovery made each one a call: one call
// became three. Text inside a native call is that call's argument, not calls.
SCENARIO("v2.15.1: recovery does not read calls out of a native call's argument",
         "[gh88][gh264][inference][adapter_base_topup][2.15.1][REQ-INFER-012]")
{
    const std::string fenced =
        "```json\n{\n  \"action\": \"complete\",\n  \"summary\": \"plan\"\n}\n```\n";
    GIVEN("an unclosed native call whose string argument holds fenced envelopes") {
        const std::string content =
            "<|tool_call>call:entropic.complete{summary:<|\"|>Here is the plan.\n"
            + fenced + "Let me know!\n" + fenced + "Let me know!\n";
        THEN("nothing is recovered") {
            CHECK(entropic::recover_action_envelope_calls(content).empty());
        }
    }
    GIVEN("a closed native call the parser could not read, holding an envelope") {
        const std::string content =
            "<|tool_call>call:entropic.complete{summary:\"x\n"
            R"({"action":"complete","summary":"inner"})" "\n\"}<tool_call|>";
        THEN("nothing is recovered") {
            CHECK(entropic::recover_action_envelope_calls(content).empty());
        }
    }
    GIVEN("a fenced envelope BEFORE a native call opens") {
        const std::string content = fenced + "<|tool_call>call:entropic.complete{";
        THEN("the envelope outside the call is still recovered") {
            auto calls = entropic::recover_action_envelope_calls(content);
            REQUIRE(calls.size() == 1);
            CHECK(calls[0].name == "entropic.complete");
        }
    }
}

TEST_CASE("apply_action_envelope_recovery substitutes only when empty + found",
          "[gh88][inference][adapter_base_topup][REQ-INFER-012]")
{
    const std::string raw =
        R"({"action":"delegate","target":"registrar","task":"x"})";

    // Empty + recoverable → substituted.
    std::vector<entropic::ToolCall> empty;
    entropic::apply_action_envelope_recovery(empty, raw);
    REQUIRE(empty.size() == 1);
    REQUIRE(empty[0].name == "entropic.delegate");

    // Non-empty → untouched (no double-parse) even if raw is recoverable.
    std::vector<entropic::ToolCall> existing(1);
    existing[0].name = "already.parsed";
    entropic::apply_action_envelope_recovery(existing, raw);
    REQUIRE(existing.size() == 1);
    REQUIRE(existing[0].name == "already.parsed");

    // Empty + nothing to recover → stays empty.
    std::vector<entropic::ToolCall> none;
    entropic::apply_action_envelope_recovery(none, "no calls here");
    REQUIRE(none.empty());
}

// ── gh#90: string-typed-arg coercion ────────────────────────

TEST_CASE("coerce_string_typed_args restores string typing per schema",
          "[gh90][inference][adapter_base_topup][REQ-INFER-012]")
{
    const std::string tools =
        R"([{"name":"sassafras.create_student","inputSchema":{"type":"object",)"
        R"("properties":{"grade_level":{"type":"string"},)"
        R"("name":{"type":"string"},"age":{"type":"integer"}}}}])";

    // grade_level (string schema) arrived as int 3 → coerce to "3";
    // age (integer schema) stays int; name (string) already a string.
    entropic::ToolCall tc;
    tc.name = "sassafras.create_student";
    tc.arguments_json = R"({"grade_level":3,"name":"Tamsin","age":9})";
    tc.arguments["grade_level"] = "3";
    tc.arguments["name"] = "Tamsin";
    tc.arguments["age"] = "9";

    std::vector<entropic::ToolCall> calls{tc};
    entropic::coerce_string_typed_args(calls, tools);
    const std::string& aj = calls[0].arguments_json;
    INFO("coerced arguments_json: " << aj);
    REQUIRE(aj.find(R"("grade_level":"3")") != std::string::npos);  // now string
    REQUIRE(aj.find(R"("grade_level":3)") == std::string::npos);    // not bare int
    REQUIRE(aj.find(R"("age":9)") != std::string::npos);            // int untouched
    REQUIRE(aj.find("Tamsin") != std::string::npos);
    REQUIRE(calls[0].arguments.at("grade_level") == "3");

    // Empty tools_json → exact no-op.
    std::vector<entropic::ToolCall> calls2{tc};
    entropic::coerce_string_typed_args(calls2, "");
    REQUIRE(calls2[0].arguments_json == tc.arguments_json);

    // Unknown tool (no schema match) → no-op.
    entropic::ToolCall other;
    other.name = "unknown.tool";
    other.arguments_json = R"({"x":5})";
    std::vector<entropic::ToolCall> calls3{other};
    entropic::coerce_string_typed_args(calls3, tools);
    REQUIRE(calls3[0].arguments_json == R"({"x":5})");

    // Empty calls → no crash.
    std::vector<entropic::ToolCall> empty;
    entropic::coerce_string_typed_args(empty, tools);
    REQUIRE(empty.empty());
}
