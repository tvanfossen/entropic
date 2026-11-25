## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-ABI-002 | C++ exceptions never cross any .so boundary | entropic_create_identity, entropic_update_identity |
| REQ-API-005 | Uniform precondition guard on every exported entry point | entropic_create_identity, entropic_update_identity, entropic_destroy_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-HOOK-001 | Thread-safe hook dispatch with priority, chaining and isolation | fire_pre, fire_pre |
| REQ-IDEN-001 | Tier resolution contract and per-tier loop overrides | seed_system_prompt_for_tier, set_tier_info, has_tier, get_tier_allowed_tools, tier_system_prompt, tri_resolve_tier, tri_tier_exists, tri_get_tier_param |
| REQ-IDEN-002 | Identity lifecycle separates immutable static from dynamic identities | entropic_create_identity, entropic_update_identity, entropic_destroy_identity, remove_tier_info, identity_config_from_json, child_info_for_identity, register_dynamic_identity, entropic_create_identity, entropic_update_identity, entropic_destroy_identity |
| REQ-LOOP-003 | Fixed per-iteration pipeline with pre-generate cancellation | process_tool_results |
| REQ-LOOP-004 | Empty-turn allowance and tool-call correction nudge | get_tier_allowed_tools |
| REQ-LOOP-007 | Engine-authored transcript shaping keeps the system prompt bit-stable | process_tool_results |

**Total: 8 requirement(s) affected, 31 function(s) changed**
