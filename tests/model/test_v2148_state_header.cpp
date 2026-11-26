// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_state_header.cpp
 * @brief Model test: a saved KV state carries a header, loads back into its
 *        tier, and is refused when the header disagrees (gh#146).
 *
 * Runs the real facade path: entropic_state_save after a turn, then
 * entropic_state_load of the same file (accepted), and of a copy whose
 * header names another llama.cpp revision (STATE_INCOMPATIBLE).
 *
 * @version 2.14.8
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::model_gguf;
using entropic::test::facade::TierSpec;

namespace {

/**
 * @brief Read a whole file.
 * @param p Path.
 * @return Its bytes.
 * @utility
 * @version 2.14.8
 */
std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

}  // namespace

SCENARIO("v2.14.8: a saved KV state round-trips and a stale header is refused",
         "[model][gh146][state][2.14.8][REQ-INFER-024]") {
    fs::path gguf = model_gguf("Qwen3.5-0.8B-Q8_0.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    FacadeProject proj("v2148_state_header");
    TierSpec t{"lead", "qwen3_5_0_8b", "qwen35", "You answer in one word."};
    t.context_length = 4096;
    entropic_handle_t h = proj.setup({t});
    REQUIRE(h != nullptr);
    entropic::test::facade::run_transcript(h, "Say hello.");

    const fs::path saved = proj.dir() / "lead.kv";
    REQUIRE(entropic_state_save(h, "lead", saved.string().c_str()) == ENTROPIC_OK);
    const std::string blob = slurp(saved);
    REQUIRE(blob.rfind("ENTROPIC-KV\n", 0) == 0);  // the header is written

    CHECK(entropic_state_load(h, "lead", saved.string().c_str()) == ENTROPIC_OK);

    std::string stale = blob;
    const auto rev = stale.find("\"llama_revision\":\"");
    REQUIRE(rev != std::string::npos);
    stale[rev + 18] = stale[rev + 18] == '0' ? '1' : '0';  // same length
    const fs::path tampered = proj.dir() / "stale.kv";
    { std::ofstream f(tampered, std::ios::binary); f << stale; }
    CHECK(entropic_state_load(h, "lead", tampered.string().c_str())
          == ENTROPIC_ERROR_STATE_INCOMPATIBLE);
    const char* err = entropic_last_error(h);
    CHECK(std::string(err ? err : "").find("llama.cpp revision") != std::string::npos);
}
