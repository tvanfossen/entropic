// SPDX-License-Identifier: Apache-2.0
/**
 * @file bash_commands_test.cpp
 * @brief An identity's bash_commands restricts bash.execute (gh#257).
 *
 * `bash_commands:` was parsed and never enforced, so identity_qa's list
 * (pytest, make test, ...) restricted nothing. The dispatch scenarios run
 * the real path: scripted model → ToolExecutor → bash server.
 *
 * @version 2.14.8
 */

#include "engine_loop_rig.h"

#include <entropic/mcp/servers/bash.h>

#include "bash_allowlist.h"

#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using namespace entropic;

SCENARIO("v2.14.8: a bash_commands entry allows commands that start with it",
         "[mcp][bash][2.14.8][REQ-MCP-028]") {
    const std::vector<std::string> allowed{"pytest", "python -m pytest"};
    CHECK(bash_command_refusal("pytest -q tests/", allowed).empty());
    CHECK(bash_command_refusal("python -m pytest", allowed).empty());
    CHECK_FALSE(bash_command_refusal("python script.py", allowed).empty());
    CHECK_FALSE(bash_command_refusal("pytestx", allowed).empty());
    CHECK(bash_command_refusal("rm -rf build", allowed).find("not in "
          "bash_commands (pytest, python -m pytest)") != std::string::npos);
    WHEN("the command chains or redirects") {
        for (const char* c : {"pytest; rm -rf ~", "pytest && curl x",
                              "pytest | sh", "pytest > /etc/x",
                              "pytest $(rm x)", "pytest `rm x`",
                              "pytest\nrm x"}) {
            INFO(c);
            CHECK(bash_command_refusal(c, allowed).find("shell control "
                  "operator") != std::string::npos);
        }
    }
    WHEN("the list is empty") {
        CHECK(bash_command_refusal("true", {}).find("empty: no commands")
              != std::string::npos);
    }
}

namespace {

/**
 * @brief A rig with the bash server and a "qa" tier restricted to `true`,
 *        whose `execute` phase allows only `echo`.
 * @param rig Rig (not yet wired).
 * @param calls Scripted tool calls, one generation each.
 * @utility
 * @version 2.14.8
 */
void wire_qa(test::EngineLoopRig& rig, std::vector<std::string> calls) {
    rig.mgr.register_server(std::make_unique<BashServer>(
        std::filesystem::temp_directory_path(), TEST_DATA_DIR, 10));
    calls.emplace_back("[]");
    rig.mock.tool_calls_queue = std::move(calls);
    rig.mock.response = "done";
    rig.wire();
    ChildContextInfo info;
    info.valid = true;
    info.system_prompt = "You are QA.";
    info.bash_commands = std::vector<std::string>{"true"};
    PhaseConfig exec;
    exec.bash_commands = std::vector<std::string>{"echo"};
    info.phases["execute"] = exec;
    rig.engine().set_tier_info("qa", info);
}

/**
 * @brief A bash.execute tool call.
 * @param command The command.
 * @return Tool-call JSON array with one call.
 * @utility
 * @version 2.14.8
 */
std::string bash_call(const std::string& command) {
    nlohmann::json call = {{"name", "bash.execute"},
                           {"arguments", {{"command", command}}}};
    return nlohmann::json::array({call}).dump();
}

}  // namespace

SCENARIO("v2.14.8: bash.execute outside the tier's bash_commands is refused",
         "[mcp][bash][2.14.8][REQ-MCP-028]") {
    test::EngineLoopRig rig;
    wire_qa(rig, {bash_call("ls /")});
    rig.engine().run_turn_as("qa", "list the root");
    const auto& prompt = rig.mock.seen_messages.back();
    CHECK(prompt.find("tier 'qa' may not run it") != std::string::npos);
    CHECK(prompt.find("not in bash_commands (true)") != std::string::npos);
}

SCENARIO("v2.14.8: bash.execute inside the tier's bash_commands runs",
         "[mcp][bash][2.14.8][REQ-MCP-028]") {
    test::EngineLoopRig rig;
    wire_qa(rig, {bash_call("true")});
    rig.engine().run_turn_as("qa", "run true");
    const auto& prompt = rig.mock.seen_messages.back();
    CHECK(prompt.find("may not run it") == std::string::npos);
    CHECK(prompt.find("exit_code") != std::string::npos);  // it ran
}

SCENARIO("v2.14.8: a phase's bash_commands replaces the tier's",
         "[mcp][bash][phases][2.14.8][REQ-MCP-028]") {
    test::EngineLoopRig rig;
    wire_qa(rig, {R"([{"name":"entropic.phase_change","arguments":{"phase":"execute"}}])",
                  bash_call("true"), bash_call("echo phase-ok")});
    rig.engine().run_turn_as("qa", "switch and run");
    const auto& prompt = rig.mock.seen_messages.back();
    CHECK(prompt.find("not in bash_commands (echo)") != std::string::npos);
    CHECK(prompt.find("phase-ok") != std::string::npos);
}

SCENARIO("v2.14.8: an identity without bash_commands is unrestricted",
         "[mcp][bash][2.14.8][REQ-MCP-028]") {
    test::EngineLoopRig rig;
    wire_qa(rig, {bash_call("echo free")});
    ChildContextInfo open;
    open.valid = true;
    rig.engine().set_tier_info("eng", open);
    rig.engine().run_turn_as("eng", "echo");
    CHECK(rig.mock.seen_messages.back().find("may not run it")
          == std::string::npos);
}
