// SPDX-License-Identifier: Apache-2.0
/**
 * @file engine_loop_rig.h
 * @brief AgentEngine + real ToolExecutor + EntropicServer + HookRegistry,
 *        wired the way the facade wires them (v2.14.7).
 *
 * Engine tests that fire a hand-built HookInterface, or stub the tool
 * executor, skip the layers where v2.14.7's defects lived: the registry
 * dropping a rejection's text (gh#252), the envelope dropping directive
 * parameters, and build_directive dropping seven directive types (gh#253).
 * This rig runs the combined path with a scripted model.
 *
 * @version 2.14.7
 */

#pragma once

#include <entropic/core/engine.h>
#include <entropic/core/hook_registry.h>
#include <entropic/mcp/server_manager.h>
#include <entropic/mcp/servers/entropic_server.h>
#include <entropic/mcp/tool_executor.h>

#include "core/mock_inference.h"

#include <memory>
#include <string>
#include <vector>

namespace entropic::test {

/**
 * @brief HookInterface over a HookRegistry, as the facade builds it.
 * @param reg Registry.
 * @return Interface.
 * @utility
 * @version 2.14.7
 */
inline HookInterface registry_hooks(HookRegistry& reg) {
    HookInterface hi;
    hi.registry = &reg;
    hi.fire_pre = [](void* r, entropic_hook_point_t pt, const char* json,
                     char** out) -> int {
        return static_cast<HookRegistry*>(r)->fire_pre(pt, json, out);
    };
    hi.fire_post = [](void* r, entropic_hook_point_t pt, const char* json,
                      char** out) {
        static_cast<HookRegistry*>(r)->fire_post(pt, json, out);
    };
    hi.fire_info = [](void* r, entropic_hook_point_t pt, const char* json) {
        static_cast<HookRegistry*>(r)->fire_info(pt, json);
    };
    return hi;
}

/**
 * @brief A scripted model driving the real tool path.
 *
 * Set `mock` fields and register hooks on `reg`, add servers to `mgr`
 * if needed, then call wire() once before running `engine()`.
 *
 * @version 2.14.7
 */
struct EngineLoopRig {
    MockInference mock;                ///< Scripted model
    LoopConfig lc;                     ///< Loop config (auto-approve on)
    CompactionConfig cc;               ///< Compaction config
    HookRegistry reg;                  ///< Hooks, as the facade owns them
    PermissionsConfig perms;           ///< Permissive defaults
    ServerManager mgr{perms, "/tmp/test"};  ///< Holds EntropicServer
    EngineCallbacks callbacks{};       ///< Applied to the engine by wire()
    InferenceInterface iface{};        ///< Built by wire()
    std::unique_ptr<AgentEngine> eng;  ///< Built by wire()
    std::unique_ptr<ToolExecutor> exec;  ///< Built by wire()

    /**
     * @brief Register the built-in entropic server.
     * @utility
     * @version 2.14.7
     */
    EngineLoopRig() {
        lc.auto_approve_tools = true;
        lc.max_iterations = 6;
        mgr.register_server(std::make_unique<EntropicServer>(
            std::vector<std::string>{"lead"}, TEST_DATA_DIR));
    }

    /**
     * @brief Build the engine and executor and wire them together.
     * @utility
     * @version 2.14.8
     */
    void wire() {
        mgr.initialize();
        iface = make_mock_interface(mock);
        eng = std::make_unique<AgentEngine>(iface, lc, cc);
        eng->set_callbacks(callbacks);
        auto hooks = registry_hooks(reg);
        eng->set_hooks(hooks);
        exec = std::make_unique<ToolExecutor>(
            mgr, eng->loop_config(), eng->callbacks(),
            eng->build_directive_hooks());
        exec->set_hooks(hooks);
        // gh#257: as the facade wires it.
        exec->set_bash_commands_resolver(
            [this](const std::string& tier, const std::string& phase) {
                return eng->resolve_bash_commands(tier, phase);
            });
        ToolExecutionInterface tei;
        tei.process_tool_calls = [](LoopContext& ctx,
                                    const std::vector<ToolCall>& calls,
                                    void* ud) -> std::vector<Message> {
            return static_cast<ToolExecutor*>(ud)->process_tool_calls(ctx,
                                                                      calls);
        };
        tei.user_data = exec.get();
        eng->set_tool_executor(tei);
    }

    /**
     * @brief The engine (after wire()).
     * @return Engine.
     * @utility
     * @version 2.14.7
     */
    AgentEngine& engine() { return *eng; }

    /**
     * @brief Run one user turn.
     * @param text User message.
     * @return Result messages.
     * @utility
     * @version 2.14.7
     */
    std::vector<Message> run(const std::string& text) {
        Message user;
        user.role = "user";
        user.content = text;
        return eng->run({user});
    }
};

}  // namespace entropic::test
