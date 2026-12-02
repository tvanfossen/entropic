# SPDX-License-Identifier: Apache-2.0
# v1.10.2: C++ model test suite — BDD behavioral validation with live model.
#
# 29 individual executables, one per test. Each loads its own model
# independently — no shared state, no cross-test corruption.
#
# NOT a pre-commit hook — manual developer run.
#
# Gate: ENTROPIC_BUILD_MODEL_TESTS=OFF (default)
# Enable: cmake --preset dev -DENTROPIC_BUILD_MODEL_TESTS=ON
#
# Run:  ctest -L model
# Reports: test-reports/model/

if(NOT ENTROPIC_BUILD_MODEL_TESTS)
    return()
endif()

# ── Common link libraries ───────────────────────────────────

set(MODEL_TEST_LIBS
    entropic-facade
    entropic::inference
    entropic-core
    entropic-types
    entropic-mcp
    entropic-config
    entropic-prompts
    entropic-storage
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

set(MODEL_TEST_DEFS
    # Model-test artifacts land under build/test-reports/ (gitignored)
    # consistent with tasks.py:MODEL_RESULTS_FILE.
    TEST_REPORTS_DIR="${PROJECT_SOURCE_DIR}/build/test-reports/model"
    MODEL_PATH="${PROJECT_SOURCE_DIR}"
)

# ── Helper: add one model test executable ───────────────────

function(add_model_test NAME SOURCE)
    add_executable(${NAME} ${SOURCE})
    target_link_libraries(${NAME} PRIVATE ${MODEL_TEST_LIBS})
    target_compile_definitions(${NAME} PRIVATE ${MODEL_TEST_DEFS})
    # gh#142: src/inference so a test can use the same VRAM estimator the
    # engine's admission gate uses (vram_footprint.h, device_memory.h).
    # v2.13.0: src/facade so facade_model_helpers.h can reuse the bridge's
    # own answer extractor (final_text.h) instead of a second copy — same
    # precedent as tests/unit/api/final_text_test.cpp.
    target_include_directories(${NAME} PRIVATE
        ${PROJECT_SOURCE_DIR}/src/inference
        ${PROJECT_SOURCE_DIR}/src/facade)
    add_test(NAME model/${NAME} COMMAND ${NAME})
    set_tests_properties(model/${NAME} PROPERTIES
        LABELS "model"
        RUN_SERIAL TRUE
        TIMEOUT 120
    )
endfunction()

# gh#142: register each TEST_CASE of a model binary as its OWN ctest entry, so
# every case gets a FRESH PROCESS.
#
# Model lifecycles do not fully return VRAM to the driver within a process — the
# caching allocator retains freed blocks — so N cases in one binary accumulate
# until an allocation returns null and ggml aborts. Measured on gh106: any single
# case passes, any PAIR passes, three in one process fails 10/10 at 9889 MiB of
# 11264. Process exit is the only thing that reliably reclaims.
#
# This is a harness workaround, not the fix. The engine defect — an unchecked
# allocation aborting instead of returning ENTROPIC_ERROR_TIER_MODEL_TOO_LARGE —
# is tracked in gh#142 and bites real consumers on limited-VRAM machines running
# large models.
function(add_model_test_per_case NAME SOURCE)
    add_executable(${NAME} ${SOURCE})
    target_link_libraries(${NAME} PRIVATE ${MODEL_TEST_LIBS})
    target_compile_definitions(${NAME} PRIVATE ${MODEL_TEST_DEFS})
    # gh#142: src/inference so a test can use the same VRAM estimator the
    # engine's admission gate uses (vram_footprint.h, device_memory.h).
    # v2.13.0: src/facade so facade_model_helpers.h can reuse the bridge's
    # own answer extractor (final_text.h) instead of a second copy — same
    # precedent as tests/unit/api/final_text_test.cpp.
    target_include_directories(${NAME} PRIVATE
        ${PROJECT_SOURCE_DIR}/src/inference
        ${PROJECT_SOURCE_DIR}/src/facade)
    math(EXPR _last "${ARGC} - 1")
    foreach(_i RANGE 2 ${_last})
        list(GET ARGV ${_i} _case)
        math(EXPR _n "${_i} - 1")
        add_test(NAME model/${NAME}-c${_n} COMMAND ${NAME} ${_case})
        set_tests_properties(model/${NAME}-c${_n} PROPERTIES
            LABELS "model"
            RUN_SERIAL TRUE
            TIMEOUT 360
        )
    endforeach()
endfunction()

# gh#142: benchmarks are MEASUREMENT INSTRUMENTS, not correctness gates.
#
# They answer "is this config faster" / "does it fit on CPU" — questions with no
# pass/fail answer. Registered under the "model" label they could only ever
# report as SKIP in a suite whose contract is pass/fail, and a permanent skip is
# indistinguishable from one hiding a real failure. Labelled "bench" instead and
# excluded from the default run; invoke deliberately:
#
#   inv bench [--filter <ctest -R regex>] [--resume]
#
# which runs each bench entry in its own process through the same 1:1 runner as
# the model gate (tasks.py). gh#153: a binary whose cases each load their own
# model registers one entry PER CASE (add_bench_executable + add_bench_entry),
# for the same VRAM reason as add_model_test_per_case.
function(add_bench_executable NAME SOURCE)
    add_executable(${NAME} ${SOURCE})
    target_link_libraries(${NAME} PRIVATE ${MODEL_TEST_LIBS})
    target_compile_definitions(${NAME} PRIVATE ${MODEL_TEST_DEFS})
    # gh#142: src/inference so a test can use the same VRAM estimator the
    # engine's admission gate uses (vram_footprint.h, device_memory.h).
    # v2.13.0: src/facade so facade_model_helpers.h can reuse the bridge's
    # own answer extractor (final_text.h) instead of a second copy — same
    # precedent as tests/unit/api/final_text_test.cpp.
    target_include_directories(${NAME} PRIVATE
        ${PROJECT_SOURCE_DIR}/src/inference
        ${PROJECT_SOURCE_DIR}/src/facade)
endfunction()

# One ctest entry (one process) running the cases SPEC selects from binary NAME.
#
# The benchmark cases are tagged [.] (Catch2 "hidden"), so they are NOT
# collected by a bare run — the binary would exit 2 "No tests ran" and ctest
# would record a FAILURE for a benchmark that never executed. Naming a tag
# explicitly is what un-hides them, so every entry must pass one.
function(add_bench_entry NAME TEST_NAME SPEC)
    add_test(NAME bench/${TEST_NAME} COMMAND ${NAME} "${SPEC}")
    set_tests_properties(bench/${TEST_NAME} PROPERTIES
        LABELS "bench"
        RUN_SERIAL TRUE
        TIMEOUT 3600
    )
endfunction()

# A bench binary whose [benchmark] cases all run in one process.
function(add_bench_test NAME SOURCE)
    add_bench_executable(${NAME} ${SOURCE})
    add_bench_entry(${NAME} ${NAME} "[benchmark]")
endfunction()

# ── Subsystem tests (18) — orchestrator-level ───────────────

add_model_test(test-basic-generation      test_basic_generation.cpp)
# gh#198 (v2.14.0): a deferred handle owns no GPU memory until it runs.
add_model_test(test-gh198-idle-device     test_gh198_idle_device.cpp)
add_model_test(test-tool-call-parsing     test_tool_call_parsing.cpp)
add_model_test(test-tier-routing          test_tier_routing.cpp)
add_model_test(test-delegation            test_delegation.cpp)
add_model_test(test-grammar-constraint    test_grammar_constraint.cpp)
add_model_test(test-context-retention     test_context_retention.cpp)
add_model_test(test-logprob-evaluation    test_logprob_evaluation.cpp)
add_model_test(test-dynamic-identity      test_dynamic_identity.cpp)
add_model_test(test-gpu-profile           test_gpu_profile.cpp)
add_model_test(test-mcp-auth-denial       test_mcp_auth_denial.cpp)
add_model_test(test-external-mcp          test_external_mcp.cpp)
add_model_test(test-session-persistence   test_session_persistence.cpp)
add_model_test(test-audit-log             test_audit_log.cpp)
add_model_test(test-custom-compactor      test_e10_custom_compactor.cpp)
add_model_test(test-backend-capabilities  test_backend_capabilities.cpp)
add_model_test(test-adapter-lifecycle     test_adapter_lifecycle.cpp)
add_model_test(test-constitutional-validation test_constitutional_validation.cpp)
add_model_test(test-multimodal-fallback   test_multimodal_fallback.cpp)
# v2.14.6: the vision path for real — an image through E4B QAT and its own
# projector (gemma4_e4b_mmproj). The fallback test above only proves a
# text-only tier strips an image it cannot see.
add_model_test(test-v2146-e4b-vision      test_v2146_e4b_vision.cpp)
set_tests_properties(model/test-v2146-e4b-vision PROPERTIES TIMEOUT 300)
# v2.14.6: the Gemma 4 tool_choice=REQUIRED grammar forces one call then EOG
# (root patched to mirror llama.cpp f072b10371). Vocab-only E4B: no weights,
# no GPU. Links llama + reads chat.h directly for the common_chat render.
# v2.14.6: with thinking on, each agent-loop turn ends in a REAL tool call
# (an unreadable call is nudged, and the forced-grammar retry must execute).
add_model_test(test-v2146-thinking-tool-call test_v2146_thinking_tool_call.cpp)
set_tests_properties(model/test-v2146-thinking-tool-call PROPERTIES TIMEOUT 480)
# v2.14.7 (gh#245): a loop turn cut at max_tokens fails typed; the next
# turn in the same conversation still concludes.
add_model_test(test-v2147-length-loop test_v2147_length_loop.cpp)
# v2.14.7 (gh#244): a load that fails after its weights are resident frees
# them, so the process exits cleanly instead of aborting in static teardown.
add_model_test(test-v2147-failed-load-exit test_v2147_failed_load_exit.cpp)
# v2.14.7 (gh#251/gh#252): a host's completion rejection reaches the model
# with its feedback and the retry is put to the hook again.
add_model_test(test-v2147-complete-rejection test_v2147_complete_rejection.cpp)
set_tests_properties(model/test-v2147-complete-rejection PROPERTIES TIMEOUT 480)
# v2.14.7 (gh#253): the todo anchor reaches the model across turns.
add_model_test(test-v2147-todo-anchor test_v2147_todo_anchor.cpp)
set_tests_properties(model/test-v2147-todo-anchor PROPERTIES TIMEOUT 480)
# v2.14.7 (gh#235): a CPU handle with MTP and a GPU handle generate at once.
add_model_test(test-v2147-two-devices test_v2147_two_devices.cpp)
set_tests_properties(model/test-v2147-two-devices PROPERTIES TIMEOUT 900)
# v2.14.8 (gh#258): was a hidden unit case; now a gate runs it.
add_model_test(test-gh58-two-gpu-handles test_gh58_two_gpu_handles.cpp)
set_tests_properties(model/test-gh58-two-gpu-handles PROPERTIES TIMEOUT 480)
set_tests_properties(model/test-v2147-length-loop PROPERTIES TIMEOUT 480)
# v2.14.8 (gh#255): a phase switched mid-run reaches the backend.
add_model_test(test-v2148-phase-apply test_v2148_phase_apply.cpp)
set_tests_properties(model/test-v2148-phase-apply PROPERTIES TIMEOUT 480)
# v2.14.8 (gh#257): bash_commands enforced across turns.
add_model_test(test-v2148-bash-commands test_v2148_bash_commands.cpp)
set_tests_properties(model/test-v2148-bash-commands PROPERTIES TIMEOUT 480)
# v2.14.8 (gh#221): a mismatched MTP head is a typed error, not an abort.
add_model_test(test-v2148-mtp-head-mismatch test_v2148_mtp_head_mismatch.cpp)
set_tests_properties(model/test-v2148-mtp-head-mismatch PROPERTIES TIMEOUT 480)
# v2.14.8 (gh#146): saved KV state carries and checks a header.
add_model_test(test-v2148-state-header test_v2148_state_header.cpp)
set_tests_properties(model/test-v2148-state-header PROPERTIES TIMEOUT 480)
# v2.14.8 (gh#185): a routed lead honours its identity's loop limits.
add_model_test(test-v2148-routed-overrides test_v2148_routed_overrides.cpp)
set_tests_properties(model/test-v2148-routed-overrides PROPERTIES TIMEOUT 480)
# v2.14.8 (gh#191): a lead's completion summary is a reply, not a report.
add_model_test(test-v2148-complete-voice test_v2148_complete_voice.cpp)
set_tests_properties(model/test-v2148-complete-voice PROPERTIES TIMEOUT 900)
# v2.14.8 (gh#241): an AUTO tools turn arms the lazy tool-call grammar.
add_model_test(test-v2148-lazy-tool-grammar test_v2148_lazy_tool_grammar.cpp)
set_tests_properties(model/test-v2148-lazy-tool-grammar PROPERTIES TIMEOUT 600)
# v2.14.8 (gh#177): a delegated child's todo list is its own.
add_model_test(test-v2148-child-todo-scope test_v2148_child_todo_scope.cpp)
set_tests_properties(model/test-v2148-child-todo-scope PROPERTIES TIMEOUT 900)
# v2.15.0 (gh#242): a loaded backend reports its device memory.
add_model_test(test-v2150-vram-bytes test_v2150_vram_bytes.cpp)
add_model_test(test-v2150-reread-bounded test_v2150_reread_bounded.cpp)
add_model_test(test-v2150-require-tool-call-frontmatter test_v2150_require_tool_call_frontmatter.cpp)
add_model_test(test-v2150-run-opts-schema test_v2150_run_opts_schema.cpp)
add_model_test(test-v2150-cap-tool-record test_v2150_cap_tool_record.cpp)
add_model_test(test-v2150-length-cut-call test_v2150_length_cut_call.cpp)
add_model_test(test-v2150-crash-resume test_v2150_crash_resume.cpp)
target_link_libraries(test-v2150-crash-resume PRIVATE SQLite::SQLite3)  # reads the db directly
set_tests_properties(model/test-v2150-vram-bytes PROPERTIES TIMEOUT 300)
add_model_test(test-v2146-gemma4-required-grammar
               test_v2146_gemma4_required_grammar.cpp)
target_link_libraries(test-v2146-gemma4-required-grammar PRIVATE llama)
target_include_directories(test-v2146-gemma4-required-grammar PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/llama.cpp/common)
add_model_test(test-context-bleed         test_delegation_context_bleed.cpp)

# ── v2.1.9 new family tests (gh#44/#45/#46/#47) ─────────────
# Each test overrides the default tier to load a v2.1.9 bundled GGUF
# (Qwen 3.6, Gemma 4, Nemotron 3) and validates the corresponding
# adapter end-to-end. SKIP cleanly if the GGUF isn't present;
# developer runs `entropic download <key>` first.
add_model_test(test-v219-qwen35       test_v219_qwen35_family.cpp)
# v2.14.6: test-v219-gemma4-e2b removed with its model — retargeted to E4B QAT it
# only duplicated test-v219-gemma4-e4b (user, 2026-11-23).
add_model_test(test-v219-gemma4-e4b   test_v219_gemma4_e4b_family.cpp)
# v2.14.6: test-v219-gemma4-e4b-q4 (cross-quant, UD-Q4_K_XL) removed with its
# model — the pared model set tests one quant per family (user, 2026-10-17).
add_model_test(test-v219-gemma4-a4b   test_v219_gemma4_a4b_family.cpp)
add_model_test(test-v219-nemotron3    test_v219_nemotron3_family.cpp)

# ── v2.1.11 speculative-decoding tests (gh#36) ───────────────
# Both load Qwen3.6-A3B (target, GPU) + Qwen3.5-0.8B (draft, CPU).
# Correctness asserts bit-identical output vs plain decode; speedup
# asserts ≥1.8× tokens/sec gain on a >500-token generation. SKIP
# cleanly if the draft GGUF is missing.

# Pass mock server binary path for external MCP test
if(TARGET mock-mcp-server)
    target_compile_definitions(test-external-mcp PRIVATE
        MOCK_MCP_SERVER_PATH="$<TARGET_FILE:mock-mcp-server>")
    add_dependencies(test-external-mcp mock-mcp-server)

    # v2.14.1 (decision #87): the EMERGENT multi-turn test for declared
    # servers per workspace. One declared mock server, two workspaces on one
    # model, two bound sessions concurrently; each call must be answered by
    # the instance started in that session's repository.
    add_model_test(test-v2141-workspace-declared test_v2141_workspace_declared_servers.cpp)
    target_compile_definitions(test-v2141-workspace-declared PRIVATE
        MOCK_MCP_SERVER_PATH="$<TARGET_FILE:mock-mcp-server>")
    add_dependencies(test-v2141-workspace-declared mock-mcp-server)
    set_tests_properties(model/test-v2141-workspace-declared PROPERTIES TIMEOUT 900)
endif()

# test-constitutional-validation baseline is ~68s; under parallel load
# it can brush the default 120s ctest timeout. Bump to give it headroom.
set_tests_properties(model/test-constitutional-validation PROPERTIES
    TIMEOUT 240)

# ── Engine-loop tests (11) — full AgentEngine::run() ────────

add_model_test(test-e0-true-e2e           test_e0_true_e2e.cpp)
add_model_test(test-e1-single-turn        test_e1_single_turn.cpp)
add_model_test(test-e2-tool-call          test_e2_tool_call.cpp)
add_model_test(test-e3-routing            test_e3_routing.cpp)
add_model_test(test-e4-multi-turn         test_e4_multi_turn.cpp)
add_model_test(test-e5-compaction         test_e5_compaction.cpp)
add_model_test(test-e6-state-transitions  test_e6_state_transitions.cpp)
add_model_test(test-e7-delegation         test_e7_delegation.cpp)
# v2.13.1: the shared 120s ceiling is too tight for this one, and the
# evidence says so rather than the failures doing. Measured passing runs
# span 86.3s (v2.13.0 gate) to ~107s — a 1.12x margin at worst — and three
# timed-out runs were compared for WORK done, not just wall time: 25/23/18
# loop iterations, 3/3/2 delegations, 4700/4458/4796 tokens generated,
# 24458/26501/20001 prefill tokens. The run that did the LEAST work also
# timed out, which is the shape of variable throughput rather than of a
# model taking a worse path. A multi-tier delegation turn re-prefills each
# tier's tail; at ~24k prefill tokens it is the slowest scenario in the
# suite by construction.
# v2.14.6: 300 -> 480 for the third scenario (complete-only forced retry).
set_tests_properties(model/test-e7-delegation PROPERTIES TIMEOUT 480)
add_model_test(test-e8-mcp-auth           test_e8_mcp_auth.cpp)
add_model_test(test-hook-lifecycle        test_hook_lifecycle.cpp)
add_model_test(test-e9-dynamic-identity   test_e9_dynamic_identity.cpp)

# v2.3.10: coverage-only backend method smoke. Exercises every public
# LlamaCppBackend entry-point with a loaded model — structural asserts
# only. Designed to push librentropic-inference coverage past the 70%
# threshold without depending on small-model intelligence.
add_model_test(test-v2310-backend-coverage-smoke
               test_v2310_backend_coverage_smoke.cpp)

# v2.4.0: minor-release ceremony — closes the model-test scope gaps
# from the v2.3.11–v2.3.27 patch stack. Sampler knobs (presence /
# frequency / logit_bias) end-to-end through real complete() calls;
# ModelConfig knob smoke; state save/load round-trip (the v2.3.25
# release notes flagged this as deferred to model-test scope).
add_model_test(test-v240-minor-ceremony
               test_v240_minor_ceremony.cpp)

# gh#87 increment-1 gate (v2.7.0): real-flow common_chat render→generate
# →parse on gemma4. Needs the llama.cpp common/ include dir (private to
# entropic-inference).
add_model_test(test-gh87-common-chat-e2e test_gh87_common_chat_e2e.cpp)
target_include_directories(test-gh87-common-chat-e2e PRIVATE
    ${PROJECT_SOURCE_DIR}/extern/llama.cpp/common)

# gh#87 increment-2 gate (v2.7.0): drives the SAME triple through the
# backend's additive public API (set_active_tools / render_with_tools /
# parse_response). Uses entropic types + the backend header only — no
# direct llama.cpp common/ include needed.
add_model_test(test-gh87-backend-common-chat test_gh87_backend_common_chat.cpp)

# gh#87 increment-3a gate (v2.7.0): the standard generate() entry point
# routes through the common_chat path (render_prompt seam) when tools are
# staged. Combined call site: set_active_tools → generate →
# has_common_chat_params → parse_response.
add_model_test(test-gh87-backend-generate-tools
               test_gh87_backend_generate_tools.cpp)

# gh#87 Phase A (v2.7.0): per-family verification that common_chat parses
# each family's native tool-call format — the precondition for retiring the
# hand-rolled adapters. Shared logic in gh87_verify_helpers.h; one thin
# executable per family (one model load each, per the reload-SEGV constraint).
add_model_test(test-gh87-verify-qwen35    test_gh87_verify_qwen35.cpp)
add_model_test(test-gh87-verify-nemotron3 test_gh87_verify_nemotron3.cpp)
# v2.14.6: the qwen35 verify runs Qwen3.5-0.8B at full offload (it was the
# 13GB Qwen3.6-A3B under partial offload, which needed TIMEOUT 360), so the
# add_model_test default applies.

# gh#106 (v2.9.0): observe QAT thinking-model tool-call structure (TEMP/TDD).
add_model_test(test-gh106-qat-thinking     test_gh106_qat_thinking.cpp)

# gh#106 (v2.9.0): target-owned MTP speculative decode — engaged + lossless.
add_model_test(test-gh106-mtp              test_gh106_mtp.cpp)

# gh#106 (v2.9.0): MTP combined call path through orchestrator->generate().
add_model_test_per_case(test-gh106-mtp-route test_gh106_mtp_route.cpp
    "gh#106 MTP routes through orchestrator->generate()"
    "gh#108 MTP loud error propagates through orchestrator (no fallback)"
    "gh#108 MTP engages with tools staged through orchestrator (agent loop)"
    "gh#108 per-tier speculative_mtp=false overrides the global flag"
    "gh#108 (v2.10.0) a request-level grammar routes to MTP on an MTP-effective tier (grammar enforced via to_common_sampling)")

# gh#108 (v2.9.1): MTP fail-loud guards (temp/grammar/tools/streaming/n_draft)
# + greedy engagement + emergent multi-turn, on the live backend.
add_model_test(test-gh108-mtp-guards       test_gh108_mtp_guards.cpp)
set_tests_properties(model/test-gh108-mtp-guards PROPERTIES TIMEOUT 360)

# gh#108 (v2.10.3): MTP x grammar x streaming through the REAL
# orchestrator->generate_streaming path. v2.10.0 dropped the grammar and
# streaming guards and claimed streaming compatibility on the strength of the
# guard no longer firing — StreamThinkFilter and apply_adapter_parse (the two
# things it actually added) had never run under MTP, and grammar+streaming
# were never combined. Asserts MTP engaged, grammar enforced, and that the
# streamed view agrees with the buffered result.content.
add_model_test_per_case(test-gh108-mtp-stream-grammar test_gh108_mtp_stream_grammar.cpp
    "gh#108 (v2.10.3) MTP + grammar + streaming through orchestrator->generate_streaming"
    "gh#108 (v2.10.3) MTP + streaming without a grammar still streams"
    "gh#108 (v2.10.3) CONTROL: plain-decode streaming on the same tier"
    "gh#108 (v2.10.3) CONTROL: non-streaming generate on the same tier"
    "gh#134 (v2.10.4) require_tool_call forces a tool call under MTP")

# Decode-configuration benchmarks, one entry (one process) per case — each
# loads its own model:
#   mtp-e4b        gh#153: four-arm MTP vs plain throughput (plain, control,
#                  mtp, mtp-under-tier-grammar) on E4B QAT, fully offloaded.
#   mtp-a4b-partial
#                  v2.14.6: the same four arms on 26B-A4B UD-IQ2_M with
#                  gpu_layers auto, forced PARTIALLY resident by a
#                  device-derived vram_reserve_mb.
#   mtp-a4b-iq2    gh#153: the same four arms on the IQ2_M fully resident.
# v2.14.6: mtp-a4b (QAT Q4, partial because it did not fit) and
# mtp-a4b-experts (QAT Q4, forced cpu_moe_layers) left with the QAT trunk.
# The gh#153 entries write build/test-reports/bench/gh153_mtp_<model>.json.
#
# NOTE for `inv bench --filter`: ctest -R takes a REGEX, so `-mtp-a4b`
# selects every A4B entry. Anchor it (`mtp-a4b-partial$`) to run one.
add_bench_executable(test-gh108-config-benchmark test_gh108_config_benchmark.cpp)
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-mtp-e4b "[mtp-e4b]")
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-mtp-a4b-partial "[mtp-a4b-partial]")
# gh#197: one entry per context so each loads in its own process.
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-mtp-a4b-ctx32k "[mtp-a4b-ctx32k]")
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-mtp-a4b-ctx64k "[mtp-a4b-ctx64k]")
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-mtp-a4b-ctx128k "[mtp-a4b-ctx128k]")
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-mtp-a4b-iq2 "[mtp-a4b-iq2]")
# gh#193 (v2.13.2): cold prefill against residency — the term the warm-decode
# arms cannot see, and the one v2.13.1's MoE ordering rests on.
add_bench_entry(test-gh108-config-benchmark
    test-gh108-config-benchmark-prefill-residency "[prefill-residency]")

# gh#108 (v2.9.3) follow-up: multi-turn tool-calling agentic benchmark,
# E4B Q8 baseline vs E4B Q4_K_XL+MTP+flash+q4KV, through the orchestrator
# route. Loads/runs 2 models x up to 10 orchestrator calls each — generous
# timeout.
add_bench_test(test-gh108-agentic-benchmark test_gh108_agentic_benchmark.cpp)

# gh#108 follow-up: CPU-only (gpu_layers=0) feasibility check for an
# embedded-SoC-class deployment (RK3588-style: no CUDA, unified memory).
# CPU decode is slow — generous timeout for 4 configs x ~8 calls each.
add_bench_test(test-gh108-cpu-feasibility test_gh108_cpu_feasibility.cpp)

# gh#110 (v2.9.6): MTP through the REAL agent loop (entropic_run), not just
# an orchestrator call shaped like the agent loop (test-gh106-mtp-route).
add_model_test(test-gh110-mtp-agent-loop test_gh110_mtp_agent_loop.cpp)
set_tests_properties(model/test-gh110-mtp-agent-loop PROPERTIES TIMEOUT 300)

# gh#106 (v2.9.0): MTP functions on the mobile QAT (TQ2_0) trunks (E2B+E4B) —
# new×new interaction. Two cases in one binary; TQ2_0 is compute-bound on Pascal
# (~3x) and E4B is a 3GB trunk, so allow a generous timeout for both.
add_model_test(test-gh106-mtp-qat-mobile   test_gh106_mtp_qat_mobile.cpp)
set_tests_properties(model/test-gh106-mtp-qat-mobile PROPERTIES TIMEOUT 600)

# gh#87 Phase B (v2.7.0): live cutover at the orchestrator level —
# params.tools → stage_active_tools → common_chat render → parse_response →
# result.tool_calls (the agent-loop production path).
add_model_test(test-gh87-orchestrator-cutover
               test_gh87_orchestrator_cutover.cpp)

# gh#87 diagnostic (v2.7.0): multi-parameter tool-call parse through
# common_chat on the default model. Dumps rendered prompt + raw + parse.
add_model_test(test-gh87-multiparam-diag test_gh87_multiparam_diag.cpp)
set_tests_properties(model/test-gh87-multiparam-diag PROPERTIES TIMEOUT 360)

# gh#88 (v2.7.1): EMERGENT multi-turn regression — a real gemma session must
# not accumulate parrotable {action:...} meta-tool result envelopes (Fix 1
# de-fang) and must recover a parroted emission (Fix 2). The class of bug
# that single-turn coverage structurally cannot catch (see test header).
# Multi-turn loop over gemma-4 E4B (~4.5GB, full offload) — modest ceiling.
add_model_test(test-gh88-envelope-priming test_gh88_envelope_priming.cpp)
set_tests_properties(model/test-gh88-envelope-priming PROPERTIES TIMEOUT 300)

# gh#90 (v2.7.2): gemma <|"|> string-escape must preserve string typing for
# numeric-looking string args (coerce_string_typed_args). Deterministic
# parse-path test on a real gemma render.
add_model_test(test-gh90-string-typing test_gh90_string_typing.cpp)
set_tests_properties(model/test-gh90-string-typing PROPERTIES TIMEOUT 300)

# gh#95 (v2.7.4): facade-driven — identity grammar: field must constrain output.
add_model_test(test-gh95-identity-grammar test_gh95_identity_grammar.cpp)
set_tests_properties(model/test-gh95-identity-grammar PROPERTIES TIMEOUT 300)

add_model_test(test-gh96-warmkeep test_gh96_warmkeep.cpp)
set_tests_properties(model/test-gh96-warmkeep PROPERTIES TIMEOUT 300)

# gh#144 (v2.12.0): max_sessions == 1 must keep the pre-2.12.0 prefill shape.
# The dispositive check on the explicit-batch position rewrite, which fails
# silently on CPU.
add_model_test(test-gh144-no-regression
               test_gh144_no_regression_single_session.cpp)
set_tests_properties(model/test-gh144-no-regression PROPERTIES TIMEOUT 600)

# gh#144 (v2.12.0): three interleaved sessions must not leak context.
add_model_test(test-gh144-session-isolation test_gh144_session_isolation.cpp)
set_tests_properties(model/test-gh144-session-isolation PROPERTIES TIMEOUT 900)

# gh#144 (v2.12.0): concurrent bridge clients must QUEUE, over a real socket.
add_model_test(test-gh144-bridge-queue test_gh144_bridge_queue.cpp)
set_tests_properties(model/test-gh144-bridge-queue PROPERTIES TIMEOUT 900)

# gh#144 (v2.12.0): MTP must stop discarding a provably unchanged prefix.
# RED-first: written before the fix, expected to fail on current code.
add_model_test(test-gh144-mtp-retention test_gh144_mtp_prefix_retention.cpp)
set_tests_properties(model/test-gh144-mtp-retention PROPERTIES TIMEOUT 900)

# gh#144 (v2.12.0): what a session switch costs. Asserts the INSTRUMENTATION
# (prefill token counts), not output — a correctness test passes via
# cold-prefill fallback even when residency is dead.
add_model_test(test-gh144-switch-cost test_gh144_session_switch_cost.cpp)
set_tests_properties(model/test-gh144-switch-cost PROPERTIES TIMEOUT 900)

add_model_test(test-gh96-warmkeep-oracle test_gh96_warmkeep_oracle.cpp)
set_tests_properties(model/test-gh96-warmkeep-oracle PROPERTIES TIMEOUT 600)

add_model_test(test-gh97-hybrid-cache test_gh97_hybrid_cache.cpp)
set_tests_properties(model/test-gh97-hybrid-cache PROPERTIES TIMEOUT 300)

# gh#158 (v2.13.0): the EMERGENT multi-turn test for per-session concurrency.
# Two sessions on two threads through the real C ABI, plus the batch KV
# counter and a hybrid-arch (nemotron_h) desync gate. Interleaving cannot
# catch what this is for — see the file header.
add_model_test(test-gh158-concurrent test_gh158_concurrent_sessions.cpp)
set_tests_properties(model/test-gh158-concurrent PROPERTIES TIMEOUT 1200)

# gh#165 (v2.13.0): a restored conversation must actually drive the next
# turn — over a real prefill, and with what the replaced conversation left
# resident invalidated. Also the gh#164 pairing: release the weights, keep
# the conversation.
add_model_test(test-gh165-restore test_gh165_session_restore.cpp)
set_tests_properties(model/test-gh165-restore PROPERTIES TIMEOUT 900)

# gh#166 (v2.13.0): the EMERGENT multi-turn test for named workspaces. Two
# repositories on ONE resident model, two sessions bound one each, run
# CONCURRENTLY. The load-bearing assertion is the negative one: a
# handle-wide tool root passes the positive one by accident.
add_model_test(test-gh166-workspaces test_gh166_workspaces.cpp)
set_tests_properties(model/test-gh166-workspaces PROPERTIES TIMEOUT 1200)

# gh#179 (v2.14.0): the EMERGENT multi-turn test for per-workspace
# app_context. Two workspaces on ONE resident model, one context from the
# opt-in file and one from the setter, run CONCURRENTLY over three turns.
# The load-bearing assertions are the negative ones: a handle-wide context
# would give both sessions the same codename.
add_model_test(test-gh179-workspace-context test_gh179_workspace_context.cpp)
set_tests_properties(model/test-gh179-workspace-context PROPERTIES TIMEOUT 900)

# gh#204/gh#205 (v2.14.0): the multi-client ENGAGEMENT test for serving. Two
# HTTP clients with the bearer token, different session/workspace/tier, at the
# same time; concurrency is read from the bridge's own admission log.
add_model_test(test-gh204-http-multiclient test_gh204_http_multiclient.cpp)
target_link_libraries(test-gh204-http-multiclient PRIVATE httplib::httplib)
set_tests_properties(model/test-gh204-http-multiclient PROPERTIES TIMEOUT 900)

# v2.14.3: the bridge release tool. Load, release over MCP (residency read
# from the engine), then the same session recalls an earlier turn — the
# conversation is kept and the next ask reloads the model.
add_model_test(test-v2143-bridge-release test_v2143_bridge_release.cpp)
set_tests_properties(model/test-v2143-bridge-release PROPERTIES TIMEOUT 600)

# gh#211 (v2.14.4): a real model commits with a message full of shell syntax;
# the git server's argv path must keep it as text (no marker file, verbatim
# subject in history).
add_model_test(test-v2144-git-no-shell test_v2144_git_no_shell.cpp)
set_tests_properties(model/test-v2144-git-no-shell PROPERTIES TIMEOUT 600)

# v2.13.0: the EMERGENT multi-turn test for outside-root approval. A real
# model reads outside its root under `allow_outside_root: optional`; the
# host's path approver accepts one file and rejects another, and the tool
# results — and the model's recall two turns later — must reflect each.
add_model_test(test-outside-root-approval test_outside_root_approval.cpp)
set_tests_properties(model/test-outside-root-approval PROPERTIES TIMEOUT 900)

# gh#169 + gh#181 (v2.13.0): the EMERGENT multi-turn test both budget
# terminals owed. A real child does real work, hits the iteration cap in one
# scenario and the thinking-budget hard cut in the other, and the PARENT must
# receive that work — not the placeholder — through hook 9 and through its own
# context, one turn later. Two scenarios, two model loads (both tiers share
# one 2.44 GiB backend, keyed by path), a handful of short turns each.
add_model_test(test-gh169-gh181-budget-carry test_gh169_gh181_budget_carry.cpp)
set_tests_properties(model/test-gh169-gh181-budget-carry
    PROPERTIES TIMEOUT 1200)

# gh#99 (v2.8.0): facade-driven per-call tier grammar switching on one model.
add_model_test(test-gh99-run-as test_gh99_run_as.cpp)
set_tests_properties(model/test-gh99-run-as PROPERTIES TIMEOUT 300)

# gh#98 (v2.8.0): same-prefix batch — prefill-once + correctness + hybrid
# serial fallback (hybrid case on nemotron_h; v2.14.6 — was qwen35moe at partial offload).
add_model_test(test-gh98-batch test_gh98_batch.cpp)
set_tests_properties(model/test-gh98-batch PROPERTIES TIMEOUT 600)

# gh#100 (v2.8.0): q8_0 KV-cache validation on Gemma-4 E2B-Q4 + flash_attn —
# per-seq KV ~halved (→ ~2x #98 batch slots) without the E4B-Q4 breakage.
add_model_test(test-gh100-q8-kv test_gh100_q8_kv.cpp)
set_tests_properties(model/test-gh100-q8-kv PROPERTIES TIMEOUT 300)

# gh#93 (v2.8.0): facade-harness behavioral — enable_thinking:false, autoparser
# multi-param, cancel-bridge interrupt.
add_model_test(test-gh93-behavioral test_gh93_behavioral.cpp)
set_tests_properties(model/test-gh93-behavioral PROPERTIES TIMEOUT 300)

# gh#103 (v2.8.2): EMERGENT multi-turn proof that "sequential" tool_call_mode
# hard-stops generation at the first tool call, through the combined orchestrator
# path, on nemotron_h (PEG_NATIVE close marker + hybrid-arch coherence; v2.14.6 —
# was the 13GB qwen35moe at partial offload). 3-turn loop → generous timeout.
add_model_test(test-gh103-sequential-stop test_gh103_sequential_stop.cpp)
set_tests_properties(model/test-gh103-sequential-stop PROPERTIES TIMEOUT 600)

# gh#103 (v2.8.2): gemma4 severe-case proof — sequential mode stops at the gemma
# close marker `<tool_call|>` AND the tool call extracts (resolves the consumer's
# "delegate registers as zero tool calls" report: runaway-defeats-extraction vs a
# parse bug). gemma4_e4b ~4.5-7.7GB → generous timeout.
add_model_test(test-gh103-gemma-sequential test_gh103_gemma_sequential.cpp)
set_tests_properties(model/test-gh103-gemma-sequential PROPERTIES TIMEOUT 600)

# gh#105 (v2.8.3): RED-first — constitutional validator's toolless render must
# not clobber the main generation's PEG parser before the engine re-parses
# (zero tool-call extraction with validation on). Full engine loop + validation,
# gemma4_e4b (the only family on the reliable-parse path).
add_model_test(test-gh105-validator-clobbers test_gh105_validator_clobbers.cpp)
set_tests_properties(model/test-gh105-validator-clobbers PROPERTIES TIMEOUT 600)

# gh#87 (v2.7.0): generous timeout for the 13GB A3B/A4B tests (as written in
# v2.7.0; see the v2.14.6 note below for what these load now).
#
# The 120s default (add_model_test) was calibrated for FULL-GPU offload. The
# Qwen3.6-35B-A3B and Gemma-4-26B-A4B GGUFs (~13GB) live on the dev box's HDD
# and run at PARTIAL CPU offload (gpu_layers=20) on an 11GB GPU — far slower
# than full-GPU, and a cold-cache HDD read of ~13GB compounds it (warm: ~6s;
# cold-in-suite: well past 120s). These partial-offload runs validate
# CORRECTNESS, not performance (you cannot estimate model throughput from a
# partial-offload run). The real hazard: a 120s SIGKILL fires MID-CUDA, leaves
# the GPU context corrupted, and the next heavy GPU test (the speculative
# pair) then faults and takes down the terminal. A generous ceiling lets these
# exit cleanly; a genuine hang (>600s) still trips it.
#
# v2.14.6: the A4B tests now load the 10GB UD-IQ2_M — v219 + cutover at full
# offload (it fits the card), the backend-direct gh87 three still at
# gpu_layers=15. Still a ~10GB cold read, so they keep the ceiling. The
# Qwen entries left this list with the 13GB Qwen3.6-A3B; their qwen35
# replacements load a 0.8GB model.
set_tests_properties(
    model/test-v219-gemma4-a4b
    model/test-gh87-common-chat-e2e
    model/test-gh87-backend-common-chat
    model/test-gh87-backend-generate-tools
    model/test-gh87-orchestrator-cutover
    PROPERTIES TIMEOUT 600)

# gh#137 (v2.11.0): a tier with enable_thinking:false generated 77-154 chars
# and delivered 0. Five source-level hypotheses died (strip greediness, the
# toolless render path, enable_thinking threading, template support, named
# channels), and our strip provably agrees with the model's own jinja
# strip_thinking macro. So this MEASURES instead: it drives a real toolless
# gemma4 turn and pins the one pairing the engine gets wrong — delivering
# empty content while advising "Raise max_tokens" on a turn that finished
# with finish=stop, which no budget increase can fix.
add_model_test(test-gh137-thinking-strip test_gh137_thinking_strip.cpp)

# v2.13.1: `gpu_layers: auto` against a real GGUF and a real card. The CPU
# tests feed it synthetic shapes, which proves the arithmetic and nothing
# about whether the metadata read returns what the model actually is.
add_model_test(test-auto-placement-real test_auto_placement_real.cpp)

# v2.14.6: the same `auto` against a REAL load. No model in the pared set is
# larger than the card, so `vram_reserve_mb` (derived from the device, never
# pinned) shrinks the budget instead: one case must resolve a genuine partial
# offload and stay inside total - reserve, the other must be refused with
# TIER_MODEL_TOO_LARGE. Per-case so each load gets a fresh process (gh#142).
add_model_test_per_case(test-auto-placement-offload-real
    test_auto_placement_offload_real.cpp
    "gh#148 auto: a VRAM reserve forces a real partial offload that stays inside its budget"
    "gh#148 auto: a reserve no placement can fit is refused with a typed error")
set_tests_properties(
    model/test-auto-placement-offload-real-c1
    model/test-auto-placement-offload-real-c2
    PROPERTIES TIMEOUT 600)

# gh#194 (v2.13.2): prefill_tokens must reach a consumer and AGREE with the
# engine's own log. Two counters that cannot be compared is how it stayed
# broken through a release that shipped the field for consumers.
add_model_test(test-gh194-prefill-published test_gh194_prefill_published.cpp)
set_tests_properties(model/test-gh137-thinking-strip PROPERTIES TIMEOUT 360)

# gh#164 (v2.13.0): explicit release + lazy reload, on BOTH a plain-KV and a
# hybrid/recurrent architecture, plus the public C ABI through configure_dir.
# Per-case so each load/release/reload cycle gets a fresh process — this test
# deliberately loads the same model twice, which is exactly the accumulation
# the per-case split exists for.
add_model_test_per_case(test-gh164-release-reload test_gh164_release_reload.cpp
    "gh#164: release then reload decodes correctly on gemma4 (plain KV)"
    "gh#164: release then reload decodes correctly on a hybrid arch"
    "gh#164: entropic_release_model frees VRAM through the C ABI")
set_tests_properties(
    model/test-gh164-release-reload-c1
    model/test-gh164-release-reload-c2
    model/test-gh164-release-reload-c3
    PROPERTIES TIMEOUT 600)
add_model_test(test-v2145-failed-turn test_v2145_failed_turn.cpp)
set_tests_properties(model/test-v2145-failed-turn PROPERTIES TIMEOUT 600)
add_model_test(test-v2146-host-robustness test_v2146_host_robustness.cpp)
set_tests_properties(model/test-v2146-host-robustness PROPERTIES TIMEOUT 900)
