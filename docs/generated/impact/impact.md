## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-HOOK-002 | Engine fires hooks at every lifecycle boundary, including a vetoable completion | set_hooks, fire_vram_pressure |
| REQ-INFER-001 | Backend lifecycle is a three-state machine with gated generation | do_load, do_activate, do_deactivate |
| REQ-INFER-002 | Teardown releases every model, context and adapter handle | do_load_active |
| REQ-INFER-004 | All generation shapes share one render, sample and parse path | do_generate_text_only, do_complete |
| REQ-INFER-005 | Every decode path honours cooperative cancellation within one token | generate_after_prefill, do_generate_text_only, do_generate_streaming_text_only, generate_mtp |
| REQ-INFER-006 | Sampler chain construction has a fixed order and default-preserving gating | to_common_sampling |
| REQ-INFER-007 | Named grammars are registered, validated, and resolved by a fixed precedence | load_grammars_from, refuse_unresolved_batch_grammars |
| REQ-INFER-008 | Every declared grammar source reaches the sampler and exactly one wins | to_common_sampling |
| REQ-INFER-015 | MTP speculative decode fails loud and never silently falls back | setup_mtp_draft, mtp_head_mparams, mtp_decode_and_process, mtp_prefill_and_seed, mtp_run_loop, generate_mtp, resolve_mtp_effective |
| REQ-INFER-016 | Speculative decoding is gated on compatibility and must not change the output | spec_build_batch, spec_decode_both, spec_emit_token, spec_ckpt_save_dft, spec_rollback_partial, spec_trim_rejected_drafts, spec_commit_accepted, spec_accept_round, spec_check_preconditions, spec_init_sampler_and_decoder, spec_run_from_tokens, generate_speculative_with_draft, try_speculative_route |
| REQ-INFER-018 | Same-prefix batch generation is gated, per-request-constrained and seq-safe | prepare_batch_seqs, prefill_shared_and_fanout, prefill_batch_suffixes, sample_batch_active, run_batch_gen_loop, build_batch_results, run_batched_decode, generate_batch, stage_batch_arms |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | apply_cpu_side_params, create_tier_backends, refuse_residency, apply_tier_profile, ensure_vram_budget, estimate_footprint_bytes, tier_footprint_bytes, make_residency_entry |
| REQ-INFER-020 | Tier routing, handoff rules and secondary model roles | generate, generate, last_routing_result, loaded_models |
| REQ-INFER-021 | Per-tier sampler configuration applies only where the caller did not decide | apply_if_default, apply_tier_sampler_overrides |
| REQ-INFER-024 | Backends declare capabilities and expose state and log-probability introspection | do_evaluate_logprobs, allocate_temp_seq_id |
| REQ-INFER-025 | Multimodal input is bounded, tier-gated and degrades gracefully | select_vision_tier |
| REQ-INFER-027 | Expert-tensor offload places routed experts on the host while attention and KV stay resident (EXPERIMENTAL) | build_load_mparams, do_load_active |
| REQ-LOOP-010 | Session conversations are readable, writable, and losslessly round-trippable | forget_session_kv |
| REQ-TYPE-004 | Sentinel count members bound enum validity and force exhaustive wiring | do_supports |

**Total: 19 requirement(s) affected, 66 function(s) changed**
