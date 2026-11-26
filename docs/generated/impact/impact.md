## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-HOOK-002 | Engine fires hooks at every lifecycle boundary, including a vetoable completion | set_hooks, fire_vram_pressure |
| REQ-INFER-002 | Teardown releases every model, context and adapter handle | do_load_active |
| REQ-INFER-015 | MTP speculative decode fails loud and never silently falls back | setup_mtp_draft, mtp_head_mparams, disable_repack_for_mtp_tiers, target_weights_on_cpu |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | apply_cpu_side_params, refuse_residency, apply_tier_profile |
| REQ-INFER-027 | Expert-tensor offload places routed experts on the host while attention and KV stay resident (EXPERIMENTAL) | build_load_mparams, do_load_active |

**Total: 5 requirement(s) affected, 12 function(s) changed**
