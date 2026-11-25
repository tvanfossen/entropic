## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-DELEG-001 | Delegation admission guards reject before a child loop runs | is_delegation_repeat_blocked, delegation_pair_block_reason, record_delegation_outcome, push_delegation_repeat_blocked, push_delegation_pair_blocked, push_delegation_isolation_unsafe, reject_delegation_if_guarded, reject_repeated_delegation |
| REQ-DELEG-002 | Delegation lifecycle from preconditions to result fold-back | execute_pending_delegation |
| REQ-DELEG-005 | Opt-in delegation sandbox isolation, wired end to end | push_delegation_isolation_unsafe |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | seed_system_prompt_for_tier, set_tier_info, has_tier, get_tier_allowed_tools, set_handoff_rules, tri_resolve_tier, tri_get_tier_param |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | remove_tier_info |
| REQ-IDEN-003 | Handoff rules and auto-chain continuation | set_handoff_rules |
| REQ-INFER-026 | A prompt that cannot fit the tier context is refused, never decoded | handle_terminal_finish_reasons, generate_batch |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | process_tool_results, execute_pending_delegation, generate_batch |
| REQ-LOOP-004 | Empty-turn allowance and tool-call correction nudge | get_tier_allowed_tools |
| REQ-LOOP-006 | Interrupt and pause semantics across nested loops | dispatch_batch_generate, handle_terminal_finish_reasons, generate_streaming, dispatch_batch_generate |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | defang_meta_action_envelope, process_tool_results |
| REQ-LOOP-008 | Family-aware streaming reasoning filter with UTF-8 alignment | generate_streaming |
| REQ-MCP-027 | Named workspaces bind a session to its own tool root and servers | session_system_prompt |

**Total: 13 requirement(s) affected, 33 function(s) changed**
