/*
 * ESP32 + INMP441: record a clip and listen to it in the browser
 * ---------------------------------------------------------------
 * Records a few seconds of audio into RAM, then serves it as a WAV file
 * on a small web page with a player and a download link.
 *
 * Wiring (same as esp32_mic_test):
 *   VDD -> 3V3   GND -> GND   L/R -> GND
 *   SCK -> D18   WS  -> D19   SD  -> D23
 *
 * Board: ESP32 Dev Module, esp32 by Espressif 3.x. No external libraries.
 *
 * How to use:
 *   1. Upload. The ESP32 creates its own Wi-Fi network "ESP32-Mic" (pass esp32mic123).
 *   2. Connect the laptop to "ESP32-Mic" (no internet while connected - that's normal).
 *   3. Open http://192.168.4.1/
 *   4. Click "Record", talk, then press play.
 *   Serial commands: r = record (default length), i = print IP again
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include "driver/i2s_std.h"

// ---------- Wi-Fi: the ESP32 creates its OWN network (access point) ----------
// Connect the laptop to this network, then open http://192.168.4.1/
const char* AP_SSID = "ESP32-Mic";
const char* AP_PASS = "esp32mic123";   // min 8 chars; "" for an open network

// ---------- Pins ----------
const int PIN_SCK = 18;
const int PIN_WS  = 19;
const int PIN_SD  = 23;

// ---------- Audio ----------
const uint32_t SAMPLE_RATE    = 16000;      // 16 kHz, 16-bit mono = 32 KB per second
const int      DEFAULT_SECS   = 5;
const int      MAX_SECS       = 10;
const size_t   CHUNK_SAMPLES  = 8000;       // 0.5 s per RAM chunk (16 KB)
const size_t   HEAP_RESERVE   = 60000;      // keep this much RAM free for Wi-Fi/web
const int      MAX_CHUNKS     = MAX_SECS * SAMPLE_RATE / CHUNK_SAMPLES;
const float    TARGET_PEAK    = 0.7f;       // normalise loudest point to 70% full scale
const float    MAX_GAIN       = 40.0f;      // don't boost pure noise more than this

// ---------- Recording storage (chunked so we don't need one huge block) ----------
int16_t* chunks[MAX_CHUNKS] = {nullptr};
int      numChunks = 0;
size_t   recSamples = 0;
float    lastGain = 1.0f;
int      recCount = 0;

i2s_chan_handle_t rx = NULL;
WebServer server(80);

// ---------------------------------------------------------------
bool micBegin() {
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chanCfg.dma_frame_num = 512;
  chanCfg.dma_desc_num  = 8;
  if (i2s_new_channel(&chanCfg, NULL, &rx) != ESP_OK) return false;

  i2s_std_config_t cfg = {
    .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED,
      .bclk = (gpio_num_t)PIN_SCK,
      .ws   = (gpio_num_t)PIN_WS,
      .dout = I2S_GPIO_UNUSED,
      .din  = (gpio_num_t)PIN_SD,
      .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
    },
  };
  cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
  if (i2s_channel_init_std_mode(rx, &cfg) != ESP_OK) return false;
  return i2s_channel_enable(rx) == ESP_OK;
}

void freeRecording() {
  for (int i = 0; i < numChunks; i++) { free(chunks[i]); chunks[i] = nullptr; }
  numChunks = 0;
  recSamples = 0;
}

inline int16_t& sampleAt(size_t i) {
  return chunks[i / CHUNK_SAMPLES][i % CHUNK_SAMPLES];
}

// Records up to 'secs' seconds. Returns the seconds actually recorded.
float recordClip(int secs) {
  secs = constrain(secs, 1, MAX_SECS);
  freeRecording();

  // Grab RAM in 16 KB chunks while keeping a reserve for Wi-Fi.
  int want = (secs * SAMPLE_RATE + CHUNK_SAMPLES - 1) / CHUNK_SAMPLES;
  while (numChunks < want && ESP.getFreeHeap() > HEAP_RESERVE + CHUNK_SAMPLES * 2) {
    int16_t* p = (int16_t*)malloc(CHUNK_SAMPLES * sizeof(int16_t));
    if (!p) break;
    chunks[numChunks++] = p;
  }
  if (numChunks == 0) { Serial.println("Not enough RAM to record."); return 0; }
  size_t total = numChunks * CHUNK_SAMPLES;
  if (numChunks < want)
    Serial.printf("RAM limit: recording %.1f s instead of %d s\n", total / (float)SAMPLE_RATE, secs);

  // Drop stale audio sitting in the DMA buffers.
  static int32_t raw[256];
  size_t got;
  for (int i = 0; i < 20; i++) i2s_channel_read(rx, raw, sizeof(raw), &got, 50);

  Serial.printf(">>> RECORDING %.1f s - talk now! <<<\n", total / (float)SAMPLE_RATE);

  // High-pass filter (removes the mic's DC offset), then 24-bit -> 16-bit with 8x headroom gain.
  float xPrev = 0, yPrev = 0;
  size_t n = 0;
  while (n < total) {
    if (i2s_channel_read(rx, raw, sizeof(raw), &got, 200) != ESP_OK) break;
    int cnt = got / sizeof(int32_t);
    for (int i = 0; i < cnt && n < total; i++) {
      float x = (float)(raw[i] >> 8);          // 24-bit sample
      float y = x - xPrev + 0.995f * yPrev;    // DC blocker
      xPrev = x; yPrev = y;
      float s = y / 32.0f;                     // 24-bit -> 16-bit is /256; /32 = 8x boost
      if (s > 32767) s = 32767;
      if (s < -32768) s = -32768;
      sampleAt(n++) = (int16_t)s;
    }
  }
  recSamples = n;

  // Normalise so quiet speech is audible.
  int peak = 1;
  for (size_t i = 0; i < recSamples; i++) { int a = abs(sampleAt(i)); if (a > peak) peak = a; }
  lastGain = constrain(TARGET_PEAK * 32767.0f / peak, 1.0f, MAX_GAIN);
  for (size_t i = 0; i < recSamples; i++) {
    float v = sampleAt(i) * lastGain;
    sampleAt(i) = (int16_t)constrain(v, -32768.0f, 32767.0f);
  }

  recCount++;
  float secsDone = recSamples / (float)SAMPLE_RATE;
  Serial.printf("Done: %.1f s recorded, peak %d, gain x%.1f\n", secsDone, peak, lastGain);
  if (peak < 50) Serial.println("Warning: almost silent - check the mic wiring (run esp32_mic_test).");
  Serial.printf("Listen: http://%s/  (refresh the page)\n", WiFi.softAPIP().toString().c_str());
  return secsDone;
}

// ---------------------------------------------------------------
void writeLE32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
void writeLE16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

void handleWav() {
  if (recSamples == 0) { server.send(404, "text/plain", "No recording yet"); return; }
  uint32_t dataBytes = recSamples * 2;
  uint8_t h[44];
  memcpy(h, "RIFF", 4);  writeLE32(h + 4, 36 + dataBytes);
  memcpy(h + 8, "WAVEfmt ", 8);
  writeLE32(h + 16, 16); writeLE16(h + 20, 1); writeLE16(h + 22, 1);
  writeLE32(h + 24, SAMPLE_RATE); writeLE32(h + 28, SAMPLE_RATE * 2);
  writeLE16(h + 32, 2); writeLE16(h + 34, 16);
  memcpy(h + 36, "data", 4); writeLE32(h + 40, dataBytes);

  server.setContentLength(44 + dataBytes);
  server.sendHeader("Content-Disposition", "inline; filename=\"recording.wav\"");
  server.send(200, "audio/wav", "");
  server.sendContent((const char*)h, 44);
  size_t left = recSamples;
  for (int c = 0; c < numChunks && left > 0; c++) {
    size_t n = left < CHUNK_SAMPLES ? left : CHUNK_SAMPLES;
    server.sendContent((const char*)chunks[c], n * 2);
    left -= n;
  }
}

void handleRoot() {
  String page =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 mic recorder</title>"
    "<style>body{font-family:sans-serif;max-width:480px;margin:30px auto;padding:0 12px}"
    "button{font-size:18px;padding:10px 18px;margin:4px}audio{width:100%;margin-top:14px}</style>"
    "</head><body><h2>ESP32 mic recorder</h2>"
    "<p>Click a button, then talk. The page reloads when recording is done.</p>"
    "<form action='/record'>"
    "<button name='s' value='3'>Record 3 s</button>"
    "<button name='s' value='5'>Record 5 s</button>"
    "<button name='s' value='10'>Record 10 s</button></form>";
  if (recSamples) {
    page += "<h3>Recording #" + String(recCount) + " (" + String(recSamples / (float)SAMPLE_RATE, 1) +
            " s, gain x" + String(lastGain, 1) + ")</h3>"
            "<audio controls autoplay src='/rec.wav?n=" + String(recCount) + "'></audio>"
            "<p><a href='/rec.wav' download='recording.wav'>Download WAV</a></p>";
  } else {
    page += "<p>No recording yet.</p>";
  }
  page += "</body></html>";
  server.send(200, "text/html", page);
}

void handleRecord() {
  int secs = server.hasArg("s") ? server.arg("s").toInt() : DEFAULT_SECS;
  recordClip(secs);
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "");
}

// ---------------------------------------------------------------
bool apOk = false;

void startAccessPoint() {
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  apOk = WiFi.softAP(AP_SSID, AP_PASS);
  if (apOk) {
    Serial.printf("Wi-Fi network created: '%s'  password: '%s'\n", AP_SSID, AP_PASS);
    Serial.printf("Connect the laptop to it, then open: http://%s/\n",
                  WiFi.softAPIP().toString().c_str());
  } else {
    Serial.println("Failed to create Wi-Fi network (password must be 8+ characters).");
  }
}

void printAddress() {
  if (apOk) Serial.printf("Network '%s' -> http://%s/\n", AP_SSID, WiFi.softAPIP().toString().c_str());
  else Serial.println("Wi-Fi network not running");
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nESP32 INMP441 recorder");
  if (!micBegin()) Serial.println("I2S start FAILED - check pins");

  startAccessPoint();
  server.on("/", handleRoot);
  server.on("/record", handleRecord);
  server.on("/rec.wav", handleWav);
  server.begin();

  Serial.printf("Free RAM: %u bytes (about %.1f s of audio max)\n",
                (unsigned)ESP.getFreeHeap(),
                (ESP.getFreeHeap() - HEAP_RESERVE) / 2.0f / SAMPLE_RATE);
  Serial.println("Commands: r = record 5 s, i = show address");
}

void loop() {
  server.handleClient();
  if (Serial.available()) {
    char c = Serial.read();
    if (c == 'r' || c == 'R') recordClip(DEFAULT_SECS);
    if (c == 'i' || c == 'I') printAddress();
  }
}
