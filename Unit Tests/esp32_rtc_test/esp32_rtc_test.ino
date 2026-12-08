/*
 * ESP32 + DS3231 RTC module test
 * ------------------------------
 * Checks the real-time clock is wired, ticking, accurate, keeps time on
 * battery, and that the on-board AT24C32 EEPROM works.
 *
 * Wiring (ESP32 DevKit 30-pin), use the 4 pins on the long header side:
 *   RTC VCC -> 3V3
 *   RTC GND -> GND
 *   RTC SDA -> D21
 *   RTC SCL -> D22
 *   (32K and SQW: leave unconnected)
 *
 * No external libraries needed (uses Wire, built in).
 * Serial Monitor: 115200 baud, line ending "Newline".
 *
 * Commands:
 *   t                      - run full test (PASS/FAIL report)
 *   s                      - set RTC to the time this sketch was compiled
 *   S2026-12-08 18:30:00   - set RTC to an exact date/time
 *   c                      - live clock, prints time every second (q to stop)
 *   q                      - stop live clock
 *
 * Battery test (the RTC's main job is keeping time while unpowered):
 *   1. Run 's' to set the time (this also clears the "clock stopped" flag).
 *   2. Unplug the ESP32 USB for ~30 seconds, plug back in.
 *   3. Run 't'. "Battery backup" PASS = time kept running on the coin cell.
 */

#include <Arduino.h>
#include <Wire.h>

// ---------- Pins / addresses ----------
const int     PIN_SDA   = 21;
const int     PIN_SCL   = 22;
const uint8_t RTC_ADDR  = 0x68;   // DS3231 (fixed)
// AT24C32 EEPROM is 0x50..0x57 depending on A0-A2 pads (usually 0x57)

// ---------- DS3231 registers ----------
const uint8_t REG_TIME    = 0x00;
const uint8_t REG_CONTROL = 0x0E;
const uint8_t REG_STATUS  = 0x0F;
const uint8_t REG_TEMP    = 0x11;

// Defined before any function (Arduino IDE auto-prototype rule).
struct DateTime {
  int year, month, day, hour, minute, second, weekday;
};

int passCnt, failCnt, skipCnt;
uint8_t eepromAddr = 0;

// ---------------------------------------------------------------
uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

bool readRegs(uint8_t reg, uint8_t *buf, uint8_t n) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(RTC_ADDR, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) buf[i] = Wire.read();
  return true;
}

bool writeReg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

bool readTime(DateTime &t) {
  uint8_t r[7];
  if (!readRegs(REG_TIME, r, 7)) return false;
  t.second  = bcd2dec(r[0] & 0x7F);
  t.minute  = bcd2dec(r[1] & 0x7F);
  if (r[2] & 0x40) {                       // 12-hour mode
    t.hour = bcd2dec(r[2] & 0x1F) % 12;
    if (r[2] & 0x20) t.hour += 12;         // PM
  } else {
    t.hour = bcd2dec(r[2] & 0x3F);
  }
  t.weekday = r[3] & 0x07;
  t.day     = bcd2dec(r[4] & 0x3F);
  t.month   = bcd2dec(r[5] & 0x1F);
  t.year    = 2000 + bcd2dec(r[6]);
  return true;
}

// Day of week 1..7 (1 = Monday), Sakamoto's algorithm.
int dayOfWeek(int y, int m, int d) {
  static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  if (m < 3) y--;
  int w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;  // 0 = Sunday
  return w == 0 ? 7 : w;
}

bool writeTime(const DateTime &t) {
  Wire.beginTransmission(RTC_ADDR);
  Wire.write(REG_TIME);
  Wire.write(dec2bcd(t.second));
  Wire.write(dec2bcd(t.minute));
  Wire.write(dec2bcd(t.hour));             // 24-hour mode
  Wire.write(dayOfWeek(t.year, t.month, t.day));
  Wire.write(dec2bcd(t.day));
  Wire.write(dec2bcd(t.month));
  Wire.write(dec2bcd(t.year - 2000));
  if (Wire.endTransmission() != 0) return false;

  // Clear the "oscillator stopped" flag, keep 32 kHz output off.
  uint8_t st;
  if (!readRegs(REG_STATUS, &st, 1)) return false;
  return writeReg(REG_STATUS, st & ~0x80 & ~0x08);
}

bool validTime(const DateTime &t) {
  return t.year >= 2000 && t.year <= 2099 && t.month >= 1 && t.month <= 12 &&
         t.day >= 1 && t.day <= 31 && t.hour <= 23 && t.minute <= 59 && t.second <= 59;
}

String fmt(const DateTime &t) {
  static const char *names[] = {"?", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
  char s[40];
  snprintf(s, sizeof(s), "%s %04d-%02d-%02d %02d:%02d:%02d",
           names[t.weekday <= 7 ? t.weekday : 0], t.year, t.month, t.day, t.hour, t.minute, t.second);
  return String(s);
}

long secondsOfDay(const DateTime &t) { return t.hour * 3600L + t.minute * 60L + t.second; }

bool readTemp(float &c) {
  uint8_t r[2];
  if (!readRegs(REG_TEMP, r, 2)) return false;
  c = (int8_t)r[0] + (r[1] >> 6) * 0.25f;
  return true;
}

// ---------- AT24C32 EEPROM ----------
bool eepromWrite(uint16_t addr, const uint8_t *data, uint8_t n) {
  Wire.beginTransmission(eepromAddr);
  Wire.write(addr >> 8);
  Wire.write(addr & 0xFF);
  for (uint8_t i = 0; i < n; i++) Wire.write(data[i]);
  if (Wire.endTransmission() != 0) return false;
  uint32_t t0 = millis();                  // wait for internal write cycle (ACK polling)
  while (millis() - t0 < 20) { if (i2cPresent(eepromAddr)) return true; delay(1); }
  return false;
}

bool eepromRead(uint16_t addr, uint8_t *data, uint8_t n) {
  Wire.beginTransmission(eepromAddr);
  Wire.write(addr >> 8);
  Wire.write(addr & 0xFF);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(eepromAddr, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) data[i] = Wire.read();
  return true;
}

// ---------------------------------------------------------------
void report(const char *name, const char *res, const String &detail) {
  Serial.printf("[%s] %-16s %s\n", res, name, detail.c_str());
  if (!strcmp(res, "PASS")) passCnt++;
  else if (!strcmp(res, "FAIL")) failCnt++;
  else skipCnt++;
}

void scanBus() {
  Serial.print("      I2C devices found:");
  int found = 0;
  for (uint8_t a = 1; a < 127; a++) if (i2cPresent(a)) { Serial.printf(" 0x%02X", a); found++; }
  Serial.println(found ? "" : " none");
}

void runTest() {
  passCnt = failCnt = skipCnt = 0;
  Serial.println("\n========== DS3231 RTC test ==========");

  // 1. Found on I2C
  bool rtcFound = i2cPresent(RTC_ADDR);
  report("RTC found", rtcFound ? "PASS" : "FAIL",
         rtcFound ? String("DS3231 at 0x68")
                  : String("nothing at 0x68: check SDA->D21, SCL->D22, VCC->3V3, GND"));
  if (!rtcFound) { scanBus(); goto done; }

  {
    // 2. Read time + validity
    DateTime t1;
    bool ok = readTime(t1);
    bool valid = ok && validTime(t1);
    report("Read time", valid ? "PASS" : "FAIL",
           !ok ? String("I2C read failed")
               : valid ? fmt(t1) : String("garbage values: ") + fmt(t1));
    if (!ok) goto done;

    // 3. Oscillator-stopped flag (power was lost with no/dead battery, or never set)
    uint8_t st = 0;
    readRegs(REG_STATUS, &st, 1);
    bool osf = st & 0x80;
    report("Battery backup", osf ? "FAIL" : "PASS",
           osf ? String("clock stopped at some point: battery missing/dead, or time never set. Run 's', then retest")
               : String("clock has run continuously since last set"));

    // 4. Ticking at the right speed (compare to ESP32 clock over ~3 s)
    Serial.println("      ...measuring for 3 seconds...");
    DateTime a, b;
    readTime(a);                               // wait for a seconds edge
    uint32_t tw = millis();
    do { readTime(b); delay(5); } while (b.second == a.second && millis() - tw < 1500);
    uint32_t m0 = millis();
    long s0 = secondsOfDay(b);
    do { readTime(a); delay(5); } while (millis() - m0 < 3000);
    long ds = secondsOfDay(a) - s0;
    if (ds < 0) ds += 86400;
    bool tickOk = (ds >= 2 && ds <= 4);
    report("Clock ticking", tickOk ? "PASS" : "FAIL",
           String(ds) + " RTC seconds in 3.0 s" + (ds == 0 ? "  (clock is stopped: EOSC bit off?)" : ""));

    // 5. Temperature sensor (DS3231 has one for crystal compensation)
    float c;
    bool tOk = readTemp(c) && c > -10 && c < 70;
    report("Temperature", tOk ? "PASS" : "FAIL", String(c, 2) + " C");

    // 6. EEPROM on the module
    eepromAddr = 0;
    for (uint8_t a2 = 0x57; a2 >= 0x50; a2--) if (i2cPresent(a2)) { eepromAddr = a2; break; }
    if (!eepromAddr) {
      report("EEPROM", "SKIP", "AT24C32 not found (0x50-0x57) - fine, RTC works without it");
    } else {
      const uint16_t addr = 0x0FF0;           // near the end, out of the way
      uint8_t orig[4], pat[4] = {0xA5, 0x5A, (uint8_t)millis(), 0x3C}, back[4];
      bool e = eepromRead(addr, orig, 4) && eepromWrite(addr, pat, 4) &&
               eepromRead(addr, back, 4) && !memcmp(pat, back, 4);
      eepromWrite(addr, orig, 4);              // restore original bytes
      char a3[8]; snprintf(a3, sizeof(a3), "0x%02X", eepromAddr);
      report("EEPROM", e ? "PASS" : "FAIL",
             String("AT24C32 at ") + a3 + (e ? ", write/read-back OK" : ", write/read-back mismatch"));
    }
  }

done:
  Serial.println("-------------------------------------");
  Serial.printf("%d pass, %d fail, %d skip\n", passCnt, failCnt, skipCnt);
  Serial.printf("RESULT: %s\n", failCnt == 0 ? "*** PASS ***" : "*** FAIL ***");
  Serial.println("=====================================\n");
}

// ---------------------------------------------------------------
int monthFromName(const char *m) {
  const char *names = "JanFebMarAprMayJunJulAugSepOctNovDec";
  for (int i = 0; i < 12; i++) if (!strncmp(m, names + i * 3, 3)) return i + 1;
  return 1;
}

void setToCompileTime() {
  DateTime t;
  char mon[4] = {0};
  sscanf(__DATE__, "%3s %d %d", mon, &t.day, &t.year);   // "Dec  8 2026"
  t.month = monthFromName(mon);
  sscanf(__TIME__, "%d:%d:%d", &t.hour, &t.minute, &t.second);
  t.second = min(t.second + 8, 59);                       // rough upload delay
  if (writeTime(t)) { readTime(t); Serial.println("RTC set to compile time: " + fmt(t)); }
  else Serial.println("Set FAILED (RTC not responding)");
}

void setFromString(const String &s) {
  DateTime t;
  if (sscanf(s.c_str(), "%d-%d-%d %d:%d:%d", &t.year, &t.month, &t.day,
             &t.hour, &t.minute, &t.second) != 6 || !validTime(t)) {
    Serial.println("Format: S2026-12-08 18:30:00");
    return;
  }
  if (writeTime(t)) { readTime(t); Serial.println("RTC set to: " + fmt(t)); }
  else Serial.println("Set FAILED (RTC not responding)");
}

void liveClock() {
  Serial.println("\n--- LIVE CLOCK, q to stop ---");
  int last = -1;
  while (true) {
    while (Serial.available()) if (tolower(Serial.read()) == 'q') { Serial.println("Stopped.\n"); return; }
    DateTime t;
    if (!readTime(t)) { Serial.println("  read failed"); delay(1000); continue; }
    if (t.second != last) {
      float c = 0; readTemp(c);
      Serial.printf("  %s   %.2f C\n", fmt(t).c_str(), c);
      last = t.second;
    }
    delay(50);
  }
}

void printMenu() {
  Serial.println("Commands: t = test, s = set to compile time, S2026-12-08 18:30:00 = set exact, c = live clock");
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(100000);
  Serial.println("\nESP32 DS3231 RTC Test");
  printMenu();
  runTest();
  printMenu();
}

void loop() {
  if (!Serial.available()) return;
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (line.length() == 0) return;
  char cmd = line[0];
  if (cmd == 'S' && line.length() > 1)      setFromString(line.substring(1));
  else if (cmd == 's' || cmd == 'S')        setToCompileTime();
  else if (cmd == 't' || cmd == 'T')        runTest();
  else if (cmd == 'c' || cmd == 'C')        liveClock();
  else { printMenu(); return; }
  printMenu();
}
