// SPDX-License-Identifier: Apache-2.0
/**
 * @file mtp_repack_test.cpp
 * @brief An MTP tier loads without CPU weight repacking (gh#235).
 *
 * With either the target or its head repacked, every MTP draft was
 * rejected (E4B, 0 of 1024; 32 of 176 with both unrepacked). The CPU
 * handle of test-v2147-two-devices decoded at 2 tok/s into its timeout.
 *
 * @version 2.14.7
 */

#include "mtp_repack.h"

#include <catch2/catch_test_macros.hpp>

using namespace entropic;

SCENARIO("v2.14.7: a tier that runs MTP is loaded without CPU repacking",
         "[inference][mtp][gh235][2.14.7][REQ-INFER-015]") {
    ParsedConfig cfg;
    cfg.models.tiers["lead"] = TierConfig{};
    cfg.models.tiers["eng"] = TierConfig{};
    cfg.models.tiers["eng"].speculative_mtp = true;
    WHEN("only one tier opts in") {
        auto changed = disable_repack_for_mtp_tiers(cfg);
        CHECK(changed == std::vector<std::string>{"eng"});
        CHECK_FALSE(cfg.models.tiers["eng"].cpu_weight_repack);
        CHECK(cfg.models.tiers["lead"].cpu_weight_repack);
    }
    WHEN("the global flag is on and one tier opts out") {
        cfg.inference.speculative.mtp = true;
        cfg.models.tiers["eng"].speculative_mtp = false;
        disable_repack_for_mtp_tiers(cfg);
        CHECK_FALSE(cfg.models.tiers["lead"].cpu_weight_repack);
        CHECK(cfg.models.tiers["eng"].cpu_weight_repack);
    }
}

SCENARIO("v2.14.7: CPU-resident target weights are recognised",
         "[inference][mtp][gh235][2.14.7][REQ-INFER-015]") {
    CHECK(target_weights_on_cpu(0, 0, 42, true));        // CPU-only tier
    CHECK(target_weights_on_cpu(20, 0, 42, true));       // partial offload
    CHECK(target_weights_on_cpu(-1, 5, 42, true));       // experts on host
    CHECK(target_weights_on_cpu(-1, 0, 42, false));      // no GPU in the build
    CHECK_FALSE(target_weights_on_cpu(-1, 0, 42, true)); // fully resident
    CHECK_FALSE(target_weights_on_cpu(99, 0, 42, true));
}
