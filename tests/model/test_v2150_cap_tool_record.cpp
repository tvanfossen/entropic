// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_cap_tool_record.cpp
 * @brief Model test: a capped delegate that did tool work never hands its
 *        parent "no substantive output" (v2.15.0).
 *
 * sassafras-class, 2.14.6, 4 of 10 runs: a delegate capped at 12
 * iterations, whose turns were all tool calls, told its parent "no
 * substantive output" although create_lesson had succeeded, and the parent
 * reported the lesson failed. The handback now carries the tool record when
 * there is no text.
 *
 * A lead delegates to 'eng', capped at 3 iterations, which owes explicit
 * completion it cannot give (the iteration cap is its exit), and reads files
 * that exist. Contract: once eng made an ok tool call, the delegate result
 * never says "no substantive output", whichever way the model ends.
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

SCENARIO("v2.15.0: a capped delegate that did tool work reports that work",
         "[model][gh169][delegation][2.15.0][REQ-LOOP-002]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2150_cap_tool_record";
    start_test_log(log_name);
    FacadeProject proj("v2150_cap_tool_record");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.context_length = 8192;
    lead.identity_body =
        "For any request about files, call entropic.delegate with target "
        "\"eng\" and the request as the task. Pass only target and task. "
        "Then tell the user in one sentence what eng reported.";
    lead.allowed_tools = {"entropic.delegate"};
    lead.explicit_completion = false;
    TierSpec eng;
    eng.name = "eng";
    eng.gguf_key = "gemma4_e4b_qat";
    eng.adapter = "gemma4";
    eng.context_length = 8192;
    eng.identity_body =
        "You read files with filesystem.read_file, one file per turn, and "
        "only call tools: never write prose.";
    eng.allowed_tools = {"filesystem.read_file"};
    eng.explicit_completion = true;  // owed, unreachable: the cap is its exit
    eng.max_iterations = 3;
    entropic_handle_t h = proj.setup({lead, eng}, "lead");
    INFO("setup: " << proj.setup_failure());
    REQUIRE(h != nullptr);
    for (const char* f : {"a.txt", "b.txt", "c.txt", "d.txt"}) {
        std::ofstream(proj.dir() / f) << "contents of " << f << "\n";
    }
    namespace fh = entropic::test::facade;
    const std::string answer = fh::final_answer(fh::run_session_transcript(h, "s",
        "Read a.txt, b.txt, c.txt and d.txt."));
    const int eng_ok = count_log_lines(log_name, "tier=eng tool=filesystem.read_file");
    const int capped = count_log_lines(log_name, "iteration cap reached");
    const int nothing = count_log_lines(log_name, "no substantive output");
    INFO("answer=[" << answer << "] eng_reads=" << eng_ok << " capped=" << capped);
    REQUIRE(eng_ok >= 1);   // engagement: eng did tool work
    CHECK(capped >= 1);     // and ran to its cap
    CHECK(nothing == 0);    // the contract: its work reached the parent
    end_test_log();
}
