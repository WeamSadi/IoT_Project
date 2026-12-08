/*
 * ESP32 <-> Firebase Realtime Database test (over Wi-Fi, HTTPS REST API)
 * ----------------------------------------------------------------------
 * No external libraries needed (uses built-in WiFi, HTTPClient, WiFiClientSecure).
 *
 * What it tests:
 *   1. Wi-Fi          - connects to the network (needs internet access)
 *   2. Internet       - DNS lookup of the Firebase host works
 *   3. Sign in        - Email/Password login (only if API_KEY + email are set)
 *   4. Write          - PUT a JSON record (random value + timestamp) to /unit_tests/<board>
 *   5. Read back      - GET the record, value must match what was written
 *   6. Update         - PATCH one field, read again, check it changed
 *   7. Delete         - DELETE the record, read again, must be null
 *   8. Latency        - average request time
 *
 * SETUP (once, ~5 minutes) - see the steps printed in the chat, short version:
 *   - console.firebase.google.com -> Add project -> Build -> Realtime Database -> Create.
 *   - Copy the database URL (https://xxxx-default-rtdb....firebasedatabase.app) into DB_URL.
 *   - EITHER (simplest) Rules tab -> set ".read" and ".write" to true -> Publish,
 *     and leave API_KEY empty.
 *   - OR (proper) Authentication -> Email/Password -> enable, add a user;
 *     Project settings -> Web API key -> API_KEY; put the user in USER_EMAIL/USER_PASS;
 *     Rules: ".read": "auth != null", ".write": "auth != null".
 *
 * Serial Monitor: 115200. Commands: t = run test again.
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

// ---------- Wi-Fi (must have internet; ICST is fine for this) ----------
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

// ---------- Firebase ----------
// Database URL, no trailing slash, e.g. "https://myproj-default-rtdb.europe-west1.firebasedatabase.app"
const char* DB_URL     = "https://YOUR_PROJECT-default-rtdb.REGION.firebasedatabase.app";
// Leave API_KEY empty ("") to use open rules (no login).
const char* API_KEY    = "";
const char* USER_EMAIL = "";
const char* USER_PASS  = "";

WiFiClientSecure tls;
String idToken = "";
String nodePath;          // /unit_tests/<board MAC>
int passCnt, failCnt, skipCnt;
uint32_t latencySum = 0;
int latencyN = 0;

// ---------------------------------------------------------------
void report(const char *name, const char *res, const String &detail) {
  Serial.printf("[%s] %-12s %s\n", res, name, detail.c_str());
  if (!strcmp(res, "PASS")) passCnt++;
  else if (!strcmp(res, "FAIL")) failCnt++;
  else skipCnt++;
}

String hostFromUrl(const String &url) {
  int s = url.indexOf("://");
  s = (s < 0) ? 0 : s + 3;
  int e = url.indexOf('/', s);
  return e < 0 ? url.substring(s) : url.substring(s, e);
}

// Pull a string value out of a flat JSON reply: "key":"value"
String jsonString(const String &json, const char *key) {
  String k = String("\"") + key + "\"";
  int i = json.indexOf(k);
  if (i < 0) return "";
  i = json.indexOf(':', i + k.length());
  if (i < 0) return "";
  i = json.indexOf('"', i);
  if (i < 0) return "";
  int e = json.indexOf('"', i + 1);
  return e < 0 ? "" : json.substring(i + 1, e);
}

// Pull a number out of a flat JSON reply: "key":123
long jsonLong(const String &json, const char *key, bool &found) {
  String k = String("\"") + key + "\"";
  int i = json.indexOf(k);
  found = false;
  if (i < 0) return 0;
  i = json.indexOf(':', i + k.length());
  if (i < 0) return 0;
  found = true;
  return json.substring(i + 1).toInt();
}

// Generic HTTPS request. Returns HTTP code (negative = connection error), body in 'out'.
int request(const char *method, const String &url, const String &body, String &out) {
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(tls, url)) { out = "begin() failed"; return -1; }
  if (body.length()) http.addHeader("Content-Type", "application/json");
  uint32_t t0 = millis();
  int code = http.sendRequest(method, body);
  uint32_t dt = millis() - t0;
  if (code > 0) { latencySum += dt; latencyN++; }
  out = code > 0 ? http.getString() : http.errorToString(code);
  http.end();
  return code;
}

String dbUrl(const String &path) {
  String u = String(DB_URL) + path + ".json";
  if (idToken.length()) u += "?auth=" + idToken;
  return u;
}

String explainHttp(int code, const String &body) {
  if (code == 401 || body.indexOf("Permission denied") >= 0)
    return "permission denied: fix the database Rules (or sign-in settings)";
  if (code == 404) return "404: check DB_URL";
  if (code < 0) return String("connection error: ") + body;
  return String("HTTP ") + code + ": " + body.substring(0, 80);
}

// ---------------------------------------------------------------
bool connectWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  Serial.printf("      ...connecting to '%s'", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t < 15000) { delay(300); Serial.print("."); }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

bool signIn(String &why) {
  String url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + API_KEY;
  String body = String("{\"email\":\"") + USER_EMAIL + "\",\"password\":\"" + USER_PASS +
                "\",\"returnSecureToken\":true}";
  String out;
  int code = request("POST", url, body, out);
  if (code != 200) {
    String msg = jsonString(out, "message");
    why = String("HTTP ") + code + " " + (msg.length() ? msg : out.substring(0, 60));
    return false;
  }
  idToken = jsonString(out, "idToken");
  if (!idToken.length()) { why = "no idToken in reply"; return false; }
  why = String("signed in as ") + USER_EMAIL;
  return true;
}

void runTest() {
  passCnt = failCnt = skipCnt = 0;
  latencySum = 0; latencyN = 0;
  idToken = "";
  Serial.println("\n========== ESP32 <-> Firebase RTDB test ==========");

  if (String(DB_URL).indexOf("YOUR-PROJECT") >= 0) {
    Serial.println("DB_URL is not set. Edit DB_URL at the top of the sketch and upload again.");
    report("Config", "FAIL", "DB_URL still has the placeholder");
    goto done;
  }

  // 1. Wi-Fi
  {
    bool w = connectWifi();
    report("Wi-Fi", w ? "PASS" : "FAIL",
           w ? String("'") + WIFI_SSID + "', IP " + WiFi.localIP().toString() + ", " + WiFi.RSSI() + " dBm"
             : String("could not connect to '") + WIFI_SSID + "' (name/password? 2.4 GHz?)");
    if (!w) goto done;
  }

  // 2. Internet / DNS
  {
    IPAddress ip;
    String host = hostFromUrl(DB_URL);
    bool dns = WiFi.hostByName(host.c_str(), ip) == 1;
    report("Internet", dns ? "PASS" : "FAIL",
           dns ? host + " -> " + ip.toString() : String("DNS failed for ") + host + ": no internet on this Wi-Fi?");
    if (!dns) goto done;
  }

  // 3. Sign in (optional)
  if (strlen(API_KEY) && strlen(USER_EMAIL)) {
    String why;
    bool ok = signIn(why);
    report("Sign in", ok ? "PASS" : "FAIL", why);
    if (!ok) goto done;
  } else {
    report("Sign in", "SKIP", "API_KEY empty: using open database rules");
  }

  {
    // Build the path from the MAC now that Wi-Fi is running (before that it reads all zeros).
    String mac = WiFi.macAddress();
    mac.replace(":", "");
    nodePath = "/unit_tests/" + mac;

    String out;
    long value = (long)(esp_random() % 1000000);
    String path = nodePath;

    // 4. Write
    String rec = String("{\"value\":") + value + ",\"status\":\"written\",\"board\":\"" +
                 WiFi.macAddress() + "\",\"uptime_ms\":" + millis() + "}";
    int code = request("PUT", dbUrl(path), rec, out);
    bool wOk = (code == 200);
    report("Write", wOk ? "PASS" : "FAIL",
           wOk ? String("PUT ") + path + "  value=" + value : explainHttp(code, out));
    if (!wOk) goto done;

    // 5. Read back
    code = request("GET", dbUrl(path), "", out);
    bool found;
    long got = jsonLong(out, "value", found);
    bool rOk = (code == 200 && found && got == value);
    report("Read back", rOk ? "PASS" : "FAIL",
           rOk ? String("GET value=") + got + " matches"
               : (code == 200 ? String("mismatch: got ") + out.substring(0, 60) : explainHttp(code, out)));

    // 6. Update
    code = request("PATCH", dbUrl(path), "{\"status\":\"updated\"}", out);
    String st;
    if (code == 200) { request("GET", dbUrl(path + "/status"), "", out); st = out; st.trim(); }
    bool uOk = (st == "\"updated\"");
    report("Update", uOk ? "PASS" : "FAIL",
           uOk ? String("PATCH status -> \"updated\" confirmed") : String("status is ") + st);

    // 7. Delete
    code = request("DELETE", dbUrl(path), "", out);
    String after;
    if (code == 200) { request("GET", dbUrl(path), "", after); after.trim(); }
    bool dOk = (after == "null");
    report("Delete", dOk ? "PASS" : "FAIL",
           dOk ? String("record removed (reads null)") : String("still there: ") + after.substring(0, 40));

    // 8. Latency
    float avg = latencyN ? latencySum / (float)latencyN : 0;
    report("Latency", (latencyN && avg < 3000) ? "PASS" : "FAIL",
           String(latencyN) + " requests, avg " + String(avg, 0) + " ms");
  }

done:
  Serial.println("--------------------------------------------------");
  Serial.printf("%d pass, %d fail, %d skip\n", passCnt, failCnt, skipCnt);
  Serial.printf("RESULT: %s\n", failCnt == 0 ? "*** PASS ***" : "*** FAIL ***");
  Serial.println("==================================================\n");
}

// ---------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nESP32 Firebase test");
  tls.setInsecure();     // skip certificate check (fine for a unit test; no CA bundle needed)
  runTest();
  Serial.println("Commands: t = run test again");
}

void loop() {
  if (Serial.available()) {
    char c = Serial.read();
    if (c == 't' || c == 'T') { runTest(); Serial.println("Commands: t = run test again"); }
  }
}
