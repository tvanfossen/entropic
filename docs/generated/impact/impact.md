## Change Impact Report

| REQ | Name | Functions Changed |
|-----|------|-------------------|
| REQ-INFER-007 | Named grammars are registered, validated, and resolved by a fixed precedence | read_file_contents, deregister, get, has, entry, list, size, clear |
| REQ-INFER-017 | Prompt-prefix KV reuse never serves a stale or desynchronised cache | fnv1a_64, make_key, store, lookup, clear, bytes_used, entry_count, stats, evict_until |
| REQ-INFER-019 | Model pool dedup and VRAM residency policy govern which tier is resident | load_bundled, register_profile, deregister, get, has, list, size |
| REQ-INFER-021 | Per-tier sampler configuration applies only where the caller did not decide | record, tok_per_sec, predict_ms, recommend_tokens, sample_count, reset |

**Total: 4 requirement(s) affected, 30 function(s) changed**
