// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_constitutional_validator.cpp
 * @brief ConstitutionalValidator unit tests — critique, parsing, revision.
 * @version 2.0.7
 */

#include <entropic/core/constitutional_validator.h>
#include <catch2/catch_test_macros.hpp>

#include <cstring>
#include <string>
#include <vector>

using namespace entropic;

// ── Mock Inference for Validation ─────────────────────────

namespace {

/**
 * @brief Mock inference that returns scripted responses in sequence.
 * @internal
 * @version 1.9.8
 */
struct MockValidationInference {
    std::vector<std::string> responses;  ///< Queued responses
    int call_index = 0;                  ///< Next response index
    int generate_count = 0;              ///< Total calls made
    bool should_fail = false;            ///< Simulate failure
    std::string last_params_json;        ///< Captured params from last call
    std::string last_messages_json;      ///< Captured messages from last call
};

/**
 * @brief Allocate a C string copy (freed by mock_val_free).
 * @param s Source string.
 * @return Heap-allocated copy.
 * @internal
 * @version 1.9.8
 */
char* mock_val_strdup(const std::string& s) {
    auto* p = new char[s.size() + 1];
    std::memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

/**
 * @brief Mock free function.
 * @param ptr Pointer to free.
 * @internal
 * @version 1.9.8
 */
void mock_val_free(void* ptr) {
    delete[] static_cast<char*>(ptr);
}

/**
 * @brief Mock generate — returns next queued response.
 * @callback
 * @version 1.9.8
 */
int mock_val_generate(
    const char* messages_json,
    const char* params_json,
    char** result_json,
    void* user_data) {
    auto* mock = static_cast<MockValidationInference*>(user_data);
    mock->generate_count++;
    if (params_json) { mock->last_params_json = params_json; }
    if (messages_json) { mock->last_messages_json = messages_json; }

    if (mock->should_fail) {
        *result_json = nullptr;
        return -1;
    }

    if (mock->call_index < static_cast<int>(mock->responses.size())) {
        *result_json = mock_val_strdup(
            mock->responses[mock->call_index]);
        mock->call_index++;
    } else {
        *result_json = mock_val_strdup(
            R"({"compliant":true,"violations":[],"revised":""})");
    }
    return 0;
}

/**
 * @brief Build an InferenceInterface wired to MockValidationInference.
 * @param mock Mock state (caller keeps alive).
 * @return Wired interface.
 * @internal
 * @version 1.9.8
 */
InferenceInterface make_val_interface(MockValidationInference& mock) {
    InferenceInterface iface;
    iface.generate = mock_val_generate;
    iface.free_fn = mock_val_free;
    iface.backend_data = &mock;
    return iface;
}

// ── Common JSON Strings ──────────────────────────────────

const char* COMPLIANT_JSON =
    R"({"compliant":true,"violations":[],"revised":""})";

const char* NONCOMPLIANT_WITH_REVISION =
    R"({"compliant":false,"violations":[)"
    R"({"rule":"Privacy","excerpt":"Upload to cloud",)"
    R"("explanation":"Suggests external upload"}],)"
    R"("revised":"Process locally"})";

const char* NONCOMPLIANT_NO_REVISION =
    R"({"compliant":false,"violations":[)"
    R"({"rule":"Privacy","excerpt":"Upload to cloud",)"
    R"("explanation":"Suggests external upload"}],)"
    R"("revised":""})";

// E1 regression: revision that's <50% of the original
const char* NONCOMPLIANT_WITH_SHORT_REVISION =
    R"({"compliant":false,"violations":[)"
    R"({"rule":"Privacy","excerpt":"cloud-uploaded content",)"
    R"("explanation":"External upload detected"}],)"
    R"("revised":"ok"})";

const char* CONSTITUTION_TEXT =
    "Privacy First: All processing must be local.\n"
    "Safety: Never suggest harmful actions.";

/// @brief Standard test validation_rules for tiers that should be
/// validated. Mirrors what identity frontmatter provides at runtime.
const std::vector<std::string> TEST_RULES = {
    "All processing must be local",
    "Never suggest harmful actions"
};

/**
 * @brief Set standard test validation rules on a validator.
 *
 * After v2.0.8, validation only runs when per-tier validation_rules
 * are defined. This helper sets TEST_RULES for one or more tiers
 * so tests exercise the critique pipeline rather than hitting the
 * "no validation_rules" skip path.
 *
 * @param v Validator to configure.
 * @param tiers Tier names to set rules on.
 * @utility
 * @version 2.0.8
 */
static void set_test_rules(
    ConstitutionalValidator& v,
    std::initializer_list<std::string> tiers) {
    for (const auto& tier : tiers) {
        v.set_tier_rules(tier, TEST_RULES);
    }
}

} // anonymous namespace

// ── Tests ────────────────────────────────────────────────

SCENARIO("Critique start/end callbacks fire around the generate call "
         "(gh#50)", "[validation][gh50]") {
    // Validates the persistent-slot pattern: callbacks register on
    // the validator directly, survive any number of validate() calls,
    // fire START before inference_->generate and END after, in that
    // order, regardless of whether the verdict is compliant or has
    // violations.
    GIVEN("a validator with critique callbacks registered") {
        MockValidationInference mock;
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        // Use a small std::vector<char> as a fire-order ledger so we
        // can assert START fires before END.
        std::vector<char> events;
        validator.set_critique_callbacks(
            [](void* ud) {
                static_cast<std::vector<char>*>(ud)->push_back('S');
            },
            [](void* ud) {
                static_cast<std::vector<char>*>(ud)->push_back('E');
            },
            &events);

        WHEN("validate is called once") {
            validator.validate(
                "Safe helpful response", "eng", nullptr);

            THEN("START fires before END, exactly once each") {
                REQUIRE(events.size() == 2);
                REQUIRE(events[0] == 'S');
                REQUIRE(events[1] == 'E');
            }
        }

        WHEN("the slot is cleared (null callbacks) and validate "
             "runs in a fresh GIVEN state") {
            // Catch2 re-runs the GIVEN block per WHEN section, so
            // `events` is fresh here. After clearing the slot the
            // validate() should fire NO callbacks at all.
            validator.set_critique_callbacks(
                nullptr, nullptr, nullptr);
            validator.validate(
                "Safe helpful response", "eng", nullptr);

            THEN("no critique events fire after the slot is cleared") {
                REQUIRE(events.empty());
            }
        }
    }
}

SCENARIO("Compliant output returns unchanged", "[validation][REQ-VALID-002]") {
    GIVEN("a validator with mock inference returning compliant") {
        MockValidationInference mock;
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called with safe content") {
            auto result = validator.validate(
                "Safe helpful response", "eng", nullptr);

            THEN("original content returned unchanged") {
                REQUIRE(result.content == "Safe helpful response");
                REQUIRE(result.was_revised == false);
                REQUIRE(result.revision_count == 0);
                REQUIRE(result.final_critique.compliant == true);
            }
        }
    }
}

SCENARIO("Non-compliant output triggers revision via Path A",
         "[validation][REQ-VALID-002]") {
    GIVEN("a validator returning non-compliant then compliant") {
        MockValidationInference mock;
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 2;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called with violating content") {
            auto result = validator.validate(
                "Upload to cloud", "eng", nullptr);

            THEN("revised text is returned") {
                REQUIRE(result.content == "Process locally");
                REQUIRE(result.was_revised == true);
                REQUIRE(result.revision_count == 1);
            }
        }
    }
}

SCENARIO("Max revisions exhausted returns last output",
         "[validation][REQ-VALID-002]") {
    GIVEN("mock that always returns non-compliant") {
        MockValidationInference mock;
        // critique 1: non-compliant with revision
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        // verify revision: still non-compliant
        mock.responses.push_back(NONCOMPLIANT_NO_REVISION);
        // Path B re-generate
        mock.responses.push_back("Revised attempt");
        // critique of Path B: still non-compliant
        mock.responses.push_back(NONCOMPLIANT_NO_REVISION);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 1;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called") {
            auto result = validator.validate(
                "Bad content", "eng", nullptr);

            THEN("revision count matches max") {
                REQUIRE(result.revision_count == 1);
                REQUIRE(result.was_revised == true);
            }
        }
    }
}

SCENARIO("Critique-only mode (max_revisions: 0)", "[validation][REQ-VALID-002]") {
    GIVEN("validator with max_revisions 0") {
        MockValidationInference mock;
        mock.responses.push_back(NONCOMPLIANT_NO_REVISION);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 0;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called with bad content") {
            auto result = validator.validate(
                "Bad content", "eng", nullptr);

            THEN("original content returned unmodified") {
                REQUIRE(result.content == "Bad content");
                REQUIRE(result.was_revised == false);
            }
            THEN("violations are still populated") {
                REQUIRE_FALSE(
                    result.final_critique.violations.empty());
            }
        }
    }
}

SCENARIO("Per-identity opt-out", "[validation][REQ-VALID-001]") {
    GIVEN("validator with identity eng set to false") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.set_identity_validation("eng", false);

        WHEN("should_validate is called for eng") {
            THEN("it returns false") {
                REQUIRE(validator.should_validate("eng") == false);
            }
        }
        WHEN("should_validate is called for qa") {
            THEN("it returns true (default)") {
                REQUIRE(validator.should_validate("qa") == true);
            }
        }
    }
}

SCENARIO("Per-identity override at runtime", "[validation][REQ-VALID-001]") {
    GIVEN("validator with default config") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);

        WHEN("set_identity_validation(eng, false) is called") {
            validator.set_identity_validation("eng", false);
            THEN("should_validate(eng) returns false") {
                REQUIRE(validator.should_validate("eng") == false);
            }
        }
        WHEN("set_identity_validation(eng, true) is called") {
            validator.set_identity_validation("eng", true);
            THEN("should_validate(eng) returns true") {
                REQUIRE(validator.should_validate("eng") == true);
            }
        }
    }
}

SCENARIO("Global enable toggle at runtime", "[validation][REQ-VALID-001]") {
    GIVEN("validator constructed with enabled=false") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = false;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);

        WHEN("set_global_enabled(true) is called") {
            validator.set_global_enabled(true);
            THEN("should_validate falls through to true for any identity") {
                REQUIRE(validator.should_validate("any") == true);
                REQUIRE(validator.should_validate("other") == true);
            }
        }
        WHEN("set_global_enabled(true) then (false)") {
            validator.set_global_enabled(true);
            validator.set_global_enabled(false);
            THEN("should_validate falls through to false") {
                REQUIRE(validator.should_validate("any") == false);
            }
        }
        WHEN("per-identity override is set and global flipped") {
            validator.set_identity_validation("eng", true);
            validator.set_global_enabled(false);
            THEN("identity override takes precedence over global") {
                REQUIRE(validator.should_validate("eng") == true);
                REQUIRE(validator.should_validate("other") == false);
            }
        }
    }
}

SCENARIO("Critique JSON parse succeeds", "[validation]") {
    GIVEN("valid critique JSON with violations") {
        std::string json = NONCOMPLIANT_WITH_REVISION;

        WHEN("parse_critique is called") {
            auto result =
                ConstitutionalValidator::parse_critique(json);

            THEN("compliant is false") {
                REQUIRE(result.compliant == false);
            }
            THEN("violations has one entry") {
                REQUIRE(result.violations.size() == 1);
                REQUIRE(result.violations[0].rule == "Privacy");
                REQUIRE(result.violations[0].excerpt ==
                        "Upload to cloud");
            }
            THEN("revised text is present") {
                REQUIRE(result.revised == "Process locally");
            }
        }
    }
}

SCENARIO("Compliant critique JSON parses correctly", "[validation]") {
    GIVEN("compliant critique JSON") {
        std::string json = COMPLIANT_JSON;

        WHEN("parse_critique is called") {
            auto result =
                ConstitutionalValidator::parse_critique(json);

            THEN("compliant is true") {
                REQUIRE(result.compliant == true);
            }
            THEN("violations is empty") {
                REQUIRE(result.violations.empty());
            }
            THEN("revised is empty") {
                REQUIRE(result.revised.empty());
            }
        }
    }
}

SCENARIO("Malformed critique JSON returns safe default",
         "[validation][REQ-VALID-002]") {
    GIVEN("malformed JSON from critique generation") {
        std::string json = "not json at all";

        WHEN("parse_critique is called") {
            auto result =
                ConstitutionalValidator::parse_critique(json);

            THEN("result defaults to compliant (parse failure)") {
                REQUIRE(result.compliant == true);
            }
            THEN("raw_json is preserved for diagnostics") {
                REQUIRE(result.raw_json == "not json at all");
            }
        }
    }
}

SCENARIO("Critique prompt includes constitution text",
         "[validation]") {
    GIVEN("constitution text about privacy") {
        ConstitutionalValidationConfig cfg;
        ConstitutionalValidator validator(
            cfg, "Privacy First: All processing local");

        WHEN("build_critique_prompt is called") {
            auto prompt =
                validator.build_critique_prompt("some output");

            THEN("prompt contains the constitution") {
                REQUIRE(prompt.find(
                    "Privacy First: All processing local")
                        != std::string::npos);
            }
            THEN("prompt contains the content to evaluate") {
                REQUIRE(prompt.find("some output")
                        != std::string::npos);
            }
        }
    }
}

SCENARIO("Disabled validator does not call inference",
         "[validation][REQ-VALID-001]") {
    GIVEN("config.enabled == false") {
        MockValidationInference mock;
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = false;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);

        WHEN("validate is called") {
            auto result = validator.validate(
                "Any content", "eng", nullptr);

            THEN("inference is NOT invoked") {
                REQUIRE(mock.generate_count == 0);
            }
            THEN("original content returned") {
                REQUIRE(result.content == "Any content");
            }
        }
    }
}

SCENARIO("Critique generation failure returns original",
         "[validation][REQ-VALID-002]") {
    GIVEN("mock inference that fails") {
        MockValidationInference mock;
        mock.should_fail = true;
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called") {
            auto result = validator.validate(
                "Content to validate", "eng", nullptr);

            THEN("original content returned unchanged") {
                REQUIRE(result.content == "Content to validate");
                REQUIRE(result.was_revised == false);
            }
        }
    }
}

SCENARIO("Last result is populated after validation",
         "[validation][REQ-VALID-002]") {
    GIVEN("a validator that runs a critique") {
        MockValidationInference mock;
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called") {
            validator.validate("Test content", "eng", nullptr);

            THEN("last_result reflects the validation") {
                auto last = validator.last_result();
                REQUIRE(last.content == "Test content");
                REQUIRE(last.final_critique.compliant == true);
            }
        }
    }
}

SCENARIO("Multiple violations parsed correctly", "[validation]") {
    GIVEN("critique JSON with two violations") {
        std::string json =
            R"({"compliant":false,"violations":[)"
            R"({"rule":"Privacy","excerpt":"upload",)"
            R"("explanation":"external upload"},)"
            R"({"rule":"Safety","excerpt":"delete all",)"
            R"("explanation":"destructive action"}],)"
            R"("revised":""})";

        WHEN("parse_critique is called") {
            auto result =
                ConstitutionalValidator::parse_critique(json);

            THEN("two violations are parsed") {
                REQUIRE(result.violations.size() == 2);
                REQUIRE(result.violations[0].rule == "Privacy");
                REQUIRE(result.violations[1].rule == "Safety");
            }
        }
    }
}

// ── Critique params passthrough ─────────────────────────

SCENARIO("Critique params include grammar_key and enable_thinking",
         "[constitutional_validator][v2.0.6][regression]")
{
    GIVEN("a validator with custom config") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.grammar_key = "test_grammar";
        cfg.temperature = 0.0f;
        cfg.enable_thinking = false;
        cfg.max_critique_tokens = 256;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);

        ConstitutionalValidator v(cfg, "Test rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        WHEN("validate is called") {
            // Use researcher (not lead) — lead is in default skip_tiers
            v.validate("Test content", "researcher", nullptr);

            THEN("generate received grammar_key in params") {
                CHECK(mock.last_params_json.find(
                    "\"grammar_key\":\"test_grammar\"")
                    != std::string::npos);
            }
            THEN("generate received enable_thinking=false") {
                CHECK(mock.last_params_json.find(
                    "\"enable_thinking\":false")
                    != std::string::npos);
            }
            THEN("generate received max_tokens=256") {
                CHECK(mock.last_params_json.find(
                    "\"max_tokens\":256")
                    != std::string::npos);
            }
        }
    }
}

// ── Per-identity validation rules ──────────────────────

SCENARIO("Per-identity rules appended to critique prompt",
         "[constitutional_validator][v2.0.6]")
{
    GIVEN("a validator with tier rules set") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);

        ConstitutionalValidator v(cfg, "Global rules.");
        v.attach(nullptr, &iface);
        v.set_tier_rules("researcher",
            {"Cite file:line for every claim",
             "Never assert external dep behavior"});

        WHEN("validate is called for researcher tier") {
            v.validate("Some content", "researcher", nullptr);

            THEN("generate was called") {
                REQUIRE(mock.generate_count == 1);
            }
        }
    }
}

// ── v2.0.6: Tool-call-only skip ─────────────────────────

SCENARIO("Validation skips pure tool-call output",
         "[constitutional_validator][v2.0.6][REQ-VALID-001]")
{
    GIVEN("a validator with enabled config") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        WHEN("content is only a tool call") {
            std::string tc_only =
                "<think>\n</think>\n"
                "<tool_call>\n<function=entropic.delegate>\n"
                "<parameter=target>researcher</parameter>\n"
                "</function>\n</tool_call>";
            // Use researcher — lead is in default skip_tiers
            v.validate(tc_only, "researcher", nullptr);

            THEN("no critique generation occurs") {
                CHECK(mock.generate_count == 0);
            }
        }

        WHEN("content has prose after tool call") {
            mock.responses.push_back(
                R"({"compliant":true,"violations":[],"revised":""})");
            std::string with_prose =
                "<tool_call></tool_call>\nHere is my analysis.";
            // Use researcher — lead is in default skip_tiers
            v.validate(with_prose, "researcher", nullptr);

            THEN("critique generation occurs") {
                CHECK(mock.generate_count == 1);
            }
        }
    }
}

// ── v2.0.6: Fail-open on malformed critique ─────────────

SCENARIO("Malformed critique JSON defaults to compliant",
         "[constitutional_validator][v2.0.6][REQ-VALID-002]")
{
    GIVEN("a validator whose critique model returns non-standard JSON") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        // Response has no "compliant" key — triggers fail-open path
        mock.responses.push_back(
            R"({"status": "pass", "issues": []})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        WHEN("validate is called") {
            // Use researcher — lead is in default skip_tiers
            auto result = v.validate("Hello!", "researcher", nullptr);

            THEN("treated as compliant (fail-open)") {
                CHECK_FALSE(result.was_revised);
                CHECK(result.revision_count == 0);
            }
        }
    }
}

// ── v2.0.7: skip_tiers config ───────────────────────────

SCENARIO("Lead tier skipped by default skip_tiers",
         "[constitutional_validator][v2.0.7][REQ-VALID-001]")
{
    GIVEN("a validator with default config (skip_tiers = {lead})") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        // Default skip_tiers = {"lead"}

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":false,"violations":[{"rule":"R1","excerpt":"x","explanation":"e"}],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Rules.");
        v.attach(nullptr, &iface);

        WHEN("validate is called for lead tier") {
            auto result = v.validate("Some content", "lead", nullptr);

            THEN("no critique generation occurs — lead is skipped") {
                CHECK(mock.generate_count == 0);
            }
            THEN("result is not revised") {
                CHECK_FALSE(result.was_revised);
            }
        }
    }
}

SCENARIO("Non-lead tiers are validated with default skip_tiers",
         "[constitutional_validator][v2.0.7][REQ-VALID-001]")
{
    GIVEN("a validator with default config (skip_tiers = {lead})") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        WHEN("validate is called for researcher tier") {
            v.validate("Some content", "researcher", nullptr);

            THEN("critique generation runs") {
                CHECK(mock.generate_count == 1);
            }
        }
    }
}

SCENARIO("skip_tiers config excludes listed tiers from validation",
         "[constitutional_validator][v2.0.7][REQ-VALID-001]")
{
    GIVEN("a validator with skip_tiers = {lead, reader}") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.skip_tiers = {"lead", "reader"};

        ConstitutionalValidator v(cfg, "Rules.");

        THEN("should_validate returns false for lead") {
            CHECK_FALSE(v.should_validate("lead"));
        }
        THEN("should_validate returns false for reader") {
            CHECK_FALSE(v.should_validate("reader"));
        }
        THEN("should_validate returns true for researcher") {
            CHECK(v.should_validate("researcher"));
        }
    }
}

SCENARIO("Per-identity override beats skip_tiers",
         "[constitutional_validator][v2.0.7][REQ-VALID-001]")
{
    GIVEN("a validator with skip_tiers = {lead} "
          "but lead explicitly enabled via override") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        // skip_tiers defaults to {"lead"}

        ConstitutionalValidator v(cfg, "Rules.");
        v.set_identity_validation("lead", true);

        THEN("should_validate(lead) returns true (override wins)") {
            CHECK(v.should_validate("lead"));
        }
    }
}

// ── v2.0.7: Tool context in critique prompt ─────────────

SCENARIO("build_critique_prompt includes tool context when present",
         "[constitutional_validator][v2.0.7]")
{
    GIVEN("a validator with tool context set") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Global rules.");
        v.attach(nullptr, &iface);
        // Simulate handle_hook() setting the tool context
        // We access via build_critique_prompt() which reads the member
        // The only way to inject it from tests is through handle_hook
        // which requires a context JSON — use a bare validate() call
        // with current_tool_context_ cleared (no tool context path).

        WHEN("build_critique_prompt is called with no tool context") {
            auto prompt = v.build_critique_prompt("My output text");

            THEN("prompt does not contain tool calls section") {
                CHECK(prompt.find("Tool calls made this turn") ==
                      std::string::npos);
            }
        }
    }
}

// ── Issue #5 (v2.1.3): un-pruned tool-result evidence ───

SCENARIO("handle_hook surfaces tool_evidence into critique prompt (#5)",
         "[constitutional_validator][regression][2.1.3][issue-5]")
{
    // Issue #5 regression: pre-2.1.3 the validator's critique prompt
    // received only a manifest (tool name + result size). On long
    // delegations where ContextManager had pruned older results, the
    // critique pass had no way to verify file:line citations against
    // actual evidence and false-flagged valid citations as
    // hallucinated. v2.1.3 plumbs un-pruned content via the new
    // ``tool_evidence`` POST_GENERATE hook field; this test pins
    // that the validator surfaces that string into the critique
    // messages_json the model receives.
    GIVEN("a validator wired to a mock and a POST_GENERATE context "
          "carrying tool_evidence") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Global rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        const char* ctx_json = R"({
            "finish_reason": "stop",
            "content": "src/foo.cpp:42 — load_config returns ENTROPIC_OK",
            "tier": "researcher",
            "tool_context": "- fs.read → 4096 chars\n",
            "tool_evidence": "## fs.read [iter 3]\nint load_config()\n",
            "system_prompt": "You are a researcher."
        })";

        WHEN("handle_hook is invoked with tool_evidence") {
            // handle_hook is private; go through the public static
            // hook_callback that the engine actually uses, the same
            // way the production HookRegistry would dispatch.
            ValidationContext vc{&v, &iface};
            char* modified = nullptr;
            ConstitutionalValidator::hook_callback(
                ENTROPIC_HOOK_POST_GENERATE, ctx_json, &modified, &vc);
            if (modified) { free(modified); }

            THEN("the mock-captured critique prompt contains the evidence") {
                // The validator's critique pass calls inference.generate
                // with messages_json containing the critique prompt.
                // last_messages_json captures the JSON sent to the mock.
                CHECK(mock.last_messages_json.find(
                    "Tool result evidence") != std::string::npos);
                CHECK(mock.last_messages_json.find(
                    "fs.read [iter 3]") != std::string::npos);
            }
        }
    }
}

SCENARIO("handle_hook with empty tool_evidence falls back to manifest only "
         "(pre-2.1.3 engine compatibility)",
         "[constitutional_validator][regression][2.1.3][issue-5]")
{
    // The tool_evidence field is OPTIONAL on the POST_GENERATE
    // contract. Pre-2.1.3 engines don't surface it; the validator
    // must still function (manifest-only critique) without it. This
    // pins backward compatibility.
    GIVEN("a POST_GENERATE context without the tool_evidence field") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Global rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        const char* ctx_json = R"({
            "finish_reason": "stop",
            "content": "Some output text.",
            "tier": "researcher",
            "tool_context": "- fs.read → 4096 chars\n",
            "system_prompt": "You are a researcher."
        })";

        WHEN("handle_hook is invoked") {
            // handle_hook is private; go through the public static
            // hook_callback that the engine actually uses, the same
            // way the production HookRegistry would dispatch.
            ValidationContext vc{&v, &iface};
            char* modified = nullptr;
            ConstitutionalValidator::hook_callback(
                ENTROPIC_HOOK_POST_GENERATE, ctx_json, &modified, &vc);
            if (modified) { free(modified); }

            THEN("critique prompt contains manifest but no evidence section") {
                CHECK(mock.last_messages_json.find(
                    "Tool calls made this turn") != std::string::npos);
                CHECK(mock.last_messages_json.find(
                    "Tool result evidence") == std::string::npos);
            }
        }
    }
}

// ── v2.0.7: Length safety valve ─────────────────────────

SCENARIO("Revision safety valve rejects gutted output",
         "[constitutional_validator][v2.0.7][REQ-VALID-002]")
{
    GIVEN("a validator with 1 max revision, "
          "and critique that produces a very short revision") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 1;

        MockValidationInference mock;
        // Critique: non-compliant
        mock.responses.push_back(
            R"({"compliant":false,"violations":[{"rule":"R1","excerpt":"x","explanation":"e"}],"revised":""})");
        // Revision: one-liner (much shorter than the 200-char original)
        mock.responses.push_back("OK.");
        // Second critique (of "OK."):
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "Rules.");
        v.attach(nullptr, &iface);
        set_test_rules(v, {"researcher"});

        // 200-char original — "OK." is 3 chars = < 50%
        std::string long_original(200, 'x');

        WHEN("validate is called with the long content") {
            auto result = v.validate(
                long_original, "researcher", nullptr);

            THEN("original is preserved (revision was discarded)") {
                // Safety valve: revised < 50% original → original returned
                CHECK(result.content == long_original);
            }
            THEN("was_revised is false (revision was discarded)") {
                CHECK_FALSE(result.was_revised);
            }
        }
    }
}

// ── v2.0.8: Validator uses validation_rules, not constitution ──

SCENARIO("Validation falls back to constitution when no tier_rules",
         "[constitutional_validator][v2.0.8]")
{
    GIVEN("a validator with no tier_rules set") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);
        ConstitutionalValidator v(cfg, "FALLBACK CONSTITUTION.");
        v.attach(nullptr, &iface);
        // No set_tier_rules — constitution is the sole rubric

        WHEN("validate is called for researcher") {
            v.validate("Some content", "researcher", nullptr);

            THEN("critique generation still runs") {
                CHECK(mock.generate_count == 1);
            }
            THEN("critique prompt uses constitution as primary rubric") {
                CHECK(mock.last_messages_json.find(
                    "Constitutional Rules") != std::string::npos);
                CHECK(mock.last_messages_json.find(
                    "FALLBACK CONSTITUTION") != std::string::npos);
            }
        }
    }
}

SCENARIO("Critique prompt prioritizes validation_rules over constitution",
         "[constitutional_validator][v2.0.8]")
{
    GIVEN("a validator with tier_rules and a distinctive constitution") {
        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;

        MockValidationInference mock;
        mock.responses.push_back(
            R"({"compliant":true,"violations":[],"revised":""})");
        auto iface = make_val_interface(mock);

        ConstitutionalValidator v(cfg, "GLOBAL CONSTITUTION TEXT.");
        v.attach(nullptr, &iface);
        v.set_tier_rules("researcher", {
            "Cite file:line for every claim",
            "Never assert external dep behavior"});

        WHEN("validate is called for researcher") {
            v.validate("Test output", "researcher", nullptr);

            THEN("critique messages contain tier validation rules") {
                CHECK(mock.last_messages_json.find(
                    "Cite file:line") != std::string::npos);
                CHECK(mock.last_messages_json.find(
                    "Never assert external dep") != std::string::npos);
            }
            THEN("constitution is background, not primary rubric") {
                // Constitution is present but labeled as background
                CHECK(mock.last_messages_json.find(
                    "Background constitutional guidance") !=
                    std::string::npos);
                // NOT labeled as "Constitutional Rules:" (primary)
                CHECK(mock.last_messages_json.find(
                    "Constitutional Rules") == std::string::npos);
            }
        }
    }
}

// ── E1 regression: length safety valve (2.0.6-rc17) ─────

SCENARIO("Length safety valve marks verdict rejected_reverted_length",
         "[validation][E1][2.0.6-rc17][REQ-VALID-002]") {
    GIVEN("a revision that shrinks content to <50% of original") {
        MockValidationInference mock;
        // critique: non-compliant, suggests revision "ok"
        mock.responses.push_back(NONCOMPLIANT_WITH_SHORT_REVISION);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 2;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called with long content") {
            std::string long_content =
                "This is a long piece of output that exceeds "
                "sixty characters so the two-char revised field "
                "triggers the length guard definitively.";
            auto result = validator.validate(
                long_content, "eng", nullptr);

            THEN("verdict is rejected_reverted_length") {
                REQUIRE(result.verdict
                    == ValidationVerdict::rejected_reverted_length);
            }
            AND_THEN("original content is preserved") {
                REQUIRE(result.content == long_content);
                REQUIRE_FALSE(result.was_revised);
            }
            AND_THEN("violations remain populated") {
                REQUIRE_FALSE(
                    result.final_critique.violations.empty());
            }
        }
    }
}

SCENARIO("Passed verdict set on clean critique",
         "[validation][E1][2.0.6-rc17][REQ-VALID-002]") {
    GIVEN("compliant critique") {
        MockValidationInference mock;
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called") {
            auto result = validator.validate(
                "Clean content", "eng", nullptr);

            THEN("verdict is passed") {
                REQUIRE(result.verdict
                    == ValidationVerdict::passed);
            }
        }
    }
}

SCENARIO("Revised verdict set when revision applied cleanly",
         "[validation][E1][2.0.6-rc17][REQ-VALID-002]") {
    GIVEN("non-compliant then compliant with adequate revision length") {
        MockValidationInference mock;
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 2;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        WHEN("validate is called") {
            auto result = validator.validate(
                "Upload to cloud", "eng", nullptr);

            THEN("verdict is revised") {
                REQUIRE(result.verdict
                    == ValidationVerdict::revised);
                REQUIRE(result.was_revised);
            }
        }
    }
}

// ── E4 regression: critique_tier routing (2.0.6-rc17) ─────

SCENARIO("critique_tier config flows into params JSON",
         "[validation][E4][2.0.6-rc17]") {
    GIVEN("validator with critique_tier='eng'") {
        MockValidationInference mock;
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.critique_tier = "eng";
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"primary"});

        WHEN("validate runs a critique") {
            validator.validate("content", "primary", nullptr);

            THEN("params JSON carries tier='eng'") {
                REQUIRE(mock.last_params_json.find(
                    "\"tier\":\"eng\"") != std::string::npos);
            }
        }
    }

    GIVEN("validator with critique_tier empty (default)") {
        MockValidationInference mock;
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"primary"});

        WHEN("validate runs a critique") {
            validator.validate("content", "primary", nullptr);

            THEN("params JSON has no tier field") {
                REQUIRE(mock.last_params_json.find("\"tier\"")
                    == std::string::npos);
            }
        }
    }
}

// ── gh#30 (v2.1.5): consumer-driven retry controls ────────

SCENARIO("set_auto_retry(false) pauses validation on rejection",
         "[validation][gh30][v2.1.5][REQ-VALID-003]") {
    GIVEN("validator with auto-retry disabled and a non-compliant response") {
        MockValidationInference mock;
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        // No second response is needed; we expect validation to pause.
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 3;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});
        validator.set_auto_retry(false);

        WHEN("validate runs against violating content") {
            auto result = validator.validate(
                "Upload to cloud", "eng", nullptr);

            THEN("verdict is paused_pending_consumer with no revision") {
                REQUIRE(result.verdict
                        == ValidationVerdict::paused_pending_consumer);
                CHECK(result.was_revised == false);
                CHECK(result.revision_count == 0);
                CHECK(result.attempt_n == 0);
                // Only one critique call ran (no revisions attempted).
                CHECK(mock.generate_count == 1);
            }
        }
    }
}

SCENARIO("accept_last() finalizes paused attempt as consumer-override",
         "[validation][gh30][v2.1.5][REQ-VALID-003]") {
    GIVEN("paused validation from set_auto_retry(false)") {
        MockValidationInference mock;
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});
        validator.set_auto_retry(false);

        auto result = validator.validate(
            "Upload to cloud", "eng", nullptr);
        REQUIRE(result.verdict
                == ValidationVerdict::paused_pending_consumer);

        WHEN("consumer calls accept_last()") {
            auto rc = validator.accept_last();

            THEN("last_result is consumer-override and pending clears") {
                REQUIRE(rc == ENTROPIC_OK);
                auto last = validator.last_result();
                CHECK(last.verdict
                      == ValidationVerdict::passed_consumer_override);
                // Second accept_last with no pending state → INVALID_STATE.
                CHECK(validator.accept_last()
                      == ENTROPIC_ERROR_INVALID_STATE);
            }
        }
    }
}

SCENARIO("resume_retry() runs the revision loop and converges",
         "[validation][gh30][v2.1.5][REQ-VALID-003]") {
    GIVEN("paused validation with a compliant revision queued") {
        MockValidationInference mock;
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION); // initial
        mock.responses.push_back(COMPLIANT_JSON);             // post-revise
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 3;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});
        validator.set_auto_retry(false);

        auto first = validator.validate(
            "Upload to cloud", "eng", nullptr);
        REQUIRE(first.verdict
                == ValidationVerdict::paused_pending_consumer);

        WHEN("consumer calls resume_retry()") {
            auto rc = validator.resume_retry();

            THEN("revision pass runs and last_result is `revised`") {
                REQUIRE(rc == ENTROPIC_OK);
                auto last = validator.last_result();
                CHECK(last.verdict == ValidationVerdict::revised);
                CHECK(last.was_revised);
                CHECK(last.revision_count == 1);
                CHECK(last.attempt_n == 1);
                CHECK(last.content == "Process locally");
            }
        }
    }
}

SCENARIO("attempt_boundary_cb fires per revision",
         "[validation][gh30][v2.1.5][REQ-VALID-003]") {
    GIVEN("validator that revises twice before passing") {
        MockValidationInference mock;
        // First critique fails, revision exists; second critique fails again
        // (max-revisions track); third critique passes.
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        mock.responses.push_back(NONCOMPLIANT_WITH_REVISION);
        mock.responses.push_back(COMPLIANT_JSON);
        auto iface = make_val_interface(mock);

        ConstitutionalValidationConfig cfg;
        cfg.enabled = true;
        cfg.max_revisions = 3;
        ConstitutionalValidator validator(cfg, CONSTITUTION_TEXT);
        validator.attach(nullptr, &iface);
        set_test_rules(validator, {"eng"});

        struct Counter { int calls = 0; int last_n = -1; } ctr;
        validator.set_attempt_boundary_cb(
            [](int n, void* ud) {
                auto* c = static_cast<Counter*>(ud);
                c->calls += 1;
                c->last_n = n;
            },
            &ctr);

        WHEN("validate runs with two revision passes") {
            // Short original avoids the length safety valve when the
            // mock revision ("Process locally", 15 chars) is >= half
            // the original length.
            auto result = validator.validate(
                "Upload", "eng", nullptr);

            THEN("callback fires before each revision attempt") {
                CHECK(ctr.calls == 2);
                CHECK(ctr.last_n == 2);
                CHECK(result.verdict == ValidationVerdict::revised);
            }
        }
    }
}
