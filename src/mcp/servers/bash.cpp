// SPDX-License-Identifier: Apache-2.0
/**
 * @file bash.cpp
 * @brief BashServer implementation — shell command execution under an
 *        enforced timeout, one process group per command.
 * @version 2.13.0
 */

#include <entropic/mcp/servers/bash.h>

#include "process_run.h"
#include <entropic/types/run_scope.h>
#include <entropic/mcp/tool_base.h>
#include <entropic/mcp/server_base.h>
#include <entropic/types/logging.h>

#include <nlohmann/json.hpp>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static auto logger = entropic::log::get("mcp.bash");

namespace entropic {

// ── working_dir validation ──────────────────────────────────────

/**
 * @brief Reject working_dir values that would smuggle shell syntax.
 *
 * The bash tool's security model is operator approval (the engine's
 * tool-call gate), not pattern matching against the command. But
 * `working_dir` is concatenated into a shell `cd` clause, so any
 * shell metacharacter in cwd would escape the approval surface (the
 * operator approves `command`, not the constructed shell string).
 * This check rejects the obvious smuggling vectors and requires the
 * cwd be an existing directory.
 *
 * @param cwd Caller-supplied working directory string.
 * @return true only when cwd contains none of `;&|`$<>`, newline,
 *         quotes, globs or brackets AND names an existing directory;
 *         false otherwise, which rejects the call before any shell runs.
 * @req REQ-MCP-023
 * @version 2.1.1-rc1
 */
static bool is_safe_cwd(const std::string& cwd) {
    static constexpr const char* unsafe_chars = ";&|`$<>\n\r\\\"'*?(){}[]";
    if (cwd.find_first_of(unsafe_chars) != std::string::npos) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(cwd, ec);
}

// ── Running one command ─────────────────────────────────────────
//
// v2.13.0 replaced popen() with a child that leads its own process group;
// v2.14.8 (gh#140) moved that machinery to process_run so git shares it.

namespace {

/// @brief One command's outcome.
using ShellRun = ProcessRun;

/**
 * @brief Run `/bin/sh -c cmd` to completion, its deadline or a cancel.
 * @param cmd Full shell command.
 * @param timeout_s Wall-clock limit in seconds.
 * @return The run's output, exit code, and whether it timed out.
 * @req REQ-MCP-023
 * @version 2.14.8
 */
ShellRun run_shell(const std::string& cmd, int timeout_s) {
    return run_process({"/bin/sh", "-c", cmd}, timeout_s, "bash");
}

/**
 * @brief The typed error the model sees when a command hits the limit.
 *
 * Names the limit AND the elapsed time, keeps the partial output, and
 * says what to do instead — a bare "timed out" invites the model to
 * retry the same command.
 *
 * @param run The timed-out run.
 * @param limit_s The enforced limit.
 * @return `{"error":"timeout","message",...,"timeout_seconds",
 *         "elapsed_ms","output"}`.
 * @req REQ-MCP-023
 * @version 2.13.0
 */
nlohmann::json timeout_error(const ShellRun& run, int limit_s) {
    std::array<char, 32> secs{};
    std::snprintf(secs.data(), secs.size(), "%.1f",
                  static_cast<double>(run.elapsed_ms) / 1000.0);
    nlohmann::json err;
    err["error"] = "timeout";
    err["message"] = "Command exceeded the bash tool's "
        + std::to_string(limit_s) + " s timeout (ran " + secs.data()
        + " s) and was killed, together with every process it started. "
          "Output printed before the kill is in `output`. Split the work "
          "into shorter commands; the limit is set by the operator "
          "(mcp.bash.timeout_seconds).";
    err["timeout_seconds"] = limit_s;
    err["elapsed_ms"] = run.elapsed_ms;
    err["output"] = run.output;
    return err;
}

/**
 * @brief The typed error the model sees when its run was interrupted (gh#172).
 *
 * Distinct from a failure and from a timeout: nothing went wrong with the
 * command, the session was stopped. Partial output is kept.
 *
 * @param run The cancelled run.
 * @return `{"error":"cancelled","message",...,"elapsed_ms","output"}`.
 * @req REQ-MCP-023
 * @version 2.14.0
 */
nlohmann::json cancelled_error(const ShellRun& run) {
    nlohmann::json err;
    err["error"] = "cancelled";
    err["message"] = "The session was interrupted while this command ran; "
        "it was stopped together with every process it started. Output "
        "printed before then is in `output`.";
    err["elapsed_ms"] = run.elapsed_ms;
    err["output"] = run.output;
    return err;
}

/**
 * @brief The tool result for one finished, timed-out or cancelled run.
 * @param run The run.
 * @param limit_s The enforced timeout.
 * @param command The command, for the log line.
 * @return Result JSON.
 * @req REQ-MCP-023
 * @version 2.14.0
 */
nlohmann::json shell_result(const ShellRun& run, int limit_s,
                            const std::string& command) {
    nlohmann::json result;
    if (run.cancelled) {
        logger->info("Bash: CANCELLED after {} ms — process group killed, "
                     "cmd='{}'", run.elapsed_ms, command);
        result = cancelled_error(run);
    } else if (run.timed_out) {
        logger->warn("Bash: TIMEOUT after {} ms (limit {} s) — process "
                     "group killed, cmd='{}'", run.elapsed_ms, limit_s, command);
        result = timeout_error(run, limit_s);
    } else {
        logger->info("Bash: exit={}, output={} chars, {} ms, cmd='{}'",
                     run.exit_code, run.output.size(), run.elapsed_ms, command);
        result["exit_code"] = run.exit_code;
        result["output"] = run.output;
    }
    return result;
}

}  // namespace

// ── ExecuteTool ─────────────────────────────────────────────────

/**
 * @brief Tool for executing shell commands.
 * @req REQ-MCP-023
 * @version 1.8.5
 */
class ExecuteTool : public ToolBase {
public:
    /**
     * @brief Construct from tool definition with server ref.
     * @param def Tool definition loaded from JSON.
     * @param server Owning BashServer reference.
     * @utility
     * @version 1.8.5
     */
    ExecuteTool(ToolDefinition def, BashServer& server)
        : ToolBase(std::move(def)), server_(server) {}

    /**
     * @brief Execute a shell command.
     * @param args_json JSON with "command" and optional "working_dir".
     * @return ServerResponse with stdout/stderr or error.
     * @utility
     * @version 1.8.5
     */
    ServerResponse execute(const std::string& args_json) override;

private:
    BashServer& server_;
};

/**
 * @brief Execute a shell command. Operator approval is the gate.
 *
 * Security model: the engine's tool-call approval flow gates whether
 * this method runs at all. There is no command-content allowlist or
 * denylist here; the operator approves a specific `command` value
 * shown in the prompt, and that's what runs. The only validation we
 * do is on `working_dir`, because that field is concatenated into a
 * shell `cd` clause and could smuggle commands the operator never
 * saw.
 *
 * v2.13.0: the server's timeout is ENFORCED — see run_shell. A command
 * that hits it returns the typed `timeout` error instead of an exit code.
 *
 * @param args_json JSON with "command" and optional "working_dir"
 *                  (defaulting to the server's own working directory).
 * @return A ServerResponse with no directives whose result is a JSON
 *         object carrying the process exit_code and combined
 *         stdout+stderr output; or the typed `timeout` error (limit,
 *         elapsed, partial output) when the command outlived the limit;
 *         or the working_dir rejection error when the cwd failed
 *         validation — in which case no shell ran.
 * @req REQ-MCP-023
 * @version 2.14.0
 */
ServerResponse ExecuteTool::execute(const std::string& args_json) {
    auto args = nlohmann::json::parse(args_json);
    std::string command = args.at("command").get<std::string>();

    std::string cwd = args.value(
        "working_dir", server_.working_dir().string());

    logger->info("[bash.execute] cmd='{}' cwd='{}'", command, cwd);

    if (!is_safe_cwd(cwd)) {
        logger->warn("Rejected unsafe working_dir: '{}'", cwd);
        return {"Error: working_dir is not an existing directory or "
                "contains shell metacharacters", {}};
    }

    std::string full_cmd =
        "cd " + cwd + " && " + command + " 2>&1";

    const int limit = server_.timeout();
    auto run = run_shell(full_cmd, limit);
    return {shell_result(run, limit, command).dump(), {}};
}

// ── BashServer ──────────────────────────────────────────────────

/**
 * @brief Construct with working directory and data dir.
 *
 * A thin MCPServerBase subclass: it builds its one tool, registers it,
 * and overrides only get_permission_pattern and set_working_dir.
 *
 * @param working_dir Default working directory for commands.
 * @param data_dir Path to bundled data directory.
 * @param timeout Command timeout in seconds.
 * @req REQ-MCP-001
 * @req REQ-MCP-023
 * @version 1.8.5
 */
BashServer::BashServer(
    const std::filesystem::path& working_dir,
    const std::string& data_dir,
    int timeout)
    : MCPServerBase("bash")
    , working_dir_(working_dir)
    , timeout_(timeout) {

    auto def = load_tool_definition(
        "execute", "bash", data_dir + "/tools");

    execute_tool_ = std::make_unique<ExecuteTool>(
        std::move(def), *this);

    register_tool(execute_tool_.get());

    logger->info("BashServer initialized: cwd='{}' timeout={}s",
                 working_dir_.string(), timeout_);
}

/**
 * @brief Destructor.
 * @req REQ-MCP-023
 * @version 1.8.5
 */
BashServer::~BashServer() = default;

/**
 * @brief Permission pattern: "execute:{base_cmd} *".
 *
 * Approval granularity matters here: keying on the base command means
 * an operator's "always allow" applies to a command family rather than
 * to every shell invocation.
 *
 * @param tool_name Tool name.
 * @param args_json Arguments JSON.
 * @return "<tool>:<base command> *" — for `python -m x`, the pattern
 *         names `python`. Unparseable arguments degrade to a base
 *         command of "unknown" (logged), never a wildcard.
 * @req REQ-MCP-023
 * @req REQ-MCP-009
 * @version 1.8.5
 */
std::string
BashServer::get_permission_pattern(const std::string& tool_name, const std::string& args_json) const {

    std::string base_cmd = "unknown";
    try {
        auto args = nlohmann::json::parse(args_json);
        std::string cmd = args.at("command").get<std::string>();
        auto space = cmd.find(' ');
        base_cmd = (space != std::string::npos)
            ? cmd.substr(0, space) : cmd;
    } catch (const std::exception& e) {
        logger->warn("Failed to parse command for permission: {}",
                     e.what());
    }
    return tool_name + ":" + base_cmd + " *";
}

/**
 * @brief Set the working directory.
 *
 * Re-targets the server so a sandbox swap does not require
 * reconstructing it.
 *
 * @param path New working directory.
 * @return true — the re-target always succeeds; the path itself is
 *         validated per call by is_safe_cwd.
 * @req REQ-MCP-023
 * @version 1.8.5
 */
bool BashServer::set_working_dir(const std::string& path) {
    working_dir_ = path;
    logger->info("Working directory set to: {}", path);
    return true;
}

/**
 * @brief Get the working directory.
 * @return The directory commands default to when a call omits
 *         `working_dir`.
 * @req REQ-MCP-023
 * @version 1.8.5
 */
const std::filesystem::path& BashServer::working_dir() const {
    return working_dir_;
}

/**
 * @brief Get command timeout.
 * @return The enforced per-command timeout in seconds.
 * @req REQ-MCP-023
 * @version 1.8.5
 */
int BashServer::timeout() const {
    return timeout_;
}

} // namespace entropic
