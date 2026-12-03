// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_server_manager.cpp
 * @brief ServerManager unit tests.
 * @version 1.8.5
 */

#include <entropic/mcp/server_base.h>
#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/tool_base.h>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>

using namespace entropic;

// ── Test fixtures ────────────────────────────────────────

/**
 * @brief Minimal test tool.
 * @version 1.8.5
 */
class PingTool : public ToolBase {
public:
    /**
     * @brief Construct.
     * @version 1.8.5
     */
    PingTool() : ToolBase(ToolDefinition{
        "ping", "Returns pong",
        R"({"type":"object","properties":{}})"
    }) {}

    /**
     * @brief Execute: return "pong".
     * @param args_json Arguments (unused).
     * @return ServerResponse.
     * @version 1.8.5
     */
    ServerResponse execute(const std::string& /*args_json*/) override {
        return ServerResponse{"pong", {}};
    }
};

/**
 * @brief Test server wrapping PingTool.
 * @version 1.8.5
 */
class PingServer : public MCPServerBase {
public:
    /**
     * @brief Construct and register tool.
     * @version 1.8.5
     */
    PingServer() : MCPServerBase("ping") {
        register_tool(&tool_);
    }
private:
    PingTool tool_; ///< The tool
};

// ── Tests ────────────────────────────────────────────────

TEST_CASE("Register builtin server", "[server_manager]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    auto tools = mgr.list_tools();
    auto j = nlohmann::json::parse(tools);
    REQUIRE(j.size() == 1);
    REQUIRE(j[0]["name"] == "ping.ping");
}

TEST_CASE("Tool routing", "[server_manager][REQ-MCP-007]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    auto result = mgr.execute("ping.ping", "{}");
    auto j = nlohmann::json::parse(result);
    REQUIRE(j["result"] == "pong");
}

TEST_CASE("Unknown server returns error", "[server_manager][REQ-MCP-002][REQ-MCP-007]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.initialize();

    auto result = mgr.execute("unknown.tool", "{}");
    auto j = nlohmann::json::parse(result);
    std::string r = j["result"];
    REQUIRE(r.find("Error") != std::string::npos);
}

TEST_CASE("Permission denied blocks execution", "[server_manager][REQ-MCP-002][REQ-MCP-009]") {
    PermissionsConfig perms;
    perms.deny.push_back("ping.*");
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    auto result = mgr.execute("ping.ping", "{}");
    auto j = nlohmann::json::parse(result);
    std::string r = j["result"];
    REQUIRE(r.find("Permission denied") != std::string::npos);
}

// ── v2.3.10: coverage for accessors + prefix/local-name + args_to_pattern ──

TEST_CASE("server_names returns the registered server list",
          "[server_manager][v2.3.10][coverage][REQ-MCP-007]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    auto names = mgr.server_names();
    REQUIRE_FALSE(names.empty());
    REQUIRE(std::find(names.begin(), names.end(), "ping") != names.end());
}

TEST_CASE("get_server returns nullptr for unknown server name",
          "[server_manager][v2.3.10][coverage][REQ-MCP-007]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    REQUIRE(mgr.get_server("ping") != nullptr);
    REQUIRE(mgr.get_server("missing-server-2310") == nullptr);
}

TEST_CASE("get_tool_schema returns the registered tool's schema",
          "[server_manager][v2.3.10][coverage][REQ-MCP-008]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    auto schema = mgr.get_tool_schema("ping.ping");
    REQUIRE_FALSE(schema.empty());
    // PingTool's schema is the empty-object form.
    REQUIRE(schema.find("object") != std::string::npos);
}

TEST_CASE("get_tool_schema returns empty for unknown tool",
          "[server_manager][v2.3.10][coverage][failure-mode][REQ-MCP-008]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    auto schema = mgr.get_tool_schema("does.not.exist");
    REQUIRE(schema.empty());
}

TEST_CASE("set_mcp_config does not throw on a default-constructed config",
          "[server_manager][v2.3.10][coverage]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    MCPConfig cfg;
    mgr.set_mcp_config(cfg);  // exercises the public setter path
    REQUIRE(true);
}

TEST_CASE("get_required_access_level returns a typed access level",
          "[server_manager][v2.3.10][coverage][REQ-MCP-011]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    // PingTool has no special access annotation; default is WRITE
    // per the comments in config.h (new tools opt into READ).
    auto lvl = mgr.get_required_access_level("ping.ping");
    REQUIRE((lvl == MCPAccessLevel::READ || lvl == MCPAccessLevel::WRITE));
}

TEST_CASE("interrupt_external_tools is safe with no external connections",
          "[server_manager][v2.3.10][coverage][failure-mode][REQ-MCP-025]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");

    mgr.interrupt_external_tools();  // no-op path; just must not crash
    REQUIRE(true);
}

// ── v2.3.10: cover public delegation accessors + unknown-prefix fallbacks ──

TEST_CASE("get_permission_pattern delegates to server when prefix is known",
          "[server_manager][v2.3.10][coverage][REQ-MCP-009]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    SECTION("known prefix — delegates to server's get_permission_pattern") {
        auto pat = mgr.get_permission_pattern(
            "ping.ping", R"({"x":"y"})");
        REQUIRE_FALSE(pat.empty());
    }

    SECTION("unknown prefix — falls back to tool_name") {
        // Hits the fallback `return tool_name;` at line 310.
        auto pat = mgr.get_permission_pattern(
            "unknown.tool", "{}");
        REQUIRE(pat == "unknown.tool");
    }
}

TEST_CASE("is_explicitly_allowed checks the permission allow-list",
          "[server_manager][v2.3.10][coverage][REQ-MCP-009]") {
    PermissionsConfig perms;
    perms.allow.push_back("ping.ping:*");
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    REQUIRE(mgr.is_explicitly_allowed("ping.ping", "{}"));
    REQUIRE_FALSE(mgr.is_explicitly_allowed("other.tool", "{}"));
}

TEST_CASE("add_permission inserts a runtime allow pattern",
          "[server_manager][v2.3.10][coverage][REQ-MCP-009]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    REQUIRE_FALSE(mgr.is_explicitly_allowed("ping.ping", "{}"));
    mgr.add_permission("ping.ping:*", /*allow=*/true);
    REQUIRE(mgr.is_explicitly_allowed("ping.ping", "{}"));
}

TEST_CASE("skip_duplicate_check delegates and falls back to false",
          "[server_manager][v2.3.10][coverage][REQ-MCP-015]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    SECTION("known prefix — delegates to server") {
        bool result = mgr.skip_duplicate_check("ping.ping");
        // Either true or false is acceptable; we only assert the call
        // path runs without crash. PingServer's default behavior.
        (void)result;
        REQUIRE(true);
    }

    SECTION("unknown prefix — line 328 fallback returns false") {
        REQUIRE_FALSE(mgr.skip_duplicate_check("unknown.tool"));
    }
}

TEST_CASE("get_required_access_level falls back to WRITE for unknown tool",
          "[server_manager][v2.3.10][coverage][REQ-MCP-011]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());

    // Unknown prefix → line 349 fallback returns WRITE (safe default).
    auto lvl = mgr.get_required_access_level("unknown.tool");
    REQUIRE(lvl == MCPAccessLevel::WRITE);
}

TEST_CASE("shutdown clears in-process servers and is safe to call multiple times",
          "[server_manager][v2.3.10][coverage]") {
    PermissionsConfig perms;
    ServerManager mgr(perms, "/tmp");
    mgr.register_server(std::make_unique<PingServer>());
    mgr.initialize();

    REQUIRE_FALSE(mgr.server_names().empty());
    mgr.shutdown();
    REQUIRE(mgr.server_names().empty());

    // Second shutdown — idempotent.
    mgr.shutdown();
    REQUIRE(mgr.server_names().empty());
}

// ── gh#160 (v2.13.0): sandbox swap + external read-only reach ───────────

/**
 * @brief Server that records the working dir it was moved to.
 * @version 2.13.0
 */
class MovableServer : public MCPServerBase {
public:
    /**
     * @brief Construct under a given name.
     * @param name Server name.
     * @version 2.13.0
     */
    explicit MovableServer(const std::string& name)
        : MCPServerBase(name) {}

    /**
     * @brief Record the requested directory.
     * @param path New working directory.
     * @return Always true (the move is accepted).
     * @version 2.13.0
     */
    bool set_working_dir(const std::string& path) override {
        last_dir = path;
        return true;
    }

    std::string last_dir; ///< Last directory the manager asked for
};

TEST_CASE("gh#160: set_working_dir_all moves every in-process server",
          "[server_manager][gh160][v2.13.0][REQ-DELEG-005]") {
    PermissionsConfig perms;
    perms.allow = {"*"};
    ServerManager mgr(perms, "/tmp");

    auto a = std::make_unique<MovableServer>("alpha");
    auto b = std::make_unique<MovableServer>("bravo");
    auto* a_raw = a.get();
    auto* b_raw = b.get();
    mgr.register_server(std::move(a));
    mgr.register_server(std::move(b));

    // Pre-gh#160 nothing in src/ ever called this — the sandbox existed
    // and the servers never entered it.
    CHECK(mgr.set_working_dir_all("/tmp/sandbox-x") == 2);
    CHECK(a_raw->last_dir == "/tmp/sandbox-x");
    CHECK(b_raw->last_dir == "/tmp/sandbox-x");
}

TEST_CASE("gh#160: only an explicit readOnlyHint counts as read-only",
          "[server_manager][gh160][v2.13.0][REQ-DELEG-005]") {
    const std::string tools = R"([
        {"name": "clew.dossier", "annotations": {"readOnlyHint": true}},
        {"name": "clew.refresh", "annotations": {"readOnlyHint": false}},
        {"name": "clew.index"}
    ])";

    auto all = ServerManager::tools_without_readonly_hint(tools, {});
    REQUIRE(all.size() == 2);
    CHECK(all[0] == "clew.refresh");
    // Absence of the annotation is not a promise — index counts as unsafe.
    CHECK(all[1] == "clew.index");

    // A tier whose allow-list only reaches the read-only tool is safe.
    auto scoped = ServerManager::tools_without_readonly_hint(
        tools, {"clew.dossier"});
    CHECK(scoped.empty());

    // Unparseable input yields no false accusations.
    CHECK(ServerManager::tools_without_readonly_hint("not json", {}).empty());
}

SCENARIO("gh#175: mcp.server_timeout_seconds bounds an external server's bring-up",
         "[server_manager][external][gh175][2.14.0]") {
    // Parsed since v1.8.1, read by nothing: the initialize handshake was
    // bounded by a hardcoded 10 s whatever an operator wrote. Since v2.14.0
    // configure connects external servers synchronously (gh#199), so this
    // bound is how long a hung server can hold configure.
    GIVEN("a stdio 'server' that never answers, and a 1-second bound") {
        PermissionsConfig perms;
        ServerManager mgr(perms, "/tmp");
        MCPConfig cfg;
        cfg.server_timeout_seconds = 1;
        mgr.set_mcp_config(cfg);

        WHEN("it is connected") {
            const auto t0 = std::chrono::steady_clock::now();
            auto tools = mgr.connect_external_server(
                "mute", "/bin/sh", {"-c", "sleep 30"});
            const auto secs = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - t0).count();
            THEN("it gives up after about the configured bound, not 10 s") {
                INFO("connect took " << secs << " s");
                CHECK(tools.empty());
                CHECK(secs < 4.0);
            }
        }
        mgr.shutdown();
    }
}
