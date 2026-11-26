## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-COMPACT-001 | Threshold compaction preserving task-bearing messages, snapshot first | json_escape_char, json_escape, serialize_messages, serialize_config, json_skip_ws, json_unescape_char, json_read_string, json_skip_composite, json_skip_value, json_read_content_part_field, json_parse_content_part, append_text_part, json_skip_to_element, json_read_one_content_part, json_extract_text_from_array, json_read_field, json_parse_message, json_parse_array, parse_messages, CompactorRegistry, wrap_c_compactor |
| REQ-COMPACT-002 | Fill-gated tool-result pruning and persistent context anchors | run |
| REQ-DELEG-001 | Delegation admission guards reject before a child loop runs | delegation_pair_block_reason, record_delegation_outcome, push_delegation_pair_blocked, reject_delegation_if_guarded, reject_repeated_delegation |
| REQ-DELEG-002 | Delegation lifecycle from preconditions to result fold-back | persist_run_conversation, execute_pending_delegation |
| REQ-DELEG-005 | Opt-in delegation sandbox isolation, wired end to end | shell_quote, run_capture, sandbox_root, make_session_id, pid_is_alive, parse_session_pid, is_git_repo, SandboxManager, ~SandboxManager, path_in_session_base, safe_remove, prune_stale_sessions, ensure_base_snapshot, snapshot_git_project, snapshot_plain_copy, snapshot_tree, create_sandbox, capture_diff, trim_path_prefix, diff_files, finalize_sandbox, discard_sandbox, write_pending_patch, project_dir, session_base, ScopedSandbox, ~ScopedSandbox |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | run, seed_system_prompt_for_tier, set_tier_info, has_tier, get_tier_allowed_tools, tier_system_prompt, tri_resolve_tier, tri_tier_exists, tri_get_tier_param |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | remove_tier_info |
| REQ-IDEN-004 | An identity's active phase sets the sampler fields it declares | dir_phase, refuse_phase_change, resolve_phase, declared_phases |
| REQ-INFER-026 | A prompt that cannot fit the tier context is refused, never decoded | handle_terminal_finish_reasons |
| REQ-LOOP-001 | Agent state machine with observable, dual-channel transitions | run |
| REQ-LOOP-002 | Bounded loop termination with synthetic completion that carries the run's last real output | run |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | process_tool_results, execute_pending_delegation |
| REQ-LOOP-004 | Empty-turn allowance and tool-call correction nudge | get_tier_allowed_tools |
| REQ-LOOP-006 | Interrupt and pause semantics across nested loops | handle_terminal_finish_reasons |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | process_tool_results |
| REQ-MCP-024 | Engine-level entropic.* tools validate their arguments and emit typed directives | register_handler, process, fire_directive_hook, dir_stop, dir_clear_todos, dir_inject, dir_notify |

**Total: 16 requirement(s) affected, 85 function(s) changed**
