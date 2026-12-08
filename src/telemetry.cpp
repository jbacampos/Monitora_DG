#include "telemetry.h"

#include <ESP8266WiFi.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>

#include "config.h"
#include "credentials.h"
#include "heap_diag.h"

namespace {
   WiFiClientSecure tlsClient;
   PubSubClient mqtt(tlsClient);
   char payloadBuffer[256];
} // namespace

bool Telemetry::begin() {
   // Instrumentation round: the file-scope `tlsClient` global above is constructed during static
   // initialisation (before setup()), so its constructor is the prime suspect for the FIRST
   // stack_thunk_add_ref() (6200 B). This snapshot documents the thunk state already observed here.
   stackThunkDiag("telemetry:begin");

   tlsClient.setInsecure();
   tlsClient.setTimeout(1500);

   // BearSSL I/O buffers for the ThingsBoard TLS client. The firmware default is
   // setBufferSizes(16384, 512) -> 16709 B (in) + 597 B (out); the MQTT payloads
   // are tiny, so 4096 payload bytes (-> 4421 + 597 B) are enough and free the
   // large contiguous block the Telegram TLS client needs.
   tlsClient.setBufferSizes(4096, 512);

   mqtt.setServer(TB_HOST, TB_PORT);
   mqtt.setBufferSize(384);

   connected_ = false;
   lastMqttAttempt_ = 0;
   lastHeartbeat_ = 0;

   return true;
}


bool Telemetry::connectMqtt() {
   if (WiFi.status() != WL_CONNECTED) {
      return false;
   }

   // A blank selected token (TEST_MODE=true with TB_ACCESS_TOKEN_TEST not filled in yet) must
   // never open a session: an empty access token can only fail, and refusing explicitly makes the
   // missing credential obvious instead of looking like a transient network problem.
   if (ACTIVE_TB_ACCESS_TOKEN[0] == '\0') {
      return false;
   }

   const String clientId = String(DEVICE_ID) + "-" + String(ESP.getChipId(), HEX);

   if (mqtt.connect(clientId.c_str(), ACTIVE_TB_ACCESS_TOKEN, nullptr)) {
      connected_ = true;
      heapDiag("evento:mqtt-conectado");
      return true;
   }

   connected_ = false;
   heapDiag("evento:mqtt-falha");
   return false;
}

bool Telemetry::publish(const char *topic, const char *payload) {
   if (!connected_ || !mqtt.connected()) {
      connected_ = false;
      return false;
   }

   const bool ok = mqtt.publish(topic, payload, false);

   if (!ok) {
      connected_ = false;
   }

   return ok;
}

bool Telemetry::publishEvent(const PendingRecord &record) {
   const PowerState &s = record.power;

   // ThingsBoard historical telemetry uses the { "ts": ..., "values": {...} } form.
   // ts is the ORIGINAL event time (never the transmission time).
   //
   // A boot snapshot (rebootReason != NONE) additionally carries "reboot_reason": the NUMERIC
   // code of the reboot reason (see RebootReason in types.h). Ordinary transitions keep the
   // exact previous payload (no reboot_reason key). The Portuguese text is only for Telegram.
   char reasonField[32] = "";

   if (record.rebootReason != REBOOT_REASON_NONE) {
      snprintf(reasonField, sizeof(reasonField), ",\"%s\":%u", KEY_REBOOT_REASON, static_cast<unsigned>(record.rebootReason));
   }

   if (record.timestamp.kind == TsKind::Epoch) {
      // value * 1000 + subsecond: the millisecond fraction keeps events that happen inside the
      // same second in order (and with distinct ts values) in the ThingsBoard history.
      const unsigned long long ms = timestampEpochMilliseconds(record.timestamp);

      snprintf(payloadBuffer, sizeof(payloadBuffer), "{\"%s\":%llu,\"values\":{\"%s\":%d,\"%s\":%d,\"%s\":%d,\"%s\":%d%s}}", KEY_TS, ms, KEY_REDE_DISP,
               s.redeDisponivel ? 1 : 0, KEY_ALIM_REDE, s.alimentacaoRede ? 1 : 0, KEY_ALIM_OFFGRID, s.alimentacaoOffgrid ? 1 : 0, KEY_ALIM_GERADOR,
               s.alimentacaoGerador ? 1 : 0, reasonField);
   } else {
      // LostSession: the absolute time is unknown. Never fabricate an epoch.
      snprintf(payloadBuffer, sizeof(payloadBuffer), "{\"%s\":true,\"values\":{\"%s\":%d,\"%s\":%d,\"%s\":%d,\"%s\":%d%s}}", KEY_TS_UNKNOWN, KEY_REDE_DISP,
               s.redeDisponivel ? 1 : 0, KEY_ALIM_REDE, s.alimentacaoRede ? 1 : 0, KEY_ALIM_OFFGRID, s.alimentacaoOffgrid ? 1 : 0, KEY_ALIM_GERADOR,
               s.alimentacaoGerador ? 1 : 0, reasonField);
   }

   return publish(TB_TELEMETRY_TOPIC, payloadBuffer);
}

void Telemetry::publishHeartbeat(uint32_t now, uint32_t lastAliveEpoch) {
   if ((now - lastHeartbeat_) < TB_HEARTBEAT_MS) {
      return;
   }

   lastHeartbeat_ = now;

   snprintf(payloadBuffer, sizeof(payloadBuffer), "{\"%s\":%lu,\"%s\":%lu,\"%s\":%d}", KEY_LAST_ALIVE, static_cast<unsigned long>(lastAliveEpoch), KEY_UPTIME,
            static_cast<unsigned long>(now / 1000UL), KEY_WIFI_RSSI, WiFi.RSSI());

   publish(TB_ATTRIBUTES_TOPIC, payloadBuffer);
}

void Telemetry::update(uint32_t now) {
   if (WiFi.status() != WL_CONNECTED) {
      connected_ = false;
      return;
   }

   if (!mqtt.connected()) {
      connected_ = false;

      if ((now - lastMqttAttempt_) >= MQTT_RECONNECT_MS) {
         lastMqttAttempt_ = now;

         const uint32_t tbStart = millis();

         Serial.printf("[%lu] TB: connect inicio\n", static_cast<unsigned long>(tbStart));

         const bool ok = connectMqtt();

         Serial.printf("[%lu] TB: connect fim ok=%d duracao=%lums\n", static_cast<unsigned long>(millis()), ok ? 1 : 0,
                       static_cast<unsigned long>(millis() - tbStart));
      }

      return;
   }

   connected_ = true;
   mqtt.loop();
}

void Telemetry::closeConnection() {
   // Releases BOTH the MQTT session and the BearSSL buffers/context of the ThingsBoard TLS client:
   // WiFiClientSecureCtx::stop() calls _freeSSL() (WiFiClientSecureBearSSL.cpp:202), returning the
   // RX/TX buffers (~5018 B with 4096/512) and the SSL context to the heap. update() reconnects on
   // its own, so this is a safe, temporary release - used before the OTA version check, whose TLS
   // handshake + ArduinoJson parse need the room (with ThingsBoard up the free heap fell to ~2744 B
   // and the parser then stored through a null pointer -> Exception 29 / reboot).
   mqtt.disconnect();
   tlsClient.stop();
   connected_ = false;
   lastMqttAttempt_ = 0; // let the next update() reconnect immediately

   Serial.printf("[%lu] TB: conexao TLS liberada (heap=%u maxblock=%u)\n", static_cast<unsigned long>(millis()),
                 static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxFreeBlockSize()));
}