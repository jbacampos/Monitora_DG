#pragma once

// Pure, host-testable sizing and filter for the getUpdates() JSON processing.
//
// WHY this header exists: the reply used to be parsed into a fixed DynamicJsonDocument(8192).
// When the poll runs with a fragmented heap (observed: 4360 B free, 2992 B largest block) that
// allocation fails (err=NoMemory, doc_capacity=0, overflow=1) and NO command is processed until a
// reboot frees enough contiguous RAM.
//
// The document is therefore sized from the EXACT structure the processing reads, and a
// DeserializationOption::Filter drops every other field Telegram sends (from, date, entities,
// reply_to_message, ...). Both live here so the host tests exercise the REAL capacity and the
// REAL filter shape, not a copy.
//
// Only these fields are read by Telegram::processUpdates():
//   ok, error_code, description, parameters.retry_after,
//   result[i].update_id, result[i].message.text, result[i].message.chat.id
#include <ArduinoJson.h>

// One getUpdates() reply carries at most `limit` updates (the poll uses limit=5).
constexpr uint8_t TG_UPD_MAX_ITEMS = 5;

// Pool budget for the two strings that are kept. A Telegram command is a few characters; the
// budget only bounds the document, it never truncates a legitimate command.
constexpr size_t TG_UPD_TEXT_MAX = 48; // message.text, per update
constexpr size_t TG_UPD_DESC_MAX = 48; // API error description (used only when ok=false)

// Capacity of the parse document, derived from the shape kept by buildGetUpdatesFilter():
//   root { ok, error_code, description, parameters{retry_after}, result[] }
//   result[i] { update_id, message{ text, chat{ id } } }
// plus the string bytes. Not a guessed round number.
constexpr size_t TG_UPD_DOC_CAPACITY =
   JSON_OBJECT_SIZE(5)                                        // root object
   + JSON_OBJECT_SIZE(1)                                      // parameters
   + JSON_ARRAY_SIZE(TG_UPD_MAX_ITEMS)                        // result[]
   + TG_UPD_MAX_ITEMS * (JSON_OBJECT_SIZE(2)                  // update
                         + JSON_OBJECT_SIZE(2)                // message
                         + JSON_OBJECT_SIZE(1))               // chat
   + JSON_STRING_SIZE(TG_UPD_DESC_MAX)                        // description
   + TG_UPD_MAX_ITEMS * JSON_STRING_SIZE(TG_UPD_TEXT_MAX);    // message.text

// Capacity of the Filter shape document: the shape, its keys and a small safety margin.
constexpr size_t TG_UPD_FILTER_CAPACITY =
   JSON_OBJECT_SIZE(5) + JSON_OBJECT_SIZE(1) + JSON_ARRAY_SIZE(1) + JSON_OBJECT_SIZE(2) + JSON_OBJECT_SIZE(2) + JSON_OBJECT_SIZE(1) +
   JSON_STRING_SIZE(2) +  // "ok"
   JSON_STRING_SIZE(10) + // "error_code"
   JSON_STRING_SIZE(11) + // "description"
   JSON_STRING_SIZE(10) + // "parameters"
   JSON_STRING_SIZE(11) + // "retry_after"
   JSON_STRING_SIZE(6) +  // "result"
   JSON_STRING_SIZE(9) +  // "update_id"
   JSON_STRING_SIZE(7) +  // "message"
   JSON_STRING_SIZE(4) +  // "text"
   JSON_STRING_SIZE(4) +  // "chat"
   JSON_STRING_SIZE(2) +  // "id"
   32;                    // safety margin (allocator bookkeeping); checked via filter_overflow

// Fills `filter` with the shape above. A member not listed here is dropped by the parser, which
// is exactly what keeps TG_UPD_DOC_CAPACITY an order of magnitude below the old 8192.
//
// `filter` must be the root object of a document that outlives the deserialization, e.g.
//   StaticJsonDocument<TG_UPD_FILTER_CAPACITY> shape;
//   buildGetUpdatesFilter(shape.to<JsonObject>());
inline void buildGetUpdatesFilter(JsonObject filter) {
   filter["ok"] = true;
   filter["error_code"] = true;
   filter["description"] = true;
   filter["parameters"]["retry_after"] = true;
   filter["result"][0]["update_id"] = true;
   filter["result"][0]["message"]["text"] = true;
   filter["result"][0]["message"]["chat"]["id"] = true;
}
