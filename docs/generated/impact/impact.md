## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-ABI-002 | C++ exceptions never cross any .so boundary | entropic_create_identity, entropic_update_identity |
| REQ-API-005 | Uniform precondition guard on every exported entry point | entropic_deserialize_mcp_keys, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-HOOK-002 | Engine fires hooks at every lifecycle boundary, including a vetoable completion | set_hooks, set_hooks, fire_vram_pressure |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | register_dynamic_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | refuse_residency |
| REQ-INFER-020 | Tier routing, handoff rules and secondary model roles | ensure_loaded |
| REQ-MCP-010 | Per-identity MCP key authorization is opt-in but default-deny once enabled | entropic_deserialize_mcp_keys |

**Total: 7 requirement(s) affected, 16 function(s) changed**
