## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-ABI-002 | C++ exceptions never cross any .so boundary | entropic_create_identity, entropic_update_identity |
| REQ-API-005 | Uniform precondition guard on every exported entry point | entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-COMPACT-002 | Fill-gated tool-result pruning and persistent context anchors | run |
| REQ-DELEG-001 | Delegation admission guards reject before a child loop runs | is_delegation_repeat_blocked, delegation_pair_block_reason, record_delegation_outcome, push_delegation_cycle_rejected, push_delegation_repeat_blocked, push_delegation_pair_blocked, push_delegation_isolation_unsafe, reject_delegation_if_guarded, reject_repeated_delegation |
| REQ-DELEG-002 | Delegation lifecycle from preconditions to result fold-back | persist_run_conversation, push_delegation_result, execute_pending_delegation |
| REQ-DELEG-005 | Opt-in delegation sandbox isolation, wired end to end | push_delegation_isolation_unsafe |
| REQ-HOOK-002 | Engine fires hooks at every lifecycle boundary, including a vetoable completion | set_hooks, fire_vram_pressure |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | build_params_json, run, set_tier_info, tier_system_prompt, tri_resolve_tier, build_params_json |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | remove_tier_info, validate_phases, register_dynamic_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-IDEN-004 | An identity's active phase sets the sampler fields it declares | resolve_phase, declared_phases, refuse_phase_change, set_phase_resolver, dir_phase, refuse_phase_change, resolve_phase, declared_phases, append_phase_params |
| REQ-INFER-010 | One template-first / adapter-second rule parses every raw emission | iface_parse_tool_calls |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | refuse_residency, apply_tier_profile |
| REQ-INFER-021 | Per-tier sampler configuration applies only where the caller did not decide | mark_caller_set, apply_if_default, apply_tier_sampler_overrides |
| REQ-INFER-026 | A prompt that cannot fit the tier context is refused, never decoded | handle_terminal_finish_reasons, generate_batch |
| REQ-LOOP-001 | Agent state machine with observable, dual-channel transitions | run, set_state_observer |
| REQ-LOOP-002 | Bounded loop termination with synthetic completion that carries the run's last real output | run |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | parse_tool_calls, execute_pending_delegation, generate_batch |
| REQ-LOOP-006 | Interrupt and pause semantics across nested loops | dispatch_batch_generate, handle_terminal_finish_reasons, generate_streaming, dispatch_batch_generate |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | defang_meta_action_envelope, prepare_prompts |
| REQ-LOOP-008 | Family-aware streaming reasoning filter with UTF-8 alignment | generate_streaming |

**Total: 20 requirement(s) affected, 63 function(s) changed**
