// SPDX-License-Identifier: Apache-2.0
/**
 * @file yaml_util.cpp
 * @brief ryml extraction helper implementations.
 * @version 1.8.2
 * @utility
 */

#include "yaml_util.h"
#include <stdexcept>
#include <mutex>

#include <entropic/types/logging.h>
#include <cstdlib>
#include <fstream>
#include <sstream>

static auto s_log = entropic::log::get("config");

namespace entropic::config {

namespace {

/**
 * @brief ryml error callback: throw, never abort (gh#211).
 * @param msg Message.
 * @param len Message length.
 * @param loc Location in the source.
 * @param ud Unused.
 * @req REQ-CFG-006
 * @version 2.14.4
 */
[[noreturn]] void throw_yaml_error(const char* msg, size_t len,
                                   ryml::Location loc, void* /*ud*/) {
    throw std::runtime_error(std::string(msg, len) + " (line "
                             + std::to_string(loc.line + 1) + ")");
}

}  // namespace

/**
 * @brief Parse YAML text, returning an error instead of aborting (gh#211).
 * @param name Source name for messages.
 * @param text YAML text.
 * @param[out] tree Parsed tree.
 * @return "" on success, else the reason.
 * @utility
 * @version 2.14.4
 */
std::string parse_yaml(const std::string& name, const std::string& text,
                       ryml::Tree& tree) {
    static std::once_flag once;
    std::call_once(once, [] {
        ryml::Callbacks cb = ryml::get_callbacks();
        cb.m_error = throw_yaml_error;
        ryml::set_callbacks(cb);
    });
    std::string err;
    try {
        tree = ryml::parse_in_arena(ryml::to_csubstr(name), ryml::to_csubstr(text));
    } catch (const std::exception& e) {
        err = name + ": invalid YAML: " + e.what();
    }
    return err;
}

/**
 * @brief Convert ryml csubstr to std::string.
 * @param s ryml substring.
 * @return Equivalent std::string.
 * @version 1.8.2
 * @utility
 */
std::string to_string(c4::csubstr s)
{
    return std::string(s.str, s.len);
}

/**
 * @brief Read a file into a string.
 * @param path File path.
 * @return File contents, or empty string on failure.
 * @version 2.0.0
 * @utility
 */
std::string read_file(const std::filesystem::path& path)
{
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        s_log->error("Cannot open file: {}", path.string());
        return "";
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    auto content = ss.str();
    s_log->info("Read file: {}, {} bytes", path.string(),
                content.size());
    return content;
}

/**
 * @brief Expand ~ to home directory in a path.
 * @param p Input path (may start with ~).
 * @return Expanded path. If p doesn't start with ~, returns p unchanged.
 * @version 1.8.2
 * @utility
 */
std::filesystem::path expand_home(const std::filesystem::path& p)
{
    auto str = p.string();
    const char* home = std::getenv("HOME");
    bool needs_expansion = !str.empty() && str[0] == '~' && home != nullptr;

    if (!needs_expansion) {
        return p;
    }

    return (str.size() == 1)
        ? std::filesystem::path(home)
        : std::filesystem::path(home) / str.substr(2);
}

/**
 * @brief Extract a string value from a YAML node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output string. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract(ryml::ConstNodeRef node, c4::csubstr key, std::string& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.has_val() || child.val_is_null()) {
        return false;
    }
    out = to_string(child.val());
    return true;
}

/**
 * @brief Extract an int value from a YAML node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output int. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract(ryml::ConstNodeRef node, c4::csubstr key, int& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.has_val() || child.val_is_null()) {
        return false;
    }
    auto val = to_string(child.val());
    out = std::stoi(val);
    return true;
}

/**
 * @brief Extract a float value from a YAML node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output float. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract(ryml::ConstNodeRef node, c4::csubstr key, float& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.has_val() || child.val_is_null()) {
        return false;
    }
    auto val = to_string(child.val());
    out = std::stof(val);
    return true;
}

/**
 * @brief Extract a double value from a YAML node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output double. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract(ryml::ConstNodeRef node, c4::csubstr key, double& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.has_val() || child.val_is_null()) {
        return false;
    }
    auto val = to_string(child.val());
    out = std::stod(val);
    return true;
}

/**
 * @brief Extract a bool value from a YAML node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output bool. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract(ryml::ConstNodeRef node, c4::csubstr key, bool& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.has_val() || child.val_is_null()) {
        return false;
    }
    auto val = to_string(child.val());
    out = (val == "true" || val == "True" || val == "TRUE"
           || val == "yes" || val == "Yes" || val == "YES"
           || val == "on" || val == "On" || val == "ON"
           || val == "1");
    return true;
}

/**
 * @brief Extract a filesystem path with ~ expansion.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output path with ~ expanded. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract_path(ryml::ConstNodeRef node, c4::csubstr key,
                  std::filesystem::path& out)
{
    std::string val;
    if (!extract(node, key, val)) {
        return false;
    }
    out = expand_home(std::filesystem::path(val));
    return true;
}

/**
 * @brief Extract a tri-state path (null = default, false = disabled, string = path).
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output path. nullopt if absent/null/false.
 * @param[out] disabled Set to true if value is explicitly false.
 * @return true if key was found.
 * @version 1.8.2
 * @req REQ-TYPE-005
 */
bool extract_tri_state_path(
    ryml::ConstNodeRef node, c4::csubstr key,
    std::optional<std::filesystem::path>& out, bool& disabled)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    bool is_null = !child.has_val() || child.val_is_null();
    auto val = is_null ? std::string{} : to_string(child.val());
    bool is_false = (val == "false" || val == "False" || val == "FALSE");

    disabled = is_false;
    out = (is_null || is_false)
        ? std::nullopt
        : std::optional{expand_home(std::filesystem::path(val))};
    return true;
}

/**
 * @brief Extract inline text from an object-form value (gh#141).
 *
 * Deliberately narrow: it matches ONLY a map carrying a `content` child, and
 * returns false for everything else. A wider match would change the meaning of
 * existing configs, and `app_context` has three established spellings (path
 * string, `true`, `false`) that all had to keep working.
 *
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Receives the content when the object form matched.
 * @return true only if the object form matched.
 * @req REQ-TYPE-005
 * @version 2.11.0
 */
bool extract_inline_content(
    ryml::ConstNodeRef node, c4::csubstr key, std::optional<std::string>& out)
{
    bool matched = false;
    if (node.is_map() && node.has_child(key)) {
        auto child = node[key];
        if (child.is_map() && child.has_child("content")) {
            auto content = child["content"];
            if (content.has_val()) {
                out = to_string(content.val());
                matched = true;
            }
        }
    }
    return matched;
}

/**
 * @brief Extract a vector of strings from a YAML sequence node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output vector. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract_string_list(ryml::ConstNodeRef node, c4::csubstr key,
                         std::vector<std::string>& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.is_seq()) {
        return false;
    }
    out.clear();
    for (auto item : child) {
        out.push_back(to_string(item.val()));
    }
    return true;
}

/**
 * @brief Extract an optional vector of strings.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output optional vector.
 * @return true if key was found.
 * @version 1.8.2
 * @req REQ-TYPE-005
 */
bool extract_string_list_opt(ryml::ConstNodeRef node, c4::csubstr key,
                             std::optional<std::vector<std::string>>& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.is_seq()) {
        bool is_null = !child.has_val() || child.val_is_null();
        out = is_null ? std::nullopt : out;
        return is_null;
    }
    std::vector<std::string> vec;
    for (auto item : child) {
        vec.push_back(to_string(item.val()));
    }
    out = std::move(vec);
    return true;
}

/**
 * @brief Extract a map of string to string from a YAML mapping node.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output map. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract_string_map(ryml::ConstNodeRef node, c4::csubstr key,
                        std::unordered_map<std::string, std::string>& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.is_map()) {
        return false;
    }
    out.clear();
    for (auto item : child) {
        out[to_string(item.key())] = to_string(item.val());
    }
    return true;
}

/**
 * @brief Extract a map of string to list of strings from a YAML mapping.
 * @param node The ryml node to extract from.
 * @param key The key to look up.
 * @param[out] out Output map. Unchanged if key is absent.
 * @return true if key was found and extracted.
 * @version 1.8.2
 * @utility
 */
bool extract_string_list_map(
    ryml::ConstNodeRef node, c4::csubstr key,
    std::unordered_map<std::string, std::vector<std::string>>& out)
{
    if (!node.is_map() || !node.has_child(key)) {
        return false;
    }
    auto child = node[key];
    if (!child.is_map()) {
        return false;
    }
    out.clear();
    for (auto item : child) {
        std::vector<std::string> vec;
        if (item.is_seq()) {
            for (auto elem : item) {
                vec.push_back(to_string(elem.val()));
            }
        }
        out[to_string(item.key())] = std::move(vec);
    }
    return true;
}

} // namespace entropic::config
