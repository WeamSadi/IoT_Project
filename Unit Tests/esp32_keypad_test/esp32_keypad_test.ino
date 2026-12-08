/*
 * ESP32 3x4 Matrix Keypad Test (12 keys: 1-9, *, 0, #)
 * ----------------------------
 * Verifies that the key you press is the key the ESP32 receives.
 *
 * No external libraries required (built-in keypad scanner).
 * Serial Monitor: 115200 baud, line ending "No line ending" or "Newline" both OK
 *
 * Commands (type in Serial Monitor):
 *   c  - Coverage test: prompts every key once, in keymap order
 *   r  - Random test: prompts RANDOM_COUNT random keys
 *   e  - Echo mode: just prints whatever key is received (q to exit)
 *   p  - Pin finder: prints which two GPIOs each pressed key connects (q to exit)
 *   l  - Learn wiring: press keys 1..# as prompted, sketch figures out rows/cols itself
 *   q  - Abort current test
 *
 * Each prompt is checked for:
 *   PASS    - received key == expected key
 *   WRONG   - a different key was received (wiring / keymap / row-col swap)
 *   TIMEOUT - nothing received within PRESS_TIMEOUT_MS (dead key / open line)
 *   EXTRA   - additional key events right after the press (bounce / ghosting / short)
 */

// No external library needed - keypad scanning is implemented below.
const char NO_KEY = '\0';

// ---------- Keypad layout (edit to match your keypad) ----------
const byte ROWS = 4;
const byte COLS = 3;

char keys[ROWS][COLS] = {
  {'1', '2', '3'},
  {'4', '5', '6'},
  {'7', '8', '9'},
  {'*', '0', '#'}
};

// ---------- Pin mapping for ESP32 DevKit (30- or 38-pin) ----------
// Uses 7 consecutive pins on the left header: D32 D33 D25 D26 D27 D14 D12
// (same order on both 30-pin and 38-pin DevKit boards).
// Keypad wire 1 -> D32, wire 2 -> D33, ... wire 7 -> D12.
// Rows idle as high-Z and are only driven LOW while scanning.
// Columns use internal INPUT_PULLUP (only enabled after boot, so GPIO12
// strapping is not affected).
// NOTE: this is the default "standard" order (wires 1-4 = rows, 5-7 = cols).
// If keys come out wrong, run pin finder ('p') and fix these two arrays.
byte rowPins[ROWS] = {32, 33, 25, 26};
byte colPins[COLS] = {27, 14, 12};

// All keypad pins, used by pin-finder mode ('p').
const byte NUM_PINS = ROWS + COLS;
byte allPins[NUM_PINS] = {32, 33, 25, 26, 27, 14, 12};

// ---------- Minimal keypad driver ----------
// Rows: idle as INPUT (high-Z), driven LOW one at a time while scanning.
// Cols: INPUT_PULLUP; a pressed key pulls its column LOW.
// Only one row is driven at a time (others high-Z), so multiple presses
// can't short two outputs together.
class SimpleKeypad {
public:
  void begin() {
    for (byte r = 0; r < ROWS; r++) pinMode(rowPins[r], INPUT);
    for (byte c = 0; c < COLS; c++) pinMode(colPins[c], INPUT_PULLUP);
  }
  void setDebounceTime(uint16_t ms) { debounceMs = ms; }

  // Returns a key char once per press (on the press edge), else NO_KEY.
  char getKey() {
    char raw = scanRaw();
    uint32_t now = millis();
    if (raw != candidate) {          // state changed -> restart debounce timer
      candidate = raw;
      changedAt = now;
      return NO_KEY;
    }
    if (now - changedAt < debounceMs) return NO_KEY;  // not stable yet
    if (candidate != stable) {       // new stable state
      stable = candidate;
      if (stable != NO_KEY) return stable;  // report press, ignore release
    }
    return NO_KEY;
  }

private:
  uint16_t debounceMs = 20;
  char candidate = NO_KEY, stable = NO_KEY;
  uint32_t changedAt = 0;

  char scanRaw() {
    for (byte r = 0; r < ROWS; r++) {
      pinMode(rowPins[r], OUTPUT);
      digitalWrite(rowPins[r], LOW);
      delayMicroseconds(10);         // let lines settle
      for (byte c = 0; c < COLS; c++) {
        if (digitalRead(colPins[c]) == LOW) {
          pinMode(rowPins[r], INPUT);
          return keys[r][c];
        }
      }
      pinMode(rowPins[r], INPUT);
    }
    return NO_KEY;
  }
};

SimpleKeypad keypad;

// ---------- Test parameters ----------
const uint32_t PRESS_TIMEOUT_MS = 10000;  // max wait for each prompted key
const uint32_t SETTLE_MS        = 300;    // window after a press to catch extra events
const int      RANDOM_COUNT     = 20;     // prompts in random test

const char ABORT = 0x7F;  // internal marker for user abort

struct Stats {
  int pass = 0, wrong = 0, timeout = 0, extra = 0;
  String failedKeys;
};

// ---------------------------------------------------------------
bool serialAbortRequested() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'q' || c == 'Q') return true;
  }
  return false;
}

// Wait for a key press. Returns NO_KEY on timeout, ABORT on 'q'.
char waitKey(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    char k = keypad.getKey();
    if (k) return k;
    if (serialAbortRequested()) return ABORT;
    delay(1);
  }
  return NO_KEY;
}

// After a valid press, watch for extra key events (bounce, ghosting, shorts).
int drainExtras() {
  int extra = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < SETTLE_MS) {
    char k = keypad.getKey();
    if (k) {
      Serial.printf("      !! EXTRA key '%c' received (bounce/ghost?)\n", k);
      extra++;
      t0 = millis();  // extend window
    }
    delay(1);
  }
  return extra;
}

// Prompt for one key and check it. Returns false if user aborted.
bool checkKey(char expected, int idx, int total, Stats &s) {
  Serial.printf("[%2d/%2d] Press '%c' ... ", idx, total, expected);
  char got = waitKey(PRESS_TIMEOUT_MS);

  if (got == ABORT) {
    Serial.println("aborted");
    return false;
  }
  if (got == NO_KEY) {
    Serial.println("TIMEOUT");
    s.timeout++;
    s.failedKeys += expected;
    return true;
  }
  if (got == expected) {
    Serial.println("PASS");
    s.pass++;
  } else {
    Serial.printf("WRONG (received '%c')\n", got);
    s.wrong++;
    s.failedKeys += expected;
  }

  int ex = drainExtras();
  if (ex) {
    s.extra += ex;
    if (s.failedKeys.indexOf(expected) < 0) s.failedKeys += expected;
  }
  return true;
}

void printSummary(const char *name, const Stats &s, int total) {
  Serial.println();
  Serial.printf("===== %s SUMMARY =====\n", name);
  Serial.printf("  Prompts : %d\n", total);
  Serial.printf("  PASS    : %d\n", s.pass);
  Serial.printf("  WRONG   : %d\n", s.wrong);
  Serial.printf("  TIMEOUT : %d\n", s.timeout);
  Serial.printf("  EXTRA   : %d\n", s.extra);
  if (s.failedKeys.length())
    Serial.printf("  Problem keys: %s\n", s.failedKeys.c_str());
  bool ok = (s.pass == total && s.extra == 0);
  Serial.printf("  RESULT  : %s\n", ok ? "*** PASS ***" : "*** FAIL ***");
  Serial.println("=========================\n");
}

// ---------------------------------------------------------------
void coverageTest() {
  Serial.println("\n--- COVERAGE TEST: press each key as prompted (q = abort) ---");
  Stats s;
  int total = ROWS * COLS, idx = 0;
  for (byte r = 0; r < ROWS; r++)
    for (byte c = 0; c < COLS; c++)
      if (!checkKey(keys[r][c], ++idx, total, s)) return;
  printSummary("COVERAGE", s, total);
}

void randomTest() {
  Serial.println("\n--- RANDOM TEST: press each key as prompted (q = abort) ---");
  Stats s;
  for (int i = 1; i <= RANDOM_COUNT; i++) {
    uint32_t n = esp_random() % (ROWS * COLS);
    char expected = keys[n / COLS][n % COLS];
    if (!checkKey(expected, i, RANDOM_COUNT, s)) return;
  }
  printSummary("RANDOM", s, RANDOM_COUNT);
}

void echoMode() {
  Serial.println("\n--- ECHO MODE: press keys, q to exit ---");
  while (true) {
    char k = keypad.getKey();
    if (k) Serial.printf("  received '%c'  (t=%lu ms)\n", k, millis());
    if (serialAbortRequested()) break;
    delay(1);
  }
  Serial.println("Echo mode exited.\n");
}

// Scan every pin pair (no row/col assumption). Returns true and the two GPIOs
// if a pressed key is shorting two keypad pins together.
bool scanPair(int &a, int &b) {
  a = b = -1;
  for (byte i = 0; i < NUM_PINS && a < 0; i++) {
    for (byte k = 0; k < NUM_PINS; k++) pinMode(allPins[k], INPUT_PULLUP);
    pinMode(allPins[i], OUTPUT);
    digitalWrite(allPins[i], LOW);
    delayMicroseconds(20);
    for (byte j = 0; j < NUM_PINS; j++) {
      if (j != i && digitalRead(allPins[j]) == LOW) {
        a = allPins[i];
        b = allPins[j];
        break;
      }
    }
  }
  for (byte k = 0; k < NUM_PINS; k++) pinMode(allPins[k], INPUT_PULLUP);
  return a >= 0;
}

int pinIndex(int gpio) {
  for (byte i = 0; i < NUM_PINS; i++) if (allPins[i] == gpio) return i;
  return -1;
}

// Learn mode: you press each key as prompted; the sketch records which two
// pins each key connects, works out which pins are rows and which are
// columns (a row pin appears in 3 keys, a column pin in 4), and applies
// the correct rowPins/colPins immediately.
void learnMode() {
  Serial.println("\n--- LEARN MODE: press each key as prompted (q = abort) ---");
  const int N = ROWS * COLS;
  int pa[N], pb[N];

  for (int k = 0; k < N; k++) {
    char want = keys[k / COLS][k % COLS];
    Serial.printf("[%2d/%2d] Press '%c' ... ", k + 1, N, want);

    int a, b, lastA = -1, lastB = -1;
    uint32_t since = 0, t0 = millis();
    bool got = false;
    while (!got) {
      if (serialAbortRequested()) { Serial.println("aborted"); keypad.begin(); return; }
      if (millis() - t0 > PRESS_TIMEOUT_MS) {
        Serial.println("TIMEOUT (no contact detected - check this key's wires)");
        keypad.begin();
        return;
      }
      if (scanPair(a, b)) {
        if (a == lastA && b == lastB) {
          if (millis() - since >= 30) got = true;   // stable for 30 ms
        } else {
          lastA = a; lastB = b; since = millis();
        }
      } else {
        lastA = lastB = -1;
      }
      delay(2);
    }
    Serial.printf("GPIO %d <-> GPIO %d\n", a, b);
    pa[k] = a; pb[k] = b;

    // wait for release (no contact for 80 ms)
    uint32_t rel = millis();
    while (millis() - rel < 80) { int x, y; if (scanPair(x, y)) rel = millis(); delay(2); }
  }

  // Count how many keys each pin takes part in.
  int cnt[NUM_PINS] = {0};
  for (int k = 0; k < N; k++) { cnt[pinIndex(pa[k])]++; cnt[pinIndex(pb[k])]++; }

  byte newRows[ROWS], newCols[COLS];
  bool rowSet[ROWS] = {false}, colSet[COLS] = {false};
  for (int k = 0; k < N; k++) {
    int r = k / COLS, c = k % COLS;
    int ca = cnt[pinIndex(pa[k])], cb = cnt[pinIndex(pb[k])];
    int rp, cp;
    if (ca == COLS && cb == ROWS)      { rp = pa[k]; cp = pb[k]; }
    else if (cb == COLS && ca == ROWS) { rp = pb[k]; cp = pa[k]; }
    else {
      Serial.printf("\nCould not classify key '%c' (GPIO %d/%d). Wrong key pressed? Run 'l' again.\n",
                    keys[r][c], pa[k], pb[k]);
      keypad.begin();
      return;
    }
    if ((rowSet[r] && newRows[r] != rp) || (colSet[c] && newCols[c] != cp)) {
      Serial.printf("\nInconsistent result at key '%c'. Wrong key pressed? Run 'l' again.\n", keys[r][c]);
      keypad.begin();
      return;
    }
    newRows[r] = rp; rowSet[r] = true;
    newCols[c] = cp; colSet[c] = true;
  }

  for (byte r = 0; r < ROWS; r++) rowPins[r] = newRows[r];
  for (byte c = 0; c < COLS; c++) colPins[c] = newCols[c];
  keypad.begin();

  Serial.println("\nMapping learned and applied. To make it permanent, replace these lines in the sketch:");
  Serial.printf("  byte rowPins[ROWS] = {%d, %d, %d, %d};\n", rowPins[0], rowPins[1], rowPins[2], rowPins[3]);
  Serial.printf("  byte colPins[COLS] = {%d, %d, %d};\n", colPins[0], colPins[1], colPins[2]);
  Serial.println("Now run 'c' to verify.\n");
}

// Pin finder: reports which two GPIOs each pressed key shorts together.
void pinFinder() {
  Serial.println("\n--- PIN FINDER: press ONE key at a time, q to exit ---");
  int lastA = -1, lastB = -1;
  while (true) {
    int foundA, foundB;
    scanPair(foundA, foundB);

    if (foundA >= 0 && (foundA != lastA || foundB != lastB)) {
      Serial.printf("  key connects GPIO %d <-> GPIO %d\n", foundA, foundB);
    }
    lastA = foundA;
    lastB = foundB;
    if (serialAbortRequested()) break;
    delay(30);
  }
  keypad.begin();  // restore row/col pin modes
  Serial.println("Pin finder exited.\n");
}

void printMenu() {
  Serial.println("Commands: l = learn wiring, c = coverage, r = random, e = echo, p = pin finder, q = abort");
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  keypad.begin();
  keypad.setDebounceTime(20);  // ms
  Serial.println("\nESP32 Keypad Test");
  Serial.print("Rows:");
  for (byte r = 0; r < ROWS; r++) Serial.printf(" %d", rowPins[r]);
  Serial.print("   Cols:");
  for (byte c = 0; c < COLS; c++) Serial.printf(" %d", colPins[c]);
  Serial.println();
  printMenu();
}

void loop() {
  if (Serial.available()) {
    char cmd = Serial.read();
    switch (cmd) {
      case 'c': case 'C': coverageTest(); printMenu(); break;
      case 'r': case 'R': randomTest();   printMenu(); break;
      case 'e': case 'E': echoMode();     printMenu(); break;
      case 'p': case 'P': pinFinder();    printMenu(); break;
      case 'l': case 'L': learnMode();    printMenu(); break;
      default: break;  // ignore newlines etc.
    }
  }
}
