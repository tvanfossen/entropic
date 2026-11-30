// SPDX-License-Identifier: Apache-2.0
/**
 * @file llama_cpp_backend.cpp
 * @brief LlamaCppBackend implementation — direct llama.cpp C API.
 *
 * Pinned against llama.cpp submodule b8420. Uses:
 * - llama_model_load_from_file() for model loading
 * - llama_init_from_model() for context creation
 * - llama_decode() + llama_batch for token processing
 * - llama_sampler_chain for sampling
 * - llama_chat_apply_template() for chat formatting
 *
 * @version 1.8.3
 */

#include "llama_cpp_backend.h"
#include "grammar_triggers.h"
#include "thinking_guard.h"

#include <algorithm>
#include <limits>
#include <entropic/mcp/utf8_sanitize.h>
#include "cpu_only_offload.h"  // gh#235: gpu_layers 0 is CPU-only
#include "mtp_repack.h"       // gh#235: MTP tiers load unrepacked
#include "cpu_threads.h"  // gh#228: physical-core thread defaults
#include "generation_summary.h"  // gh#151: one summary line, both paths
#include "grammar_source.h"
#include "gemma4_required_grammar.h"  // v2.14.6: f072b10371 root mirror
#include "gemma4_dropped_tool_text.h"  // v2.14.6: unread call spans stay visible
#include "llama_cpp_sampler.h"
#include "llama_cpp_tokenizer.h"
#include "session_pool_util.h"
#include "batch_kv_util.h"   // gh#158: batch sequence plan
#include "context_fit.h"     // v2.13.0: prompt-vs-context admission gate
#include "expert_offload_buft.h"  // gh#153 #42(iii): expert-tensor offload
#include "warm_keep_util.h"  // gh#96: common_prefix_len / warm_keep_cut
#include "tool_call_markers.h"  // gh#103: family-aware tool-call close marker
#include "batch_util.h"  // gh#98: batch_shared_prefix_len / batch_is_viable
#include "mtp_envelope.h"  // gh#108: mtp_unsupported_reason (fail-loud envelope)

#include <entropic/inference/adapters/adapter_base.h>  // gh#90 coerce_string_typed_args
#include <entropic/types/logging.h>

#include <common.h>
#include <chat.h>
#include <sampling.h>
#include <speculative.h>
#include <mtmd.h>
#include <mtmd-helper.h>
#include <llama-ext.h>  // gh#242: llama_get_memory_breakdown

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdlib>  // std::atoi — GGUF expert_count arrives as a string
#include <cstring>
#include <optional>
#include <stdexcept>

namespace entropic {

/// @brief The captured PEG arena (v2.15.0; see the header's declaration).
struct PegArenaHolder {
    common_peg_arena arena;  ///< Parser from the render's common_chat_params
};

/**
 * @brief Fill one cell of a multi-seq llama_batch (defined below).
 *
 * Forward-declared because gh#144 (v2.12.0) made the per-token decode path
 * build explicit batches, and that path sits above the definition.
 *
 * @param b Batch to fill.
 * @param k Cell index.
 * @param tok Token id.
 * @param pos Position within the sequence.
 * @param seq Sequence id.
 * @param want_logits Whether this cell should emit logits.
 * @utility
 * @version 2.12.0
 */
static void fill_batch_cell(llama_batch& b, int k, llama_token tok,
                            llama_pos pos, llama_seq_id seq,
                            bool want_logits);

namespace {

auto logger = entropic::log::get("inference.llama_cpp");

/**
 * @brief Check if generated text ends with any stop sequence.
 * @param text Generated text so far.
 * @param stop_sequences Stop sequence list.
 * @return true if any stop sequence found at end of text.
 * @utility
 * @version 1.8.2
 */
bool ends_with(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size()
        && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/**
 * @brief Check if generated text ends with any stop sequence.
 * @param text Generated text so far.
 * @param stop_sequences List of stop sequences to check.
 * @return true if any stop sequence found at end of text.
 * @utility
 * @version 1.8.2
 */
bool check_stop_sequences(
    const std::string& text,
    const std::vector<std::string>& stop_sequences)
{
    for (const auto& stop : stop_sequences) {
        if (!stop.empty() && ends_with(text, stop)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Log sampler chain configuration at INFO.
 * @param params Generation parameters.
 * @utility
 * @version 1.10.4
 */
void log_sampler_config(const GenerationParams& params) {
    logger->info("Sampler: temp={:.2f}, top_k={}, top_p={:.2f}, "
                 "repeat_penalty={:.2f}, thinking={}",
                 params.temperature, params.top_k, params.top_p,
                 params.repeat_penalty, params.enable_thinking);
}

/**
 * @brief Populate timing fields and log post-generation summary.
 * @param result Generation result (mutated: timing fields populated).
 * @param start_time Generation start time.
 * @utility
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
void finalize_result(GenerationResult& result,
    std::chrono::steady_clock::time_point start_time)
{
    auto end = entropic::log::now();
    result.generation_time_ms = entropic::log::elapsed_ms(
        start_time, end);
    if (result.token_count > 0 && result.generation_time_ms > 0.0) {
        result.throughput_tok_s =
            static_cast<double>(result.token_count)
            / result.generation_time_ms * 1000.0;
    }
    // gh#151: through the shared formatter, so this line and the
    // speculative path's cannot drift apart — the drift IS the defect.
    logger->info("{}", entropic::format_generation_summary(
        {result.token_count, result.finish_reason,
         result.generation_time_ms, result.throughput_tok_s, 0, 0,
         result.ttft_ms}));  // gh#261
    logger->info("Content:\n{}", result.content);
}

/**
 * @brief Report a decode that ran to max_tokens as finish_reason "length".
 *
 * v2.14.6: the loops checked `finish_reason.empty()`, but GenerationResult
 * defaults finish_reason to "stop", so the check never fired and a decode
 * cut off at the cap reported "stop" (a forced E4B retry logged 4096 tokens,
 * finish=stop). Every loop breaks with n_generated < max_tokens, so reaching
 * the cap means the loop condition ended it and the reason is still the
 * default. An explicit "error"/"cancelled" is never overwritten.
 *
 * @param result Result accumulated by the loop (mutated).
 * @param n_generated Tokens generated.
 * @param max_tokens Token cap for this generation.
 * @utility
 * @version 2.14.6
 */
void mark_length_finish(GenerationResult& result, int n_generated,
                        int max_tokens) {
    const bool untouched = result.finish_reason.empty()
        || result.finish_reason == "stop";
    if (n_generated >= max_tokens && untouched) {
        result.finish_reason = "length";
    }
}

/**
 * @brief Apply the terminal length-finish + content/token-count fields and
 *        finalize timing on a completed text-generation result.
 *
 * Shared tail of every text decode loop (run_sampling_loop, both
 * do_generate_text_only variants, do_generate_streaming_text_only). Extracted
 * (DRY, v2.8.3) so each loop body stays within the knots ABC budget and the
 * "ran to the token cap => finish_reason=length" convention lives in one place.
 *
 * @param result      Result accumulated by the loop. finish_reason is set by
 *                    the loop on EOS/stop/error/cancel; reaching the cap
 *                    with it still the default means "length" (v2.14.6,
 *                    see mark_length_finish).
 * @param generated   Accumulated decoded text.
 * @param n_generated Tokens generated.
 * @param params      Generation params (max_tokens for the length check).
 * @param t0          Loop start time, passed through to finalize_result.
 * @param prefill_tokens Prompt tokens this turn actually decoded (gh#194).
 * @utility
 * @version 2.14.6
 */
void finalize_generation(GenerationResult& result,
    const std::string& generated, int n_generated,
    const GenerationParams& params,
    std::chrono::steady_clock::time_point t0,
    int prefill_tokens)
{
    // gh#194 (v2.13.2): publish the prefill, which was computed and dropped.
    //
    // `last_prefill_tokens_` is set by run_prefill_cached — the path every
    // decode takes — and was only ever LOGGED. The published field was
    // assigned in exactly one place, spec_finalize, from a counter local to
    // the speculative loop that counts only the chunks that loop decodes
    // itself; the shared prefill has normally already done the prompt, so it
    // read 0 even there.
    //
    // It goes HERE rather than in a dispatcher because there are four decode
    // workers (plain, cancellable, streaming, streaming-cancellable) and they
    // all end at this call. Patching dispatchers missed the streaming path
    // twice while writing this fix — the overload pair is exactly the seam a
    // per-path fix falls through.
    result.prefill_tokens = prefill_tokens;
    mark_length_finish(result, n_generated, params.max_tokens);  // v2.14.6
    // gh#136 (4th type_error.316 recurrence): sanitize at INGRESS, where model
    // bytes first become a std::string, rather than at each of the ~18 .dump()
    // sites downstream. gh#112/113 were closed as "permanent closure of the
    // 316 family", then gh#114, gh#118, gh#132 and gh#136 each patched one more
    // egress. The exits keep multiplying; the entries do not. Guarding here
    // makes every downstream dump safe by construction, and a NEW .dump()
    // anywhere cannot reintroduce the bug.
    //
    // Once at finalization, never per-token: a multi-byte codepoint can split
    // across token boundaries and per-token sanitize would corrupt valid
    // output (see the same reasoning at response_generator.cpp:360, which has
    // guarded the streaming accumulator this way since v2.1.1).
    //
    // Safe for raw_content consumers: raw_content is a COPY of content
    // (orchestrator.cpp:514), and sanitize only replaces bytes that are
    // ALREADY invalid UTF-8 — which cannot form part of any valid JSON token,
    // so the gh#88 envelope recovery and fenced-JSON fallbacks are unaffected.
    result.content = entropic::mcp::sanitize_utf8(generated);
    result.token_count = n_generated;
    finalize_result(result, t0);
}

/**
 * @brief Build a fully-finalized GenerationResult for sampler-init failure.
 *
 * Extracted in v2.3.10 to keep do_generate_text_only and
 * do_generate_streaming_text_only within the knots SLOC + ABC budgets
 * after the sampler-seam refactor added the null-sampler check.
 * @param t0 Generation start time, passed through to finalize_result.
 * @return GenerationResult with error_code=GENERATE_FAILED, error_message
 *         set, finish_reason="error", and timing fields populated.
 * @utility
 * @version 2.3.10
 */
GenerationResult sampler_init_error(
    std::chrono::steady_clock::time_point t0)
{
    GenerationResult r;
    r.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
    r.error_message = "Sampler factory not initialized";
    r.finish_reason = "error";
    finalize_result(r, t0);
    return r;
}

/**
 * @brief Map a ModelConfig::cache_type_k/v string to a ggml_type.
 *
 * Unknown values fall back to F16 with a logged warning, matching the
 * llama_context_default_params() default.
 *
 * @utility
 * @version 2.2.9
 */
ggml_type parse_kv_cache_type(const std::string& s) {
    static const std::pair<const char*, ggml_type> kTable[] = {
        {"f16",  GGML_TYPE_F16},
        {"f32",  GGML_TYPE_F32},
        {"bf16", GGML_TYPE_BF16},
        {"q8_0", GGML_TYPE_Q8_0},
        {"q4_0", GGML_TYPE_Q4_0},
    };
    for (const auto& [name, type] : kTable) {
        if (s == name) { return type; }
    }
    logger->warn("Unknown cache_type '{}' — defaulting to f16", s);
    return GGML_TYPE_F16;
}

/**
 * @brief Map a ModelConfig::split_mode string to llama_split_mode (gh#23 item 6).
 *
 * Empty string → llama.cpp's default (`LAYER`). Unknown values fall
 * back to default with a logged warning.
 *
 * @utility
 * @version 2.3.18
 */
llama_split_mode parse_split_mode(const std::string& s) {
    if (s.empty()) { return LLAMA_SPLIT_MODE_LAYER; }
    static const std::pair<const char*, llama_split_mode> kTable[] = {
        {"none",  LLAMA_SPLIT_MODE_NONE},
        {"layer", LLAMA_SPLIT_MODE_LAYER},
        {"row",   LLAMA_SPLIT_MODE_ROW},
    };
    for (const auto& [name, mode] : kTable) {
        if (s == name) { return mode; }
    }
    logger->warn("Unknown split_mode '{}' — defaulting to layer", s);
    return LLAMA_SPLIT_MODE_LAYER;
}

/**
 * @brief Map entropic's mmap+mlock intent onto llama.cpp's `load_mode` enum.
 *
 * The b11009 pin replaced the two independent booleans
 * `llama_model_params::use_mmap` / `::use_mlock` with a single
 * `llama_load_mode` enum. Entropic always wanted mmap on (the WARM→ACTIVE
 * reload of design decision #19 depends on the file staying in page
 * cache), with mlock driven by `ModelConfig::use_mlock` — so the faithful
 * mapping is `MMAP_MLOCK` / `MMAP`, never `AUTO`.
 *
 * `AUTO` is deliberately NOT used: it additionally probes every backend
 * device for `caps.mmap_support` and silently downgrades to a full read
 * when one says no (`llama-model.cpp:1444`). That probe did not exist at
 * the b9886 pin, so `AUTO` would be a behaviour change; explicit `MMAP`
 * reproduces the old unconditional `use_mmap = true` exactly.
 *
 * @param use_mlock Whether to lock the model's pages in RAM.
 * @return `LLAMA_LOAD_MODE_MMAP_MLOCK` when locking, else
 *         `LLAMA_LOAD_MODE_MMAP`.
 * @utility
 * @version 2.13.0
 */
llama_load_mode mmap_load_mode(bool use_mlock) {
    return use_mlock ? LLAMA_LOAD_MODE_MMAP_MLOCK : LLAMA_LOAD_MODE_MMAP;
}

/// @brief Whole-file tier-model loads performed in this process (gh#148).
/// Relaxed atomic: the add costs nothing beside a multi-second file load,
/// so the counter is compiled in unconditionally rather than behind a test
/// macro that would let the instrumented and shipped paths diverge.
std::atomic<std::uint64_t> g_model_file_loads{0};

/**
 * @brief Load a tier model from file, counting the load (gh#148).
 *
 * Every whole-file load of a TIER model goes through here, so the counter
 * cannot drift from the call sites. The MTP head loads directly — it is a
 * separate GGUF with its own lifecycle (see `model_file_loads`).
 *
 * @param path GGUF path.
 * @param mparams Load parameters (n_gpu_layers decides the residency).
 * @return Loaded model, or nullptr.
 * @utility
 * @version 2.13.0
 */
llama_model* load_tier_model(const char* path,
                             const llama_model_params& mparams) {
    g_model_file_loads.fetch_add(1, std::memory_order_relaxed);
    return llama_model_load_from_file(path, mparams);
}

/**
 * @brief Build llama_model_params for GPU model load.
 *
 * Extracted (gh#23 v2.3.18) to keep `load_gpu_model` under the knots
 * ABC gate as new MVP-10 model-load knobs land (`split_mode`,
 * `main_gpu`, `offload_kqv`, `rope_freq_*`).
 *
 * @param cfg Tier config.
 * @param moe Expert-tensor overrides. Borrowed, NOT copied: llama.cpp keeps
 *            the raw pointer and dereferences its `const char*` patterns
 *            throughout tensor placement, so this object must outlive the
 *            `llama_model_load_from_file` call the params are handed to.
 *            Empty when `cpu_moe_layers == 0`, in which case `data()` is
 *            nullptr and the assignment below is a no-op against
 *            `llama_model_default_params()`.
 * @return Default params overridden with the tier's GPU layers, mmap mode, split mode, main GPU and expert-offload buffer types.
 * @req REQ-INFER-027
 * @version 2.14.7 [reviewed 2]
 */
llama_model_params build_load_mparams(
    const entropic::ModelConfig& cfg,
    const entropic::ExpertOffloadOverrides& moe) {
    llama_model_params m = llama_model_default_params();
    m.n_gpu_layers = cfg.gpu_layers;
    m.load_mode = mmap_load_mode(cfg.use_mlock);
    m.split_mode = parse_split_mode(cfg.split_mode);
    // gh#23 MVP item 7 (v2.3.19): main_gpu. Effective when split_mode
    // is "none" (pin) or "row" (small-tensor placement). 0 keeps
    // pre-v2.3.19 load bit-for-bit.
    m.main_gpu = cfg.main_gpu;
    // gh#153 #42(iii) (v2.13.0, EXPERIMENTAL): routed-expert tensors to the
    // host so attention and its KV keep the VRAM. nullptr when off.
    m.tensor_buft_overrides = moe.data();
    // v2.14.7 (gh#235): a CPU-only tier sees no GPU devices, so its context
    // builds no CUDA backend and takes no VRAM.
    static ggml_backend_dev_t kNoDevices[] = {nullptr};
    if (cpu_only_devices(cfg.gpu_layers, cfg.offload_kqv,
                         cfg.offload_kqv_explicit)) {
        m.devices = kNoDevices;
    }
    // gh#235: an MTP tier loads unrepacked, or its drafts are all rejected.
    m.use_extra_bufts = cfg.cpu_weight_repack;
    return m;
}

/**
 * @brief `<arch>.expert_count` from a loaded model's GGUF metadata.
 *
 * There is no `llama_model_n_expert` at this pin, and hparams are not
 * exposed, so this reads the same metadata key llama.cpp itself parses
 * (`LLM_KV_EXPERT_COUNT`, `"%s.expert_count"`) through the string KV map
 * `llama_model_meta_val_str` serves. Absent on a dense model, which is
 * exactly the signal the expert-offload refusal needs.
 *
 * @param model Loaded model.
 * @return Declared expert count, or 0 when the model declares none.
 * @req REQ-INFER-027
 * @version 2.13.0
 */
int model_expert_count(const llama_model* model) {
    char arch[64] = {0};
    if (llama_model_meta_val_str(model, "general.architecture",
                                 arch, sizeof(arch)) < 0) {
        return 0;
    }
    const std::string key = std::string(arch) + ".expert_count";
    char value[32] = {0};
    if (llama_model_meta_val_str(model, key.c_str(),
                                 value, sizeof(value)) < 0) {
        return 0;
    }
    return std::atoi(value);
}

} // anonymous namespace

// ── Lifecycle ──────────────────────────────────────────────

/**
 * @brief Load model into CPU RAM (COLD → WARM).
 *
 * Uses llama_model_load_from_file with n_gpu_layers=0 for CPU-only
 * mmap+mlock loading. Model stays in page cache for fast reactivation.
 *
 * @param config Validated model config.
 * @return true on success.
 * @req REQ-INFER-001
 * @version 2.13.0 [reviewed]
 */
bool LlamaCppBackend::do_load(const ModelConfig& config) {
    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = 0;
    mparams.load_mode = mmap_load_mode(config.use_mlock);

    model_ = load_tier_model(config.path.c_str(), mparams);
    if (!model_) {
        last_error_ = "llama_model_load_from_file failed: " + config.path.string();
        return false;
    }

    bind_model_handles();
    logger->info("Model loaded (CPU): {} tokens in vocab, recurrent={}",
              llama_vocab_n_tokens(vocab_), is_recurrent_);
    return true;
}

/**
 * @brief The vocab's CONTROL and USER_DEFINED token texts by first byte (gh#263).
 * @param vocab Vocab.
 * @return First byte -> texts, longest first.
 * @utility
 * @version 2.15.0
 */
static std::unordered_map<char, std::vector<std::string>> collect_special_texts(
    const llama_vocab* vocab) {
    std::unordered_map<char, std::vector<std::string>> out;
    const int n = vocab != nullptr ? llama_vocab_n_tokens(vocab) : 0;
    const int wanted = LLAMA_TOKEN_ATTR_CONTROL | LLAMA_TOKEN_ATTR_USER_DEFINED;
    for (int t = 0; n > t; ++t) {
        const char* txt = llama_vocab_get_text(vocab, t);
        if ((llama_vocab_get_attr(vocab, t) & wanted) == 0 || txt == nullptr
            || txt[0] == '\0' || txt[1] == '\0') { continue; }
        out[txt[0]].emplace_back(txt);
    }
    for (auto& [c, v] : out) {
        std::sort(v.begin(), v.end(), [](const std::string& a, const std::string& b) {
            return a.size() > b.size();
        });
    }
    return out;
}

/**
 * @brief Bind vocab, tokenizer and arch flags to the loaded `model_`.
 *
 * Every successful tier-model load ends here (gh#148), so no path can
 * refresh the vocab and leave `is_recurrent_` / `is_hybrid_` stale —
 * which `load_gpu_model` and `reload_model_cpu_only` both did until
 * v2.13.0, relying on `do_load` having set them first.
 *
 * Lifetime: tokenizer_ borrows vocab_; do_unload resets tokenizer_ BEFORE
 * freeing the model so the borrow never dangles.
 *
 * @utility
 *
 * v2.15.0 (gh#263): also collects the vocab's special-token texts, and
 * the SWA window warm-keep reuse is gated on.
 * @version 2.15.0
 */
void LlamaCppBackend::bind_model_handles() {
    vocab_ = llama_model_get_vocab(model_);
    is_recurrent_ = llama_model_is_recurrent(model_);
    is_hybrid_ = llama_model_is_hybrid(model_);  // gh#97: attn + recurrent/SSM
    tokenizer_ = std::make_unique<LlamaCppTokenizer>(vocab_);
    special_texts_ = collect_special_texts(vocab_);  // gh#263
    // v2.15.0: the window reuse is checked against, as llama.cpp's server
    // computes it (swa_full is always false here, see make_ctx_params).
    n_swa_reuse_ = (is_recurrent_ || is_hybrid_) ? 0 : llama_model_n_swa(model_);
}

/**
 * @brief Activate model on GPU (WARM → ACTIVE).
 *
 * Reloads model with n_gpu_layers from config, then creates
 * inference context with KV cache.
 *
 * @return true on success.
 * @utility
 * @version 2.1.8
 */
namespace {
/**
 * @brief Thread counts and CPU-only offload flags for a context.
 *
 * gh#228 (v2.14.7): physical cores by default (hyperthreads measured
 * slower), and n_threads_batch set at all; it stayed at llama.cpp's 4.
 * gh#235 (v2.14.7): gpu_layers 0 is CPU-only. llama.cpp kept the KV cache
 * (offload_kqv) and large host-tensor ops (op_offload) on the GPU, so a
 * "CPU" handle took VRAM another handle had planned for.
 *
 * @param c Context params (mutated).
 * @param cfg Tier config.
 * @req REQ-INFER-019
 * @version 2.14.7
 */
void apply_cpu_side_params(llama_context_params& c,
                           const entropic::ModelConfig& cfg) {
    static const int kPhysical = host_physical_cores();
    const auto [gen, batch] = resolve_cpu_threads(cfg.n_threads,
                                                  cfg.n_threads_batch,
                                                  kPhysical);
    c.n_threads = static_cast<int32_t>(gen);
    c.n_threads_batch = static_cast<int32_t>(batch);
    const auto [kqv, op] = resolve_offload(cfg.gpu_layers, cfg.offload_kqv,
                                           cfg.offload_kqv_explicit);
    c.offload_kqv = kqv;
    if (!op) { c.op_offload = false; }  // else keep llama.cpp's default
}

/**
 * @brief Build llama_context_params from a ModelConfig.
 *
 * Extracted from `do_activate` in v2.2.9 to keep SLOC under the knots
 * gate after v2.2.7 wired cache_type_k/v + the v2.2.8 diagnostic
 * expansion. gh#61: maps ModelConfig::cache_type_k/cache_type_v
 * (documented since v1.8.0, dead-code until v2.2.7) into the actual
 * llama.cpp KV-cache quantization slots. gh#98 (v2.8.0): kv_unified when
 * n_parallel>1 so the same-prefix batch fan-out's seq_cp is supported.
 *
 * @utility
 * v2.14.7 second change (gh#235): gpu_layers 0 keeps KV and ops on the CPU.
 * @version 2.14.7 [reviewed 2]
 */
llama_context_params build_cparams(const entropic::ModelConfig& cfg) {
    llama_context_params c = llama_context_default_params();
    // gh#144 (v2.12.0): with max_sessions > 1 the geometry is DERIVED, not
    // set knob-by-knob — see session_pool_util.h for why non-unified and why
    // n_ctx multiplies (context_length is PER SESSION). max_sessions == 1
    // reproduces the previous values exactly, so an existing deployment is
    // bit-identical.
    const auto pool = derive_pool_geometry(cfg);
    c.n_ctx = static_cast<uint32_t>(pool.n_ctx);
    c.n_batch = static_cast<uint32_t>(cfg.n_batch);
    // gh#23 MVP item 5 (v2.3.17): n_ubatch. 0 keeps llama.cpp's default
    // (== n_batch in practice), preserving pre-v2.3.17 chunking.
    if (cfg.n_ubatch > 0) {
        c.n_ubatch = static_cast<uint32_t>(cfg.n_ubatch);
    }
    apply_cpu_side_params(c, cfg);  // gh#228 threads, gh#235 offload
    c.flash_attn_type = cfg.flash_attn
        ? LLAMA_FLASH_ATTN_TYPE_ENABLED
        : LLAMA_FLASH_ATTN_TYPE_DISABLED;
    c.type_k = parse_kv_cache_type(cfg.cache_type_k);
    c.type_v = parse_kv_cache_type(cfg.cache_type_v);
    // gh#23 MVP item 8 (v2.3.20): offload_kqv. true (default) matches
    // llama.cpp's default — bit-identical for callers not opting out.
    // gh#23 MVP items 9 + 10 (v2.3.21 + v2.3.22): RoPE frequency
    // overrides. Both 0.0 = use model's trained value — bit-identical.
    c.rope_freq_base = cfg.rope_freq_base;
    c.rope_freq_scale = cfg.rope_freq_scale;
    // gh#23 MVP item 11 (v2.3.23): n_parallel maps to cparams.n_seq_max.
    // 1 (default) matches llama.cpp's default — bit-identical.
    c.n_seq_max = static_cast<uint32_t>(pool.n_seq_max);
    // gh#98 (v2.8.0): a unified KV buffer is REQUIRED for llama_memory_seq_cp
    // (the same-prefix batch fan-out) — seq_cp asserts on per-sequence buffers.
    // llama.cpp also recommends kv_unified exactly when sequences share a large
    // prefix (our case). Only enabled when batching is configured (n_parallel>1)
    // so single-sequence handles keep llama.cpp's default.
    c.kv_unified = pool.kv_unified;
    // gh#108 (v2.9.2): llama_context_default_params() returns swa_full=true (a
    // full-context SWA cache), but the CLI default is false. For Gemma-4 (mostly
    // sliding-window: window=512, 5:1 SWA:global) the un-windowed cache wastes
    // ~5 GB at 128k. Set false — the memory-efficient windowed mode. Validated
    // against warm-keep / prompt-cache reuse over a >window prefix (the SWA layers
    // keep only the last `window` tokens, so KV reuse must not assume full-context
    // SWA residency — covered by the long-context warm-keep model test).
    c.swa_full = false;
    return c;
}
} // anonymous namespace

/**
 * @brief Activate model on GPU (WARM → ACTIVE).
 *
 * Reloads model with n_gpu_layers from config, then creates inference
 * context with KV cache. v2.2.7 (gh#61) wired cache_type_k/v.
 * v2.2.8 (gh#58 follow-up) added the diagnostic-rich error message.
 * v2.2.9 extracted the cparams builder to satisfy the SLOC gate.
 *
 * @return true on success.
 * @req REQ-INFER-001
 * @version 2.14.7
 */
bool LlamaCppBackend::do_activate() {
    if (!load_gpu_model()) { return false; }
    return release_if_failed(finish_activation());  // gh#244
}

/**
 * @brief Free a half-finished activation's buffers (gh#244).
 *
 * v2.14.7: when the weights loaded but the context could not be built
 * (the v2.14.6 gate: 9.5 GB resident, then a 535 MB compute buffer
 * refused), the model stayed allocated. Its device buffer was freed during
 * static teardown, after the CUDA driver had shut down, and the host
 * aborted on exit. A failed activation now frees everything it allocated
 * before reporting, so nothing GPU-side is left for a destructor. The
 * state machine still lets a later activate reload from the path.
 *
 * @param ok Whether the activation succeeded.
 * @return ok, unchanged.
 * @utility
 * @version 2.14.7
 */
bool LlamaCppBackend::release_if_failed(bool ok) {
    if (!ok) {
        logger->error("Activation failed after the model loaded ({}); "
                      "freeing its buffers now", last_error_);
        do_unload();
    }
    return ok;
}

/**
 * @brief Context + sampler + mmproj — the tail both activation paths share.
 *
 * Split out of `do_activate` in v2.13.0 (gh#148) so the one-read cold path
 * and the WARM promotion cannot drift apart.
 *
 * @return true on success.
 * @utility
 *
 * v2.15.0: fails when the configured mmproj does not initialise (gh#240).
 * @version 2.15.0
 */
bool LlamaCppBackend::finish_activation() {
    if (!create_inference_context()) { return false; }
    // v2.3.10: wire the Sampler seam once ctx_ / vocab_ are live.
    // Lifetime: factory borrows ctx_ + vocab_; do_deactivate /
    // do_unload reset sampler_factory_ BEFORE freeing those handles
    // so the borrow never dangles.
    sampler_factory_ = std::make_unique<LlamaCppSamplerFactory>(
        ctx_, vocab_);
    return init_mmproj_if_configured();  // gh#240: a bad mmproj fails here
}

/**
 * @brief COLD → ACTIVE in ONE whole-file read (gh#148).
 *
 * The base class default is `do_load` + `do_activate`: the first reads the
 * whole GGUF with `n_gpu_layers = 0`, the second frees that model and reads
 * the whole GGUF again with the configured split. Nothing consumed the CPU
 * placement in between — it was a full read of a file that can be 13 GB,
 * for nothing. This reads it once, with the placement the config asked for.
 *
 * WARM → ACTIVE still reloads (design decision #19): llama.cpp binds
 * offloading to the model load, so a model already in host RAM cannot
 * re-place its layers without being read again. That is what `keep_warm`
 * pays for, and it is untouched.
 *
 * v2.13.0 (gh#153 #42(iii)): also carries the EXPERIMENTAL expert-tensor
 * overrides, whose owning holder must outlive the load call below.
 *
 * @param config Validated model config.
 * @return true on success; sets last_error_ on failure.
 * @req REQ-INFER-002
 * @req REQ-INFER-027
 * @version 2.14.7
 */
bool LlamaCppBackend::do_load_active(const ModelConfig& config) {
    // Outlives the load below — llama.cpp borrows the pattern strings.
    const ExpertOffloadOverrides moe(config.cpu_moe_layers,
                                     ggml_backend_cpu_buffer_type());
    llama_model_params mparams = build_load_mparams(config, moe);

    model_ = load_tier_model(config.path.c_str(), mparams);
    if (model_ == nullptr) {
        // llama.cpp returns null with no error string — the reason (OOM,
        // CUDA init failure, GGUF parse error) is only in ggml's log stream.
        last_error_ = "Failed to load model into target residency "
                      "(path=" + config.path.string()
                    + ", gpu_layers=" + std::to_string(config.gpu_layers)
                    + ") — check llama_ggml.log in the engine's log_dir "
                      "for the underlying llama.cpp/CUDA error";
        return false;
    }

    bind_model_handles();
    bool ok = expert_offload_admits(config);
    if (ok) {
        logger->info("Model loaded into target residency: gpu_layers={}, "
                     "{} tokens in vocab, recurrent={}",
                     config.gpu_layers, llama_vocab_n_tokens(vocab_),
                     is_recurrent_);
        ok = finish_activation();
    }
    return release_if_failed(ok);  // gh#244
}

/**
 * @brief Refuse a loaded model that cannot honour `cpu_moe_layers`
 *        (gh#153 #42(iii), v2.13.0, EXPERIMENTAL).
 *
 * The two refusals that need GGUF metadata — a dense model, and a count
 * beyond the block count — and therefore cannot be made by
 * `expert_offload_conflict_reason` at configure time, because entropic reads
 * no GGUF metadata before loading. Failing here costs one wasted load and is
 * still the right trade: the alternative is a configuration that quietly
 * placed nothing and an operator who measures the technique instead of their
 * mistake.
 *
 * Frees the model on refusal, leaving the backend in the same clean,
 * recoverable state a failed load leaves it in.
 *
 * @param config Tier config carrying `cpu_moe_layers`.
 * @return true to proceed; false with `last_error_` set.
 * @utility
 * @req REQ-INFER-027
 * @version 2.13.0
 */
bool LlamaCppBackend::expert_offload_admits(const ModelConfig& config) {
    const int n_layer = llama_model_n_layer(model_);
    const std::string why = expert_offload_load_refusal(
        config.cpu_moe_layers, n_layer, model_expert_count(model_));
    if (why.empty()) {
        if (config.cpu_moe_layers > 0) {
            // The engagement signal. A knob that silently places nothing
            // measures as "the technique does not help", so say what was
            // asked for and point at the numbers that prove it landed:
            // llama.cpp's own `load_tensors:` buffer-size lines shift from
            // the device buffer to CPU_Mapped, and at DEBUG it names every
            // tensor it overrode.
            logger->info("[expert-offload] EXPERIMENTAL: experts of the "
                         "first {} of {} layers -> host; attention, KV, "
                         "router, dense/shared FFN and norms follow "
                         "gpu_layers={}. Confirm placement in "
                         "llama_ggml.log ('load_tensors:' buffer sizes).",
                         config.cpu_moe_layers, n_layer, config.gpu_layers);
        }
        return true;
    }

    last_error_ = "cpu_moe_layers refused: " + why;
    logger->error("{}", last_error_);
    tokenizer_.reset();
    llama_model_free(model_);
    model_ = nullptr;
    vocab_ = nullptr;
    return false;
}

/**
 * @brief Load the GGUF model onto the GPU (do_activate step 1).
 * @return true on success; sets last_error_ on failure.
 *
 * gh#87 (v2.7.0): frees the WARM CPU model BEFORE reloading with GPU
 * layers. The prior order (load new_model, *then* free the old model_)
 * held two full llama_model objects resident during a single activate —
 * a transient double-load. Changing n_gpu_layers requires a reload (you
 * cannot re-offload an already-loaded model), but there is no reason to
 * keep the discarded CPU copy alive across it: a failed GPU reload
 * leaves the backend unusable regardless, and the COLD path can recover
 * it. Freeing first removes the simultaneity (and the duplicate model
 * metadata/buffers) without changing the load contract.
 *
 * v2.13.0 (gh#153 #42(iii)): also carries the EXPERIMENTAL expert-tensor
 * overrides, whose owning holder must outlive the load call below.
 *
 * @utility
 * @req REQ-INFER-027
 * @version 2.13.0 [reviewed]
 */
bool LlamaCppBackend::load_gpu_model() {
    // Outlives the load below — llama.cpp borrows the pattern strings.
    const ExpertOffloadOverrides moe(config().cpu_moe_layers,
                                     ggml_backend_cpu_buffer_type());
    llama_model_params mparams = build_load_mparams(config(), moe);

    if (!config().tensor_split.empty()) {
        // TODO: parse tensor_split string into float array for multi-GPU
        logger->warn("tensor_split not yet implemented, ignoring");
    }

    // tokenizer_ borrows the old vocab_; reset it before the free so the
    // borrow never dangles. Then free the WARM model and null the
    // handles so a failed reload below leaves the backend in a clean,
    // recoverable state rather than a dangling one.
    tokenizer_.reset();
    if (model_ != nullptr) {
        llama_model_free(model_);
        model_ = nullptr;
        vocab_ = nullptr;
    }

    model_ = load_tier_model(config().path.c_str(), mparams);
    if (model_ == nullptr) {
        // llama.cpp returns null with no error string — the actual
        // reason (OOM, CUDA init failure, GGUF parse error, etc.) only
        // surfaces in ggml's log stream. Point the operator at it so
        // multi-handle GPU failures (gh#58 v2.2.7 follow-up) are
        // diagnosable without source-diving llama.cpp.
        last_error_ = "Failed to reload model with GPU layers "
                      "(path=" + config().path.string()
                    + ", gpu_layers=" + std::to_string(config().gpu_layers)
                    + ") — check llama_ggml.log in the engine's log_dir "
                      "for the underlying llama.cpp/CUDA error";
        return false;
    }

    bind_model_handles();
    return expert_offload_admits(config());
}

/**
 * @brief Create the llama context + prompt cache (do_activate step 2).
 * @return true on success; sets last_error_ on failure.
 * @utility
 * @version 2.3.7
 */
bool LlamaCppBackend::create_inference_context() {
    llama_context_params cparams = build_cparams(config());

    ctx_ = llama_init_from_model(model_, cparams);
    if (!ctx_) {
        last_error_ = "llama_init_from_model failed";
        return false;
    }

    logger->info("Context created: n_ctx={}, n_batch={}, "
                 "flash_attn={}, type_k={}, type_v={}",
                 config().context_length, config().n_batch,
                 config().flash_attn,
                 config().cache_type_k, config().cache_type_v);

    // Initialize prompt cache if not already created
    if (!prompt_cache_) {
        prompt_cache_ = std::make_unique<PromptCache>(
            prompt_cache_config_.max_bytes);
        logger->info("Prompt cache initialized: max_bytes={}",
                     prompt_cache_config_.max_bytes);
    }
    return true;
}

/**
 * @brief Initialize libmtmd context if mmproj is configured (v2.1.8).
 *
 * Extracted from do_activate to keep that function under the knots
 * SLOC threshold. mtmd holds a reference to the live `model_`, so
 * init runs after the GPU reload and before any generation. Failure
 * is non-fatal — the engine falls back to text-only with a logged
 * diagnostic.
 *
 * @utility
 *
 * v2.15.0: a projector that fails to initialise fails activation (gh#240).
 * @return false (with last_error_ set) when a configured mmproj fails.
 * @version 2.15.0
 */
bool LlamaCppBackend::init_mmproj_if_configured() {
    if (config().mmproj_path.empty()) {
        has_vision_ = false;
        return true;
    }
    auto ctx_params = mtmd_context_params_default();
    ctx_params.use_gpu = (config().gpu_layers != 0);
    ctx_params.flash_attn_type = config().flash_attn
        ? LLAMA_FLASH_ATTN_TYPE_ENABLED
        : LLAMA_FLASH_ATTN_TYPE_DISABLED;
    ctx_params.print_timings = false;
    mtmd_ctx_ = mtmd_init_from_file(
        config().mmproj_path.c_str(), model_, ctx_params);
    if (mtmd_ctx_ == nullptr) {
        // gh#240 (v2.15.0): an explicitly configured projector that does
        // not load is a configuration error. Continuing text-only masked it,
        // and each re-activation (a delegation round trip) loaded it again;
        // on the old pin every attempt leaked its buffers until CUDA OOM
        // aborted the host.
        has_vision_ = false;
        last_error_ = "mmproj " + config().mmproj_path.string()
            + " could not be initialised for this model (most often its "
              "embedding size does not match the text model); fix or remove "
              "the tier's mmproj:";
        logger->error("{}", last_error_);
        return false;
    }
    has_vision_ = mtmd_support_vision(mtmd_ctx_);
    logger->info("mmproj loaded from {} — vision={}",
                 config().mmproj_path.string(), has_vision_);
    return true;
}

/**
 * @brief Free the MTP head context + model (gh#106 lifecycle).
 *
 * Ordered context-then-model, both null-guarded so it is idempotent and
 * safe to call from do_deactivate / do_unload / the destructor. MUST run
 * before ctx_ is freed: mtp_draft_ctx_ borrows ctx_ via ctx_other.
 *
 * @note Does NOT lock mtp_mutex_ — it is also reached from within the
 *       already-locked generate_mtp→setup_mtp_draft rebuild path, so locking
 *       here would self-deadlock. Callers that race generate_mtp
 *       (do_deactivate/do_unload) hold mtp_mutex_ around the call instead.
 * @req REQ-INFER-002
 * @utility
 * @version 2.9.1
 */
void LlamaCppBackend::teardown_mtp_draft() {
    if (mtp_draft_ctx_ != nullptr) {
        llama_free(mtp_draft_ctx_);
        mtp_draft_ctx_ = nullptr;
    }
    if (mtp_draft_model_ != nullptr) {
        llama_model_free(mtp_draft_model_);
        mtp_draft_model_ = nullptr;
    }
    mtp_head_path_.clear();
}

/**
 * @brief Draft-window size setup_mtp_draft will actually use (gh#106).
 *
 * setup_mtp_draft normalises a non-positive n_max to 16. The envelope check
 * must apply the SAME normalisation or it validates a number the engine never
 * uses.
 *
 * @param n_max Requested window, possibly non-positive.
 * @return The effective window size.
 * @req REQ-INFER-015
 * @version 2.11.0
 * @utility
 */
static int effective_n_draft(int n_max) {
    return (n_max > 0) ? n_max : 16;
}

/**
 * @brief Lazily build the MTP head context against the live ctx_ (gh#106).
 *
 * Mirrors the server's separate-head branch (server-context.cpp:944-956):
 * load the head GGUF, then a context with ctx_type=MTP, ctx_other=ctx_,
 * n_rs_seq=0 so its KV is the target's (shared-memory gemma4-assistant
 * topology). The remaining cparams inherit the target's geometry so the
 * shared KV dimensions match. Idempotent when the live head already
 * matches head_path; otherwise tears the stale head down and rebuilds.
 *
 * v2.14.7 (gh#235): refused, with a typed error, for a target loaded with
 * CPU weight repacking and some weights on the CPU. Every draft would be
 * rejected and decode would crawl. The orchestrator loads MTP tiers
 * unrepacked; this catches a caller that builds a backend directly.
 *
 * @param head_path Path to the MTP head GGUF.
 * @param n_max Draft window.
 * @return true when the head context is live; false, with last_error_, on a
 *         refusal or a failed load.
 * @req REQ-INFER-015
 * @version 2.14.8
 */
bool LlamaCppBackend::setup_mtp_draft(const std::string& head_path, int n_max) {
    mtp_n_max_ = effective_n_draft(n_max);
    if (mtp_draft_ctx_ != nullptr && mtp_head_path_ == head_path) {
        return true;  // live head already bound to this ctx_
    }
    mtp_setup_error_ = ENTROPIC_ERROR_SPECULATIVE_INCOMPATIBLE_CONFIG;
    const auto& cfg = config();
    const bool gpu_present =
        ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU) != nullptr
        && !cpu_only_devices(cfg.gpu_layers, cfg.offload_kqv,
                             cfg.offload_kqv_explicit);
    if (cfg.cpu_weight_repack
        && target_weights_on_cpu(cfg.gpu_layers, cfg.cpu_moe_layers,
                                 llama_model_n_layer(model_), gpu_present)) {
        last_error_ = "MTP needs the target loaded without CPU weight "
                      "repacking (cpu_weight_repack: false) when any of its "
                      "weights are on the CPU: repacked, every draft is "
                      "rejected (gh#235)";
        logger->error("{}", last_error_);
        return false;
    }
    mtp_setup_error_ = ENTROPIC_ERROR_LOAD_FAILED;  // build_mtp_head refines
    teardown_mtp_draft();
    return build_mtp_head(head_path);
}

/**
 * @brief Why a loaded head cannot drive the trunk, or "" (gh#221).
 * @param trunk The trunk model.
 * @param head The head model (nullptr: not loaded, nothing to compare).
 * @param trunk_path Trunk GGUF, for the message.
 * @param head_path Head GGUF, for the message.
 * @return The mismatch, naming both files; "" when compatible.
 * @req REQ-INFER-015
 * @version 2.14.8
 */
static std::string mtp_pair_mismatch(const llama_model* trunk,
                                     const llama_model* head,
                                     const std::string& trunk_path,
                                     const std::string& head_path) {
    if (trunk == nullptr || head == nullptr) { return ""; }
    return mtp_head_mismatch(
        llama_model_n_embd(trunk), llama_model_n_embd_out(head),
        llama_vocab_n_tokens(llama_model_get_vocab(trunk)),
        llama_vocab_n_tokens(llama_model_get_vocab(head)),
        trunk_path, head_path);
}

/**
 * @brief Model params for an MTP head: placed, and repacked or not, as its
 *        target is (gh#106, gh#235).
 *
 * The head shares the target's KV, so it sees the same devices. That was
 * first blamed for the two-device CPU handle's 15 minutes of silence. The
 * cause was CPU weight repacking (mtp_repack.h).
 *
 * @param cfg The target's model config.
 * @return Params for llama_model_load_from_file.
 * @req REQ-INFER-015
 * @version 2.14.7
 */
static llama_model_params mtp_head_mparams(const entropic::ModelConfig& cfg) {
    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = cfg.gpu_layers;     // head is tiny — follow target
    mparams.load_mode = LLAMA_LOAD_MODE_MMAP;  // mmap, never mlock
    static ggml_backend_dev_t kNoDevices[] = {nullptr};
    if (cpu_only_devices(cfg.gpu_layers, cfg.offload_kqv,
                         cfg.offload_kqv_explicit)) {
        mparams.devices = kNoDevices;
    }
    mparams.use_extra_bufts = cfg.cpu_weight_repack;
    return mparams;
}

/**
 * @brief Load the MTP head GGUF + create its shared-KV context (gh#106).
 * @utility
 * @version 2.14.8
 */
bool LlamaCppBackend::build_mtp_head(const std::string& head_path) {
    if (ctx_ == nullptr) {
        last_error_ = "MTP setup requires an ACTIVE target context";
        return false;
    }
    if (head_path.empty()) {
        // gh#108: fail loud before llama_model_load_from_file("") — a bare
        // mtp=true with no draft.path is a config error, not a load to attempt.
        last_error_ = "MTP requires speculative.draft.path (the head GGUF); "
                      "none configured";
        return false;
    }
    llama_model_params mparams = mtp_head_mparams(config());
    mtp_draft_model_ = llama_model_load_from_file(head_path.c_str(), mparams);
    // gh#221 (v2.14.8): check the pair before building a context, which is
    // where a mismatched head reached GGML_ASSERT and killed the process.
    const std::string mismatch = mtp_pair_mismatch(
        model_, mtp_draft_model_, config().path.string(), head_path);
    if (mtp_draft_model_ != nullptr && mismatch.empty()) {
        llama_context_params cparams = build_cparams(config());
        cparams.ctx_type = LLAMA_CONTEXT_TYPE_MTP;
        cparams.ctx_other = ctx_;   // share the target's KV memory
        cparams.n_rs_seq = 0;
        mtp_draft_ctx_ = llama_init_from_model(mtp_draft_model_, cparams);
    }
    bool ok = (mtp_draft_ctx_ != nullptr);
    if (ok) {
        mtp_head_path_ = head_path;
        logger->info("MTP head ready: {} (n_max={}, ctx_other=target, "
                     "shared-KV)", head_path, mtp_n_max_);
    } else {
        fail_mtp_setup(head_path, mismatch);
    }
    return ok;
}

/**
 * @brief Record why MTP setup failed and tear the head down (gh#221).
 * @param head_path Head GGUF.
 * @param mismatch The head/trunk mismatch, or "" for a failed load.
 * @utility
 * @version 2.14.8
 */
void LlamaCppBackend::fail_mtp_setup(const std::string& head_path,
                                     const std::string& mismatch) {
    last_error_ = mismatch.empty() ? "MTP head setup failed: " + head_path
                                   : mismatch;
    mtp_setup_error_ = mismatch.empty()
        ? ENTROPIC_ERROR_LOAD_FAILED
        : ENTROPIC_ERROR_SPECULATIVE_INCOMPATIBLE_CONFIG;
    logger->error("{}", last_error_);
    teardown_mtp_draft();
}

/**
 * @brief Deactivate: free context, reload model CPU-only.
 *
 * gh#87 (v2.7.0): frees the GPU model BEFORE reloading CPU-only, the
 * symmetric fix to load_gpu_model. Deactivate's whole purpose is to
 * release VRAM and stay WARM, so freeing the GPU model first aligns
 * with intent and avoids holding two full llama_model objects during
 * the tier-switch reload. The old "keep GPU model on CPU-reload
 * failure" fallback is dropped — it left VRAM pinned, contradicting the
 * deactivation; a failed warm-reload now nulls the handle (recoverable
 * via the next activate, which reloads from scratch).
 *
 * @req REQ-INFER-001
 * @version 2.12.0
 */
void LlamaCppBackend::do_deactivate() {
    // gh#108 (v2.9.1): serialise vs an in-flight generate_mtp — it holds
    // mtp_mutex_ across its decode, so this blocks until that decode finishes
    // before freeing the MTP head + ctx_ (no deactivate-during-generate UAF).
    std::lock_guard<std::mutex> lk(mtp_mutex_);
    // gh#106 (v2.9.0): the MTP head borrows ctx_ via ctx_other — free it
    // FIRST so the borrow never dangles past the context.
    teardown_mtp_draft();
    // v2.3.10: sampler factory borrows ctx_ + vocab_. Release it
    // BEFORE freeing the context so the borrow never dangles.
    sampler_factory_.reset();
    // v2.1.8: mtmd holds a reference to the live llama_model — free
    // it before the GPU model is unloaded below.
    if (mtmd_ctx_ != nullptr) {
        mtmd_free(mtmd_ctx_);
        mtmd_ctx_ = nullptr;
        has_vision_ = false;
    }
    if (ctx_) {
        llama_free(ctx_);
        ctx_ = nullptr;
    }
    invalidate_all_resident_kv();  // gh#96: KV is gone with the context

    // Free the GPU model FIRST (releasing VRAM — the point of
    // deactivate), then reload CPU-only for the WARM state. tokenizer_
    // borrows the old vocab_, so reset it before the free.
    tokenizer_.reset();
    if (model_ != nullptr) {
        llama_model_free(model_);
        model_ = nullptr;
        vocab_ = nullptr;
    }
    reload_model_cpu_only();
}

/**
 * @brief Reload the model CPU-only for the WARM state (do_deactivate tail).
 *
 * Extracted from do_deactivate to keep it under the knots ABC gate. On
 * success rebinds model_/vocab_/tokenizer_; on failure leaves model_ null
 * (recoverable — the next activate reloads from scratch).
 * @req REQ-INFER-001
 * @version 2.13.0 [reviewed]
 */
void LlamaCppBackend::reload_model_cpu_only() {
    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = 0;
    mparams.load_mode = mmap_load_mode(config().use_mlock);

    model_ = load_tier_model(config().path.c_str(), mparams);
    if (model_ != nullptr) {
        bind_model_handles();
    } else {
        // VRAM is released, but the warm-reload failed: leave the handle
        // null (state stays recoverable — the next activate reloads from
        // scratch). Error, not warn: a same-file CPU reload failing here
        // signals real trouble (disk/OOM).
        logger->error("Failed to reload CPU model during deactivate "
                      "(path={}); backend left unloaded until next activate",
                      config().path.string());
    }
}

/**
 * @brief Whole-file tier-model loads in this process (gh#148). See header.
 * @return Cumulative count.
 * @req REQ-INFER-019
 * @version 2.13.0
 */
std::uint64_t LlamaCppBackend::model_file_loads() {
    return g_model_file_loads.load(std::memory_order_relaxed);
}

/**
 * @brief Reset the whole-file load counter (gh#148, test surface).
 * @req REQ-INFER-019
 * @version 2.13.0
 */
void LlamaCppBackend::reset_model_file_loads() {
    g_model_file_loads.store(0, std::memory_order_relaxed);
}

/**
 * @brief Destructor — route to do_unload() so GPU buffers don't leak.
 *
 * gh#58 v2.2.7 follow-up: previously the defaulted base destructor
 * left model_/ctx_/mtmd_ctx_ as raw pointers that were never freed.
 * On a second handle's GPU model load, llama.cpp's CUDA pool then
 * failed because the prior buffers were still allocated.
 *
 * @req REQ-INFER-002
 * @version 2.2.8
 */
LlamaCppBackend::~LlamaCppBackend() {
    do_unload();
}

/**
 * @brief Wire a mock Tokenizer for unit tests + mark the backend
 *        as WARM so is_loaded()-gated public methods route to it.
 *
 * Implementation note: state_ is set directly to WARM here rather
 * than via the normal load() path because there's no underlying
 * model. The destructor's do_unload() handles cleanup — the
 * tokenizer_.reset() happens BEFORE the (nullptr) model_/vocab_
 * are touched, so no dangling-borrow risk.
 *
 * @utility
 * @version 2.3.10
 */
void LlamaCppBackend::inject_tokenizer_for_test(
    std::unique_ptr<Tokenizer> tokenizer)
{
    tokenizer_ = std::move(tokenizer);
    state_.store(ModelState::WARM, std::memory_order_release);
}

/**
 * @brief Wire a mock SamplerFactory for unit tests (v2.3.10 seam).
 *
 * Sister hook to `inject_tokenizer_for_test`. Does NOT touch
 * `state_` — the decode loop's `is_loaded()`-gated entry points
 * are already covered by the tokenizer seam, and Sampler tests
 * exercise the factory at a finer grain than full backend
 * lifecycle. Tests that need a "WARM" backend can chain both
 * inject_*_for_test calls (tokenizer flips state, sampler
 * factory then plugs in without disturbing it).
 *
 * @utility
 * @version 2.3.10
 */
void LlamaCppBackend::inject_sampler_factory_for_test(
    std::unique_ptr<SamplerFactory> factory)
{
    sampler_factory_ = std::move(factory);
}

/**
 * @brief Full unload — free all resources, clear prompt cache.
 *
 * Frees in borrow order (MTP head → sampler factory → tokenizer → mtmd →
 * ctx_ → model_) so no borrow ever outlives what it points into, and is a
 * safe no-op after a failed load. A leaked llama.cpp allocation stays
 * visible to CUDA's pool as stale-but-occupied, which is what makes a
 * second engine handle in the same process fail its GPU model load.
 *
 * @req REQ-INFER-002
 *
 * gh#241 (v2.14.8): clears the lazy-grammar triggers with the grammar.
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
void LlamaCppBackend::do_unload() {
    // gh#108 (v2.9.1): serialise vs in-flight generate_mtp (see do_deactivate).
    std::lock_guard<std::mutex> lk(mtp_mutex_);

    // gh#108 (v2.10.3): invalidate the sticky parse snapshot. parse_params_valid_
    // was set once by a tooled render (gh#105) and never cleared by anything —
    // not render_prompt (which clears only have_chat_params_), not unload. If a
    // backend instance were reused across a load of a different GGUF, the stale
    // PEG arena would survive AND parse_chat_format_ would still report the old
    // family, so common_chat_parse_reliable() would answer true and parse the
    // new model's output with the previous model's parser. Clearing here makes
    // that unreachable by construction rather than by luck of instance reuse.
    parse_params_valid_ = false;
    parse_chat_format_ = 0;
    parse_generation_prompt_.clear();
    parse_parser_.reset();
    // gh#134 (v2.10.4): same reasoning — a reused backend must not apply the
    // previous model's tool-call grammar to a new model's decode.
    tool_grammar_.clear();
    tool_grammar_lazy_ = false;
    tool_trigger_patterns_.clear();  // gh#241: same lifetime as the grammar
    tool_trigger_tokens_.clear();
    if (prompt_cache_) {
        prompt_cache_->clear();
    }
    // gh#106 (v2.9.0): MTP head borrows ctx_ — free it before the context.
    teardown_mtp_draft();
    // v2.3.10: sampler factory borrows ctx_ + vocab_ — release it
    // BEFORE the context/model are freed below so the borrow never
    // points into freed memory. (do_deactivate normally releases
    // this earlier; this reset is the WARM→COLD safety net.)
    sampler_factory_.reset();
    // v2.3.10: tokenizer borrows vocab_ — release it BEFORE the model
    // is freed so the borrow never points into freed memory.
    tokenizer_.reset();
    // v2.1.8: mtmd must be freed before the underlying llama_model.
    if (mtmd_ctx_ != nullptr) {
        mtmd_free(mtmd_ctx_);
        mtmd_ctx_ = nullptr;
        has_vision_ = false;
    }
    if (ctx_) {
        llama_free(ctx_);
        ctx_ = nullptr;
    }
    invalidate_all_resident_kv();  // gh#96: KV is gone with the context
    if (model_) {
        llama_model_free(model_);
        model_ = nullptr;
    }
    vocab_ = nullptr;
}

// ── Tokenization ───────────────────────────────────────────

/**
 * @brief Tokenize one piece of text against a vocab (gh#263).
 * @param vocab Vocab.
 * @param text Text.
 * @param add_bos Add BOS/model special tokens.
 * @param parse_special Parse special-token text into control tokens.
 * @return Tokens; empty on failure.
 * @utility
 * @version 2.15.0
 */
static std::vector<llama_token> vocab_tokenize(const llama_vocab* vocab,
                                               const std::string& text,
                                               bool add_bos, bool parse_special) {
    const auto len = static_cast<int32_t>(text.size());
    int n = -llama_tokenize(vocab, text.c_str(), len, nullptr, 0, add_bos, parse_special);
    std::vector<llama_token> out(static_cast<size_t>(n > 0 ? n : 0));
    const int got = llama_tokenize(vocab, text.c_str(), len, out.data(),
                                   static_cast<int32_t>(out.size()), add_bos, parse_special);
    out.resize(got > 0 ? static_cast<size_t>(got) : 0);
    return out;
}

/**
 * @brief Whether tokens' pieces spell back exactly the text (gh#263).
 * @param vocab Vocab.
 * @param tokens Tokens.
 * @param text Expected text.
 * @return true when the concatenated pieces equal text (BOS/EOS excluded).
 * @utility
 * @version 2.15.0
 */
static bool pieces_spell(const llama_vocab* vocab,
                         const std::vector<llama_token>& tokens,
                         const std::string& text) {
    std::string spelled;
    spelled.reserve(text.size());
    for (auto t : tokens) {
        if (t == llama_vocab_bos(vocab) && spelled.empty()) { continue; }
        spelled += common_token_to_piece(vocab, t, true);
    }
    return spelled == text;
}

/**
 * @brief Where the next special-token text starts in text, from pos (gh#263).
 * @param text Text.
 * @param pos Start offset.
 * @param specials First byte -> special texts.
 * @return Offset of the first match, or npos.
 * @utility
 * @version 2.15.0
 */
static size_t next_special(const std::string& text, size_t pos,
                           const std::unordered_map<char, std::vector<std::string>>& specials) {
    size_t hit = std::string::npos;
    for (size_t i = pos; text.size() > i && hit == std::string::npos; ++i) {
        auto it = specials.find(text[i]);
        if (it == specials.end()) { continue; }
        for (const auto& sp : it->second) {
            if (text.compare(i, sp.size(), sp) == 0) { hit = i; break; }
        }
    }
    return hit;
}

/**
 * @brief Byte length of the UTF-8 code point starting with c.
 * @param c Lead byte.
 * @return 1-4.
 * @utility
 * @version 2.15.0
 */
static size_t utf8_len(unsigned char c) {
    size_t n = 1;
    if ((c & 0xE0) == 0xC0) { n = 2; }
    else if ((c & 0xF0) == 0xE0) { n = 3; }
    else if ((c & 0xF8) == 0xF0) { n = 4; }
    return n;
}

/**
 * @brief Tokenize message text so no special token can match (gh#263).
 *
 * llama_tokenize matches USER_DEFINED tokens even with parse_special off,
 * so each occurrence of a special token's text is split after its first
 * code point: the model reads the literal characters, never the token.
 *
 * @param vocab Vocab.
 * @param text Message text.
 * @param specials First byte -> special texts.
 * @param add_bos Add BOS (first part only).
 * @return Tokens.
 * @utility
 * @version 2.15.0
 */
static std::vector<llama_token> literal_tokenize(
    const llama_vocab* vocab, const std::string& text,
    const std::unordered_map<char, std::vector<std::string>>& specials, bool add_bos) {
    std::vector<llama_token> out;
    auto add = [&](const std::string& piece) {
        auto t = vocab_tokenize(vocab, piece, add_bos && out.empty(), false);
        out.insert(out.end(), t.begin(), t.end());
    };
    size_t pos = 0;
    while (text.size() > pos) {
        const size_t hit = next_special(text, pos, specials);
        const size_t end = hit == std::string::npos ? text.size() : hit;
        if (end > pos) { add(text.substr(pos, end - pos)); }
        if (hit == std::string::npos) { break; }
        const size_t cp = utf8_len(static_cast<unsigned char>(text[hit]));
        add(text.substr(hit, cp));  // the split: the rest no longer matches whole
        pos = hit + cp;
    }
    return out;
}

/**
 * @brief Record a rendered prompt's parts (gh#263). See header.
 * @param rendered Rendered prompt.
 * @param parts Its parts.
 * @utility
 * @version 2.15.0
 */
void LlamaCppBackend::remember_prompt_parts(const std::string& rendered,
                                            PromptParts parts) const {
    size_t inputs = 0;
    for (const auto& p : parts) { inputs += p.second ? 1 : 0; }
    logger->info("gh#263: rendered prompt has {} part(s), {} from messages",
                 parts.size(), inputs);
    if (inputs == 0) { return; }
    constexpr size_t kMaxRemembered = 16;
    std::lock_guard<std::mutex> lock(prompt_parts_mutex_);
    for (auto it = prompt_parts_.begin(); it != prompt_parts_.end(); ++it) {
        if (it->first == rendered) { prompt_parts_.erase(it); break; }
    }
    prompt_parts_.emplace_back(rendered, std::move(parts));
    while (prompt_parts_.size() > kMaxRemembered) { prompt_parts_.pop_front(); }
}

/**
 * @brief Tokenize a rendered prompt part by part (gh#263). See header.
 * @param text Rendered prompt.
 * @param add_special Add BOS on the first part.
 * @return Tokens, or nullopt.
 * @utility
 * @version 2.15.0
 */
std::optional<std::vector<llama_token>> LlamaCppBackend::tokenize_by_parts(
    const std::string& text, bool add_special) const {
    PromptParts parts;
    {
        std::lock_guard<std::mutex> lock(prompt_parts_mutex_);
        for (auto it = prompt_parts_.rbegin(); it != prompt_parts_.rend(); ++it) {
            if (it->first == text) { parts = it->second; break; }
        }
    }
    std::optional<std::vector<llama_token>> result;
    if (vocab_ != nullptr && !parts.empty()) {
        std::vector<llama_token> out;
        for (size_t i = 0; i < parts.size(); ++i) {
            const bool bos = add_special && i == 0;
            auto piece = parts[i].second
                ? literal_tokenize(vocab_, parts[i].first, special_texts_, bos)
                : vocab_tokenize(vocab_, parts[i].first, bos, true);
            out.insert(out.end(), piece.begin(), piece.end());
        }
        if (pieces_spell(vocab_, out, text)) {
            result = std::move(out);
        } else {
            logger->warn("gh#263: per-part tokenization does not reproduce the "
                         "prompt ({} parts, {} bytes); tokenizing it whole, so "
                         "special tokens typed in messages parse as control tokens",
                         parts.size(), text.size());
        }
    }
    return result;
}

/**
 * @brief Tokenize text using model vocabulary.
 * @param text Input text.
 * @param add_special Add BOS/EOS special tokens.
 * @return Vector of token IDs.
 * @utility
 *
 * v2.15.0 (gh#263): a prompt this backend rendered tokenizes part by part,
 * so special tokens typed in messages stay literal text.
 * @version 2.15.0
 */
std::vector<llama_token> LlamaCppBackend::tokenize(
    const std::string& text, bool add_special) const
{
    // v2.3.10: route through the Tokenizer seam. tokenizer_ is set
    // in do_load (real impl) or via inject_tokenizer_for_test (mock).
    // Returns empty when no tokenizer is wired — matches the prior
    // failure-path return shape.
    if (!tokenizer_) { return {}; }
    // gh#263 (v2.15.0): a prompt rendered here keeps message text literal.
    if (auto by_parts = tokenize_by_parts(text, add_special)) { return *by_parts; }
    auto ids = tokenizer_->tokenize(text, add_special);
    // llama_token is int32_t; vector conversion is a copy through
    // iterators since the value type matches.
    return {ids.begin(), ids.end()};
}

/**
 * @brief Detokenize a single token to string.
 * @param token Token ID.
 * @return String representation.
 * @utility
 * @version 1.8.2
 */
std::string LlamaCppBackend::detokenize(llama_token token) const {
    // v2.3.10: route through Tokenizer seam. The special=false /
    // gh#68 history + defensive rationale now lives in
    // LlamaCppTokenizer::detokenize. Returns empty when no
    // tokenizer is wired — matches prior failure-path return.
    if (!tokenizer_) { return {}; }
    return tokenizer_->detokenize(static_cast<int32_t>(token));
}

/**
 * @brief Count tokens in text.
 * @param text Input text.
 * @return Token count.
 * @utility
 * @version 1.8.2
 */
int LlamaCppBackend::do_count_tokens(const std::string& text) const {
    auto tokens = tokenize(text, false);
    return static_cast<int>(tokens.size());
}

/**
 * @brief Tokenize text to token IDs using model vocabulary.
 * @param text Input text.
 * @return Token ID vector with BOS.
 * @utility
 * @version 1.10.2
 */
std::vector<int32_t> LlamaCppBackend::tokenize_text(
    const std::string& text) const {
    auto tokens = tokenize(text, true);
    return {tokens.begin(), tokens.end()};
}

// ── Evaluation (v1.9.10) ──────────────────────────────────

/**
 * @brief Evaluate per-token log-probabilities via sequential decode.
 *
 * Clears memory, then processes tokens one at a time using the same
 * decode path as generation. After each token, extracts logits for
 * the next-token prediction. Compatible with recurrent/hybrid models
 * that only support single-output-position batches.
 *
 * @param tokens Token IDs to evaluate.
 * @param n_tokens Number of tokens (minimum 2).
 * @return LogprobResult with per-transition logprobs and perplexity.
 * @req REQ-INFER-024
 * @version 1.10.2
 */
LogprobResult LlamaCppBackend::do_evaluate_logprobs(
    const int32_t* tokens,
    int n_tokens)
{
    int n_vocab = llama_vocab_n_tokens(vocab_);
    LogprobResult result;
    result.tokens.assign(tokens, tokens + n_tokens);
    result.n_tokens = n_tokens;
    result.n_logprobs = n_tokens - 1;
    result.logprobs.reserve(result.n_logprobs);

    auto* mem = llama_get_memory(ctx_);
    llama_memory_clear(mem, true);

    for (int i = 0; i < n_tokens; i++) {
        llama_token tok = tokens[i];
        llama_batch batch = llama_batch_get_one(&tok, 1);
        int rc = llama_decode(ctx_, batch);
        if (rc != 0) {
            llama_memory_clear(mem, true);
            throw std::runtime_error("llama_decode failed at logprob pos");
        }
        if (i < n_tokens - 1) {
            const float* logits = llama_get_logits_ith(ctx_, -1);
            float lp = extract_token_logprob(
                logits, tokens[i + 1], n_vocab);
            result.logprobs.push_back(lp);
        }
    }

    float sum = 0.0f;
    for (float lp : result.logprobs) { sum += lp; }
    result.total_logprob = sum;
    result.perplexity = std::exp(
        -sum / static_cast<float>(result.n_logprobs));

    llama_memory_clear(mem, true);
    return result;
}

/**
 * @brief Allocate a temporary sequence ID for evaluation.
 *
 * Reuses a released id from the pool, else mints a fresh monotonic id.
 * gh#98 (v2.8.0): the old `1 + free_seq_ids_.size()` returned 1 on EVERY
 * empty-pool call, so a multi-seq batch (which allocates N ids back-to-back
 * with no intervening release) got duplicate ids → seq_id collision →
 * shared KV slots. The monotonic counter mints distinct ids; released ids
 * still return to the pool and are reused first, so it stays bounded by
 * concurrent demand (≤ n_parallel for a valid batch).
 *
 * @return Unused seq_id (starts at 1, 0 is generation).
 * @req REQ-INFER-024
 * @version 2.8.0
 */
llama_seq_id LlamaCppBackend::allocate_temp_seq_id() {
    std::lock_guard<std::mutex> lock(seq_id_mutex_);
    if (!free_seq_ids_.empty()) {
        auto id = free_seq_ids_.back();
        free_seq_ids_.pop_back();
        return id;
    }
    return next_temp_seq_id_++;
}

/**
 * @brief Release a temporary sequence ID back to the pool.
 * @param seq_id The seq_id to release.
 * @req REQ-INFER-024
 * @version 1.10.2
 */
void LlamaCppBackend::release_temp_seq_id(llama_seq_id seq_id) {
    std::lock_guard<std::mutex> lock(seq_id_mutex_);
    free_seq_ids_.push_back(seq_id);
}

/**
 * @brief Extract log-probability for a token from logits.
 *
 * Uses numerically stable log-softmax:
 *   log P(t) = logits[t] - max - log(sum(exp(logits - max)))
 *
 * @param logits Raw logits array.
 * @param next_token Token to score.
 * @param n_vocab Vocabulary size.
 * @return log P(next_token | context).
 * @req REQ-INFER-024
 * @version 1.9.10
 */
float LlamaCppBackend::extract_token_logprob(
    const float* logits,
    int32_t next_token,
    int n_vocab)
{
    float max_logit = logits[0];
    for (int v = 1; v < n_vocab; v++) {
        if (logits[v] > max_logit) {
            max_logit = logits[v];
        }
    }
    float sum_exp = 0.0f;
    for (int v = 0; v < n_vocab; v++) {
        sum_exp += std::exp(logits[v] - max_logit);
    }
    float log_sum_exp = max_logit + std::log(sum_exp);
    return logits[next_token] - log_sum_exp;
}

// ── Chat template ──────────────────────────────────────────

/**
 * @brief Convert engine messages to llama_chat_message views.
 *
 * v2.14.6: the template-less path has no tool turns, so an assistant turn
 * that made a call shows the call text the model wrote rather than its
 * (empty) cleaned content.
 *
 * @param messages Source messages (must outlive the returned views).
 * @return Vector of {role, content} c_str pointers into `messages`.
 * @utility
 * @version 2.14.6
 */
static std::vector<llama_chat_message> to_llama_chat(
    const std::vector<Message>& messages) {
    std::vector<llama_chat_message> chat_msgs;
    chat_msgs.reserve(messages.size());
    for (const auto& msg : messages) {
        const auto call = msg.metadata.find(tool_meta::kCallText);
        chat_msgs.push_back({msg.role.c_str(), call != msg.metadata.end()
                                 ? call->second.c_str() : msg.content.c_str()});
    }
    return chat_msgs;
}

/**
 * @brief One engine message as a common_chat_msg, tool turns native (v2.14.6).
 *
 * An assistant turn that made calls carries them as `tool_calls`; a tool
 * result becomes role "tool" with its call id and tool name. The template
 * then renders its own tool-call and tool-response turns (gemma4:
 * `<|tool_call>` / `<|tool_response>`). Before v2.14.6 the call vanished and
 * the result was a bare user message, so the model learned that results
 * arrive without calls and began writing them itself.
 *
 * @param msg Engine message.
 * @return The converted message.
 * @utility
 * @version 2.14.6
 */
static common_chat_msg to_common_chat_msg(const Message& msg) {
    common_chat_msg cm;
    cm.role = msg.role;
    cm.content = msg.content;
    const auto calls = msg.metadata.find(tool_meta::kCalls);
    auto arr = calls != msg.metadata.end()
        ? nlohmann::json::parse(calls->second, nullptr, false) : nlohmann::json();
    const size_t n = arr.is_array() ? arr.size() : 0;
    for (size_t i = 0; n > i; ++i) {
        cm.tool_calls.push_back({arr[i].value("name", ""),
                                 arr[i].value("arguments", "{}"),
                                 arr[i].value("id", "")});
    }
    const auto id = msg.metadata.find(tool_meta::kCallId);
    if (id != msg.metadata.end()) {
        cm.role = "tool";
        cm.tool_call_id = id->second;
        const auto name = msg.metadata.find(tool_meta::kName);
        cm.tool_name = name != msg.metadata.end() ? name->second : std::string();
    }
    return cm;
}

/**
 * @brief Convert engine messages to common_chat_msg (gh#86, v2.6.1).
 *
 * Role + content only. The legacy `apply_chat_template` path renders
 * without tools (entropic injects tool prompts into the system message via
 * ResponseGenerator::inject_tool_prompt); the gh#87 `render_with_tools`
 * path supplies tools through `inputs.tools` instead.
 *
 * @param messages Source messages.
 * @return Vector of common_chat_msg.
 * @req REQ-INFER-009
 * @version 2.14.6
 */
static std::vector<common_chat_msg> to_common_chat(
    const std::vector<Message>& messages) {
    std::vector<common_chat_msg> out;
    out.reserve(messages.size());
    size_t calls = 0;
    size_t responses = 0;
    for (const auto& msg : messages) {
        out.push_back(to_common_chat_msg(msg));
        calls += out.back().tool_calls.size();
        responses += out.back().role == "tool" ? 1 : 0;
    }
    if (calls + responses > 0) {
        logger->info("[chat] history: {} tool call(s), {} tool response(s) "
                     "rendered as native turns", calls, responses);
    }
    return out;
}

/**
 * @brief Convert entropic MCP tool JSON to common_chat_tool defs (gh#87).
 *
 * Reads `ServerManager::list_tools()` shape — an array of
 * `{name, description, inputSchema}` — into `common_chat_tool`
 * (name + description + parameters-schema-string). Tools without a name
 * are skipped. Malformed JSON yields an empty list (the render then
 * proceeds tool-less rather than throwing).
 *
 * @param tools_json MCP tool-list JSON array string.
 * @return Parsed common_chat tool definitions.
 * @req REQ-INFER-009
 * @version 2.7.0
 */
static std::vector<common_chat_tool> mcp_tools_to_common_chat(
    const std::string& tools_json) {
    std::vector<common_chat_tool> out;
    if (tools_json.empty()) { return out; }
    auto arr = nlohmann::json::parse(tools_json, nullptr, false);
    if (!arr.is_array()) { return out; }
    for (const auto& t : arr) {
        common_chat_tool ct;
        ct.name = t.value("name", "");
        ct.description = t.value("description", "");
        if (t.contains("inputSchema")) {
            ct.parameters = t["inputSchema"].dump();
        }
        if (!ct.name.empty()) { out.push_back(std::move(ct)); }
    }
    return out;
}

/**
 * @brief Map a common_chat_tool_call to entropic's ToolCall (gh#87).
 *
 * Name + id pass through; the JSON arguments string is kept verbatim in
 * `arguments_json` (for passthrough dispatch) and also flattened into the
 * string key-value `arguments` map (object values dumped back to JSON).
 *
 * @param cc Native common_chat tool call.
 * @return entropic ToolCall.
 * @utility
 * @version 2.7.0
 */
static ToolCall to_entropic_tool_call(const common_chat_tool_call& cc) {
    ToolCall tc;
    tc.id = cc.id;
    tc.name = cc.name;
    tc.arguments_json = cc.arguments;
    auto j = nlohmann::json::parse(cc.arguments, nullptr, false);
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            tc.arguments[it.key()] =
                it->is_string() ? it->get<std::string>() : it->dump();
        }
    }
    return tc;
}

/**
 * @brief Shared common_chat render core for both template paths (gh#87).
 *
 * Builds `common_chat_templates_inputs` (jinja, generation prompt,
 * enable_thinking, optional tools) and applies the model's template.
 * Returns the full `common_chat_params` so callers can use `.prompt`
 * and — for the tools path — capture `.format`/`.generation_prompt`/
 * `.parser` for a later parse. Returns nullopt when the model isn't
 * loaded, the template can't init, or apply throws (caller falls back
 * to the low-level path).
 *
 * @param model Loaded model (may be null → nullopt).
 * @param messages Conversation history.
 * @param params Generation parameters (enable_thinking honored).
 * @param tools Tool defs for `inputs.tools` (empty for the legacy path).
 * @param require_tool_call Tier's mandatory-tool flag; selects
 *        COMMON_CHAT_TOOL_CHOICE_REQUIRED (which makes upstream derive the
 *        tool-call grammar eagerly) over AUTO.
 * @return Rendered params carrying .prompt plus, on the tools path, the
 *         .format / .generation_prompt / .parser / .grammar the later parse
 *         and sampler need; nullopt when the model is unloaded, the template
 *         cannot init, or apply throws.
 * @req REQ-INFER-009
 * @version 2.10.4
 */
static std::optional<common_chat_params> render_common_chat(
    llama_model* model,
    const std::vector<Message>& messages,
    const GenerationParams& params,
    const std::vector<common_chat_tool>& tools,
    bool require_tool_call) {
    if (model == nullptr) { return std::nullopt; }
    auto tmpls = common_chat_templates_init(model, "");
    std::optional<common_chat_params> out;
    if (tmpls) {
        common_chat_templates_inputs inputs;
        inputs.messages = to_common_chat(messages);
        inputs.add_generation_prompt = true;
        inputs.use_jinja = true;
        inputs.enable_thinking = params.enable_thinking;  // gh#86
        inputs.tools = tools;
        if (!tools.empty()) {
            // gh#134 (v2.10.4): was hardcoded AUTO, so a mandatory-tool tier
            // could always answer in prose. REQUIRED makes upstream build the
            // tool-call grammar eagerly (grammar_lazy=false), which the
            // sampler now actually applies — see to_common_sampling.
            inputs.tool_choice = require_tool_call
                ? COMMON_CHAT_TOOL_CHOICE_REQUIRED
                : COMMON_CHAT_TOOL_CHOICE_AUTO;
        }
        try {
            out = common_chat_templates_apply(tmpls.get(), inputs);
        } catch (const std::exception& e) {
            logger->warn("jinja chat template apply failed ({}); "
                         "falling back to low-level template", e.what());
        }
    }
    return out;
}

/**
 * @brief Plain "role: content" join used when templating fails.
 * @param messages Conversation history.
 * @return Concatenated fallback prompt.
 * @utility
 * @version 2.3.7
 */
static std::string concat_messages_fallback(
    const std::vector<Message>& messages) {
    std::string fallback;
    for (const auto& msg : messages) {
        fallback += msg.role + ": " + msg.content + "\n";
    }
    return fallback;
}

/**
 * @brief A rendered prompt's parts as (text, is_input) pairs (gh#263).
 * @param prompt Upstream rendered prompt.
 * @return Its parts, in order.
 * @utility
 * @version 2.15.0
 */
static PromptParts prompt_parts_of(const common_chat_prompt& prompt) {
    PromptParts parts;
    parts.reserve(prompt.parts.size());
    for (const auto& p : prompt.parts) { parts.emplace_back(p.text, p.is_input); }
    return parts;
}

/**
 * @brief Render the GGUF chat template for messages (gh#86/gh#87).
 *
 * The legacy (tool-less) render path: delegates to the shared
 * `render_common_chat` core with no tools, so the template's
 * `enable_thinking` variable receives `params.enable_thinking` (the
 * low-level `llama_chat_apply_template()` had no thinking slot — its bool
 * arg is `add_generation_prompt` — so a tier's `enable_thinking: false`
 * was silently dropped pre-v2.6.1). Tools are intentionally absent here;
 * the gh#87 `render_with_tools` path supplies them via `inputs.tools`.
 *
 * Falls back to the low-level template (then a plain join) if the jinja
 * path is unavailable (e.g. a GGUF with no embedded template).
 *
 * @param messages Conversation history.
 * @param params Generation parameters (enable_thinking honored).
 * @return Formatted prompt string.
 * @utility
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 *
 * v2.15.0 (gh#263): records the render's prompt parts, so special tokens
 * typed in messages tokenize as literal text.
 * @version 2.15.0 [reviewed 2]
 */
std::string LlamaCppBackend::apply_chat_template(
    const std::vector<Message>& messages,
    const GenerationParams& params) const
{
    // No tools staged, so tool_choice is moot — pass false.
    auto rendered = render_common_chat(model_, messages, params, {}, false);
    std::string out = rendered ? rendered->prompt.str()
                               : apply_chat_template_lowlevel(messages);
    if (rendered) { remember_prompt_parts(out, prompt_parts_of(rendered->prompt)); }  // gh#263
    return out;
}

/**
 * @brief Generation render seam (gh#87): tools → common_chat, else legacy.
 *
 * Clears any stale captured params on the tool-less branch so
 * has_common_chat_params() reflects only THIS render. See header.
 *
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @return Formatted prompt string — the tooled render when tools are staged,
 *         the legacy chat-template render otherwise.
 * @req REQ-INFER-009
 * @version 2.7.0
 */
std::string LlamaCppBackend::render_prompt(
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    if (!active_tools_json_.empty()) {
        return render_with_tools(messages, params);
    }
    have_chat_params_ = false;
    return apply_chat_template(messages, params);
}

/**
 * @brief Stage tool defs for the next common_chat render (gh#87).
 *
 * Staging is what routes the next render through common_chat with
 * `inputs.tools`, so the model is instructed in — and emits — its native
 * tool-call wire format instead of a prompt-injected convention.
 *
 * @param tools_json MCP tool-list JSON array.
 * @req REQ-INFER-009
 * @version 2.7.0
 */
void LlamaCppBackend::set_active_tools(const std::string& tools_json) {
    active_tools_json_ = tools_json;
    logger->info("Active tools staged for common_chat render: {} bytes",
                 tools_json.size());
}

/**
 * @brief The render's tool-call grammar, with the Gemma 4 REQUIRED root fixed.
 *
 * v2.14.6: at the pinned llama.cpp the Gemma 4 REQUIRED root
 * (`start message* scan-to-toolcall tool-call`) accepts any text and only
 * masks EOG until a valid call appears, so a call in the wrong string syntax
 * runs to max_tokens. Upstream fixed it in f072b10371; this mirrors that fix
 * (see gemma4_required_grammar.h). A root of any other shape is left alone
 * and reported, since a newer pin may already carry the fix.
 *
 * @param rendered Render output (format + grammar).
 * @param require_tool_call Tier's tool_choice=REQUIRED flag.
 * @return The grammar to store as tool_grammar_.
 * @req REQ-INFER-008
 *
 * v2.14.7: the thought-free root (a20f51f) was reverted. With thinking off,
 * gemma4's generation prompt already holds a closed, empty thought channel,
 * which the (thought | ) alternative accepts; the thought-free root
 * rejected its own prefill (test-gh87-backend-common-chat). Thinking-off is
 * enforced by with_thinking_guard instead.
 * @version 2.14.7 [reviewed 2]
 */
static std::string tool_grammar_for(const common_chat_params& rendered,
                                    bool require_tool_call) {
    std::string grammar = rendered.grammar;
    const bool gemma4_required = require_tool_call && !grammar.empty()
        && rendered.format == COMMON_CHAT_FORMAT_PEG_GEMMA4;
    if (gemma4_required) {
        std::string patched = entropic::patch_gemma4_required_root(grammar);
        if (patched != grammar) {
            logger->info("Gemma 4 REQUIRED tool grammar: root rewritten to "
                         "'{}' (mirrors llama.cpp f072b10371)",
                         entropic::gemma4_required_root_fixed_shape());
            grammar = std::move(patched);
        } else {
            logger->warn("Gemma 4 REQUIRED tool grammar: root is not the "
                         "expected pre-f072b10371 shape, so it is left "
                         "unpatched (a newer llama.cpp pin may already carry "
                         "f072b10371). Root line found: '{}'",
                         entropic::gbnf_root_line(grammar));
        }
    }
    return grammar;
}

/**
 * @brief Log what a tooled render captured (see header).
 * @param n_tools Tools staged for the render.
 * @utility
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
void LlamaCppBackend::log_tool_render(size_t n_tools) const {
    logger->info("render_with_tools: format={}, {} tool(s), captured "
                 "parser ({}), grammar ({} bytes, lazy={}, {} "
                 "trigger(s))", last_chat_format_, n_tools,
                 last_parser_ ? "yes" : "no", tool_grammar_.size(),
                 tool_grammar_lazy_, tool_trigger_count());
    // gh#138: the silent failure a consumer cannot see. A tier asking for
    // tool_choice=REQUIRED whose render yields no grammar is unconstrained
    // — the flag is set, tools are staged, and nothing enforces the call.
    // Loud, because the alternative is what gh#138 actually experienced:
    // prose-only turns with no diagnostic anywhere.
    if (require_tool_call_ && tool_grammar_.empty()) {
        logger->error(
            "require_tool_call is set for this tier but the chat template "
            "derived NO tool-call grammar from {} staged tool(s) "
            "(format={}). The turn will decode unconstrained and may end "
            "in prose with no tool call. This template may not support "
            "tool_choice=REQUIRED.",
            n_tools, last_chat_format_);
    }
}

/**
 * @brief How many triggers the last tooled render captured (gh#241).
 * @return Pattern plus token triggers.
 * @req REQ-INFER-008
 * @version 2.14.8
 */
size_t LlamaCppBackend::tool_trigger_count() const {
    return tool_trigger_patterns_.size() + tool_trigger_tokens_.size();
}

/**
 * @brief The staged tool-call grammar as the samplers take it (gh#241).
 * @return GBNF ("" when no tools staged), lazy, prefill and triggers.
 * @req REQ-INFER-008
 * @version 2.14.8
 */
ToolCallGrammar LlamaCppBackend::staged_tool_grammar() const {
    ToolCallGrammar tool;
    tool.gbnf = active_tool_grammar();
    tool.lazy = tool_grammar_lazy_;
    tool.generation_prompt = parse_generation_prompt_;
    tool.trigger_patterns = tool_trigger_patterns_;
    tool.trigger_tokens = tool_trigger_tokens_;
    return tool;
}

/**
 * @brief Keep what a tooled render produced, and return its prompt (v2.15.0).
 *
 * Extracted from render_with_tools (ABC gate): the format, generation prompt
 * and parser for parse_response (gh#105 snapshot), the tool grammar and its
 * triggers (gh#134, gh#241), and the prompt's parts for tokenize (gh#263).
 *
 * @param r The tooled render.
 * @param n_tools Tools staged (for the log line).
 * @return The rendered prompt string.
 * @utility
 * @version 2.15.0
 */
std::string LlamaCppBackend::capture_tooled_render(const common_chat_params& r,
                                                   size_t n_tools) {
    last_chat_format_ = static_cast<int>(r.format);
    last_generation_prompt_ = r.generation_prompt;
    last_parser_ = std::make_shared<const PegArenaHolder>(
        PegArenaHolder{r.parser});
    have_chat_params_ = true;
    // gh#105: snapshot this TOOLED render for the engine's later re-parse.
    // A toolless interleave (validator critique) clears have_chat_params_
    // but NOT this snapshot, so parse_response still decodes the main call.
    parse_chat_format_ = last_chat_format_;
    parse_generation_prompt_ = last_generation_prompt_;
    parse_parser_ = last_parser_;
    parse_params_valid_ = true;
    // gh#134 (v2.10.4): keep the tool-call grammar the render derived from
    // the staged schemas. Discarding it is why tools-staged tiers decode
    // unconstrained today.
    tool_grammar_ = tool_grammar_for(r, require_tool_call_);
    tool_grammar_lazy_ = r.grammar_lazy;
    // gh#241 (v2.14.8): keep what arms a lazy grammar, or it never binds.
    auto triggers = lazy_trigger_lists(r.grammar_triggers);
    tool_trigger_patterns_ = std::move(triggers.patterns);
    tool_trigger_tokens_ = std::move(triggers.tokens);
    std::string prompt = r.prompt.str();  // v2.15.0: common_chat_prompt
    remember_prompt_parts(prompt, prompt_parts_of(r.prompt));  // gh#263
    log_tool_render(n_tools);
    return prompt;
}

/**
 * @brief Render messages through common_chat WITH active tools (gh#87).
 *
 * Captures the rendered params (format/generation_prompt/parser) so
 * parse_response can decode the emission. See header for contract.
 *
 * Writes BOTH captures. The LIVE one (last_*) is overwritten by every
 * render including a toolless interleave, and answers "what did THIS render
 * produce" for close-marker selection. The STICKY one (parse_*) is written
 * only here, by a successful tooled render, and is never cleared by a
 * toolless one — gh#105: a constitutional validator's critique render
 * otherwise clobbered the parser arena and the main call extracted zero
 * tool calls.
 *
 * v2.14.6: the stored tool grammar goes through tool_grammar_for, which
 * fixes the Gemma 4 REQUIRED root.
 *
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @return Formatted prompt string; the low-level template render when
 *         common_chat could not be applied (no capture is written then).
 * @req REQ-INFER-009
 *
 * v2.14.7: the thought-free root (a20f51f) was reverted. With thinking off,
 * gemma4's generation prompt already holds a closed, empty thought channel,
 * which the (thought | ) alternative accepts; the thought-free root
 * rejected its own prefill (test-gh87-backend-common-chat). Thinking-off is
 * enforced by with_thinking_guard instead.
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 *
 * v2.15.0: the tooled-render capture moved to capture_tooled_render
 * (ABC gate), which also records the prompt parts (gh#263).
 * @version 2.15.0 [reviewed 2]
 */
std::string LlamaCppBackend::render_with_tools(
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    have_chat_params_ = false;
    auto tools = mcp_tools_to_common_chat(active_tools_json_);
    auto rendered = render_common_chat(model_, messages, params, tools,
                                       require_tool_call_);
    std::string prompt;
    if (rendered) {
        prompt = capture_tooled_render(*rendered, tools.size());
    } else {
        // gh#137: this fallback CANNOT honor enable_thinking — the low-level
        // llama_chat_apply_template API has no slot for it. Saying so is the
        // difference between a diagnosable config problem and a mystery: a
        // tier that set enable_thinking:false still reasons here, and on
        // gemma4 the whole generation can be one unterminated <|channel>
        // block, which the reasoning strip then correctly reduces to zero
        // characters. The consumer sees "0 chars, 0 tool calls" and no cause.
        if (!params.enable_thinking) {
            logger->warn(
                "Falling back to the low-level chat template, which cannot "
                "honor enable_thinking:false — this tier WILL still emit "
                "reasoning, and a generation that is entirely reasoning is "
                "stripped to empty content. The jinja render was unavailable "
                "for this turn (no tools staged, or the template could not be "
                "applied).");
        }
        prompt = apply_chat_template_lowlevel(messages);
    }
    return prompt;
}

/**
 * @brief True iff the captured common_chat format parses multi-param (gh#87).
 *
 * Only dedicated grammars (PEG_GEMMA4) are multi-parameter safe; the PEG
 * autoparser (PEG_NATIVE/PEG_SIMPLE) drops parameters past the first. See
 * header for the routing contract.
 *
 * @return true if parse_response is multi-parameter safe.
 * @utility
 * @version 2.8.3
 */
bool LlamaCppBackend::common_chat_parse_reliable() const {
    // gh#105: read the sticky last-TOOLED snapshot, not the live capture — the
    // engine queries this AFTER a toolless validator render would have cleared
    // have_chat_params_, so the live flag is unreliable here.
    return parse_params_valid_
        && parse_chat_format_ == COMMON_CHAT_FORMAT_PEG_GEMMA4;
}

/**
 * @brief Tool-call close marker for the captured chat format (gh#103). See
 *        the header + tool_call_markers.h. "" when no tool render captured
 *        params (no format) or the format has no confirmed per-call marker.
 * @return Close marker derived from the format THIS render resolved, or "".
 * @req REQ-INFER-013
 * @version 2.8.2
 */
std::string LlamaCppBackend::tool_call_close_marker() const {
    // last_chat_format_ is stored as int (the captured common_chat_format).
    return have_chat_params_
        ? close_marker_for_format(
              static_cast<common_chat_format>(last_chat_format_))
        : "";
}

/**
 * @brief params.stop plus the sequential close marker (gh#105). See header.
 *
 * Called post-render by each decode body so the marker reflects THIS
 * generation's captured format (the live capture). append_sequential_stop is
 * a no-op unless params.tool_call_mode == "sequential".
 *
 * gh#103 originally injected the marker PRE-render off the previous or empty
 * format, so it never fired on the call it was configured for.
 *
 * @param params Generation params.
 * @return params.stop plus this render's close marker in sequential mode
 *         (deduped against a caller-supplied stop); params.stop unchanged
 *         otherwise. The marker is a stop only — it stays in the generated
 *         content so common_chat still sees a complete call block.
 * @req REQ-INFER-013
 * @version 2.8.3
 */
std::vector<std::string> LlamaCppBackend::effective_stop(
    const GenerationParams& params) const {
    GenerationParams p = params;
    const std::size_t before = p.stop.size();
    append_sequential_stop(p, tool_call_close_marker());
    if (p.stop.size() > before) {
        logger->info("Sequential tier: tool-call close marker injected "
                     "post-render (gh#105) — hard-stop at first tool call");
    }
    return p.stop;
}

/**
 * @brief Strip Gemma 4 QAT reasoning channels (`<|channel>…<channel|>`) from
 *        content, accumulating the stripped text into reasoning.
 *
 * The Gemma 4 QAT re-exports (it-qat / it-qat-mobile) are THINKING models: their
 * template emits a `<|channel>thought … <channel|>` reasoning block before the
 * final answer/tool-call — and ALWAYS when tools are staged. common_chat has no
 * channel parser at this pin, so the block survives in `msg.content`. This moves
 * it into reasoning so the user-facing content is clean. No-op for any content
 * without the markers — safe for every non-channel family. (gh#106, v2.9.0)
 *
 * gh#108 (v2.9.4): when a channel opens but never closes (generation hit
 * max_tokens while still inside the reasoning block — a real non-convergence
 * case seen on some quant/MTP combos, not just a hypothetical), everything
 * from the open marker onward is still treated as reasoning and erased —
 * correct, since no actual answer was ever produced — but this used to be
 * silent: a caller saw only an empty `content` with no signal WHY. Now logs
 * a WARN so this is diagnosable instead of indistinguishable from any other
 * empty-content cause.
 *
 * @param content [in,out] Content to clean (channel spans removed in place).
 * @param reasoning_out [in,out,nullable] Accumulates the stripped reasoning text.
 * @utility
 * @version 2.11.0
 */
void strip_thinking_channels(std::string& content, std::string* reasoning_out) {
    static const std::string kOpen = "<|channel>";
    static const std::string kClose = "<channel|>";
    bool stripped = false;
    bool truncated_unclosed = false;
    std::size_t pos;
    while ((pos = content.find(kOpen)) != std::string::npos) {
        stripped = true;
        std::size_t end = content.find(kClose, pos + kOpen.size());
        if (end == std::string::npos) { truncated_unclosed = true; }
        std::size_t span_end =
            (end == std::string::npos) ? content.size() : end + kClose.size();
        if (reasoning_out != nullptr) {
            std::size_t inner = pos + kOpen.size();
            std::size_t inner_end =
                (end == std::string::npos) ? content.size() : end;
            reasoning_out->append(content, inner, inner_end - inner);
        }
        content.erase(pos, span_end - pos);
    }
    if (stripped) {
        std::size_t nb = content.find_first_not_of(" \t\r\n");
        content.erase(0, nb == std::string::npos ? content.size() : nb);
    }
    if (truncated_unclosed && content.empty()) {
        logger->warn("strip_thinking_channels: a <|channel> reasoning block "
                     "was never closed, so the strip removed the whole "
                     "generation and content is empty. Not a parse error. The "
                     "orchestrator reports whether this was a token budget or "
                     "the model ending its own turn — only it holds "
                     "finish_reason. gh#137.");
    }
}

/**
 * @brief Restore Gemma 4 call text the parse dropped, and say so (v2.14.6).
 *
 * Runs only when the parse produced no tool calls. A dropped span is logged at
 * ERROR with the full raw emission and appended to content, so the engine
 * sees prose (and nudges) instead of an empty turn, and an operator can see
 * what the model wrote. See gemma4_dropped_tool_text.h.
 *
 * @param raw Raw model emission.
 * @param result [in,out] Parse result.
 * @utility
 * @version 2.14.6
 */
static void keep_dropped_tool_text(const std::string& raw,
                                   LlamaCppBackend::CommonChatResult& result) {
    if (!result.tool_calls.empty()) { return; }
    const auto spans = gemma4_dropped_tool_spans(raw, result.content);
    if (spans.empty()) { return; }
    logger->error("[parse] {} tool-call span(s) could not be parsed and were "
                  "dropped by common_chat; kept as content instead. First: {} "
                  "— raw emission: {}", spans.size(), spans.front(), raw);
    restore_dropped_tool_spans(result.content, spans);
}

/**
 * @brief Text as parser input carrying its token ids (v2.15.0).
 *
 * llama.cpp f6d944f6d's PEG chat parsers match special tokens by id. A
 * vocab-less input (no model loaded) falls back to plain text.
 *
 * @param text Text to wrap.
 * @return The tokenized input.
 * @utility
 * @version 2.15.0
 */
common_chat_input LlamaCppBackend::chat_input(const std::string& text) const {
    return vocab_ != nullptr ? common_chat_input_tokenize(vocab_, text)
                             : common_chat_input(text);
}

/**
 * @brief Parse a raw emission via the last captured render params (gh#87).
 *
 * MUST load() the serialized PEG arena — the parser_params ctor copies
 * only format + generation_prompt, so without the load the parser silently
 * degrades to pure content (Increment-1 finding). See header for contract.
 *
 * gh#90 (v2.7.2): coerces numeric scalars back to strings for string-typed
 * params (the gemma `<|"|>` escape loses type through PEG_GEMMA4).
 *
 * gh#106 (v2.9.0): strips Gemma 4 QAT `<|channel>` reasoning into reasoning_content.
 *
 * v2.14.6: a Gemma 4 call span the parser dropped is kept as content and
 * logged at ERROR (keep_dropped_tool_text), never lost silently.
 *
 * @param raw Raw model output (assistant turn only).
 * @return Parsed tool calls + cleaned content + reasoning; when no render
 *         ever captured params, the raw text as content with no calls.
 * @req REQ-INFER-009
 * @version 2.15.0
 */
LlamaCppBackend::CommonChatResult LlamaCppBackend::parse_response(
    const std::string& raw) const
{
    CommonChatResult result;
    // gh#105: decode from the sticky last-TOOLED snapshot (parse_*), NOT the
    // live capture — a toolless validator render between the main generation
    // and this re-parse would have cleared the live params.
    if (!parse_params_valid_) {
        result.content = raw;
        return result;
    }
    common_chat_parser_params pp;
    pp.format = static_cast<common_chat_format>(parse_chat_format_);
    // v2.15.0 (llama.cpp f6d944f6d): inputs are common_chat_input, and the
    // parser is the captured arena object (save/load were removed). The PEG
    // parsers now match special tokens by TOKEN ID, so both the generation
    // prompt and the output are tokenized against the vocab, as upstream's
    // own apply path does; plain text (no ids) fails every token rule.
    pp.generation_prompt = chat_input(parse_generation_prompt_);
    if (parse_parser_) { pp.parser = parse_parser_->arena; }  // mandatory
    try {
        auto msg = common_chat_parse(chat_input(raw), /*is_partial=*/false, pp);
        result.content = msg.content;
        result.reasoning_content = msg.reasoning_content;
        // gh#106: Gemma 4 QAT reasoning channels common_chat doesn't parse.
        strip_thinking_channels(result.content, &result.reasoning_content);
        for (const auto& tc : msg.tool_calls) {
            result.tool_calls.push_back(to_entropic_tool_call(tc));
        }
        // gh#90: gemma <|"|> string-escape loses type through PEG_GEMMA4 —
        // restore string typing for params the staged schema declares string.
        coerce_string_typed_args(result.tool_calls, active_tools_json_);
        // v2.14.6: a call span the parser could not read must not vanish.
        keep_dropped_tool_text(raw, result);
    } catch (const std::exception& e) {
        logger->warn("common_chat_parse failed ({}); raw kept as content",
                     e.what());
        result.content = raw;
    }
    return result;
}

/**
 * @brief Pre-v2.6.1 low-level template path (fallback for gh#86).
 *
 * Reads the GGUF template via `llama_chat_apply_template()`. Retained
 * as the fallback when the jinja path is unavailable. Does NOT honor
 * `enable_thinking` (the low-level API has no slot for it).
 *
 * @param messages Conversation history.
 * @return Formatted prompt string, or a plain join on failure.
 * @utility
 * @version 2.6.1
 */
std::string LlamaCppBackend::apply_chat_template_lowlevel(
    const std::vector<Message>& messages) const
{
    auto chat_msgs = to_llama_chat(messages);

    int n = llama_chat_apply_template(
        nullptr, chat_msgs.data(), chat_msgs.size(),
        true, nullptr, 0);
    if (n < 0) {
        logger->error("llama_chat_apply_template failed (size query)");
        return concat_messages_fallback(messages);
    }

    std::vector<char> buf(static_cast<size_t>(n + 1));
    int written = llama_chat_apply_template(
        nullptr, chat_msgs.data(), chat_msgs.size(),
        true, buf.data(), static_cast<int32_t>(buf.size()));
    if (written < 0) {
        logger->error("llama_chat_apply_template failed (render)");
        return concat_messages_fallback(messages);
    }

    return std::string(buf.data(), static_cast<size_t>(written));
}

// ── Sampler ────────────────────────────────────────────────

/**
 * @brief Params with thinking-off enforced (see header).
 * @param params Generation params.
 * @return A copy, with the ban added when thinking is off.
 * @req REQ-INFER-006
 * @version 2.14.7
 */
GenerationParams LlamaCppBackend::with_thinking_guard(
    const GenerationParams& params) const {
    GenerationParams out = params;
    if (!params.enable_thinking && vocab_ != nullptr) {
        const auto ban = thinking_off_ban(
            [this](const std::string& t) { return tokenize_special(t); },
            [this](int32_t t) {
                // Control OR user-defined: Qwen3.5's <think> is an added
                // user-defined token, not a control token. Either way a
                // single token spelling the marker is never ordinary text.
                const auto a = static_cast<int>(llama_vocab_get_attr(vocab_, t));
                return (a & (LLAMA_TOKEN_ATTR_CONTROL
                             | LLAMA_TOKEN_ATTR_USER_DEFINED)) != 0;
            });
        for (int32_t t : ban) {
            out.logit_bias[t] = -std::numeric_limits<float>::infinity();
        }
    }
    return out;
}

/**
 * @brief Tokenize with special tokens parsed (see header).
 * @param text Text.
 * @return Token ids.
 * @utility
 * @version 2.14.7
 */
std::vector<int32_t> LlamaCppBackend::tokenize_special(
    const std::string& text) const {
    std::vector<int32_t> out;
    if (vocab_ != nullptr) {
        std::vector<llama_token> buf(text.size() + 8);
        const int n = llama_tokenize(vocab_, text.c_str(),
                                     static_cast<int32_t>(text.size()),
                                     buf.data(), static_cast<int32_t>(buf.size()),
                                     /*add_special=*/false, /*parse_special=*/true);
        if (n > 0) { out.assign(buf.begin(), buf.begin() + n); }
    }
    return out;
}

/**
 * @brief Build a Sampler for one generation via the v2.3.10 seam.
 *
 * Pre-v2.3.10 this method built a `llama_sampler*` chain inline.
 * v2.3.10 moves chain construction into `LlamaCppSamplerFactory`
 * (see `llama_cpp_sampler.cpp`); this entry stays as a thin
 * wrapper so the four legacy callers (`decode_loop`,
 * `run_sampling_loop`, `do_generate_text_only`,
 * `do_generate_streaming_text_only`) remain one-liners.
 *
 * Returns nullptr when no factory has been wired — a guarded
 * fallback for the COLD-state code path that exists for
 * defensiveness (production callers only reach this from
 * ACTIVE-only code paths, where do_activate has already
 * installed the production factory).
 *
 * v2.14.6: gh#134 applied the render's tool-call grammar only on the
 * common_sampler path (speculative / MTP). Plain decode built its chain
 * from `params.grammar` alone, so `require_tool_call` tiers and the forced
 * retry after a no-tool-call nudge decoded unconstrained, behind a
 * "tool call FORCED" log line. The tool grammar now reaches the production
 * factory here, by the same precedence rule (request grammar wins, a
 * collision is an ERROR). A test-injected factory gets params only.
 *
 * @param params Generation parameters.
 * @return Owned Sampler, or nullptr if no factory installed or the tool
 *         grammar cannot be applied.
 * @utility
 *
 * gh#241 (v2.14.8): hands the factory the staged grammar with its triggers.
 *
 * v2.14.7: thinking off is enforced through with_thinking_guard.
 * @version 2.14.8 [reviewed 2]
 */
std::unique_ptr<Sampler> LlamaCppBackend::create_sampler(
    const GenerationParams& params) const
{
    if (!sampler_factory_) { return nullptr; }
    const std::string tool_grammar = active_tool_grammar();
    if (grammar_sources_collide(params.grammar, tool_grammar)) {
        logger->error("Both a request grammar and a tool-call grammar are "
                      "active; the request grammar is used and the staged "
                      "tools are NOT structurally enforced this turn.");
    }
    auto* production =
        dynamic_cast<LlamaCppSamplerFactory*>(sampler_factory_.get());
    // v2.14.7: thinking off is enforced (the reasoning-open token banned).
    const GenerationParams guarded = with_thinking_guard(params);
    if (production == nullptr || tool_grammar.empty()) {
        return sampler_factory_->create(guarded);
    }
    return production->create(guarded, staged_tool_grammar());  // gh#241
}

// ── Decode loop ────────────────────────────────────────────

/**
 * @brief Run batched prefill on input tokens.
 * @param tokens Input token sequence.
 * @return true on success.
 * @utility
 * @version 2.13.0
 */
bool LlamaCppBackend::run_prefill(const std::vector<llama_token>& tokens) {
    // gh#144 (v2.12.0): clear only this session's sequence when a pool is
    // configured. A whole-context clear here wiped every OTHER session's KV
    // on any cold prefill, which is both a correctness hazard and the end of
    // any cross-session reuse. max_sessions == 1 keeps the original clear so
    // the single-session path stays byte-identical.
    if (residency_.slots() > 1) {
        llama_memory_seq_rm(llama_get_memory(ctx_),
                            static_cast<llama_seq_id>(active_slot_), -1, -1);
    } else {
        // gh#158: instrumented, see kv_full_clear_count().
        ++kv_full_clear_count_;
        llama_memory_clear(llama_get_memory(ctx_), true);
    }

    // gh#144 (v2.12.0): chunking and position arithmetic now live in
    // decode_tokens_into_slot. The memory was just cleared for this slot, so
    // its sequence is empty and positions start at 0 — exactly what the
    // previous auto-positioned llama_batch_get_one produced.
    if (!decode_tokens_into_slot(tokens, 0, active_slot_)) {
        logger->error("Prefill decode failed (slot={})", active_slot_);
        return false;
    }
    return true;
}

/**
 * @brief Generate one token and append to output.
 *
 * v2.3.10: routes per-token draw through the Sampler seam
 * (`sampler.sample()`) instead of calling `llama_sampler_sample`
 * directly. The production LlamaCppSampler captured ctx_ at
 * construction; mocks bypass llama.cpp entirely.
 *
 * @param sampler Sampler used for the per-token draw.
 * @param generated Accumulated output string (mutated).
 * @param on_token Streaming callback (may be nullptr).
 * @param stop Stop sequences.
 * @return "continue", "stop", "eos", or "error".
 * @utility
 * @version 2.12.0
 */
std::string LlamaCppBackend::step_token(
    Sampler& sampler,
    std::string& generated,
    std::function<void(std::string_view)>& on_token,
    const std::vector<std::string>& stop)
{
    llama_token new_token = sampler.sample();

    if (new_token == llama_vocab_eos(vocab_)
        || llama_vocab_is_eog(vocab_, new_token)) {
        return "eos";
    }

    std::string piece = detokenize(new_token);
    generated += piece;
    if (on_token) {
        on_token(std::string_view(piece));
    }
    if (check_stop_sequences(generated, stop)) {
        return "stop";
    }

    // gh#144 (v2.12.0): the freshly sampled token must extend THIS session's
    // sequence. Under a pool, auto-positioning into seq 0 would append one
    // session's generated token onto another's KV.
    llama_token tok = new_token;
    auto* mem = llama_get_memory(ctx_);
    const auto seq = static_cast<llama_seq_id>(active_slot_);
    llama_batch single = llama_batch_init(1, 0, 1);
    single.n_tokens = 1;
    fill_batch_cell(single, 0, tok,
                    llama_memory_seq_pos_max(mem, seq) + 1, seq,
                    /*want_logits=*/true);
    const bool ok = (llama_decode(ctx_, single) == 0);
    llama_batch_free(single);
    return ok ? "continue" : "error";
}

/**
 * @brief Core decode loop shared by generate, streaming, and complete.
 *
 * gh#98 (v2.8.0): the post-prefill sampling loop is extracted to
 * generate_after_prefill (shared with the batch path).
 *
 * @param tokens Input token sequence.
 * @param params Generation parameters.
 * @param on_token Per-token callback (nullptr for batch).
 * @param cancel Cancel flag (nullptr for batch).
 * @return GenerationResult.
 * @req REQ-INFER-004
 * @version 2.8.0
 */
GenerationResult LlamaCppBackend::decode_loop(
    const std::vector<llama_token>& tokens,
    const GenerationParams& params,
    std::function<void(std::string_view)> on_token,
    std::atomic<bool>* cancel)
{
    // v2.3.10: Sampler seam — factory installed in do_activate.
    auto sampler = create_sampler(params);
    if (!sampler) {
        GenerationResult result;
        result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        result.error_message = "Sampler factory not initialized";
        result.finish_reason = "error";
        return result;
    }

    if (!run_prefill(tokens)) {
        GenerationResult result;
        result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        result.error_message = "Prefill decode failed";
        result.finish_reason = "error";
        return result;
    }

    return generate_after_prefill(*sampler, params, std::move(on_token), cancel);
}

/**
 * @brief Post-prefill sampling loop (gh#98, v2.8.0 extraction from decode_loop).
 *
 * The prompt is already prefilled into seq 0; runs step_token until EOS / stop
 * / max_tokens / cancel. Shared by decode_loop (after run_prefill) and the
 * same-prefix batch path (after a suffix decode_tokens_from).
 *
 * @param sampler Per-request sampler (carries its grammar).
 * @param params Generation parameters (max_tokens, stop).
 * @param on_token Streaming callback (empty for batch).
 * @param cancel Cancel flag (nullptr for batch, and NULL means "never
 *        cancel"); polled once per decode iteration, so cancellation
 *        latency is one token.
 * @return GenerationResult with content/finish_reason/token_count;
 *         finish_reason "cancelled" and ENTROPIC_ERROR_CANCELLED when the
 *         flag was observed set, "stop"/"length"/"error" otherwise.
 * @req REQ-INFER-005
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::generate_after_prefill(
    Sampler& sampler,
    const GenerationParams& params,
    std::function<void(std::string_view)> on_token,
    std::atomic<bool>* cancel)
{
    GenerationResult result;
    std::string generated;
    int n_generated = 0;
    const auto stop = effective_stop(params);  // gh#105: per-call sequential marker

    while (n_generated < params.max_tokens) {
        bool cancelled = cancel && cancel->load(std::memory_order_acquire);
        if (cancelled) {
            result.finish_reason = "cancelled";
            result.error_code = ENTROPIC_ERROR_CANCELLED;
            break;
        }

        auto status = step_token(sampler, generated, on_token, stop);
        if (status == "continue") {
            if (++n_generated == 1) { result.ttft_ms = ttft_elapsed(); }  // gh#261
        } else {
            result.finish_reason = (status == "error") ? "error" : "stop";
            if (status == "error") {
                result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
            }
            break;
        }
    }

    mark_length_finish(result, n_generated, params.max_tokens);  // v2.14.6

    // gh#136 (4th type_error.316 recurrence): sanitize at INGRESS, where model
    // bytes first become a std::string, rather than at each of the ~18 .dump()
    // sites downstream. gh#112/113 were closed as "permanent closure of the
    // 316 family", then gh#114, gh#118, gh#132 and gh#136 each patched one more
    // egress. The exits keep multiplying; the entries do not. Guarding here
    // makes every downstream dump safe by construction, and a NEW .dump()
    // anywhere cannot reintroduce the bug.
    //
    // Once at finalization, never per-token: a multi-byte codepoint can split
    // across token boundaries and per-token sanitize would corrupt valid
    // output (see the same reasoning at response_generator.cpp:360, which has
    // guarded the streaming accumulator this way since v2.1.1).
    //
    // Safe for raw_content consumers: raw_content is a COPY of content
    // (orchestrator.cpp:514), and sanitize only replaces bytes that are
    // ALREADY invalid UTF-8 — which cannot form part of any valid JSON token,
    // so the gh#88 envelope recovery and fenced-JSON fallbacks are unaffected.
    result.content = entropic::mcp::sanitize_utf8(generated);
    result.token_count = n_generated;
    return result;
}

// ── gh#98: same-prefix multi-seq batched generation ────────

/**
 * @brief Build a single error GenerationResult (gh#98 batch failures).
 * @return A GenerationResult carrying the error.
 * @req REQ-INFER-018
 * @version 2.8.0
 */
static GenerationResult batch_error_result(const std::string& msg) {
    GenerationResult e;
    e.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
    e.error_message = msg;
    e.finish_reason = "error";
    return e;
}

/**
 * @brief Fill one cell of a multi-seq llama_batch.
 * @utility
 * @version 2.8.0
 */
static void fill_batch_cell(llama_batch& b, int k, llama_token tok,
                            llama_pos pos, llama_seq_id seq, bool want_logits) {
    b.token[k] = tok;
    b.pos[k] = pos;
    b.n_seq_id[k] = 1;
    b.seq_id[k][0] = seq;
    b.logits[k] = want_logits ? 1 : 0;
}

/**
 * @brief Build per-request sampler chains + KV sequence ids (gh#98).
 * @return false if any sampler chain could not be built.
 * @req REQ-INFER-018
 * @version 2.13.0
 */
bool LlamaCppBackend::prepare_batch_seqs(
    std::vector<BatchSeq>& seqs,
    const std::vector<GenerationParams>& params) {
    // gh#158 (v2.13.0): EVERY arm gets a temp sequence, arm 0 included. It
    // used to take sequence 0 — which is a SESSION slot — so a batch wrote
    // over whatever session slot 0 held before it had cleared anything at
    // all. The plan below then refuses any id that would still land inside
    // the session range.
    std::vector<int> minted;
    minted.reserve(seqs.size());
    for (std::size_t i = 0; i < seqs.size(); ++i) {
        seqs[i].sampler = create_sampler(params[i]);
        auto* ls = dynamic_cast<LlamaCppSampler*>(seqs[i].sampler.get());
        if (ls == nullptr) { return false; }
        seqs[i].chain = ls->native_chain();
        seqs[i].max_tokens = params[i].max_tokens;
        minted.push_back(static_cast<int>(allocate_temp_seq_id()));
    }
    const auto plan = plan_batch_kv(
        seqs.size(), derive_pool_geometry(config()).temp_seq_base, minted);
    for (std::size_t i = 0; i < seqs.size() && i < plan.seq_ids.size(); ++i) {
        seqs[i].seq_id = static_cast<llama_seq_id>(plan.seq_ids[i]);
    }
    return true;
}

/**
 * @brief Prefill the shared prefix into seq 0 and seq_cp it to the others.
 * @return false when a decode or sequence copy failed.
 * @req REQ-INFER-018
 * @version 2.13.0
 */
bool LlamaCppBackend::prefill_shared_and_fanout(
    std::vector<BatchSeq>& seqs, const std::vector<llama_token>& seq0,
    std::size_t shared) {
    std::vector<llama_token> prefix(
        seq0.begin(), seq0.begin() + static_cast<long>(shared));
    // gh#158: into the batch's OWN lead sequence, never into `active_slot_`
    // (which decode_tokens_from targets) and never into sequence 0.
    const llama_seq_id lead = seqs[0].seq_id;
    if (!decode_tokens_into_slot(prefix, 0, static_cast<int>(lead))) {
        return false;
    }
    auto* mem = llama_get_memory(ctx_);
    for (std::size_t i = 1; i < seqs.size(); ++i) {
        llama_memory_seq_cp(mem, lead, seqs[i].seq_id, 0,
                            static_cast<llama_pos>(shared));
    }
    for (auto& s : seqs) { s.pos = static_cast<int>(shared); }
    return true;
}

/**
 * @brief Prefill every request's suffix in one multi-seq batch (gh#98).
 *
 * Each sequence's suffix tokens are decoded at their real positions; only the
 * last token of each carries logits, recorded as that seq's first sample idx.
 * @return false when the batch decode failed.
 * @req REQ-INFER-018
 * @version 2.8.0
 */
bool LlamaCppBackend::prefill_batch_suffixes(
    std::vector<BatchSeq>& seqs,
    const std::vector<std::vector<llama_token>>& toks,
    std::size_t shared) {
    int total = 0;
    // shared <= shortest-1 < every t.size() by batch_shared_prefix_len, but
    // guard the unsigned subtraction defensively (a bad `shared` would else
    // underflow to a huge alloc).
    for (const auto& t : toks) {
        total += static_cast<int>(t.size() - std::min(shared, t.size()));
    }
    llama_batch batch = llama_batch_init(total, 0,
                                         static_cast<int32_t>(seqs.size()));
    int k = 0;
    for (std::size_t i = 0; i < seqs.size(); ++i) {
        int len = static_cast<int>(toks[i].size());
        for (int p = static_cast<int>(shared); p < len; ++p) {
            fill_batch_cell(batch, k, toks[i][p], p, seqs[i].seq_id,
                            p == len - 1);
            if (p == len - 1) { seqs[i].logits_idx = k; }
            ++k;
        }
        seqs[i].pos = len;
    }
    batch.n_tokens = k;
    last_prefill_tokens_ += k;
    bool ok = (llama_decode(ctx_, batch) == 0);
    llama_batch_free(batch);
    return ok;
}

/**
 * @brief Sample + accept + classify each still-active sequence (gh#98).
 * @req REQ-INFER-018
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
void LlamaCppBackend::sample_batch_active(std::vector<BatchSeq>& seqs) {
    for (auto& s : seqs) {
        if (!s.active) { continue; }
        // llama_sampler_sample() accepts the drawn token into the chain
        // internally (advancing grammar/penalties) — matching the single-seq
        // step_token path. A second accept would double-advance the grammar.
        llama_token tok = llama_sampler_sample(s.chain, ctx_, s.logits_idx);
        if (llama_vocab_is_eog(vocab_, tok)) {
            s.active = false;
            s.finish = "stop";
            continue;
        }
        s.out.push_back(tok);
        if (++s.n_gen == 1) { s.ttft_ms = ttft_elapsed(); }  // gh#261
        if (s.n_gen >= s.max_tokens) { s.active = false; s.finish = "length"; }
    }
}

/**
 * @brief Decode all sequences together until each finishes (gh#98).
 *
 * One `llama_decode` per step over the still-active sequences' just-sampled
 * tokens — the multi-seq throughput win. `last_gen_decode_calls_` counts the
 * decodes (≈ longest output), the observable that batching engaged (vs N·len
 * for a serial fallback).
 * @req REQ-INFER-018
 * @version 2.8.0
 */
void LlamaCppBackend::run_batch_gen_loop(
    std::vector<BatchSeq>& seqs, int max_steps, std::atomic<bool>& cancel) {
    llama_batch batch = llama_batch_init(static_cast<int32_t>(seqs.size()), 0,
                                         static_cast<int32_t>(seqs.size()));
    for (int step = 0; step < max_steps; ++step) {
        if (cancel.load(std::memory_order_acquire)) { break; }
        sample_batch_active(seqs);
        int k = 0;
        for (auto& s : seqs) {
            if (!s.active) { continue; }
            fill_batch_cell(batch, k, s.out.back(), s.pos, s.seq_id, true);
            s.logits_idx = k;
            ++s.pos;
            ++k;
        }
        if (k == 0) { break; }
        batch.n_tokens = k;
        ++last_gen_decode_calls_;
        if (llama_decode(ctx_, batch) != 0) { break; }
    }
    llama_batch_free(batch);
}

/**
 * @brief Detokenize each sequence into a GenerationResult (gh#98).
 * @return One GenerationResult per request, in request order.
 * @req REQ-INFER-018
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
std::vector<GenerationResult> LlamaCppBackend::build_batch_results(
    std::vector<BatchSeq>& seqs) {
    std::vector<GenerationResult> out;
    out.reserve(seqs.size());
    for (auto& s : seqs) {
        GenerationResult r;
        for (llama_token t : s.out) { r.content += detokenize(t); }
        r.token_count = s.n_gen;
        r.ttft_ms = s.ttft_ms;  // gh#261
        r.finish_reason = s.finish;
        out.push_back(std::move(r));
    }
    return out;
}

/**
 * @brief Release every batch sequence's temp seq_id (seq 0 excluded, gh#98).
 * @req REQ-INFER-018
 * @version 2.13.0
 */
void LlamaCppBackend::release_temp_seqs(std::vector<BatchSeq>& seqs) {
    // gh#158 (v2.13.0): arm 0 now holds a temp id too (it used to be hard
    // sequence 0, a session slot), so every arm is released — and each one's
    // cells are dropped, which is what replaces the whole-cache clear.
    auto* mem = ctx_ != nullptr ? llama_get_memory(ctx_) : nullptr;
    for (auto& s : seqs) {
        if (s.seq_id == 0) { continue; }
        if (mem != nullptr) { llama_memory_seq_rm(mem, s.seq_id, -1, -1); }
        release_temp_seq_id(s.seq_id);
    }
}

/**
 * @brief Run the gh#98 multi-seq batched decode (v2.8.0).
 *
 * Prefill shared once → seq_cp fan-out → batched suffix prefill → batched
 * generation loop (one decode/step over N sequences, each sampled under its
 * own grammar). `last_prefill_tokens_` holds `shared + Σ suffix` (prefix
 * prefilled once); `last_gen_decode_calls_` holds the batched step count.
 *
 * @return One GenerationResult per request, in request order.
 * @req REQ-INFER-018
 * @version 2.13.0
 */
std::vector<GenerationResult> LlamaCppBackend::run_batched_decode(
    const std::vector<std::vector<llama_token>>& toks,
    const std::vector<GenerationParams>& params,
    std::size_t shared,
    std::atomic<bool>& cancel)
{
    const std::size_t n = toks.size();
    std::vector<BatchSeq> seqs(n);
    if (!prepare_batch_seqs(seqs, params)) {
        release_temp_seqs(seqs);  // don't leak ids allocated before the failure
        return std::vector<GenerationResult>(
            n, batch_error_result("batch sampler init"));
    }
    int max_steps = 0;
    for (const auto& p : params) { max_steps = std::max(max_steps, p.max_tokens); }

    // gh#158 (v2.13.0): this used to open with
    // `llama_memory_clear(mem, true)` + `invalidate_all_resident_kv()` — the
    // WHOLE cache, so a batch on session A wiped session B's resident prefix
    // and B's next turn paid a silent cold prefill. The batch now owns only
    // its own temp sequences and drops exactly those in release_temp_seqs,
    // so no session slot is touched at either end.
    last_prefill_tokens_ = 0;
    last_gen_decode_calls_ = 0;

    bool ok = prefill_shared_and_fanout(seqs, toks[0], shared)
           && prefill_batch_suffixes(seqs, toks, shared);
    if (ok) { run_batch_gen_loop(seqs, max_steps, cancel); }

    auto out = ok ? build_batch_results(seqs)
                  : std::vector<GenerationResult>(
                        n, batch_error_result("batch prefill"));
    release_temp_seqs(seqs);
    logger->info("gh#98 batch: requests={} prefix.tokens_shared={} "
                 "prefix.tokens_saved={} total_prefill_tokens={} gen_decodes={}",
                 n, shared, shared * (n - 1), last_prefill_tokens_,
                 last_gen_decode_calls_);
    return out;
}

/**
 * @brief Same-prefix batch generation override (gh#98, v2.8.0).
 *
 * Tokenizes each request, computes the shared prefix, and takes the batch
 * fast-path when batch_is_viable (plain KV, real shared prefix, fits the seq
 * slots + decode batch); otherwise falls back to the serial base path. The
 * serial fallback is always correct — it is the unmodified single-request path
 * per request — so disjoint prompts, hybrid archs, and over-capacity batches
 * degrade gracefully with no regression.
 *
 * @param requests Per-request message lists.
 * @param params Per-request generation params.
 * @param cancel Cancel flag.
 * @return One result per request, in input order.
 * @req REQ-INFER-018
 * @version 2.8.0
 */
std::vector<GenerationResult> LlamaCppBackend::do_generate_batch(
    const std::vector<std::vector<Message>>& requests,
    const std::vector<GenerationParams>& params,
    std::atomic<bool>& cancel)
{
    const std::size_t n = requests.size();
    std::vector<std::vector<llama_token>> toks(n);
    for (std::size_t i = 0; i < n; ++i) {
        toks[i] = tokenize(render_prompt(requests[i], params[i]), true);
    }
    const std::size_t shared = batch_shared_prefix_len(toks);
    std::size_t total_suffix = 0;
    for (const auto& t : toks) { total_suffix += t.size() - shared; }

    const bool hybrid = is_hybrid_ || is_recurrent_;
    if (!batch_is_viable(n, config().n_parallel, shared, hybrid,
                         total_suffix, config().n_batch)) {
        return InferenceBackend::do_generate_batch(requests, params, cancel);
    }
    return run_batched_decode(toks, params, shared, cancel);
}

// ── Prompt cache helpers ───────────────────────────────────

/**
 * @brief Extract system prompt text from message list.
 * @param messages Conversation history.
 * @return System message content, empty if none found.
 * @utility
 * @version 1.8.3
 */
std::string LlamaCppBackend::extract_system_prompt(
    const std::vector<Message>& messages)
{
    for (const auto& msg : messages) {
        if (msg.role == "system") {
            return msg.content;
        }
    }
    return "";
}

/**
 * @brief Decode a token run into an explicit sequence at explicit positions.
 *
 * gh#144 (v2.12.0). `llama_batch_get_one` builds a batch with seq_id 0 and
 * AUTO-POSITIONS from the cache cursor, which is correct only while every
 * decode targets sequence 0. A session pool needs the same run decoded into
 * an arbitrary slot, so the batch has to be built by hand.
 *
 * The position arithmetic is the whole risk of this function. Positions must
 * continue THIS slot's sequence: `seq_pos_max(mem, slot) + 1 + i`. Getting it
 * wrong does not crash and does not fail a unit test — it writes KV cells at
 * the wrong positions and degrades output silently, which is why the
 * single-session path is asserted byte-identical by a model test rather than
 * trusted.
 *
 * `seq_pos_max` returns -1 for an empty sequence, so a cold slot starts at 0
 * exactly as the auto-positioning path did.
 *
 * @param tokens Full token sequence.
 * @param start_offset First index to decode.
 * @param slot Sequence slot to decode into.
 * @return true when every chunk decoded.
 * @utility
 * @version 2.12.0
 */
bool LlamaCppBackend::decode_tokens_into_slot(
    const std::vector<llama_token>& tokens, int start_offset, int slot)
{
    const int total = static_cast<int>(tokens.size());
    if (start_offset >= total) { return true; }

    auto* mem = llama_get_memory(ctx_);
    const auto seq = static_cast<llama_seq_id>(slot);
    // -1 on an empty sequence, so base is 0 for a cold slot.
    llama_pos base = llama_memory_seq_pos_max(mem, seq) + 1;

    const int n_batch = llama_n_batch(ctx_);
    const int n_remaining = total - start_offset;
    last_prefill_tokens_ += n_remaining;

    bool ok = true;
    for (int off = 0; off < n_remaining && ok; off += n_batch) {
        const int chunk = std::min(n_batch, n_remaining - off);
        llama_batch batch = llama_batch_init(chunk, 0, 1);
        batch.n_tokens = chunk;
        for (int k = 0; k < chunk; ++k) {
            fill_batch_cell(batch, k,
                            tokens[static_cast<std::size_t>(
                                start_offset + off + k)],
                            base + off + k, seq, /*want_logits=*/false);
        }
        // Each chunk's last token carries logits. llama_batch_get_one passes
        // logits = nullptr, which makes llama.cpp emit logits for the last
        // token of EACH decode call — so requesting them per chunk, not just
        // on the final one, keeps this byte-identical to the path it
        // replaces. Cheaper to compute a few unused logits than to differ
        // from a path whose divergence would be silent.
        batch.logits[chunk - 1] = 1;
        if (llama_decode(ctx_, batch) != 0) {
            logger->error("Decode chunk failed (slot={}, start={}, off={}, "
                          "chunk={})", slot, start_offset, off, chunk);
            ok = false;
        }
        llama_batch_free(batch);
    }
    return ok;
}

/**
 * @brief Decode remaining tokens starting at `start_offset`.
 *
 * Assumes `seq_pos_max(0) == start_offset - 1` so that
 * `llama_batch_get_one` auto-positions tokens at start_offset onward.
 *
 * @param tokens Full token sequence.
 * @param start_offset Index of the first token to decode.
 * @return true on success, false on decode failure.
 * @utility
 * @version 2.12.0
 */
bool LlamaCppBackend::decode_tokens_from(
    const std::vector<llama_token>& tokens, int start_offset)
{
    // gh#144 (v2.12.0): decode into whichever slot this generation is bound
    // to. active_slot_ is 0 unless a session pool is configured, so the
    // single-session path is unchanged.
    return decode_tokens_into_slot(tokens, start_offset, active_slot_);
}

/**
 * @brief Restore cached prefix KV and decode remaining tokens.
 *
 * After v2.0.6 the cached state contains ONLY the system prefix
 * (two-pass prefill saves at the prefix boundary, see
 * `prefill_and_cache_prefix`). Restore is therefore clean by
 * construction: `llama_state_seq_set_data` leaves seq 0 with exactly
 * `cached->token_count` positions filled, and `llama_batch_get_one`
 * auto-positions subsequent decodes at that boundary.
 *
 * @param cached Cache entry to restore from.
 * @param tokens Full token sequence.
 * @return true on success, false to fall back to full prefill.
 * @utility
 * @version 2.12.0
 */
bool LlamaCppBackend::restore_cached_prefix(
    const CacheEntry* cached,
    const std::vector<llama_token>& tokens)
{
    auto* mem = llama_get_memory(ctx_);
    const auto seq = static_cast<llama_seq_id>(active_slot_);

    // gh#144 (v2.12.0): restore into THIS session's sequence, and clear only
    // it. Both halves were wrong for a pool and the model test caught it:
    // the cached prefix landed in sequence 0 while the remainder decoded into
    // the caller's own slot, so every session except the one that happened to
    // own slot 0 attended to a fragment with no system prompt — and the
    // whole-context clear wiped the other sessions on the way past.
    if (residency_.slots() > 1) {
        llama_memory_seq_rm(mem, seq, -1, -1);
    } else {
        llama_memory_clear(mem, true);
    }

    size_t restored = llama_state_seq_set_data(
        ctx_, cached->data.data(), cached->data_size, seq);
    if (restored == 0) {
        logger->warn("KV state restore failed, falling back to full prefill");
        return false;
    }

    return decode_tokens_from(tokens, cached->token_count);
}

/**
 * @brief Capture seq 0 KV state and store under the given key.
 *
 * The caller is responsible for ensuring seq 0 currently contains
 * exactly `prefix_tokens` positions — this function trusts that
 * contract and serializes whatever is there.
 *
 * @param key Cache key for the prefix.
 * @param prefix_tokens Number of prefix tokens currently in seq 0.
 * @utility
 * @version 2.0.6
 */
void LlamaCppBackend::save_prefix_to_cache(
    const CacheKey& key, int prefix_tokens)
{
    size_t state_size = llama_state_seq_get_size(ctx_, 0);
    if (state_size == 0) {
        return;
    }

    std::vector<uint8_t> buf(state_size);
    size_t written = llama_state_seq_get_data(
        ctx_, buf.data(), buf.size(), 0);
    if (written > 0) {
        buf.resize(written);
        prompt_cache_->store(key, std::move(buf), prefix_tokens);
    }
}

/**
 * @brief Compute system prefix token count from messages.
 * @param messages Original message list.
 * @param params Generation params (for template).
 * @return Token count of the system prefix, 0 if no system message.
 * @utility
 * @version 1.8.3
 */
int LlamaCppBackend::compute_prefix_token_count(
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    std::vector<Message> sys_msgs;
    for (const auto& msg : messages) {
        if (msg.role == "system") {
            sys_msgs.push_back(msg);
        }
    }
    if (sys_msgs.empty()) {
        return 0;
    }

    std::string sys_prompt = apply_chat_template(sys_msgs, params);
    auto sys_tokens = tokenize(sys_prompt, true);
    return static_cast<int>(sys_tokens.size());
}

/**
 * @brief Prefill in two passes: prefix → save → remainder.
 *
 * The v2.0.6 correctness fix. `llama_state_seq_get_data` has no
 * range parameter, so any save captures whatever KV state happens
 * to be in seq 0 at save time. By prefilling ONLY the system prefix
 * first, saving, and then continuing with the rest of the prompt, we
 * guarantee the cache entry covers exactly `prefix_tokens` positions
 * — no residue from later conversation tokens can leak into a
 * subsequent delegation's cache hit.
 *
 * If `prefix_tokens` is 0 or >= total tokens, falls back to a plain
 * full prefill without caching (nothing meaningful to cache).
 *
 * @param tokens Full token sequence.
 * @param prefix_tokens System prefix token count.
 * @param key Cache key for the prefix.
 * @return true on success.
 * @utility
 * @version 2.0.6
 */
bool LlamaCppBackend::prefill_and_cache_prefix(
    const std::vector<llama_token>& tokens,
    int prefix_tokens,
    const CacheKey& key)
{
    int total = static_cast<int>(tokens.size());
    if (prefix_tokens <= 0 || prefix_tokens >= total) {
        return run_prefill(tokens);
    }

    // Pass 1: prefill only the prefix — `run_prefill` calls
    // llama_memory_clear, so seq 0 ends up holding exactly
    // prefix_tokens positions.
    std::vector<llama_token> prefix(
        tokens.begin(), tokens.begin() + prefix_tokens);
    if (!run_prefill(prefix)) {
        return false;
    }

    // Save now: state contains exactly the prefix.
    save_prefix_to_cache(key, prefix_tokens);

    // Pass 2: continue prefilling the remainder. No clear — decode
    // appends after the saved prefix positions.
    return decode_tokens_from(tokens, prefix_tokens);
}

/**
 * @brief Number of definitions in a staged MCP tool-list JSON array.
 * @param tools_json Staged tool JSON ("" when no tools are staged).
 * @return Element count; 0 when absent or malformed.
 * @utility
 * @version 2.13.0
 */
static int staged_tool_count(const std::string& tools_json) {
    if (tools_json.empty()) { return 0; }
    auto arr = nlohmann::json::parse(tools_json, nullptr, false);
    return arr.is_array() ? static_cast<int>(arr.size()) : 0;
}

/**
 * @brief Refuse this turn when its prompt cannot fit the tier context.
 *
 * See the header. The measurement is only taken on the refusal path — the
 * common case costs one integer comparison. `tool_tokens` and
 * `system_tokens` are tokenized from the STAGED JSON and the system
 * message rather than from the render, so they are attributions for the
 * operator, not an exact decomposition of `tokens`; the total and the
 * context_length are exact, and those are the two the decision rests on.
 *
 * @param tokens Rendered + tokenized prompt for this turn.
 * @param system_prompt System prompt text extracted from the messages.
 * @return true when the turn was refused (no decode may follow).
 * @req REQ-INFER-026
 * @version 2.13.0
 */
bool LlamaCppBackend::refuse_over_context(
    const std::vector<llama_token>& tokens,
    const std::string& system_prompt)
{
    ContextFit fit;
    fit.prompt_tokens = static_cast<int>(tokens.size());
    fit.context_length = config().context_length;
    if (!context_fit_overflows(fit)) {
        prefill_refusal_.clear();
        return false;
    }
    fit.tool_bytes = active_tools_json_.size();
    fit.tool_count = staged_tool_count(active_tools_json_);
    fit.tool_tokens =
        static_cast<int>(tokenize(active_tools_json_, false).size());
    fit.system_tokens =
        static_cast<int>(tokenize(system_prompt, false).size());
    prefill_refusal_ = context_overflow_message(fit);
    logger->error("{}", prefill_refusal_);
    return true;
}

/**
 * @brief Build the error result for a prefill that did not run.
 * @return GenerationResult carrying the typed refusal when one was
 *         recorded, else the generic decode failure.
 * @req REQ-INFER-026
 * @version 2.13.0
 */
GenerationResult LlamaCppBackend::prefill_error() const {
    GenerationResult r;
    r.finish_reason = "error";
    if (!prefill_refusal_.empty()) {
        r.error_code = ENTROPIC_ERROR_EVAL_CONTEXT_FULL;
        r.error_message = prefill_refusal_;
        return r;
    }
    r.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
    r.error_message = "Prefill decode failed";
    return r;
}

/**
 * @brief Run prefill with prompt cache integration (perf-instrumented wrapper).
 *
 * Resets the llama perf counters, dispatches to the cache-aware prefill
 * (prefill_dispatch), then captures this generation's prompt-eval token
 * count (gh#96). Thin wrapper so the dispatch body stays under the knots
 * SLOC gate.
 *
 * v2.13.0: the context-admission gate runs FIRST. Every text decode path
 * reaches this function directly after tokenizing its render, so this is
 * the earliest place that holds both the prompt size and the tier's
 * context_length — and the last place before a token is decoded.
 *
 * @param tokens Full token sequence.
 * @param system_prompt System prompt text for cache key.
 * @param messages Original messages (for prefix boundary).
 * @param params Generation parameters.
 * @return true on success; false on refusal or decode failure.
 * @utility
 * @version 2.13.0
 */
bool LlamaCppBackend::run_prefill_cached(
    const std::vector<llama_token>& tokens,
    const std::string& system_prompt,
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    // gh#96 (v2.7.5): count tokens actually pushed through llama_decode during
    // prefill this turn. run_prefill / decode_tokens_from accumulate into
    // last_prefill_tokens_; a prompt-cache HIT restores the system prefix
    // without a decode, so this counts the re-decoded post-system remainder —
    // the per-turn waste that climbs today and should collapse to the appended
    // delta once warm-keep reuse lands. (llama_perf n_p_eval proved unreliable
    // across the state-restore boundary, so we count the decodes directly.)
    last_prefill_tokens_ = 0;
    last_input_tokens_ = static_cast<int>(tokens.size());  // gh#97
    // v2.13.0: a prompt that cannot fit is refused HERE, before llama_decode
    // is called even once. Proceeding is what produced the release-gate
    // symptom: chunked decode failures every turn, a cache restore that
    // could not land, and an empty-turn allowance spent on a prompt no
    // retry could shrink.
    if (refuse_over_context(tokens, system_prompt)) {
        return false;
    }
    // A prefill without a context cannot succeed, and saying so is cheaper
    // than dereferencing null inside llama_get_memory further down. Both
    // branches below reach llama.cpp, so the check belongs here rather than
    // in either one. Production never arrives un-ACTIVE (the base class
    // gates generate()); this is what lets the CPU unit tier drive the
    // decode path at all.
    if (ctx_ == nullptr) {
        logger->error("Prefill requested with no context (not ACTIVE)");
        return false;
    }
    auto t_pre = entropic::log::now();
    bool ok;
    if (is_hybrid_ || is_recurrent_) {
        // gh#97 (v2.7.6): hybrid/recurrent (SSM) memory rejects the partial
        // seq_rm warm-keep needs (state can't be partially erased at the tail),
        // and the prompt-cache restore lands non-contiguous cells — both desync
        // KV positions (pos_max inflates → eventual decode slot-failure with the
        // cache mostly empty). Plain full prefill (clear + contiguous decode) is
        // the only correct path for these archs at this llama.cpp pin. Mirrors
        // the speculative-decoding guard. Forfeits the gh#96 reuse for them.
        ok = run_prefill(tokens);
        invalidate_resident_kv();
    } else {
        // gh#96 warm-keep: reuse the resident KV prefix + decode only the delta;
        // fall back to a cold prefill (clear + system-prefix cache) when reuse
        // is off, the prefix diverged, or the KV was mutated out-of-band.
        ok = try_warm_reuse(tokens);
        if (!ok) {
            ok = prefill_dispatch(tokens, system_prompt, messages, params);
            if (ok) {
                residency_.set_resident(active_slot_, tokens);
            } else {
                invalidate_resident_kv();
            }
        }
    }
    last_prefill_ms_ = entropic::log::elapsed_ms(t_pre, entropic::log::now());
    logger->info("Prefill (gh#96): {} tokens / {:.1f} ms decoded this turn",
                 last_prefill_tokens_, last_prefill_ms_);
    return ok;
}

/**
 * @brief Milliseconds since this generation started (gh#261, v2.15.0).
 *
 * The start is set where each generation path takes its t0, so a first
 * token's value is prefill plus the first sample: time to first token.
 *
 * @return Elapsed ms.
 * @utility
 * @version 2.15.0
 */
double LlamaCppBackend::ttft_elapsed() const {
    return entropic::log::elapsed_ms(ttft_t0_, entropic::log::now());
}

/**
 * @brief How many resident tokens this prompt may reuse, SWA-gated (v2.15.0).
 *
 * warm_keep_cut checks the matched prefix and occupancy; swa_reuse_ok then
 * refuses a cut whose attended positions the cache no longer holds
 * (llama.cpp's own server rule). Found through gh#254: a supersede stub
 * rewrites early history, the cut lands far before the tail, and Gemma 4's
 * windowed SWA layers had evicted those positions in the last prefill.
 *
 * @param tokens Incoming prompt.
 * @return The cut; 0 = cold prefill.
 * @utility
 * @version 2.15.0
 */
std::size_t LlamaCppBackend::reusable_cut(const std::vector<llama_token>& tokens) const {
    const auto seq = static_cast<llama_seq_id>(active_slot_);
    auto* mem = llama_get_memory(ctx_);
    const long pos_max = static_cast<long>(llama_memory_seq_pos_max(mem, seq));
    std::size_t cut = warm_keep_cut(residency_.resident(active_slot_), tokens, pos_max);
    const long pos_min = static_cast<long>(llama_memory_seq_pos_min(mem, seq));
    if (cut > 0 && !swa_reuse_ok(cut, pos_min, n_swa_reuse_)) {
        logger->info("Warm-keep: KV no longer holds what a reuse at {} attends to "
                     "(pos_min={}, n_swa={}); cold prefill", cut, pos_min, n_swa_reuse_);
        cut = 0;
    }
    return cut;
}

/**
 * @brief gh#96 (v2.7.5): incremental prefill against resident KV.
 *
 * See header. The seq_rm here operates on LIVE (never state-restored) KV
 * cells, so the partial-removal restriction noted in architecture decision
 * #35 (non-contiguous restored cells) does not apply. decode_tokens_from
 * auto-positions the delta at `cut` (same mechanism the cache-restore path
 * relies on). Occupancy is derived from llama_memory_seq_pos_max, never a
 * software counter — so an out-of-band wipe (multimodal / complete /
 * speculative) fails the warm_keep_cut occupancy gate and we fall back.
 * Per-turn cost shrinks from the whole post-system history to just the
 * appended delta.
 *
 * gh#144 (v2.12.0) CORRECTION. This comment also used to claim the same held
 * for "a different conversation interleaved on a shared backend". It does
 * not, and NEITHER stated branch fires. Two conversations on one handle share
 * a system prompt, so common_prefix_len is > 0 (the prefix scan yields 0 only
 * on divergence at token 0, i.e. a DIFFERENT system prompt), and the resident
 * conversation's own occupancy satisfies kv_pos_max + 1 >= common. So cut > 0,
 * the seq_rm below DESTROYS the other conversation's tail, and because this
 * function then returns true, prefill_dispatch never runs and the prompt cache
 * is skipped too — worse than the pre-gh#96 path.
 *
 * Latent while one shared conversation means one monotonically growing
 * history. Keying conversations per caller ACTIVATES it, which is why
 * residency must become per-sequence before keying ships.
 *
 * @param tokens Full incoming token sequence.
 * @return true if reuse handled the prefill; false to fall back (no KV change).
 * @utility
 *
 * v2.15.0: the cut comes from reusable_cut, which also refuses a reuse whose
 * positions a windowed SWA cache has already evicted.
 * @version 2.15.0
 */
bool LlamaCppBackend::try_warm_reuse(const std::vector<llama_token>& tokens) {
    if (!prompt_cache_config_.warm_keep || ctx_ == nullptr) {
        return false;
    }
    // gh#144 (v2.12.0): ask THIS session's slot what it holds. Against the
    // previous single shared vector, a second session sharing the system
    // prompt scored a non-zero common prefix and reused destructively.
    const int slot = active_slot_;
    auto* mem = llama_get_memory(ctx_);
    const std::size_t cut = reusable_cut(tokens);  // v2.15.0: SWA-gated
    if (cut == 0) {
        return false;  // nothing reusable — cold prefill
    }
    // Drop the divergent tail (and any prior generated tokens past `cut`),
    // then decode only the appended delta. A single exit (returns <= 3 gate):
    // success records the new resident set; failure invalidates and reports it.
    llama_memory_seq_rm(mem, static_cast<llama_seq_id>(slot),
                        static_cast<llama_pos>(cut), -1);
    bool ok = decode_tokens_from(tokens, static_cast<int>(cut));
    if (ok) {
        residency_.set_resident(slot, tokens);
        if (prompt_cache_config_.log_hits) {
            logger->info("Warm-keep: reused {} resident tokens, decoded {} "
                         "delta (of {} total)", cut, tokens.size() - cut,
                         tokens.size());
        }
    } else {
        invalidate_resident_kv();
    }
    return ok;
}

/**
 * @brief gh#96 (v2.7.5): drop the warm-keep resident-KV record.
 *
 * Out-of-line so the header carries no inline body here (an inline body in
 * this region makes the knots complexity counter attribute the whole
 * declaration run to the preceding declaration).
 * @utility
 * @utility
 * @version 2.12.0
 */
void LlamaCppBackend::invalidate_resident_kv() {
    // gh#144 (v2.12.0): only this session's slot. A caller that wiped the
    // WHOLE context must call invalidate_all_resident_kv() instead — believing
    // another slot is still resident after that is how a stale prefix gets
    // reused.
    residency_.invalidate(active_slot_);
}

/**
 * @brief Drop one session's resident KV and release its slot (gh#165).
 *
 * @param session_key Session whose KV to drop.
 * @req REQ-LOOP-010
 * @version 2.13.0
 */
void LlamaCppBackend::forget_session_kv(const std::string& session_key) {
    const int slot = residency_.forget_session(session_key);
    if (slot == kNoSessionSlot) { return; }
    if (ctx_ != nullptr) {
        llama_memory_seq_rm(llama_get_memory(ctx_),
                            static_cast<llama_seq_id>(slot), -1, -1);
    }
    logger->info("Session '{}' KV dropped from slot {} (context restored)",
                 session_key, slot);
}

/**
 * @brief Drop EVERY slot's warm-keep record (gh#144, v2.12.0).
 *
 * For the paths that still clear the whole context unconditionally
 * (llama_memory_clear(mem, true)). After one of those no slot holds what the
 * bookkeeping thinks it does.
 * @utility
 * @utility
 * @version 2.13.0
 */
void LlamaCppBackend::invalidate_all_resident_kv() {
    residency_.invalidate_all();
}

/**
 * @brief Cache-aware prefill dispatch (pre-v2.7.5 run_prefill_cached body).
 *
 * On cache hit: restore prefix KV and decode the remainder.
 * On cache miss: two-pass prefill (prefix → save → remainder) so the stored
 * cache entry contains prefix-only state. Extracted from run_prefill_cached
 * in v2.7.5 so the wrapper can own the gh#96 perf reset + capture.
 *
 * @param tokens Full token sequence.
 * @param system_prompt System prompt text for cache key.
 * @param messages Original messages (for prefix boundary).
 * @param params Generation parameters.
 * @return true on success.
 * @utility
 * @version 2.7.5
 */
bool LlamaCppBackend::prefill_dispatch(
    const std::vector<llama_token>& tokens,
    const std::string& system_prompt,
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    bool cache_enabled = prompt_cache_
        && prompt_cache_config_.enabled
        && !system_prompt.empty();

    if (!cache_enabled) {
        return run_prefill(tokens);
    }

    CacheKey key = PromptCache::make_key(
        system_prompt, config().path.string());
    const CacheEntry* cached = prompt_cache_->lookup(key);

    if (cached != nullptr) {
        if (prompt_cache_config_.log_hits) {
            logger->info("Prompt cache HIT: {} bytes, {} prefix tokens",
                         cached->data_size, cached->token_count);
        }
        if (restore_cached_prefix(cached, tokens)) {
            return true;
        }
        logger->warn("Cache restore failed, falling back to full prefill");
    } else if (prompt_cache_config_.log_hits) {
        logger->info("Prompt cache MISS: processing full prompt");
    }

    int prefix_tokens = compute_prefix_token_count(messages, params);
    return prefill_and_cache_prefix(tokens, prefix_tokens, key);
}

// ── Multimodal generation (v1.9.11 Phases 5–7 + v2.1.8) ────

namespace {

/**
 * @brief True when any message carries an IMAGE content part.
 * @return true when any message has an image part.
 * @req REQ-INFER-025
 * @version 2.1.8
 */
bool any_image_in(const std::vector<Message>& messages) {
    for (const auto& m : messages) {
        if (has_images(m.content_parts)) { return true; }
    }
    return false;
}

/**
 * @brief Strip image content_parts down to text-only (fallback path).
 *
 * Used when a non-vision model receives image content. Each message's
 * `content_parts` is replaced with `extract_text(parts)` so the
 * model sees the surrounding prose but no image references.
 *
 * @param messages Original messages.
 * @return New message vector with image parts removed.
 * @req REQ-INFER-025
 * @version 2.1.8
 */
std::vector<Message> strip_image_parts(
    const std::vector<Message>& messages) {
    std::vector<Message> out = messages;
    for (auto& m : out) {
        if (m.content_parts.empty()) { continue; }
        m.content = extract_text(m.content_parts);
        m.content_parts.clear();
    }
    return out;
}

/**
 * @brief Substitute IMAGE parts with the mtmd media marker.
 *
 * The marker (typically `<__media__>`) tells mtmd_tokenize where
 * to splice in the encoded image embeddings. Image bitmaps are
 * loaded via mtmd_helper_bitmap_init_from_file and accumulated into
 * `bitmaps_out` in part order.
 *
 * @param messages Original messages (with content_parts).
 * @param ctx Active mtmd context (used to load bitmaps).
 * @param bitmaps_out Accumulator for loaded bitmap pointers (caller
 *        owns; must mtmd_bitmap_free each on exit).
 * @return Messages with content flattened to marker-substituted text,
 *         or empty vector if any image fails to load.
 * @utility
 * @version 2.13.0
 */
std::vector<Message> substitute_image_markers(
    const std::vector<Message>& messages,
    ::mtmd_context* ctx,
    std::vector<::mtmd_bitmap*>& bitmaps_out) {
    std::vector<Message> out;
    out.reserve(messages.size());
    const std::string marker = mtmd_default_marker();
    for (const auto& m : messages) {
        Message copy;
        copy.role = m.role;
        if (m.content_parts.empty()) {
            copy.content = m.content;
            out.push_back(std::move(copy));
            continue;
        }
        std::string built;
        for (const auto& p : m.content_parts) {
            if (p.type != ContentPartType::IMAGE) {
                built += p.text;
                continue;
            }
            ::mtmd_bitmap* bm = nullptr;
            if (!p.image_path.empty()) {
                // b11009 added a trailing `mtmd_helper_init_opt` carrying
                // video decode params. `_default()` is the behaviour-
                // preserving value for a still image; the returned
                // wrapper's `video_ctx` is null on that path, so only
                // `.bitmap` needs owning.
                bm = mtmd_helper_bitmap_init_from_file(
                    ctx, p.image_path.c_str(), /*placeholder=*/false,
                    mtmd_helper_init_opt_default()).bitmap;
            }
            if (bm == nullptr) { return {}; }
            bitmaps_out.push_back(bm);
            built += marker;
        }
        copy.content = std::move(built);
        out.push_back(std::move(copy));
    }
    return out;
}

/**
 * @brief Log how many media markers survived the chat-template render.
 *
 * v2.14.6 gate: mtmd_tokenize reported 0 markers for 1 bitmap. This line
 * separates "the render dropped it" from "mtmd was not shown it".
 *
 * @param prompt Rendered prompt, logged in full.
 * @param images Bitmaps the prompt must carry markers for.
 * @utility
 * @version 2.14.6
 */
void log_rendered_markers(const std::string& prompt, size_t images) {
    const std::string marker = mtmd_default_marker();
    size_t markers = 0;
    for (auto pos = prompt.find(marker); pos != std::string::npos;
         pos = prompt.find(marker, pos + marker.size())) {
        ++markers;
    }
    logger->info("Multimodal render: {} marker(s) '{}' in the rendered prompt "
                 "for {} image(s); prompt: {}", markers, marker, images, prompt);
}

} // anonymous namespace

/**
 * @brief mtmd prefill helper (v2.1.8) — tokenize + eval chunks.
 *
 * Wraps mtmd_tokenize + mtmd_helper_eval_chunks. KV cache is cleared
 * first so prefill always starts at seq position 0. Bitmap ownership
 * stays with the caller (mtmd_tokenize borrows for the call).
 *
 * v2.14.6: the input text is built with designated initializers — the
 * positional form had silently become text_len=1 after a pin bump.
 *
 * @utility
 * @version 2.14.6
 */
entropic_error_t LlamaCppBackend::mtmd_prefill(
    const std::string& prompt,
    const std::vector<::mtmd_bitmap*>& bitmaps,
    std::string& err_msg)
{
    ++kv_full_clear_count_;  // gh#158: see kv_full_clear_count()
    llama_memory_clear(llama_get_memory(ctx_), true);
    // v2.14.6: designated, not positional. A pin bump inserted `text_len`
    // second, so the old `{text, true, true}` compiled as text_len=1 /
    // parse_special=false: mtmd tokenized ONE character, found no media
    // marker, and every image generate failed (rc=2). Naming the fields
    // turns the next layout change into a compile error.
    ::mtmd_input_text mt{.text = prompt.c_str(),
                         .text_len = prompt.size(),
                         .add_special = true,
                         .parse_special = true};
    auto* chunks = mtmd_input_chunks_init();
    std::vector<const ::mtmd_bitmap*> bm_cptrs(
        bitmaps.begin(), bitmaps.end());
    int32_t tok_rc = mtmd_tokenize(
        mtmd_ctx_, chunks, &mt, bm_cptrs.data(), bm_cptrs.size());
    if (tok_rc != 0) {
        mtmd_input_chunks_free(chunks);
        err_msg = "mtmd_tokenize failed (rc="
            + std::to_string(tok_rc) + ")";
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
    llama_pos new_n_past = 0;
    int32_t eval_rc = mtmd_helper_eval_chunks(
        mtmd_ctx_, ctx_, chunks, 0, 0,
        static_cast<int32_t>(config().n_batch),
        true, &new_n_past);
    mtmd_input_chunks_free(chunks);
    if (eval_rc != 0) {
        err_msg = "mtmd_helper_eval_chunks failed (rc="
            + std::to_string(eval_rc) + ")";
        return ENTROPIC_ERROR_GENERATE_FAILED;
    }
    logger->info("Multimodal prefill complete: n_past={}", new_n_past);
    return ENTROPIC_OK;
}

/**
 * @brief Shared sampling loop (v2.1.8).
 *
 * Operates on the already-positioned `ctx_` KV cache. Mirrors the
 * body of both text-only generation variants but factored out so
 * generate_multimodal can reuse it after mtmd_prefill.
 *
 * @param params Generation parameters (max_tokens, stop).
 * @param on_token Streaming callback (empty for buffered).
 * @param cancel Cancel flag, polled per iteration; nullptr means never.
 * @param t0 Start timestamp used to stamp timings on the result.
 * @return GenerationResult; finish_reason "cancelled" with
 *         ENTROPIC_ERROR_CANCELLED when the flag was observed set.
 * @req REQ-INFER-005
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::run_sampling_loop(
    const GenerationParams& params,
    std::function<void(std::string_view token)> on_token,
    std::atomic<bool>* cancel,
    const std::chrono::steady_clock::time_point& t0)
{
    GenerationResult result;
    // v2.3.10: Sampler seam.
    auto sampler = create_sampler(params);
    if (!sampler) {
        result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        result.error_message = "Sampler factory not initialized";
        result.finish_reason = "error";
        finalize_result(result, t0);
        return result;
    }
    std::string generated;
    int n_generated = 0;
    const auto stop = effective_stop(params);  // gh#105: per-call sequential marker
    while (n_generated < params.max_tokens) {
        if (cancel != nullptr
                && cancel->load(std::memory_order_acquire)) {
            result.finish_reason = "cancelled";
            result.error_code = ENTROPIC_ERROR_CANCELLED;
            break;
        }
        auto status = step_token(
            *sampler, generated, on_token, stop);
        if (status == "continue") {
            if (++n_generated == 1) { result.ttft_ms = ttft_elapsed(); }  // gh#261
            continue;
        }
        result.finish_reason = (status == "error") ? "error" : "stop";
        if (status == "error") {
            result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        }
        break;
    }
    finalize_generation(result, generated, n_generated, params, t0,
                        last_prefill_tokens_);
    return result;
}

/**
 * @brief Multimodal generation core (v2.1.8, gh#37 / v1.9.11 Phase 6).
 *
 * The mtmd prefill mutates seq 0 out of band, so the warm-keep resident
 * record is invalidated before it runs.
 *
 * @param messages Conversation history carrying image content parts.
 * @param params Generation parameters.
 * @param on_token Per-token callback (may be empty).
 * @param cancel Cancel flag, polled per token; nullptr means never.
 * @return GenerationResult; ENTROPIC_ERROR_IMAGE_LOAD_FAILED when a bitmap
 *         could not be built, or the prefill's own error code.
 * @req REQ-INFER-025
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::generate_multimodal(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::function<void(std::string_view token)> on_token,
    std::atomic<bool>* cancel)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    invalidate_all_resident_kv();  // gh#96: mtmd_prefill mutates seq 0 out-of-band
    std::vector<::mtmd_bitmap*> bitmaps;
    auto marked = substitute_image_markers(
        messages, mtmd_ctx_, bitmaps);
    if (marked.empty()) {
        for (auto* b : bitmaps) { mtmd_bitmap_free(b); }
        GenerationResult err;
        err.error_code = ENTROPIC_ERROR_IMAGE_LOAD_FAILED;
        err.error_message =
            "mtmd_helper_bitmap_init_from_file failed";
        return err;
    }
    auto prompt = render_prompt(marked, params);
    logger->info("Multimodal generate: {} images, prompt={} chars, max_tokens={}",
                 bitmaps.size(), prompt.size(), params.max_tokens);
    log_rendered_markers(prompt, bitmaps.size());
    std::string prefill_err;
    auto rc = mtmd_prefill(prompt, bitmaps, prefill_err);
    for (auto* b : bitmaps) { mtmd_bitmap_free(b); }
    if (rc != ENTROPIC_OK) {
        GenerationResult err;
        err.error_code = rc;
        err.error_message = std::move(prefill_err);
        return err;
    }
    return run_sampling_loop(params, on_token, cancel, t0);
}

// ── Generation entry points ────────────────────────────────

/**
 * @brief Bind this generation to its session's sequence slot (gh#144).
 *
 * Resolves the caller-supplied key to a llama sequence and, when the pool is
 * full, evicts the least recently used session's KV to make room. Eviction
 * drops KV ONLY — the engine still holds that session's message history,
 * which is authoritative and re-prefillable, so its next turn costs a cold
 * prefill. That is exactly what every turn costs today.
 *
 * An empty key resolves to slot 0, so a caller that never names a session is
 * bit-identical to pre-v2.12.0.
 *
 * @param params Generation parameters carrying the session key.
 * @utility
 * @version 2.12.0
 */
void LlamaCppBackend::bind_session_slot(const GenerationParams& params) {
    const int pool = derive_pool_geometry(config()).n_seq_max;
    if (residency_.slots() != pool) {
        residency_ = SessionResidency<llama_token>(pool);
    }
    if (pool <= 1) {
        active_slot_ = 0;
        return;
    }
    std::string evicted;
    active_slot_ = residency_.acquire(params.session_key, &evicted);
    if (!evicted.empty() && ctx_ != nullptr) {
        // The slot is being reused, so the departing session's cells must go
        // with it — otherwise the incoming session inherits a prefix that
        // matches nothing it will send.
        llama_memory_seq_rm(llama_get_memory(ctx_),
                            static_cast<llama_seq_id>(active_slot_), -1, -1);
        residency_.invalidate(active_slot_);
        logger->info("Session pool: evicted '{}' from slot {} for '{}'",
                     evicted, active_slot_, params.session_key);
    }
}

/**
 * @brief Generate a complete response using chat template.
 *
 * v2.1.8 (gh#37 / v1.9.11 Phases 5–7): dispatches to
 * generate_multimodal() when any message carries IMAGE
 * content_parts AND the backend has vision (mmproj loaded). When
 * images arrive but vision is not available, image parts are
 * stripped with a warning and generation proceeds text-only.
 *
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @return GenerationResult.
 * @req REQ-INFER-004
 * @version 2.12.0
 */
GenerationResult LlamaCppBackend::do_generate(
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    // gh#144 (v2.12.0): every generate path goes through here, so this is the
    // one place a session has to be bound to a sequence.
    bind_session_slot(params);
    if (!any_image_in(messages)) {
        return do_generate_text_only(messages, params);
    }
    if (has_vision_ && mtmd_ctx_ != nullptr) {
        return generate_multimodal(messages, params, nullptr, nullptr);
    }
    logger->warn("Image content present but model has no vision "
                 "capability — stripping image parts");
    return do_generate_text_only(strip_image_parts(messages), params);
}

/**
 * @brief Text-only generate body (v2.1.8, extracted for knots SLOC).
 * @return The generation result.
 * @req REQ-INFER-004
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::do_generate_text_only(
    const std::vector<Message>& messages,
    const GenerationParams& params)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    std::string prompt = render_prompt(messages, params);
    auto tokens = tokenize(prompt, true);
    std::string sys = extract_system_prompt(messages);

    logger->info("Generate: {} input tokens, max_tokens={}",
              tokens.size(), params.max_tokens);
    log_sampler_config(params);

    // v2.3.10: Sampler seam.
    auto sampler = create_sampler(params);
    if (!sampler) { return sampler_init_error(t0); }

    if (!run_prefill_cached(tokens, sys, messages, params)) {
        return prefill_error();
    }

    GenerationResult result;
    std::string generated;
    int n_generated = 0;
    std::function<void(std::string_view)> no_cb = nullptr;
    const auto stop = effective_stop(params);  // gh#105: per-call sequential marker

    while (n_generated < params.max_tokens) {
        auto status = step_token(
            *sampler, generated, no_cb, stop);
        if (status == "continue") {
            if (++n_generated == 1) { result.ttft_ms = ttft_elapsed(); }  // gh#261
        }
        else {
            result.finish_reason =
                (status == "error") ? "error" : "stop";
            if (status == "error") {
                result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
            }
            break;
        }
    }

    finalize_generation(result, generated, n_generated, params, t0,
                        last_prefill_tokens_);
    return result;
}

/**
 * @brief Batch generate dispatch with cancel support (gh#81, v2.4.2).
 *
 * Vision branch falls through to the streaming multimodal kernel with
 * a null on_token (it already polls cancel). Text-only branch goes
 * through `do_generate_text_only(messages, params, cancel)`.
 *
 * @return The generation result.
 * @req REQ-INFER-004
 * @version 2.4.2
 */
GenerationResult LlamaCppBackend::do_generate(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::atomic<bool>& cancel)
{
    if (!any_image_in(messages)) {
        return do_generate_text_only(messages, params, cancel);
    }
    if (has_vision_ && mtmd_ctx_ != nullptr) {
        return generate_multimodal(messages, params, nullptr, &cancel);
    }
    logger->warn("Image content present but model has no vision "
                 "capability — stripping image parts");
    return do_generate_text_only(strip_image_parts(messages), params, cancel);
}

/**
 * @brief Text-only batch generate with per-token cancel poll (gh#81, v2.4.2).
 *
 * Identical to the no-cancel overload above except for the cancel
 * poll inside the decode loop. See its docs for the prefill / sampler
 * contract.
 *
 * gh#81 (v2.4.2) added this overload because the non-streaming path
 * previously ran to max_tokens with no way to honour an interrupt —
 * measured at roughly 60s of lag on a 13B model at default max_tokens.
 *
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @param cancel Cancel flag, polled once per decoded token.
 * @return GenerationResult; finish_reason "cancelled" with
 *         ENTROPIC_ERROR_CANCELLED when the flag was observed set.
 * @req REQ-INFER-005
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::do_generate_text_only(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::atomic<bool>& cancel)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    std::string prompt = render_prompt(messages, params);
    auto tokens = tokenize(prompt, true);
    std::string sys = extract_system_prompt(messages);

    logger->info("Generate (cancellable): {} input tokens, max_tokens={}",
              tokens.size(), params.max_tokens);
    log_sampler_config(params);

    auto sampler = create_sampler(params);
    if (!sampler) { return sampler_init_error(t0); }

    if (!run_prefill_cached(tokens, sys, messages, params)) {
        return prefill_error();
    }

    GenerationResult result;
    std::string generated;
    int n_generated = 0;
    std::function<void(std::string_view)> no_cb = nullptr;

    const auto stop = effective_stop(params);  // gh#105: per-call sequential marker
    while (n_generated < params.max_tokens) {
        if (cancel.load(std::memory_order_acquire)) {
            result.finish_reason = "cancelled";
            result.error_code = ENTROPIC_ERROR_CANCELLED;
            break;
        }
        auto status = step_token(
            *sampler, generated, no_cb, stop);
        if (status == "continue") {
            if (++n_generated == 1) { result.ttft_ms = ttft_elapsed(); }  // gh#261
        }
        else {
            result.finish_reason =
                (status == "error") ? "error" : "stop";
            if (status == "error") {
                result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
            }
            break;
        }
    }

    finalize_generation(result, generated, n_generated, params, t0,
                        last_prefill_tokens_);
    return result;
}

/**
 * @brief Streaming generation with per-token callback.
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @param on_token Per-token callback.
 * @param cancel Atomic cancel flag.
 * @return GenerationResult.
 * @req REQ-INFER-004
 * @version 2.1.8
 */
GenerationResult LlamaCppBackend::do_generate_streaming(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::function<void(std::string_view token)> on_token,
    std::atomic<bool>& cancel)
{
    if (!any_image_in(messages)) {
        return do_generate_streaming_text_only(
            messages, params, on_token, cancel);
    }
    if (has_vision_ && mtmd_ctx_ != nullptr) {
        return generate_multimodal(messages, params, on_token, &cancel);
    }
    logger->warn("Image content present but model has no vision "
                 "capability — stripping image parts");
    return do_generate_streaming_text_only(
        strip_image_parts(messages), params, on_token, cancel);
}

/**
 * @brief Text-only streaming body (v2.1.8, extracted for knots SLOC).
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @param on_token Per-token callback.
 * @param cancel Cancel flag, polled once per decoded token.
 * @return GenerationResult; finish_reason "cancelled" with
 *         ENTROPIC_ERROR_CANCELLED when the flag was observed set.
 * @req REQ-INFER-005
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::do_generate_streaming_text_only(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::function<void(std::string_view token)> on_token,
    std::atomic<bool>& cancel)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    auto prompt = render_prompt(messages, params);
    auto tokens = tokenize(prompt, true);
    auto sys = extract_system_prompt(messages);
    logger->info("Stream: {} input tokens, max_tokens={}",
              tokens.size(), params.max_tokens);
    log_sampler_config(params);

    // v2.3.10: Sampler seam.
    auto sampler = create_sampler(params);
    if (!sampler) { return sampler_init_error(t0); }
    if (!run_prefill_cached(tokens, sys, messages, params)) {
        return prefill_error();
    }
    GenerationResult result;
    std::string generated;
    int n_generated = 0;
    const auto stop = effective_stop(params);  // gh#105: per-call sequential marker
    while (n_generated < params.max_tokens) {
        if (cancel.load(std::memory_order_acquire)) {
            result.finish_reason = "cancelled";
            result.error_code = ENTROPIC_ERROR_CANCELLED;
            break;
        }
        auto status = step_token(
            *sampler, generated, on_token, stop);
        if (status == "continue") {
            if (++n_generated == 1) { result.ttft_ms = ttft_elapsed(); }  // gh#261
        }
        else {
            result.finish_reason =
                (status == "error") ? "error" : "stop";
            if (status == "error") {
                result.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
            }
            break;
        }
    }
    finalize_generation(result, generated, n_generated, params, t0,
                        last_prefill_tokens_);
    return result;
}

/**
 * @brief Abstract speculative entry point.
 *
 * LlamaCppBackend requires an explicit draft handle, so the abstract
 * single-backend variant returns NOT_SUPPORTED. The orchestrator
 * dynamic_casts both target and draft and calls
 * `generate_speculative_with_draft` directly. (v2.1.11, gh#36)
 *
 * @return GenerationResult with NOT_SUPPORTED.
 * @req REQ-INFER-016
 * @version 2.1.11 [reviewed]
 */
GenerationResult LlamaCppBackend::do_generate_speculative(
    const std::vector<Message>& /*messages*/,
    const GenerationParams& /*params*/,
    std::function<void(std::string_view)> /*on_token*/,
    std::atomic<bool>& /*cancel*/)
{
    GenerationResult result;
    result.error_code = ENTROPIC_ERROR_NOT_SUPPORTED;
    result.error_message =
        "LlamaCppBackend speculative requires an explicit draft "
        "backend handle — orchestrator dispatches via "
        "generate_speculative_with_draft";
    result.finish_reason = "error";
    return result;
}

namespace {

/**
 * @brief Resolve which grammar constrains this decode and apply it.
 *
 * Extracted from to_common_sampling to keep that function inside the knots
 * SLOC/ABC gate once gh#138 added the tool-grammar observables.
 *
 * @param cps Sampling params (mutated).
 * @param params Incoming generation params (carries a request grammar).
 * @param tool The staged tool-call grammar: GBNF, lazy flag, render
 *        prefill (required by the TOOL_CALLS type) and, gh#241, the
 *        triggers a lazy grammar arms on.
 * @req REQ-INFER-008
 * @version 2.14.8
 * @utility
 */
static void apply_grammar_source(
    common_params_sampling& cps,
    const GenerationParams& params,
    const ToolCallGrammar& tool) {
    const std::string& tool_grammar = tool.gbnf;
    // gh#108 (v2.10.0): propagate GBNF grammar to the MTP sampler chain so
    // grammar-constrained tiers are correctly enforced under speculative.mtp.
    //
    // gh#134 (v2.10.4): a SECOND grammar source now reaches here — the
    // tool-call GBNF common_chat_templates_apply derives from the staged tool
    // schemas, which was previously discarded at the render. Precedence is
    // fail-loud rather than a silent pick: an explicit request grammar
    // alongside a tool-derived one is a config error, because the two
    // constrain the output to different languages and quietly honouring one
    // would make the other's absence undiagnosable.
    if (grammar_sources_collide(params.grammar, tool_grammar)) {
        logger->error(
            "Both a request grammar and a tool-call grammar are active. These "
            "constrain decoding to different languages and cannot compose; the "
            "request grammar is being used and the staged tools will NOT be "
            "structurally enforced. Drop one: clear params.grammar to let the "
            "tool schemas constrain, or unstage tools to use your grammar.");
    }
    const auto source = resolve_grammar_source(params.grammar, tool_grammar);
    // gh#154: ask the predicate, not the enum value. `tier` is a
    // request-side source that differs only in REPORTING, and comparing
    // against `request` alone would silently stop applying it.
    if (is_request_grammar(source)) {
        cps.grammar = common_grammar(COMMON_GRAMMAR_TYPE_USER, params.grammar);
    } else if (source == GrammarSource::tool_call) {
        // TOOL_CALLS, not USER: common_grammar_needs_prefill() is true for this
        // type, so the sampler prefills generation_prompt into the grammar —
        // required because the model's output starts mid-template. The USER
        // type skips prefill and the grammar would reject from token one.
        cps.grammar = common_grammar(COMMON_GRAMMAR_TYPE_TOOL_CALLS,
                                     tool_grammar);
        cps.grammar_lazy = tool.lazy;
        // gh#241 (v2.14.8): the triggers a lazy grammar arms on. Without them
        // common_sampler built a lazy grammar that could never bind.
        cps.grammar_triggers = to_common_triggers(tool.trigger_patterns,
                                                  tool.trigger_tokens);
        // REQUIRED, not optional: common_sampler_init only prefills when
        // generation_prompt is non-empty (sampling.cpp:268, :285). Without it
        // the grammar sampler never accepts the tokens the chat template
        // already placed in the prompt, so it starts mid-rule and rejects the
        // very first sampled token — surfacing as GENERATE_FAILED with empty
        // content rather than as a grammar error. Measured exactly that on
        // gemma4 before this line existed.
        cps.generation_prompt = tool.generation_prompt;
        // gh#138: the ONLY observable that the tool-call grammar is in force.
        // The orchestration line reports params.grammar, which is the REQUEST
        // grammar — it prints "unconstrained" even when this grammar is
        // active, so a consumer reading logs cannot tell the difference
        // between "tool grammar applied" and "nothing constrained the
        // decode". INFO, not DEBUG: this is the diagnostic that would have
        // answered gh#138 from the reporter's own logs.
        logger->info(
            "Tool-call grammar applied: {} bytes, lazy={}, prefill={} bytes",
            tool_grammar.size(), tool.lazy, tool.generation_prompt.size());
    } else if (!tool_grammar.empty()) {
        // Tools were staged and a grammar derived, but the request grammar
        // won the precedence rule — say so rather than letting the tool
        // grammar vanish silently.
        logger->warn(
            "Tool-call grammar ({} bytes) NOT applied — an explicit request "
            "grammar takes precedence. Tool calls are not structurally "
            "enforced this turn.",
            tool_grammar.size());
    }
}

/**
 * @brief Map entropic GenerationParams → common_params_sampling.
 *
 * The speculative path uses common_sampler (not llama_sampler) so it
 * can call common_sampler_sample_and_accept_n. Sampler config flows
 * through entropic's GenerationParams.
 *
 * The chain this produces must mirror the plain path's stage order and
 * gating exactly (LlamaCppSamplerFactory::create), or speculative output
 * stops being distribution-identical to plain decode. It is also the
 * speculative half of grammar-source resolution: request beats tool-call,
 * a collision is logged at ERROR here rather than silently resolved, and
 * the tool-call grammar is applied as COMMON_GRAMMAR_TYPE_TOOL_CALLS with
 * generation_prompt prefilled — never as _USER.
 *
 * @param params Entropic generation params.
 * @param tool Staged tool-call grammar ("" gbnf when none), with its lazy
 *        flag, render prefill and triggers (gh#241).
 * @return Populated common_params_sampling carrying the winning grammar (if
 *         any) plus every sampler knob, gated so defaults leave the chain
 *         shape unchanged.
 * @req REQ-INFER-006
 * @req REQ-INFER-008
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 * @version 2.14.8
 */
common_params_sampling to_common_sampling(
    const GenerationParams& params,
    const ToolCallGrammar& tool) {
    common_params_sampling cps;
    cps.temp = params.temperature;
    apply_grammar_source(cps, params, tool);
    cps.top_k = params.top_k;
    cps.top_p = params.top_p;
    cps.penalty_repeat = params.repeat_penalty;
    // gh#23 MVP items 2 + 3 (v2.3.14 + v2.3.15): wire presence +
    // frequency penalty into common-sampling. Counterparts of the
    // 3rd + 4th args to `llama_sampler_init_penalties` in the plain
    // decode path. Default 0.0f on both preserves bit-for-bit
    // speculative output.
    cps.penalty_freq    = params.frequency_penalty;
    cps.penalty_present = params.presence_penalty;
    // gh#23 MVP item 4 (v2.3.16): forward logit_bias to common-sampling.
    // Empty (default) leaves the speculative chain bit-for-bit
    // identical to pre-v2.3.16.
    for (auto& [tok, val] : params.logit_bias) {
        cps.logit_bias.push_back({tok, val});
    }
    if (params.seed >= 0) {
        cps.seed = static_cast<uint32_t>(params.seed);
    }
    cps.no_perf = true;
    // Mirror entropic's standard sampler chain ordering so the
    // speculative path produces output bit-identical to plain decode
    // (the v2.1.11 correctness contract). Entropic's `create_sampler`
    // builds: penalties → top_k → top_p → min_p → temperature → dist,
    // AND SKIPS the temperature sampler when temp == 0 (greedy mode).
    // common_sampler appends an extended-temperature sampler that
    // differs subtly from "no temp at all" — we omit it for temp=0
    // to match entropic exactly. min_p (v2.3.10, gh#23) appended only
    // when caller opted in (params.min_p > 0); 0.0 preserves the
    // pre-v2.3.10 chain shape bit-for-bit. Other extended filters
    // (top_n_sigma, dry, xtc, typical_p) remain stripped.
    cps.samplers = {COMMON_SAMPLER_TYPE_PENALTIES,
                    COMMON_SAMPLER_TYPE_TOP_K,
                    COMMON_SAMPLER_TYPE_TOP_P};
    if (params.min_p > 0.0f) {
        cps.samplers.push_back(COMMON_SAMPLER_TYPE_MIN_P);
    }
    if (params.temperature > 0.0f) {
        cps.samplers.push_back(COMMON_SAMPLER_TYPE_TEMPERATURE);
    }
    cps.min_p = params.min_p;
    cps.dry_multiplier = 0.0f;
    cps.top_n_sigma = -1.0f;
    return cps;
}

/**
 * @brief Prefill a context with all but the last token of `tokens`.
 *
 * Used by the speculative kernel: the target and draft both need
 * `n_past = inp.size() - 1` before the speculation loop, so the loop
 * can build a batch starting with `id_last` (the trailing input
 * token) followed by drafted tokens.
 *
 * Chunks by `llama_n_batch(ctx)` to handle long prompts.
 *
 * @param ctx llama_context to prefill.
 * @param tokens Full input token sequence.
 * @return true on success, false on llama_decode failure.
 * @req REQ-INFER-016
 * @version 2.1.11
 */
bool spec_prefill_minus_last(
    llama_context* ctx, const std::vector<llama_token>& tokens) {
    int total = static_cast<int>(tokens.size()) - 1;
    if (total <= 0) { return true; }
    int n_batch = llama_n_batch(ctx);
    for (int off = 0; off < total; off += n_batch) {
        int chunk = std::min(n_batch, total - off);
        llama_batch batch = llama_batch_get_one(
            const_cast<llama_token*>(tokens.data()) + off, chunk);
        if (llama_decode(ctx, batch) != 0) { return false; }
    }
    return true;
}

/**
 * @brief Build an error result for kernel-level failures.
 *
 * v2.11.0: this now LOGS. It previously packed the message into the result and
 * returned, so a speculative failure was invisible in the logs — the caller got
 * finish=error with empty content and nothing anywhere said why. Found while
 * diagnosing an MTP config that failed every turn with LOAD_FAILED and produced
 * not one line of explanation. A typed error the operator cannot see is only
 * half of failing loudly.
 *
 * @param code Error code for the result.
 * @param msg Human-readable cause; logged and returned.
 * @return The populated error result.
 * @utility
 * @version 2.11.0
 */
GenerationResult spec_error(entropic_error_t code, std::string msg) {
    logger->error("Speculative decode failed ({}): {}",
                  entropic_error_name(code), msg);
    GenerationResult r;
    r.error_code = code;
    r.error_message = std::move(msg);
    r.finish_reason = "error";
    return r;
}

} // anonymous namespace

/**
 * @brief Bundles per-kernel-run mutable state to keep the loop body
 *        focused on its responsibility (knots: cognitive ≤ 15, ≤ 3
 *        returns).
 * @utility
 * @version 2.1.11
 */
struct SpeculativeRunState {
    common_speculative* spec = nullptr;
    common_sampler* smpl = nullptr;
    llama_context* ctx_tgt = nullptr;
    llama_context* ctx_dft = nullptr;
    // v2.15.0 (llama.cpp f6d944f6d): common_speculative_process takes a
    // common_batch; the old llama_batch helpers are gone.
    common_batch batch_tgt;
    bool batch_initialized = false;
    llama_seq_id seq_id = 0;
    int n_past = 0;
    llama_token id_last = 0;
    std::vector<llama_token> prompt_tgt;
    std::vector<llama_token> draft;
    std::string generated;
    std::vector<std::string> stop;  ///< gh#108: stop seqs (effective_stop); empty for gh#36
    int n_generated = 0;
    /// gh#261 (v2.15.0): when the first token was accepted (epoch = none).
    std::chrono::steady_clock::time_point first_token_at{};
    /// gh#144 (v2.12.0): prompt tokens actually pushed through llama_decode
    /// during this run's prefill. The MTP path counted NOTHING, so
    /// last_prefill_tokens() read 0 for every MTP turn and there was no way
    /// to measure whether a prefix was reused or re-decoded. Instrument
    /// before optimising.
    int n_prefilled = 0;
    int n_drafted = 0;
    int n_accepted = 0;
    bool has_eos = false;
    std::string finish_reason;
    entropic_error_t error_code = ENTROPIC_OK;
    std::string error_message;

    // ── Checkpoint state (v2.1.11) ──────────────────────────
    // Activated when either context reports FULL-only seq_rm
    // (no partial removal). The kernel saves+restores draft/target
    // state across each speculative round so the underlying
    // memory module never sees an attempted partial removal.
    // Mirrors the use_ckpt_tgt / use_ckpt_dft flow in upstream's
    // speculative-simple example.
    bool use_ckpt_tgt = false;
    bool use_ckpt_dft = false;
    common_prompt_checkpoint ckpt;
};

/**
 * @brief Free everything allocated by the kernel.
 * @param state Kernel state.
 * @utility
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
static void spec_cleanup(SpeculativeRunState& state) {
    if (state.spec) { common_speculative_free(state.spec); }
    if (state.smpl) { common_sampler_free(state.smpl); }
    state.batch_initialized = false;  // common_batch frees itself (RAII)
}

/**
 * @brief Build the target batch [id_last, draft0, ..., draftN-1].
 * @param state Kernel state.
 * @req REQ-INFER-016
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
static void spec_build_batch(SpeculativeRunState& state) {
    state.batch_tgt.clear();
    state.batch_tgt.add(state.id_last, state.n_past, state.seq_id, true);
    int pos = state.n_past + 1;
    for (auto draft_token : state.draft) {
        state.batch_tgt.add(draft_token, pos, state.seq_id, true);
        ++pos;
    }
}

/**
 * @brief Decode the speculative batch on both contexts. Populates
 *        state.error_* on failure.
 * @return true on success, false on decode failure.
 * @req REQ-INFER-016
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
static bool spec_decode_both(SpeculativeRunState& state) {
    spec_build_batch(state);
    int rc_tgt = llama_process(state.ctx_tgt, LLAMA_PROCESS_TYPE_DECODE,
                               state.batch_tgt.get());
    if (rc_tgt != 0) {
        logger->error("Speculative target decode failed: rc={}, "
                      "n_past={}, draft_size={}",
                      rc_tgt, state.n_past, state.draft.size());
        state.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        state.error_message = "target llama_decode failed";
        state.finish_reason = "error";
        return false;
    }
    int rc_dft = llama_process(state.ctx_dft, LLAMA_PROCESS_TYPE_DECODE,
                               state.batch_tgt.get());
    if (rc_dft != 0) {
        logger->error("Speculative draft decode failed: rc={}, "
                      "n_past={}, draft_size={}",
                      rc_dft, state.n_past, state.draft.size());
        state.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        state.error_message = "draft llama_decode failed";
        state.finish_reason = "error";
        return false;
    }
    return true;
}

/**
 * @brief Trigger draft generation via common_speculative_draft.
 * @return Number of draft tokens proposed.
 * @req REQ-INFER-016
 * @version 2.13.0
 */
static int spec_run_draft(SpeculativeRunState& state) {
    auto& dp = common_speculative_get_draft_params(
        state.spec, state.seq_id);
    dp.drafting = true;
    dp.n_max = -1;
    dp.pos0 = state.n_past;   // b11009 renamed n_past -> pos0 (same meaning)
    dp.id_last = state.id_last;
    dp.prompt = &state.prompt_tgt;
    dp.result = &state.draft;
    common_speculative_draft(state.spec);
    return static_cast<int>(state.draft.size());
}

/**
 * @brief Emit on_token for one accepted id, updating state and
 *        returning a stop signal when terminating conditions apply.
 *
 * Outcomes:
 *  - "" continue;
 *  - "eos"     hit end-of-generation token (sets finish_reason="stop")
 *  - "length"  reached max_tokens
 *  - "cancel"  cancel flag set (sets error_code=CANCELLED)
 *
 * @return The stop signal: "" to continue, or eos, stop, length or cancel.
 * @req REQ-INFER-016
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
static std::string spec_emit_token(
    SpeculativeRunState& state, llama_token id,
    const llama_vocab* vocab, int max_tokens,
    std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel)
{
    std::string signal;
    state.prompt_tgt.push_back(state.id_last);
    state.id_last = id;
    if (++state.n_generated == 1) { state.first_token_at = entropic::log::now(); }  // gh#261
    if (llama_vocab_is_eog(vocab, id)) {
        state.has_eos = true;
        state.finish_reason = "stop";
        signal = "eos";
    } else {
        const std::string piece =
            common_token_to_piece(state.ctx_tgt, id);
        state.generated += piece;
        if (on_token) { on_token(piece); }
        // gh#108: honor stop sequences (params.stop + gh#103 sequential-tool
        // close marker) so MTP stops where plain decode would, instead of
        // over-generating past the first tool call. state.stop is empty for the
        // gh#36 path, so this is a no-op there.
        if (check_stop_sequences(state.generated, state.stop)) {
            state.finish_reason = "stop";
            signal = "stop";
        } else if (cancel.load(std::memory_order_acquire)) {
            state.error_code = ENTROPIC_ERROR_CANCELLED;
            state.finish_reason = "cancelled";
            signal = "cancel";
        } else if (state.n_generated >= max_tokens) {
            state.finish_reason = "length";
            signal = "length";
        }
    }
    return signal;
}

/**
 * @brief Drive one accept round: draft → decode → sample-and-accept
 *        → emit tokens. Returns true to continue the outer loop.
 * @utility
 * @version 2.1.11 [reviewed]
 */
/**
 * @brief Snapshot draft state before drafting (when use_ckpt_dft).
 * @req REQ-INFER-016
 * @version 2.1.11
 */
static void spec_ckpt_save_dft(SpeculativeRunState& state) {
    state.ckpt.update_pos(
        static_cast<int64_t>(state.prompt_tgt.size()),
        llama_memory_seq_pos_min(
            llama_get_memory(state.ctx_tgt), state.seq_id),
        llama_memory_seq_pos_max(
            llama_get_memory(state.ctx_tgt), state.seq_id));
    if (state.use_ckpt_dft) {
        state.ckpt.update_dft(state.ctx_dft, state.seq_id,
            LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY
                | LLAMA_STATE_SEQ_FLAGS_ON_DEVICE);
    }
}

/**
 * @brief Snapshot target state right before the target decode of
 *        the speculative batch (when use_ckpt_tgt + non-empty draft).
 * @req REQ-INFER-016
 * @version 2.1.11
 */
static void spec_ckpt_save_tgt(SpeculativeRunState& state) {
    if (state.use_ckpt_tgt && !state.draft.empty()) {
        state.ckpt.update_tgt(state.ctx_tgt, state.seq_id,
            LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY
                | LLAMA_STATE_SEQ_FLAGS_ON_DEVICE);
    }
}

/**
 * @brief Restore the draft's pre-draft state so the upcoming
 *        target-batch decode on the draft re-fills cleanly.
 * @req REQ-INFER-016
 * @version 2.1.11
 */
static void spec_ckpt_restore_dft(SpeculativeRunState& state) {
    constexpr auto flags = LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY
                         | LLAMA_STATE_SEQ_FLAGS_ON_DEVICE;
    if (state.use_ckpt_dft) {
        state.ckpt.load_dft(state.ctx_dft, state.seq_id, flags);
    }
    llama_memory_seq_rm(llama_get_memory(state.ctx_dft),
                        state.seq_id, state.ckpt.pos_max + 1, -1);
}

/**
 * @brief Partial-acceptance rollback: restore both contexts and
 *        the sampler to their pre-draft state, then arrange for the
 *        outer loop to re-decode with the partial accept as the new
 *        draft. Matches speculative-simple's partial-acceptance
 *        path lines 258-281.
 * @req REQ-INFER-016
 * @version 2.1.11
 */
static void spec_rollback_partial(
    SpeculativeRunState& state, common_sampler* smpl_save,
    std::vector<llama_token>& ids) {
    constexpr auto flags = LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY
                         | LLAMA_STATE_SEQ_FLAGS_ON_DEVICE;
    state.draft = std::move(ids);
    state.ckpt.load_tgt(state.ctx_tgt, state.seq_id, flags);
    llama_memory_seq_rm(llama_get_memory(state.ctx_tgt),
                        state.seq_id, state.ckpt.pos_max + 1, -1);
    state.ckpt.load_dft(state.ctx_dft, state.seq_id, flags);
    llama_memory_seq_rm(llama_get_memory(state.ctx_dft),
                        state.seq_id, state.ckpt.pos_max + 1, -1);
    state.prompt_tgt.resize(static_cast<size_t>(state.ckpt.n_tokens));
    state.n_past = static_cast<int>(state.prompt_tgt.size());
    // Sampler clone is non-null only when use_ckpt_tgt is set
    common_sampler_free(state.smpl);
    state.smpl = smpl_save;
}

/**
 * @brief Clear any stale KV positions left by rejected draft tokens.
 *
 * After `spec_decode_both` populates positions `[n_past_old,
 * n_past_old + K]` (one for id_last + K draft slots), the sampler
 * accepts a prefix of length `1 + n_accepted` ≤ `1 + K`. n_past is
 * then advanced to the next-write slot = old + 1 + n_accepted.
 * Everything at or beyond `state.n_past` belongs to rejected drafts
 * and must be removed before the next iteration's decode hits the
 * same slots.
 *
 * Matches upstream `speculative-simple.cpp:323`:
 *   `llama_memory_seq_rm(get_memory(ctx), seq_id, n_past, -1)`.
 * The previous `n_past + 1` boundary was off-by-one and left the
 * first rejected-draft slot polluted, causing rc=-1 on PART seq_rm
 * contexts (Gemma 4) on the second iteration (Session 5).
 *
 * PART contexts honour the seq_rm directly; FULL contexts effectively
 * no-op (their KV is restored via the checkpoint dance in
 * `spec_rollback_partial` instead).
 *
 * @req REQ-INFER-016
 * @version 2.1.11 [reviewed]
 */
static void spec_trim_rejected_drafts(SpeculativeRunState& state) {
    llama_memory_seq_rm(llama_get_memory(state.ctx_tgt),
                        state.seq_id, state.n_past, -1);
    llama_memory_seq_rm(llama_get_memory(state.ctx_dft),
                        state.seq_id, state.n_past, -1);
}

/**
 * @brief Walk accepted ids, emit tokens via callback, update state.
 *        Returns true if the outer loop should stop.
 * @return true when the outer loop should stop.
 * @req REQ-INFER-016
 * @version 2.1.11
 */
static bool spec_commit_accepted(
    SpeculativeRunState& state,
    const std::vector<llama_token>& ids,
    const llama_vocab* vocab, int max_tokens,
    std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel) {
    bool stop = false;
    for (auto id : ids) {
        auto signal = spec_emit_token(
            state, id, vocab, max_tokens, on_token, cancel);
        if (!signal.empty()) { stop = true; break; }
    }
    return stop;
}

/**
 * @brief Drive one accept round: optional draft generation,
 *        decode on both contexts, sample-and-accept, emit tokens
 *        (or roll back via checkpoint on partial acceptance).
 *        Returns true to continue the outer loop.
 * @utility
 * @version 2.1.11 [reviewed]
 */
/**
 * @brief Draft tokens for a speculative round (or reuse carry-over).
 *
 * Extracted from spec_accept_round. When state.draft is empty, runs
 * the draft model under checkpoint save/restore; otherwise reuses the
 * carried-over partial draft.
 *
 * @param state Speculative run state.
 * @return Number of tokens drafted this round.
 * @req REQ-INFER-016
 * @version 2.3.7
 */
static int spec_prepare_draft(SpeculativeRunState& state) {
    // Skip drafting if the previous round restored a partial accept
    // into state.draft (carry-over from rollback).
    if (!state.draft.empty()) {
        return static_cast<int>(state.draft.size());
    }
    spec_ckpt_save_dft(state);
    int drafted = spec_run_draft(state);
    spec_ckpt_save_tgt(state);
    spec_ckpt_restore_dft(state);
    return drafted;
}

/**
 * @brief Run one speculative accept round; return false to stop.
 * @return false when the loop should stop.
 * @req REQ-INFER-016
 * @version 2.3.7
 */
static bool spec_accept_round(
    SpeculativeRunState& state,
    const llama_vocab* vocab,
    int max_tokens,
    std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel)
{
    int draft_size_before = spec_prepare_draft(state);

    if (!spec_decode_both(state)) { return false; }

    common_sampler* smpl_save = nullptr;
    if (state.use_ckpt_tgt) {
        smpl_save = common_sampler_clone(state.smpl);
    }
    auto ids = common_sampler_sample_and_accept_n(
        state.smpl, state.ctx_tgt, state.draft);
    int accepted = static_cast<int>(ids.size()) - 1;
    if (accepted < 0) { accepted = 0; }

    // Partial acceptance on a FULL-seq_rm context: rollback to
    // checkpoint, set draft = accepted, re-loop without emitting.
    if (state.use_ckpt_tgt
        && static_cast<int>(ids.size()) - 1
               < static_cast<int>(state.draft.size())) {
        spec_rollback_partial(state, smpl_save, ids);
        return true;
    }
    if (smpl_save) { common_sampler_free(smpl_save); }

    common_speculative_accept(state.spec, state.seq_id, accepted);
    state.n_drafted += draft_size_before;
    state.n_accepted += accepted;
    // n_past advances by ids.size() total: one slot for id_last
    // (the post-id_last position the next id will occupy), plus
    // `accepted` slots for the drafted tokens the sampler agreed
    // with. Matches speculative-simple's n_past++ in batch_add +
    // n_past += ids.size() - 1 sequence.
    state.n_past += static_cast<int>(ids.size());

    bool stop = spec_commit_accepted(
        state, ids, vocab, max_tokens, on_token, cancel);
    state.draft.clear();
    spec_trim_rejected_drafts(state);
    return !stop;
}

/**
 * @brief Validate speculative preconditions and reject NO-seq_rm.
 *
 * Either FULL or PART seq_rm is acceptable — the kernel has both a
 * partial-seq_rm fast path (PART) and a checkpoint-based path
 * (FULL) that mirrors speculative-simple's use_ckpt branches. Only
 * NO-seq_rm targets/drafts cannot be supported.
 *
 * @return Empty string on success, diagnostic on failure.
 * @req REQ-INFER-016
 * @version 2.1.11 [reviewed]
 */
static std::string spec_check_preconditions(
    bool target_active, bool draft_active,
    llama_context* ctx_tgt, llama_context* ctx_dft) {
    // Defense-in-depth arch gate — orchestrator's
    // check_speculative_compat is the primary gate; a direct caller
    // into the kernel must also be refused on recurrent / hybrid
    // targets (Session 5 Gate A: hybrid SSM state diverges across
    // split-prefill boundaries; bit-identical unreachable at this pin).
    std::string err;
    const llama_model* model_tgt = llama_get_model(ctx_tgt);
    int cap_tgt = common_context_can_seq_rm(ctx_tgt);
    int cap_dft = common_context_can_seq_rm(ctx_dft);
    logger->info("Speculative seq_rm capability: target={}, draft={} "
                 "(0=NO, 1=PART, 2=FULL)", cap_tgt, cap_dft);
    if (!target_active || !draft_active) {
        err = "speculative requires ACTIVE target + draft";
    } else if (llama_model_is_recurrent(model_tgt)
               || llama_model_is_hybrid(model_tgt)) {
        err = "speculative refused: architecture (target is "
              "recurrent or hybrid; see proposal Implementation "
              "Log Gate A)";
    } else if (cap_tgt == COMMON_CONTEXT_SEQ_RM_TYPE_NO
               || cap_dft == COMMON_CONTEXT_SEQ_RM_TYPE_NO) {
        // NO is the only unsupported seq_rm case — the kernel has
        // both PART fast-path and FULL checkpoint paths.
        err = "speculative kernel requires at least FULL seq_rm "
              "(target/draft reported NO seq_rm at all)";
    }
    return err;
}

/**
 * @brief Initialize the kernel state: clear KV, prefill, sampler,
 *        speculative context, batch, and detect FULL-seq_rm
 *        checkpoint-mode for target/draft. Returns "" on success or
 *        a diagnostic string. Cleans up on failure.
 *
 * Checkpoint detection runs AFTER `common_speculative_begin` so the
 * impl's batch is already allocated.
 *
 * @utility
 * @version 2.1.11
 */
/**
 * @brief Init the sampler + speculative decoder for a run.
 *
 * Extracted from spec_init_run to keep it knots-clean. Returns "" on
 * success after wiring state.smpl/spec/batch + checkpoint flags;
 * returns a diagnostic and cleans up on failure.
 *
 * @param state Speculative run state.
 * @param model_tgt Target model (for the sampler).
 * @param params Generation params.
 * @param n_draft_max Draft cap (<=0 → 16).
 * @param draft_path Draft model path (gates DRAFT_SIMPLE upstream).
 * @return Empty on success, diagnostic on failure.
 * @req REQ-INFER-016
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
static std::string spec_init_sampler_and_decoder(
    SpeculativeRunState& state, llama_model* model_tgt,
    const GenerationParams& params, int n_draft_max,
    const std::string& draft_path,
    const ToolCallGrammar& tool) {   // gh#134; gh#241: one bundle
    auto common_sampling =
        to_common_sampling(params, tool);
    state.smpl = common_sampler_init(model_tgt, common_sampling);
    if (!state.smpl) { return "common_sampler_init failed"; }

    common_params_speculative spec_params;
    spec_params.types = {COMMON_SPECULATIVE_TYPE_DRAFT_SIMPLE};
    spec_params.draft.n_max = (n_draft_max > 0) ? n_draft_max : 16;
    spec_params.draft.ctx_tgt = state.ctx_tgt;
    spec_params.draft.ctx_dft = state.ctx_dft;
    // Upstream gates DRAFT_SIMPLE on a non-empty draft path
    // (see common/speculative.cpp:875). Required even though we
    // provide already-loaded contexts.
    spec_params.draft.mparams.path = draft_path;
    state.spec = common_speculative_init(spec_params, 1);
    if (!state.spec) {
        common_sampler_free(state.smpl);
        state.smpl = nullptr;
        return "common_speculative_init failed";
    }

    common_speculative_begin(state.spec, state.seq_id, state.prompt_tgt);
    state.batch_tgt = common_batch(state.ctx_tgt);
    state.batch_initialized = true;
    // Checkpoint flow lights up when either context can only do
    // FULL-sequence removal. Mirrors speculative-simple's
    // use_ckpt_{tgt,dft}.
    state.use_ckpt_tgt = common_context_can_seq_rm(state.ctx_tgt)
        == COMMON_CONTEXT_SEQ_RM_TYPE_FULL;
    state.use_ckpt_dft = common_context_can_seq_rm(state.ctx_dft)
        == COMMON_CONTEXT_SEQ_RM_TYPE_FULL;
    return "";
}

/**
 * @brief Initialize speculative run state (prefill + sampler + decoder).
 * @return "" on success, otherwise the error message.
 * @req REQ-INFER-016
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 * @version 2.14.8
 */
static std::string spec_init_run(
    SpeculativeRunState& state, llama_model* model_tgt,
    const std::vector<llama_token>& tokens,
    const GenerationParams& params, int n_draft_max,
    const std::string& draft_path,
    const ToolCallGrammar& tool) {
    state.id_last = tokens.back();
    state.prompt_tgt.assign(tokens.begin(), tokens.end() - 1);
    state.n_past = static_cast<int>(tokens.size()) - 1;

    llama_memory_clear(llama_get_memory(state.ctx_tgt), true);
    llama_memory_clear(llama_get_memory(state.ctx_dft), true);

    if (!spec_prefill_minus_last(state.ctx_tgt, tokens)
        || !spec_prefill_minus_last(state.ctx_dft, tokens)) {
        return "speculative prefill failed";
    }
    return spec_init_sampler_and_decoder(
        state, model_tgt, params, n_draft_max, draft_path,
        tool);
}

/**
 * @brief Run the accept-round loop until completion / EOS / cancel.
 * @req REQ-INFER-016
 * @version 2.1.11
 */
static void spec_run_loop(
    SpeculativeRunState& state, const llama_vocab* vocab,
    int max_tokens,
    std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel) {
    while (state.n_generated < max_tokens) {
        if (cancel.load(std::memory_order_acquire)) {
            state.error_code = ENTROPIC_ERROR_CANCELLED;
            state.finish_reason = "cancelled";
            break;
        }
        if (!spec_accept_round(state, vocab, max_tokens,
                               on_token, cancel)) {
            break;
        }
    }
    if (state.finish_reason.empty()) {
        state.finish_reason = (state.n_generated >= max_tokens)
                                  ? "length" : "stop";
    }
}

/**
 * @brief Speculative kernel against an explicit draft backend.
 * @utility
 * @version 2.1.11
 */
/**
 * @brief Assemble final GenerationResult + log metrics. Helper to
 *        keep the public entry under SLOC ≤ 50.
 * @utility
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
static GenerationResult spec_finalize(
    SpeculativeRunState& state,
    std::chrono::steady_clock::time_point t0) {
    GenerationResult result;
    // gh#136 (4th type_error.316 recurrence): sanitize at INGRESS, where model
    // bytes first become a std::string, rather than at each of the ~18 .dump()
    // sites downstream. gh#112/113 were closed as "permanent closure of the
    // 316 family", then gh#114, gh#118, gh#132 and gh#136 each patched one more
    // egress. The exits keep multiplying; the entries do not. Guarding here
    // makes every downstream dump safe by construction, and a NEW .dump()
    // anywhere cannot reintroduce the bug.
    //
    // Once at finalization, never per-token: a multi-byte codepoint can split
    // across token boundaries and per-token sanitize would corrupt valid
    // output (see the same reasoning at response_generator.cpp:360, which has
    // guarded the streaming accumulator this way since v2.1.1).
    //
    // Safe for raw_content consumers: raw_content is a COPY of content
    // (orchestrator.cpp:514), and sanitize only replaces bytes that are
    // ALREADY invalid UTF-8 — which cannot form part of any valid JSON token,
    // so the gh#88 envelope recovery and fenced-JSON fallbacks are unaffected.
    result.content = entropic::mcp::sanitize_utf8(state.generated);
    result.token_count = state.n_generated;
    if (state.first_token_at.time_since_epoch().count() != 0) {  // gh#261
        result.ttft_ms = entropic::log::elapsed_ms(t0, state.first_token_at);
    }
    // gh#144 (v2.12.0): carry the prefill count out of the speculative path,
    // which previously reported nothing and left last_prefill_tokens() at 0
    // for every MTP turn.
    result.prefill_tokens = state.n_prefilled;
    result.finish_reason = state.finish_reason;
    result.error_code = state.error_code;
    result.error_message = state.error_message;
    // gh#106: surface the draft/accept counts so callers (and the MTP
    // engagement test) can verify the kernel actually ran + accepted.
    result.n_drafted = state.n_drafted;
    result.n_accepted = state.n_accepted;
    result.generation_time_ms =
        entropic::log::elapsed_ms(t0, entropic::log::now());
    // gh#108: the speculative path previously left throughput_tok_s=0.0 — the
    // one metric the feature exists for. Compute it like finalize_result.
    if (result.token_count > 0 && result.generation_time_ms > 0.0) {
        result.throughput_tok_s =
            static_cast<double>(result.token_count)
            / result.generation_time_ms * 1000.0;
    }
    // gh#151: the speculative path computed throughput_tok_s (gh#108) and
    // then never logged it, emitting only the "Speculative:" line below.
    // So an MTP-vs-plain A/B measured from logs could read tok/s on one arm
    // and not the other — the one comparison the feature exists to be judged
    // by. A consumer ESTIMATED the MTP arm's output volume from
    // drafted/accepted arithmetic and had to publish an upper bound, when
    // state.n_generated was the true figure all along.
    logger->info("{}", entropic::format_generation_summary(
        {result.token_count, result.finish_reason,
         result.generation_time_ms, result.throughput_tok_s,
         state.n_drafted, state.n_accepted, result.ttft_ms}));  // gh#261
    // The original line is KEPT, not replaced: it is an existing log
    // contract and at least one consumer parses these logs. It carries the
    // same numbers, so this costs one line and breaks nobody.
    if (state.n_drafted > 0) {
        const float accept_rate =
            static_cast<float>(state.n_accepted)
                / static_cast<float>(state.n_drafted);
        logger->info("Speculative: generated={}, drafted={}, "
                     "accepted={}, accept_rate={:.3f}",
                     state.n_generated, state.n_drafted,
                     state.n_accepted, accept_rate);
    }
    spec_cleanup(state);
    return result;
}

/**
 * @brief Public entry point for the speculative-decoding kernel.
 *
 * Validates preconditions, tokenizes the prompt, initializes kernel
 * state, drives the accept-round loop, and finalizes the result.
 * Each phase is delegated to a static helper to satisfy the
 * complexity gates (knots: cognitive ≤ 15, SLOC ≤ 50, returns ≤ 3).
 *
 * @param messages Conversation history.
 * @param params Generation parameters (samplers, max_tokens, seed).
 * @param on_token Callback fired once per accepted token.
 * @param cancel Cancellation flag (polled between accept rounds).
 * @param draft Draft backend (must be ACTIVE on the same model arch).
 * @param n_draft_max Maximum draft window size (proposed tokens per
 *        round). Clamped to 16 if non-positive.
 * @return GenerationResult.
 * @utility
 * @version 2.1.11 [reviewed]
 */
/**
 * @brief Run the speculative loop over already-tokenized input.
 *
 * Extracted from generate_speculative_with_draft to keep it
 * knots-clean. Inits the run state, drives the accept-round loop, and
 * finalizes; cleans up + returns a typed error if init fails.
 *
 * @param ctx_tgt Target context.
 * @param ctx_dft Draft context.
 * @param model_tgt Target model (sampler + vocab).
 * @param tokens Prompt tokens (>= 2).
 * @param params Generation parameters.
 * @param on_token Per-accepted-token callback.
 * @param cancel Cancellation flag.
 * @param n_draft_max Draft window cap.
 * @param draft_path Draft model path.
 * @param t0 Start timestamp for timing.
 * @return GenerationResult.
 * @req REQ-INFER-016
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 * @version 2.14.8
 */
static GenerationResult spec_run_from_tokens(
    llama_context* ctx_tgt, llama_context* ctx_dft, llama_model* model_tgt,
    const std::vector<llama_token>& tokens, const GenerationParams& params,
    std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel, int n_draft_max,
    const std::string& draft_path,
    std::chrono::steady_clock::time_point t0,
    const ToolCallGrammar& tool) {
    SpeculativeRunState state;
    state.ctx_tgt = ctx_tgt;
    state.ctx_dft = ctx_dft;
    auto init_err = spec_init_run(state, model_tgt, tokens, params,
                                  n_draft_max, draft_path,
                                  tool);
    if (!init_err.empty()) {
        spec_cleanup(state);
        return spec_error(ENTROPIC_ERROR_GENERATE_FAILED,
                          std::move(init_err));
    }
    spec_run_loop(state, llama_model_get_vocab(model_tgt),
                  params.max_tokens, on_token, cancel);
    return spec_finalize(state, t0);
}

/**
 * @brief Speculative generation against a draft model (gh#36).
 *
 * v2.14.6: reads the tool grammar through active_tool_grammar(), so a
 * toolless call is not handed the sticky capture of an earlier tooled one.
 *
 * @return The generation result.
 * @req REQ-INFER-016
 *
 * gh#241 (v2.14.8): passes staged_tool_grammar(), triggers included.
 *
 * v2.14.7: thinking off is enforced through with_thinking_guard.
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::generate_speculative_with_draft(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::function<void(std::string_view)> on_token,
    std::atomic<bool>& cancel,
    LlamaCppBackend& draft,
    int n_draft_max,
    const std::string& draft_path)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    invalidate_all_resident_kv();  // gh#96: speculative path manages seq 0 itself
    auto pre_err = spec_check_preconditions(
        is_active(), draft.is_active(), ctx_, draft.ctx_);
    GenerationResult result;
    if (!pre_err.empty()) {
        entropic_error_t code =
            (pre_err.find("requires ACTIVE") != std::string::npos)
                ? ENTROPIC_ERROR_INVALID_STATE
                : ENTROPIC_ERROR_NOT_SUPPORTED;
        result = spec_error(code, std::move(pre_err));
    } else {
        auto prompt = render_prompt(messages, params);
        auto tokens = tokenize(prompt, true);
        if (tokens.size() < 2) {
            result = spec_error(ENTROPIC_ERROR_GENERATE_FAILED,
                "speculative prompt must have at least 2 tokens");
        } else {
            logger->info("Speculative: {} input tokens, max_tokens={}, "
                         "n_draft_max={}",
                         tokens.size(), params.max_tokens, n_draft_max);
            result = spec_run_from_tokens(
                ctx_, draft.ctx_, model_, tokens,
                with_thinking_guard(params), on_token,  // v2.14.7
                cancel, n_draft_max, draft_path, t0,
                staged_tool_grammar());   // v2.14.6; gh#241 triggers
        }
    }
    return result;
}

// ── gh#106 (v2.9.0): target-owned MTP speculative kernel ───────────
//
// Distinct from the gh#36 separate-draft kernel above. The MTP head
// (ctx_dft) shares the target's KV via ctx_other, so the CALLER only
// ever decodes ctx_tgt; the impl owns every ctx_dft decode. The loop is
// draft → decode(ctx_tgt) → process → sample_and_accept_n → accept,
// mirroring extern/llama.cpp/tools/server/server-context.cpp. Reuses the
// gh#36 file-local helpers (spec_build_batch / spec_emit_token /
// spec_commit_accepted / spec_trim_rejected_drafts / spec_finalize /
// spec_cleanup / spec_error / to_common_sampling) — only the decode step
// and the prefill differ. NO checkpoint dance: shared-KV gemma4 targets
// are PART-seq_rm, so the FULL-only rollback path never applies.

namespace {

/**
 * @brief Drive one MTP draft via common_speculative_draft.
 *
 * Sets a POSITIVE dp.n_max (matching the server) — unlike gh#36's -1.
 * The impl reads dp.id_last/n_past + the carried pending_h; the draft
 * tokens land in state.draft.
 * @return Number of draft tokens proposed.
 * @req REQ-INFER-015
 * @version 2.13.0
 */
int mtp_run_draft(SpeculativeRunState& state, int n_max) {
    auto& dp = common_speculative_get_draft_params(state.spec, state.seq_id);
    dp.drafting = true;
    dp.n_max = n_max;
    dp.pos0 = state.n_past;   // b11009 renamed n_past -> pos0 (same meaning)
    dp.id_last = state.id_last;
    dp.prompt = &state.prompt_tgt;
    dp.result = &state.draft;
    common_speculative_draft(state.spec);
    return static_cast<int>(state.draft.size());
}

/**
 * @brief Verify batch on the TARGET only, then feed hidden states back.
 *
 * The MTP head reads the target's nextn hidden states, so after the
 * single target decode we MUST call common_speculative_process on the
 * very same batch (it harvests the rows the next draft needs). The
 * caller never decodes ctx_dft (shared-KV: process() skips it).
 * @return true on success; sets state.error_* on failure.
 * @req REQ-INFER-015
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
bool mtp_decode_and_process(SpeculativeRunState& state) {
    spec_build_batch(state);  // [id_last@n_past, draft@n_past+1 ...]
    if (llama_process(state.ctx_tgt, LLAMA_PROCESS_TYPE_DECODE,
                      state.batch_tgt.get()) != 0) {
        state.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        state.error_message = "MTP target decode failed";
        state.finish_reason = "error";
        return false;
    }
    if (!common_speculative_process(state.spec, state.batch_tgt)) {
        state.error_code = ENTROPIC_ERROR_GENERATE_FAILED;
        state.error_message = "common_speculative_process failed";
        state.finish_reason = "error";
        return false;
    }
    return true;
}

/**
 * @brief One MTP accept round: draft → verify → accept → emit.
 * @return true to continue the outer loop, false to stop.
 * @utility
 * @version 2.9.1
 */
bool mtp_accept_round(
    SpeculativeRunState& state, int n_max, const llama_vocab* vocab,
    int max_tokens, std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel) {
    int drafted = mtp_run_draft(state, n_max);
    if (!mtp_decode_and_process(state)) { return false; }
    auto ids = common_sampler_sample_and_accept_n(
        state.smpl, state.ctx_tgt, state.draft);
    int accepted = static_cast<int>(ids.size()) - 1;
    if (accepted < 0) { accepted = 0; }
    // gh#108: only accept into the spec when this round actually drafted.
    // common_speculative_accept asserts impl_last[seq] (speculative.cpp:1650),
    // which is set ONLY for a non-empty draft (1604/1614) — a zero-draft round
    // would abort. The round still progresses by one token (the bonus in ids),
    // and process() already updated pending_h, so skipping accept is equivalent.
    if (drafted > 0) {
        common_speculative_accept(state.spec, state.seq_id, accepted);
    }
    state.n_drafted += drafted;
    state.n_accepted += accepted;
    // Same layout as gh#36: id_last fills one slot at n_past, the
    // `accepted` drafts fill the next slots — n_past advances by ids.size().
    state.n_past += static_cast<int>(ids.size());
    bool stop = spec_commit_accepted(
        state, ids, vocab, max_tokens, on_token, cancel);
    state.draft.clear();
    spec_trim_rejected_drafts(state);
    return !stop;
}

/**
 * @brief Decode + process one prefill chunk (seeds pending_h).
 *
 * Built with common_batch_add (full seq metadata) — process() asserts
 * n_seq_id[k]==1, which llama_batch_get_one cannot satisfy.
 * @return false when the target decode or the MTP process step failed.
 * @req REQ-INFER-015
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
bool mtp_process_chunk(SpeculativeRunState& state, int off, int chunk) {
    state.batch_tgt.clear();
    for (int j = 0; j < chunk; ++j) {
        state.batch_tgt.add(state.prompt_tgt[off + j], off + j,
                            state.seq_id, false);
    }
    if (llama_process(state.ctx_tgt, LLAMA_PROCESS_TYPE_DECODE,
                      state.batch_tgt.get()) != 0) { return false; }
    return common_speculative_process(state.spec, state.batch_tgt);
}

/**
 * @brief Milliseconds since @p t0.
 * @param t0 Start time.
 * @return Elapsed milliseconds.
 * @utility
 * @version 2.14.7
 */
static long long ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
}

/**
 * @brief Prefill prompt-minus-last on ctx_tgt, processing each chunk so
 *        pending_h is seeded before the first draft.
 *
 * v2.14.7 (gh#235): logs each chunk. A CPU-only MTP handle went silent for
 * 15 minutes after "MTP: N input tokens" with no way to tell prefill from
 * decode.
 *
 * @return true on success.
 * @req REQ-INFER-015
 * @version 2.14.7
 */
bool mtp_prefill_and_seed(SpeculativeRunState& state, int start = 0) {
    int total = static_cast<int>(state.prompt_tgt.size());
    if (total == 0) { return true; }  // 1-token prompt: round 1 drafts cold
    // gh#144 (v2.12.0): decode only from `start`. Tokens below it are already
    // resident and provably unchanged — the caller matched them against the
    // KV's own occupancy before choosing the cut.
    int n_batch = llama_n_batch(state.ctx_tgt);
    const auto t0 = std::chrono::steady_clock::now();
    for (int off = start; off < total; off += n_batch) {
        int chunk = std::min(n_batch, total - off);
        if (!mtp_process_chunk(state, off, chunk)) { return false; }
        // gh#144 (v2.12.0): count what this path actually decodes, so
        // last_prefill_tokens() is meaningful under speculative.mtp.
        state.n_prefilled += chunk;
        logger->info("[MTP] prefill {}/{} tokens, {} ms", off + chunk, total,
                     ms_since(t0));
    }
    return true;
}

/**
 * @brief Init the MTP sampler + speculative decoder (DRAFT_MTP type).
 *
 * The ctx_dft is the pre-created shared-KV head context — no model load
 * here, so no mparams.path (unlike gh#36's DRAFT_SIMPLE gate).
 * @return Empty on success, diagnostic on failure.
 * @utility
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 *
 * v2.15.0: llama.cpp f6d944f6d API migration (common_chat_prompt,
 * the PEG arena kept as an object, common_batch + llama_process).
 * @version 2.15.0
 */
std::string mtp_init_decoder(
    SpeculativeRunState& state, llama_model* model_tgt,
    const GenerationParams& params, int n_max,
    const ToolCallGrammar& tool) {   // gh#134; gh#241: one bundle
    auto common_sampling =
        to_common_sampling(params, tool);
    state.smpl = common_sampler_init(model_tgt, common_sampling);
    if (!state.smpl) { return "common_sampler_init failed"; }
    common_params_speculative sp;
    sp.types = {COMMON_SPECULATIVE_TYPE_DRAFT_MTP};
    sp.draft.n_max = n_max;
    sp.draft.ctx_tgt = state.ctx_tgt;
    sp.draft.ctx_dft = state.ctx_dft;
    state.spec = common_speculative_init(sp, 1);
    if (!state.spec) {
        common_sampler_free(state.smpl);
        state.smpl = nullptr;
        return "common_speculative_init (MTP) failed";
    }
    state.batch_tgt = common_batch(state.ctx_tgt);
    state.batch_initialized = true;
    return "";
}

/**
 * @brief Initialize the MTP run: decoder → prefill+seed → begin.
 *
 * Uses gh#36's id_last/n_past convention (id_last = last prompt token,
 * verified in round 1). Clears only ctx_tgt's memory — ctx_dft shares it.
 * @return Empty on success, diagnostic on failure.
 * @utility
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 * @version 2.14.8
 */
std::string mtp_init_run(
    SpeculativeRunState& state, llama_model* model_tgt,
    const std::vector<llama_token>& tokens,
    const GenerationParams& params, int n_max,
    const ToolCallGrammar& tool, int reuse_cut) {
    state.id_last = tokens.back();
    state.prompt_tgt.assign(tokens.begin(), tokens.end() - 1);
    state.n_past = static_cast<int>(tokens.size()) - 1;

    // gh#144 (v2.12.0): retain a prefix this run can prove unchanged.
    //
    // This used to be an unconditional llama_memory_clear(ctx_tgt, true)
    // followed by a full re-prefill, on EVERY generation. Nothing about
    // speculative decoding requires discarding the cache — it was an
    // implementation choice in this path, and it cost the whole prompt every
    // turn: a consumer measured 18611 tokens prefilled against 196 generated
    // (95:1) on a three-turn review, with ~85% of that being an invariant
    // prefix of constitution, identity and a 16 KB staged tool-schema block.
    //
    // `reuse_cut` is 0 when nothing is reusable, which reproduces the old
    // behaviour exactly; the caller clears the sequence in that case.
    auto* mem = llama_get_memory(state.ctx_tgt);
    if (reuse_cut > 0) {
        // Drop only the divergent tail, then decode the delta.
        llama_memory_seq_rm(mem, state.seq_id,
                            static_cast<llama_pos>(reuse_cut), -1);
    } else {
        llama_memory_clear(mem, true);
    }
    auto err = mtp_init_decoder(state, model_tgt, params, n_max, tool);
    if (!err.empty()) { return err; }
    if (!mtp_prefill_and_seed(state, reuse_cut)) {
        return "MTP prefill/process failed";
    }
    common_speculative_begin(state.spec, state.seq_id, state.prompt_tgt);
    return "";
}

/// @brief MTP decode progress is logged every this many generated tokens.
constexpr int kMtpProgressEvery = 32;

/**
 * @brief Log MTP decode progress when another kMtpProgressEvery tokens are done.
 * @param state Run state.
 * @param t0 Decode start.
 * @param[in,out] next Token count at which to log next.
 * @utility
 * @version 2.14.7
 */
static void mtp_log_progress(const SpeculativeRunState& state,
                             std::chrono::steady_clock::time_point t0,
                             int& next) {
    if (next > state.n_generated) { return; }
    const long long ms = ms_since(t0);
    logger->info("[MTP] decode: generated={} drafted={} accepted={} {} ms "
                 "({:.1f} tok/s)", state.n_generated, state.n_drafted,
                 state.n_accepted, ms,
                 ms > 0 ? 1000.0 * state.n_generated / static_cast<double>(ms)
                        : 0.0);
    next = state.n_generated + kMtpProgressEvery;
}

/**
 * @brief Run the MTP accept-round loop until completion / EOS / cancel.
 *
 * v2.14.7 (gh#235): logs progress every kMtpProgressEvery tokens.
 *
 * @req REQ-INFER-015
 * @version 2.14.7
 */
void mtp_run_loop(
    SpeculativeRunState& state, int n_max, const llama_vocab* vocab,
    int max_tokens, std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    int next_log = kMtpProgressEvery;
    while (state.n_generated < max_tokens) {
        mtp_log_progress(state, t0, next_log);
        if (cancel.load(std::memory_order_acquire)) {
            state.error_code = ENTROPIC_ERROR_CANCELLED;
            state.finish_reason = "cancelled";
            break;
        }
        if (!mtp_accept_round(state, n_max, vocab, max_tokens,
                              on_token, cancel)) {
            break;
        }
    }
    if (state.finish_reason.empty()) {
        state.finish_reason = (state.n_generated >= max_tokens)
                                  ? "length" : "stop";
    }
}

/**
 * @brief MTP kernel over already-tokenized input.
 * @utility
 *
 * gh#241 (v2.14.8): takes the staged ToolCallGrammar, triggers included.
 * @version 2.14.8
 */
GenerationResult mtp_run_from_tokens(
    llama_context* ctx_tgt, llama_context* ctx_dft, llama_model* model_tgt,
    const std::vector<llama_token>& tokens, const GenerationParams& params,
    std::function<void(std::string_view)>& on_token,
    std::atomic<bool>& cancel, int n_max,
    const std::vector<std::string>& stop,
    std::chrono::steady_clock::time_point t0,
    const ToolCallGrammar& tool, int reuse_cut) {
    SpeculativeRunState state;
    state.ctx_tgt = ctx_tgt;
    state.ctx_dft = ctx_dft;
    state.stop = stop;  // gh#108: MTP honors stop sequences (effective_stop)
    auto init_err = mtp_init_run(state, model_tgt, tokens, params, n_max,
                                 tool, reuse_cut);
    if (!init_err.empty()) {
        spec_cleanup(state);
        return spec_error(ENTROPIC_ERROR_GENERATE_FAILED,
                          std::move(init_err));
    }
    mtp_run_loop(state, n_max, llama_model_get_vocab(model_tgt),
                 params.max_tokens, on_token, cancel);
    return spec_finalize(state, t0);
}

}  // anonymous namespace

/**
 * @brief Validate the MTP run preconditions (gh#108). Returns an OK result to
 *        proceed, or a typed loud error (no fallback) when MTP cannot run.
 *
 * Order: ACTIVE → envelope (grammar/streaming) → head setup →
 * draft-window bound. Runs the envelope check BEFORE loading the head so a
 * misconfigured call fails fast without a wasted GGUF load. gh#108 (v2.9.2):
 * tools are NO LONGER guarded (MTP+tools is lossless-correct; stops now honored).
 * gh#108 (v2.9.3): flash_attn is NO LONGER guarded — the extern/llama.cpp pin
 * is past upstream #25148, which fixes the GQA-2 flash-attn abort the guard
 * existed for. gh#108 (v2.9.4): temperature is NO LONGER guarded — the MTP
 * draft proposal is a deterministic point mass (see mtp_envelope.h), so the
 * existing exact-match accept step is already lossless at any temperature.
 *
 * @param params Generation params for the request.
 * @param on_token Streaming callback (bound-ness is the streaming signal).
 * @param head_path MTP head GGUF path.
 * @param n_max Draft window size.
 * @return An ENTROPIC_OK result meaning "proceed"; otherwise a typed loud
 *         error — INVALID_STATE (target not ACTIVE),
 *         SPECULATIVE_INCOMPATIBLE_CONFIG (outside the envelope, or
 *         n_draft+1 over n_batch naming both numbers and the corrective
 *         knob), or LOAD_FAILED (head GGUF would not load). Never a signal
 *         to fall back to plain decode.
 * @req REQ-INFER-015
 * @version 2.14.8
 */
GenerationResult LlamaCppBackend::mtp_guard(
    const GenerationParams& params,
    const std::function<void(std::string_view)>& on_token,
    const std::string& head_path, int n_max) {
    GenerationResult r;  // ENTROPIC_OK by default → proceed
    std::string reason = mtp_unsupported_reason(
        params.temperature, !params.grammar.empty(),
        static_cast<bool>(on_token));
    if (!is_active()) {
        r = spec_error(ENTROPIC_ERROR_INVALID_STATE,
                       "MTP requires an ACTIVE target");
    } else if (!reason.empty()) {
        r = spec_error(ENTROPIC_ERROR_SPECULATIVE_INCOMPATIBLE_CONFIG, reason);
    } else if (1 + effective_n_draft(n_max) > llama_n_batch(ctx_)) {
        // Bound-check BEFORE setup_mtp_draft allocates. Ordering this the
        // other way made the guard's ANSWER depend on process history: an
        // out-of-envelope window (e.g. n_draft=100000) is still handed to
        // setup_mtp_draft, whose allocation SUCCEEDS in a fresh process —
        // so the guard fell through and returned the correct
        // SPECULATIVE_INCOMPATIBLE_CONFIG — but FAILS after a prior MTP
        // session, returning LOAD_FAILED for the same config. Same input,
        // two different typed errors, decided by allocator state. Measured
        // as `5 == 54` when a second MTP case ran in one process.
        //
        // Must use the same normalisation setup_mtp_draft applies, or the
        // check disagrees with the value actually used.
        r = spec_error(ENTROPIC_ERROR_SPECULATIVE_INCOMPATIBLE_CONFIG,
            "speculative.n_draft+1 ("
            + std::to_string(1 + effective_n_draft(n_max))
            + ") exceeds n_batch (" + std::to_string(llama_n_batch(ctx_))
            + "); reduce n_draft or raise n_batch");
    } else if (!setup_mtp_draft(head_path, n_max)) {
        // gh#221: a mismatched or mis-loaded pair is a config error; only a
        // head that would not load is LOAD_FAILED.
        r = spec_error(mtp_setup_error_, last_error_);
    }
    return r;
}

/**
 * @brief How much of an MTP prompt is already resident and reusable.
 *
 * gh#144 (v2.12.0). Same rule the plain decode path uses: a prefix match
 * validated against the KV's OWN occupancy (llama_memory_seq_pos_max), never
 * a software counter — so an out-of-band wipe fails the gate rather than
 * being trusted.
 *
 * `mtp_prefill_and_seed` decodes `prompt_tgt`, which is the prompt minus its
 * final token, so the cut is clamped to that length.
 *
 * Extracted from generate_mtp to keep it inside the ABC gate.
 *
 * @param tokens Full incoming prompt.
 * @return Tokens reusable from the front; 0 when nothing is.
 * @utility
 *
 * v2.15.0: through reusable_cut (SWA-gated).
 * @version 2.15.0
 */
int LlamaCppBackend::mtp_reuse_cut(
    const std::vector<llama_token>& tokens) const {
    if (!prompt_cache_config_.warm_keep || ctx_ == nullptr) {
        return 0;
    }
    const std::size_t cut = reusable_cut(tokens);  // v2.15.0: SWA-gated
    return static_cast<int>(
        std::min(cut, tokens.empty() ? std::size_t{0} : tokens.size() - 1));
}

/**
 * @brief Speculative generation via a target-owned MTP head (gh#106).
 *
 * gh#108: holds mtp_mutex_ across head setup + the whole decode so a concurrent
 * deactivate/unload teardown cannot free mtp_draft_ctx_ mid-flight (gh#58 UAF).
 * Fails loudly (no plain-decode fallback) when the request is outside the MTP
 * envelope — see mtp_guard / mtp_unsupported_reason.
 *
 * @param messages Conversation history.
 * @param params Generation parameters.
 * @param on_token Per-accepted-token callback (may be empty).
 * @param cancel Cancel flag, polled per accept round.
 * @param head_path MTP head GGUF path.
 * @param n_max Draft window size.
 * @return The MTP kernel's result, or the guard's typed error verbatim —
 *         this route owns the outcome and never degrades to plain decode.
 * @req REQ-INFER-015
 * @req REQ-INFER-005
 *
 * gh#241 (v2.14.8): passes staged_tool_grammar(), triggers included.
 *
 * v2.14.7: thinking off is enforced through with_thinking_guard.
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::generate_mtp(
    const std::vector<Message>& messages,
    const GenerationParams& params,
    std::function<void(std::string_view)> on_token,
    std::atomic<bool>& cancel,
    const std::string& head_path,
    int n_max)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    std::lock_guard<std::mutex> lk(mtp_mutex_);  // serialise vs teardown
    GenerationResult result = mtp_guard(params, on_token, head_path, n_max);
    if (result.error_code != ENTROPIC_OK) {
        return result;
    }
    bind_session_slot(params);
    auto tokens = tokenize(render_prompt(messages, params), true);
    if (tokens.size() < 2) {
        return spec_error(ENTROPIC_ERROR_GENERATE_FAILED,
            "MTP prompt must have at least 2 tokens");
    }

    const int reuse_cut = mtp_reuse_cut(tokens);
    if (reuse_cut == 0) {
        invalidate_all_resident_kv();  // cold run: nothing survives the clear
    }
    logger->info("MTP: {} input tokens, reusing {}, max_tokens={}, n_max={}",
                 tokens.size(), reuse_cut, params.max_tokens, mtp_n_max_);
    auto mtp_result = mtp_run_from_tokens(
        ctx_, mtp_draft_ctx_, model_, tokens,
        with_thinking_guard(params),  // v2.14.7: thinking off enforced
        on_token, cancel, mtp_n_max_,
        effective_stop(params), t0,  // gh#108: honor stops
        staged_tool_grammar(), reuse_cut);   // gh#134; gh#241
    // gh#144 (v2.12.0): publish it so last_prefill_tokens() is meaningful
    // under speculative.mtp, exactly as it is on the plain decode path.
    last_prefill_tokens_ = mtp_result.prefill_tokens;
    if (mtp_result.error_code == ENTROPIC_OK) {
        // Record what this slot now holds so the NEXT turn can match against
        // it. Only on success: a failed run leaves the KV in a state we did
        // not author and must not claim to know.
        residency_.set_resident(active_slot_, tokens);
    } else {
        invalidate_resident_kv();
    }
    return mtp_result;
}

/**
 * @brief Raw text completion without chat template.
 * @param prompt Raw prompt string.
 * @param params Generation parameters.
 * @return GenerationResult.
 * @req REQ-INFER-004
 *
 * v2.15.0 (gh#261): time to first token is measured on this path.
 * @version 2.15.0
 */
GenerationResult LlamaCppBackend::do_complete(
    const std::string& prompt,
    const GenerationParams& params)
{
    auto t0 = entropic::log::now();
    ttft_t0_ = t0;  // gh#261
    invalidate_all_resident_kv();  // gh#96: decode_loop/run_prefill mutate seq 0
    auto tokens = tokenize(prompt, false);

    logger->info("Complete: {} input tokens, max_tokens={}",
              tokens.size(), params.max_tokens);
    log_sampler_config(params);
    auto result = decode_loop(tokens, params, nullptr, nullptr);
    finalize_result(result, t0);
    return result;
}

// ── Architecture detection (v1.9.13) ───────────────────────

/**
 * @brief Check if loaded model is recurrent.
 * @return true if GDN/Mamba/RWKV architecture.
 * @utility
 * @version 1.9.13
 */
bool LlamaCppBackend::is_recurrent() const {
    return is_recurrent_;
}

// ── Capability overrides (v1.9.13) ─────────────────────────

/**
 * @brief Declare llama.cpp backend capabilities.
 *
 * `_COUNT` is load-bearing twice here: it rejects out-of-range values
 * (including the sentinel itself) before the static table is indexed, and
 * the table's length is pinned to it, so appending a capability without
 * extending the table is a build-time failure rather than a read past the
 * end.
 *
 * @param cap Capability to check.
 * @return true if this backend supports the capability; false for any index
 *         outside [0, _COUNT).
 * @req REQ-TYPE-004
 * @version 1.9.13
 */
bool LlamaCppBackend::do_supports(BackendCapability cap) const {
    int idx = static_cast<int>(cap);
    int count = static_cast<int>(BackendCapability::_COUNT);
    if (idx < 0 || idx >= count) {
        return false;
    }

    // Static capabilities: true = always supported. Length must equal
    // BackendCapability::_COUNT — trailing entries get appended as new
    // capabilities are introduced (gh#53 added AUDIO at index 12).
    static constexpr bool always[] = {
        false, false, true, true, true, true,
        false, true,  true, false, false, true,
        false,  // AUDIO — dynamic only (mtmd_support_audio)
    };

    // Dynamic capabilities override the static table
    bool result = always[idx];
    if (!result) {
        result = (cap == BackendCapability::KV_CACHE && !is_recurrent())
              || (cap == BackendCapability::HIDDEN_STATE && is_recurrent())
              || (cap == BackendCapability::VISION
                  && !config().mmproj_path.empty())
              || (cap == BackendCapability::AUDIO
                  && mtmd_ctx_ != nullptr
                  && mtmd_support_audio(mtmd_ctx_))
              || (cap == BackendCapability::SPECULATIVE_DECODING
                  && !is_recurrent());
    }
    return result;
}

/**
 * @brief Return backend name.
 * @return "llama.cpp".
 * @req REQ-INFER-024
 * @version 1.9.13
 */
std::string LlamaCppBackend::do_backend_name() const {
    return "llama.cpp";
}

/**
 * @brief Device (non-host) memory a llama context holds (gh#242).
 *
 * llama_get_memory_breakdown (llama-ext.h, used by llama.cpp's own
 * common/fit.cpp) reports the model, context and compute bytes per buffer
 * type. Host buffer types are CPU memory and are excluded.
 *
 * @param ctx Context, or nullptr.
 * @return Bytes in device buffers; 0 for nullptr or a CPU-only context.
 * @utility
 * @version 2.15.0
 */
static uint64_t device_memory_bytes(const llama_context* ctx) {
    uint64_t total = 0;
    if (ctx != nullptr) {
        for (const auto& [buft, mb] : llama_get_memory_breakdown(ctx)) {
            if (!ggml_backend_buft_is_host(buft)) { total += mb.total(); }
        }
    }
    return total;
}

/**
 * @brief Populate backend metadata from llama.cpp model.
 * @return BackendInfo with model-specific details.
 * @req REQ-INFER-024
 *
 * v2.15.0 (gh#242): vram_bytes is the device memory the contexts hold.
 * @version 2.15.0
 */
BackendInfo LlamaCppBackend::do_info() const {
    BackendInfo bi;
    bi.name = "llama.cpp";
#if defined(ENTROPIC_BACKEND_CUDA)
    bi.compute_device = "cuda";
#elif defined(ENTROPIC_BACKEND_VULKAN)
    bi.compute_device = "vulkan";
#else
    bi.compute_device = "cpu";
#endif
    bi.model_format = "gguf";

    if (state() != ModelState::COLD && model_ != nullptr) {
        bi.architecture = is_recurrent() ? "recurrent" : "transformer";
        bi.max_context_length =
            is_recurrent() ? -1 : config().context_length;
        bi.parameter_count = llama_model_n_params(model_);
        // gh#242 (v2.15.0): was hard-coded 0, so the model suite's leak watch
        // could never fire (and missed #240). Device buffers of the target's
        // context and of the MTP head's.
        bi.vram_bytes = device_memory_bytes(ctx_) + device_memory_bytes(mtp_draft_ctx_);
        bi.ram_bytes = llama_model_size(model_);

        char desc[256] = {};
        llama_model_desc(model_, desc, sizeof(desc));
        bi.quantization = desc;
    }
    return bi;
}

/**
 * @brief Clear KV cache or recurrent hidden state.
 * @param seq_id Sequence ID, or -1 for all sequences.
 * @return true on success.
 * @req REQ-INFER-024
 * @version 1.9.13
 */
bool LlamaCppBackend::do_clear_state(int seq_id) {
    if (ctx_ == nullptr) {
        return false;
    }
    auto mem = llama_get_memory(ctx_);
    if (seq_id < 0) {
        llama_memory_clear(mem, true);
    } else {
        llama_memory_seq_rm(mem, seq_id, -1, -1);
    }
    return true;
}

/**
 * @brief Capture one sequence's KV cache via llama_state_seq_get_data.
 *
 * gh#23 MVP item 13 (v2.3.25 + v2.4.0). v2.3.25 shipped the C API
 * surface (`entropic_state_save` / `entropic_state_load`) but the
 * backend layer was never overridden — the base-class stub returned
 * false, so the C API always reported `ENTROPIC_ERROR_INTERNAL`
 * against a real model. The v2.4.0 minor-release ceremony surfaced
 * this; the fix wires llama.cpp's sequence-scoped state API here.
 *
 * @param seq_id llama sequence id (the C API path passes 0).
 * @param buffer Output; resized to the exact state size.
 * @return true when llama.cpp emitted the full sized blob.
 * @req REQ-INFER-024
 * @version 2.4.0
 */
bool LlamaCppBackend::do_save_state(
    int seq_id, std::vector<uint8_t>& buffer) const {
    if (ctx_ == nullptr) { return false; }
    size_t sz = llama_state_seq_get_size(
        ctx_, static_cast<llama_seq_id>(seq_id));
    if (sz == 0) { return false; }
    buffer.resize(sz);
    size_t written = llama_state_seq_get_data(
        ctx_, buffer.data(), sz,
        static_cast<llama_seq_id>(seq_id));
    return written == sz;
}

/**
 * @brief Restore one sequence's KV cache via llama_state_seq_set_data.
 *
 * gh#23 MVP item 13 (v2.4.0 follow-up to v2.3.25).
 *
 * @param seq_id llama sequence id.
 * @param buffer Bytes captured by a prior `do_save_state` against the
 *               SAME model + same llama.cpp commit pin.
 * @return true when llama_state_seq_set_data reports a non-zero
 *         accepted size (per the llama.cpp contract: positive=ok,
 *         zero=failed to load).
 * @req REQ-INFER-024
 * @version 2.4.0
 */
bool LlamaCppBackend::do_restore_state(
    int seq_id, const std::vector<uint8_t>& buffer) {
    if (ctx_ == nullptr || buffer.empty()) { return false; }
    size_t result = llama_state_seq_set_data(
        ctx_, buffer.data(), buffer.size(),
        static_cast<llama_seq_id>(seq_id));
    return result > 0;
}

} // namespace entropic
