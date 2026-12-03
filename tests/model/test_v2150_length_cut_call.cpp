// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_length_cut_call.cpp
 * @brief Model test: a tool call cut off at the output limit is never run (v2.15.0).
 *
 * sassafras-class RC trace (13 cases): a generation stopped on "length" mid
 * call was parsed leniently and DISPATCHED with args {}, and the tool said
 * arguments the model had written were missing. A tier with a 48-token
 * output limit is asked, twice on one session, to write a long file: its
 * calls are cut off. Contract: no call from a cut generation is dispatched,
 * the model is told it was cut off, and the session keeps working.
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"

#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::TierSpec;

SCENARIO("v2.15.0: a tool call cut off at the output limit is not run",
         "[model][2.15.0][REQ-LOOP-003]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2150_length_cut_call";
    start_test_log(log_name);
    FacadeProject proj("v2150_length_cut_call");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.context_length = 8192;
    lead.identity_body = "You write files with filesystem.write_file when asked.";
    lead.allowed_tools = {"filesystem.write_file"};
    lead.explicit_completion = false;
    lead.max_iterations = 3;
    lead.max_output_tokens = 48;  // far below the call the request needs
    entropic_handle_t h = proj.setup({lead});
    REQUIRE(h != nullptr);
    namespace fh = entropic::test::facade;
    (void)fh::run_session_transcript(h, "s",
        "Write a file story.txt containing a 400-word story about a lighthouse keeper.");
    (void)fh::run_session_transcript(h, "s",
        "Now write poem.txt containing a 300-word poem about the sea.");
    const int cut = count_log_lines(log_name, "was cut off at the output limit; not run");
    const int empty_dispatch = count_log_lines(log_name, "tool=filesystem.write_file args={}");
    INFO("cut=" << cut << " empty_dispatch=" << empty_dispatch);
    REQUIRE(cut >= 1);              // engagement: a call was cut off
    CHECK(empty_dispatch == 0);     // the contract: never run with cut-off args
    // No file was created from an empty, cut-off call.
    const bool empty_file = fs::exists(proj.dir() / "story.txt")
                            && fs::file_size(proj.dir() / "story.txt") == 0;
    CHECK_FALSE(empty_file);
    end_test_log();
}
