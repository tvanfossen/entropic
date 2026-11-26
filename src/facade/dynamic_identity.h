// SPDX-License-Identifier: Apache-2.0
/**
 * @file dynamic_identity.h
 * @brief JSON → IdentityConfig for entropic_create/update_identity (gh#225).
 *
 * A dynamic identity runs on routing.fallback_tier's model and sampling: an
 * unknown tier name resolves there in ModelOrchestrator::get_model. So only
 * the fields the engine applies per identity are accepted (routing, tools,
 * completion). The sampling and model fields are refused by name instead of
 * being parsed and silently ignored, which is what create used to do with
 * every field except name, system_prompt and focus.
 *
 * @version 2.14.7
 */

#pragma once

#include "completion_gate.h"

#include <entropic/config/identity.h>
#include <entropic/core/engine_types.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace entropic::facade {

/**
 * @brief Fields a dynamic identity cannot honour (gh#225).
 * @return Field names, in the order the header documents them.
 * @utility
 * @version 2.14.7
 */
inline const std::vector<std::string>& dynamic_identity_refused_fields() {
    static const std::vector<std::string> kRefused = {
        "grammar_id", "adapter_path", "max_output_tokens", "temperature",
        "repeat_penalty", "enable_thinking", "phases"};
    return kRefused;
}

/**
 * @brief Fields a dynamic identity accepts (gh#225).
 * @return Field names.
 * @utility
 * @version 2.14.7
 */
inline const std::set<std::string>& dynamic_identity_accepted_fields() {
    static const std::set<std::string> kAccepted = {
        "name", "system_prompt", "focus", "examples", "auto_chain",
        "allowed_tools", "bash_commands", "mcp_keys", "interstitial",
        "routable", "explicit_completion"};
    return kAccepted;
}

/**
 * @brief Append @p item to a comma-separated @p list.
 * @param list List (mutated).
 * @param item Item to append.
 * @utility
 * @version 2.14.7
 */
inline void append_csv_item(std::string& list, const std::string& item) {
    list += list.empty() ? item : ", " + item;
}

/**
 * @brief Join two refusal clauses with "; ".
 * @param a First clause, possibly empty.
 * @param label Prefix for the second clause.
 * @param b Second clause's items, possibly empty.
 * @return The joined sentence.
 * @utility
 * @version 2.14.7
 */
inline std::string join_refusal(const std::string& a, const char* label,
                                const std::string& b) {
    std::string tail = b.empty() ? std::string{} : label + b;
    return (a.empty() || tail.empty()) ? a + tail : a + "; " + tail;
}

/**
 * @brief Name every key of @p j that a dynamic identity does not accept.
 * @param j Identity JSON object.
 * @return Empty when every key is accepted; otherwise a sentence naming the
 *         refused and the unknown keys, for last_error.
 * @utility
 * @version 2.14.7
 */
inline std::string dynamic_identity_key_error(const nlohmann::json& j) {
    std::string refused;
    std::string unknown;
    const auto& bad = dynamic_identity_refused_fields();
    const auto& good = dynamic_identity_accepted_fields();
    for (const auto& [key, value] : j.items()) {
        if (std::find(bad.begin(), bad.end(), key) != bad.end()) {
            append_csv_item(refused, key);
        } else if (good.count(key) == 0) {
            append_csv_item(unknown, key);
        }
    }
    const std::string head = refused.empty() ? std::string{}
        : "not supported on a dynamic identity, which runs on "
          "routing.fallback_tier's model and sampling: " + refused;
    return join_refusal(head, "unknown field(s): ", unknown);
}

/**
 * @brief Parse mcp_keys: [{"tool_pattern": "...", "level": "READ"|"WRITE"}].
 * @param j The mcp_keys JSON array.
 * @param[out] out Parsed keys.
 * @return Empty on success; otherwise the reason.
 * @utility
 * @version 2.14.7
 */
inline std::string parse_dynamic_mcp_keys(const nlohmann::json& j,
                                          std::vector<MCPKey>& out) {
    std::string err;
    for (const auto& k : j) {
        MCPKey key{};
        key.tool_pattern = k.at("tool_pattern").get<std::string>();
        if (!parse_mcp_access_level(k.at("level").get<std::string>(),
                                    key.level)) {
            err = "mcp_keys: level must be NONE, READ or WRITE";
            break;
        }
        out.push_back(std::move(key));
    }
    return err;
}

/**
 * @brief Copy the accepted fields of @p j into @p cfg (no validation).
 * @param j Identity JSON object.
 * @param[out] cfg Config to fill.
 * @utility
 * @version 2.14.7
 */
inline void read_dynamic_identity_fields(const nlohmann::json& j,
                                         IdentityConfig& cfg) {
    using strings = std::vector<std::string>;
    cfg.system_prompt = j.value("system_prompt", "");
    cfg.focus = j.value("focus", strings{});
    cfg.examples = j.value("examples", strings{});
    cfg.auto_chain = j.value("auto_chain", "");
    cfg.allowed_tools = j.value("allowed_tools", strings{});
    cfg.bash_commands = j.value("bash_commands", strings{});
    cfg.interstitial = j.value("interstitial", cfg.interstitial);
    cfg.routable = j.value("routable", cfg.routable);
    cfg.explicit_completion =
        j.value("explicit_completion", cfg.explicit_completion);
    cfg.origin = IdentityOrigin::DYNAMIC;
}

/**
 * @brief Refuse an empty allowed_tools or bash_commands list (gh#211, gh#257).
 *
 * An empty list means "none" for a static identity, but IdentityConfig
 * cannot tell that from "not declared". It is refused rather than left to
 * silently mean every tool or every command.
 *
 * @param j Identity JSON object.
 * @param cfg The fields read from it.
 * @return "" when acceptable; otherwise the reason.
 * @req REQ-IDEN-002
 * @version 2.14.8
 */
inline std::string dynamic_empty_list_error(const nlohmann::json& j,
                                            const IdentityConfig& cfg) {
    std::string err;
    if (j.contains("allowed_tools") && cfg.allowed_tools.empty()) {
        err = "allowed_tools: an empty list is not supported on a dynamic "
              "identity; omit the field to allow every tool";
    } else if (j.contains("bash_commands") && cfg.bash_commands.empty()) {
        err = "bash_commands: an empty list is not supported on a dynamic "
              "identity; omit the field to allow every command";
    }
    return err;
}

/**
 * @brief Refuse a dynamic identity that owes a completion it cannot call
 *        (gh#213).
 * @param cfg Parsed identity (an empty allowed_tools = not declared).
 * @return "" when it can conclude; otherwise the refusal, naming it.
 * @req REQ-LOOP-004
 * @version 2.14.8
 */
inline std::string dynamic_completion_error(const IdentityConfig& cfg) {
    std::optional<std::vector<std::string>> allowed;
    if (!cfg.allowed_tools.empty()) { allowed = cfg.allowed_tools; }
    return unfinishable_completion_error(cfg.name, cfg.explicit_completion,
                                         allowed);
}

/**
 * @brief Build an IdentityConfig from create/update JSON (gh#225).
 *
 * Type errors throw nlohmann::json::exception; the caller maps that to
 * ENTROPIC_ERROR_INVALID_CONFIG with the message in last_error.
 *
 * @param j Identity JSON object.
 * @param name Identity name (update passes the path name; create reads it).
 * @param[out] cfg Filled config, origin DYNAMIC.
 * @return Empty on success; otherwise the reason, for last_error.
 * @req REQ-IDEN-002
 * @version 2.14.8 [reviewed 2]
 */
inline std::string identity_config_from_json(const nlohmann::json& j,
                                             const std::string& name,
                                             IdentityConfig& cfg) {
    std::string err = j.is_object() ? dynamic_identity_key_error(j)
                                    : std::string("config must be an object");
    cfg.name = name;
    if (err.empty()) { read_dynamic_identity_fields(j, cfg); }
    if (err.empty()) { err = dynamic_empty_list_error(j, cfg); }
    if (err.empty()) { err = dynamic_completion_error(cfg); }  // gh#213
    if (err.empty() && j.contains("mcp_keys")) {
        err = parse_dynamic_mcp_keys(j.at("mcp_keys"), cfg.mcp_keys);
    }
    return err;
}

/**
 * @brief The engine-side context for a dynamic identity (gh#225).
 * @param cfg Identity config.
 * @param shared_prefix Constitution + app context, as static tiers get it.
 * @return Context info for AgentEngine::set_tier_info.
 * @req REQ-IDEN-002
 * @version 2.14.8
 */
inline ChildContextInfo child_info_for_identity(
    const IdentityConfig& cfg, const std::string& shared_prefix) {
    ChildContextInfo info;
    info.valid = true;
    info.system_prompt = shared_prefix + cfg.system_prompt;
    info.explicit_completion = cfg.explicit_completion;
    info.allowed_tools = cfg.allowed_tools;
    info.max_iterations_override = cfg.max_iterations_override;
    info.max_tool_calls_per_turn_override =
        cfg.max_tool_calls_per_turn_override;
    // gh#257: an empty list is refused at create, so empty means undeclared.
    if (!cfg.bash_commands.empty()) { info.bash_commands = cfg.bash_commands; }
    return info;
}

}  // namespace entropic::facade
