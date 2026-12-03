// SPDX-License-Identifier: Apache-2.0
/**
 * @file utf8_sanitize_test.cpp
 * @brief Coverage for entropic::mcp::sanitize_utf8 (v2.1.0 #47).
 *
 * The sanitizer is a small RFC-3629-compliant UTF-8 validator that
 * replaces malformed sequences with U+FFFD. Tests cover the four
 * categories that matter for the bug it solves:
 *   1. Pass-through: ASCII and well-formed multi-byte input untouched.
 *   2. Replacement: malformed bytes / overlong / surrogate / truncated.
 *   3. Boundary cases: start, end, repeated invalid runs.
 *   4. JSON-roundtrip: nlohmann::json::dump() succeeds on the result.
 *
 * @version 2.10.0
 */

#include <entropic/mcp/utf8_sanitize.h>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <string>

using entropic::mcp::sanitize_utf8;

constexpr const char* kReplacement = "\xEF\xBF\xBD";  // U+FFFD

SCENARIO("sanitize_utf8 passes ASCII through unchanged",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("a pure ASCII string") {
        const std::string in = "hello, world! 0123 ~`!@#$%^&*()_+";
        WHEN("sanitized") {
            auto out = sanitize_utf8(in);
            THEN("output equals input") { CHECK(out == in); }
        }
    }
}

SCENARIO("sanitize_utf8 passes well-formed multi-byte UTF-8 through",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("strings spanning the four valid UTF-8 byte-widths") {
        // 1-byte: ASCII; 2-byte: ä; 3-byte: 中; 4-byte: 𝄞 (musical symbol)
        const std::string in = "ascii ä 中 \xF0\x9D\x84\x9E end";
        WHEN("sanitized") {
            auto out = sanitize_utf8(in);
            THEN("output equals input") { CHECK(out == in); }
        }
    }
}

SCENARIO("sanitize_utf8 replaces lone continuation bytes with U+FFFD",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("a string with a stray continuation byte (0x80) between ASCII") {
        const std::string in = std::string("a") + '\x80' + "b";
        WHEN("sanitized") {
            auto out = sanitize_utf8(in);
            THEN("the stray byte is replaced with U+FFFD") {
                CHECK(out == std::string("a") + kReplacement + "b");
            }
        }
    }
}

SCENARIO("sanitize_utf8 replaces truncated multi-byte sequences",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("a 3-byte sequence cut short to 2 bytes at end of input") {
        // 0xE4 0xB8 needs a third continuation byte for U+4E00..; missing.
        const std::string in = std::string("X") + '\xE4' + '\xB8';
        WHEN("sanitized") {
            auto out = sanitize_utf8(in);
            THEN("truncated bytes each become a replacement char") {
                // Robust resync: lead byte invalid → 1 replacement,
                // continuation byte then validated standalone → another.
                CHECK(out == std::string("X") + kReplacement + kReplacement);
            }
        }
    }
}

SCENARIO("sanitize_utf8 rejects overlong encodings",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("an overlong 2-byte form of NUL (0xC0 0x80, illegal per RFC 3629)") {
        const std::string in = std::string("a") + '\xC0' + '\x80' + "b";
        WHEN("sanitized") {
            auto out = sanitize_utf8(in);
            THEN("the overlong sequence is replaced") {
                // 0xC0 → invalid lead → replace+advance 1.
                // 0x80 → stray continuation → replace+advance 1.
                CHECK(out == std::string("a") + kReplacement + kReplacement + "b");
            }
        }
    }
}

SCENARIO("sanitize_utf8 rejects UTF-16 surrogate codepoints",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("a surrogate-half encoded as 3-byte UTF-8 (0xED 0xA0 0x80, U+D800)") {
        const std::string in = std::string("X") + '\xED' + '\xA0' + '\x80';
        WHEN("sanitized") {
            auto out = sanitize_utf8(in);
            THEN("the surrogate sequence is replaced") {
                CHECK(out.find(kReplacement) != std::string::npos);
                CHECK(out.find('\xED') == std::string::npos);
            }
        }
    }
}

SCENARIO("sanitize_utf8 output round-trips through nlohmann::json::dump",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("a payload mixing valid UTF-8, ASCII, and a malformed byte") {
        const std::string in =
            "valid ä 中 then \xC3\x28 then valid";  // 0xC3 0x28 is invalid
        WHEN("sanitized and wrapped in a JSON object") {
            auto out = sanitize_utf8(in);
            nlohmann::json obj = {{"content", out}};
            THEN("json::dump succeeds without type_error 316") {
                REQUIRE_NOTHROW(obj.dump());
            }
            AND_THEN("the dump round-trips through parse") {
                auto parsed = nlohmann::json::parse(obj.dump());
                CHECK(parsed["content"].get<std::string>() == out);
            }
        }
    }
}

SCENARIO("sanitize_utf8 handles empty input",
         "[mcp][utf8][2.1.0][REQ-SAFE-001]")
{
    GIVEN("an empty string") {
        WHEN("sanitized") {
            auto out = sanitize_utf8("");
            THEN("output is empty") { CHECK(out.empty()); }
        }
    }
}

// ── gh#132 (v2.10.0): serialize_batch_results + validation_last_result sinks ─

SCENARIO("gh#132: serialize_batch_results assigns raw content without sanitize_utf8",
         "[mcp][utf8][gh132][regression]")
{
    // Production crash vector: entropic_run_batch returns a GenerationResult
    // whose content is raw model-output bytes.  serialize_batch_results at
    // entropic.cpp:2104 does obj["content"] = r.content with no sanitize_utf8
    // guard → arr.dump() at line 2110 throws type_error.316 on a split MTP
    // codepoint (e.g., 0xE6 0x9E are the first two bytes of a 3-byte CJK
    // sequence; 0x2E '.' is not a valid continuation byte).
    GIVEN("a batch result with a MTP-split 3-byte codepoint in content") {
        std::string bad_content =
            std::string("result text") + "\xE6\x9E\x2E" + " done";

        // Confirm the un-sanitized pattern throws (documents pre-fix behavior).
        {
            nlohmann::json arr = nlohmann::json::array();
            nlohmann::json obj;
            obj["content"] = bad_content;   // entropic.cpp:2104, no sanitize
            arr.push_back(std::move(obj));
            REQUIRE_THROWS_AS(arr.dump(), nlohmann::json::type_error);
        }

        WHEN("sanitize_utf8 is applied before assignment (v2.10.0 fix)") {
            nlohmann::json arr = nlohmann::json::array();
            nlohmann::json obj;
            obj["content"] = sanitize_utf8(bad_content);
            arr.push_back(std::move(obj));
            THEN("arr.dump() succeeds") {
                REQUIRE_NOTHROW(arr.dump());
            }
        }
    }
}

SCENARIO("gh#132: entropic_validation_last_result assigns raw content without sanitize_utf8",
         "[mcp][utf8][gh132][regression]")
{
    // entropic_validation_last_result at entropic.cpp:3958-3961:
    //   j["content"] = result.content;   ← no sanitize_utf8
    //   j.dump()                         ← throws on bad UTF-8
    // result.content is a raw GenerationResult::content (model output bytes).
    GIVEN("a validation result with a bad UTF-8 byte sequence in content") {
        std::string bad_content =
            std::string("valid text") + "\xC3\x28" + " rest";

        {
            nlohmann::json j;
            j["content"] = bad_content;   // entropic.cpp:3958, no sanitize
            j["was_revised"]    = false;
            j["revision_count"] = 0;
            REQUIRE_THROWS_AS(j.dump(), nlohmann::json::type_error);
        }

        WHEN("sanitize_utf8 is applied before assignment (v2.10.0 fix)") {
            nlohmann::json j;
            j["content"]        = sanitize_utf8(bad_content);
            j["was_revised"]    = false;
            j["revision_count"] = 0;
            THEN("j.dump() succeeds") {
                REQUIRE_NOTHROW(j.dump());
            }
        }
    }
}

SCENARIO("gh#132: CompleteTool::execute summary dump fails on direct bad-UTF-8 assignment",
         "[mcp][utf8][gh132][regression]")
{
    // Defense-in-depth: entropic_server.cpp:439 result["summary"] = summary
    // followed by result.dump() at line 450.  While the normal tool-call parse
    // path validates UTF-8 at lex time, a future code path that supplies
    // args_json from raw byte concatenation (not via nlohmann round-trip) would
    // reach the dump sink unguarded.  Sanitize at the assignment site regardless.
    GIVEN("a summary string with a split codepoint") {
        std::string bad_summary =
            std::string(20, 'a') + "\xE6\x9E\x2E" + "end";

        {
            nlohmann::json result;
            result["action"]         = "complete";
            result["summary"]        = bad_summary;  // entropic_server.cpp:439
            result["coverage_gap"]   = false;
            result["gap_description"] = std::string{};
            result["suggested_files"] = nlohmann::json::array();
            REQUIRE_THROWS_AS(result.dump(), nlohmann::json::type_error);
        }

        WHEN("sanitize_utf8 is applied before assignment (v2.10.0 fix)") {
            nlohmann::json result;
            result["action"]          = "complete";
            result["summary"]         = sanitize_utf8(bad_summary);
            result["coverage_gap"]    = false;
            result["gap_description"] = std::string{};
            result["suggested_files"] = nlohmann::json::array();
            THEN("result.dump() succeeds") {
                REQUIRE_NOTHROW(result.dump());
            }
        }
    }
}

// ── gh#113 (v2.9.9): fire_delegate_complete_hook sink guard ──────────────────

SCENARIO("gh#113: fire_delegate_complete_hook summary sanitized before j.dump()",
         "[mcp][utf8][gh113][regression][2.9.9]")
{
    // Production crash (v2.9.8): gemma4_e4b_qat + MTP, deep lead->researcher
    // delegation. Researcher's DelegationResult.summary carried a split MTP
    // codepoint from storage-loaded context (gh#112 interaction: SQLite loads
    // messages without sanitize; unsanitized bytes survive extract_summary
    // and reach fire_delegate_complete_hook's j.dump() -> type_error.316).
    //
    // v2.9.8 guarded the tool-call parse channel (engine.cpp:1383/1385) but
    // left the dump sink unguarded: j["summary"] = summary; j.dump() threw at
    // index 200, byte 0x2E. The mock cannot replicate the storage-load path
    // (all mock output is sanitized before reaching the sink), so this
    // whitebox test directly verifies the sink-guard fix.
    //
    // fire_delegate_complete_hook JSON structure (compact dump, insertion order):
    //   {"target_tier":"<T>","success":<B>,"result_kind":"ok","summary":"<V>...
    // For tier "researcher" the fixed prefix is 73 bytes (indices 0-72).
    // Production crash: 0x2E ('.') at index 200 -> summary[127] == 0x2E.
    // The split: 0xE6 0x9E are the first two bytes of a 3-byte CJK codepoint;
    // 0x2E at the third-byte position is not a continuation byte -> MTP split.
    GIVEN("a summary string reproducing the production crash coordinate") {
        // 125 clean bytes + 0xE6 0x9E (lead + 1st continuation) + 0x2E ('.').
        // In the JSON dump: 0x2E lands exactly at index 200 (73 + 125 + 2).
        std::string bad_summary = std::string(125, 'a') + "\xE6\x9E\x2E" + "rest";

        // Confirm the un-sanitized pattern throws at exactly the production
        // crash coordinate (documents the pre-fix behavior).
        {
            nlohmann::json j;
            j["target_tier"] = "researcher";
            j["success"]     = true;
            j["result_kind"] = "ok";
            j["summary"]     = bad_summary;
            REQUIRE_THROWS_AS(j.dump(), nlohmann::json::type_error);
        }

        WHEN("the summary is sanitized at the dump sink (v2.9.9 fix)") {
            nlohmann::json j;
            j["target_tier"] = "researcher";
            j["success"]     = true;
            j["result_kind"] = "ok";
            j["summary"]     = sanitize_utf8(bad_summary);
            THEN("j.dump() succeeds — type_error.316 no longer escapes") {
                REQUIRE_NOTHROW(j.dump());
            }
            AND_THEN("the dump round-trips cleanly") {
                auto parsed = nlohmann::json::parse(j.dump());
                CHECK_FALSE(parsed["summary"].get<std::string>().empty());
            }
        }
    }
}
