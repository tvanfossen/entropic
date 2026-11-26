// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_gh58_two_gpu_handles.cpp
 * @brief Model test: two GPU-resident handles configure and run in one
 *        process (gh#58).
 *
 * v2.14.8 (gh#258): moved here from tests/unit/api/multi_handle_test.cpp.
 * There it was tagged [.gpu][.realmodel], so Catch2 hid it and no gate ran
 * it. The model defaults to ~/.entropic/models/Qwen3.5-0.8B-Q8_0.gguf
 * (ENTROPIC_TEST_GPU_MODEL overrides; ENTROPIC_TEST_GPU_MODEL_B sets a
 * different second model).
 *
 * @version 2.14.8
 */

#include <catch2/catch_test_macros.hpp>
#include <entropic/entropic.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {
std::string make_gpu_config(const std::string& model_path,
                            const std::string& log_dir,
                            int gpu_layers) {
    char buf[2048];
    std::snprintf(buf, sizeof(buf),
        "{"
        "\"log_level\":\"info\","
        "\"log_dir\":\"%s\","
        "\"ggml_logging\":true,"
        "\"models\":{"
            "\"default\":\"lead\","
            "\"lead\":{"
                "\"path\":\"%s\","
                "\"adapter\":\"qwen35\","
                "\"context_length\":8192,"
                "\"gpu_layers\":%d,"
                "\"cache_type_k\":\"q8_0\","
                "\"cache_type_v\":\"q8_0\","
                "\"flash_attn\":true"
            "}"
        "}"
        "}",
        log_dir.c_str(), model_path.c_str(), gpu_layers);
    return std::string(buf);
}
}  // namespace

SCENARIO("Two GPU-resident handles can coexist (v2.2.8 target)",
         "[model][api][gh58][multi-handle][2.14.8][REQ-API-003]") {
    const char* override_path = std::getenv("ENTROPIC_TEST_GPU_MODEL");
    std::string model_path;
    if (override_path) {
        model_path = override_path;
    } else {
        const char* home = std::getenv("HOME");
        model_path = std::string(home ? home : "/tmp")
                   + "/.entropic/models/Qwen3.5-0.8B-Q8_0.gguf";
    }

    // Allow a distinct second-model override to exercise the
    // consumer's qwen+gemma scenario.
    const char* override_path_b = std::getenv("ENTROPIC_TEST_GPU_MODEL_B");
    std::string model_path_b = override_path_b ? override_path_b : model_path;

    // gh#258: a missing model is a failure, never a skip.
    REQUIRE(std::filesystem::is_regular_file(model_path));
    GIVEN("two handles configured with the same model on GPU") {
        auto cfg1 = make_gpu_config(model_path, "/tmp/entropic-gh58-h1", -1);
        auto cfg2 = make_gpu_config(model_path_b, "/tmp/entropic-gh58-h2", -1);

        entropic_handle_t h1 = nullptr;
        entropic_handle_t h2 = nullptr;
        REQUIRE(entropic_create(&h1) == ENTROPIC_OK);
        REQUIRE(entropic_create(&h2) == ENTROPIC_OK);

        WHEN("both are configured with gpu_layers=-1") {
            auto e1 = entropic_configure(h1, cfg1.c_str());
            auto e2 = entropic_configure(h2, cfg2.c_str());

            THEN("both succeed (no second-handle GPU activation failure)") {
                INFO("h1 last_error: "
                     << (entropic_last_error(h1) ?
                         entropic_last_error(h1) : "(null)"));
                INFO("h2 last_error: "
                     << (entropic_last_error(h2) ?
                         entropic_last_error(h2) : "(null)"));
                REQUIRE(e1 == ENTROPIC_OK);
                REQUIRE(e2 == ENTROPIC_OK);
            }

            AND_WHEN("each handle runs a short prompt") {
                if (e1 == ENTROPIC_OK && e2 == ENTROPIC_OK) {
                    char* r1 = nullptr;
                    char* r2 = nullptr;
                    auto run1 = entropic_run(h1, "hi", &r1);
                    auto run2 = entropic_run(h2, "hi", &r2);
                    THEN("both runs produce output without throwing") {
                        INFO("h1 run err=" << run1 << " last="
                             << (entropic_last_error(h1) ?
                                 entropic_last_error(h1) : ""));
                        INFO("h2 run err=" << run2 << " last="
                             << (entropic_last_error(h2) ?
                                 entropic_last_error(h2) : ""));
                        REQUIRE(run1 == ENTROPIC_OK);
                        REQUIRE(run2 == ENTROPIC_OK);
                    }
                    if (r1) { entropic_free(r1); }
                    if (r2) { entropic_free(r2); }
                }
            }
        }

        entropic_destroy(h1);
        entropic_destroy(h2);
    }
}
