// SPDX-License-Identifier: Apache-2.0
/**
 * @file schema_grammar.h
 * @brief JSON Schema to GBNF, through llama.cpp's converter (gh#231, v2.15.0).
 *
 * A host that wants a typed final artifact passes a JSON Schema and gets the
 * GBNF the per-call grammar option takes. The conversion is llama.cpp's own
 * json_schema_to_grammar, so what we produce is what its sampler expects.
 *
 * @version 2.15.0
 */

#pragma once

#include <string>

namespace entropic {

/**
 * @brief Convert a JSON Schema document to a GBNF grammar.
 * @param schema_json The schema, as JSON text.
 * @param[out] gbnf The grammar on success.
 * @param[out] error Why it failed (unparseable JSON, unsupported schema).
 * @return true on success.
 * @req REQ-INFER-008
 * @version 2.15.0
 */
bool json_schema_to_gbnf(const std::string& schema_json, std::string& gbnf,
                         std::string& error);

}  // namespace entropic
