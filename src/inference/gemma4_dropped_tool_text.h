// SPDX-License-Identifier: Apache-2.0
/**
 * @file gemma4_dropped_tool_text.h
 * @brief Keep a Gemma 4 tool-call span the parser could not read (v2.14.6).
 *
 * v2.14.6 gate (gh87-backend-common-chat, thinking on): the model wrote
 * `<|tool_call>call:read_file{path: "/etc/hostname"}<tool_call|>`, with plain
 * quotes where Gemma 4 uses `<|"|>`. At the pinned llama.cpp, common_chat_parse
 * returned no call and kept only the thought block as content, and
 * strip_thinking_channels then moved that into reasoning. The call vanished
 * with no log line. Upstream master still requires `<|"|>` around string
 * values, so there is no parse fix to mirror. The invariant is ours: call text
 * the parser did not read stays visible, where the engine treats it as prose
 * and nudges, and where an operator can see it.
 *
 * v2.15.1 (gh#264): the same spans are what bare-JSON recovery must not scan.
 *
 * @version 2.15.1
 */

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace entropic {

/**
 * @brief Every native call span in @p text, as [begin, end) offsets.
 *
 * A span runs from `<|tool_call>` through `<tool_call|>`, or to the end of the
 * text when the closing marker never arrived (max_tokens).
 *
 * @param text Text to scan.
 * @return Span offsets, in order; empty when no call opens.
 * @utility
 * @version 2.15.1
 */
inline std::vector<std::pair<std::size_t, std::size_t>> gemma4_tool_span_ranges(
    const std::string& text) {
    static const std::string kOpen = "<|tool_call>";
    static const std::string kClose = "<tool_call|>";
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    std::size_t pos = text.find(kOpen);
    while (pos != std::string::npos) {
        const std::size_t close = text.find(kClose, pos + kOpen.size());
        const std::size_t end = (close == std::string::npos)
            ? text.size() : close + kClose.size();
        ranges.emplace_back(pos, end);
        pos = text.find(kOpen, end);
    }
    return ranges;
}

/**
 * @brief Call spans in @p raw that the parse neither read nor kept.
 *
 * A span already present in @p content was kept and is not reported. Callers
 * run this only when the parse produced no tool calls.
 *
 * @param raw Raw model emission.
 * @param content Content the parse kept.
 * @return Dropped spans, verbatim, in order; empty when nothing was lost.
 * @utility
 * @version 2.15.1
 */
inline std::vector<std::string> gemma4_dropped_tool_spans(
    const std::string& raw, const std::string& content) {
    std::vector<std::string> spans;
    for (const auto& [begin, end] : gemma4_tool_span_ranges(raw)) {
        std::string span = raw.substr(begin, end - begin);
        if (content.find(span) == std::string::npos) {
            spans.push_back(std::move(span));
        }
    }
    return spans;
}

/**
 * @brief @p text with every native call span removed (v2.15.1, gh#264).
 *
 * Text inside a call is that call's arguments. A span the parser could not
 * read is kept in content, so call-shaped text inside it (a looped summary
 * with fenced `{"action":"complete"}` blocks) must not be mistaken for calls.
 *
 * @param text Text to clean.
 * @return Text outside every span, in order.
 * @utility
 * @version 2.15.1
 */
inline std::string without_gemma4_tool_spans(const std::string& text) {
    std::string out;
    std::size_t from = 0;
    for (const auto& [begin, end] : gemma4_tool_span_ranges(text)) {
        out.append(text, from, begin - from);
        from = end;
    }
    out.append(text, from, std::string::npos);
    return out;
}

/**
 * @brief Append dropped spans to content, one per line.
 * @param content [in,out] Parsed content.
 * @param spans Spans from gemma4_dropped_tool_spans.
 * @utility
 * @version 2.14.6
 */
inline void restore_dropped_tool_spans(std::string& content,
                                       const std::vector<std::string>& spans) {
    for (const auto& span : spans) {
        if (!content.empty() && content.back() != '\n') { content += '\n'; }
        content += span;
    }
}

} // namespace entropic
