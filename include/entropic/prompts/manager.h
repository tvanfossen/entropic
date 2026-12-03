// SPDX-License-Identifier: Apache-2.0
/**
 * @file manager.h
 * @brief Prompt manager — frontmatter parsing, identity loading, assembly.
 *
 * Ports Python's PromptManager and parse_prompt_file(). Handles
 * constitution, app_context, and per-tier identity prompt files.
 *
 * @version 1.8.1
 */

#pragma once

#include <entropic/entropic_export.h>
#include <entropic/types/config.h>

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace entropic::prompts {

/// @brief Alias for PhaseConfig from types/ (canonical location).
/// @version 1.9.6
using PhaseConfig = entropic::PhaseConfig;

/**
 * @brief Prompt file type (frontmatter "type" field).
 * @version 1.8.1
 */
enum class PromptType {
    CONSTITUTION,  ///< Constitution prompt
    APP_CONTEXT,   ///< Application context prompt
    IDENTITY,      ///< Tier identity prompt
};

/**
 * @brief A single benchmark prompt with quality checks.
 * @version 1.8.1
 */
struct BenchmarkPrompt {
    std::string prompt;                      ///< Prompt text
    std::vector<std::string> checks_yaml;    ///< Check defs as YAML strings
};

/**
 * @brief Benchmark definition for an identity.
 * @version 1.8.1
 */
struct BenchmarkSpec {
    std::vector<BenchmarkPrompt> prompts; ///< Benchmark prompts
};

/**
 * @brief Identity frontmatter — full tier identity metadata.
 *
 * Maps to Python's IdentityFrontmatter. Inference behavior params
 * live here (not in ModelConfig). Config contains hardware/load-time
 * params only.
 *
 * @version 1.8.1
 */
struct IdentityFrontmatter {
    PromptType type = PromptType::IDENTITY;    ///< Always IDENTITY
    int version = 1;                           ///< Schema version

    std::string name;                          ///< Tier name (e.g., "lead")
    std::vector<std::string> focus;            ///< Focus areas (min 1)
    std::vector<std::string> examples;         ///< Few-shot examples
    std::optional<std::string> grammar;        ///< Grammar file reference
    std::optional<std::string> auto_chain;     ///< Auto-chain target tier
    std::optional<std::vector<std::string>> allowed_tools; ///< Tool filter
    std::optional<std::vector<std::string>> bash_commands;  ///< Allowed bash commands
    std::optional<int> max_output_tokens;      ///< Per-tier max output tokens (gh#82); nullopt = use param default
    std::optional<float> temperature;          ///< Per-tier sampling temperature (gh#82); nullopt = use param default
    std::optional<float> top_p;                ///< Per-tier top_p (gh#85); nullopt = use param default
    std::optional<int> top_k;                  ///< Per-tier top_k (gh#85); nullopt = use param default
    std::optional<float> min_p;                ///< Per-tier min_p (gh#85); nullopt = use param default
    std::optional<float> presence_penalty;     ///< Per-tier presence_penalty (gh#85); nullopt = use param default
    std::optional<float> frequency_penalty;    ///< Per-tier frequency_penalty (gh#85); nullopt = use param default
    std::optional<float> repeat_penalty;       ///< Per-tier repeat_penalty (gh#86); nullopt = use param default
    std::optional<bool> enable_thinking;       ///< Per-tier thinking mode (gh#86); nullopt = use param default
    bool interstitial = false;                 ///< Interstitial role
    bool routable = true;                      ///< Visible to router
    std::optional<bool> explicit_completion;   ///< Requires explicit completion; nullopt = derive from auto_chain (gh#117)
    /// @brief Force a tool-call grammar for this tier (gh#259, v2.15.0).
    /// nullopt = the tier config decides. When set it wins over the tier
    /// config's require_tool_call, like the other identity fields (gh#86).
    std::optional<bool> require_tool_call;
    std::vector<std::string> validation_rules; ///< Per-identity constitutional rules (v2.0.6)
    bool relay_single_delegate = false;        ///< Skip re-synthesis when single delegate returns (v2.0.11)
    int max_iterations = -1;                   ///< Per-identity loop iteration cap; -1 = use global (E6)
    int max_tool_calls_per_turn = -1;          ///< Per-identity tool call cap; -1 = use global (E6)
    int max_consecutive_empty_turns = -1;      ///< Per-identity empty-turn allowance; -1 = use global default (gh#123)
    std::optional<std::unordered_map<std::string, PhaseConfig>> phases; ///< Named phases
    std::optional<BenchmarkSpec> benchmark;    ///< Benchmark definition
};

/**
 * @brief Parsed prompt file result: type + version + body.
 * @version 1.8.1
 */
struct ParsedPrompt {
    PromptType type;       ///< Prompt type
    int version = 1;       ///< Schema version
    std::string body;      ///< Markdown body after frontmatter
};

/**
 * @brief Parsed identity file: frontmatter + body.
 * @version 1.8.1
 */
struct ParsedIdentity {
    IdentityFrontmatter frontmatter; ///< Full identity metadata
    std::string body;                ///< Markdown system prompt body
};

/**
 * @brief Convert PromptType to string.
 * @param type Prompt type.
 * @return String representation.
 * @version 1.8.1
 */
ENTROPIC_EXPORT const char* prompt_type_to_string(PromptType type);

/**
 * @brief Parse a prompt file: validate frontmatter, return body.
 *
 * File format: YAML frontmatter between --- delimiters, followed by
 * markdown body.
 *
 * @param path Path to .md prompt file.
 * @param expected_type Expected frontmatter type.
 * @param[out] result Output: type, version, body.
 * @return Empty string on success, error on failure.
 * @version 1.8.1
 */
ENTROPIC_EXPORT std::string parse_prompt_file(
    const std::filesystem::path& path,
    PromptType expected_type,
    ParsedPrompt& result);

/**
 * @brief Load an identity file: parse frontmatter + body.
 *
 * Convenience wrapper that additionally parses all
 * IdentityFrontmatter fields.
 *
 * @param path Path to identity .md file.
 * @param[out] identity Output parsed identity.
 * @return Empty string on success, error on failure.
 * @version 1.8.1
 */
ENTROPIC_EXPORT std::string load_identity(
    const std::filesystem::path& path,
    ParsedIdentity& identity);

/**
 * @brief Which app_context spelling a config is using (gh#163).
 *
 * Four spellings, and until v2.13.0 three of them produced the SAME log
 * line — `App context disabled (not configured)` — so a consumer whose
 * path was rejected was told it had never been configured. The state is
 * named here so the message can differ per state and a test can pin
 * that it does.
 *
 * @version 2.13.0
 */
enum class AppContextState {
    NOT_CONFIGURED,  ///< No `app_context` key at all.
    DISABLED,        ///< `app_context: false` — an explicit opt-out.
    INLINE,          ///< `app_context: {content: ...}` (gh#141).
    FROM_PATH,       ///< `app_context: <path>`.
};

/**
 * @brief Classify the app_context configuration.
 *
 * An explicit opt-out wins over everything, then inline content, then a
 * path — the same precedence load_app_context() applies.
 *
 * @param app_context_path Configured path (nullopt = none).
 * @param app_context_content Inline text (nullopt = none).
 * @param disabled true when `app_context: false`.
 * @return The state this configuration is in.
 * @version 2.13.0
 */
ENTROPIC_EXPORT AppContextState classify_app_context(
    const std::optional<std::filesystem::path>& app_context_path,
    const std::optional<std::string>& app_context_content,
    bool disabled);

/**
 * @brief The log message describing one app_context state.
 *
 * For every state but INLINE this is why app_context contributed no
 * body; for FROM_PATH it is the prefix used when the named path was
 * rejected, since a path that loads needs no explanation.
 *
 * @param state State to describe.
 * @return A static, null-terminated message. Distinct per state.
 * @version 2.13.0
 */
ENTROPIC_EXPORT const char* app_context_state_message(AppContextState state);

/**
 * @brief Load constitution prompt with tri-state resolution.
 *
 * @param constitution_path Custom path (nullopt = bundled).
 * @param disabled true if constitution explicitly disabled.
 * @param data_dir Bundled data directory for fallback.
 * @param[out] body Output constitution text (empty if disabled).
 * @return Empty string on success, error on failure.
 * @version 1.8.1
 */
ENTROPIC_EXPORT std::string load_constitution(
    const std::optional<std::filesystem::path>& constitution_path,
    bool disabled,
    const std::filesystem::path& data_dir,
    std::string& body);

/**
 * @brief Load app_context prompt with tri-state resolution.
 *
 * Resolution order: if disabled or app_context_path is nullopt, body
 * is left empty (no bundled fallback — app_context is opt-in). If a
 * path is provided and is a bare filename, it is resolved relative
 * to data_dir/prompts/. Absolute paths and paths with directory
 * components are used as-is.
 *
 * @param app_context_path Custom path (nullopt = disabled by default).
 * @param disabled true if app_context explicitly disabled.
 * @param data_dir Bundled data directory used to resolve bare filenames.
 * @param[out] body Output app_context text (empty if disabled or nullopt).
 * @return Empty string on success, error on failure.
 * @version 1.8.1
 */
ENTROPIC_EXPORT std::string load_app_context(
    const std::optional<std::filesystem::path>& app_context_path,
    const std::optional<std::string>& app_context_content,
    bool disabled,
    const std::filesystem::path& data_dir,
    std::string& body);

/**
 * @brief Load constitution + app_context, logging any failure.
 *
 * gh#156: every one of the three callers that needed both bodies called
 * the two loaders and DISCARDED their error strings, so a prompt file
 * the engine could not parse showed up only as a `false` in the
 * assembly line. This is the shared entry point those callers use.
 *
 * gh#163 moved the logging INTO each loader, which is the only layer
 * that knows which state the config was in; a failure is therefore
 * reported whoever calls, and the corresponding body is left empty. The
 * fatal decision belongs to validate_configured_prompts(), which runs
 * at configure time before anything expensive happens.
 *
 * @param config Parsed engine config.
 * @param data_dir Bundled data directory.
 * @param[out] constitution Receives the constitution body (empty on failure).
 * @param[out] app_context Receives the app_context body (empty on failure).
 * @version 2.13.0
 */
ENTROPIC_EXPORT void load_shared_prompt_sources(
    const entropic::ParsedConfig& config,
    const std::filesystem::path& data_dir,
    std::string& constitution,
    std::string& app_context);

/**
 * @brief Whether a tier owes an explicit completion call (gh#212 follow-up).
 *
 * v2.14.5. The identity's `explicit_completion` wins when set. Otherwise a
 * tier owes one unless it auto-chains (gh#117) — or, new in 2.14.5, unless
 * it binds a GRAMMAR (tier config `grammar` or identity `grammar:`). A
 * grammar-constrained tier emits only what its grammar admits and cannot
 * make the tool call that completes a turn, so the old default nudged every
 * such call three times and failed it; that cost was invisible until
 * v2.14.5 began reporting failed turns.
 *
 * @param tier Tier configuration.
 * @param fm The tier's identity frontmatter.
 * @return true when the tier must end each turn with a tool call.
 * @version 2.14.5
 */
ENTROPIC_EXPORT bool derive_explicit_completion(
    const entropic::TierConfig& tier, const IdentityFrontmatter& fm);

/**
 * @brief Check that every CONFIGURED prompt source can actually be loaded.
 *
 * gh#156: a consumer who names a path wanted that document. Silently
 * running with a 17 KB smaller system prompt is not an acceptable
 * outcome, so an unreadable / unparseable constitution or app_context
 * path is a config error. Only explicitly configured sources are
 * checked — the bundled constitution fallback, `app_context: false`,
 * inline `app_context: {content: ...}` and an absent key all pass.
 *
 * @param config Parsed engine config.
 * @param data_dir Bundled data directory.
 * @return Empty string when every configured source loads, else an
 *         actionable message naming the path and the supported form.
 * @version 2.13.0
 */
ENTROPIC_EXPORT std::string validate_configured_prompts(
    const entropic::ParsedConfig& config,
    const std::filesystem::path& data_dir);

/**
 * @brief Resolve the system prompt body for a named tier.
 *
 * Looks up the tier in config, resolves the identity file path
 * (explicit, bundled convention, or disabled), loads it, and
 * returns the markdown body. Encapsulates the path convention
 * "identity_{tier_name}.md" in one place.
 *
 * @param tier_config Tier configuration.
 * @param tier_name Tier name (for default path convention).
 * @param data_dir Bundled data directory.
 * @return Identity body string (empty if disabled or not found).
 * @version 2.0.1
 */
ENTROPIC_EXPORT std::string resolve_tier_identity(
    const entropic::TierConfig& tier_config,
    const std::string& tier_name,
    const std::filesystem::path& data_dir);

/**
 * @brief Resolve full parsed identity (body + frontmatter) for a tier.
 *
 * Same resolution rules as resolve_tier_identity() but returns the
 * full ParsedIdentity so callers can read frontmatter fields
 * (max_iterations, max_tool_calls_per_turn, etc.) that are discarded
 * by the body-only variant. Returns an empty-body ParsedIdentity if
 * no identity file is found. (E6, 2.0.6-rc18)
 *
 * @param tier_config Tier configuration.
 * @param tier_name Tier name (for default path convention).
 * @param data_dir Bundled data directory.
 * @return ParsedIdentity; body is empty if disabled or not found.
 * @version 2.0.6-rc18
 */
ENTROPIC_EXPORT ParsedIdentity resolve_tier_identity_full(
    const entropic::TierConfig& tier_config,
    const std::string& tier_name,
    const std::filesystem::path& data_dir);

/**
 * @brief Assemble the full system prompt from config.
 *
 * Loads constitution, app_context, and default tier identity, then
 * concatenates them. Used by the facade during configure.
 *
 * @param config Parsed engine config.
 * @param data_dir Bundled data directory.
 * @return Assembled system prompt string (may be empty if all disabled).
 * @version 2.0.1
 */
ENTROPIC_EXPORT std::string assemble(
    const entropic::ParsedConfig& config,
    const std::filesystem::path& data_dir);

} // namespace entropic::prompts
