## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-API-007 | Per-handle error state and a stable, append-only error enum | entropic_set_error_callback |
| REQ-BRIDGE-001 | External bridge exposes the engine over a peer-authenticated unix socket | TurnTicket, ~TurnTicket, read_line |
| REQ-CFG-006 | Fail-loud validation — reject bad or inert configuration at load time | validate_server_timeout, throw_yaml_error |
| REQ-INFER-017 | Prompt-prefix KV reuse never serves a stale or desynchronised cache | parse_prompt_cache_config |
| REQ-LOOP-009 | Per-session-key run concurrency, on by default, with one lock on the generation path | key, claimed |
| REQ-MCP-021 | Filesystem tools are root-confined, read-before-write gated, and size-bounded | parse_filesystem_config |
| REQ-MCP-025 | External servers are discovered safely, directive-stripped, and health-monitored | parse_tool_descriptions, parse_external_mcp_config, parse_external_server_entry, parse_external_servers, parse_mcpjson_enablement |
| REQ-STOR-001 | Owned SQLite connection with forward-only schema migration | SqliteDatabase, ~SqliteDatabase, raw_handle |
| REQ-STOR-008 | Append-only JSONL audit log with rotation and untruncated payloads | utc_timestamp |

**Total: 9 requirement(s) affected, 19 function(s) changed**
