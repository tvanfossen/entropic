## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-INFER-001 | Backend lifecycle is a three-state machine with gated generation | do_load, do_activate, do_deactivate, reload_model_cpu_only |
| REQ-INFER-002 | Teardown releases every model, context and adapter handle | do_load_active |
| REQ-INFER-004 | All generation shapes share one render, sample and parse path | decode_loop, do_generate, do_generate_text_only, do_generate, do_generate_streaming, do_complete |
| REQ-INFER-015 | MTP speculative decode fails loud and never silently falls back | mtp_run_draft, mtp_decode_and_process, mtp_process_chunk |
| REQ-INFER-016 | Speculative decoding is gated on compatibility and must not change the output | do_generate_speculative, spec_prefill_minus_last, spec_build_batch, spec_decode_both, spec_run_draft, spec_emit_token, spec_ckpt_save_dft, spec_ckpt_save_tgt, spec_ckpt_restore_dft, spec_rollback_partial, spec_trim_rejected_drafts, spec_commit_accepted, spec_prepare_draft, spec_accept_round, spec_check_preconditions, spec_init_sampler_and_decoder, spec_init_run, spec_run_loop, spec_run_from_tokens, generate_speculative_with_draft |
| REQ-INFER-018 | Same-prefix batch generation is gated, per-request-constrained and seq-safe | batch_error_result, prepare_batch_seqs, prefill_shared_and_fanout, prefill_batch_suffixes, sample_batch_active, run_batch_gen_loop, build_batch_results, release_temp_seqs, run_batched_decode, do_generate_batch |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | apply_cpu_side_params, model_file_loads, reset_model_file_loads |
| REQ-INFER-024 | Backends declare capabilities and expose state and log-probability introspection | do_evaluate_logprobs, allocate_temp_seq_id, release_temp_seq_id, extract_token_logprob, do_backend_name, do_info, do_clear_state, do_save_state, do_restore_state |
| REQ-INFER-025 | Multimodal input is bounded, tier-gated and degrades gracefully | any_image_in, strip_image_parts |
| REQ-INFER-027 | Expert-tensor offload places routed experts on the host while attention and KV stay resident (EXPERIMENTAL) | build_load_mparams, do_load_active |

**Total: 10 requirement(s) affected, 60 function(s) changed**
