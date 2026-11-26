## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-ABI-002 | C++ exceptions never cross any .so boundary | entropic_create_identity, entropic_update_identity |
| REQ-API-005 | Uniform precondition guard on every exported entry point | entropic_deserialize_mcp_keys, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-API-013 | Identity frontmatter threaded into config before the orchestrator snapshot | cache_tier_allowed_tools |
| REQ-COMPACT-002 | Fill-gated tool-result pruning and persistent context anchors | run |
| REQ-DELEG-001 | Delegation admission guards reject before a child loop runs | delegation_pair_block_reason, record_delegation_outcome, push_delegation_pair_blocked, reject_delegation_if_guarded, reject_repeated_delegation |
| REQ-DELEG-002 | Delegation lifecycle from preconditions to result fold-back | persist_run_conversation, execute_pending_delegation |
| REQ-DELEG-006 | Explicit delegation context, required-context tiers, resume by target | extract_context_refs |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | run, seed_system_prompt_for_tier, set_tier_info, has_tier, get_tier_allowed_tools, tier_system_prompt, set_handoff_rules, tri_resolve_tier |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | remove_tier_info, identity_config_from_json, child_info_for_identity, register_dynamic_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-IDEN-003 | Handoff rules and auto-chain continuation | set_handoff_rules |
| REQ-IDEN-004 | An identity's active phase sets the sampler fields it declares | resolve_phase, declared_phases, dir_phase, refuse_phase_change, resolve_phase, declared_phases |
| REQ-INFER-026 | A prompt that cannot fit the tier context is refused, never decoded | handle_terminal_finish_reasons |
| REQ-LOOP-001 | Agent state machine with observable, dual-channel transitions | run |
| REQ-LOOP-002 | Bounded loop termination with synthetic completion that carries the run's last real output | run |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | process_tool_results, execute_pending_delegation |
| REQ-LOOP-004 | Empty-turn allowance and tool-call correction nudge | get_tier_allowed_tools |
| REQ-LOOP-006 | Interrupt and pause semantics across nested loops | handle_terminal_finish_reasons |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | process_tool_results |
| REQ-MCP-002 | Tool results always cross boundaries as a ServerResponse JSON envelope | build_directive, extract_directive_array |
| REQ-MCP-010 | Per-identity MCP key authorization is opt-in but default-deny once enabled | entropic_deserialize_mcp_keys |
| REQ-MCP-012 | Tool calls pass an ordered precondition pipeline with typed rejection kinds | check_authorization_gates, check_dup_or_approval, check_call_preconditions, check_authorization_gates |
| REQ-MCP-015 | Duplicates, errors, and denials return corrective guidance, not bare failure | check_dup_or_approval |
| REQ-MCP-024 | Engine-level entropic.* tools validate their arguments and emit typed directives | dir_stop, dir_clear_todos, dir_inject, dir_notify, build_complete_directive, build_directive |
| REQ-MCP-028 | An identity's bash_commands restricts bash.execute at dispatch | resolve_bash_commands, set_bash_commands_resolver, check_bash_commands, resolve_bash_commands, bash_entry_matches, bash_command_refusal, check_bash_commands, check_authorization_gates |

**Total: 24 requirement(s) affected, 68 function(s) changed**
