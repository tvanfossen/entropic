// SPDX-License-Identifier: Apache-2.0
/**
 * @file entropic_server.h
 * @brief Entropic MCP server — engine-level tools including introspection.
 *
 * All tools emit directives. delegate and pipeline skip duplicate check.
 * Diagnose and inspect are read-only (no directives).
 *
 * @version 1.9.12
 */

#pragma once

#include <entropic/interfaces/i_mcp_server.h>
#include <entropic/mcp/server_base.h>
#include <entropic/mcp/session_scoped.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace entropic {

class TodoTool;
class DelegateTool;
class PipelineTool;
class CompleteTool;
class PhaseChangeTool;
class PruneContextTool;
class DiagnoseTool;
class InspectTool;
class ContextInspectTool;
class FollowupTool;          ///< gh#32 (v2.1.6) recall
class ResumeDelegationTool;  ///< gh#32 (v2.1.6) resume

/**
 * @brief Entropic MCP server for engine-level tools.
 *
 * All tools return ServerResponse with typed directives.
 * delegate and pipeline skip duplicate check.
 * Single-tier configs skip delegate/pipeline registration.
 * Diagnose, inspect, and context_inspect provide read-only introspection.
 *
 * gh#158 (v2.13.0): a SessionStateOwner — the todo list is kept per
 * session, and the facade releases a session's list with its
 * conversation.
 *
 * @version 2.13.0
 */
class EntropicServer : public MCPServerBase, public SessionStateOwner {
public:
    /**
     * @brief Construct with tier names and data dir.
     * @param tier_names Available tier names for delegate/pipeline schemas.
     * @param data_dir Path to bundled data directory.
     * @param require_context_tiers gh#162 (v2.13.0): tiers that refuse a
     *        delegation carrying no `context` references. Defaulted so
     *        every existing caller keeps its behaviour exactly.
     * @version 2.13.0
     */
    EntropicServer(const std::vector<std::string>& tier_names,
                   const std::string& data_dir,
                   const std::vector<std::string>& require_context_tiers = {});

    ~EntropicServer() override;

    /**
     * @brief delegate, pipeline and complete skip duplicate check.
     * @param tool_name Tool name.
     * @return true for delegate, pipeline and complete (v2.14.7: a
     *         completion the ON_COMPLETE hook rejected may be retried).
     * @version 2.14.7
     */
    bool skip_duplicate_check(const std::string& tool_name) const override;

    /**
     * @brief Engine directives never need the host's approval (v2.14.6).
     * @param tool_name Tool name.
     * @return false for every entropic tool.
     * @version 2.14.6
     */
    bool requires_approval(const std::string& tool_name) const override;

    /**
     * @brief Set the engine state provider for introspection tools.
     * @param provider Callback struct with engine state accessors.
     * @version 2.0.6-rc16
     */
    void set_state_provider(const entropic_state_provider_t& provider);

    /**
     * @brief Release `key`'s todo list (gh#158).
     * @param key Session key.
     * @return true when the session had a list.
     * @version 2.13.0
     */
    bool release_session(const std::string& key) override;

    /**
     * @brief Sessions holding a todo list on this server (gh#158).
     * @return Session count.
     * @version 2.13.0
     */
    std::size_t session_count() const override;

private:
    std::unique_ptr<TodoTool> todo_;
    std::unique_ptr<DelegateTool> delegate_;
    std::unique_ptr<PipelineTool> pipeline_;
    std::unique_ptr<CompleteTool> complete_;
    std::unique_ptr<PhaseChangeTool> phase_change_;
    std::unique_ptr<PruneContextTool> prune_context_;
    std::unique_ptr<DiagnoseTool> diagnose_;          ///< v1.9.12 introspection
    std::unique_ptr<InspectTool> inspect_;             ///< v1.9.12 introspection
    std::unique_ptr<ContextInspectTool> context_inspect_; ///< v2.0.6 context window
    std::unique_ptr<FollowupTool> followup_;              ///< gh#32 (v2.1.6) recall
    std::unique_ptr<ResumeDelegationTool> resume_delegation_; ///< gh#32 (v2.1.6) resume
    entropic_state_provider_t state_provider_{};  ///< Stored copy for lifetime

    /** @brief Register core tools (todo, complete, phase_change, prune).
     * @utility @version 1.9.12 */
    int register_core_tools(const std::string& tools_dir);

    /** @brief Register delegation tools if multi-tier.
     * @utility @version 1.9.12 */
    int register_delegation_tools(
        const std::string& tools_dir,
        const std::vector<std::string>& tier_names,
        const std::vector<std::string>& require_context_tiers = {});

    /** @brief Register introspection tools (diagnose, inspect, context_inspect).
     * @utility @version 2.0.6-rc16 */
    int register_introspection_tools(const std::string& tools_dir);
};

} // namespace entropic
