// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_v2150_crash_resume.cpp
 * @brief Model test: a process killed mid-delegation, then a resume (gh#232).
 *
 * A real crash, not a simulated one. A forked child configures the project
 * and runs a turn in which the lead delegates to a writer tier. A
 * PRE_TOOL_CALL hook SIGKILLs the child at the writer's first
 * filesystem.write_file: the call is in flight, the delegation row is
 * 'running', and no destructor runs. The parent then opens the SAME project
 * (and database):
 * - the row must be 'interrupted' (owner dead);
 * - entropic_resume_delegation must report write_file as unknown, fire
 *   POST_TOOL_CALL with result_kind "interrupted", and run the writer on
 *   from its saved turns, never replaying the call blindly.
 *
 * The fork happens before either process touches CUDA.
 *
 * @version 2.15.0
 */

#include <catch2/catch_test_macros.hpp>

#include <entropic/entropic.h>

#include "facade_model_helpers.h"
#include "model_test_context.h"

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using entropic::test::facade::FacadeProject;
using entropic::test::facade::TierSpec;

namespace {

/**
 * @brief PRE_TOOL_CALL hook that kills the process at a write_file.
 * @return 0 (never reached for write_file).
 * @callback
 * @version 2.15.0
 */
int die_at_write(entropic_hook_point_t, const char* ctx, char**, void*) {
    if (ctx != nullptr && std::strstr(ctx, "write_file") != nullptr) {
        raise(SIGKILL);  // the call is in flight: no result, no cleanup
    }
    return 0;
}

/**
 * @brief POST_TOOL_CALL hook recording payloads.
 * @return 0.
 * @callback
 * @version 2.15.0
 */
int record_post(entropic_hook_point_t, const char* ctx, char**, void* ud) {
    static_cast<std::vector<std::string>*>(ud)->emplace_back(ctx ? ctx : "");
    return 0;
}

/**
 * @brief The two tiers: a lead that only delegates, a writer that writes.
 * @return Tier specs.
 * @version 2.15.0
 */
std::vector<TierSpec> tiers() {
    TierSpec lead;
    lead.name = "lead";
    lead.gguf_key = "gemma4_e4b_qat";
    lead.adapter = "gemma4";
    lead.context_length = 8192;
    lead.identity_body =
        "You never write files yourself. For any request to write a file, call "
        "entropic.delegate with target \"writer\" and the request as the task. "
        "Pass only target and task.";
    lead.allowed_tools = {"entropic.delegate"};
    lead.explicit_completion = false;
    TierSpec writer;
    writer.name = "writer";
    writer.gguf_key = "gemma4_e4b_qat";
    writer.adapter = "gemma4";
    writer.context_length = 8192;
    writer.identity_body =
        "You write files with filesystem.write_file exactly as asked, then say "
        "what you wrote in one sentence.";
    writer.allowed_tools = {"filesystem.write_file", "filesystem.read_file"};
    writer.explicit_completion = false;
    return {lead, writer};
}

/**
 * @brief Id of the project's interrupted delegation, read from its database.
 * @param root Project directory.
 * @return The id, or "" when none.
 * @version 2.15.0
 */
std::string interrupted_id(const fs::path& root) {
    std::string id;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.path().filename() != "entropic.db" || !id.empty()) { continue; }
        sqlite3* db = nullptr;
        if (sqlite3_open(e.path().c_str(), &db) == SQLITE_OK) {
            sqlite3_stmt* st = nullptr;
            sqlite3_prepare_v2(db, "SELECT id FROM delegations WHERE status = 'interrupted'",
                               -1, &st, nullptr);
            if (st != nullptr && sqlite3_step(st) == SQLITE_ROW) {
                id = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            }
            sqlite3_finalize(st);
        }
        sqlite3_close(db);
    }
    return id;
}

}  // namespace

SCENARIO("v2.15.0: a delegation killed mid-call resumes without replaying the call",
         "[model][gh232][2.15.0][REQ-DELEG-002]") {
    fs::path gguf =
        entropic::test::facade::model_gguf("gemma-4-E4B-it-qat-UD-Q4_K_XL.gguf");
    REQUIRE(fs::is_regular_file(gguf));  // a missing model fails, never skips
    const std::string log_name = "v2150_crash_resume";
    start_test_log(log_name);
    FacadeProject proj("v2150_crash_resume");

    const pid_t child = fork();
    if (child == 0) {
        entropic_handle_t h = proj.setup(tiers(), "lead");
        if (h == nullptr) { _exit(3); }
        entropic_register_hook(h, ENTROPIC_HOOK_PRE_TOOL_CALL, die_at_write, nullptr, 0);
        (void)entropic::test::facade::run_session_transcript(h, "s",
            "Write the word hello into a file named out.txt.");
        _exit(4);  // reaching here means the writer never called write_file
    }
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    INFO("child status=" << status);
    REQUIRE(WIFSIGNALED(status));
    REQUIRE(WTERMSIG(status) == SIGKILL);

    entropic_handle_t h = proj.setup(tiers(), "lead");  // the next process start
    REQUIRE(h != nullptr);
    const std::string id = interrupted_id(proj.dir());
    REQUIRE_FALSE(id.empty());  // the dead owner's row was swept at open
    std::vector<std::string> posts;
    entropic_register_hook(h, ENTROPIC_HOOK_POST_TOOL_CALL, record_post, &posts, 0);
    char* raw = nullptr;
    const auto rc = entropic_resume_delegation(h, id.c_str(), &raw);
    const std::string out = entropic::test::facade::take_owned(raw);
    INFO("resume rc=" << rc << " out=" << out);
    REQUIRE(rc == ENTROPIC_OK);
    const auto j = nlohmann::json::parse(out);
    CHECK(j.at("unknown_tool_calls").dump().find("write_file") != std::string::npos);
    bool interrupted_hook = false;
    for (const auto& p : posts) {
        interrupted_hook = interrupted_hook || p.find("\"interrupted\"") != std::string::npos;
    }
    CHECK(interrupted_hook);
    CHECK(count_log_lines(log_name, "was in flight at the crash") >= 1);
    end_test_log();
}
