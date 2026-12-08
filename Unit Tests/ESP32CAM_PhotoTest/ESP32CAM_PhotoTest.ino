/*
  ESP32-CAM (AI-Thinker) photo test
  ---------------------------------
  Runs automatically every time the board starts (upload, RESET or power-on):
    0. Wi-Fi: connects the camera to your network (reconnects if it dropped)
    1. Camera init
    2. Takes a photo (UXGA 1600x1200 JPEG)
    3. Checks the photo is a complete JPEG
    4. Checks its size (width x height and byte count)
    5. Saves it to the board's own flash memory and reads it back to verify
    6. Also saves it to a microSD card if one is inserted (otherwise SKIP)
  Then prints PASS / FAIL in the Serial Monitor.

  Seeing the photos:
    If Wi-Fi connects, the Serial Monitor prints an address like http://172.20.10.2
    Open it in a browser on the same Wi-Fi: it shows the saved photos, the last
    test result, and a "Take new photo" button that runs the test again.

  Running it again without uploading:
    press RESET, or type 'r' in the Serial Monitor, or click the button on the web page.

  The board keeps the last 5 photos (oldest are deleted automatically).

  Arduino IDE settings (same as before):
    Board: ESP32 Dev Module, Upload Speed 115200, PSRAM Enabled,
    Partition Scheme: Huge APP (3MB No OTA/1MB SPIFFS)   <- needed for photo storage
    Serial Monitor: 115200 baud
*/

#include <Arduino.h>
#include <vector>
#include <algorithm>
#include "esp_camera.h"
#include <WiFi.h>
#include <WebServer.h>
#include "FS.h"
#include <LittleFS.h>
#include "SD_MMC.h"

// ================= Wi-Fi: put your network here =================
// Copy these two lines exactly from the CameraWebServer sketch that worked.
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";   // "" for an open network

// ================= settings =================
#define PHOTO_SIZE   FRAMESIZE_UXGA   // 1600x1200. Smaller: FRAMESIZE_SVGA (800x600)
#define JPEG_QUALITY 12               // 10 = better quality / bigger files, 20 = smaller
#define MAX_PHOTOS   5
#define USE_FLASH_LED false           // true = white LED on while taking the photo

// ================= AI-Thinker pin map =================
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22
#define FLASH_LED_PIN      4

WebServer server(80);
static bool cameraOk = false;
static bool flashFsOk = false;
static int  nPass, nFail, nSkip;
static String resultHtml = "No test run yet.";
static String overall = "";

// ---------------- reporting ----------------
static void report(const char* name, const char* res, const String& detail) {
  if (!strcmp(res, "PASS")) nPass++;
  else if (!strcmp(res, "FAIL")) nFail++;
  else nSkip++;
  Serial.printf("[%-4s] %-16s %s\n", res, name, detail.c_str());
  const char* color = !strcmp(res, "PASS") ? "#1a7f37" : !strcmp(res, "FAIL") ? "#cf222e" : "#9a6700";
  resultHtml += "<tr><td style='color:" + String(color) + ";font-weight:bold'>" + res +
                "</td><td>" + name + "</td><td>" + detail + "</td></tr>";
}

// ---------------- camera ----------------
static bool initCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer   = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM;   c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM; c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM; c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM;   c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.jpeg_quality = JPEG_QUALITY;
  if (psramFound()) {
    c.frame_size = PHOTO_SIZE;
    c.fb_count = 2;
    c.fb_location = CAMERA_FB_IN_PSRAM;
    c.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    c.frame_size = PHOTO_SIZE > FRAMESIZE_SVGA ? FRAMESIZE_SVGA : PHOTO_SIZE;
    c.fb_count = 1;
    c.fb_location = CAMERA_FB_IN_DRAM;
    c.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  }
  esp_err_t e = esp_camera_init(&c);
  if (e != ESP_OK) {
    report("Camera init", "FAIL", String("error 0x") + String((unsigned)e, HEX) + " (" + esp_err_to_name(e) +
           "). Unplug USB 10 s, check the ribbon cable.");
    return false;
  }
  sensor_t* s = esp_camera_sensor_get();
  report("Camera init", "PASS", String("sensor PID 0x") + String(s ? s->id.PID : 0, HEX) +
         (psramFound() ? ", PSRAM ok" : ", NO PSRAM (photo limited to 800x600)"));
  delay(1000);  // let auto exposure settle
  return true;
}

static bool jpegValid(const camera_fb_t* fb) {
  if (!fb || fb->len < 4 || fb->buf[0] != 0xFF || fb->buf[1] != 0xD8) return false;
  size_t stop = fb->len > 64 ? fb->len - 64 : 1;
  for (size_t i = fb->len - 1; i >= stop; i--)
    if (fb->buf[i - 1] == 0xFF && fb->buf[i] == 0xD9) return true;
  return false;
}

// ---------------- photo storage (board flash) ----------------
static String fixName(String n) { return n.startsWith("/") ? n : "/" + n; }

static std::vector<String> listPhotos() {   // oldest first
  std::vector<String> v;
  File root = LittleFS.open("/");
  if (!root) return v;
  File f = root.openNextFile();
  while (f) {
    String n = fixName(f.name());
    if (n.startsWith("/photo_") && n.endsWith(".jpg")) v.push_back(n);
    f = root.openNextFile();
  }
  std::sort(v.begin(), v.end());
  return v;
}

static int nextPhotoNumber() {
  std::vector<String> v = listPhotos();
  if (v.empty()) return 1;
  return v.back().substring(7).toInt() + 1;   // "/photo_00012.jpg" -> 13
}

static void makeRoom(size_t need) {
  std::vector<String> v = listPhotos();
  size_t i = 0;
  while (i < v.size() &&
         (v.size() - i >= MAX_PHOTOS || LittleFS.totalBytes() - LittleFS.usedBytes() < need + 32768)) {
    LittleFS.remove(v[i]);
    i++;
  }
}

static bool writeAndVerify(fs::FS& fs, const String& path, const camera_fb_t* fb, uint32_t& ms) {
  uint32_t t0 = millis();
  File f = fs.open(path, FILE_WRITE);
  if (!f) return false;
  size_t w = f.write(fb->buf, fb->len);
  f.close();
  ms = millis() - t0;
  if (w != fb->len) return false;

  f = fs.open(path, FILE_READ);
  if (!f) return false;
  uint8_t buf[512];
  size_t off = 0;
  bool ok = true;
  while (ok && off < fb->len) {
    size_t n = f.read(buf, min((size_t)sizeof buf, fb->len - off));
    if (n == 0) break;
    if (memcmp(buf, fb->buf + off, n)) ok = false;
    off += n;
  }
  f.close();
  return ok && off == fb->len;
}

// ---------------- Wi-Fi ----------------
static void testWiFi() {
  if (WiFi.status() == WL_CONNECTED) {
    report("Wi-Fi", "PASS", String("connected to '") + WIFI_SSID + "', IP " + WiFi.localIP().toString() +
           ", signal " + WiFi.RSSI() + " dBm");
    return;
  }

  // Not connected yet (first run, or the connection dropped): try now
  Serial.printf("Connecting to Wi-Fi '%s'", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.disconnect();
  delay(100);

  // Check the network is visible first, so a wrong name gives a clear message
  bool seen = false;
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) if (WiFi.SSID(i) == WIFI_SSID) seen = true;
  WiFi.scanDelete();

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) { delay(500); Serial.print("."); }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    report("Wi-Fi", "PASS", String("connected to '") + WIFI_SSID + "', IP " + WiFi.localIP().toString() +
           ", signal " + WiFi.RSSI() + " dBm");
  } else if (!seen) {
    report("Wi-Fi", "FAIL", String("network '") + WIFI_SSID +
           "' not found. Check the exact name (capitals, apostrophe). iPhone: turn on Maximize Compatibility.");
  } else {
    report("Wi-Fi", "FAIL", String("network '") + WIFI_SSID + "' found but could not connect: wrong password?");
  }
}

// ---------------- the test ----------------
static void runTest() {
  nPass = nFail = nSkip = 0;
  resultHtml = "<table>";
  Serial.println();
  Serial.println("========== ESP32-CAM photo test ==========");

  testWiFi();

  if (!cameraOk) cameraOk = initCamera();
  if (!cameraOk) {
    report("Take photo", "SKIP", "camera not started");
  } else {
    // throw away a few frames so exposure/white balance are settled and the photo is fresh
    for (int i = 0; i < 4; i++) { camera_fb_t* t = esp_camera_fb_get(); if (t) esp_camera_fb_return(t); }

    if (USE_FLASH_LED) { digitalWrite(FLASH_LED_PIN, HIGH); delay(150); }
    uint32_t t0 = millis();
    camera_fb_t* fb = esp_camera_fb_get();
    uint32_t capMs = millis() - t0;
    if (USE_FLASH_LED) digitalWrite(FLASH_LED_PIN, LOW);

    if (!fb) {
      report("Take photo", "FAIL", "no frame from camera (timeout)");
    } else {
      report("Take photo", "PASS", String("captured in ") + capMs + " ms");

      bool valid = jpegValid(fb);
      report("JPEG valid", valid ? "PASS" : "FAIL",
             valid ? "start and end markers present" : "broken or cut-off JPEG");

      framesize_t want = psramFound() ? PHOTO_SIZE : (PHOTO_SIZE > FRAMESIZE_SVGA ? FRAMESIZE_SVGA : PHOTO_SIZE);
      bool sizeOk = fb->width == resolution[want].width && fb->height == resolution[want].height && fb->len >= 5000;
      report("Photo size", sizeOk ? "PASS" : "FAIL",
             String(fb->width) + "x" + fb->height + ", " + fb->len + " bytes" +
             (sizeOk ? "" : String(" (expected ") + resolution[want].width + "x" + resolution[want].height + ", >= 5000 bytes)"));

      // save to board flash
      if (!flashFsOk) {
        report("Save to board", "FAIL", "flash storage not available (Partition Scheme must have SPIFFS)");
      } else {
        makeRoom(fb->len);
        char name[24];
        snprintf(name, sizeof name, "/photo_%05d.jpg", nextPhotoNumber());
        uint32_t ms;
        bool ok = writeAndVerify(LittleFS, name, fb, ms);
        if (!ok) LittleFS.remove(name);
        report("Save to board", ok ? "PASS" : "FAIL",
               ok ? String(name + 1) + " saved and read back OK (" + ms + " ms)" : String("write or read-back failed (flash full?)"));
      }

      // save to SD card if present
      if (SD_MMC.begin("/sdcard", true) && SD_MMC.cardType() != CARD_NONE) {
        char name[24];
        snprintf(name, sizeof name, "/photo_%lu.jpg", (unsigned long)millis());
        uint32_t ms;
        bool ok = writeAndVerify(SD_MMC, name, fb, ms);
        report("Save to SD", ok ? "PASS" : "FAIL", ok ? String(name + 1) + " saved and verified" : String("write or read-back failed"));
        SD_MMC.end();
      } else {
        report("Save to SD", "SKIP", "no microSD card");
      }

      esp_camera_fb_return(fb);
    }
  }

  resultHtml += "</table>";
  overall = nFail ? "FAIL" : "PASS";
  Serial.println("------------------------------------------");
  Serial.printf("%d pass, %d fail, %d skip\n", nPass, nFail, nSkip);
  Serial.println("RESULT: " + overall);
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("See the photos: http://" + WiFi.localIP().toString() + "/");
  } else {
    Serial.println("Wi-Fi not connected: photo is saved on the board, set WIFI_SSID/WIFI_PASS to view it.");
  }
  Serial.println("Type 'r' to take another photo.");
}

// ---------------- web pages ----------------
static void handleRoot() {
  std::vector<String> v = listPhotos();
  String h = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width'>"
             "<title>ESP32-CAM photo test</title><style>body{font-family:sans-serif;margin:16px;max-width:900px}"
             "td{padding:3px 10px 3px 0}img{max-width:100%;border:1px solid #ccc}"
             ".btn{display:inline-block;padding:10px 18px;background:#0969da;color:#fff;border-radius:6px;text-decoration:none}"
             "</style></head><body><h2>ESP32-CAM photo test: <span style='color:" +
             String(overall == "FAIL" ? "#cf222e" : "#1a7f37") + "'>" + overall + "</span></h2>" + resultHtml +
             "<p><a class='btn' href='/capture'>Take new photo (runs the test again)</a></p>";
  if (v.empty()) h += "<p>No photos saved yet.</p>";
  for (int i = (int)v.size() - 1; i >= 0; i--) {
    String n = v[i].substring(1);
    h += "<h3>" + n + (i == (int)v.size() - 1 ? " (newest)" : "") + "</h3>"
         "<a href='/photo?n=" + n + "' download='" + n + "'>download</a><br>"
         "<img src='/photo?n=" + n + "'>";
  }
  h += "</body></html>";
  server.send(200, "text/html", h);
}

static void handlePhoto() {
  String n = server.arg("n");
  if (!n.startsWith("photo_") || !n.endsWith(".jpg") || n.indexOf('/') >= 0) { server.send(400, "text/plain", "bad name"); return; }
  File f = LittleFS.open("/" + n, FILE_READ);
  if (!f) { server.send(404, "text/plain", "not found"); return; }
  server.streamFile(f, "image/jpeg");
  f.close();
}

static void handleCapture() {
  runTest();
  server.sendHeader("Location", "/");
  server.send(303);
}

// ---------------- setup / loop ----------------
void setup() {
  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW);
  Serial.begin(115200);
  delay(1500);

  Serial.println("\nESP32-CAM photo test starting...");
  flashFsOk = LittleFS.begin(true);   // first run formats the storage (takes a few seconds)

  // The network stack must be started before the web server, otherwise
  // server.begin() crashes with "assert failed: xQueueSemaphoreTake"
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  server.on("/", handleRoot);
  server.on("/photo", handlePhoto);
  server.on("/capture", handleCapture);
  server.begin();

  runTest();
}

void loop() {
  server.handleClient();
  if (Serial.available()) {
    char c = Serial.read();
    if (c == 'r' || c == 'R') runTest();
  }
  delay(2);
}
