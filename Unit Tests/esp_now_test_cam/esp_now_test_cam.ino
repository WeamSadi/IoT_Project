/*
 * ESP-NOW link test — ESP32-CAM side (RESPONDER)
 * -----------------------------------------------
 * Pair with: esp_now_test_devkit.ino running on the ESP32 DevKit (INITIATOR).
 *
 * The CAM just listens and answers:
 *   HELLO -> HELLO_ACK   (lets the DevKit find this board's MAC)
 *   PING  -> PONG        (echoes sequence number, timestamp and text back)
 *   TEXT  -> TEXT_ACK    (prints the message, blinks the red LED)
 *
 * Board: "ESP32 Dev Module" (same as for the photo test) or "AI Thinker ESP32-CAM".
 * No external libraries. Serial Monitor 115200.
 *
 * Upload this to the ESP32-CAM FIRST, leave it powered, then run the DevKit sketch.
 * The red LED on the back of the CAM (GPIO33) blinks on every message received.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

const uint8_t CHANNEL  = 1;    // must match the DevKit sketch
const int     LED_PIN  = 33;   // ESP32-CAM red LED, active LOW

// Message format shared with esp_now_test_devkit.ino (must be identical).
const uint32_t MAGIC = 0x49435354;   // "ICST"
enum : uint8_t { T_HELLO = 1, T_HELLO_ACK = 2, T_PING = 3, T_PONG = 4, T_TEXT = 5, T_TEXT_ACK = 6 };

struct __attribute__((packed)) Msg {
  uint32_t magic;
  uint8_t  type;
  uint32_t seq;
  uint32_t t0;
  char     text[40];
};

// Small queue so replies are sent from loop(), not from inside the callback.
const int QLEN = 8;
Msg      q[QLEN];
uint8_t  qMac[QLEN][6];
volatile int qHead = 0, qTail = 0;

uint32_t pings = 0, hellos = 0, texts = 0;
uint32_t ledOffAt = 0;

// ---------------------------------------------------------------
String macStr(const uint8_t *m) {
  char s[18];
  snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(s);
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len != sizeof(Msg)) return;
  int next = (qHead + 1) % QLEN;
  if (next == qTail) return;                 // queue full, drop
  memcpy(&q[qHead], data, sizeof(Msg));
  if (q[qHead].magic != MAGIC) return;
  memcpy(qMac[qHead], info->src_addr, 6);
  qHead = next;
}

bool addPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return true;
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.channel = CHANNEL;
  p.ifidx   = WIFI_IF_STA;
  p.encrypt = false;
  return esp_now_add_peer(&p) == ESP_OK;
}

void reply(const uint8_t *mac, const Msg &in, uint8_t type, const char *text) {
  Msg m = in;                                // keeps seq and t0
  m.type = type;
  if (text) { memset(m.text, 0, sizeof(m.text)); strncpy(m.text, text, sizeof(m.text) - 1); }
  esp_now_send(mac, (const uint8_t *)&m, sizeof(m));
}

void blink() {
  digitalWrite(LED_PIN, LOW);                // on
  ledOffAt = millis() + 40;
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);               // off

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE);

  Serial.println("\nESP-NOW test - ESP32-CAM (responder)");
  if (esp_now_init() != ESP_OK) {
    Serial.println("[FAIL] ESP-NOW start: esp_now_init failed");
    return;
  }
  esp_now_register_recv_cb(onRecv);

  uint8_t mac[6];
  esp_wifi_get_mac(WIFI_IF_STA, mac);
  Serial.printf("[PASS] ESP-NOW start: listening. This board (CAM) MAC: %s  channel %d\n",
                macStr(mac).c_str(), CHANNEL);
  Serial.println("Waiting for the DevKit...");
}

void loop() {
  while (qTail != qHead) {
    Msg m = q[qTail];
    uint8_t mac[6];
    memcpy(mac, qMac[qTail], 6);
    qTail = (qTail + 1) % QLEN;

    addPeer(mac);
    blink();
    switch (m.type) {
      case T_HELLO:
        hellos++;
        reply(mac, m, T_HELLO_ACK, "HELLO_ACK from CAM");
        Serial.printf("HELLO from %s -> answered\n", macStr(mac).c_str());
        break;
      case T_PING:
        pings++;
        reply(mac, m, T_PONG, nullptr);      // echo text unchanged
        if (pings % 25 == 0) Serial.printf("  %u PINGs answered\n", (unsigned)pings);
        break;
      case T_TEXT:
        texts++;
        Serial.printf("MESSAGE #%u from DevKit: '%s'\n", (unsigned)m.seq, m.text);
        reply(mac, m, T_TEXT_ACK, (String("got: ") + m.text).c_str());
        break;
    }
  }
  if (ledOffAt && millis() > ledOffAt) { digitalWrite(LED_PIN, HIGH); ledOffAt = 0; }
}
