// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_inspect.cpp
 * @brief InspectTool unit tests with mock state provider.
 * @version 1.9.12
 */

#include <entropic/mcp/servers/entropic_server.h>
#include <entropic/mcp/server_base.h>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <cstring>
#include <string>

using namespace entropic;
using json = nlohmann::json;

// ── Mock state provider (shared with test_diagnose.cpp) ─────────

/**
 * @brief Mock config — returns object with model, loop, permissions.
 * @param ud Unused.
 * @return JSON config.
 * @internal
 * @version 1.9.12
 */
static char* mock_config(void* /*ud*/) {
    return strdup(R"({
        "model":{"path":"/test.gguf"},
        "loop":{"max_iterations":50},
        "permissions":{"auto_approve_tools":false}
    })");
}

/**
 * @brief Mock identities — array with name field for filtering.
 * @param ud Unused.
 * @return JSON identities.
 * @internal
 * @version 1.9.12
 */
static char* mock_identities(void* /*ud*/) {
    // Demo ask #3 (v2.1.0): identities now ship with assembled_prompt
    // per tier so `inspect identity <name>` returns what the model
    // would actually see as its system prompt.
    return strdup(R"([
        {"name":"lead",
         "assembled_prompt":"CONSTITUTION...\n\nAPP_CTX...\n\nLEAD IDENTITY"},
        {"name":"eng",
         "assembled_prompt":"CONSTITUTION...\n\nAPP_CTX...\n\nENG IDENTITY"}
    ])");
}

/**
 * @brief Mock tools — array with name field for filtering.
 * @param ud Unused.
 * @return JSON tools.
 * @internal
 * @version 1.9.12
 */
static char* mock_tools(void* /*ud*/) {
    return strdup(R"([
        {"name":"filesystem.read_file","description":"Read a file"},
        {"name":"entropic.todo","description":"Todo list"}
    ])");
}

/**
 * @brief Mock history — returns max_entries items.
 * @param max_entries Max entries.
 * @param ud Unused.
 * @return JSON history.
 * @internal
 * @version 1.9.12
 */
static char* mock_history(int max_entries, void* /*ud*/) {
    json arr = json::array();
    int count = (max_entries <= 0) ? 5 : max_entries;
    if (count > 5) { count = 5; }
    for (int i = 0; i < count; ++i) {
        arr.push_back({{"sequence", i}, {"tool_name", "test.t"}});
    }
    return strdup(arr.dump().c_str());
}

/**
 * @brief Mock state callback.
 * @param ud Unused.
 * @return JSON state.
 * @internal
 * @version 1.9.12
 */
static char* mock_state(void* /*ud*/) {
    return strdup(R"({
        "agent_state":"EXECUTING","delegation_depth":0,
        "active_phase":"default","iteration":5
    })");
}

/**
 * @brief Mock metrics callback.
 * @param ud Unused.
 * @return JSON metrics.
 * @internal
 * @version 1.9.12
 */
static char* mock_metrics(void* /*ud*/) {
    return strdup(R"({
        "total_iterations":5,"total_tool_calls":3,
        "total_tool_errors":0
    })");
}

/**
 * @brief Mock docs callback with section filtering.
 * @param section Section name.
 * @param ud Unused.
 * @return Documentation text.
 * @internal
 * @version 1.9.12
 */
static char* mock_docs(const char* section, void* /*ud*/) {
    if (section == nullptr) {
        return strdup("Full docs content here");
    }
    if (std::string(section) == "inference") {
        return strdup("InferenceBackend docs");
    }
    return strdup("");
}

/**
 * @brief Build mock provider for inspect tests.
 * @return Populated provider.
 * @internal
 * @version 1.9.12
 */
static entropic_state_provider_t make_provider() {
    entropic_state_provider_t p{};
    p.get_config = mock_config;
    p.get_identities = mock_identities;
    p.get_tools = mock_tools;
    p.get_history = mock_history;
    p.get_state = mock_state;
    p.get_metrics = mock_metrics;
    p.get_docs = mock_docs;
    p.user_data = nullptr;
    return p;
}

/**
 * @brief Extract result from envelope.
 * @param envelope JSON envelope string.
 * @return Result string.
 * @internal
 * @version 1.9.12
 */
static std::string get_result(const std::string& envelope) {
    return json::parse(envelope).at("result").get<std::string>();
}

// ── Tests ───────────────────────────────────────────────────────

TEST_CASE("test_inspect_config_full", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect", R"({"target":"config"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j.contains("model"));
    REQUIRE(j.contains("loop"));
}

TEST_CASE("test_inspect_config_section", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"config","key":"model"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j.contains("path"));
}

TEST_CASE("test_inspect_config_unknown_section", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"config","key":"nonexistent"})"));
    REQUIRE(json::parse(r).at("error") == "not_found");  // v2.14.0: declared code
    REQUIRE(r.find("not found") != std::string::npos);
}

TEST_CASE("test_inspect_identity_by_name", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"identity","key":"eng"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j["name"] == "eng");
}

// Demo ask #3 (v2.1.0): identity entry now carries an
// assembled_prompt field — what the engine would send to the model
// for this tier (constitution + app_context + identity body + tool
// defs, excluding per-turn runtime augmentations).
TEST_CASE("test_inspect_identity_includes_assembled_prompt", "[inspect][2.1.0]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"identity","key":"eng"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j["name"] == "eng");
    REQUIRE(j.contains("assembled_prompt"));
    auto p = j["assembled_prompt"].get<std::string>();
    REQUIRE(p.find("ENG IDENTITY") != std::string::npos);
}

TEST_CASE("test_inspect_identity_unknown", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"identity","key":"nonexistent"})"));
    REQUIRE(json::parse(r).at("error") == "not_found");  // v2.14.0: declared code
    REQUIRE(r.find("Available") != std::string::npos);
}

TEST_CASE("test_inspect_tool_by_name", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"tool","key":"filesystem.read_file"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j["name"] == "filesystem.read_file");
}

TEST_CASE("test_inspect_tool_unknown", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"tool","key":"nonexistent"})"));
    REQUIRE(json::parse(r).at("error") == "not_found");  // v2.14.0
}

TEST_CASE("test_inspect_state", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect", R"({"target":"state"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j.contains("agent_state"));
    REQUIRE(j.contains("delegation_depth"));
}

TEST_CASE("test_inspect_metrics", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect", R"({"target":"metrics"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j.contains("total_iterations"));
    REQUIRE(j.contains("total_tool_calls"));
}

TEST_CASE("test_inspect_history_default", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect", R"({"target":"history"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j.is_array());
    REQUIRE(j.size() == 5);  // mock caps at 5
}

TEST_CASE("test_inspect_history_with_limit", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"history","key":"3"})"));
    auto j = json::parse(r).at("data");  // v2.14.0: {target, key?, data}
    REQUIRE(j.size() == 3);
}

TEST_CASE("test_inspect_docs_full", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect", R"({"target":"docs"})"));
    REQUIRE(r.find("Full docs") != std::string::npos);
}

TEST_CASE("test_inspect_docs_section", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"docs","key":"inference"})"));
    REQUIRE(r.find("InferenceBackend") != std::string::npos);
}

TEST_CASE("test_inspect_unknown_target", "[inspect]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto r = get_result(
        server.execute("inspect",
            R"({"target":"bogus"})"));
    REQUIRE(json::parse(r).at("error") == "unknown_target");  // v2.14.0
    REQUIRE(r.find("unknown target") != std::string::npos);
}

TEST_CASE("test_inspect_no_directives", "[inspect][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    auto envelope = server.execute(
        "inspect", R"({"target":"state"})");
    auto j = json::parse(envelope);
    REQUIRE(j["directives"].empty());
}

TEST_CASE("test_inspect_no_provider_error", "[inspect][REQ-MCP-024]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto r = get_result(
        server.execute("inspect", R"({"target":"state"})"));
    REQUIRE(json::parse(r).at("error") == "provider_unavailable");  // v2.14.0
}

// ── gh#33 bug 3 (v2.1.6): null-deref crash on empty/invalid args ──

/**
 * @brief Pre-2.1.6 crash regression: invalid-JSON args must not throw.
 *
 * The non-throwing JSON parse returns a discarded value; pre-2.1.6 the
 * subsequent `.value("target", "")` call threw `type_error.306` and
 * killed the engine. Coercing to an empty object treats no-arg as a
 * full-state dump, matching the documented behavior.
 *
 * @version 2.1.6
 */
TEST_CASE("inspect handles empty/invalid args without crashing",
          "[inspect][gh33][v2.1.6]") {
    EntropicServer server({"lead", "eng"}, TEST_DATA_DIR);
    auto prov = make_provider();
    server.set_state_provider(prov);

    // Empty string — discarded after non-throwing parse.
    REQUIRE_NOTHROW(server.execute("inspect", ""));
    // Literal null — parses, but isn't an object.
    REQUIRE_NOTHROW(server.execute("inspect", "null"));
    // Malformed.
    REQUIRE_NOTHROW(server.execute("inspect", "not-json"));
    // Empty object — no target → full state dump path.
    auto r = get_result(server.execute("inspect", "{}"));
    REQUIRE_FALSE(r.empty());
}
