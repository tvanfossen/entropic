## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-INFER-002 | Teardown releases every model, context and adapter handle | do_load_active, do_unload |
| REQ-INFER-005 | Every decode path honours cooperative cancellation within one token | generate_mtp |
| REQ-INFER-006 | Sampler chain construction has a fixed order and default-preserving gating | to_common_sampling |
| REQ-INFER-008 | Every declared grammar source reaches the sampler and exactly one wins | lazy_trigger_lists, to_common_triggers, tool_trigger_count, staged_tool_grammar, apply_grammar_source, to_common_sampling, tool_trigger_count, staged_tool_grammar, add_lazy_tool_call_grammar, add_tool_call_grammar |
| REQ-INFER-009 | Tool staging drives a native render whose parse context is captured | render_with_tools |
| REQ-INFER-015 | MTP speculative decode fails loud and never silently falls back | setup_mtp_draft, mtp_head_mparams, generate_mtp |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | apply_cpu_side_params |
| REQ-INFER-027 | Expert-tensor offload places routed experts on the host while attention and KV stay resident (EXPERIMENTAL) | build_load_mparams, do_load_active |

**Total: 8 requirement(s) affected, 21 function(s) changed**
