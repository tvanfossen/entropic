## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-LOOP-009 | Per-session-key run concurrency, on by default, with one lock on the generation path | execute |
| REQ-MCP-001 | MCPServerBase holds the shared logic; concrete servers override only deltas | inject_anchor_if_needed |
| REQ-MCP-002 | Tool results always cross boundaries as a ServerResponse JSON envelope | serialize_response, build_directive, extract_and_process_directives |
| REQ-MCP-008 | Plugin tools are argument-validated on the same terms as built-ins | check_schema |
| REQ-MCP-013 | Tool arguments are validated against the declared JSON schema before dispatch | check_schema |
| REQ-MCP-015 | Duplicates, errors, and denials return corrective guidance, not bare failure | skip_duplicate_check |
| REQ-MCP-024 | Engine-level entropic.* tools validate their arguments and emit typed directives | execute, execute, execute, build_directive, extract_and_process_directives |

**Total: 7 requirement(s) affected, 13 function(s) changed**
