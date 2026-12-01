// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_require_tool_call_frontmatter.cpp
 * @brief Model test: identity frontmatter require_tool_call forces a call
 *        on every turn (gh#259).
 *
 * The frontmatter key was not read: only the tier-config key forced the
 * call. Two turns on one session, each asking something the model could
 * answer without a tool. With only the frontmatter key set, each turn must
 * still make a call.
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::TierSpec;

SCENARIO("v2.15.0: frontmatter require_tool_call forces a call on every turn",
         "[model][gh259][2.15.0][REQ-INFER-008]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2150_require_tool_call_frontmatter";
    start_test_log(log_name);
    FacadeProject proj("v2150_require_tool_call_frontmatter");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.identity_body = "You are an assistant with a notes file, notes.txt.";
    lead.context_length = 8192;
    // REQUIRED makes EVERY generation a call, so the turn ends through
    // entropic.complete (the canonical forced-call setup). Without it the
    // first attempt read the file 18 times and timed out.
    lead.allowed_tools = {"filesystem.read_file", "entropic.complete"};
    lead.max_iterations = 4;
    lead.identity_require_tool_call = true;  // frontmatter only, no tier key
    entropic_handle_t h = proj.setup({lead});
    REQUIRE(h != nullptr);
    std::ofstream(proj.dir() / "notes.txt") << "Nothing important.\n";
    namespace fh = entropic::test::facade;
    (void)fh::run_session_transcript(h, "s", "What is 2 + 2?");
    (void)fh::run_session_transcript(h, "s", "And what is 3 + 3?");
    // Any call counts: the turn's first generation is forced either way.
    const int calls = count_log_lines(log_name, "[tool_call] session=");
    const int required = count_log_lines(log_name, "tool_choice=required");
    INFO("calls=" << calls << " required_renders=" << required);
    CHECK(calls >= 2);     // a call on each turn, though neither needs one
    CHECK(required >= 2);  // engagement: the REQUIRED render on each turn
    end_test_log();
}
