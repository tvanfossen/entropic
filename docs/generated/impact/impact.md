## Change Impact Report

| REQ | Name | Functions Changed | Reviewers | Tests |
|-----|------|-------------------|-----------|-------|
| REQ-INFER-009 | Tool staging drives a native render whose parse context is captured | gemma4_dropped_tool_spans (via keep_dropped_tool_text → parse_response) | @tvanfossen | gh#87 gate: common_chat render→generate→parse extracts a gemma4 tool call, gh#87 cutover: params.tools drives common_chat through the orchestrator, v2.15.0: defang_specials breaks typed special tokens only |
| REQ-INFER-012 | Adapter registry resolves a family parser with a safe generic fallback | recover_action_envelope_calls | @tvanfossen | Tagged tool call parsing, Response completeness detection, Malformed JSON recovery, recover_action_envelope_calls maps {action} envelope + name shape, v2.14.7: a fenced {tool, parameters} JSON block is recovered as one call, v2.15.1: recovery does not read calls out of a native call's argument, apply_action_envelope_recovery substitutes only when empty + found, coerce_string_typed_args restores string typing per schema, parameter with no closing tag is skipped without aborting scan |

**Total: 2 requirement(s) affected, 2 function(s) changed**

### Changes that reach no requirement

- `gemma4_tool_span_ranges` (src/inference/gemma4_dropped_tool_text.h): no @req caller within 3 calls
- `without_gemma4_tool_spans` (src/inference/gemma4_dropped_tool_text.h): no @req caller within 3 calls
