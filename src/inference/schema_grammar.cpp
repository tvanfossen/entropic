// SPDX-License-Identifier: Apache-2.0
/**
 * @file schema_grammar.cpp
 * @brief JSON Schema to GBNF (gh#231, v2.15.0). See the header.
 * @version 2.15.0
 */

#include "schema_grammar.h"

#include <json-schema-to-grammar.h>
#include <json.h>

#include <exception>

namespace entropic {

/**
 * @brief Convert a JSON Schema document to a GBNF grammar (see header).
 * @param schema_json The schema, as JSON text.
 * @param[out] gbnf The grammar on success.
 * @param[out] error Why it failed.
 * @return true on success.
 * @req REQ-INFER-008
 * @version 2.15.0
 */
bool json_schema_to_gbnf(const std::string& schema_json, std::string& gbnf,
                         std::string& error) {
    bool ok = false;
    try {
        const auto schema = common_json::parse(schema_json);
        gbnf = json_schema_to_grammar(schema, /*force_gbnf=*/true);
        ok = !gbnf.empty();
        if (!ok) { error = "the schema produced an empty grammar"; }
    } catch (const std::exception& e) {
        error = std::string("schema could not be converted: ") + e.what();
    }
    return ok;
}

}  // namespace entropic
