// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_reread_bounded.cpp
 * @brief Model test: re-reading one file across turns keeps context bounded (gh#254).
 *
 * Maintainer design (2026-11-29): when read_file returns a path already in
 * context, the earlier results for it are stubbed, so N reads cost about one
 * copy instead of N. Three turns on one session each read the same file;
 * context growth from the first read to the third must stay well under one
 * more copy of the file, and the log must show the supersede engaging.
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

/**
 * @brief Used tokens in a session's context (gh#230 getter).
 * @param h Handle.
 * @param key Session key.
 * @return Used tokens, or -1 on error.
 * @version 2.15.0
 */
static long used_tokens(entropic_handle_t h, const char* key) {
    size_t used = 0;
    size_t cap = 0;
    return entropic_session_context_usage(h, key, &used, &cap) == ENTROPIC_OK
        ? static_cast<long>(used) : -1;
}

SCENARIO("v2.15.0: re-reading one file across turns keeps context bounded",
         "[model][gh254][2.15.0][REQ-MCP-015]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2150_reread_bounded";
    start_test_log(log_name);
    FacadeProject proj("v2150_reread_bounded");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.identity_body = "You are an assistant. Always read files with "
                         "filesystem.read_file before answering about them, "
                         "even if you read them before: they may have changed.";
    lead.context_length = 16384;
    lead.allowed_tools = {"filesystem.read_file"};
    lead.explicit_completion = false;
    entropic_handle_t h = proj.setup({lead});
    REQUIRE(h != nullptr);
    std::string body;
    for (int i = 1; 120 >= i; ++i) {
        body += "Entry " + std::to_string(i) + ": the inventory lists item "
              + std::to_string(i * 7) + " in aisle " + std::to_string(i % 9) + ".\n";
    }
    body += "Final entry: the warehouse code is ORCHID.\n";
    std::ofstream(proj.dir() / "inventory.txt") << body;

    namespace fh = entropic::test::facade;
    const std::string a = fh::final_answer(fh::run_session_transcript(h, "s",
        "Read inventory.txt. What is the warehouse code?"));
    const long u1 = used_tokens(h, "s");
    const std::string b = fh::final_answer(fh::run_session_transcript(h, "s",
        "Read inventory.txt again. Which aisle is entry 5 in?"));
    const std::string c = fh::final_answer(fh::run_session_transcript(h, "s",
        "Read inventory.txt once more. What item does entry 10 list?"));
    const long u3 = used_tokens(h, "s");
    const int reads = count_log_lines(log_name,
        "tool=filesystem.read_file args={\"path\":");
    const int superseded = count_log_lines(log_name, "gh#254: re-read of");
    // One copy of the file, in tokens (gh#230 counter on this session's model).
    const long copy = static_cast<long>(body.size()) / 4;
    INFO("a=[" << a << "]\nb=[" << b << "]\nc=[" << c << "]\nu1=" << u1
         << " u3=" << u3 << " copy~" << copy << " reads=" << reads
         << " superseded=" << superseded);
    REQUIRE(u1 > 0);
    CHECK(reads >= 3);        // a read per turn
    CHECK(superseded >= 2);   // engagement: each re-read superseded the last
    CHECK(u3 - u1 < copy / 2);  // two more reads cost well under one copy
    CHECK(a.find("ORCHID") != std::string::npos);
    CHECK(b.find('5') != std::string::npos);
    CHECK(c.find("70") != std::string::npos);
    end_test_log();
}
