/* mem_redact.h — Deterministic linear-time secret redaction and body normalization. */

#pragma once

#include <runtime/memory/mem_common.h>

namespace kimix::runtime::memory {

KStr redact_secrets(KStrView text);
void redact_json_strings_inplace(yyjson_mut_val *val);

// Validates required fields, fills defaults per kind, redacts strings, builds mut object.
Res<yyjson_mut_val *> normalize_body(yyjson_mut_doc *doc, KStrView kind, const yyjson_val *body);

KStr rule_preview(KStrView kind, const yyjson_val *body, size_t limit = 200);

} // namespace kimix::runtime::memory
