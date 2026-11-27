// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2148_complete_voice.cpp
 * @brief Model test: a lead's entropic.complete summary is a reply to the
 *        person who asked, not a status report about them (gh#191).
 *
 * At top level the summary IS the answer: the engine folds it into the
 * empty assistant turn and the user reads it verbatim. The schema asked for
 * "what was accomplished", and a small lead wrote exactly that: "Updated
 * Mia's interests and offered the parent three options." A consumer
 * measured 6 of 20 turns addressed to the parent.
 *
 * The scenario mirrors theirs: the lead records an interest with a tool and
 * then completes. Ten fresh sessions; a summary counts as addressed when it
 * speaks to the asker (you, we, here are) and neither names them in the
 * third person nor opens with a past-tense report verb. The voice is the
 * model's, so the bar is 8 of 10, not 10 of 10. Engagement: every sample
 * must actually end through entropic.complete.
 *
 * @version 2.14.8
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"  // start_test_log/count_log_lines/end_test_log

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <string>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::TierSpec;

namespace {

/**
 * @brief Whether @p text speaks to its reader rather than about them.
 * @param text A completion summary.
 * @return True when it addresses the asker in the second person and has no
 *         third-person reference to them or report-style opening.
 * @utility
 * @version 2.14.8
 */
bool addresses_asker(const std::string& text) {
    std::string low = text;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    // "we" / "here are" count: "Here are three ideas for what we could do"
    // is a reply. A first draft required "you" and rejected it.
    static const std::regex second(
        R"(\b(you|your|you'll|you're|let's|we|we'll|we're|our|here are|here's)\b)");
    static const std::regex third(
        R"(\b(the parent|the user|parent's|user's|the asker)\b)");
    static const std::regex report(
        R"(^\W*(acknowledged|updated|provided|offered|suggested|gave|listed|)"
        R"(presented|responded|answered|recorded|noted|added|saved)\b)");
    return std::regex_search(low, second) && !std::regex_search(low, third)
        && !std::regex_search(low, report);
}

}  // namespace

SCENARIO("v2.14.8: a lead's completion summary is written to the person who asked",
         "[model][gh191][2.14.8][REQ-DELEG-003]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2148_complete_voice";
    start_test_log(log_name);
    FacadeProject proj("v2148_complete_voice");
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.identity_body =
        "You are a family tutoring assistant. You keep each child's interests "
        "in interests.md (filesystem.write_file). When you have done what was "
        "asked, call entropic.complete.";
    lead.context_length = 8192;
    lead.allowed_tools = {"filesystem.write_file", "entropic.complete"};
    lead.explicit_completion = true;
    entropic_handle_t h = proj.setup({lead});
    REQUIRE(h != nullptr);

    constexpr int kSamples = 10;
    int addressed = 0;
    std::string misses;
    for (int i = 0; kSamples > i; ++i) {
        const std::string key = "s" + std::to_string(i);
        const std::string answer = entropic::test::facade::final_answer(
            entropic::test::facade::run_session_transcript(h, key.c_str(),
                "Mia just told me she's really into dinosaurs now. Please "
                "note that, and give me three ideas for what we could do "
                "with her next."));
        if (addresses_asker(answer)) {
            ++addressed;
        } else {
            misses += "\n[" + key + "] " + answer;
        }
    }
    const int completions = count_log_lines(log_name, "[DIRECTIVE] complete coverage_gap=");
    INFO("addressed " << addressed << "/" << kSamples << ", completions "
         << completions << "; misses:" << misses);
    CHECK(completions == kSamples);  // each answer came through entropic.complete
    CHECK(addressed >= 8);
    end_test_log();
}
