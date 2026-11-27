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
