// SPDX-License-Identifier: Apache-2.0
/**
 * @file bundled_completion_test.cpp
 * @brief Every bundled identity can finish a turn (gh#213).
 *
 * data/default_config.yaml configures compactor, scribe and benchmark_judge
 * as tiers. They declare `allowed_tools: []` and, until v2.14.8, defaulted
 * to explicit completion, so a turn under any of them could never finish.
 * The gh#213 configure gate would then have refused the stock config.
 *
 * @version 2.14.8
 */

#include <entropic/prompts/manager.h>

#include "completion_gate.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

SCENARIO("v2.14.8: every bundled identity passes the completion gate as a tier",
         "[api][identity][gh213][2.14.8][REQ-LOOP-004]") {
    namespace fs = std::filesystem;
    const fs::path prompts = fs::path(ENTROPIC_REPO_DATA_DIR) / "prompts";
    int checked = 0;
    for (const auto& e : fs::directory_iterator(prompts)) {
        const std::string file = e.path().filename().string();
        if (file.rfind("identity_", 0) != 0 || e.path().extension() != ".md") {
            continue;
        }
        const std::string name = file.substr(9, file.size() - 12);
        entropic::TierConfig tier;
        auto parsed = entropic::prompts::resolve_tier_identity_full(
            tier, name, ENTROPIC_REPO_DATA_DIR);
        INFO(name);
        CHECK(entropic::unfinishable_completion_error(
                  name,
                  entropic::prompts::derive_explicit_completion(
                      tier, parsed.frontmatter),
                  parsed.frontmatter.allowed_tools).empty());
        ++checked;
    }
    CHECK(checked >= 11);  // engagement: the identities were read
}

// v2.15.0 (maintainer decision 2026-12-01): a tier that owes explicit
// completion with no concluding tool is refused (gh#213), unless its
// identity sets its own max_iterations. Then the cap is the deliberate exit:
// the gh#169 consumer shape (a capped delegate handing back its last
// summary), which the full gate found gh#213 had made unconfigurable.
TEST_CASE("v2.15.0: an iteration-capped tier may owe completion without a concluding tool",
          "[api][identity][gh213][gh169][2.15.0][REQ-LOOP-004]") {
    const std::optional<std::vector<std::string>> reader_only =
        std::vector<std::string>{"filesystem.read_file"};
    CHECK_FALSE(entropic::unfinishable_completion_error("eng", true, reader_only).empty());
    CHECK_FALSE(entropic::unfinishable_completion_error("eng", true, reader_only, -1).empty());
    CHECK(entropic::unfinishable_completion_error("eng", true, reader_only, 3).empty());
    CHECK(entropic::unfinishable_completion_error("eng", false, reader_only, -1).empty());
}
