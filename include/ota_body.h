#pragma once

// Pure pieces of the OTA version read: the effective byte cap and the decision table that turns
// the raw read/parse signals into ONE explicit outcome. Kept here (Arduino-free) so the host
// tests cover every branch without a device.
//
// WHY: HTTPClient::getString() pre-allocates Content-Length + 1 in a single contiguous block and
// returns an empty String when that allocation fails (observed: Content-Length 3296 vs a 1776-byte
// largest block). The version read now pulls straight from the HTTP stream, bounded while reading.

#include <stddef.h>
#include <stdint.h>

namespace OtaBody {

enum class Outcome : uint8_t {
   Ok = 0,      // complete, valid JSON, within the limit
   Empty,       // zero body bytes (empty reply, or an immediate read failure)
   TooLarge,    // the body reached OTA_VERSION_BODY_MAX
   InvalidJson, // malformed JSON
   Incomplete,  // the body ended before the JSON value was complete (truncation/timeout)
   NoMemory,    // the (tiny) parse document could not hold the filtered fields
   StreamError  // no usable HTTP stream
};

inline const char *name(Outcome outcome) {
   switch (outcome) {
      case Outcome::Ok:
         return "ok";
      case Outcome::TooLarge:
         return "too_large";
      case Outcome::InvalidJson:
         return "invalid_json";
      case Outcome::Incomplete:
         return "incomplete";
      case Outcome::NoMemory:
         return "no_memory";
      case Outcome::StreamError:
         return "stream_error";
      case Outcome::Empty:
      default:
         return "empty";
   }
}

// Effective byte cap: never above the project limit, and never above Content-Length when it is
// known (so a kept-alive connection can never be read past its own body).
inline size_t effectiveCap(size_t limit, long declaredBytes) {
   if (declaredBytes > 0 && static_cast<size_t>(declaredBytes) < limit) {
      return static_cast<size_t>(declaredBytes);
   }

   return limit;
}

// Decision table. Every argument is observable at the read site:
//   bodyBytes       - body bytes actually delivered to the parser
//   limitHit        - the byte cap was reached while reading
//   parseOk         - deserializeJson() reported no error
//   parseNoMem      - the error was NoMemory
//   parseIncomplete - the error was IncompleteInput
//   bodyComplete    - the body was seen to end properly (Content-Length reached, last chunk read,
//                     or it could not be bounded and the parse consumed a complete value)
inline Outcome classify(size_t bodyBytes, bool limitHit, bool parseOk, bool parseNoMem, bool parseIncomplete, bool bodyComplete) {
   if (bodyBytes == 0) {
      return Outcome::Empty;
   }

   if (limitHit) {
      return Outcome::TooLarge;
   }

   if (parseNoMem) {
      return Outcome::NoMemory;
   }

   if (!parseOk) {
      return parseIncomplete ? Outcome::Incomplete : Outcome::InvalidJson;
   }

   return bodyComplete ? Outcome::Ok : Outcome::Incomplete;
}

} // namespace OtaBody
