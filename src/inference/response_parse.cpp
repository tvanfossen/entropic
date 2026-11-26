// SPDX-License-Identifier: Apache-2.0
/**
 * @file response_parse.cpp
 * @brief Template-first / adapter-second parse rule (gh#108).
 * @version 2.10.3
 */

#include "response_parse.h"

#include "llama_cpp_backend.h"

#include <entropic/types/logging.h>

#include <nlohmann/json.hpp>

#include <utility>

static auto logger = entropic::log::get("inference.parse");

namespace entropic {

/**
 * @brief Required parameter names declared by a tool's inputSchema.
 * @param tools_json Staged MCP tool defs.
 * @param name Tool name to look up.
 * @param[out] found Set false when the tool is not in the staged set.
 * @return Required parameter names (empty when none/unknown).
 * @utility
 * @version 2.10.3
 */
static std::vector<std::string> required_params(const std::string& tools_json,
                                                const std::string& name,
                                                bool& found) {
    found = false;
    std::vector<std::string> out;
    auto tools = nlohmann::json::parse(tools_json, nullptr, false);
    if (!tools.is_array()) { return out; }
    for (const auto& t : tools) {
        if (!t.is_object() || t.value("name", std::string{}) != name) {
            continue;
        }
        found = true;
        auto req = t.value("inputSchema", nlohmann::json::object())
                    .value("required", nlohmann::json::array());
        for (const auto& r : req) {
            if (r.is_string()) { out.push_back(r.get<std::string>()); }
        }
        break;
    }
    return out;
}

/**
 * @brief Verify every required key is present, naming the first absent one.
 *
 * Split out of one_call_satisfies_schema to stay under the 3-return gate.
 * v2.14.7 (gh#222): the log no longer blames the parser. The argument may
 * be absent from the model's output too; prefer_complete_calls decides.
 *
 * @param args Parsed argument object.
 * @param required Declared required parameter names.
 * @param call_name Tool name, for the diagnostic.
 * @return false on the first missing key.
 * @utility
 * @version 2.14.7
 */
static bool has_all_required(const nlohmann::json& args,
                             const std::vector<std::string>& required,
                             const std::string& call_name) {
    for (const auto& key : required) {
        if (!args.contains(key)) {
            logger->info(
                "Parsed call '{}' lacks required parameter '{}'; checking "
                "whether the adapter parser recovers it (common_chat's PEG "
                "parser can drop later <parameter=> blocks).",
                call_name, key);
            return false;
        }
    }
    return true;
}

/**
 * @brief Check one call's declared required parameters are all present.
 * @param call Parsed tool call.
 * @param tools_json Staged MCP tool defs.
 * @return false only when a declared required parameter is provably absent.
 * @req REQ-INFER-010
 * @version 2.10.3
 */
static bool one_call_satisfies_schema(const ToolCall& call,
                                      const std::string& tools_json) {
    bool known = false;
    auto required = required_params(tools_json, call.name, known);
    // An unknown tool is not evidence of a truncated parse.
    if (!known || required.empty()) { return true; }

    auto args = nlohmann::json::parse(call.arguments_json, nullptr, false);
    return args.is_object() && has_all_required(args, required, call.name);
}

/**
 * @brief Check that every call's declared required parameters are present.
 * @param calls Parsed tool calls.
 * @param tools_json Staged MCP tool defs.
 * @return true when nothing is provably missing — including the vacuous
 *         cases of no calls or no staged schema, and calls naming a tool
 *         outside the staged set, which are left alone.
 * @req REQ-INFER-010
 * @version 2.10.3
 */
bool calls_satisfy_schema(const std::vector<ToolCall>& calls,
                          const std::string& tools_json) {
    if (calls.empty() || tools_json.empty()) { return true; }

    for (const auto& call : calls) {
        if (!one_call_satisfies_schema(call, tools_json)) { return false; }
    }
    return true;
}

/**
 * @brief Run the template parser when its format is reliable.
 *
 * v2.14.7 (gh#222): no longer judges the result. Whether a
 * schema-incomplete parse is kept is prefer_complete_calls's decision.
 *
 * @param llama Backend.
 * @param raw Raw output.
 * @param[out] out Result, with used_template set.
 * @return true when the parse ran (the format is reliable).
 * @req REQ-INFER-010
 * @version 2.14.7 [reviewed 2]
 */
static bool try_template_parse(LlamaCppBackend* llama, const std::string& raw,
                               ParsedModelResponse& out) {
    if (llama == nullptr || !llama->common_chat_parse_reliable()) {
        return false;
    }
    auto parsed = llama->parse_response(raw);
    // gh#88. v2.14.7: recover from the parsed CONTENT, not the raw text. The
    // raw text still holds the thought channel, where a model often drafts
    // the same call it then writes, so recovering from it found every call
    // twice.
    apply_action_envelope_recovery(parsed.tool_calls, parsed.content);
    out.content = std::move(parsed.content);
    out.tool_calls = std::move(parsed.tool_calls);
    out.used_template = true;
    return true;
}

/**
 * @brief The adapter's parse, or the raw text when there is no adapter.
 * @param adapter Adapter, or nullptr.
 * @param raw Raw output.
 * @return Parse result (used_template false).
 * @utility
 * @version 2.14.7
 */
static ParsedModelResponse adapter_parse(ChatAdapter* adapter,
                                         const std::string& raw) {
    ParsedModelResponse out;
    if (adapter != nullptr) {
        auto parsed = adapter->parse_tool_calls(raw);
        out.content = std::move(parsed.cleaned_content);
        out.tool_calls = std::move(parsed.tool_calls);
    } else {
        out.content = raw;
    }
    return out;
}

/**
 * @brief Choose between a schema-incomplete template parse and the adapter's.
 * @param templ Template parse, or nullptr.
 * @param adapter_out Adapter parse.
 * @param tools_json Staged MCP tool defs.
 * @return The chosen result.
 * @req REQ-INFER-010
 * @version 2.14.7
 */
ParsedModelResponse prefer_complete_calls(const ParsedModelResponse* templ,
                                          ParsedModelResponse adapter_out,
                                          const std::string& tools_json) {
    const bool adapter_complete = !adapter_out.tool_calls.empty()
        && calls_satisfy_schema(adapter_out.tool_calls, tools_json);
    const bool keep_template = templ != nullptr
        && !templ->tool_calls.empty() && !adapter_complete;
    if (keep_template) {
        logger->warn("The model's call to '{}' omits a required parameter "
                     "(absent from its output, not lost by the parser); "
                     "passing it on so the tool returns the error to the "
                     "model.", templ->tool_calls.front().name);
    }
    return keep_template ? *templ : std::move(adapter_out);
}

/**
 * @brief Parse a raw emission: template first, adapter second.
 *
 * The single shared rule, used by both the orchestrator's buffered result
 * and the agent-loop tool parse — duplicating the branch is how gh#108
 * reached one path and not the other. Tool-call extraction is either/or
 * (two call lists cannot be merged); content cleanup composes, so the
 * adapter's reasoning strip ALWAYS runs over whichever branch produced the
 * content, and is idempotent so no path can be missed.
 *
 * v2.14.7 (gh#222): a call the model wrote without a required argument is
 * kept, so the executor can tell the model what is missing.
 *
 * @param llama Backend, or nullptr when not llama.cpp-backed.
 * @param adapter Resolved chat adapter, or nullptr.
 * @param raw Raw model output.
 * @return Cleaned content plus tool calls, with used_template set when the
 *         template branch won; with no backend, no captured arena, or a
 *         schema-incomplete template parse, the adapter's calls instead —
 *         and the raw text as content when there is no adapter either.
 * @req REQ-INFER-010
 * @version 2.14.7
 */
ParsedModelResponse parse_model_response(LlamaCppBackend* llama,
                                         ChatAdapter* adapter,
                                         const std::string& raw) {
    ParsedModelResponse templ;
    const bool ran = try_template_parse(llama, raw, templ);
    const std::string tools = ran ? llama->active_tools_json() : "";
    ParsedModelResponse out =
        (ran && calls_satisfy_schema(templ.tool_calls, tools))
            ? std::move(templ)
            : prefer_complete_calls(ran ? &templ : nullptr,
                                    adapter_parse(adapter, raw), tools);

    // Content cleanup ALWAYS runs the adapter's strip, on either branch.
    // Idempotent: a no-op when the template already removed reasoning. This is
    // what closes the gemma4 hole — before v2.10.3 the template branch was the
    // only one that stripped channels, and it is unreachable without a tooled
    // render.
    if (adapter != nullptr) {
        out.content = adapter->strip_think_blocks(out.content);
    }
    return out;
}

} // namespace entropic
