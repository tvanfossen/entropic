// SPDX-License-Identifier: Apache-2.0
/**
 * @file git.h
 * @brief Git MCP server — version control operations.
 * @version 1.8.5
 */

#pragma once

#include <entropic/mcp/server_base.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace entropic {

class GitStatusTool;
class GitDiffTool;
class GitLogTool;
class GitCommitTool;
class GitBranchTool;
class GitCheckoutTool;
class GitAddTool;
class GitResetTool;

/**
 * @brief Git MCP server for version control operations.
 * @version 1.8.5
 */
class GitServer : public MCPServerBase {
public:
    /**
     * @brief Construct with repo directory and data dir.
     * @param repo_dir Repository root directory.
     * @param data_dir Path to bundled data directory.
     * @param timeout_seconds v2.14.8 (gh#140): per-command wall-clock limit
     *        (`mcp.git.timeout_seconds`); the command's process group is
     *        killed when it runs out.
     * @version 2.14.8
     */
    GitServer(const std::filesystem::path& repo_dir,
              const std::string& data_dir,
              int timeout_seconds = 60);

    ~GitServer() override;

    /**
     * @brief Set working directory (repo root).
     * @param path New repo directory.
     * @return true on success.
     * @version 1.8.5
     */
    bool set_working_dir(const std::string& path) override;

    /**
     * @brief Get repo directory.
     * @return Repo root path.
     * @version 1.8.5
     */
    const std::filesystem::path& repo_dir() const;

    /**
     * @brief Per-command wall-clock limit (gh#140).
     * @return Seconds.
     * @utility
     * @version 2.14.8
     */
    int timeout_seconds() const { return timeout_seconds_; }

private:
    /**
     * @brief Construct the eight git tool instances (ctor step 1).
     * @param tools_dir Directory holding the tool JSON definitions.
     * @utility
     * @version 2.3.7
     */
    void create_git_tools(const std::string& tools_dir);

    /**
     * @brief Register the eight git tools with the base server (step 2).
     * @utility
     * @version 2.3.7
     */
    void register_git_tools();

    std::filesystem::path repo_dir_; ///< Repository root
    int timeout_seconds_ = 60;       ///< gh#140: per-command limit

    std::unique_ptr<GitStatusTool> status_;
    std::unique_ptr<GitDiffTool> diff_;
    std::unique_ptr<GitLogTool> log_;
    std::unique_ptr<GitCommitTool> commit_;
    std::unique_ptr<GitBranchTool> branch_;
    std::unique_ptr<GitCheckoutTool> checkout_;
    std::unique_ptr<GitAddTool> add_;
    std::unique_ptr<GitResetTool> reset_;
};

} // namespace entropic
