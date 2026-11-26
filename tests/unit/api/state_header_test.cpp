// SPDX-License-Identifier: Apache-2.0
/**
 * @file state_header_test.cpp
 * @brief A saved KV state names what wrote it, and a mismatch is refused
 *        before any model loads (gh#146).
 *
 * entropic_state_load handed the file's bytes straight to
 * llama_state_seq_set_data. A blob from another model, another llama.cpp pin
 * or other cache types was refused as a bare INTERNAL, or decoded into
 * silently wrong output.
 *
 * @version 2.14.8
 */

#include <catch2/catch_test_macros.hpp>
#include <entropic/entropic.h>

#include "engine_handle.h"
#include "state_header.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using entropic::StateIdentity;

namespace {

/**
 * @brief An identity with every field set.
 * @return The identity.
 * @utility
 * @version 2.14.8
 */
StateIdentity sample() {
    StateIdentity id;
    id.model = "gguf:1f2e3d4c5b6a7980";
    id.llama_revision = "fb27a525";
    id.cache_type_k = "f16";
    id.cache_type_v = "q8_0";
    return id;
}

}  // namespace

SCENARIO("v2.14.8: a state header round-trips and leaves the payload after it",
         "[api][state][gh146][2.14.8][REQ-INFER-024]") {
    const std::vector<uint8_t> payload = {1, 2, 3, 4, 5};
    auto blob = entropic::state_header_bytes(sample());
    blob.insert(blob.end(), payload.begin(), payload.end());
    StateIdentity got;
    size_t at = 0;
    REQUIRE(entropic::read_state_header(blob, got, at).empty());
    CHECK(got.model == sample().model);
    CHECK(got.cache_type_v == "q8_0");
    CHECK(std::vector<uint8_t>(blob.begin() + static_cast<long>(at), blob.end())
          == payload);
}

SCENARIO("v2.14.8: a blob without a header is named as written before v2.14.8",
         "[api][state][gh146][2.14.8][REQ-INFER-024]") {
    StateIdentity got;
    size_t at = 0;
    const auto err = entropic::read_state_header({0x47, 0x47, 0x53, 0x51}, got, at);
    CHECK(err.find("no entropic state header") != std::string::npos);
}

SCENARIO("v2.14.8: each disagreeing field is named",
         "[api][state][gh146][2.14.8][REQ-INFER-024]") {
    const auto want = sample();
    CHECK(entropic::state_identity_mismatch(want, want).empty());
    auto other = want;
    other.model = "gguf:0000000000000000";
    CHECK(entropic::state_identity_mismatch(want, other).find("model")
          != std::string::npos);
    other = want;
    other.llama_revision = "deadbeef";
    CHECK(entropic::state_identity_mismatch(want, other).find("llama.cpp revision")
          != std::string::npos);
    other = want;
    other.cache_type_k = "q4_0";
    CHECK(entropic::state_identity_mismatch(want, other).find("cache_type_k")
          != std::string::npos);
}

SCENARIO("v2.14.8: entropic_state_load refuses a stale blob before loading a model",
         "[api][state][gh146][2.14.8][REQ-INFER-024]") {
    namespace fs = std::filesystem;
    auto dir = fs::temp_directory_path() / "entropic_v2148_state";
    fs::create_directories(dir);
    auto gguf = dir / "m.gguf";
    { std::ofstream touch(gguf); }
    nlohmann::json cfg = {
        {"log_level", "WARN"},
        {"models", {{"default", "lead"}, {"defer_load", true},
                    {"lead", {{"path", gguf.string()}, {"gpu_layers", 0}}}}},
        {"routing", {{"fallback_tier", "lead"}}}};
    entropic_handle_t h = nullptr;
    REQUIRE(entropic_create(&h) == ENTROPIC_OK);
    REQUIRE(entropic_configure(h, cfg.dump().c_str()) == ENTROPIC_OK);
    WHEN("the file has no header (a pre-v2.14.8 save)") {
        const auto blob = dir / "old.kv";
        { std::ofstream f(blob, std::ios::binary); f << "raw llama state"; }
        CHECK(entropic_state_load(h, "lead", blob.string().c_str())
              == ENTROPIC_ERROR_STATE_INCOMPATIBLE);
        CHECK(std::string(entropic_last_error(h)).find("no entropic state header")
              != std::string::npos);
    }
    WHEN("the header names another llama.cpp revision") {
        auto id = sample();
        id.llama_revision = "0000000";
        auto bytes = entropic::state_header_bytes(id);
        const auto blob = dir / "stale.kv";
        {
            std::ofstream f(blob, std::ios::binary);
            f.write(reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
            f << "payload";
        }
        CHECK(entropic_state_load(h, "lead", blob.string().c_str())
              == ENTROPIC_ERROR_STATE_INCOMPATIBLE);
        CHECK(h->orchestrator->get_backend("lead")->state()
              == entropic::ModelState::COLD);  // nothing was loaded
    }
    entropic_destroy(h);
    fs::remove_all(dir);
}
