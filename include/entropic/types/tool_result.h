// SPDX-License-Identifier: Apache-2.0
/**
 * @file tool_result.h
 * @brief Typed outcome for POST_TOOL_CALL hook consumers.
 *
 * Stable contract for the `result_kind` field on the POST_TOOL_CALL
 * hook context JSON. Clients branch on this enum's string form rather
 * than regex-matching engine-authored human-readable prose. Engine
 * wording (denial messages, error text) may change freely across
 * releases; these enum values do not.
 *
 * Precedent: mirrors the ValidationVerdict / relay_status pattern
 * introduced in rc17/rc18. (E10, 2.0.6-rc19)
 *
 * @version 2.0.6-rc19
 */

#pragma once

namespace entropic {

/**
 * @brief Categorical outcome of a single tool invocation.
 *
 * Values are serialized into the POST_TOOL_CALL hook context JSON as
 * the `result_kind` string. Do NOT reorder or remove values — clients
 * treat the string form as a stable contract.
 *
 * @req REQ-TYPE-003
 * @version 2.0.6-rc19
 */
enum class ToolResultKind {
    ok = 0,                 ///< Tool dispatched, returned non-empty content
    error,                  ///< Tool server returned an error payload
    rejected_duplicate,     ///< Precondition: duplicate in recent history
    rejected_schema,        ///< Precondition: argument schema violation
    rejected_precondition,  ///< Any other precondition reject (auth, tier, hook-cancel)
    ok_empty,               ///< Tool dispatched cleanly but returned no content (v2.1.0, #44)
    delegation_failed,      ///< entropic.delegate child failed (terminal_reason or budget). (#7, v2.1.4)
    rejected_anti_spiral,   ///< Anti-spiral hard threshold crossed; tool blocked. (#14, v2.1.4)
    rejected_unauthorized,  ///< Tool not in the locked tier's allowed_tools. (gh#83, v2.5.2)
    rejected_truncated,     ///< The call was cut off at the output limit; not run. (v2.15.0)
};

/**
 * @brief Serialize a ToolResultKind to its wire-stable string form.
 * @param kind Enum value.
 * @return Static null-terminated string. Never NULL.
 * @req REQ-TYPE-003
 *
 * v2.15.0: rejected_truncated.
 * @version 2.15.0
 */
inline const char* result_kind_to_string(ToolResultKind kind) {
    const char* s = "ok";
    switch (kind) {
    case ToolResultKind::ok:                    s = "ok"; break;
    case ToolResultKind::ok_empty:              s = "ok_empty"; break;
    case ToolResultKind::error:                 s = "error"; break;
    case ToolResultKind::rejected_duplicate:    s = "rejected_duplicate"; break;
    case ToolResultKind::rejected_schema:       s = "rejected_schema"; break;
    case ToolResultKind::rejected_precondition: s = "rejected_precondition"; break;
    case ToolResultKind::delegation_failed:     s = "delegation_failed"; break;
    case ToolResultKind::rejected_anti_spiral:  s = "rejected_anti_spiral"; break;
    case ToolResultKind::rejected_unauthorized: s = "rejected_unauthorized"; break;
    case ToolResultKind::rejected_truncated:    s = "rejected_truncated"; break;
    }
    return s;
}

} // namespace entropic
