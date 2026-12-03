// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_run_opts_schema.cpp
 * @brief Model test: a json_schema-bound turn answers in the schema, and the
 *        session's next ordinary turn is unconstrained (gh#231).
 *
 * Two turns on one session (multi-turn rule). Turn 1 through
 * entropic_run_session_opts with a json_schema: the answer must parse and
 * fit the schema, in one generation with no tools. Turn 2 through
 * entropic_run_session: prose again, and it can see turn 1 in history.
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::TierSpec;

SCENARIO("v2.15.0: a json_schema turn answers in the schema; the next turn is free",
         "[model][gh231][2.15.0][REQ-INFER-008]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2150_run_opts_schema";
    start_test_log(log_name);
    FacadeProject proj("v2150_run_opts_schema");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.identity_body = "You are a concise assistant.";
    lead.context_length = 8192;
    lead.explicit_completion = true;  // waived for the grammar-bound turn
    entropic_handle_t h = proj.setup({lead});
    REQUIRE(h != nullptr);
    const char* opts = R"({"json_schema":{"type":"object",
        "properties":{"planet":{"type":"string"},"moons":{"type":"integer"}},
        "required":["planet","moons"],"additionalProperties":false}})";
    char* raw = nullptr;
    REQUIRE(entropic_run_session_opts(h, "s",
        "Name the planet we live on and how many moons it has.", opts, &raw)
        == ENTROPIC_OK);
    const std::string t1 = entropic::test::facade::final_answer(
        entropic::test::facade::take_owned(raw));
    INFO("turn1=[" << t1 << "]");
    const auto j = nlohmann::json::parse(t1, nullptr, false);
    REQUIRE(j.is_object());
    CHECK(j.at("planet").is_string());
    CHECK(j.at("moons").is_number_integer());
    CHECK(j.at("moons").get<int>() == 1);
    CHECK(count_log_lines(log_name, "grammar-bound run:") == 1);  // engagement
    const std::string t2 = entropic::test::facade::final_answer(
        entropic::test::facade::run_session_transcript(h, "s",
            "In one sentence: which planet did you just name?"));
    INFO("turn2=[" << t2 << "]");
    CHECK(nlohmann::json::parse(t2, nullptr, false).is_discarded());  // prose
    CHECK(t2.find("Earth") != std::string::npos);
    end_test_log();
}
