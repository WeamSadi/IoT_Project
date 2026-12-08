/*
 * ESP32 + INMP441 I2S Microphone Test
 * -----------------------------------
 * Verifies the mic is wired correctly, sends real audio, and reacts to sound.
 *
 * Wiring (ESP32 DevKit 30-pin):
 *   INMP441 VDD -> 3V3
 *   INMP441 GND -> GND
 *   INMP441 L/R -> GND   (selects LEFT channel)
 *   INMP441 SCK -> D18   (bit clock)
 *   INMP441 WS  -> D19   (word select)
 *   INMP441 SD  -> D23   (data out of mic)
 *
 * Board package: esp32 by Espressif 3.x (uses the ESP-IDF 5 "i2s_std" driver).
 * No external libraries needed.
 * Serial Monitor: 115200 baud.
 *
 * Commands:
 *   t  - Run full test (PASS/FAIL report)
 *   m  - Live level meter (bar graph in Serial Monitor)
 *   g  - Live graph for Serial Plotter (Tools -> Serial Plotter)
 *   q  - Stop meter/graph
 *
 * Tests:
 *   1. I2S start      - driver and pins initialised
 *   2. Clock / data   - samples arrive from the mic in time
 *   3. Data alive     - samples are not stuck at one value (SD wire, power, L/R)
 *   4. Noise floor    - quiet level is sane (not silent, not garbage)
 *   5. Sound response - level rises clearly when you clap / talk
 */

#include <Arduino.h>
#include <math.h>
#include "driver/i2s_std.h"

// ---------- Pins ----------
const int PIN_SCK = 18;
const int PIN_WS  = 19;
const int PIN_SD  = 23;

// ---------- Audio settings ----------
const uint32_t SAMPLE_RATE = 16000;
const int      BLOCK       = 512;          // samples per read (~32 ms)
const double   FULL_SCALE  = 8388608.0;    // 2^23, 24-bit mic

// ---------- Test thresholds ----------
const double NOISE_MAX_DBFS  = -35.0;   // quiet room above this = garbage/noise on lines
const double NOISE_MIN_DBFS  = -110.0;  // below this = no real signal
const double RESPONSE_MIN_DB = 15.0;    // clap/voice must be this much above quiet

int32_t buf[BLOCK];
i2s_chan_handle_t rx = NULL;
bool usingRightSlot = false;

// Defined here, before any function, because the Arduino IDE auto-generates
// function prototypes above the first function and they need this type.
struct Capture {
  bool   ok = false;        // got data at all
  long   samples = 0;
  int32_t minV = INT32_MAX, maxV = INT32_MIN;
  double avgDbfs = -140;    // power-average over the window
  double maxDbfs = -140;    // loudest block
};

// ---------------------------------------------------------------
bool micBegin(bool rightSlot) {
  if (rx) {
    i2s_channel_disable(rx);
    i2s_del_channel(rx);
    rx = NULL;
  }
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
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
  cfg.slot_cfg.slot_mask = rightSlot ? I2S_STD_SLOT_RIGHT : I2S_STD_SLOT_LEFT;

  if (i2s_channel_init_std_mode(rx, &cfg) != ESP_OK) return false;
  if (i2s_channel_enable(rx) != ESP_OK) return false;
  usingRightSlot = rightSlot;
  return true;
}

// Read one block. Returns number of samples (24-bit signed in buf), or -1 on timeout/error.
int readBlock(uint32_t timeoutMs = 200) {
  size_t got = 0;
  if (i2s_channel_read(rx, buf, sizeof(buf), &got, timeoutMs) != ESP_OK) return -1;
  int n = got / sizeof(int32_t);
  for (int i = 0; i < n; i++) buf[i] >>= 8;   // INMP441: 24-bit data, left-justified in 32 bits
  return n;
}

double toDbfs(double rms) {
  if (rms < 1.0) return -140.0;
  return 20.0 * log10(rms / FULL_SCALE);
}

// AC RMS of the current block (block mean removed -> ignores DC offset).
double blockRms(int n) {
  double sum = 0, sumSq = 0;
  for (int i = 0; i < n; i++) sum += buf[i];
  double mean = sum / n;
  for (int i = 0; i < n; i++) { double d = buf[i] - mean; sumSq += d * d; }
  return sqrt(sumSq / n);
}

// Discard audio for a while (mic start-up / settle).
void flush(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) readBlock();
}

Capture capture(uint32_t ms) {
  Capture c;
  double powerSum = 0;
  int blocks = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    int n = readBlock();
    if (n <= 0) continue;
    c.ok = true;
    c.samples += n;
    for (int i = 0; i < n; i++) {
      if (buf[i] < c.minV) c.minV = buf[i];
      if (buf[i] > c.maxV) c.maxV = buf[i];
    }
    double r = blockRms(n);
    powerSum += r * r;
    blocks++;
    double db = toDbfs(r);
    if (db > c.maxDbfs) c.maxDbfs = db;
  }
  if (blocks) c.avgDbfs = toDbfs(sqrt(powerSum / blocks));
  return c;
}

bool serialAbortRequested() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'q' || c == 'Q') return true;
  }
  return false;
}

// ---------------------------------------------------------------
int passCnt, failCnt;

void report(const char *name, bool pass, const String &detail) {
  Serial.printf("[%s] %-15s %s\n", pass ? "PASS" : "FAIL", name, detail.c_str());
  if (pass) passCnt++; else failCnt++;
}

void runTest() {
  passCnt = failCnt = 0;
  Serial.println("\n========== INMP441 mic test ==========");
  Serial.printf("Pins: SCK=%d  WS=%d  SD=%d   rate=%u Hz\n", PIN_SCK, PIN_WS, PIN_SD, (unsigned)SAMPLE_RATE);

  // 1. I2S start
  bool started = micBegin(false);
  report("I2S start", started, started ? "driver running" : "i2s init failed (pin conflict?)");
  if (!started) goto done;

  // 2. Clock / data arriving
  {
    flush(300);   // INMP441 needs ~85 ms to start; discard first data
    int n = readBlock(500);
    report("Clock / data", n > 0,
           n > 0 ? String(String(n) + " samples per read") : String("no samples received (I2S timeout)"));
    if (n <= 0) goto done;
  }

  // 3. Data alive (not stuck). If LEFT slot is dead, try RIGHT automatically.
  Serial.println("      ...keep quiet for 2 seconds...");
  {
    Capture quiet = capture(1000);
    bool stuck = (quiet.minV == quiet.maxV);
    String note = "";
    if (stuck) {
      int32_t v = quiet.minV;
      micBegin(true);           // try the other channel
      flush(300);
      Capture alt = capture(1000);
      if (alt.minV != alt.maxV) {
        quiet = alt;
        stuck = false;
        note = " (using RIGHT slot - normal on some ESP32 chips; if not, check L/R is on GND)";
      } else {
        micBegin(false);
        String why;
        if (v == 0)       why = "always 0: SD wire not connected, mic not powered, or L/R floating";
        else if (v == -1) why = "always -1: SD line stuck HIGH (short to 3V3?)";
        else              why = String("constant value ") + String(v) + ": SD/SCK wiring problem";
        report("Data alive", false, why);
        goto done;
      }
    }
    report("Data alive", !stuck,
           "range " + String(quiet.minV) + " .. " + String(quiet.maxV) + note);

    // 4. Noise floor
    Capture floorCap = capture(1000);
    double nf = floorCap.avgDbfs;
    bool nfOk = (nf < NOISE_MAX_DBFS && nf > NOISE_MIN_DBFS);
    String d = String(nf, 1) + " dBFS";
    if (nf >= NOISE_MAX_DBFS) d += "  too loud while quiet: noisy room, or loose SCK/WS/SD wire";
    if (nf <= NOISE_MIN_DBFS) d += "  almost no signal";
    report("Noise floor", nfOk, d);

    // 5. Sound response
    Serial.println("\n      >>> CLAP or say 'AAAAH' loudly near the mic NOW (4 s) <<<");
    Capture loud = capture(4000);
    double rise = loud.maxDbfs - nf;
    report("Sound response", rise >= RESPONSE_MIN_DB,
           "loudest " + String(loud.maxDbfs, 1) + " dBFS, +" + String(rise, 1) +
           " dB over quiet (need +" + String(RESPONSE_MIN_DB, 0) + ")");
  }

done:
  Serial.println("--------------------------------------");
  Serial.printf("%d pass, %d fail\n", passCnt, failCnt);
  Serial.printf("RESULT: %s\n", failCnt == 0 ? "*** PASS ***" : "*** FAIL ***");
  Serial.println("======================================\n");
}

// ---------------------------------------------------------------
// Live bar meter for the Serial Monitor.
void meterMode() {
  if (!rx && !micBegin(false)) { Serial.println("I2S start failed"); return; }
  Serial.println("\n--- LEVEL METER (-90 .. -10 dBFS), q to stop ---");
  while (!serialAbortRequested()) {
    int n = readBlock();
    if (n <= 0) { Serial.println("  no data"); delay(200); continue; }
    double db = toDbfs(blockRms(n));
    int bars = constrain((int)((db + 90.0) * 50.0 / 80.0), 0, 50);
    char line[52];
    memset(line, '#', bars); memset(line + bars, ' ', 50 - bars); line[50] = 0;
    Serial.printf("%6.1f dBFS |%s|\n", db, line);
    delay(60);
  }
  Serial.println("Meter stopped.\n");
}

// Live graph for Tools -> Serial Plotter.
void graphMode() {
  if (!rx && !micBegin(false)) { Serial.println("I2S start failed"); return; }
  Serial.println("--- GRAPH MODE: open Tools -> Serial Plotter, q to stop ---");
  while (!serialAbortRequested()) {
    int n = readBlock();
    if (n <= 0) continue;
    Serial.printf("level_dBFS:%.1f floor:-90 loud:-20\n", toDbfs(blockRms(n)));
  }
  Serial.println("Graph stopped.\n");
}

void printMenu() {
  Serial.println("Commands: t = run test, m = level meter, g = plotter graph, q = stop");
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nESP32 INMP441 Mic Test");
  printMenu();
  runTest();          // run once automatically at start-up
  printMenu();
}

void loop() {
  if (Serial.available()) {
    char cmd = Serial.read();
    switch (cmd) {
      case 't': case 'T': runTest();   printMenu(); break;
      case 'm': case 'M': meterMode(); printMenu(); break;
      case 'g': case 'G': graphMode(); printMenu(); break;
      default: break;
    }
  }
}
