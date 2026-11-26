## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-ABI-002 | C++ exceptions never cross any .so boundary | entropic_create_identity, entropic_update_identity |
| REQ-API-005 | Uniform precondition guard on every exported entry point | entropic_create_identity, entropic_update_identity, entropic_destroy_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-COMPACT-001 | Threshold compaction preserving task-bearing messages, snapshot first | save_snapshot |
| REQ-COMPACT-002 | Fill-gated tool-result pruning and persistent context anchors | run |
| REQ-DELEG-001 | Delegation admission guards reject before a child loop runs | delegation_pair_block_reason, record_delegation_outcome, push_delegation_pair_blocked, reject_delegation_if_guarded, reject_repeated_delegation |
| REQ-DELEG-002 | Delegation lifecycle from preconditions to result fold-back | save_child_conversation, run_child, build_child_result, persist_run_conversation, execute_pending_delegation |
| REQ-DELEG-003 | Relay-single-delegate promotion with coverage-gap suppression | build_child_result |
| REQ-HOOK-001 | Thread-safe hook dispatch with priority, chaining and isolation | fire_pre, fire_pre |
| REQ-HOOK-002 | Engine fires hooks at every lifecycle boundary, including a vetoable completion | set_hooks, set_hooks, fire_vram_pressure |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | build_params_json, run, seed_system_prompt_for_tier, set_tier_info, has_tier, get_tier_allowed_tools, tier_system_prompt, tri_resolve_tier, tri_tier_exists, tri_get_tier_param, build_params_json |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | entropic_create_identity, entropic_update_identity, entropic_destroy_identity, remove_tier_info, validate_phases, identity_config_from_json, child_info_for_identity, register_dynamic_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-IDEN-004 | An identity's active phase sets the sampler fields it declares | resolve_phase, declared_phases, refuse_phase_change, set_phase_resolver, dir_phase, refuse_phase_change, resolve_phase, declared_phases, append_phase_params |
| REQ-INFER-002 | Teardown releases every model, context and adapter handle | do_load_active |
| REQ-INFER-010 | One template-first / adapter-second rule parses every raw emission | try_template_parse, prefer_complete_calls, parse_model_response |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | resolve_offload, cpu_only_devices, apply_cpu_side_params, refuse_residency, apply_tier_profile |
| REQ-INFER-020 | Tier routing, handoff rules and secondary model roles | ensure_loaded |
| REQ-INFER-021 | Per-tier sampler configuration applies only where the caller did not decide | mark_caller_set, apply_if_default, apply_tier_sampler_overrides |
| REQ-INFER-026 | A prompt that cannot fit the tier context is refused, never decoded | handle_terminal_finish_reasons, generate_batch |
| REQ-INFER-027 | Expert-tensor offload places routed experts on the host while attention and KV stay resident (EXPERIMENTAL) | build_load_mparams, do_load_active |
| REQ-LOOP-001 | Agent state machine with observable, dual-channel transitions | run |
| REQ-LOOP-002 | Bounded loop termination with synthetic completion that carries the run's last real output | run |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | process_tool_results, execute_pending_delegation, generate_batch |
| REQ-LOOP-004 | Empty-turn allowance and tool-call correction nudge | get_tier_allowed_tools |
| REQ-LOOP-006 | Interrupt and pause semantics across nested loops | dispatch_batch_generate, handle_terminal_finish_reasons, generate_streaming, dispatch_batch_generate |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | process_tool_results, prepare_prompts |
| REQ-LOOP-008 | Family-aware streaming reasoning filter with UTF-8 alignment | generate_streaming |
| REQ-LOOP-009 | Per-session-key run concurrency, on by default, with one lock on the generation path | execute |
| REQ-MCP-001 | MCPServerBase holds the shared logic; concrete servers override only deltas | inject_anchor_if_needed |
| REQ-MCP-002 | Tool results always cross boundaries as a ServerResponse JSON envelope | serialize_response, build_directive, extract_and_process_directives |
| REQ-MCP-008 | Plugin tools are argument-validated on the same terms as built-ins | check_schema |
| REQ-MCP-013 | Tool arguments are validated against the declared JSON schema before dispatch | check_schema |
| REQ-MCP-015 | Duplicates, errors, and denials return corrective guidance, not bare failure | skip_duplicate_check |
| REQ-MCP-024 | Engine-level entropic.* tools validate their arguments and emit typed directives | execute, execute, execute, build_directive, extract_and_process_directives |
| REQ-PROD-001 | Single `entropic` command with a closed, stable subcommand surface | fetch_to |

**Total: 34 requirement(s) affected, 101 function(s) changed**
