## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-HOOK-002 | Engine fires hooks at every lifecycle boundary, including a vetoable completion | set_hooks, fire_vram_pressure |
| REQ-INFER-007 | Named grammars are registered, validated, and resolved by a fixed precedence | load_bundled_grammars, load_grammars_from, refuse_unresolved_batch_grammars |
| REQ-INFER-016 | Speculative decoding is gated on compatibility and must not change the output | run_generate_dispatch, try_speculative_route, resolve_target_model |
| REQ-INFER-018 | Same-prefix batch generation is gated, per-request-constrained and seq-safe | generate_batch, stage_batch_arms |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | create_tier_backends, refuse_residency, apply_tier_profile, budget_resolves_at_init, tier_footprint_bytes, set_residency_observer, make_residency_entry, residency_snapshot_json |
| REQ-INFER-020 | Tier routing, handoff rules and secondary model roles | generate, generate, last_used_tier, available_models |
| REQ-INFER-021 | Per-tier sampler configuration applies only where the caller did not decide | apply_if_default, apply_tier_sampler_overrides |
| REQ-INFER-023 | LoRA adapters hot-swap under a single-HOT-per-context constraint | deactivate_if_active |

**Total: 8 requirement(s) affected, 25 function(s) changed**
