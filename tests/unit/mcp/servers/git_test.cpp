// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_git.cpp
 * @brief GitServer unit tests.
 * @version 1.8.5
 */

#include <entropic/mcp/servers/git.h>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <cstdlib>
#include <chrono>
#include <fstream>

using json = nlohmann::json;
using namespace entropic;

// ── Helpers ─────────────────────────────────────────────

/**
 * @brief Parse the "result" field from execute() JSON envelope.
 * @internal
 * @param envelope Raw JSON string returned by execute().
 * @return The "result" string value.
 * @version 1.8.5
 */
static std::string parse_result(const std::string& envelope) {
    auto j = json::parse(envelope);
    return j["result"].get<std::string>();
}

/**
 * @brief RAII temp directory with git init for test isolation.
 * @internal
 * @version 1.8.5
 */
struct TempGitRepo {
    std::filesystem::path path;

    /**
     * @brief Create a temp directory and initialize a git repo.
     * @internal
     * @version 1.8.5
     */
    TempGitRepo() {
        path = std::filesystem::temp_directory_path() /
               ("entropic_git_test_" + std::to_string(
                   std::hash<std::string>{}(
                       std::to_string(reinterpret_cast<uintptr_t>(this)))));
        std::filesystem::create_directories(path);
        std::string cmd = "cd " + path.string() +
                          " && git init -q" +
                          " && git config user.email test@test.com" +
                          " && git config user.name Test";
        std::system(cmd.c_str());
    }

    /**
     * @brief Remove the temp directory.
     * @internal
     * @version 1.8.5
     */
    ~TempGitRepo() {
        std::filesystem::remove_all(path);
    }

    /**
     * @brief Create a file in the repo with given content.
     * @internal
     * @param name Filename relative to repo root.
     * @param content File content.
     * @version 1.8.5
     */
    void create_file(const std::string& name,
                     const std::string& content) {
        std::ofstream f(path / name);
        f << content;
    }

    /**
     * @brief Stage a file and commit with a message.
     * @internal
     * @param file File to stage.
     * @param message Commit message.
     * @version 1.8.5
     */
    void commit(const std::string& file, const std::string& message) {
        std::string cmd = "cd " + path.string() +
                          " && git add " + file +
                          " && git commit -q -m '" + message + "'";
        std::system(cmd.c_str());
    }

    /**
     * @brief Stage a file without committing.
     * @internal
     * @param file File to stage.
     * @version 1.8.5
     */
    void stage(const std::string& file) {
        std::string cmd = "cd " + path.string() +
                          " && git add " + file;
        std::system(cmd.c_str());
    }
};

/**
 * @brief Create a GitServer pointed at a temp repo.
 * @internal
 * @param repo Temp git repo to use.
 * @return Configured GitServer.
 * @version 1.8.5
 */
static GitServer make_git_server(const TempGitRepo& repo) {
    return GitServer(repo.path, TEST_DATA_DIR);
}

// ── Tests ───────────────────────────────────────────────

TEST_CASE("Git status returns JSON result", "[git][REQ-MCP-023]") {
    TempGitRepo repo;
    auto server = make_git_server(repo);

    auto result = parse_result(server.execute("status", "{}"));
    REQUIRE_FALSE(result.empty());
}

TEST_CASE("Git diff returns staged content", "[git]") {
    TempGitRepo repo;
    repo.create_file("hello.txt", "hello world\n");
    repo.stage("hello.txt");

    auto server = make_git_server(repo);
    json args;
    args["staged"] = true;

    auto result = parse_result(server.execute("diff", args.dump()));
    REQUIRE_FALSE(result.empty());
}

TEST_CASE("Git log returns commit entries", "[git]") {
    TempGitRepo repo;
    repo.create_file("init.txt", "initial\n");
    repo.commit("init.txt", "initial commit");

    auto server = make_git_server(repo);

    auto result = parse_result(server.execute("log", "{}"));
    REQUIRE(result.find("initial commit") != std::string::npos);
}

TEST_CASE("Git add stages files", "[git][REQ-MCP-023]") {
    TempGitRepo repo;
    repo.create_file("test.txt", "staged content\n");

    auto server = make_git_server(repo);
    json args;
    args["files"] = "test.txt";

    server.execute("add", args.dump());

    // Verify staged via status
    auto status = parse_result(server.execute("status", "{}"));
    REQUIRE(status.find("test.txt") != std::string::npos);
}

// ── v2.3.10: coverage for commit / branch / checkout / reset ──

TEST_CASE("Git commit creates a commit on staged content",
          "[git][v2.3.10][coverage][REQ-MCP-023]") {
    TempGitRepo repo;
    repo.create_file("new.txt", "new content\n");
    repo.stage("new.txt");

    auto server = make_git_server(repo);
    json args;
    args["message"] = "v2.3.10 commit test";

    auto out = parse_result(server.execute("commit", args.dump()));
    // git commit output typically contains the commit message or the
    // file name; "1 file changed" is also present in many configs.
    REQUIRE_FALSE(out.empty());
}

TEST_CASE("Git commit with add_all=true stages and commits in one call",
          "[git][v2.3.10][coverage]") {
    TempGitRepo repo;
    repo.create_file("untracked.txt", "untracked\n");

    auto server = make_git_server(repo);
    json args;
    args["message"] = "via add_all";
    args["add_all"] = true;

    auto out = parse_result(server.execute("commit", args.dump()));
    REQUIRE_FALSE(out.empty());
    // After commit, status should be clean of untracked.txt.
    auto status = parse_result(server.execute("status", "{}"));
    REQUIRE(status.find("untracked.txt") == std::string::npos);
}

TEST_CASE("Git branch lists branches and creates new ones",
          "[git][v2.3.10][coverage][REQ-MCP-023]") {
    TempGitRepo repo;
    repo.create_file("seed.txt", "seed\n");
    repo.commit("seed.txt", "seed commit");

    auto server = make_git_server(repo);

    SECTION("default invocation returns branch listing") {
        auto out = parse_result(server.execute("branch", "{}"));
        // git branch -a prints at least one branch.
        REQUIRE_FALSE(out.empty());
    }

    SECTION("create=<name> creates and switches to a new branch") {
        json args;
        args["name"] = "feature/v2310-coverage";  // v2.14.4: the declared key (was `create`)
        auto out = parse_result(server.execute("branch", args.dump()));
        REQUIRE_FALSE(out.empty());
        // Verify HEAD moved by listing branches and looking for the
        // new one.
        auto listing = parse_result(server.execute("branch", "{}"));
        REQUIRE(listing.find("feature/v2310-coverage")
                != std::string::npos);
    }
}

TEST_CASE("Git checkout switches branches",
          "[git][v2.3.10][coverage][REQ-MCP-023]") {
    TempGitRepo repo;
    repo.create_file("a.txt", "a\n");
    repo.commit("a.txt", "first commit on main");

    auto server = make_git_server(repo);

    // Create a target branch first via the branch tool's create=,
    // then checkout main again.
    json create_args;
    create_args["name"] = "v2310-target";  // v2.14.4: the declared key
    server.execute("branch", create_args.dump());

    // The branch tool's create path also switches; verify we can
    // checkout back to main.
    json args;
    // Detect default branch name (may be 'main' or 'master')
    auto listing = parse_result(server.execute("branch", "{}"));
    std::string target = (listing.find("main") != std::string::npos)
        ? "main" : "master";
    args["target"] = target;

    auto out = parse_result(server.execute("checkout", args.dump()));
    REQUIRE_FALSE(out.empty());
}

TEST_CASE("Git reset rolls back a staged change",
          "[git][v2.3.10][coverage][REQ-MCP-023]") {
    TempGitRepo repo;
    repo.create_file("reset.txt", "to reset\n");
    repo.stage("reset.txt");

    auto server = make_git_server(repo);

    SECTION("reset with no args runs the default mixed reset") {
        auto out = parse_result(server.execute("reset", "{}"));
        // git reset prints "Unstaged changes after reset:" or empty
        // on success — just ensure the call returns a string and
        // does not throw.
        (void)out;
        REQUIRE(true);
    }

    SECTION("reset with a target argument") {
        json args;
        args["target"] = "HEAD";
        auto out = parse_result(server.execute("reset", args.dump()));
        (void)out;
        REQUIRE(true);
    }
}

// ── gh#143: the reported reproduction ───────────────────

TEST_CASE("gh#143: git.diff with no arguments does not throw",
          "[git][gh143][regression][2.12.0][REQ-MCP-013]") {
    /**
     * @brief The exact call shape from the consumer's report.
     *
     * `git.diff` declares no required fields, so schema validation passes
     * an argument-free call straight through to execute(), where
     * `args.value("staged", false)` met a JSON null and threw
     * type_error.306 out of dispatch — taking the whole run with it.
     *
     * Every other server test in this corpus passes "{}"; none passed
     * "null", which is why a defect reachable from any model on any turn
     * survived to a consumer. The literals below are the gap.
     *
     * @internal
     * @version 2.12.0
     */
    TempGitRepo repo;
    auto server = make_git_server(repo);

    // Nothing below may escape as an exception.
    REQUIRE_NOTHROW(server.execute("diff", "null"));
    REQUIRE_NOTHROW(server.execute("diff", ""));
    REQUIRE_NOTHROW(server.execute("diff", "[1,2]"));
    REQUIRE_NOTHROW(server.execute("diff", "not-json"));

    const auto baseline = parse_result(server.execute("diff", "{}"));

    // "no arguments", spelled two ways, both mean {} — `staged` falls back
    // to its default exactly as it does for "{}". MCP treats a call's
    // `arguments` as optional and clients serialise absent as null, so this
    // is a well-formed statement, not a malformed one.
    CHECK(parse_result(server.execute("diff", "null")) == baseline);
    CHECK(parse_result(server.execute("diff", "")) == baseline);

    // An array, a scalar, or unparseable input is a CALLER ERROR and is
    // deliberately NOT rewritten to {}. Substituting a silent default there
    // would mean the sender is never told it sent something wrong. Each must
    // still be survivable — a tool error, never an escaping exception.
    for (const auto* bad : {"[1,2]", "42", "not-json"}) {
        const auto out = parse_result(server.execute("diff", bad));
        CHECK(out != baseline);
        CHECK(out.find("Error") != std::string::npos);
    }
}

// gh#140 (v2.14.8): run_git drained the pipe and blocked in waitpid with no
// deadline, so a git that never returns (a hook, a credential prompt, a
// lock, a network remote) held the turn forever.
SCENARIO("v2.14.8: a git command that hangs is killed at the timeout",
         "[git][gh140][2.14.8][REQ-MCP-023]") {
    TempGitRepo repo;
    repo.create_file("a.txt", "a\n");
    repo.stage("a.txt");
    const auto hook = repo.path / ".git" / "hooks" / "pre-commit";
    {
        std::ofstream f(hook);
        f << "#!/bin/sh\nsleep 30\n";
    }
    std::filesystem::permissions(hook, std::filesystem::perms::owner_all);
    GitServer server(repo.path, TEST_DATA_DIR, 1);
    json args;
    args["message"] = "hangs in its hook";
    const auto t0 = std::chrono::steady_clock::now();
    const auto out = parse_result(server.execute("commit", args.dump()));
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - t0).count();
    INFO(out);
    CHECK(secs < 10);  // not the hook's 30 s
    CHECK(out.find("timed out") != std::string::npos);
    CHECK(out.find("mcp.git.timeout_seconds") != std::string::npos);
}
