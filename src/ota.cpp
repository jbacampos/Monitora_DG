#include "ota.h"

#include <ArduinoJson.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266httpUpdate.h>
#include <Updater.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <umm_malloc/umm_heap_select.h>

#include "config.h"
#include "heap_diag.h"
#include "ota_asset.h"
#include "ota_body.h"
#include "secrets.h"
#include "time_source.h"
#include "types.h"

namespace {
   // ---------------------------------------------------------------------------
   // Version handling.
   //
   // FIRMWARE_VERSION (config.h) is MAJOR.MINOR.PATCH and the release tags use exactly
   // the same format with an optional leading "v"/"V" (the repository publishes both:
   // v1.0.0 and V0.1.0). Nothing else is accepted here: this project has no pre-release
   // or build metadata, so none is interpreted. Absent components default to 0.
   // ---------------------------------------------------------------------------

   struct Version {
      uint16_t parts[3];
   };

   // Accepts MAJOR[.MINOR[.PATCH]] with an optional "v"/"V" prefix. Returns false for an
   // empty input, a non-digit, an empty component, a component longer than five digits, a
   // component above 65535, trailing garbage or a fourth component.
   constexpr bool parseVersion(const char *text, Version &version) {
      version = {{0, 0, 0}};

      if (text == nullptr) {
         return false;
      }

      if (*text == 'v' || *text == 'V') {
         ++text; // GitHub tag prefix
      }

      for (uint8_t index = 0; index < 3; ++index) {
         uint32_t value = 0;
         uint8_t digits = 0;

         while (*text >= '0' && *text <= '9') {
            value = value * 10U + static_cast<uint32_t>(*text - '0');
            ++digits;
            ++text;

            if (digits > 5 || value > 65535U) {
               return false;
            }
         }

         if (digits == 0) {
            return false; // empty component ("", "1..0", "1.")
         }

         version.parts[index] = static_cast<uint16_t>(value);

         if (*text == '\0') {
            return true; // the remaining components stay 0: "1" equals "1.0.0"
         }

         if (*text != '.' || index == 2) {
            return false; // trailing garbage ("1.0.0-rc1") or a fourth component ("1.0.0.1")
         }

         ++text;
      }

      return false;
   }

   // Semantic comparison of two successfully parsed versions: -1, 0 or +1.
   constexpr int compareVersions(const Version &a, const Version &b) {
      for (uint8_t index = 0; index < 3; ++index) {
         if (a.parts[index] != b.parts[index]) {
            return (a.parts[index] < b.parts[index]) ? -1 : 1;
         }
      }

      return 0;
   }

   // True when both strings parse and compareVersions() equals `expected`.
   [[maybe_unused]] constexpr bool versionsCompare(const char *a, const char *b, int expected) {
      Version va = {{0, 0, 0}};
      Version vb = {{0, 0, 0}};

      if (!parseVersion(a, va) || !parseVersion(b, vb)) {
         return false;
      }

      return compareVersions(va, vb) == expected;
   }

   // Build-time proof of the comparison rules: a version regression then fails the build
   // instead of shipping as a wrong update decision.
   static_assert(versionsCompare("1.0.9", "1.0.10", -1), "1.0.9 must be lower than 1.0.10");
   static_assert(versionsCompare("1.1.0", "1.0.99", 1), "1.1.0 must be greater than 1.0.99");
   static_assert(versionsCompare("2.0.0", "1.99.99", 1), "2.0.0 must be greater than 1.99.99");
   static_assert(versionsCompare("1.0.0", "v1.0.0", 0), "1.0.0 must equal v1.0.0");
   static_assert(versionsCompare("1.0.0", "V1.0.0", 0), "the tag prefix may be uppercase (V0.1.0)");
   static_assert(versionsCompare("1", "1.0.0", 0), "absent components default to 0");
   static_assert(versionsCompare("1.0.0", "1.0.0", 0), "equal versions compare equal");
   static_assert(!versionsCompare("v1.0.0-rc1", "1.0.0", 0), "pre-release tags are rejected");
   static_assert(!versionsCompare("abc", "1.0.0", 0), "non-numeric text is rejected");
   static_assert(!versionsCompare("1..0", "1.0.0", 0), "empty components are rejected");
   static_assert(!versionsCompare("1.0.0.1", "1.0.0", 0), "a fourth component is rejected");
   static_assert(!versionsCompare("", "1.0.0", 0), "an empty version is rejected");

   // Names the outcome for the OTA VER log line.
   const char *versionStatusName(Ota::VersionStatus status) {
      switch (status) {
         case Ota::VersionStatus::UpToDate:
            return "up_to_date";
         case Ota::VersionStatus::UpdateAvailable:
            return "update_available";
         default:
            return "unknown";
      }
   }

   // Host part of a URL, so OTA_VERSION_URL stays the single source for the endpoint.
   String urlHost(const String &url) {
      const int scheme = url.indexOf("://");
      const int start = (scheme < 0) ? 0 : (scheme + 3);
      const int end = url.indexOf('/', start);

      return (end < 0) ? url.substring(start) : url.substring(start, end);
   }

   // GitHub quota/limit response headers. Named once so collectHeaders() and header() always use
   // exactly the same string (header() matches the collected key by content).
   constexpr char HDR_RATE_LIMIT[]     = "X-RateLimit-Limit";
   constexpr char HDR_RATE_REMAINING[] = "X-RateLimit-Remaining";
   constexpr char HDR_RATE_RESET[]     = "X-RateLimit-Reset";
   constexpr char HDR_RETRY_AFTER[]    = "Retry-After";

   // Diagnostic-only: the body-framing response headers, so the log can tell an unallocatable
   // body apart from a chunked or genuinely empty one. Collected (see below) so header() can
   // return their value; collecting a RESPONSE header does not change the request.
   constexpr char HDR_CONTENT_LENGTH[]    = "Content-Length";
   constexpr char HDR_TRANSFER_ENCODING[] = "Transfer-Encoding";
   constexpr char HDR_CONNECTION[]        = "Connection";

   // Resolves the STABLE API URL of the release asset named OTA_ASSET_NAME from the /releases/latest
   // `assets` array into `assetUrl`. Leaves it EMPTY when the asset is absent, ambiguous, has no URL
   // or the URL does not fit. The exact/unique-match rule lives in the pure selectAssetUrl()
   // (ota_asset.h), covered by the host tests.
   void resolveAssetUrl(JsonArray assets, String &assetUrl) {
      constexpr size_t kMaxAssets = 8;
      const char *names[kMaxAssets];
      const char *urls[kMaxAssets];
      size_t count = 0;

      for (JsonObject asset : assets) {
         if (count >= kMaxAssets) {
            break;
         }

         names[count] = asset["name"].as<const char *>();
         urls[count] = asset["url"].as<const char *>();
         ++count;
      }

      char buffer[OTA_ASSET_URL_MAX];

      if (selectAssetUrl(names, urls, count, OTA_ASSET_NAME, buffer, sizeof(buffer))) {
         assetUrl = buffer;
      }
   }

   // Complementary OTA heap guard threshold (see run()): below this largest free block the TLS
   // handshake's THROWING allocations (br_ssl_client_context ~3424 B + br_x509_insecure_context
   // ~1496 B) are at risk and this core would panic instead of failing gracefully.
   constexpr uint32_t OTA_TLS_MIN_BLOCK = 4096;

   // TLS receive buffer for the OTA download. Deliberately the SAME value the version check uses
   // (4096): that is the only TLS profile proven to complete a handshake on this device. The 16384
   // setting (needed only for a peer that does NOT negotiate MFLN) crashed inside client.connect()
   // with Exception 29 in the WiFi (sys) context, right after the core allocated the 16709-byte RX
   // iobuf (WiFiClientSecureBearSSL.cpp:1137, allocated from IRAM first). api.github.com negotiates
   // MFLN (mfln=1), so 4096 keeps every record within the buffer; a peer without MFLN would instead
   // be reported as BR_ERR_TOO_LARGE by the Update.onError log, never as a crash.
   constexpr int OTA_DL_TLS_RECV = 4096;

   // Deadline for the PeekStream polling below. The BearSSL client's read()/read(buf,n) are
   // NON-BLOCKING, so the adapter must poll; this bounds the wait for the next bytes.
   constexpr uint32_t OTA_DL_STREAM_TIMEOUT_MS = 10000;

   // RX for the CDN leg. release-assets.githubusercontent.com does NOT negotiate MFLN (mfln=0), so its
   // records can reach the TLS maximum and need the full 16384 RX (16709 bytes; setBufferSizes() clamps
   // to [512,16384], WiFiClientSecureBearSSL.cpp:184). The API leg keeps OTA_DL_TLS_RECV (4096), the
   // only profile that survives connect() on this device: a 16709-byte iobuf leaves too little
   // contiguous heap for the handshake, which crashed with Exception 29 in the WiFi (sys) context.
   constexpr int OTA_DL_TLS_CDN_RECV = 16384;

   // Stream adapter that gives Update::writeStream() the blocking peek() it needs.
   //
   // Update::writeStream() verifies the image header with _verifyHeader(data.peek()) before reading the
   // body (Updater.cpp:534/469). The ESP8266 BearSSL client's peek() is NON-BLOCKING: it polls the
   // engine with blocking=false (WiFiClientSecureBearSSL.cpp:446 -> _pollRecvBuffer -> _run_until(
   // BR_SSL_RECVAPP, false), :427) and returns -1 while no body byte has been decrypted yet - which
   // _verifyHeader() reads as a wrong magic byte and aborts with UPDATE_ERROR_MAGIC_BYTE (10). The body
   // starts RIGHT AFTER the headers, so at that instant nothing is decrypted and writeStream() ALWAYS
   // failed that way. This adapter turns the first peek() into a blocking single-byte read (BearSSL
   // read() waits for the record) and hands that byte out exactly once, so writeStream() sees the real
   // first byte (0xE9 for an ESP8266 image). read()/available()/readBytes() stay byte-exact.
   class PeekStream : public Stream {
      public:
         explicit PeekStream(WiFiClient &client) : _client(client) {}

         int read() override {
            if (_hasHeld) {
               _hasHeld = false;
               return _held;
            }

            return _client.read();
         }

         int peek() override {
            if (_hasHeld) {
               return _held;
            }

            // WiFiClientSecureCtx::read() is NON-BLOCKING: it returns -1 while the next TLS record has
            // not been decrypted yet (read() -> read(&c,1) -> _pollRecvBuffer -> _run_until(
            // BR_SSL_RECVAPP, false), WiFiClientSecureBearSSL.cpp:412/355/362/368). A single call can
            // therefore not be trusted; poll against a deadline, so Update::_verifyHeader() always sees
            // the real first body byte.
            const uint32_t start = millis();

            for (;;) {
               const int c = _client.read();

               if (c >= 0) {
                  _held = static_cast<uint8_t>(c);
                  _hasHeld = true;
                  return _held;
               }

               if (!_client.connected() || (millis() - start) >= OTA_DL_STREAM_TIMEOUT_MS) {
                  return -1;
               }

               yield();
            }
         }

         int available() override { return (_hasHeld ? 1 : 0) + _client.available(); }

         // Read-only adapter: the Updater never writes back to the peer.
         size_t write(uint8_t) override { return 0; }

         using Stream::readBytes;

         // The Updater reads through the uint8_t* overload, whose Stream implementation forwards to this
         // char* one. The client's read(buf,n) copies whole decrypted chunks (also non-blocking), so
         // polling it directly is far faster than the byte-at-a-time Stream::readBytes().
         size_t readBytes(char *buffer, size_t length) override {
            size_t got = 0;

            if (_hasHeld && length > 0) {
               buffer[0] = static_cast<char>(_held);
               _hasHeld = false;
               got = 1;
            }

            const uint32_t start = millis();

            while (got < length) {
               const int n = _client.read(reinterpret_cast<uint8_t *>(buffer) + got, length - got);

               if (n > 0) {
                  got += static_cast<size_t>(n);
               } else if (!_client.connected() || (millis() - start) >= OTA_DL_STREAM_TIMEOUT_MS) {
                  break;
               } else {
                  yield();
               }
            }

            return got;
         }

      private:
         WiFiClient &_client;
         uint8_t _held = 0;
         bool _hasHeld = false;
   };

   // Diagnostic-only: free heap + largest block for the CURRENT heap and for DRAM and IRAM
   // SEPARATELY. HeapSelect{...} swaps the allocator's current heap and restores it on scope exit
   // (RAII), so nothing leaks; no allocation is attempted (pure read).
   void logOtaMem(const char *label) {
      const uint32_t freeCur = ESP.getFreeHeap();
      const uint32_t blockCur = ESP.getMaxFreeBlockSize();

      uint32_t freeDram = 0;
      uint32_t blockDram = 0;
      uint32_t freeIram = 0;
      uint32_t blockIram = 0;

      {
         HeapSelectDram dram;
         freeDram = ESP.getFreeHeap();
         blockDram = ESP.getMaxFreeBlockSize();
      }

      {
         HeapSelectIram iram;
         freeIram = ESP.getFreeHeap();
         blockIram = ESP.getMaxFreeBlockSize();
      }

      Serial.printf("[%lu] OTA MEM %s: cur=%u/%u dram=%u/%u iram=%u/%u (free/maxblock)\n", static_cast<unsigned long>(millis()), label, freeCur, blockCur,
                    freeDram, blockDram, freeIram, blockIram);
   }

   // Diagnostic-only: shared state for the Updater callbacks registered in run(). The
   // client pointer is set immediately BEFORE update() and cleared immediately AFTER it returns, so a
   // callback can never dereference a destroyed client and no dangling pointer is left behind.
   WiFiClientSecure *g_otaClient = nullptr;
   uint32_t g_otaStartMs = 0;
   uint32_t g_otaLastLogged = 0;

   // ---------------------------------------------------------------------------
   // Body stream for the version read.
   //
   // HTTPClient::getString() pre-allocates Content-Length + 1 bytes in ONE contiguous block and
   // returns an empty String when that allocation fails (observed: Content-Length 3296 against a
   // 1776-byte largest free block). This Stream pulls the body from the HTTP connection byte by
   // byte instead, so the body NEVER has to fit in a single block, and it enforces
   // OTA_VERSION_BODY_MAX WHILE reading. It also strips the chunked framing when the server used it,
   // so the parser always sees plain JSON.
   // ---------------------------------------------------------------------------
   class BodyStream : public Stream {
      public:
         // Why the last read() returned -1. Kept apart from a normal end so an incomplete body can
         // never be mistaken for success.
         enum class Stop : uint8_t { None, Completed, LimitReached, Malformed, Disconnected, Timeout };

         static const char *stopName(Stop stop) {
            switch (stop) {
               case Stop::Completed:
                  return "completed";
               case Stop::LimitReached:
                  return "limit_reached";
               case Stop::Malformed:
                  return "malformed";
               case Stop::Disconnected:
                  return "disconnected";
               case Stop::Timeout:
                  return "timeout";
               case Stop::None:
               default:
                  return "none";
            }
         }

         BodyStream(Client &inner, bool chunked, long declared, size_t maxBytes, uint32_t waitMs)
            : inner_(inner), chunked_(chunked), declared_(declared), max_(maxBytes), waitMs_(waitMs) {
         }

         // Body bytes still allowed for this reply: never past Content-Length (when known) nor past
         // the project limit.
         size_t allowed() const {
            size_t room = max_;

            if (declared_ > 0 && static_cast<size_t>(declared_) < room) {
               room = static_cast<size_t>(declared_);
            }

            return (room > delivered_) ? (room - delivered_) : 0;
         }

         int available() override {
            if (done_ || exceeded_ || malformed_) {
               return 0;
            }

            const int raw = inner_.available();

            if (raw <= 0) {
               return raw;
            }

            // Chunked: the raw count includes framing, which is NOT body. Only claim what lies inside
            // the current chunk and within the remaining allowance.
            size_t left = allowed();

            if (chunked_) {
               if (chunkLeft_ == 0) {
                  return 0;
               }

               if (chunkLeft_ < left) {
                  left = chunkLeft_;
               }
            }

            return (static_cast<size_t>(raw) < left) ? raw : static_cast<int>(left);
         }

         int read() override {
            if (done_ || exceeded_ || malformed_) {
               return -1;
            }

            if (!chunked_) {
               // Content-Length: stop exactly at the declared size, so a keep-alive connection is
               // never read past its own body.
               if (declared_ > 0 && delivered_ >= static_cast<size_t>(declared_)) {
                  done_ = true;
                  stop_ = Stop::Completed;
                  return -1;
               }

               const int c = readByte(stop_);

               if (c < 0) {
                  return -1; // Disconnected/Timeout recorded in stop_
               }

               return take(c);
            }

            // chunked: [size CRLF] data [CRLF] ... 0 CRLF [trailers] CRLF
            if (chunkLeft_ == 0) {
               if (needChunkCrLf_) {
                  // The CRLF that closes the previous chunk's data is framing: it must be valid.
                  if (!consumeCrlf(stop_)) {
                     malformed_ = (stop_ == Stop::Malformed);
                     return -1;
                  }

                  needChunkCrLf_ = false;
               }

               size_t chunkSize = 0;

               if (!readChunkSizeLine(chunkSize, stop_)) {
                  // Empty/overlong size line, non-hex content, EOF or timeout: a FRAMING ERROR,
                  // never an end of body.
                  malformed_ = (stop_ == Stop::Malformed);
                  return -1;
               }

               if (chunkSize == 0) {
                  done_ = true; // ONLY a valid zero-size header ends the body
                  stop_ = Stop::Completed;
                  return -1;
               }

               chunkLeft_ = chunkSize;
               needChunkCrLf_ = true;
            }

            const int c = readByte(stop_);

            if (c < 0) {
               return -1; // truncated inside a chunk (Disconnected/Timeout in stop_)
            }

            --chunkLeft_;
            return take(c);
         }

         int peek() override {
            if (done_ || exceeded_ || malformed_) {
               return -1;
            }

            if (delivered_ >= max_) {
               return -1; // never peek past the project limit
            }

            if (chunked_) {
               // At a framing boundary there is no body byte to peek without consuming the framing.
               if (chunkLeft_ == 0) {
                  return -1;
               }
            } else if (declared_ > 0 && delivered_ >= static_cast<size_t>(declared_)) {
               return -1; // the body is fully delivered: the next byte is not part of it
            }

            return inner_.peek();
         }

         // Read-only stream: writes are discarded.
         size_t write(uint8_t) override {
            return 0;
         }

         void flush() {
            // Nothing to flush: the body is consumed on read.
         }

         size_t readBytes(char *buffer, size_t length) {
            size_t index = 0;

            while (index < length) {
               const int c = read();

               if (c < 0) {
                  break;
               }

               buffer[index++] = static_cast<char>(c);
            }

            return index;
         }

         // Body bytes handed to the parser (framing excluded).
         size_t delivered() const {
            return delivered_;
         }

         // True once the body ended properly (Content-Length reached, or the final chunk seen).
         bool done() const {
            return done_;
         }

         // True when the body reached OTA_VERSION_BODY_MAX before ending.
         bool exceeded() const {
            return exceeded_;
         }

         // True when the chunked framing was invalid or truncated (never a normal end).
         bool malformed() const {
            return malformed_;
         }

         // Why the last read() returned -1: completed / limit_reached / malformed / disconnected /
         // timeout. Distinguishes a real end from an incomplete body in the diagnostics.
         Stop stop() const {
            return stop_;
         }

      private:
         // Acquires ONE byte from the TLS connection, WAITING (bounded by waitMs_) while the transport
         // has nothing buffered yet. This is MANDATORY: the ESP8266 BearSSL client's single-byte
         // read() is non-blocking - it returns -1 the moment no TLS application data is buffered, even
         // while the connection is alive and the rest of the body is still in flight - so trusting it
         // as EOF truncated the body (637 of 3296 bytes). Mirrors Telegram's readByte(deadline).
         int readByte(Stop &stop) {
            const uint32_t deadline = millis() + waitMs_;

            for (;;) {
               if (inner_.available() > 0) {
                  const int c = inner_.read();

                  if (c >= 0) {
                     return c;
                  }
                  // Transient gap inside/between TLS records: keep waiting.
               } else if (!inner_.connected()) {
                  stop = Stop::Disconnected; // real EOF: the peer closed before the body ended
                  return -1;
               }

               if (static_cast<int32_t>(millis() - deadline) >= 0) {
                  stop = Stop::Timeout; // still connected but no data within the deadline
                  return -1;
               }

               yield();
            }
         }

         // Consumes the CRLF that closes a chunk. false on EOF/timeout (Disconnected/Timeout) or a
         // wrong terminator (Malformed).
         bool consumeCrlf(Stop &stop) {
            const int cr = readByte(stop);

            if (cr < 0) {
               return false;
            }

            const int lf = readByte(stop);

            if (lf < 0) {
               return false;
            }

            if (cr != '\r' || lf != '\n') {
               stop = Stop::Malformed;
               return false;
            }

            return true;
         }

         // Reads one CRLF-terminated framing line into a caller-provided buffer (no allocation).
         // false on EOF/timeout (Disconnected/Timeout) or an overlong line (Malformed).
         bool readFramingLine(char *out, size_t cap, size_t &length, Stop &stop) {
            length = 0;

            while ((length + 1) < cap) {
               const int c = readByte(stop);

               if (c < 0) {
                  return false; // Disconnected/Timeout
               }

               if (c == '\n') {
                  out[length] = '\0';
                  return true;
               }

               if (c != '\r') {
                  out[length++] = static_cast<char>(c);
               }
            }

            stop = Stop::Malformed;
            return false; // overlong line
         }

         // Reads and validates the chunk-size line: at least one hex digit, an optional ";chunk-
         // extension", nothing else. false on EOF/timeout (Disconnected/Timeout) or any malformed
         // content (Malformed), so a broken line is NEVER mistaken for the terminal chunk.
         bool readChunkSizeLine(size_t &size, Stop &stop) {
            char line[64];
            size_t length = 0;

            if (!readFramingLine(line, sizeof(line), length, stop)) {
               return false;
            }

            if (length == 0) {
               stop = Stop::Malformed; // an empty line is NOT the terminal chunk
               return false;
            }

            size_t value = 0;
            size_t digits = 0;

            for (size_t index = 0; index < length; ++index) {
               const char c = line[index];

               if (c == ';') {
                  break; // valid chunk extension: everything from here is ignored
               }

               uint8_t digit = 0;

               if (c >= '0' && c <= '9') {
                  digit = static_cast<uint8_t>(c - '0');
               } else if (c >= 'a' && c <= 'f') {
                  digit = static_cast<uint8_t>(c - 'a' + 10);
               } else if (c >= 'A' && c <= 'F') {
                  digit = static_cast<uint8_t>(c - 'A' + 10);
               } else {
                  stop = Stop::Malformed; // not a hex digit and not an extension start
                  return false;
               }

               value = value * 16U + digit;
               ++digits;

               if (digits > 8) {
                  stop = Stop::Malformed; // absurd chunk size
                  return false;
               }
            }

            if (digits == 0) {
               stop = Stop::Malformed; // no hex digit at all (e.g. "" or ";ext")
               return false;
            }

            size = value;
            return true;
         }

         int take(int c) {
            if (delivered_ >= max_) {
               exceeded_ = true;
               stop_ = Stop::LimitReached;
               return -1;
            }

            ++delivered_;
            return c;
         }

         Client &inner_;
         bool chunked_;
         long declared_;
         size_t max_;
         uint32_t waitMs_;
         size_t delivered_ = 0;
         size_t chunkLeft_ = 0;
         bool needChunkCrLf_ = false;
         bool done_ = false;
         bool exceeded_ = false;
         bool malformed_ = false;
         Stop stop_ = Stop::None;
   };
} // namespace

bool Ota::begin() {
   return true;
}

// Compares the latest release published on GitHub (OTA_VERSION_URL, field tag_name) with
// FIRMWARE_VERSION. Returns Unknown whenever the comparison cannot be established with
// certainty, and the caller then leaves the OTA request untouched: there is deliberately
// no fallback to "install latest".
Ota::VersionStatus Ota::checkVersion(String &remoteVersion, String &assetUrl) {
   remoteVersion = "";
   assetUrl = "";

   if (WiFi.status() != WL_CONNECTED) {
      Serial.printf("[%lu] OTA VER: sem Wi-Fi, versao remota nao verificada\n", static_cast<unsigned long>(millis()));
      return VersionStatus::Unknown;
   }

   const String url = OTA_VERSION_URL;
   const String host = urlHost(url);

   if (host.isEmpty()) {
      Serial.println("OTA VER: OTA_VERSION_URL invalida");
      return VersionStatus::Unknown;
   }

   // WiFiClientSecure::connect(host) does its own DNS lookup with a fixed 10 s timeout that
   // ignores setTimeout(); resolving here first bounds that wait and leaves the answer in the
   // lwIP DNS cache, so the framework lookup is answered without a second DNS (same as TG).
   IPAddress resolved;

   if (!WiFi.hostByName(host.c_str(), resolved, OTA_VERSION_CONNECT_TIMEOUT_MS)) {
      Serial.printf("[%lu] OTA VER: DNS falhou host=%s\n", static_cast<unsigned long>(millis()), host.c_str());
      return VersionStatus::Unknown;
   }

   // TLS profile identical to the Telegram/ThingsBoard clients, which is proven to fit the
   // heap during normal operation: this check runs while both of them are connected.
   stackThunkDiag("ota:ver:pre-client"); // (2) antes do construtor do cliente TLS da OTA

   WiFiClientSecure client;

   stackThunkDiag("ota:ver:pos-client"); // (2) depois do construtor
   client.setInsecure();
   client.setTimeout(OTA_VERSION_TIMEOUT_MS);
   client.setBufferSizes(4096, 512);

   if (!client.connect(host.c_str(), 443)) {
      char sslErr[128] = {0};
      const int sslCode = client.getLastSSLError(sslErr, sizeof(sslErr));

      client.stop();
      Serial.printf("[%lu] OTA VER: connect falhou host=%s ssl_code=%d ssl=%s\n", static_cast<unsigned long>(millis()), host.c_str(), sslCode, sslErr);
      return VersionStatus::Unknown;
   }

   HTTPClient http;

   if (!http.begin(client, url)) {
      client.stop();
      Serial.println("OTA VER: begin falhou");
      return VersionStatus::Unknown;
   }

   // The GitHub API rejects requests without a User-Agent; the installed version travels in
   // it, which also identifies the request in the API logs.
   http.setUserAgent(String("Monitora_DG/") + FIRMWARE_VERSION);
   http.addHeader("Accept", "application/vnd.github+json");

   // Authenticate with the repository Personal Access Token already present in secrets.h. The
   // authenticated quota replaces the anonymous 60 requests/hour. The token is used ONLY here and is
   // NEVER printed: no log below includes the Authorization header or its value.
   http.addHeader("Authorization", String("Bearer ") + GITHUB_OTA_TOKEN);

   // GitHub sends its quota in these headers. HTTPClient discards uncollected response headers, so
   // they must be requested BEFORE the call, otherwise header() would always return an empty string.
   // The body-framing headers are collected too, for the pre-getString() diagnostic only.
   const char *quotaHeaders[] = {HDR_RATE_LIMIT, HDR_RATE_REMAINING, HDR_RATE_RESET, HDR_RETRY_AFTER, HDR_CONTENT_LENGTH,
                                 HDR_TRANSFER_ENCODING, HDR_CONNECTION};
   http.collectHeaders(quotaHeaders, sizeof(quotaHeaders) / sizeof(quotaHeaders[0]));

   const int status = http.GET();

   VersionStatus result = VersionStatus::Unknown;
   size_t bodyLength = 0;
   const int mfln = client.getMFLNStatus();

   // Quota diagnostics (never the token): the HTTP code plus GitHub's rate-limit headers, so a rate
   // limit can be told apart from an HTTP/DNS/timeout failure. No retry is ever attempted.
   const String headerLimit = http.header(HDR_RATE_LIMIT);
   const String headerRemaining = http.header(HDR_RATE_REMAINING);
   const String headerReset = http.header(HDR_RATE_RESET);
   const String headerRetryAfter = http.header(HDR_RETRY_AFTER);

   char resetText[24] = "-";

   if (!headerReset.isEmpty()) {
      const uint32_t resetEpoch = static_cast<uint32_t>(strtoul(headerReset.c_str(), nullptr, 10));

      if (resetEpoch > 0) {
         // Reuses the project's Brasilia formatter. It formats the absolute epoch as-is, so it does
         // not depend on the local clock being NTP-synced.
         TimeSource::formatBrasilia(resetEpoch, resetText, sizeof(resetText));
      }
   }

   Serial.printf("[%lu] OTA VER: auth=1 http=%d ratelimit=%s/%s reset=%s retry_after=%s\n", static_cast<unsigned long>(millis()), status,
                 headerLimit.isEmpty() ? "-" : headerLimit.c_str(), headerRemaining.isEmpty() ? "-" : headerRemaining.c_str(), resetText,
                 headerRetryAfter.isEmpty() ? "-" : headerRetryAfter.c_str());

   if (status == HTTP_CODE_OK) {
      // Read the body STRAIGHT from the HTTP stream instead of getString(): that call pre-allocated
      // Content-Length + 1 in ONE contiguous block and returned an empty String when the allocation
      // failed (observed: Content-Length 3296 against a 1776-byte largest block). BodyStream below
      // never buffers the body and enforces OTA_VERSION_BODY_MAX WHILE reading.

      // Diagnostic-only, BEFORE the read: declared size, framing, effective cap and heap state. No
      // token, no Authorization, no URL, no body content is ever printed.
      const uint32_t preFree = ESP.getFreeHeap();
      const uint32_t preBlock = ESP.getMaxFreeBlockSize();
      const int declared = http.getSize(); // Content-Length, or -1 when the reply carries none

      String teHeader;

      {
         const String clHeader = http.header(HDR_CONTENT_LENGTH);
         teHeader = http.header(HDR_TRANSFER_ENCODING);
         const String connHeader = http.header(HDR_CONNECTION);
         const size_t cap = OtaBody::effectiveCap(OTA_VERSION_BODY_MAX, declared);

         Serial.printf("[%lu] OTA VER: pre-stream size=%d cl=\"%s\" te=\"%s\" conn=\"%s\" cap=%u free=%u maxblock=%u\n",
                       static_cast<unsigned long>(millis()), declared, clHeader.isEmpty() ? "-" : clHeader.c_str(),
                       teHeader.isEmpty() ? "-" : teHeader.c_str(), connHeader.isEmpty() ? "-" : connHeader.c_str(), static_cast<unsigned>(cap),
                       static_cast<unsigned>(preFree), static_cast<unsigned>(preBlock));
      }

      const bool chunked = teHeader.equalsIgnoreCase("chunked");
      WiFiClient *rawStream = http.getStreamPtr();

      // Guard: this check runs with Telegram AND ThingsBoard connected, so the heap can be VERY tight
      // (observed at this exact point: free=2744, maxblock=2368). ArduinoJson stores parsed strings
      // inside its document pool, and a failed pool allocation makes it write through a null pointer,
      // which PANICS the core. A decoded backtrace of that panic put the fault inside
      // JsonDeserializer::parseQuotedString reached from BodyStream, with excvaddr=0 (a null store in
      // a ROM memcpy). Never start the parse unless the two pools plus the parser working set clearly
      // fit; otherwise report it and leave the update for a moment when the heap allows it.
      constexpr size_t OTA_VER_PARSE_MIN_FREE = 3072; // doc(1024) + filter(512) + parser working set + margin
      constexpr size_t OTA_VER_PARSE_MIN_BLOCK = 1280; // a single contiguous doc(1024) must be possible

      if (ESP.getFreeHeap() < OTA_VER_PARSE_MIN_FREE || ESP.getMaxFreeBlockSize() < OTA_VER_PARSE_MIN_BLOCK) {
         Serial.printf("[%lu] OTA VER: heap insuficiente (free=%u maxblock=%u); versao remota nao verificada\n", static_cast<unsigned long>(millis()),
                       static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxFreeBlockSize()));
         http.end();
         client.stop();
         return VersionStatus::Unknown;
      }

      // The filter keeps only the fields the check needs: tag_name and each asset's name/url. The
      // release notes, the asset bodies and everything else are skipped while parsing, so the
      // document stays tiny instead of holding the whole JSON.
      DynamicJsonDocument filter(512);
      filter["tag_name"] = true;
      filter["assets"][0]["name"] = true;
      filter["assets"][0]["url"] = true;

      DynamicJsonDocument doc(1024);

      DeserializationError jsonErr = DeserializationError::Ok;
      OtaBody::Outcome outcome = OtaBody::Outcome::StreamError;

      if (rawStream != nullptr) {
         // The wait is bounded by the SAME timeout configured for this HTTPS query: the BearSSL byte
         // read is non-blocking, so this deadline turns a momentary gap into a wait and a real stall
         // into an explicit Timeout. Stream::getTimeout() exists in this core (Stream.h:69), but
         // HTTPClient::connect() re-applies its own timeout to the client, so the configured constant
         // is passed explicitly instead of trusting the inherited value.
         BodyStream stream(*rawStream, chunked, declared, OTA_VERSION_BODY_MAX, OTA_VERSION_TIMEOUT_MS);

         jsonErr = deserializeJson(doc, stream, DeserializationOption::Filter(filter));

         // Consume the whole body so a truncated reply is never accepted as success. It is bounded by
         // Content-Length (or by the final chunk), so a healthy reply never waits here.
         const bool bounded = (declared > 0) || chunked;

         if (bounded && !stream.exceeded()) {
            while (stream.read() >= 0) {
               // discard: only completeness matters at this point
            }
         }

         bodyLength = stream.delivered();

         const bool bodyComplete = bounded ? stream.done() : true; // unbounded: trust the parser

         outcome = OtaBody::classify(bodyLength, stream.exceeded(), jsonErr == DeserializationError::Ok, jsonErr == DeserializationError::NoMemory,
                                     jsonErr == DeserializationError::IncompleteInput, bodyComplete);

         Serial.printf("[%lu] OTA VER: pos-stream outcome=%s bytes=%u chunked=%d done=%d exceeded=%d malformed=%d stop=%s tls_connected=%d "
                       "tls_avail=%d free=%u maxblock=%u\n",
                       static_cast<unsigned long>(millis()), OtaBody::name(outcome), static_cast<unsigned>(bodyLength), chunked ? 1 : 0,
                       stream.done() ? 1 : 0, stream.exceeded() ? 1 : 0, stream.malformed() ? 1 : 0, BodyStream::stopName(stream.stop()),
                       rawStream->connected() ? 1 : 0, rawStream->available(), static_cast<unsigned>(ESP.getFreeHeap()),
                       static_cast<unsigned>(ESP.getMaxFreeBlockSize()));
      } else {
         Serial.printf("[%lu] OTA VER: pos-stream outcome=%s (sem stream HTTP)\n", static_cast<unsigned long>(millis()), OtaBody::name(outcome));
      }

      if (outcome != OtaBody::Outcome::Ok) {
         Serial.printf("OTA VER: corpo inesperado (%u bytes) outcome=%s err=%s\n", static_cast<unsigned>(bodyLength), OtaBody::name(outcome),
                       jsonErr.c_str());
      } else {
         const char *tag = doc["tag_name"];

         Version installed = {{0, 0, 0}};
         Version remote = {{0, 0, 0}};

         if (tag == nullptr || tag[0] == '\0') {
            Serial.println("OTA VER: tag_name ausente ou vazio");
         } else if (!parseVersion(FIRMWARE_VERSION, installed)) {
            // Firmware configuration error, never a network one: do not update on top of it.
            Serial.printf("OTA VER: FIRMWARE_VERSION invalida (\"%s\")\n", FIRMWARE_VERSION);
         } else if (!parseVersion(tag, remote)) {
            Serial.printf("OTA VER: tag_name invalido (\"%.32s\")\n", tag);
         } else {
            remoteVersion = String(remote.parts[0]) + "." + remote.parts[1] + "." + remote.parts[2];
            const bool newer = compareVersions(remote, installed) > 0;
            result = newer ? VersionStatus::UpdateAvailable : VersionStatus::UpToDate;

            if (newer) {
               // Resolve the STABLE asset endpoint NOW, from the SAME query. An empty assetUrl
               // means the release has no Monitora_DG.bin asset (or it is ambiguous): the caller
               // then aborts the update explicitly.
               resolveAssetUrl(doc["assets"].as<JsonArray>(), assetUrl);
            }
         }
      }

   } else if (status == 403 || status == 429) {
      // GitHub's primary (403) and secondary (429) rate limits. Nothing is retried: the /ota request
      // is reported as not verified and abandoned until the user sends /ota again.
      Serial.printf("[%lu] OTA VER: rate limit do GitHub http=%d; sem retry, versao remota nao verificada\n",
                    static_cast<unsigned long>(millis()), status);
   } else if (status > 0) {
      // Any other definitive HTTP reply (401 token invalido, 404, 5xx, ...).
      Serial.printf("[%lu] OTA VER: resposta HTTP inesperada http=%d; versao remota nao verificada\n", static_cast<unsigned long>(millis()), status);
   } else {
      // Negative code: no HTTP reply at all (connect/TLS failure; a read timeout is
      // HTTPC_ERROR_READ_TIMEOUT = -11).
      Serial.printf("[%lu] OTA VER: falha de transporte http=%d (connect/TLS/timeout); versao remota nao verificada\n",
                    static_cast<unsigned long>(millis()), status);
   }

   http.end();
   client.stop();

   Serial.printf("[%lu] OTA VER: http=%d body=%u mfln=%d free=%u maxblock=%u instalada=%s remota=%s resultado=%s asset=%s\n",
                 static_cast<unsigned long>(millis()), status, static_cast<unsigned>(bodyLength), mfln, static_cast<unsigned>(ESP.getFreeHeap()),
                 static_cast<unsigned>(ESP.getMaxFreeBlockSize()), FIRMWARE_VERSION, remoteVersion.isEmpty() ? "-" : remoteVersion.c_str(),
                 versionStatusName(result), assetUrl.isEmpty() ? "-" : assetUrl.c_str());

   return result;
}

bool Ota::run(const char *assetUrl) {
   // ---- MECANISMO A (restaurado de f1f16a2) -------------------------------------------------------
   // Download por ESPhttpUpdate.update(client, OTA_FIRMWARE_URL): URL FIXA (constante em secrets.h,
   // host github.com /releases/...) e cliente TLS nos BUFFERS DEFAULT do core (16384 -> iobuf
   // 16709 B contiguos). O parametro `assetUrl` (endpoint da API do asset resolvido por
   // checkVersion) e IGNORADO DE PROPOSITO: a consulta autenticada continua produzindo a versao e o
   // endpoint, mas o download volta ao endereco fixo. Nada mais do fluxo foi alterado.
   (void)assetUrl;

   if (WiFi.status() != WL_CONNECTED) {
      return false;
   }

   logOtaMem("pre-cliente");

   WiFiClientSecure client;
   client.setInsecure();
   // SEM setBufferSizes(): mantem o DEFAULT do core (16384 + 325 = 16709 B contiguos) - o unico
   // perfil que comporta registros de um peer que nao negocia MFLN (o CDN do GitHub).

   // GitHub nao serve o asset direto: /releases/latest/download/... responde 302 (github.com ->
   // .../download/<tag>/... -> release-assets.githubusercontent.com) e o ESPhttpUpdate NAO segue
   // redirecionamentos por padrao. STRICT e suficiente (302 + GET).
   ESPhttpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

   // Complementary heap guard: a alocacao do iobuf de 16709 B e do contexto do handshake e THROWING
   // neste core (-fno-exceptions -> PANIC), entao abortar antes e preferivel a arriscar a falha.
   const uint32_t maxBlock = ESP.getMaxFreeBlockSize();
   if (maxBlock < OTA_TLS_MIN_BLOCK) {
      Serial.printf("[%lu] OTA: heap insuficiente (maxblock=%u < %u); atualizacao nao iniciada\n", static_cast<unsigned long>(millis()),
                    static_cast<unsigned>(maxBlock), static_cast<unsigned>(OTA_TLS_MIN_BLOCK));
      client.stop();
      return false;
   }

   Serial.printf("[%lu] OTA: mecanismo A - URL fixa host=%s free=%u maxblock=%u\n", static_cast<unsigned long>(millis()),
                 urlHost(String(OTA_FIRMWARE_URL)).c_str(), static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(maxBlock));

   logOtaMem("pre-update"); // (3) imediatamente antes de ESPhttpUpdate.update()

   stackThunkDiag("ota:pre-update"); // (5) imediatamente antes de ESPhttpUpdate.update()

   // --- Diagnostic instrumentation (inalterada; observadores read-only) ----------------------------
   g_otaClient = &client;
   g_otaStartMs = millis();
   g_otaLastLogged = 0;

   ESPhttpUpdate.onStart([]() {
      Serial.printf("[%lu] OTA: corpo iniciado (HTTP 200 aceito); mfln=%d free=%u maxblock=%u\n", static_cast<unsigned long>(millis() - g_otaStartMs),
                    g_otaClient ? g_otaClient->getMFLNStatus() : -1, static_cast<unsigned>(ESP.getFreeHeap()),
                    static_cast<unsigned>(ESP.getMaxFreeBlockSize()));
   });

   ESPhttpUpdate.onProgress([](int current, int total) {
      if (current == 0 || current >= static_cast<int>(g_otaLastLogged + 16384u) || current == total) {
         Serial.printf("[%lu] OTA: progresso %d/%d bytes\n", static_cast<unsigned long>(millis() - g_otaStartMs), current, total);
         g_otaLastLogged = static_cast<uint32_t>(current);
      }
   });

   ESPhttpUpdate.onEnd([]() {
      Serial.printf("[%lu] OTA: transferencia concluida (%u bytes)\n", static_cast<unsigned long>(millis() - g_otaStartMs),
                    static_cast<unsigned>(Update.progress()));
   });

   Update.onError([](int err) {
      char sslMsg[96] = {0};
      const int sslCode = g_otaClient ? g_otaClient->getLastSSLError(sslMsg, sizeof(sslMsg)) : 0;
      Serial.printf("[%lu] OTA: update_error=%d progresso=%u bytes\n", static_cast<unsigned long>(millis() - g_otaStartMs), err,
                    static_cast<unsigned>(Update.progress()));
      if (sslCode != 0) {
         Serial.printf("[%lu] OTA: BearSSL ERRO codigo=%d \"%s\"\n", static_cast<unsigned long>(millis() - g_otaStartMs), sslCode, sslMsg);
      } else {
         Serial.printf("[%lu] OTA: BearSSL sem erro TLS (codigo 0)\n", static_cast<unsigned long>(millis() - g_otaStartMs));
      }
   });
   // --- end diagnostic instrumentation --------------------------------------------------------------

   // handleUpdate() (chamado por update()) encerra o HTTPClient interno em todos os caminhos; o
   // `client` que passamos preserva o perfil TLS (insecure, buffers default).
   const t_httpUpdate_return result = ESPhttpUpdate.update(client, OTA_FIRMWARE_URL);

   // Captura passiva do erro TLS da PRIMEIRA tentativa, ANTES de client.stop(): stop() chama
   // _freeSSL() e zera o engine BearSSL, tornando getLastSSLError() inútil depois deste ponto.
   // Um código 0 NÃO significa "sem problema TLS": DNS, TCP e timeout/interrupção de transporte no
   // handshake também retornam 0. -1000 = falha de alocação de memória no mecanismo TLS.
   if (result == HTTP_UPDATE_FAILED) {
      char firstSslMsg[128] = {0};
      const int firstSslCode = client.getLastSSLError(firstSslMsg, sizeof(firstSslMsg));
      Serial.printf("[%lu] OTA: TLS PRIMEIRA tentativa (pos-update/pre-stop) ssl_code=%d \"%s\"\n",
                    static_cast<unsigned long>(millis()), firstSslCode, firstSslMsg);
   }

   client.stop();
   g_otaClient = nullptr;

   logOtaMem("pos-update"); // (4) depois do retorno da atualizacao (sucesso ou falha)

   switch (result) {
      case HTTP_UPDATE_FAILED:
         Serial.printf("OTA falhou: (%d) %s\n", ESPhttpUpdate.getLastError(), ESPhttpUpdate.getLastErrorString().c_str());
         return false;

      case HTTP_UPDATE_NO_UPDATES:
         Serial.println("OTA: nenhuma atualizacao disponivel.");
         return false;

      case HTTP_UPDATE_OK:
         // Normally does not return: ESP8266HTTPUpdate reboots after success.
         Serial.println("OTA concluida.");
         return true;
   }

   return false;
}
