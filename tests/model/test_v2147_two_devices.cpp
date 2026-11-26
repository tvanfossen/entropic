// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2147_two_devices.cpp
 * @brief Model test: two handles generate at once, one on the CPU with an
 *        MTP head and one on the GPU (gh#235, requested by sassafras-studio).
 *
 * Handles are documented as independent, but no real-model test ran two at
 * once on different devices. Handle A: E4B QAT Q4 with its MTP head, every
 * layer on the CPU (gpu_layers 0, head too). Handle B: 26B-A4B IQ2_M on the
 * GPU, placed by gpu_layers auto. Both run a turn concurrently through the
 * full facade (entropic_create, entropic_configure_dir, entropic_run).
 * Both must answer correctly, and the CPU handle's speculative decode must
 * actually run.
 *
 * @version 2.14.7
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "model_test_context.h"  // start_test_log/test_log_contains/end_test_log

#include "final_text.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {

/**
 * @brief Write a file, creating its directory.
 * @param p Path.
 * @param content Text.
 * @utility
 * @version 2.14.7
 */
void write_file(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << content;
}

/**
 * @brief A one-tier config directory for a handle.
 * @param dir Directory to write.
 * @param model_block The `models.lead` block body (path, placement, ...).
 * @param extra Top-level YAML appended verbatim.
 * @utility
 * @version 2.14.7
 */
void write_handle_dir(const fs::path& dir, const std::string& model_block,
                      const std::string& extra) {
    write_file(dir / "identity_lead.md",
               "---\ntype: identity\nversion: 1\nname: lead\n"
               "focus:\n  - answer briefly\n"
               "allowed_tools:\n  - entropic.complete\n"
               "explicit_completion: false\n---\n"
               "You answer in one short sentence.\n");
    write_file(dir / "config.local.yaml",
               "models:\n  lead:\n" + model_block +
               "    identity: " + (dir / "identity_lead.md").string() + "\n"
               "    adapter: gemma4\n"
               "    context_length: 4096\n"
               "    flash_attn: false\n"
               "    cache_type_k: f16\n"
               "    cache_type_v: f16\n"
               "  default: lead\n"
               "generation:\n  stream_output: false\n" + extra +
               "mcp:\n  working_dir: " + dir.string() + "\n"
               // Kept after the test: llama_ggml.log there records the real
               // model / KV / compute buffer sizes, the evidence for the
               // gpu_layers auto estimate (gh#235 investigation). It is only
               // written with ggml_logging on; the first gate run omitted it.
               "ggml_logging: true\n"
               "log_dir: " + (fs::path(TEST_REPORTS_DIR) / "logs"
                              / ("v2147_two_devices_" + dir.filename().string()))
                                 .string() + "\n"
               "constitutional_validation:\n  enabled: false\n");
}

/// @brief One handle's turn, run on its own thread.
struct Turn {
    entropic_error_t rc = ENTROPIC_ERROR_INVALID_STATE;  ///< entropic_run rc
    std::string answer;                                  ///< Final text
};

/**
 * @brief Configure a handle from @p dir and run one turn.
 * @param dir Config directory.
 * @param prompt User message.
 * @param out Result.
 * @utility
 * @version 2.14.7
 */
void run_handle(const fs::path& dir, const char* prompt, Turn& out) {
    entropic_handle_t h = nullptr;
    if (entropic_create(&h) != ENTROPIC_OK) { return; }
    out.rc = entropic_configure_dir(h, dir.string().c_str());
    char* text = nullptr;
    if (out.rc == ENTROPIC_OK) { out.rc = entropic_run(h, prompt, &text); }
    if (text != nullptr) {
        out.answer = facade_text::extract_final_text(text);
        entropic_free(text);
    }
    entropic_destroy(h);
}

}  // namespace

SCENARIO("v2.14.7: a CPU handle with MTP and a GPU handle generate at once",
         "[model][multi-handle][mtp][gh235][2.14.7]")
{
    const char* home = std::getenv("HOME");
    REQUIRE(home != nullptr);
    const fs::path models = fs::path(home) / ".entropic" / "models";
    const fs::path e4b = models / "gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf";
    const fs::path head = models / "mtp-gemma-4-E4B-it.gguf";
    const fs::path a4b = models / "gemma-4-26B-A4B-it-UD-IQ2_M.gguf";
    REQUIRE(fs::is_regular_file(e4b));   // a missing model is a failure,
    REQUIRE(fs::is_regular_file(head));  // never a skip
    REQUIRE(fs::is_regular_file(a4b));

    const fs::path root = fs::temp_directory_path() / "entropic_v2147_two_dev";
    fs::remove_all(root);
    write_handle_dir(root / "cpu",
                     "    path: " + e4b.string() + "\n    gpu_layers: 0\n",
                     "inference:\n  speculative:\n    enabled: true\n"
                     "    mtp: true\n    n_draft: 8\n    draft:\n"
                     "      path: " + head.string() + "\n"
                     "      gpu_layers: 0\n");
    write_handle_dir(root / "gpu",
                     "    path: " + a4b.string() + "\n    gpu_layers: auto\n",
                     "");
    setenv("ENTROPIC_DATA_DIR",
           (fs::path(MODEL_PATH) / "data").string().c_str(), 1);
    start_test_log("v2147_two_devices");

    Turn cpu_turn;
    Turn gpu_turn;
    std::thread cpu([&] {
        run_handle(root / "cpu", "What is the capital of France? One word.",
                   cpu_turn);
    });
    std::thread gpu([&] {
        run_handle(root / "gpu", "What is 7 times 6? Answer with the number.",
                   gpu_turn);
    });
    cpu.join();
    gpu.join();

    INFO("cpu rc=" << cpu_turn.rc << " answer=[" << cpu_turn.answer
         << "]\ngpu rc=" << gpu_turn.rc << " answer=[" << gpu_turn.answer
         << "]");
    CHECK(cpu_turn.rc == ENTROPIC_OK);
    CHECK(gpu_turn.rc == ENTROPIC_OK);
    CHECK(cpu_turn.answer.find("Paris") != std::string::npos);
    CHECK(gpu_turn.answer.find("42") != std::string::npos);
    // Engagement: the CPU handle's speculative kernel ran (gh#110's line).
    CHECK(test_log_contains("v2147_two_devices", "Speculative: generated="));
    end_test_log();
    fs::remove_all(root);
}
