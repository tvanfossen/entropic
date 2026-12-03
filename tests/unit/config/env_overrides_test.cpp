// SPDX-License-Identifier: Apache-2.0
/**
 * @file env_overrides_test.cpp
 * @brief BDD tests for ENTROPIC_* environment variable overrides.
 * @version 1.10.0
 */

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <entropic/config/loader.h>
#include <cstdlib>

using Catch::Approx;

/**
 * @brief RAII guard for setting and restoring an environment variable.
 * @version 1.10.0
 * @internal
 */
struct EnvGuard {
    std::string name;
    std::string old_val;
    bool had_old;

    /**
     * @brief Set env var, save previous value.
     * @param n Variable name.
     * @param val Value to set.
     * @version 1.10.0
     * @internal
     */
    EnvGuard(const char* n, const char* val) : name(n) {
        const char* prev = std::getenv(n);
        had_old = (prev != nullptr);
        if (had_old) { old_val = prev; }
        setenv(n, val, 1);
    }

    ~EnvGuard() {
        if (had_old) {
            setenv(name.c_str(), old_val.c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }
};

SCENARIO("ENTROPIC_LOG_LEVEL overrides config", "[config][env][REQ-CFG-001]") {
    GIVEN("a default config") {
        entropic::ParsedConfig config;
        config.log_level = "info";

        WHEN("ENTROPIC_LOG_LEVEL is set to debug") {
            EnvGuard guard("ENTROPIC_LOG_LEVEL", "debug");
            entropic::config::apply_env_overrides(config);

            THEN("log_level is overridden") {
                REQUIRE(config.log_level == "debug");
            }
        }
    }
}

SCENARIO("ENTROPIC_ROUTING__ENABLED overrides routing flag", "[config][env][REQ-CFG-001]") {
    GIVEN("a config with routing enabled") {
        entropic::ParsedConfig config;
        config.routing.enabled = true;

        WHEN("env var set to false") {
            EnvGuard guard("ENTROPIC_ROUTING__ENABLED", "false");
            entropic::config::apply_env_overrides(config);

            THEN("routing is disabled") {
                REQUIRE(config.routing.enabled == false);
            }
        }
    }
}

SCENARIO("ENTROPIC_COMPACTION__THRESHOLD_PERCENT overrides threshold",
         "[config][env][REQ-CFG-001]") {
    GIVEN("a config with default compaction threshold") {
        entropic::ParsedConfig config;
        config.compaction.threshold_percent = 75.0f;

        WHEN("env var set to 50") {
            EnvGuard guard("ENTROPIC_COMPACTION__THRESHOLD_PERCENT", "50");
            entropic::config::apply_env_overrides(config);

            THEN("threshold is updated") {
                REQUIRE(config.compaction.threshold_percent == Approx(50.0f));
            }
        }
    }
}

SCENARIO("Unset env vars leave config unchanged", "[config][env][REQ-CFG-001]") {
    GIVEN("a config with known values and no env vars set") {
        entropic::ParsedConfig config;
        config.log_level = "warn";
        config.routing.enabled = true;
        config.compaction.threshold_percent = 80.0f;

        WHEN("apply_env_overrides is called") {
            entropic::config::apply_env_overrides(config);

            THEN("all values remain unchanged") {
                REQUIRE(config.log_level == "warn");
                REQUIRE(config.routing.enabled == true);
                REQUIRE(config.compaction.threshold_percent == Approx(80.0f));
            }
        }
    }
}

// ── v2.3.10: coverage for remaining ENTROPIC_* env vars ────────

SCENARIO("ENTROPIC_MODELS__DEFAULT overrides default tier",
         "[config][env][v2.3.10][REQ-CFG-001]") {
    GIVEN("a config with a non-default tier name") {
        entropic::ParsedConfig config;
        config.models.default_tier = "lead";

        WHEN("ENTROPIC_MODELS__DEFAULT is set") {
            EnvGuard guard("ENTROPIC_MODELS__DEFAULT", "researcher");
            entropic::config::apply_env_overrides(config);

            THEN("default tier reflects env value") {
                REQUIRE(config.models.default_tier == "researcher");
            }
        }
    }
}

SCENARIO("ENTROPIC_ROUTING__FALLBACK_TIER overrides fallback",
         "[config][env][v2.3.10][REQ-CFG-001]") {
    GIVEN("a config with a default fallback tier") {
        entropic::ParsedConfig config;
        config.routing.fallback_tier = "lead";

        WHEN("ENTROPIC_ROUTING__FALLBACK_TIER is set") {
            EnvGuard guard("ENTROPIC_ROUTING__FALLBACK_TIER", "eng");
            entropic::config::apply_env_overrides(config);

            THEN("fallback tier reflects env value") {
                REQUIRE(config.routing.fallback_tier == "eng");
            }
        }
    }
}

SCENARIO("ENTROPIC_COMPACTION__ENABLED toggles compaction",
         "[config][env][v2.3.10][REQ-CFG-001]") {
    GIVEN("a config with compaction enabled") {
        entropic::ParsedConfig config;
        config.compaction.enabled = true;

        WHEN("ENTROPIC_COMPACTION__ENABLED is set to false") {
            EnvGuard guard("ENTROPIC_COMPACTION__ENABLED", "false");
            entropic::config::apply_env_overrides(config);

            THEN("compaction is disabled") {
                REQUIRE(config.compaction.enabled == false);
            }
        }
    }

    GIVEN("a config with compaction disabled") {
        entropic::ParsedConfig config;
        config.compaction.enabled = false;

        WHEN("ENTROPIC_COMPACTION__ENABLED is set to 1") {
            EnvGuard guard("ENTROPIC_COMPACTION__ENABLED", "1");
            entropic::config::apply_env_overrides(config);

            THEN("compaction is enabled (parse_bool accepts '1')") {
                REQUIRE(config.compaction.enabled == true);
            }
        }
    }
}

SCENARIO("ENTROPIC_VRAM_RESERVE_MB overrides VRAM reserve",
         "[config][env][v2.3.10][REQ-CFG-001]") {
    GIVEN("a default config") {
        entropic::ParsedConfig config;

        WHEN("ENTROPIC_VRAM_RESERVE_MB is set to 2048") {
            EnvGuard guard("ENTROPIC_VRAM_RESERVE_MB", "2048");
            entropic::config::apply_env_overrides(config);

            THEN("vram_reserve_mb reflects env value") {
                REQUIRE(config.vram_reserve_mb == 2048);
            }
        }
    }
}

SCENARIO("ENTROPIC_CONFIG_DIR overrides config_dir path",
         "[config][env][v2.3.10][REQ-CFG-001]") {
    GIVEN("a default config") {
        entropic::ParsedConfig config;

        WHEN("ENTROPIC_CONFIG_DIR is set") {
            EnvGuard guard("ENTROPIC_CONFIG_DIR", "/tmp/entropic-test");
            entropic::config::apply_env_overrides(config);

            THEN("config_dir is updated") {
                REQUIRE(config.config_dir == "/tmp/entropic-test");
            }
        }
    }
}

SCENARIO("parse_bool accepts every truth alias",
         "[config][env][v2.3.10][parse_bool][REQ-CFG-001]") {
    // parse_bool is internal but is exercised transitively via
    // ENTROPIC_ROUTING__ENABLED and ENTROPIC_COMPACTION__ENABLED.
    // Cover each alias once so the four branches of parse_bool
    // (true/True/TRUE, yes, 1, else=false) all execute.
    entropic::ParsedConfig config;

    GIVEN("env value 'true'") {
        EnvGuard g("ENTROPIC_ROUTING__ENABLED", "true");
        entropic::config::apply_env_overrides(config);
        THEN("routing enables") { REQUIRE(config.routing.enabled == true); }
    }

    GIVEN("env value 'True'") {
        config.routing.enabled = false;
        EnvGuard g("ENTROPIC_ROUTING__ENABLED", "True");
        entropic::config::apply_env_overrides(config);
        THEN("routing enables") { REQUIRE(config.routing.enabled == true); }
    }

    GIVEN("env value 'yes'") {
        config.routing.enabled = false;
        EnvGuard g("ENTROPIC_ROUTING__ENABLED", "yes");
        entropic::config::apply_env_overrides(config);
        THEN("routing enables") { REQUIRE(config.routing.enabled == true); }
    }

    GIVEN("env value 'no' (falsy alias)") {
        config.routing.enabled = true;
        EnvGuard g("ENTROPIC_ROUTING__ENABLED", "no");
        entropic::config::apply_env_overrides(config);
        THEN("routing disables (not a recognized truthy alias)") {
            REQUIRE(config.routing.enabled == false);
        }
    }
}
