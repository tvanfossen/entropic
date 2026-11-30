// SPDX-License-Identifier: Apache-2.0
/**
 * @file orchestrator_real_model_smoke_test.cpp
 * @brief gh#87 (v2.7.0): unit-scope real-model smoke for the
 *        ModelOrchestrator generate path. Drives initialize →
 *        generate (no-tools + tools) → generate_streaming → route →
 *        shutdown, covering resolve_and_stage / stage_active_tools /
 *        apply_adapter_parse + the per-tier generate dispatch that the
 *        mock-config orchestrator_test cannot reach.
 *
 * Loads $HOME/.entropic/models/Qwen3.5-0.8B-Q8_0.gguf (~0.8GB, CPU-only,
 * gpu_layers=0). WARN-skips when absent so the suite still runs.
 *
 * SEPARATE binary (own process): exactly one model load per process, so
 * it never hits the repeated-load CUDA-shutdown SEGV documented in
 * backend_real_model_smoke_test.cpp (which loads in entropic-inference-
 * tests). Keeping these two real-model loads in different processes is
 * the deliberate isolation.
 *
 * @version 2.13.0
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/inference/orchestrator.h>
#include <entropic/types/config.h>
#include <entropic/types/message.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {
std::filesystem::path small_model() {
    const char* home = std::getenv("HOME");
    if (home == nullptr) { return {}; }
    return std::filesystem::path(home) /
           ".entropic" / "models" / "Qwen3.5-0.8B-Q8_0.gguf";
}
}  // namespace

TEST_CASE("ModelOrchestrator real-model generate (one load, CPU)",
          "[orchestrator][realmodel][gh87][topup][REQ-INFER-008]") {
    auto path = small_model();
    if (path.empty() || !std::filesystem::exists(path)) {
        SUCCEED("Qwen3.5-0.8B-Q8_0.gguf absent — skipping real-model "
                "orchestrator smoke");
        return;
    }

    entropic::ParsedConfig config;
    config.models.default_tier = "lead";
    entropic::TierConfig lead;
    lead.path = path;
    lead.adapter = "qwen35";
    lead.gpu_layers = 0;        // CPU-only (coverage build has no CUDA)
    lead.context_length = 512;  // small — coverage, not throughput
    lead.n_threads = 2;
    lead.use_mlock = false;
    lead.flash_attn = false;
    lead.keep_warm = true;
    config.models.tiers["lead"] = lead;

    entropic::ModelOrchestrator orch;
    REQUIRE(orch.initialize(config));  // create_tier_backends + activate
    // gh#260 (v2.15.0): every NON-streaming generation's raw output reaches
    // the raw-output sink (the facade writes it to session_model.log). The
    // streaming path logs its own tokens, so it must not be sent twice.
    std::vector<std::pair<std::string, std::string>> raw_seen;
    orch.set_raw_output_sink(
        [&raw_seen](const std::string& tier, const std::string& raw) {
            raw_seen.emplace_back(tier, raw);
        });

    std::vector<entropic::Message> msgs;
    entropic::Message u;
    u.role = "user";
    u.content = "Say hi.";
    msgs.push_back(u);

    entropic::GenerationParams params;
    params.max_tokens = 4;
    params.temperature = 0.0f;
    params.enable_thinking = false;
    params.session_key = "s";
    orch.begin_run("s");  // gh#261: the facade does this when a turn starts

    // No-tools generate — per-tier dispatch + apply_adapter_parse.
    auto r1 = orch.generate(msgs, params, "lead");
    CHECK(r1.error_message.empty());

    // Tools staged — resolve_and_stage → stage_active_tools →
    // set_active_tools on the backend; apply_adapter_parse on the result.
    params.tools =
        R"([{"name":"read_file","description":"Read a file",)"
        R"("inputSchema":{"type":"object","properties":)"
        R"({"path":{"type":"string"}},"required":["path"]}}])";
    auto r2 = orch.generate(msgs, params, "lead");
    CHECK(r2.error_message.empty());

    // Streaming generate + cancel reference path.
    std::atomic<bool> cancel{false};
    auto r3 = orch.generate_streaming(
        msgs, params, [](std::string_view) {}, cancel, "lead");
    (void)r3;

    // gh#261 (v2.15.0): TTFT aggregated per run (session) and per tier, over
    // the non-streaming AND streaming paths. Each record carries its own.
    {
        const auto runs = orch.run_ttft();
        REQUIRE(runs.count("s") == 1);
        const auto& run = runs.at("s");
        CHECK(run.count == 3);
        CHECK(run.first_ms == r1.ttft_ms);
        CHECK(run.max_ms >= run.first_ms);
        CHECK(run.mean_ms() > 0.0);
        const auto tiers = orch.tier_ttft();
        REQUIRE(tiers.count("lead") == 1);
        CHECK(tiers.at("lead").count >= 3);
        const auto recs = orch.generation_records();
        REQUIRE_FALSE(recs.empty());
        CHECK(recs.back().ttft_ms > 0.0);
        CHECK(recs.back().tier == "lead");
        CHECK(recs.back().session_key == "s");
        orch.begin_run("s");  // a new run starts its own aggregate
        CHECK(orch.run_ttft().at("s").count == 0);
    }

    // gh#154 (v2.13.0): one record per generation, on a REAL decode.
    //
    // The unit cases pin describe_grammar as a pure function; this is the
    // only place that proves the orchestrator actually appends a record on
    // the production path — the gap that let prefill_tokens, tok/s and the
    // draft/accept counts be computed, logged and then reach no consumer.
    INFO("raw sink calls=" << raw_seen.size());
    REQUIRE(raw_seen.size() == 2);  // r1 + r2, not the streaming r3
    CHECK(raw_seen[0].first == "lead");
    CHECK_FALSE(raw_seen[0].second.empty());

    auto records = orch.generation_records();
    CHECK(records.size() == 3);   // r1 + r2 + the streaming call
    if (!records.empty()) {
        const auto& last = records.back();
        CHECK_FALSE(last.finish_reason.empty());
        CHECK(last.token_count >= 0);
    }
    if (records.size() >= 2) {
        // No tier grammar and no request grammar on r1; r2 stages tools,
        // so its record must not claim the same provenance as r1 unless
        // the render genuinely derived no grammar. Either way the field
        // must be POPULATED — an empty source string would mean the
        // record was appended without provenance ever being computed.
        CHECK_FALSE(records[0].grammar.source.empty());
        CHECK_FALSE(records[1].grammar.source.empty());
        CHECK(records[0].grammar.source == "none");
        CHECK_FALSE(records[0].grammar.resolved);
    }

    // Routing + last-used-tier accessors.
    (void)orch.route(msgs);
    (void)orch.last_used_tier();

    orch.shutdown();
}
