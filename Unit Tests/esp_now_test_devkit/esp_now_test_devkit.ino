/*
 * ESP-NOW link test — ESP32 DevKit side (INITIATOR)
 * --------------------------------------------------
 * Pair with: esp_now_test_cam.ino running on the ESP32-CAM (RESPONDER).
 *
 * ESP-NOW = direct ESP32-to-ESP32 radio link. No router, no Wi-Fi network,
 * no internet needed (works anywhere, including on ICST).
 *
 * What it tests:
 *   1. ESP-NOW start     - radio + ESP-NOW stack initialised
 *   2. Discover peer     - broadcasts HELLO, the CAM answers, its MAC is learned
 *   3. Ping x100         - 100 unicast PING messages, each must come back as PONG
 *                          with the same sequence number (delivery %, order)
 *   4. Payload integrity - the text inside each PONG must match what was sent
 *   5. Round-trip time   - average / max time from send to reply
 *
 * Board: ESP32 Dev Module. No external libraries. Serial Monitor 115200, "Newline".
 *
 * Commands:
 *   t          - run the full test
 *   m <text>   - send a text message to the CAM (e.g. "m PUZZLE_SOLVED")
 */

#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

const uint8_t  CHANNEL     = 1;      // both boards must use the same channel
const int      PING_COUNT  = 100;
const uint32_t PING_TIMEOUT_MS = 200;
const float    MIN_DELIVERY_PCT = 95.0;

// Message format shared with esp_now_test_cam.ino (must be identical).
const uint32_t MAGIC = 0x49435354;   // "ICST"
enum : uint8_t { T_HELLO = 1, T_HELLO_ACK = 2, T_PING = 3, T_PONG = 4, T_TEXT = 5, T_TEXT_ACK = 6 };

struct __attribute__((packed)) Msg {
  uint32_t magic;
  uint8_t  type;
  uint32_t seq;
  uint32_t t0;          // sender's millis() / micros() when sent
  char     text[40];
};

const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
uint8_t peerMac[6];
bool    havePeer = false;

// Filled by the receive callback (runs in the Wi-Fi task), read in loop.
volatile bool rxFlag = false;
Msg      rxMsg;
uint8_t  rxMac[6];

int passCnt, failCnt;

// ---------------------------------------------------------------
String macStr(const uint8_t *m) {
  char s[18];
  snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return String(s);
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len != sizeof(Msg)) return;
  Msg m;
  memcpy(&m, data, sizeof(m));
  if (m.magic != MAGIC) return;
  memcpy(rxMac, info->src_addr, 6);
  rxMsg = m;
  rxFlag = true;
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

bool sendMsg(const uint8_t *mac, uint8_t type, uint32_t seq, uint32_t t0, const char *text) {
  Msg m = {};
  m.magic = MAGIC;
  m.type  = type;
  m.seq   = seq;
  m.t0    = t0;
  strncpy(m.text, text, sizeof(m.text) - 1);
  return esp_now_send(mac, (const uint8_t *)&m, sizeof(m)) == ESP_OK;
}

// Wait for a message of a given type (and seq, if seq != UINT32_MAX).
bool waitFor(uint8_t type, uint32_t seq, uint32_t timeoutMs, Msg &out) {
  uint32_t t = millis();
  while (millis() - t < timeoutMs) {
    if (rxFlag) {
      Msg m = rxMsg;
      rxFlag = false;
      if (m.type == type && (seq == UINT32_MAX || m.seq == seq)) { out = m; return true; }
    }
    delayMicroseconds(200);
  }
  return false;
}

void report(const char *name, bool pass, const String &detail) {
  Serial.printf("[%s] %-18s %s\n", pass ? "PASS" : "FAIL", name, detail.c_str());
  if (pass) passCnt++; else failCnt++;
}

// ---------------------------------------------------------------
bool startEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) return false;
  esp_now_register_recv_cb(onRecv);
  return addPeer(BROADCAST);
}

bool discover() {
  Serial.println("      ...looking for the ESP32-CAM (make sure it is powered and running esp_now_test_cam)...");
  uint32_t t = millis();
  uint32_t n = 0;
  while (millis() - t < 10000) {
    sendMsg(BROADCAST, T_HELLO, n++, millis(), "HELLO from DevKit");
    Msg m;
    if (waitFor(T_HELLO_ACK, UINT32_MAX, 300, m)) {
      memcpy(peerMac, rxMac, 6);
      havePeer = addPeer(peerMac);
      return havePeer;
    }
  }
  return false;
}

void runTest() {
  passCnt = failCnt = 0;
  Serial.println("\n========== ESP-NOW link test (DevKit -> CAM) ==========");

  uint8_t myMac[6];
  esp_wifi_get_mac(WIFI_IF_STA, myMac);
  Serial.printf("This board (DevKit) MAC: %s   channel %d\n", macStr(myMac).c_str(), CHANNEL);

  // 2. Discover
  bool found = havePeer || discover();
  report("Discover peer", found,
         found ? String("ESP32-CAM found at ") + macStr(peerMac)
               : String("no answer in 10 s: is the CAM running esp_now_test_cam.ino and powered?"));
  if (!found) goto done;

  {
    // 3-5. Ping test
    Serial.printf("      ...sending %d PINGs...\n", PING_COUNT);
    int ok = 0, lost = 0, corrupt = 0, sendErr = 0;
    uint32_t rttSum = 0, rttMax = 0, rttMin = UINT32_MAX;
    char text[40];
    rxFlag = false;

    for (int i = 0; i < PING_COUNT; i++) {
      snprintf(text, sizeof(text), "PING #%d payload check", i);
      uint32_t t0 = micros();
      if (!sendMsg(peerMac, T_PING, i, t0, text)) { sendErr++; lost++; delay(5); continue; }
      Msg m;
      if (waitFor(T_PONG, i, PING_TIMEOUT_MS, m)) {
        uint32_t rtt = micros() - t0;
        if (strncmp(m.text, text, sizeof(text)) != 0 || m.t0 != t0) corrupt++;
        else ok++;
        rttSum += rtt;
        if (rtt > rttMax) rttMax = rtt;
        if (rtt < rttMin) rttMin = rtt;
      } else {
        lost++;
      }
      delay(10);
    }
    int answered = ok + corrupt;
    float pct = 100.0f * answered / PING_COUNT;

    report("Ping delivery", pct >= MIN_DELIVERY_PCT,
           String(answered) + "/" + String(PING_COUNT) + " replies (" + String(pct, 1) + "%), " +
           String(lost) + " lost" + (sendErr ? String(", ") + String(sendErr) + " send errors" : String("")));
    report("Payload integrity", answered > 0 && corrupt == 0,
           String(corrupt) + " corrupted / mismatched replies");
    if (answered > 0) {
      float avgMs = rttSum / 1000.0f / answered;
      report("Round-trip time", avgMs < 50,
             String("avg ") + String(avgMs, 2) + " ms, min " + String(rttMin / 1000.0f, 2) +
             " ms, max " + String(rttMax / 1000.0f, 2) + " ms");
    } else {
      report("Round-trip time", false, "no replies");
    }
  }

done:
  Serial.println("--------------------------------------------------------");
  Serial.printf("%d pass, %d fail\n", passCnt, failCnt);
  Serial.printf("RESULT: %s\n", failCnt == 0 ? "*** PASS ***" : "*** FAIL ***");
  Serial.println("========================================================\n");
}

void sendText(const String &txt) {
  if (!havePeer && !discover()) { Serial.println("CAM not found."); return; }
  static uint32_t seq = 1000;
  seq++;
  if (!sendMsg(peerMac, T_TEXT, seq, millis(), txt.c_str())) { Serial.println("send failed"); return; }
  Msg m;
  if (waitFor(T_TEXT_ACK, seq, 500, m))
    Serial.printf("Sent '%s' (#%u) -> CAM confirmed: '%s'\n", txt.c_str(), (unsigned)seq, m.text);
  else
    Serial.printf("Sent '%s' (#%u) -> no confirmation from CAM\n", txt.c_str(), (unsigned)seq);
}

void printMenu() {
  Serial.println("Commands: t = run test, m <text> = send message (e.g. m PUZZLE_SOLVED)");
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nESP-NOW test - DevKit (initiator)");
  passCnt = failCnt = 0;
  bool ok = startEspNow();
  Serial.printf("[%s] %-18s %s\n", ok ? "PASS" : "FAIL", "ESP-NOW start", ok ? "initialised" : "esp_now_init failed");
  printMenu();
  if (ok) runTest();
  printMenu();
}

void loop() {
  if (!Serial.available()) return;
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (line.length() == 0) return;
  char c = line[0];
  if (c == 't' || c == 'T') runTest();
  else if ((c == 'm' || c == 'M') && line.length() > 2) sendText(line.substring(2));
  else { printMenu(); return; }
  printMenu();
}
