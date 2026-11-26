// SPDX-License-Identifier: Apache-2.0
/**
 * @file mtp_envelope.h
 * @brief Pure envelope check for the MTP speculative path (gh#108).
 *
 * MTP (multi-token-prediction) decode is correct in the greedy (temperature=0),
 * unconstrained (no grammar), non-streaming envelope. Outside it, the engine
 * must FAIL LOUDLY so the consumer corrects the config — never silently fall
 * back to plain decode (which masks that MTP never ran). This predicate is a
 * pure function so the decision is CPU-unit-testable independent of any
 * GPU/model; the backend wiring that consults it is verified by model tests.
 *
 * gh#108 (v2.9.2): TOOLS are NOT a guard. MTP is lossless at temp=0, gemma4
 * tool-calling is parsed post-hoc (not sampler-grammar-constrained), so MTP +
 * staged tools produces the same tool call as plain decode. The earlier "tools"
 * guard was over-broad; the real gap was stop-handling, now fixed (MTP honors
 * effective_stop). This makes MTP reachable through the agent loop.
 *
 * gh#108 (v2.9.3): the flash_attn guard is dropped. It existed because the
 * gemma4-assistant head (GQA-2 + head_dim-512) hit an unsupported MMA
 * specialization in ggml_cuda_flash_attn_ext and GGML_ABORTed. Upstream
 * llama.cpp #25148 ("CUDA: fix Gemma E4B MTP FlashAttention", merged
 * 2026-06-30) restores that specialization; the extern/llama.cpp pin was
 * bumped past it, so MTP + flash_attn is now safe (and unblocks quantized KV,
 * which requires flash).
 *
 * gh#108 (v2.9.4): the temperature>0 guard is dropped. It assumed the accept
 * step needed rejection sampling to be lossless at temperature>0 — but
 * common_speculative_impl_draft_mtp::draft() (extern/llama.cpp/common/
 * speculative.cpp) always proposes cur_p->data[0].id, the argmax of the
 * (top-k=10-filtered) draft distribution, and never the stochastically
 * selected candidate — this holds regardless of backend_sampling, since
 * draft() never reads cur_p->selected. The draft proposal is therefore a
 * deterministic point mass at every temperature. For a point-mass proposal
 * q(m)=1, the general Leviathan/Chen rejection-sampling accept rule
 * (accept-prob min(1, p_target(t)/p_draft(t)), resample residual on reject)
 * collapses algebraically to exactly what entropic's accept step already
 * does: draw one real sample s ~ p_target (common_sampler_sample_and_accept_n,
 * extern/llama.cpp/common/sampling.cpp, draws through the target's full real
 * filter chain), accept iff s == draft[i], else emit s as the correction.
 * This is lossless at any temperature, not just temperature=0 — provided the
 * draft proposal stays a point mass. If a future extern/llama.cpp pin bump
 * changes draft() to honor cur_p->selected instead of data[0], this proof no
 * longer holds and the guard must be reinstated; the statistical distribution
 * test in test_gh108_mtp_guards.cpp is the regression tripwire for that.
 *
 * gh#108 (v2.10.0): the grammar guard is dropped. It existed because
 * to_common_sampling did not propagate params.grammar to the MTP sampler chain,
 * so GBNF constraints were silently ignored under speculative.mtp. Fixed by
 * propagating cps.grammar in to_common_sampling (llama_cpp_backend.cpp). The
 * loader static check rejecting mtp+grammar at parse time is also removed.
 *
 * gh#108 (v2.10.0): the streaming guard is dropped. It existed because
 * strip_thinking_channels is a post-buffer operation — live tokens fired
 * through on_token would expose raw thinking channel markers. Fixed by wrapping
 * on_token with StreamThinkFilter in generate_streaming (orchestrator.cpp) so
 * incremental stripping is correct; apply_adapter_parse handles the buffered
 * result.content on return. MTP streaming is now fully supported.
 *
 * WHAT "LOSSLESS" DOES NOT MEAN (v2.12.2). Everything above is a claim about
 * the DISTRIBUTION: the accept step emits a token drawn through the target's
 * own full filter chain, so MTP output is distributed exactly as plain decode
 * output is. It is NOT a claim that a given MTP run reproduces a given plain
 * run token-for-token, and reading it that way produces a false bug report.
 *
 * A consumer measured 18 turns against 17 for the same workload at
 * temperature 0, took it for a losslessness violation, and came within one
 * step of filing it. Two reasons it is not:
 *
 *   1. Speculation verifies a BATCH of n_draft+1 positions where plain decode
 *      takes one at a time. Batched GPU matmuls reduce in a different order,
 *      so the two paths are not bitwise identical even when algebraically
 *      equivalent, and one near-tie argmax resolving the other way diverges
 *      every token after it.
 *
 *   2. More decisively, plain decode on this hardware is not reproducible
 *      against ITSELF — two identical cold prefills diverge run-to-run (see
 *      tests/model/gh87_verify_helpers.h, and the reason model tests here
 *      never assert exact output equality). So a divergence between an MTP
 *      arm and a plain arm is not evidence about MTP at all; it is the
 *      baseline.
 *
 * A genuine bitwise losslessness test would need deterministic kernels, which
 * is not something a consumer — or this suite — can arrange. The empirical
 * distribution test in test_gh108_mtp_guards.cpp is the statistical stand-in,
 * and it is what would actually catch a pin bump breaking the point-mass
 * assumption above.
 *
 * @version 2.12.2
 */

#pragma once

#include <string>

namespace entropic {

/**
 * @brief Reason MTP cannot run for a request, or "" when the envelope is safe.
 *
 * temperature is no longer a guard (gh#108, v2.9.4): the draft proposal is a
 * deterministic point mass (see the file-level doc comment), so the existing
 * exact-match accept step is lossless at any temperature, not just 0.
 *
 * streaming is no longer a guard (gh#108, v2.10.0): generate_streaming now
 * wraps on_token with StreamThinkFilter for incremental thinking-channel
 * stripping, resolving the post-buffer-only limitation that motivated the
 * original v2.9.1 guard.
 *
 * @param temperature Effective sampling temperature (unused; see v2.9.4 note).
 * @param has_grammar True when a GBNF grammar constraint is active (unused;
 *        see v2.10.0 grammar note — propagated via to_common_sampling).
 * @param streaming True when a per-token callback is bound (unused; see
 *        v2.10.0 streaming note above).
 * @return Actionable message when MTP is unsupported for the request, else
 *         "". Every former condition has been removed as its underlying gap
 *         was actually fixed, so the envelope is now fully open and this
 *         always returns "" — narrowing it again means reinstating a guard,
 *         never a silent fallback.
 * @req REQ-INFER-015
 * @version 2.10.0 [reviewed]
 */
inline std::string mtp_unsupported_reason(float temperature, bool has_grammar,
                                          bool streaming) {
    (void)temperature;
    (void)has_grammar;  // gh#108 v2.10.0: grammar propagated via to_common_sampling
    (void)streaming;    // gh#108 v2.10.0: StreamThinkFilter handles live strip
    return {};
}

/**
 * @brief True when the model's layer count is consistent with an MTP head GGUF.
 *
 * A Gemma-4 MTP assistant head has 1–2 transformer layers. A classical
 * draft model (Llama/Mistral small-variant) has at least 4. Used by
 * try_speculative_route_streaming (gh#107) to fail loud when such a GGUF
 * is supplied without setting speculative.mtp: true.
 *
 * @param n_layer Layer count from llama_model_n_layer.
 * @return True for 1–2 layers; false otherwise. A true result means the
 *         classical separate-draft path must refuse the config rather than
 *         crash in fattn.cu.
 * @req REQ-INFER-015
 * @version 2.10.0
 */
inline bool looks_like_mtp_head(int n_layer) {
    return n_layer >= 1 && n_layer <= 2;
}

/**
 * @brief Actionable error message for gh#107: MTP head on classical path.
 *
 * Called by try_speculative_route_streaming when looks_like_mtp_head is true
 * and speculative.mtp is false. The message names the layer count and the
 * corrective config knob.
 *
 * @param n_layer Layer count from llama_model_n_layer.
 * @return Actionable INCOMPATIBLE_CONFIG message naming both the layer count
 *         and the corrective `speculative.mtp: true` knob.
 * @req REQ-INFER-015
 * @version 2.10.0
 */
inline std::string mtp_head_classical_path_error(int n_layer) {
    return "Draft model has " + std::to_string(n_layer)
           + " layer(s) — this looks like an MTP head GGUF. "
             "Set speculative.mtp: true in your config to route through "
             "the target-owned shared-KV MTP path instead of crashing.";
}

/**
 * @brief Why an MTP head cannot drive a trunk, or "" when it can (gh#221).
 *
 * The head consumes the trunk's hidden states and drafts tokens from the
 * trunk's vocabulary, so its output width must equal the trunk's embedding
 * width and the vocabularies must match. A mismatched pair (the E4B trunk
 * with the E2B head: 2560 against 1536) reached
 * GGML_ASSERT(ggml_can_mul_mat) and killed the process, every session of a
 * served engine with it.
 *
 * @param trunk_n_embd The trunk's llama_model_n_embd.
 * @param head_n_embd_out The head's llama_model_n_embd_out.
 * @param trunk_vocab The trunk's vocabulary size.
 * @param head_vocab The head's vocabulary size.
 * @param trunk_path Trunk GGUF, for the message.
 * @param head_path Head GGUF, for the message.
 * @return "" when compatible; otherwise a message naming both files.
 * @req REQ-INFER-015
 * @version 2.14.8
 */
inline std::string mtp_head_mismatch(int trunk_n_embd, int head_n_embd_out,
                                     int trunk_vocab, int head_vocab,
                                     const std::string& trunk_path,
                                     const std::string& head_path) {
    std::string why;
    if (trunk_n_embd != head_n_embd_out) {
        why = "embedding width " + std::to_string(trunk_n_embd)
            + " (trunk) vs " + std::to_string(head_n_embd_out) + " (head)";
    } else if (trunk_vocab != head_vocab) {
        why = "vocabulary " + std::to_string(trunk_vocab) + " (trunk) vs "
            + std::to_string(head_vocab) + " (head)";
    }
    return why.empty() ? why
        : "MTP head '" + head_path + "' does not match trunk '" + trunk_path
          + "': " + why + "; use the head built for this trunk";
}

}  // namespace entropic
