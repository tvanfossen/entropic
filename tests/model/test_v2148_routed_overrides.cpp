// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_routed_overrides.cpp
 * @brief Model test: a lead the engine routes to (not named) honours its
 *        identity's max_iterations, in every turn (gh#185).
 *
 * The facade's entropic_run names no tier, so the tier is locked inside the
 * first generation. The identity's loop limits were applied in the
 * preamble, before that, and never reached a routed lead. Here the lead's
 * identity caps iterations at 2. Asked to read four new files one per turn,
 * each run must log the lead's override once and never exceed two
 * iterations. The exact count is left to the model, which may stop early
 * (a first attempt did, in both runs, on 2026-11-26).
 *
 * @version 2.14.8
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"  // start_test_log/count_log_lines/end_test_log

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::model_gguf;
using entropic::test::facade::TierSpec;

namespace {

/**
 * @brief Iterations of the handle's most recent run.
 * @param h Handle.
 * @return metrics.iterations, or -1 when unavailable.
 * @utility
 * @version 2.14.8
 */
int last_iterations(entropic_handle_t h) {
    char* json = nullptr;
    int n = -1;
    if (entropic_metrics_json(h, &json) == ENTROPIC_OK && json != nullptr) {
        n = nlohmann::json::parse(json, nullptr, false).value("iterations", -1);
        entropic_free(json);
    }
    return n;
}

}  // namespace

SCENARIO("v2.14.8: a routed lead's identity caps its iterations in every turn",
         "[model][gh185][2.14.8][REQ-IDEN-001]") {
    fs::path gguf = model_gguf("Qwen3.5-0.8B-Q8_0.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2148_routed_overrides";
    start_test_log(log_name);
    FacadeProject proj("v2148_routed_overrides");
    TierSpec t{"lead", "qwen3_5_0_8b", "qwen35",
               "You are an agent. Read files with filesystem.read_file."};
    t.context_length = 8192;
    t.max_iterations = 2;
    t.allowed_tools = {"filesystem.read_file"};
    t.explicit_completion = false;
    entropic_handle_t h = proj.setup({t});
    REQUIRE(h != nullptr);
    for (const char* f : {"a", "b", "c", "d", "e", "f", "g", "h"}) {
        std::ofstream(proj.dir() / (std::string(f) + ".txt"))
            << "file " << f << "\n";
    }
    // Each run asks for four files it has NOT read yet, so stopping after
    // two iterations is the cap, not the model answering from context.
    entropic::test::facade::run_transcript(h,
        "Read a.txt, then b.txt, then c.txt, then d.txt with "
        "filesystem.read_file, one file per turn, and then list their "
        "contents.");
    const int first = last_iterations(h);
    entropic::test::facade::run_transcript(h,
        "Now read e.txt, then f.txt, then g.txt, then h.txt with "
        "filesystem.read_file, one file per turn, and then list their "
        "contents.");
    const int second = last_iterations(h);
    // Engagement, independent of what the model chooses to do: the router
    // locked 'lead' in each run and the lead's cap was applied each time.
    // Before gh#185 this line never appeared for a routed tier.
    const int applied =
        count_log_lines(log_name, "[override] tier '' -> 'lead': max_iterations=2");
    INFO("iterations: first=" << first << " second=" << second
         << " override applications=" << applied);
    CHECK(applied == 2);
    // The cap held: the model was asked for four reads each run. The exact
    // count is the model's choice (it may stop early); exceeding 2 is not.
    CHECK(first >= 1);
    CHECK(first <= 2);
    CHECK(second >= 1);
    CHECK(second <= 2);
    end_test_log();
}
