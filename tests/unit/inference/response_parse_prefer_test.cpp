// SPDX-License-Identifier: Apache-2.0
/**
 * @file response_parse_prefer_test.cpp
 * @brief A call missing a required argument is kept, not dropped (gh#222).
 *
 * sassafras-class, 2.14.5: the model called update_lesson four times without
 * lesson_id. The template parse was schema-incomplete, the adapter found no
 * better call, and the call was discarded: an "empty turn", a generic nudge,
 * the same output again, and a failed delegation. Kept, the call reaches the
 * executor, which tells the model "Missing required argument: lesson_id".
 *
 * @version 2.14.7
 */

#include <catch2/catch_test_macros.hpp>

#include "response_parse.h"

#include <nlohmann/json.hpp>

using entropic::ParsedModelResponse;
using entropic::ToolCall;

namespace {

/// @brief update_lesson requires lesson_id and description.
const char* kTools = R"([{"name":"sassafras.update_lesson","inputSchema":{)"
    R"("type":"object","required":["lesson_id","description"],)"
    R"("properties":{"lesson_id":{"type":"integer"},)"
    R"("description":{"type":"string"}}}}])";

/**
 * @brief A parse result holding one update_lesson call.
 * @param args Call arguments JSON.
 * @return Result.
 * @utility
 * @version 2.14.7
 */
ParsedModelResponse with_call(const std::string& args) {
    ParsedModelResponse r;
    ToolCall c;
    c.name = "sassafras.update_lesson";
    c.arguments_json = args;
    r.tool_calls.push_back(c);
    return r;
}

}  // namespace

SCENARIO("v2.14.7: a call the model wrote without a required argument is "
         "kept for the executor to answer",
         "[inference][parse][2.14.7][REQ-INFER-010]") {
    auto templ = with_call(R"({"description":"Halves"})");  // no lesson_id
    templ.used_template = true;
    WHEN("the adapter finds no call either") {
        auto out = entropic::prefer_complete_calls(
            &templ, ParsedModelResponse{}, kTools);
        THEN("the template's call is kept") {
            REQUIRE(out.tool_calls.size() == 1);
            CHECK(out.tool_calls[0].name == "sassafras.update_lesson");
            CHECK(out.used_template);
        }
    }
    WHEN("the adapter's call is missing the argument too") {
        auto out = entropic::prefer_complete_calls(
            &templ, with_call(R"({"description":"Halves"})"), kTools);
        THEN("the template's call is kept") {
            REQUIRE(out.tool_calls.size() == 1);
            CHECK(out.used_template);
        }
    }
    WHEN("the adapter recovers the argument the template parser dropped") {
        auto out = entropic::prefer_complete_calls(
            &templ, with_call(R"({"lesson_id":3,"description":"Halves"})"),
            kTools);
        THEN("the adapter's complete call wins (gh#87 Phase D)") {
            REQUIRE(out.tool_calls.size() == 1);
            CHECK_FALSE(out.used_template);
            CHECK(out.tool_calls[0].arguments_json.find("lesson_id")
                  != std::string::npos);
        }
    }
    WHEN("no template parse ran") {
        auto out = entropic::prefer_complete_calls(
            nullptr, ParsedModelResponse{}, kTools);
        THEN("the adapter's result stands") {
            CHECK(out.tool_calls.empty());
        }
    }
}

// gh#248 (v2.15.0): entropic.pipeline's PEG template parse kept only the
// first <parameter=> (stages), so the call lost `task`, and on 2.12.x the
// turn was then counted empty. Since gh#222 the adapter's complete parse is
// preferred. This pins the reported pipeline shape.
SCENARIO("v2.15.0: a pipeline call whose template parse dropped task keeps the adapter's complete call",
         "[inference][parse][gh248][2.15.0][REQ-INFER-010]") {
    const std::string tools =
        R"([{"name":"entropic.pipeline","inputSchema":{"type":"object",)"
        R"("required":["stages","task"],"properties":{)"
        R"("stages":{"type":"array","items":{"type":"string"}},)"
        R"("task":{"type":"string"}}}}])";
    ParsedModelResponse templ;
    templ.used_template = true;
    ToolCall dropped;
    dropped.name = "entropic.pipeline";
    dropped.arguments_json = R"({"stages":["registrar","curriculum"]})";
    templ.tool_calls.push_back(dropped);
    ParsedModelResponse adapter;
    ToolCall whole;
    whole.name = "entropic.pipeline";
    whole.arguments_json =
        R"({"stages":["registrar","curriculum"],"task":"plan the week"})";
    adapter.tool_calls.push_back(whole);
    const auto out = entropic::prefer_complete_calls(&templ, adapter, tools);
    REQUIRE(out.tool_calls.size() == 1);
    const auto args = nlohmann::json::parse(out.tool_calls[0].arguments_json);
    CHECK(args.contains("stages"));
    CHECK(args.value("task", std::string{}) == "plan the week");
}
