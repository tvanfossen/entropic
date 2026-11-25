## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-COMPACT-001 | Threshold compaction preserving task-bearing messages, snapshot first | save_snapshot |
| REQ-COMPACT-002 | Fill-gated tool-result pruning and persistent context anchors | run |
| REQ-DELEG-001 | Delegation admission guards reject before a child loop runs | is_delegation_cycle, is_delegation_repeat_blocked, delegation_pair_block_reason, push_delegation_repeat_blocked, push_delegation_isolation_unsafe, reject_delegation_if_guarded, reject_repeated_delegation |
| REQ-DELEG-002 | Delegation lifecycle from preconditions to result fold-back | save_child_conversation, run_child, build_child_result, persist_run_conversation, push_delegation_result, execute_pending_delegation |
| REQ-DELEG-003 | Relay-single-delegate promotion with coverage-gap suppression | build_child_result, set_relay_single_delegate |
| REQ-DELEG-005 | Opt-in delegation sandbox isolation, wired end to end | push_delegation_isolation_unsafe |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | run, set_tier_info, has_tier, set_handoff_rules, tri_resolve_tier |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | remove_tier_info |
| REQ-IDEN-003 | Handoff rules and auto-chain continuation | set_handoff_rules |
| REQ-INFER-026 | A prompt that cannot fit the tier context is refused, never decoded | handle_terminal_finish_reasons |
| REQ-LOOP-001 | Agent state machine with observable, dual-channel transitions | run |
| REQ-LOOP-002 | Bounded loop termination with synthetic completion that carries the run's last real output | run |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | parse_tool_calls, process_tool_results, execute_pending_delegation |
| REQ-LOOP-004 | Empty-turn allowance and tool-call correction nudge | evaluate_no_tool_decision |
| REQ-LOOP-006 | Interrupt and pause semantics across nested loops | handle_terminal_finish_reasons |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | defang_meta_action_envelope, process_tool_results |
| REQ-MCP-027 | Named workspaces bind a session to its own tool root and servers | session_system_prompt |

**Total: 17 requirement(s) affected, 36 function(s) changed**
