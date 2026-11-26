## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-INFER-002 | Teardown releases every model, context and adapter handle | do_load_active |
| REQ-INFER-015 | MTP speculative decode fails loud and never silently falls back | mtp_prefill_and_seed, mtp_run_loop |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | apply_cpu_side_params |
| REQ-INFER-027 | Expert-tensor offload places routed experts on the host while attention and KV stay resident (EXPERIMENTAL) | build_load_mparams, do_load_active |

**Total: 4 requirement(s) affected, 6 function(s) changed**
