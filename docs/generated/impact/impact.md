## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-DELEG-006 | Explicit delegation context, required-context tiers, resume by target | pipeline_rejection |
| REQ-LOOP-009 | Per-session-key run concurrency, on by default, with one lock on the generation path | execute |
| REQ-MCP-004 | Plugin C ABI is pure C, version-locked, and exported under hidden visibility | cast, alloc_string, entropic_mcp_server_name, entropic_mcp_server_list_tools, entropic_mcp_server_execute, entropic_mcp_server_configure, entropic_mcp_server_set_working_dir, entropic_mcp_server_destroy |
| REQ-MCP-010 | Per-identity MCP key authorization is opt-in but default-deny once enabled | register_identity, grant, revoke, grant_from, list_keys, serialize_all, deserialize_all, unregister_identity, grant, revoke, list, size, clear, serialize, deserialize |
| REQ-MCP-015 | Duplicates, errors, and denials return corrective guidance, not bare failure | skip_duplicate_check |
| REQ-MCP-021 | Filesystem tools are root-confined, read-before-write gated, and size-bounded | canonical_entry, outside_root_mode_name, access_verb, log_outside_root_served, join_paths, warn_deny_entries_inside_root, walk_budget_spent, hash_content, display_path, emit_glob_star, glob_match, split_brace_alternatives, multiply_alternatives, expand_braces, count_occurrences, count_lines, looks_binary, entry_to_json, read_window, execute, grep_target, grep_preflight, config |
| REQ-MCP-023 | Bash and git servers gate on operator approval, not command pattern matching; bash enforces a timeout on the whole process group | split_files, option_refusal |
| REQ-MCP-024 | Engine-level entropic.* tools validate their arguments and emit typed directives | anchor_key, format_todo_list, todo_index_error, apply_todo_action, execute, carry_context, pipeline_rejection, pipeline_rejection, phase_change_definition, PhaseChangeTool, execute, execute, call_history_provider, call_docs_provider, build_snapshot, collect_object_keys, collect_array_names, list_available_keys, filter_json_by_key, inspect_filterable, dispatch_simple_target, dispatch_inspect |
| REQ-MCP-025 | External servers are discovered safely, directive-stripped, and health-monitored | SSETransport, ~SSETransport, parse_url, warn_if_cleartext, open, close, parse_request_id, post_request, await_response, is_connected, process_sse_line, handle_sse_data, handle_endpoint_event, StdioTransport, StdioTransport, ~StdioTransport, create_all_pipes, open, open_child_process, close, drain_orphaned_responses, is_connected, request_cancelled, build_argv, build_envp, spawn_child, create_pipe, poll_until_ready, read_line, terminate_child, close_fd |
| REQ-MCP-026 | A JSON-RPC response is paired with the request that asked for it | drain_orphaned_responses |

**Total: 10 requirement(s) affected, 105 function(s) changed**
