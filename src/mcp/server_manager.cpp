// SPDX-License-Identifier: Apache-2.0
/**
 * @file server_manager.cpp
 * @brief ServerManager implementation.
 * @version 1.8.7
 */

#include <entropic/mcp/server_manager.h>

#include "discovery_policy.h"
#include <entropic/mcp/servers/bash.h>
#include <entropic/mcp/servers/diagnostics.h>
#include <entropic/mcp/servers/entropic_server.h>
#include <entropic/mcp/servers/filesystem.h>
#include <entropic/mcp/servers/git.h>
#include <entropic/mcp/servers/web.h>
#include <entropic/mcp/transport_stdio.h>
#include <entropic/mcp/transport_sse.h>
#include <entropic/types/logging.h>

#include <nlohmann/json.hpp>

#include <algorithm>

static auto logger = entropic::log::get("mcp.server_manager");

namespace entropic {

/**
 * @brief Construct with permission config and project directory.
 * @param permissions Permission configuration.
 * @param project_dir Project root directory.
 * @utility
 * @version 1.8.5
 */
ServerManager::ServerManager(
    const PermissionsConfig& permissions,
    const std::filesystem::path& project_dir)
    : permissions_(permissions.allow, permissions.deny),
      project_dir_(project_dir) {}

/**
 * @brief Register built-in servers based on config flags.
 *
 * The six in-process servers are all MCPServerBase subclasses, so each
 * arrives with dispatch, envelope shape and anchoring already provided
 * by the base and only its own tools and overrides on top.
 *
 * v2.13.0: the bash server gets `mcp.bash.timeout_seconds`, which it now
 * enforces; before, nothing passed a timeout and nothing read one.
 *
 * @param mcp MCP config with enable flags — a disabled server is never
 *            constructed, so its tools never appear in list_tools().
 * @param tier_names Tier names for the entropic server (drives whether
 *                   delegate/pipeline are registered at all).
 * @param data_dir Bundled data directory holding the tool descriptors.
 * @param require_context_tiers Tiers that refuse a contextless
 *        delegation (gh#162).
 * @req REQ-MCP-001
 * @req REQ-MCP-007
 * @req REQ-MCP-023
 * @version 2.14.8
 */
void ServerManager::init_builtins(
    const MCPConfig& mcp,
    const std::vector<std::string>& tier_names,
    const std::string& data_dir,
    const std::vector<std::string>& require_context_tiers) {
    if (mcp.enable_entropic) {
        register_server(std::make_unique<EntropicServer>(
            tier_names, data_dir, require_context_tiers));
    }
    if (mcp.enable_filesystem) {
        register_server(std::make_unique<FilesystemServer>(
            project_dir_, mcp.filesystem, data_dir));
    }
    if (mcp.enable_bash) {
        register_server(std::make_unique<BashServer>(
            project_dir_, data_dir, mcp.bash.timeout_seconds));
    }
    if (mcp.enable_git) {
        register_server(std::make_unique<GitServer>(  // gh#140: timeout
            project_dir_, data_dir, mcp.git.timeout_seconds));
    }
    if (mcp.enable_diagnostics) {
        register_server(std::make_unique<DiagnosticsServer>(
            project_dir_, data_dir));
    }
    if (mcp.enable_web) {
        register_server(std::make_unique<WebServer>(data_dir));
    }
}

/**
 * @brief Load the dlopen plugins listed in mcp.plugins (gh#133).
 *
 * A configured-but-absent plugin would leave the operator's stated
 * intent unmet with no signal, so every failure is typed and logged
 * with its path. Every configured path is attempted — one broken plugin
 * must not hide the diagnosis of the rest — and a plugin whose reported
 * name collides with an already-registered in-process, plugin or
 * external server is refused rather than allowed to shadow it.
 *
 * @param mcp MCP config carrying the plugin path list.
 * @return ENTROPIC_OK when every configured plugin loaded (and
 *         vacuously for an empty list); otherwise the FIRST failure's
 *         typed code — ENTROPIC_ERROR_PLUGIN_LOAD_FAILED for a dlopen
 *         failure, missing entry point, null instance or name
 *         collision, ENTROPIC_ERROR_PLUGIN_VERSION_MISMATCH for a
 *         version mismatch.
 * @req REQ-MCP-005
 * @version 2.14.0
 */
entropic_error_t ServerManager::load_plugins(const MCPConfig& mcp) {
    auto first_error = ENTROPIC_OK;

    for (const auto& path : mcp.plugins) {
        std::unique_ptr<PluginServer> plugin;
        auto rc = PluginServer::load(path, plugin);
        if (rc != ENTROPIC_OK) {
            // Keep going: attempting every path diagnoses a whole broken
            // config in one run instead of one entry per restart.
            first_error = (first_error == ENTROPIC_OK) ? rc : first_error;
            continue;
        }

        auto name = plugin->name();
        if (servers_.count(name) > 0 || find_external(name) ||
            plugin_servers_.count(name) > 0) {
            logger->error("Plugin '{}' from {} collides with an already "
                          "registered server of the same name — refusing to "
                          "shadow it", name, path.string());
            first_error = (first_error == ENTROPIC_OK)
                              ? ENTROPIC_ERROR_PLUGIN_LOAD_FAILED
                              : first_error;
            continue;
        }

        plugin->set_working_dir(project_dir_.string());
        plugin_servers_[name] = std::move(plugin);
        logger->info("Registered plugin server: {}", name);
    }

    return first_error;
}

/**
 * @brief Register a built-in server.
 * @param server Server instance (ownership transferred).
 * @utility
 * @version 1.8.5
 */
void ServerManager::register_server(
    std::unique_ptr<MCPServerBase> server) {
    auto name = server->name();
    if (servers_.count(name) > 0) {
        logger->warn("Server '{}' already registered — replacing",
                     name);
    }
    servers_[name] = std::move(server);
    logger->info("Registered server: {}", name);
}

/**
 * @brief Initialize all registered servers + external connections.
 * @utility
 * @version 1.8.7
 */
void ServerManager::initialize() {
    logger->info("Initializing {} in-process MCP servers",
                 servers_.size());
    for (auto& [name, server] : servers_) {
        logger->info("Server '{}' ready", name);
    }

    initialize_external_servers();
}

/**
 * @brief Append a server's tools to an array, prefixing each name.
 *
 * `<server>.<tool>` is the fully-qualified form the router later splits
 * back apart, so prefixing here is what makes prefix routing uniform
 * across server kinds.
 *
 * @param tools_json Server's raw tool-descriptor JSON array.
 * @param prefix Server name to prepend as `<prefix>.<tool>`.
 * @param[in,out] all Destination array, appended to in place.
 * @req REQ-MCP-007
 * @version 2.10.1
 */
static void append_prefixed_tools(const std::string& tools_json,
                                  const std::string& prefix,
                                  nlohmann::json& all) {
    auto tools = nlohmann::json::parse(tools_json);
    for (auto& tool : tools) {
        std::string orig_name = tool.at("name");
        tool["name"] = prefix + "." + orig_name;
        all.push_back(std::move(tool));
    }
}

/**
 * @brief Collect tools from the dlopen plugins (gh#133).
 *
 * Plugins report bare tool names exactly as an MCPServerBase does, so they
 * get the same prefixing. Their output is third-party, so a malformed
 * descriptor list is contained to its own plugin rather than emptying the
 * tool list for every server.
 *
 * @param[in,out] all Destination array, appended to in place.
 * @req REQ-MCP-007
 * @version 2.10.1
 */
void ServerManager::append_plugin_tools(nlohmann::json& all) const {
    for (const auto& [name, plugin] : plugin_servers_) {
        try {
            append_prefixed_tools(plugin->list_tools(), name, all);
        } catch (const std::exception& e) {
            logger->error("Plugin '{}' returned an unusable tool list: {} — "
                          "its tools are unavailable this session", name,
                          e.what());
        }
    }
}

/**
 * @brief Collect tools from connected external clients.
 *
 * Disconnected clients contribute nothing rather than blocking the list.
 *
 * @param[in,out] all Destination array (external tools arrive
 *                pre-prefixed from the client's own cache).
 * @req REQ-MCP-007
 * @version 2.14.0
 */
void ServerManager::append_external_tools(nlohmann::json& all) const {
    for (const auto& [name, client] : external_snapshot()) {
        if (!client->is_connected()) {
            continue;
        }
        auto tools = nlohmann::json::parse(client->list_tools());
        for (auto& tool : tools) {
            all.push_back(std::move(tool));
        }
    }
}

/**
 * @brief Point every in-process and plugin server at `dir` (gh#160).
 *
 * gh#158: exclusive on `root_lock_` for its own duration, so it waits out
 * any in-flight dispatch — the write of each server's root field and the
 * filesystem server's ignore-rule reload never overlap a tool call that
 * reads them. Re-entrant for a thread already inside enter_working_dir().
 *
 * @param dir New working directory.
 * @return Number of servers that accepted the change.
 * @req REQ-MCP-001
 * @req REQ-DELEG-005
 * @req REQ-LOOP-009
 * @version 2.13.0 [reviewed]
 */
size_t ServerManager::set_working_dir_all(
        const std::filesystem::path& dir) {
    std::lock_guard<ToolRootLock> exclusive(*root_lock_);
    size_t moved = 0;
    for (const auto& [name, server] : servers_) {
        if (server->set_working_dir(dir.string())) { ++moved; }
    }
    for (const auto& [name, plugin] : plugin_servers_) {
        if (plugin->set_working_dir(dir.string()) == ENTROPIC_OK) {
            ++moved;
        }
    }
    logger->info("Tool working dir → {} ({} servers moved)",
                 dir.string(), moved);
    return moved;
}

/**
 * @brief Re-root for a sandboxed delegation and keep the root lock (gh#158).
 *
 * The lock is taken BEFORE the move and kept after it, so from the first
 * re-rooted field to the restore no other thread's in-process or plugin
 * dispatch runs on this manager. The owner's own dispatches pass through.
 *
 * @param dir Sandbox directory.
 * @return Number of servers that accepted the change.
 * @req REQ-DELEG-005
 * @req REQ-LOOP-009
 * @version 2.13.0
 */
size_t ServerManager::enter_working_dir(const std::filesystem::path& dir) {
    root_lock_->lock();
    auto moved = set_working_dir_all(dir);
    logger->info("Tool root lock HELD for sandbox {} — other sessions' "
                 "in-process dispatch on this server set waits until "
                 "restore", dir.string());
    return moved;
}

/**
 * @brief Restore after enter_working_dir(), then release one lock level.
 * @param dir Directory to restore.
 * @return Number of servers moved; 0 when this thread holds no lock.
 * @req REQ-DELEG-005
 * @req REQ-LOOP-009
 * @version 2.13.0
 */
size_t ServerManager::leave_working_dir(const std::filesystem::path& dir) {
    if (!root_lock_->owned_by_this_thread()) {
        logger->error("leave_working_dir({}) from a thread that holds no "
                      "sandbox root lock — refusing, nothing moved",
                      dir.string());
        return 0;
    }
    auto moved = set_working_dir_all(dir);
    root_lock_->unlock();
    logger->info("Tool root lock released on restore to {}", dir.string());
    return moved;
}

/**
 * @brief Whether one tool descriptor asserts `readOnlyHint: true` (gh#160).
 * @param tool Tool descriptor from an MCP `tools/list` reply.
 * @return true only when the annotation is present AND true.
 * @utility
 * @version 2.13.0
 */
static bool tool_is_read_only(const nlohmann::json& tool) {
    if (!tool.is_object() || !tool.contains("annotations")) {
        return false;
    }
    const auto& ann = tool["annotations"];
    return ann.is_object() && ann.value("readOnlyHint", false);
}

/**
 * @brief Tools in one descriptor list lacking a read-only assertion.
 * @param tools_json A `tools/list` array (names already prefixed).
 * @param allowed Allow-list to restrict the check to (empty = all).
 * @return Fully-qualified names of the offending tools.
 * @req REQ-MCP-007
 * @req REQ-DELEG-005
 * @version 2.13.0
 */
std::vector<std::string> ServerManager::tools_without_readonly_hint(
        const std::string& tools_json,
        const std::vector<std::string>& allowed) {
    std::vector<std::string> unsafe;
    auto tools = nlohmann::json::parse(tools_json, nullptr, false);
    if (!tools.is_array()) { return unsafe; }
    for (const auto& tool : tools) {
        auto full = tool.value("name", std::string{});
        bool visible = allowed.empty()
            || std::find(allowed.begin(), allowed.end(), full)
                   != allowed.end();
        if (visible && !full.empty() && !tool_is_read_only(tool)) {
            unsafe.push_back(full);
        }
    }
    return unsafe;
}

/**
 * @brief External tools lacking a read-only assertion (gh#160).
 * @param allowed Allow-list to restrict the check to (empty = all).
 * @return Fully-qualified names of the offending tools.
 * @req REQ-MCP-007
 * @version 2.14.0
 */
std::vector<std::string>
ServerManager::external_tools_without_readonly_hint(
        const std::vector<std::string>& allowed) const {
    std::vector<std::string> unsafe;
    for (const auto& [name, client] : external_snapshot()) {
        if (!client->is_connected()) { continue; }
        auto found = tools_without_readonly_hint(
            client->list_tools(), allowed);
        unsafe.insert(unsafe.end(), found.begin(), found.end());
    }
    return unsafe;
}

/**
 * @brief List tools from all servers (in-process + plugin + external).
 *
 * Concatenates all three server kinds so the model sees one flat tool
 * list and never has to know which kind backs a given tool.
 *
 * @return JSON array string of fully-qualified `<server>.<tool>`
 *         descriptors from every in-process server, every loaded plugin
 *         and every connected external client; "[]" when nothing is
 *         registered.
 * @req REQ-MCP-007
 * @version 2.14.0
 */
std::string ServerManager::list_tools() const {
    auto all = nlohmann::json::array();

    // In-process servers
    for (const auto& [name, server] : servers_) {
        append_prefixed_tools(server->list_tools(), name, all);
    }

    append_plugin_tools(all);     // gh#133 (v2.10.1)
    append_external_tools(all);

    logger->info("Tool list: {} tools from {} server(s) + {} plugin(s) + "
                 "{} external", all.size(), servers_.size(),
                 plugin_servers_.size(), external_snapshot().size());
    return all.dump();
}

/**
 * @brief Execute a tool call via the appropriate server.
 *
 * Builds the `<tool>:<args-summary>` pattern and consults the deny list
 * BEFORE routing, so a denied call short-circuits without ever reaching
 * the server. A call matching neither list is not denied here — the
 * engine's approval callback does the prompting.
 *
 * @param tool_name Fully-qualified name (`<server>.<tool>`).
 * @param args_json JSON arguments.
 * @return ServerResponse JSON envelope — the server's own on the routed
 *         path, or one whose `result` is
 *         "Error: Permission denied for <tool>" with empty directives
 *         when the deny list matched.
 * @req REQ-MCP-009
 * @req REQ-MCP-007
 * @req REQ-MCP-002
 * @version 1.8.7
 */
std::string ServerManager::execute(
    const std::string& tool_name,
    const std::string& args_json) {

    // Check permissions first
    auto pattern = tool_name + ":" + args_to_pattern(args_json);
    if (permissions_.is_denied(tool_name, pattern)) {
        logger->warn("Permission denied: {}", tool_name);
        nlohmann::json resp;
        resp["result"] = "Error: Permission denied for " + tool_name;
        resp["directives"] = nlohmann::json::array();
        return resp.dump();
    }

    return route_tool_call(tool_name, args_json);
}

/**
 * @brief Get a registered in-process server by name.
 * @param name Server name (the routing prefix, no tool suffix).
 * @return Non-owning pointer to the in-process server, or nullptr when
 *         the name is unknown OR names a plugin/external server — those
 *         are peers, not MCPServerBase subclasses.
 * @req REQ-MCP-007
 * @version 2.0.6
 */
MCPServerBase* ServerManager::get_server(const std::string& name) const {
    auto it = servers_.find(name);
    return (it != servers_.end()) ? it->second.get() : nullptr;
}

/**
 * @brief Install the outside-root approver on the filesystem server.
 *
 * v2.13.0. A set with `enable_filesystem: false` has nothing to receive
 * it, which is not an error — there is then no path-taking tool whose
 * escapes need deciding.
 *
 * Shared on `root_lock_` (gh#158): the install logs the server's root,
 * which a concurrent sandbox swap writes.
 *
 * @param fn Approver, or nullptr to clear.
 * @param user_data Forwarded to `fn`.
 * @return true when a filesystem server received it.
 * @req REQ-MCP-021
 * @version 2.13.0 [reviewed]
 */
bool ServerManager::set_outside_root_approver(OutsideRootApprover fn,
                                              void* user_data) {
    ToolRootShared root(*root_lock_, "set_outside_root_approver");
    auto* fs_server = dynamic_cast<FilesystemServer*>(
        get_server("filesystem"));
    if (fs_server != nullptr) {
        fs_server->set_outside_root_approver(fn, user_data);
    }
    return fs_server != nullptr;
}

/**
 * @brief Release every in-process server's state for one session (gh#158).
 *
 * Cross-casts each in-process server to SessionStateOwner rather than
 * adding a virtual to MCPServerBase, whose vtable is plugin ABI. Plugins
 * and external servers hold no engine-side per-session state, so they are
 * not visited. `servers_` is written only during configuration, so the
 * iteration needs no lock beyond each owner's own.
 *
 * @param key Session key ("" = the default session).
 * @return Number of servers that held state for `key`.
 * @req REQ-LOOP-009
 * @req REQ-MCP-021
 * @version 2.13.0
 */
std::size_t ServerManager::release_session(const std::string& key) {
    std::size_t released = 0;
    for (const auto& [name, server] : servers_) {
        auto* owner = dynamic_cast<SessionStateOwner*>(server.get());
        if (owner != nullptr && owner->release_session(key)) {
            ++released;
        }
    }
    logger->info("Released session '{}' tool state on {} server(s)",
                 key, released);
    return released;
}

/**
 * @brief List all registered server names.
 * @return Every routable prefix across all three kinds — in-process
 *         servers, then dlopen plugins, then external clients
 *         (connected or not); empty when none are registered.
 * @req REQ-MCP-007
 * @version 2.14.0
 */
std::vector<std::string> ServerManager::server_names() const {
    std::vector<std::string> names;
    for (const auto& [name, _] : servers_) {
        names.push_back(name);
    }
    for (const auto& [name, _] : plugin_servers_) {  // gh#133 (v2.10.1)
        names.push_back(name);
    }
    for (const auto& [name, _] : external_snapshot()) {
        names.push_back(name);
    }
    return names;
}

/**
 * @brief Get the JSON Schema for a tool's input parameters.
 *
 * Resolves from the in-process registry first, then falls back to the
 * plugin's own descriptor list, so a plugin tool is argument-validated
 * on exactly the same terms a built-in is.
 *
 * @param tool_name Fully-qualified tool name (`<server>.<tool>`).
 * @return The tool's declared inputSchema JSON; an empty string for an
 *         unknown server or tool — which ToolExecutor::check_schema
 *         reads as "nothing to validate".
 * @req REQ-MCP-008
 * @req REQ-MCP-013
 * @version 2.10.1
 */
std::string ServerManager::get_tool_schema(
    const std::string& tool_name) const {
    auto prefix = extract_prefix(tool_name);
    auto local_name = extract_local_name(tool_name);
    auto it = servers_.find(prefix);
    if (it != servers_.end()) {
        auto* tool = it->second->registry().get_tool(local_name);
        return (tool != nullptr) ? tool->definition().input_schema
                                 : std::string{};
    }
    // gh#133 (v2.10.1): without this a plugin's declared inputSchema would be
    // invisible to ToolExecutor::check_schema, which skips validation on an
    // empty schema — plugin tools would silently forgo the argument checking
    // every built-in server's tools get.
    return plugin_tool_schema(prefix, local_name);
}

/**
 * @brief Look up a plugin tool's inputSchema from its descriptor list.
 *
 * A descriptor list that fails to parse logs an error and degrades to
 * "no schema" rather than throwing through the routing path.
 *
 * @param prefix Plugin server name.
 * @param local_name Local tool name.
 * @return The tool's `inputSchema` (camelCase, matching the bundled
 *         descriptors) serialised as JSON; an empty string when the
 *         prefix is not a plugin, the tool is absent, the descriptor
 *         omits inputSchema, or the list is unparseable.
 * @req REQ-MCP-008
 * @version 2.10.1
 */
std::string ServerManager::plugin_tool_schema(
    const std::string& prefix,
    const std::string& local_name) const {

    auto it = plugin_servers_.find(prefix);
    if (it == plugin_servers_.end()) {
        return "";
    }
    try {
        auto tools = nlohmann::json::parse(it->second->list_tools());
        for (const auto& tool : tools) {
            if (tool.value("name", std::string{}) == local_name) {
                return tool.value("inputSchema",
                                  nlohmann::json::object()).dump();
            }
        }
    } catch (const std::exception& e) {
        logger->error("Plugin '{}': cannot read schema for tool '{}': {}",
                      prefix, local_name, e.what());
    }
    return "";
}

/**
 * @brief Route a tool call to the correct server (in-process or external).
 *
 * Splits `<server>.<tool>` and tries, in this fixed order: in-process
 * MCPServerBase, then dlopen PluginServer, then ExternalMCPClient.
 * Plugins and external clients are deliberately parallel peers rather
 * than MCPServerBase subclasses — the base's list_tools/execute are
 * non-virtual and would present an empty registry.
 *
 * gh#158 (v2.13.0): an in-process or plugin dispatch holds `root_lock_`
 * SHARED for its duration — those are the servers a sandbox swap
 * re-roots. While another session's sandboxed delegation holds it
 * exclusively the call WAITS, then resolves against the restored root;
 * before this it resolved inside that session's sandbox. External
 * servers are separate processes the swap never moves, so they take
 * nothing.
 *
 * @param tool_name Fully-qualified name (`<server>.<tool>`).
 * @param args_json JSON arguments.
 * @return The resolved server's ServerResponse JSON envelope; for an
 *         unrecognised prefix, an error envelope naming the unknown
 *         server rather than a throw.
 * @req REQ-MCP-007
 * @req REQ-LOOP-009
 * @version 2.13.0
 */
std::string ServerManager::route_tool_call(
    const std::string& tool_name,
    const std::string& args_json) {

    auto prefix = extract_prefix(tool_name);
    auto local_name = extract_local_name(tool_name);

    // Try in-process server first
    auto it = servers_.find(prefix);
    if (it != servers_.end()) {
        ToolRootShared root(*root_lock_, tool_name);
        return it->second->execute(local_name, args_json);
    }

    // gh#133 (v2.10.1): try a loaded plugin
    auto plug_it = plugin_servers_.find(prefix);
    if (plug_it != plugin_servers_.end()) {
        ToolRootShared root(*root_lock_, tool_name);
        return route_plugin_call(*plug_it->second, local_name, args_json);
    }

    return route_external_or_unknown(prefix, tool_name, local_name, args_json);
}

/**
 * @brief Route to an external client, or report an unknown server prefix.
 *
 * Split out of route_tool_call when gh#133 added the plugin branch — the
 * combined form exceeded the 3-return gate.
 *
 * @param prefix Server prefix.
 * @param tool_name Fully-qualified name.
 * @param local_name Local tool name.
 * @param args_json JSON arguments.
 * @return The external client's ServerResponse envelope when the prefix
 *         names one; otherwise an envelope whose `result` is
 *         "Error: Unknown server '<prefix>'" with empty directives.
 * @req REQ-MCP-007
 * @req REQ-MCP-002
 * @version 2.14.0
 */
std::string ServerManager::route_external_or_unknown(
    const std::string& prefix,
    const std::string& tool_name,
    const std::string& local_name,
    const std::string& args_json) {

    // gh#171: our own reference keeps the client alive for the whole call,
    // even if a disconnect removes it from the registry meanwhile.
    if (auto client = find_external(prefix)) {
        return route_external_call(client.get(), tool_name, local_name,
                                   args_json);
    }

    logger->warn("Unknown server: {}", prefix);
    nlohmann::json resp;
    resp["result"] = "Error: Unknown server '" + prefix + "'";
    resp["directives"] = nlohmann::json::array();
    return resp.dump();
}

/**
 * @brief Route a tool call to an external client (with disconnect check).
 * @param client External client pointer.
 * @param tool_name Full tool name (for error messages).
 * @param local_name Local tool name.
 * @param args_json JSON arguments.
 * @return The client's ServerResponse envelope when connected; a
 *         disconnected-server error envelope otherwise — a known but
 *         down server is reported, never hung on.
 * @req REQ-MCP-007
 * @req REQ-MCP-025
 * @version 1.8.7
 */
std::string ServerManager::route_external_call(
    ExternalMCPClient* client,
    const std::string& tool_name,
    const std::string& local_name,
    const std::string& args_json) {

    if (!client->is_connected()) {
        auto prefix = extract_prefix(tool_name);
        return disconnected_error(tool_name, prefix);
    }
    return client->execute(local_name, args_json);
}

/**
 * @brief Route a tool call to a loaded plugin (gh#133).
 *
 * A plugin is third-party code returning a string the engine did not
 * produce, so its envelope is validated before it reaches the agent loop —
 * a malformed response becomes a normal tool error rather than an exception
 * unwinding through the loop.
 *
 * @param plugin Target plugin.
 * @param local_name Local tool name.
 * @param args_json JSON arguments.
 * @return The plugin's own ServerResponse envelope when it parses as an
 *         object carrying `result`; otherwise a synthesised error
 *         envelope naming the plugin and the parse problem.
 * @req REQ-MCP-007
 * @req REQ-MCP-002
 * @version 2.10.1
 */
std::string ServerManager::route_plugin_call(
    PluginServer& plugin,
    const std::string& local_name,
    const std::string& args_json) {

    std::string raw;
    try {
        raw = plugin.execute(local_name, args_json);
        auto parsed = nlohmann::json::parse(raw);
        if (!parsed.is_object() || !parsed.contains("result")) {
            throw std::runtime_error("missing 'result' field");
        }
        return raw;
    } catch (const std::exception& e) {
        logger->error("Plugin '{}' returned an invalid response for tool "
                      "'{}': {} — raw response: {}",
                      plugin.name(), local_name, e.what(), raw);
        nlohmann::json resp;
        resp["result"] = "Error: plugin '" + plugin.name() +
                         "' returned an invalid response: " + e.what();
        resp["directives"] = nlohmann::json::array();
        return resp.dump();
    }
}

/**
 * @brief Check if tool is explicitly allowed.
 *
 * Builds the same `<tool>:<args-summary>` pattern execute() uses, so an
 * argument-level allow entry matches here on exactly the terms it will
 * match at dispatch.
 *
 * @param tool_name Fully-qualified tool name.
 * @param args_json Tool arguments.
 * @return true when the operator's allow list matches this call, false
 *         otherwise — false means "not pre-approved", not "denied".
 * @req REQ-MCP-009
 * @version 1.8.5
 */
bool ServerManager::is_explicitly_allowed(
    const std::string& tool_name,
    const std::string& args_json) const {
    auto pattern = tool_name + ":" + args_to_pattern(args_json);
    return permissions_.is_allowed(tool_name, pattern);
}

/**
 * @brief Generate permission pattern via server delegation.
 *
 * The pattern an "always allow/deny" decision is stored under is chosen
 * by the OWNING server, so a server can pick a finer granularity than
 * the tool name (BashServer keys on the base command).
 *
 * @param tool_name Fully-qualified tool name.
 * @param args_json Tool arguments.
 * @return The owning in-process server's pattern when the prefix is
 *         known; the fully-qualified tool name as a fallback when it is
 *         not (plugin/external/unknown prefix).
 * @req REQ-MCP-009
 * @version 1.8.5
 */
std::string ServerManager::get_permission_pattern(
    const std::string& tool_name,
    const std::string& args_json) const {
    auto prefix = extract_prefix(tool_name);
    auto it = servers_.find(prefix);
    if (it != servers_.end()) {
        return it->second->get_permission_pattern(
            tool_name, args_json);
    }
    return tool_name;
}

/**
 * @brief Check if tool should skip duplicate detection.
 * @param tool_name Fully-qualified tool name.
 * @return The owning server's skip_duplicate_check answer for the local
 *         tool name; false when the prefix is not an in-process server,
 *         i.e. plugin and external tools are always duplicate-checked.
 * @req REQ-MCP-015
 * @version 1.8.5
 */
bool ServerManager::skip_duplicate_check(
    const std::string& tool_name) const {
    auto prefix = extract_prefix(tool_name);
    auto it = servers_.find(prefix);
    if (it != servers_.end()) {
        auto local = extract_local_name(tool_name);
        return it->second->skip_duplicate_check(local);
    }
    return false;
}

/**
 * @brief Whether a tool call needs the host's approval (v2.14.6).
 *
 * Mirrors skip_duplicate_check: only an in-process server is asked. Routing
 * prefers in-process servers too, so a prefix answered here is the server
 * the call will actually reach.
 *
 * @param tool_name Fully-qualified tool name.
 * @return The owning in-process server's requires_approval answer for the
 *         local name; true when the prefix is not an in-process server.
 * @req REQ-MCP-012
 * @version 2.14.6
 */
bool ServerManager::requires_approval(
    const std::string& tool_name) const {
    auto it = servers_.find(extract_prefix(tool_name));
    return it == servers_.end()
        || it->second->requires_approval(extract_local_name(tool_name));
}

/**
 * @brief Get the required access level for a tool.
 *
 * Falling back to WRITE means an unknown tool name cannot be used to
 * slip a call past a READ-only key set.
 *
 * @param tool_name Fully-qualified tool name.
 * @return The tool's declared MCPAccessLevel when it resolves;
 *         MCPAccessLevel::WRITE for an unknown server or tool.
 * @req REQ-MCP-011
 * @version 1.9.4
 */
MCPAccessLevel ServerManager::get_required_access_level(
    const std::string& tool_name) const {
    auto prefix = extract_prefix(tool_name);
    auto it = servers_.find(prefix);
    if (it != servers_.end()) {
        auto local = extract_local_name(tool_name);
        auto* tool = it->second->registry().get_tool(local);
        if (tool != nullptr) {
            return tool->required_access_level();
        }
    }
    return MCPAccessLevel::WRITE;  // Safe default
}

/**
 * @brief Add a runtime permission pattern.
 *
 * Backs the operator's "always allow/deny" decision — the pattern takes
 * effect on the next call.
 *
 * @param pattern Permission pattern, normally the one
 *                get_permission_pattern() produced for this call.
 * @param allow true for the allow list, false for the deny list.
 * @req REQ-MCP-009
 * @version 1.8.5
 */
void ServerManager::add_permission(
    const std::string& pattern, bool allow) {
    permissions_.add_permission(pattern, allow);
}

/**
 * @brief Shutdown all servers (in-process + external).
 *
 * Ordered teardown: health monitor stopped, external clients
 * disconnected, then plugin instances destroyed and their libraries
 * dlclosed BEFORE the in-process servers, so nothing can call into an
 * unmapped .so.
 *
 * @req REQ-MCP-006
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::shutdown() {
    // Stop health monitor first
    if (health_monitor_) {
        health_monitor_->stop();
    }

    // Disconnect external clients — taken out under the lock, disconnected
    // after it (gh#171: never I/O while holding external_mutex_).
    std::map<std::string, std::shared_ptr<ExternalMCPClient>> clients;
    {
        std::unique_lock<std::shared_mutex> lock(*external_mutex_);
        clients.swap(external_clients_);
        server_info_.clear();
    }
    for (auto& [name, client] : clients) {
        client->disconnect();
    }

    // gh#133 (v2.10.1): destroy plugin instances and dlclose their libraries
    // before the in-process servers, so nothing can call into an unmapped .so.
    logger->info("Unloading {} MCP plugin(s)", plugin_servers_.size());
    plugin_servers_.clear();

    // Destroy in-process servers
    logger->info("Shutting down {} MCP servers", servers_.size());
    servers_.clear();
}

/**
 * @brief Extract server prefix from fully-qualified tool name.
 * @param tool_name E.g., "filesystem.read_file".
 * @return The text before the first '.' ("filesystem"); the whole input
 *         when there is no '.', which then fails to match any
 *         registered server and routes to the unknown-server envelope.
 * @req REQ-MCP-007
 * @version 1.8.5
 */
std::string ServerManager::extract_prefix(
    const std::string& tool_name) {
    auto dot = tool_name.find('.');
    if (dot == std::string::npos) {
        return tool_name;
    }
    return tool_name.substr(0, dot);
}

/**
 * @brief Extract local tool name from fully-qualified name.
 * @param tool_name E.g., "filesystem.read_file".
 * @return The text after the first '.' ("read_file") — the name the
 *         target server's own registry knows; the whole input when
 *         there is no '.'.
 * @req REQ-MCP-007
 * @version 1.8.5
 */
std::string ServerManager::extract_local_name(
    const std::string& tool_name) {
    auto dot = tool_name.find('.');
    if (dot == std::string::npos) {
        return tool_name;
    }
    return tool_name.substr(dot + 1);
}

/**
 * @brief Build args-to-pattern string for permission matching.
 *
 * The args half of the `<tool>:<args-summary>` pattern an argument-level
 * permission entry is matched against.
 *
 * @param args_json JSON arguments.
 * @return The first argument's value when it is a string; "*" for empty
 *         / "{}" arguments, a non-string first value, or unparseable
 *         JSON — the wildcard so a tool-level pattern still matches.
 * @req REQ-MCP-009
 * @version 1.8.5
 */
std::string ServerManager::args_to_pattern(
    const std::string& args_json) {
    if (args_json.empty() || args_json == "{}") {
        return "*";
    }
    try {
        auto j = nlohmann::json::parse(args_json);
        if (j.is_object() && !j.empty()) {
            auto first = j.begin();
            if (first->is_string()) {
                return first->get<std::string>();
            }
        }
    } catch (...) {
        // Parse failure — treat as wildcard
    }
    return "*";
}

// ── v1.8.7: External server methods ─────────────────────

/**
 * @brief Set MCP config for external server initialization.
 * @param config MCP configuration.
 * @utility
 * @version 1.8.7
 */
void ServerManager::set_mcp_config(const MCPConfig& config) {
    mcp_config_ = config;
}

/**
 * @brief Signal every external client to cancel its in-flight tool.
 *
 * Called by AgentEngine::interrupt() via a facade-wired callback so
 * tool dispatches to docs_server.py / bash / git unwind within ~100ms
 * of Ctrl+C instead of running to completion. (P1-10, 2.0.6-rc16)
 *
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::interrupt_external_tools() {
    for (auto& [_, client] : external_snapshot()) {
        if (client) { client->interrupt(); }
    }
}

/**
 * @brief Release the interrupt on every external client.
 *
 * gh#150: the counterpart to interrupt_external_tools(). Without it an
 * interrupt was permanent — the engine cleared its own flag and the
 * transports were never told, so every external MCP server stayed dead
 * until the host process restarted. For a host serving several clients
 * over the bridge, one disconnect took every external server away from
 * all of them.
 *
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::clear_external_tool_interrupts() {
    for (auto& [_, client] : external_snapshot()) {
        if (client) { client->clear_interrupt(); }
    }
}

/**
 * @brief Connect declared servers, then the enabled discovered ones.
 *
 * Declared (`mcp.external_servers`) first, so a discovered entry can never
 * shadow one; each half refuses anything that would connect back to this
 * handle's own bridge. A HealthMonitor starts only when a server connected.
 *
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::initialize_external_servers() {
    connect_declared_servers();
    connect_discovered_servers();

    health_monitor_ = std::make_unique<HealthMonitor>(
        ReconnectPolicy(mcp_config_.reconnect),
        mcp_config_.health_check_interval_ms);
    for (auto& [name, client] : external_clients_) {
        health_monitor_->watch(name, client.get());
    }
    if (!external_clients_.empty()) {
        health_monitor_->start();
    }
    logger->info("External MCP: {} servers connected",
                 external_clients_.size());
}

/**
 * @brief Connect every server the operator declared in config (v2.14.0).
 *
 * Declared = enabled: no hook is consulted. The one refusal is a server that
 * would connect back to this handle's own bridge (gh#200) — that is never a
 * request anyone meant to make.
 *
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::connect_declared_servers() {
    for (const auto& [name, entry] : mcp_config_.external_servers) {
        ExternalServerConfig probe;
        probe.name = name;
        probe.transport = entry.command.empty() ? "sse" : "stdio";
        probe.command = entry.command;
        probe.args = entry.args;
        if (launches_own_bridge(probe, own_bridge_socket_, project_dir_)) {
            logger->warn("[mcp] declared server '{}' would connect to this "
                         "handle's own bridge ({}) — refused (gh#200)",
                         name, own_bridge_socket_.string());
            continue;
        }
        auto client = create_external_client(name, entry);
        connect_and_register_external(name, std::move(client),
                                      "config", entry.url, entry.command);
    }
}

/**
 * @brief Discover `.mcp.json` servers and connect only the enabled ones.
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::connect_discovered_servers() {
    mcp_json_discovery_ = std::make_unique<MCPJsonDiscovery>(project_dir_);
    std::set<std::string> existing;
    for (const auto& [name, _] : servers_) { existing.insert(name); }
    for (const auto& [name, _] : external_clients_) { existing.insert(name); }

    for (const auto& cfg : mcp_json_discovery_->discover(existing)) {
        if (!admit_discovered(cfg)) { continue; }
        auto client = create_external_client(cfg);
        connect_and_register_external(cfg.name, std::move(client),
                                      "mcp_json", cfg.url, cfg.command);
    }
}

/**
 * @brief Whether a discovered server may be launched (gh#199/#200).
 *
 * Own bridge: never. Then config: disabled refuses, enabled admits. Then the
 * approver; with none installed, refuse — silence is not consent here.
 * Every refusal is logged with its reason so an operator can see why a
 * server their repository declares is not running.
 *
 * @param cfg Discovered server config.
 * @return true to connect.
 * @utility
 * @version 2.14.0
 */
bool ServerManager::admit_discovered(const ExternalServerConfig& cfg) const {
    const char* why = nullptr;
    if (launches_own_bridge(cfg, own_bridge_socket_, project_dir_)) {
        why = "it would connect to this handle's own bridge (gh#200)";
    } else {
        switch (mcpjson_config_verdict(cfg.name, mcp_config_)) {
        case McpJsonConfigVerdict::disabled:
            why = "it is listed in mcp.disabled_mcpjson_servers";
            break;
        case McpJsonConfigVerdict::enabled:
            break;
        case McpJsonConfigVerdict::ask:
            if (discovered_approver_ == nullptr) {
                why = "it is not enabled and no PRE_MCP_SERVER_CONNECT hook "
                      "is registered to approve it";
            } else if (!discovered_approver_(
                           discovered_server_json(cfg, project_dir_),
                           discovered_approver_ud_)) {
                why = "the PRE_MCP_SERVER_CONNECT hook refused it";
            }
            break;
        }
    }
    if (why != nullptr) {
        logger->info("[mcp] discovered server '{}' not connected: {}",
                     cfg.name, why);
    }
    return why == nullptr;
}

/**
 * @brief Install the discovered-server approver (v2.14.0, gh#199).
 * @param fn Approver, or nullptr to clear.
 * @param user_data Forwarded to `fn`.
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::set_discovered_server_approver(
    DiscoveredServerApprover fn, void* user_data) {
    discovered_approver_ = fn;
    discovered_approver_ud_ = user_data;
}

/**
 * @brief Record the socket this handle's bridge binds (v2.14.0, gh#200).
 * @param socket Bridge socket path; empty when the handle runs no bridge.
 * @req REQ-MCP-025
 * @version 2.14.0
 */
void ServerManager::set_own_bridge_socket(const std::filesystem::path& socket) {
    own_bridge_socket_ = socket;
}

/**
 * @brief Connect an external client and register it.
 * @param name Server name.
 * @param client Client to connect.
 * @param source Source identifier ("config", "mcp_json", "runtime").
 * @param url SSE URL (may be empty).
 * @param command Stdio command (may be empty).
 * @return The registered client, or null when the name was registered
 *         concurrently (the new connection is then disconnected).
 * @req REQ-MCP-025
 * @version 2.14.0
 */
std::shared_ptr<ExternalMCPClient>
ServerManager::connect_and_register_external(
    const std::string& name,
    std::unique_ptr<ExternalMCPClient> client,
    const std::string& source,
    const std::string& url,
    const std::string& command) {

    ServerInfo info;
    info.name = name;
    info.transport = url.empty() ? "stdio" : "sse";
    info.url = url;
    info.command = command;
    info.source = source;
    info.status = "disconnected";

    bool ok = client->connect();
    if (ok) {
        info.status = "connected";
        info.connected_at = std::chrono::system_clock::now();
    } else {
        info.status = "error";
        logger->error("Failed to connect external server '{}'", name);
    }

    // gh#171: the connect above ran with no lock; registration re-checks the
    // name under it, because another thread may have registered it meanwhile.
    std::shared_ptr<ExternalMCPClient> shared = std::move(client);
    bool inserted = false;
    {
        std::unique_lock<std::shared_mutex> lock(*external_mutex_);
        inserted = external_clients_.emplace(name, shared).second;
        if (inserted) { server_info_[name] = info; }
    }
    if (!inserted) {
        logger->warn("External server '{}' was registered concurrently — "
                     "refusing the second connection", name);
        shared->disconnect();
        shared.reset();
    }
    return shared;
}

/**
 * @brief Construct a Transport from a spec (single source of truth).
 *
 * Issue #9 (v2.1.4): consolidates transport construction. SSE if
 * `transport=="sse"` OR `url` is non-empty AND `command` is empty,
 * Stdio otherwise. Stdio transport receives env verbatim (caller is
 * responsible for env blocklist enforcement before populating spec).
 *
 * @param spec External server configuration.
 * @return An SSETransport when the spec asks for SSE (or carries a URL
 *         and no command), a StdioTransport otherwise — the latter
 *         labelled with the registered server name so child stderr and
 *         lifecycle logs identify the server, not the spawn command.
 * @req REQ-MCP-025
 * @version 2.13.0
 */
std::unique_ptr<Transport> ServerManager::make_transport(
    const ExternalServerConfig& spec) const {
    bool prefer_sse = (spec.transport == "sse")
        || (!spec.url.empty() && spec.command.empty());
    if (prefer_sse) {
        return std::make_unique<SSETransport>(spec.url);
    }
    // gh#19 (v2.1.5): pass the registered server name as the display
    // label so child stderr lines and lifecycle logs identify the
    // server, not the resolved spawn command (which collides when
    // multiple servers share an entrypoint like /usr/bin/env python).
    auto transport = std::make_unique<StdioTransport>(
        spec.name, spec.command, spec.args, spec.env,
        /*default_timeout_ms=*/30000U);
    // gh#166 (v2.13.0): spawn the child IN the repository its tools are
    // supposed to serve. An explicit spec value wins; otherwise the
    // manager's own root, which for a workspace is the workspace root.
    transport->set_working_dir(spec.working_dir.empty()
                                   ? project_dir_.string()
                                   : spec.working_dir);
    return transport;
}

/**
 * @brief Connect (canonical spec-based) — Issue #9, v2.1.4.
 *
 * The full ExternalServerConfig is honored. Replaces the pre-2.1.4
 * runtime path which silently dropped env (and any future spec field).
 *
 * @param spec External server configuration.
 * @return The connected server's prefixed tool names; an empty vector
 *         when the name is already registered (refused rather than
 *         shadowed), when the connection failed, or when the tool list
 *         could not be parsed.
 * @req REQ-MCP-025
 * @req REQ-MCP-007
 * @version 2.14.0
 */
std::vector<std::string> ServerManager::connect_external_server(
    const ExternalServerConfig& spec) {

    if (servers_.count(spec.name) > 0 || find_external(spec.name)) {
        logger->warn("Server '{}' already registered", spec.name);
        return {};
    }

    auto client = create_external_client(spec);  // gh#175: one factory

    // gh#171: the registered client comes back from registration rather than
    // being re-read with operator[], which INSERTED, unlocked, on a miss.
    auto registered = connect_and_register_external(
        spec.name, std::move(client), "runtime", spec.url, spec.command);
    if (!registered) { return {}; }
    if (health_monitor_) {
        health_monitor_->watch(spec.name, registered.get());
    }

    // Parse tool names from cached list
    std::vector<std::string> tool_names;
    auto tools_json = registered->list_tools();
    try {
        auto tools = nlohmann::json::parse(tools_json);
        for (const auto& t : tools) {
            tool_names.push_back(t["name"].get<std::string>());
        }
    } catch (...) {}

    return tool_names;
}

/**
 * @brief Legacy primitive-args overload — forwards to spec-based API.
 *
 * Retained for in-tree callers that pre-date #9. New code should use
 * the spec-based overload.
 *
 * @utility
 * @version 2.1.4
 */
std::vector<std::string> ServerManager::connect_external_server(
    const std::string& name,
    const std::string& command,
    const std::vector<std::string>& args,
    const std::string& url) {
    ExternalServerConfig spec;
    spec.name = name;
    spec.command = command;
    spec.args = args;
    spec.url = url;
    return connect_external_server(spec);
}

/**
 * @brief Disconnect and remove an external server.
 * @param name Server name.
 * @utility
 * @version 2.14.0
 */
void ServerManager::disconnect_external_server(
    const std::string& name) {

    std::shared_ptr<ExternalMCPClient> client;
    {
        std::unique_lock<std::shared_mutex> lock(*external_mutex_);
        auto it = external_clients_.find(name);
        if (it != external_clients_.end()) {
            client = std::move(it->second);
            external_clients_.erase(it);
            server_info_.erase(name);
        }
    }
    if (!client) {
        logger->warn("External server '{}' not found", name);
        return;
    }
    if (health_monitor_) {
        health_monitor_->unwatch(name);
    }
    // gh#171: a call already routed to this client still holds its own
    // reference; the client is destroyed when the last one drops.
    client->disconnect();

    logger->info("External server '{}' disconnected", name);
}

/**
 * @brief Get snapshot of all servers with current status.
 * @return One ServerInfo per registered server across all three kinds,
 *         keyed by name — external entries carry their live transport,
 *         status and source; in-process servers report
 *         in_process/connected/builtin; plugins report plugin/plugin
 *         plus the .so path so `entropic inspect` can tell them apart.
 * @req REQ-MCP-007
 * @version 2.14.0
 */
std::map<std::string, ServerInfo>
ServerManager::list_server_info() const {
    std::map<std::string, ServerInfo> result;
    {
        std::shared_lock<std::shared_mutex> lock(*external_mutex_);
        result = server_info_;
    }

    // Add in-process servers
    for (const auto& [name, _] : servers_) {
        if (result.count(name) == 0) {
            ServerInfo info;
            info.name = name;
            info.transport = "in_process";
            info.status = "connected";
            info.source = "builtin";
            result[name] = info;
        }
    }

    // gh#133 (v2.10.1): plugins report their own transport so `entropic
    // inspect` distinguishes them from builtins and external processes.
    for (const auto& [name, plugin] : plugin_servers_) {
        if (result.count(name) == 0) {
            ServerInfo info;
            info.name = name;
            info.transport = "plugin";
            info.status = "connected";
            info.source = "plugin";
            info.command = plugin->path().string();
            result[name] = info;
        }
    }
    return result;
}

/**
 * @brief Process pending health events.
 *
 * Drained on the engine thread, which is what keeps the monitor thread
 * from mutating engine state across threads.
 *
 * @req REQ-MCP-025
 * @version 1.8.7
 */
void ServerManager::process_health_events() {
    if (health_monitor_) {
        health_monitor_->process_events();
    }
}

/**
 * @brief Replace every `${ENTROPIC_WORKSPACE_ROOT}` with `root` (v2.14.1).
 * @param s Text from a declared server entry.
 * @param root This server set's root.
 * @return The expanded text.
 * @utility
 * @version 2.14.1
 */
static std::string expand_workspace_root(std::string s, const std::string& root) {
    static const std::string key = "${ENTROPIC_WORKSPACE_ROOT}";
    for (auto p = s.find(key); p != std::string::npos;
         p = s.find(key, p + root.size())) {
        s.replace(p, key.size(), root);
    }
    return s;
}

/**
 * @brief Create an ExternalMCPClient from a declared config entry.
 *
 * Issue #9 (v2.1.4): adapts the YAML-style ExternalServerEntry into the
 * canonical ExternalServerConfig and delegates to make_transport so the
 * transport-construction sites share one implementation.
 *
 * v2.14.1: `${ENTROPIC_WORKSPACE_ROOT}` in the entry's args and env values
 * expands to THIS server set's root. Every workspace now launches the
 * declared servers itself, and a server that takes its repository from an
 * argument or an environment variable (clew: CLAUDE_PROJECT_DIR) needs a
 * way to be told which one; the child's cwd is already that root.
 *
 * @param name Server name.
 * @param entry Config entry.
 * @return Client instance.
 * @utility
 * @version 2.14.1
 */
std::unique_ptr<ExternalMCPClient>
ServerManager::create_external_client(
    const std::string& name,
    const ExternalServerEntry& entry) {
    const auto root = project_dir_.string();
    ExternalServerConfig spec;
    spec.name = name;
    spec.command = entry.command;
    for (const auto& a : entry.args) { spec.args.push_back(expand_workspace_root(a, root)); }
    for (const auto& [k, v] : entry.env) { spec.env[k] = expand_workspace_root(v, root); }
    spec.url = entry.url;
    spec.transport = entry.url.empty() ? "stdio" : "sse";
    return create_external_client(spec);
}

/**
 * @brief Create ExternalMCPClient from discovery config.
 *
 * Issue #9 (v2.1.4): now a thin wrapper over make_transport.
 *
 * @param config Discovery config.
 * @return Client instance.
 * @utility
 * @version 2.14.0
 */
std::unique_ptr<ExternalMCPClient>
ServerManager::create_external_client(
    const ExternalServerConfig& config) {
    auto client = std::make_unique<ExternalMCPClient>(
        config.name, make_transport(config));
    // gh#175: mcp.server_timeout_seconds bounds bring-up. Every client is
    // built here — declared, discovered and runtime — so none can miss it.
    client->set_init_timeout_ms(
        static_cast<uint32_t>(mcp_config_.server_timeout_seconds) * 1000u);
    return client;
}

/**
 * @brief Build error response for disconnected server.
 *
 * Same envelope shape as a successful call, with corrective guidance in
 * the result text rather than a bare failure.
 *
 * @param tool_name Full tool name.
 * @param server_name Server name.
 * @return ServerResponse JSON naming the disconnected server and the
 *         unavailable tool, with empty directives and is_error set.
 * @req REQ-MCP-002
 * @req REQ-MCP-025
 * @version 1.8.7
 */
std::string ServerManager::disconnected_error(
    const std::string& tool_name,
    const std::string& server_name) {

    nlohmann::json resp;
    resp["result"] = "Server '" + server_name +
                     "' is disconnected. Tool '" + tool_name +
                     "' is unavailable. Use a different approach "
                     "or try again later.";
    resp["directives"] = nlohmann::json::array();
    resp["is_error"] = true;
    return resp.dump();
}

/**
 * @brief Snapshot the external clients under a shared lock (gh#171).
 * @return (name, client) pairs, used by the caller with no lock held.
 * @utility
 * @version 2.14.0
 */
std::vector<std::pair<std::string, std::shared_ptr<ExternalMCPClient>>>
ServerManager::external_snapshot() const {
    std::shared_lock<std::shared_mutex> lock(*external_mutex_);
    return {external_clients_.begin(), external_clients_.end()};
}

/**
 * @brief Look up one external client under a shared lock (gh#171).
 * @param name Server name.
 * @return The client, or null when not registered.
 * @utility
 * @version 2.14.0
 */
std::shared_ptr<ExternalMCPClient>
ServerManager::find_external(const std::string& name) const {
    std::shared_lock<std::shared_mutex> lock(*external_mutex_);
    auto it = external_clients_.find(name);
    return it == external_clients_.end() ? nullptr : it->second;
}

} // namespace entropic
