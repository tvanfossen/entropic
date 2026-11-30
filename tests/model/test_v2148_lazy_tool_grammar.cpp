// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_lazy_tool_grammar.cpp
 * @brief Model test: on an AUTO tools turn the lazy tool-call grammar arms,
 *        and the calls the model makes are valid (gh#241).
 *
 * tool_choice AUTO renders a LAZY grammar: it binds once the model starts a
 * tool call. render_with_tools kept the grammar but not its triggers, so
 * plain decode logged "trigger patterns are not captured" and skipped it,
 * and a call the model started was constrained on no path. RED evidence,
 * 2026-11-26: every AUTO turn of test-v2148-complete-voice (E4B) and
 * test-v2148-routed-overrides (Qwen3.5) logged that line.
 *
 * Two turns on one session (multi-turn rule): each must read its file
 * through filesystem.read_file, and the log must show the grammar armed
 * lazily with at least one trigger, and never the old skip line.
 *
 * v2.15.0: engagement is the grammar applied in any mode (upstream made
 * the AUTO grammar non-lazy for Gemma 4 and Qwen3.5).
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"  // start_test_log/count_log_lines/end_test_log

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::TierSpec;

SCENARIO("v2.14.8: an AUTO tools turn arms the lazy tool-call grammar",
         "[model][gh241][2.14.8][REQ-INFER-008]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2148_lazy_tool_grammar";
    start_test_log(log_name);
    FacadeProject proj("v2148_lazy_tool_grammar");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.identity_body = "You are an assistant. Read files with "
                         "filesystem.read_file before answering about them.";
    lead.context_length = 8192;
    lead.allowed_tools = {"filesystem.read_file"};
    lead.explicit_completion = false;  // AUTO: the grammar is lazy
    entropic_handle_t h = proj.setup({lead});
    REQUIRE(h != nullptr);
    std::ofstream(proj.dir() / "colour.txt") << "The colour is teal.\n";
    std::ofstream(proj.dir() / "animal.txt") << "The animal is an otter.\n";

    const std::string a = entropic::test::facade::final_answer(
        entropic::test::facade::run_session_transcript(h, "s",
            "What colour is written in colour.txt?"));
    const std::string b = entropic::test::facade::final_answer(
        entropic::test::facade::run_session_transcript(h, "s",
            "And which animal is in animal.txt?"));
    // v2.15.0 (maintainer decision 2026-11-30): llama.cpp f6d944f6d builds
    // Gemma 4's AUTO grammar to run from the first token (lazy=false, free
    // content inside the grammar), so engagement is "applied", in any mode.
    const int armed = count_log_lines(log_name, "Tool-call grammar applied");
    const int skipped = count_log_lines(log_name, "trigger patterns are not captured");
    const int reads = count_log_lines(log_name,
        "tool=filesystem.read_file args={\"path\":");
    const int read_ok = count_log_lines(log_name, "status=ok");
    INFO("turn1=[" << a << "]\nturn2=[" << b << "]\narmed=" << armed
         << " skipped=" << skipped << " reads=" << reads << " ok=" << read_ok);
    CHECK(armed >= 2);     // engagement: the grammar applied every turn
    CHECK(skipped == 0);   // the pre-fix skip never fires
    CHECK(reads >= 2);     // a call per turn, parsed into a valid path arg
    CHECK(read_ok >= 2);
    CHECK(a.find("teal") != std::string::npos);
    CHECK(b.find("otter") != std::string::npos);
    end_test_log();
}
