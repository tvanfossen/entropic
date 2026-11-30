# SPDX-License-Identifier: Apache-2.0
add_executable(entropic-tests
    types/error_test.cpp
    types/config_structs_test.cpp
    types/logging_test.cpp
    types/content_test.cpp
    types/message_multimodal_test.cpp
    types/messages_json_test.cpp
    types/session_logger_test.cpp
)

target_link_libraries(entropic-tests PRIVATE
    entropic-types
    # gh#59 (v2.3.1): entropic_last_error moved to facade in v2.2.6.
    # entropic-tests' error_test.cpp still tests it (NULL-handle path),
    # so link the facade. Latent link break since v2.2.6 — surfaced
    # when the gh#59 logging rewrite forced this target to rebuild.
    entropic-facade
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.8.1: Config + Prompts tests
add_executable(entropic-config-tests
    config/bundled_models_test.cpp
    # v2.14.7 (gh#184): a truncated model file is never taken as installed.
    config/download_verdict_test.cpp
    config/validate_test.cpp
    config/loader_test.cpp
    config/app_context_content_test.cpp
    # gh#163 (v2.13.0): does a top-level app_context path survive the layered
    # merge, and can a consumer tell "not configured" from "turned off" from
    # "rejected"? One log line served all three.
    config/app_context_layering_test.cpp
    config/yaml_util_test.cpp
    config/env_overrides_test.cpp
    prompts/prompt_parse_test.cpp
    prompts/classification_prompt_test.cpp
    # gh#211 (v2.14.4): a configured identity must load.
    prompts/identity_validation_test.cpp
)

target_include_directories(entropic-config-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/config
    ${PROJECT_SOURCE_DIR}/src/cli  # v2.14.7: download_verdict.h
)

target_link_libraries(entropic-config-tests PRIVATE
    entropic-prompts
    entropic-config
    entropic-types
    ryml::ryml
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# Pass test data directory as a compile-time define
target_compile_definitions(entropic-config-tests PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../data"
)

# v1.8.2: Inference tests
# v1.8.3: Added prompt_cache_test.cpp
# v1.9.10: Added logprob_evaluation_test.cpp
# v1.9.13: Added backend_capabilities_test.cpp
add_executable(entropic-inference-tests
    inference/backend_lifecycle_test.cpp
    inference/adapter_base_test.cpp
    # gh#87 Phase D (v2.7.0): autoparser families keep their hand-rolled
    # multi-parameter parser (common_chat's PEG autoparser only extracts the
    # first <parameter=>), so these tests cover live code. The gemma4 adapter
    # test + the per-adapter acceptance gate stay removed — gemma4 parses via
    # common_chat's dedicated PEG_GEMMA4 grammar (covered by the gh#87 model
    # tests).
    inference/qwen35_adapter_test.cpp
    inference/qwen36_adapter_test.cpp
    inference/nemotron3_adapter_test.cpp
    inference/xml_parameter_parser_test.cpp
    # gh#108 (v2.10.3): per-family thinking-marker removal. gemma4 has no
    # adapter, so it resolves to GenericAdapter, which strips <think> and
    # leaves <|channel> intact — a toolless gemma4 generate leaks raw
    # reasoning on every path.
    inference/thinking_markers_test.cpp
    # gh#134 (v2.10.4): every grammar source must reach the sampler. The
    # tool-derived source (common_chat_templates_apply) is discarded today.
    inference/grammar_source_invariant_test.cpp
    # gh#154 follow-up (v2.13.0): an unregistered tier grammar refuses the
    # RUN, not configure — `entropic_grammar_register*` needs an
    # orchestrator, so a configure-time refusal made register-after-
    # configure impossible. No GGUF needed: the gate runs before get_model.
    inference/tier_grammar_gate_test.cpp
    inference/empty_content_diagnosis_test.cpp
    inference/vram_footprint_test.cpp
    # v2.14.7 (gh#235): KV priced from the attention shape.
    inference/kv_shape_test.cpp
    # v2.14.7 (gh#235): an MTP tier loads without CPU weight repacking.
    inference/mtp_repack_test.cpp
    # gh#136 (v2.10.4): 316 sanitized at INGRESS, not per-egress-site.
    inference/utf8_ingress_invariant_test.cpp
    # gh#134/gh#58 (v2.10.4): the new per-turn staged backend state must be
    # per-instance — sassafras-class runs concurrent handles.
    inference/multi_handle_state_test.cpp
    inference/orchestrator_test.cpp
    inference/generation_params_test.cpp
    inference/prompt_cache_test.cpp
    inference/warm_keep_util_test.cpp
    # gh#144 (v2.12.0): pure session-pool geometry derivation.
    inference/session_pool_util_test.cpp
    # gh#158 (v2.13.0): a batch must not wipe another session's KV.
    inference/batch_kv_util_test.cpp
    # gh#144 (v2.12.0): per-session KV residency.
    inference/session_residency_test.cpp
    # v2.12.0: oversized-model GPU/CPU split from actual free VRAM.
    inference/partial_offload_test.cpp
    # gh#153 #42(iii) (v2.13.0): expert-tensor offload — the pattern set is
    # matched against the literal gemma4 MoE tensor names with the same
    # std::regex_search llama-model-loader.cpp uses, and the tail regex is
    # compared against the vendored LLM_FFN_EXPS_REGEX so a pin bump that
    # renames it fails here instead of silently offloading nothing.
    inference/expert_offload_test.cpp
    # v2.13.1: gpu_layers auto derives a placement from the GGUF shape.
    inference/auto_placement_test.cpp
    inference/thinking_guard_test.cpp
    # gh#149 (v2.13.0): the REPORTING side of that same policy — a model
    # test's SKIP text must name the rule that actually fired. Pure string
    # mapping over tests/model/model_skip_reason.h, so it runs on CPU with
    # no GGUF; the model-suite sites it feeds cannot be exercised here.
    inference/model_skip_reason_test.cpp
    inference/generation_summary_test.cpp
    # gh#103 (v2.8.2): CPU pin for the family-aware tool-call close-marker map
    # (sequential tool_call_mode). Vendor-coupled to the common_chat PEG
    # section_end defaults; needs the llama.cpp common/ include for <chat.h>.
    inference/tool_call_markers_test.cpp
    # gh#93 (v2.8.0): shared typed tool-call serializer — single source of
    # truth for production + harness (closes a harness↔production fidelity gap).
    inference/tool_call_serialize_test.cpp
    # gh#98 (v2.8.0): same-prefix batch shared-prefix decision logic.
    inference/batch_util_test.cpp
    # gh#108 (v2.9.1): MTP fail-loud envelope predicate (greedy/unconstrained/
    # no-tools/non-streaming) — pure, CPU-testable decision behind the loud errors.
    inference/mtp_envelope_test.cpp
    # gh#98 (v2.8.0): temp seq_id pool must hand out distinct ids (the
    # collision the multi-seq batch relies against; model test can't catch it).
    inference/seq_id_pool_test.cpp
    inference/logprob_evaluation_test.cpp
    inference/vision_adapter_test.cpp
    inference/image_preprocessor_test.cpp
    inference/backend_capabilities_test.cpp
    # v2.2.4 (gh#57): VRAM-aware tier residency surface — metadata-only
    # tests that don't require a real GGUF.
    inference/residency_test.cpp
    # v2.3.10: C ABI surface coverage via MockBackend reinterpret_cast
    inference/inference_c_api_test.cpp
    # v2.3.10 top-up (gh#23): InferenceInterface factory coverage —
    # drives parse_msgs / parse_params / extract_tier / iface_* C
    # callbacks against an empty ModelOrchestrator (no real model
    # required — orchestrator returns build_no_model_error).
    inference/interface_factory_test.cpp
    # v2.3.10: LlamaCppBackend ↔ Tokenizer seam coverage via MockTokenizer
    inference/tokenizer_seam_test.cpp
    # v2.3.10: LlamaCppBackend ↔ Sampler seam coverage via MockSamplerFactory
    inference/sampler_seam_test.cpp
    # v2.13.0: prompt-vs-context admission gate. Pure arithmetic + the real
    # generate path driven headless through the v2.3.10 Tokenizer/Sampler
    # seams, so the refusal and the "zero decode" half are both CPU-testable.
    inference/context_fit_test.cpp
    # gh#95 (audit Pattern C): CPU-tier proof that a non-empty
    # GenerationParams.grammar actually ENGAGES a grammar constraint in the
    # REAL LlamaCppSamplerFactory chain (vocab-only GGUF, no llama_context).
    # Closes the fail-open previously only caught by GPU model tests that
    # SKIP on CI. Links `llama` (already linked) + uses ENTROPIC_SOURCE_DIR.
    inference/grammar_engagement_test.cpp
    # v2.14.6: Gemma 4 REQUIRED root-rule patch (pure string function).
    inference/gemma4_required_grammar_test.cpp
    # v2.14.6: an unreadable Gemma 4 call span is never silently dropped.
    inference/gemma4_dropped_tool_text_test.cpp
    # v2.14.7 (gh#222): a call missing a required argument is kept.
    inference/response_parse_prefer_test.cpp
    # v2.14.7 (gh#228): physical-core thread defaults, batch threads set.
    inference/cpu_threads_test.cpp
    # v2.3.10: REAL llama.cpp paths for LlamaCppTokenizer + do_load /
    # do_unload using vocab-only ggml-vocab-*.gguf fixtures (CPU-only,
    # sub-100MB). Pushes llama_cpp_tokenizer.cpp 0% → ~100% and the
    # load/unload portions of llama_cpp_backend.cpp 4% → ~20-35%
    # without needing real-weight models. Links `llama` directly for
    # the vocab-only model load helper.
    inference/vocab_only_smoke_test.cpp
    # v2.3.10: Unit-scope real-model smoke. Loads
    # $HOME/.entropic/models/Qwen3.5-0.8B-Q8_0.gguf (~0.8GB, CPU-only)
    # to drive load → activate → generate → deactivate → unload paths
    # in llama_cpp_backend.cpp that vocab-only smoke can't reach.
    # WARN-skips when the model is absent so the suite still runs.
    inference/backend_real_model_smoke_test.cpp
    inference/mmproj_mismatch_test.cpp  # gh#240 (v2.15.0): real GGUF + mmproj
)

target_include_directories(entropic-inference-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
    # gh#103: tool_call_markers.h includes <chat.h> (common_chat_format enum).
    ${PROJECT_SOURCE_DIR}/extern/llama.cpp/common
)

target_link_libraries(entropic-inference-tests PRIVATE
    entropic::inference
    entropic-core  # gh#108 (v2.10.0): StreamThinkFilter used in orchestrator.cpp
    entropic-types
    # v2.3.10: vocab_only_smoke_test.cpp calls the llama.cpp C API
    # directly (llama_model_load_from_file with vocab_only=true) to
    # build a borrowed llama_vocab* for the LlamaCppTokenizer real-vocab
    # smoke. The other inference tests only need entropic::inference,
    # so this link is specifically for the vocab-only smoke path.
    llama
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.9.11: Test data directory for image preprocessor tests
# v2.3.10: ENTROPIC_SOURCE_DIR resolves extern/llama.cpp/models/
# ggml-vocab-*.gguf fixtures for vocab_only_smoke_test.cpp.
target_compile_definitions(entropic-inference-tests PRIVATE
    TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../data"
    ENTROPIC_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)

# gh#87 (v2.7.0): unit-scope real-model smoke for the orchestrator
# generate path (resolve_and_stage / stage_active_tools /
# apply_adapter_parse + per-tier dispatch). SEPARATE binary so its one
# Qwen3.5-0.8B load runs in its own process — never sharing with
# backend_real_model_smoke_test's load in entropic-inference-tests,
# which would re-introduce the repeated-load CUDA-shutdown SEGV.
add_executable(entropic-inference-orch-realmodel-tests
    inference/orchestrator_real_model_smoke_test.cpp
)
target_include_directories(entropic-inference-orch-realmodel-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)
target_link_libraries(entropic-inference-orch-realmodel-tests PRIVATE
    entropic::inference
    entropic-core  # gh#108 (v2.10.0): StreamThinkFilter used in orchestrator.cpp
    entropic-types
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# gh#157 (v2.13.0): deferred default-tier load. SEPARATE binary for the
# same reason as the orchestrator real-model smoke above — its one
# Qwen3.5-0.8B load must not share a process with another one.
add_executable(entropic-deferred-load-tests
    inference/deferred_load_test.cpp
)
target_include_directories(entropic-deferred-load-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)
target_link_libraries(entropic-deferred-load-tests PRIVATE
    entropic::inference
    entropic-core
    entropic-types
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# gh#164 (v2.13.0): explicit release + lazy reload. SEPARATE binary — it is
# the one test that deliberately loads the same model twice in one process
# (that is the feature), CPU-only so the repeated load never re-enters CUDA.
add_executable(entropic-release-model-tests
    inference/release_model_test.cpp
)
target_include_directories(entropic-release-model-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)
target_link_libraries(entropic-release-model-tests PRIVATE
    entropic::inference
    entropic-core
    entropic-types
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# gh#148 (v2.13.0): whole-file load counting. SEPARATE binary so the
# process-wide counter is not perturbed by another test's model load.
add_executable(entropic-load-count-tests
    inference/load_count_test.cpp
)
target_include_directories(entropic-load-count-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)
target_link_libraries(entropic-load-count-tests PRIVATE
    entropic::inference
    entropic-core
    entropic-types
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.9.2: Adapter manager tests (uses mock llama.cpp adapter symbols)
add_executable(entropic-adapter-tests
    inference/adapter_manager_test.cpp
    inference/adapter_orchestrator_test.cpp
    ${PROJECT_SOURCE_DIR}/src/inference/adapter_manager.cpp
)

target_include_directories(entropic-adapter-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)

target_link_libraries(entropic-adapter-tests PRIVATE
    entropic-types
    llama
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.9.3: Grammar registry tests
add_executable(entropic-grammar-tests
    inference/grammar_registry_test.cpp
    inference/grammar_orchestrator_test.cpp
    ${PROJECT_SOURCE_DIR}/src/inference/grammar_registry.cpp
)

target_include_directories(entropic-grammar-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)

target_link_libraries(entropic-grammar-tests PRIVATE
    entropic-types
    llama
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v2.1.11: Speculative compat helper tests (mock llama_vocab_* symbols
# at link time — no real model required).
add_executable(entropic-speculative-compat-tests
    inference/speculative_compat_test.cpp
    ${PROJECT_SOURCE_DIR}/src/inference/speculative_compat.cpp
)

target_include_directories(entropic-speculative-compat-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)

target_link_libraries(entropic-speculative-compat-tests PRIVATE
    entropic-types
    llama
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v2.1.11: SecondaryModelLoader role-state tests
add_executable(entropic-secondary-loader-tests
    inference/secondary_model_loader_test.cpp
)

target_link_libraries(entropic-secondary-loader-tests PRIVATE
    entropic::inference
    entropic-core  # gh#108 (v2.10.0): StreamThinkFilter used in orchestrator.cpp
    entropic-types
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.9.7: Profile registry + throughput tracker tests
add_executable(entropic-cap-tests
    inference/profile_registry_test.cpp
    inference/throughput_tracker_test.cpp
    ${PROJECT_SOURCE_DIR}/src/inference/profile_registry.cpp
    ${PROJECT_SOURCE_DIR}/src/inference/throughput_tracker.cpp
)

target_include_directories(entropic-cap-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
)

target_link_libraries(entropic-cap-tests PRIVATE
    entropic-types
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.8.4: Core engine tests
# v1.8.6: Added delegation, worktree, auto-chain tests
# v2.1.5: worktree replaced by sandbox (gh#29)
add_executable(entropic-core-tests
    core/compaction_test.cpp
    core/prompt_log_util_test.cpp
    core/compactor_registry_test.cpp
    core/directives_test.cpp
    core/context_manager_test.cpp
    core/engine_test.cpp
    core/sandbox_test.cpp
    core/delegation_manager_test.cpp
    core/auto_chain_test.cpp
    core/hook_registry_test.cpp
    core/constitutional_validator_test.cpp
    core/validation_hook_test.cpp
    core/response_generator_test.cpp
    core/message_queue_test.cpp  # gh#40 (v2.1.10)
    core/turn_exclusion_test.cpp  # gh#144 (v2.12.0)
    core/session_conversation_test.cpp  # gh#144 (v2.12.0)
    core/workspace_prompt_test.cpp      # gh#179 (v2.14.0)
    core/stream_route_test.cpp          # gh#208 (v2.14.2)
    # v2.3.10: backstop coverage for streaming <think> tag filter
    core/stream_think_filter_test.cpp
)

target_include_directories(entropic-core-tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/core
)

target_link_libraries(entropic-core-tests PRIVATE
    entropic-core
    entropic-types
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.8.5: MCP tool system tests
# v1.8.7: Added external client, reconnect, discovery tests
add_executable(entropic-mcp-tests
    mcp/tool_registry_test.cpp
    mcp/server_base_test.cpp
    mcp/permission_manager_test.cpp
    mcp/tool_executor_test.cpp
    mcp/server_manager_test.cpp
    # v2.14.0 (gh#199, gh#200): external-server enablement + self-bridge.
    mcp/discovery_policy_test.cpp
    # gh#158 (v2.13.0): the root lock's owner / shared / exclusive rules
    mcp/tool_root_lock_test.cpp
    mcp/tool_calling_loop_test.cpp
    # v2.14.7: ON_COMPLETE rejection through the registry reaches the model.
    mcp/complete_rejection_loop_test.cpp
    # v2.14.7 (gh#253): every emitted directive reaches its handler.
    mcp/directive_wiring_test.cpp
    # v2.14.8 (gh#255): the active phase reaches the generation.
    mcp/phase_apply_test.cpp
    # v2.14.8 (gh#257): bash_commands is enforced at dispatch.
    mcp/bash_commands_test.cpp
    # Per-server behavioral tests
    mcp/servers/filesystem_test.cpp
    # gh#203 (v2.14.0): outputSchema contract tests.
    mcp/servers/filesystem_contract_test.cpp
    mcp/servers/tool_contract_gate_test.cpp
    mcp/servers/ignore_matcher_test.cpp
    mcp/servers/bash_test.cpp
    mcp/servers/git_test.cpp
    # gh#211 (v2.14.4): no git argument reaches a shell.
    mcp/servers/git_injection_test.cpp
    mcp/servers/diagnostics_test.cpp
    mcp/servers/web_test.cpp
    mcp/servers/entropic_test.cpp
    # v1.8.7: External MCP tests
    mcp/external_client_test.cpp
    mcp/reconnect_policy_test.cpp
    mcp/mcp_json_discovery_test.cpp
    # v2.3.10: SSE transport coverage
    mcp/transport_sse_test.cpp
    # v1.9.4: MCP authorization tests
    mcp/mcp_key_set_test.cpp
    mcp/mcp_authorization_test.cpp
    mcp/tool_executor_authorization_test.cpp
    # v1.9.12: Diagnose + self-inspection
    mcp/tool_call_history_test.cpp
    mcp/servers/diagnose_test.cpp
    mcp/servers/inspect_test.cpp
    # v2.0.6-rc16: Context window inspection (P2-16)
    mcp/servers/context_inspect_test.cpp
    # v2.1.0 #47: UTF-8 sanitizer for inbound tool-result strings
    mcp/utf8_sanitize_test.cpp
    # v2.1.0 #44: tool-result content classifiers (empty/error)
    mcp/tool_result_classify_test.cpp
    # v2.1.5 gh#19: StdioTransport display_name sanitization
    mcp/stdio_transport_test.cpp
    mcp/gh150_interrupt_latch_test.cpp
    # gh#133 (v2.10.1): dlopen-based MCP server plugin loader
    mcp/plugin_loader_test.cpp
)

# gh#133 (v2.10.1): fixture plugins for the loader tests.
#
# Built as MODULE libraries (dlopen targets, never linked against) from the
# public interface header alone — a faithful stand-in for a third-party
# plugin. -fvisibility=hidden is deliberate: it makes these fixtures the
# control that keeps the ENTROPIC_EXPORT declarations in i_mcp_server.h
# load-bearing, since GCC silently drops a visibility attribute applied to a
# definition whose declaration lacked one.
add_library(entropic-test-plugin MODULE mcp/fixtures/test_plugin.cpp)
target_link_libraries(entropic-test-plugin PRIVATE entropic-types)
set_target_properties(entropic-test-plugin PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    PREFIX "lib"
    SUFFIX ".so"
)

# Same source, incompatible API version — gives the loader's version-mismatch
# rejection a real .so to reject rather than a mocked return code.
add_library(entropic-test-plugin-badversion MODULE mcp/fixtures/test_plugin.cpp)
target_link_libraries(entropic-test-plugin-badversion PRIVATE entropic-types)
target_compile_definitions(entropic-test-plugin-badversion PRIVATE
    TEST_PLUGIN_API_VERSION=99
    TEST_PLUGIN_SERVER_NAME="badversion"
)
set_target_properties(entropic-test-plugin-badversion PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    PREFIX "lib"
    SUFFIX ".so"
)

add_dependencies(entropic-mcp-tests
    entropic-test-plugin
    entropic-test-plugin-badversion
)

target_include_directories(entropic-mcp-tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/mcp   # gh#257: bash_allowlist.h
)

# Pass source-tree data dir for tool JSON resolution in tests
target_compile_definitions(entropic-mcp-tests PRIVATE
    TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/data"
    TEST_PLUGIN_DIR="${CMAKE_CURRENT_BINARY_DIR}"
)

target_link_libraries(entropic-mcp-tests PRIVATE
    entropic-mcp
    entropic-core
    entropic-types
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

# v1.8.8: Storage tests
if(ENTROPIC_STORAGE_SQLITE)
    add_executable(entropic-storage-tests
        storage/database_test.cpp
        storage/backend_test.cpp
        storage/c_interface_test.cpp
        storage/permission_persister_test.cpp
        storage/audit_entry_test.cpp
        storage/audit_logger_test.cpp
    )

    target_link_libraries(entropic-storage-tests PRIVATE
        entropic-storage
        entropic-types
        nlohmann_json::nlohmann_json
        spdlog::spdlog
        Catch2::Catch2WithMain
    )

    # database_test.cpp uses sqlite3 API directly for stmt binding
    target_link_libraries(entropic-storage-tests PRIVATE SQLite::SQLite3)
    # v2.14.7 (gh#224): the header-only storage serializer the engine writes
    # with, round-tripped through the real backend.
    target_include_directories(entropic-storage-tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/core)
endif()

# v1.8.9: C API stabilization tests
add_executable(entropic-api-tests
    api/api_version_test.cpp
    api/identity_api_test.cpp
    api/hook_stub_test.cpp
    api/error_enum_test.cpp
    api/facade_integration_test.cpp
    # v2.1.1 (#3): UTF-8 sanitization at the C-API outbound boundary.
    api/serialize_messages_utf8_test.cpp
    # v2.1.10 (gh#40): mid-gen user-message queue ABI surface.
    api/message_queue_abi_test.cpp
    # v2.2.3 (gh#56): sp_get_history must truncate on UTF-8 codepoint
    # boundaries — direct unit test of the facade-local helper.
    api/utf8_safe_substr_test.cpp
    # v2.2.5 (gh#58): two-handles-in-one-process probe + re-entry guard.
    api/multi_handle_test.cpp
    # v2.3.8: facade coverage gap — JSON serializers private header.
    api/json_serializers_test.cpp
    # v2.3.8: facade coverage gap — MCP C API NULL/INVALID_STATE branches.
    api/entropic_mcp_test.cpp
    # v2.3.10: facade coverage gap — entropic.cpp NULL/unconfigured-handle
    # branches across the full C API surface.
    api/entropic_capi_test.cpp
    # gh#163 (v2.13.0): app_context must arrive through all three configure
    # doors, not just the one the loader tests open.
    api/app_context_roundtrip_test.cpp
    # gh#166 (v2.13.0): named workspaces — one resident model, many
    # repositories. White-box on engine_handle.h for the routing decision.
    api/workspace_test.cpp
    # v2.13.0: outside-root file access asks the host's path approver by
    # default, with explicit allow/deny lists; workspaces stay confined.
    api/path_approval_test.cpp
    # v2.14.0 (gh#199, gh#200): external MCP servers connect only when an
    # operator enabled them; YAML external_servers finally connect.
    api/mcp_discovery_gate_test.cpp
    # gh#205 (v2.14.0): streaming under a named tier — argument contract.
    api/run_session_streaming_as_test.cpp
    # gh#204 (v2.14.0): Streamable-HTTP front end and its security bar.
    api/http_listener_test.cpp
    # gh#158 (v2.13.0): the built-in servers' own state — read tracker and
    # working directory — shared by concurrent sessions on the default set.
    api/builtin_server_sharing_test.cpp
    # v2.13.0: mcp.bash.timeout_seconds reaches the dispatched bash server,
    # and the timeout is enforced end to end.
    api/bash_timeout_config_test.cpp
    # v2.0.11: External bridge tests (links facade for ENTROPIC_EXPORT symbols)
    mcp/external_bridge_test.cpp
    # gh#130 (v2.10.2): bridge final-text selection — includes the private
    # src/facade/final_text.h (same pattern as serialize_messages_utf8_test).
    api/final_text_test.cpp
    # gh#145 (v2.12.0): bridge tool-namespace rule — includes the private
    # src/facade/tool_namespace.h (same pattern as final_text_test).
    api/tool_namespace_test.cpp
    # v2.1.7 (gh#34): mcp-bridge CLI relay round-trip tests.
    mcp/mcp_bridge_relay_test.cpp
    # gh#204 (v2.14.0): `entropic serve` end to end, over HTTP.
    api/serve_cli_test.cpp
    # gh#203 (v2.14.0): followup shape through the real storage provider.
    api/followup_provider_test.cpp
    # gh#179 (v2.14.0): per-workspace app_context.
    api/workspace_app_context_test.cpp
    # v2.14.3: the bridge release tool.
    api/bridge_release_tool_test.cpp
    # gh#211 (v2.14.4): workspace_roots allowlist.
    api/workspace_roots_test.cpp
    # v2.14.8 (gh#213): every bundled identity can finish a turn.
    api/bundled_completion_test.cpp
    # v2.14.8 (gh#146): saved KV state carries and checks a header.
    api/state_header_test.cpp
)

# v2.1.1 (#3): serialize_messages_utf8_test.cpp #includes the private
# json_serializers.h header from src/facade.
target_include_directories(entropic-api-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/facade
    ${PROJECT_SOURCE_DIR}/src/core   # gh#213: completion_gate.h
)

# v2.1.2 (#4): api_version_test.cpp reads the repo-root VERSION file at
# test time to verify that runtime entropic_version() matches the
# canonical declared version. Inject the absolute path here so the test
# stays portable across out-of-tree builds.
target_compile_definitions(entropic-api-tests PRIVATE
    ENTROPIC_VERSION_FILE_PATH="${PROJECT_SOURCE_DIR}/VERSION"
    # v2.1.7 (gh#34): mcp-bridge relay round-trip test forks the entropic
    # binary and exchanges bytes through a fake unix-socket server. The
    # binary lives next to the test in the build tree.
    ENTROPIC_CLI_BIN_PATH="$<TARGET_FILE:entropic>"
    # v2.13.0: path_approval_test.cpp parses the SHIPPED
    # data/default_config.yaml, because what it must prove is a property of
    # the file every consumer on bundled defaults actually runs with.
    ENTROPIC_REPO_DATA_DIR="${PROJECT_SOURCE_DIR}/data"
)
add_dependencies(entropic-api-tests entropic)

target_link_libraries(entropic-api-tests PRIVATE
    entropic-facade
    entropic-core
    entropic-types
    spdlog::spdlog
    Catch2::Catch2WithMain
    # gh#204 (v2.14.0): http_listener_test is an HTTP client of the listener.
    httplib::httplib
)

# v1.8.9: C99 header compilation test (pure C, not C++)
add_executable(entropic-c99-test api/header_c99_test.c)
target_link_libraries(entropic-c99-test PRIVATE entropic-facade entropic-types)
set_target_properties(entropic-c99-test PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)
# C99 test just needs to compile and link — run it as a test
add_test(NAME entropic-c99-header-test COMMAND entropic-c99-test)

# v1.9.6: Identity manager tests (cross-library: core + inference + mcp).
# v2.0.5: sublibs are OBJECT libraries now — link them in directly
# rather than compiling individual .cpp files (which would collide with
# the OBJECT libs' own copies when both get absorbed).
add_executable(entropic-identity-tests
    core/identity_manager_test.cpp
    core/identity_validation_test.cpp
)

target_include_directories(entropic-identity-tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/inference
    ${PROJECT_SOURCE_DIR}/src/mcp
)

target_link_libraries(entropic-identity-tests PRIVATE
    entropic-core
    entropic-types
    entropic-mcp
    entropic::inference
    llama
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Catch2::Catch2WithMain
)

include(CTest)
include(Catch)
catch_discover_tests(entropic-tests)
catch_discover_tests(entropic-config-tests)
catch_discover_tests(entropic-inference-tests)
catch_discover_tests(entropic-inference-orch-realmodel-tests)
catch_discover_tests(entropic-deferred-load-tests)
catch_discover_tests(entropic-release-model-tests)
catch_discover_tests(entropic-load-count-tests)
catch_discover_tests(entropic-adapter-tests)
catch_discover_tests(entropic-speculative-compat-tests)
catch_discover_tests(entropic-secondary-loader-tests)
catch_discover_tests(entropic-grammar-tests)
catch_discover_tests(entropic-cap-tests)
catch_discover_tests(entropic-core-tests)
catch_discover_tests(entropic-mcp-tests)
catch_discover_tests(entropic-api-tests)
catch_discover_tests(entropic-identity-tests)
if(ENTROPIC_STORAGE_SQLITE)
    catch_discover_tests(entropic-storage-tests)
endif()

# ── Python lane (v2.14.8, user decision 2026-11-26) ─────────────────
# The Python tests (bindings generator, ABI manifest, pythonic facade,
# install-engine) ran in no gate. One ctest entry runs them with the
# project venv, so `inv test` (pre-commit) and CI both do. A missing venv
# is a FAILING test naming the problem, never a skip.
set(ENTROPIC_VENV_PYTHON "${PROJECT_SOURCE_DIR}/.venv/bin/python")
if(EXISTS "${ENTROPIC_VENV_PYTHON}")
    add_test(NAME python/pytest
        COMMAND "${ENTROPIC_VENV_PYTHON}" -m pytest -q -p no:cacheprovider
                "${PROJECT_SOURCE_DIR}/tests/unit"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
else()
    add_test(NAME python/pytest
        COMMAND sh -c "echo 'python/pytest: ${ENTROPIC_VENV_PYTHON} not found; create the venv (pip install -e .[dev])'; exit 1")
endif()
