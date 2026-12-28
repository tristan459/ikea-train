// IKEA train firmware. Identical code goes on every train.
//
// What this version does:
//   - Bluetooth link to the phone page (up to two phones, encrypted and bonded).
//   - Settings kept on the board: train name, Wi-Fi network and password.
//   - Wi-Fi is OFF in normal play. The page can ask the train to scan for
//     networks, save one, and switch on "update mode" so new code can be
//     loaded over Wi-Fi from the Arduino IDE.
//   - The train can also fetch new code for itself from GitHub over Wi-Fi.
//     If new code does not start properly, the train goes back to the old code.
//   - Headlight on/off, and the throttle value with its safety timeout
//     (no motor is driven until HAS_MOTOR is set in config.h).
//   - Sounds on a piezo where one is fitted: a hello chirp at start-up, three
//     horns to choose from, and two repeating sounds (forward chug, reverse beeper).
//
// The Wi-Fi password is never printed to the Serial Monitor and never sent
// back to a phone.

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <NetworkClientSecure.h>
#include <esp_ota_ops.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <BLESecurity.h>
#include "config.h"

// ============================================================================
// State
// ============================================================================

Preferences store;

String trainName;        // shown on the phone
String hostName;         // name on the Wi-Fi network, e.g. ikea-train-2463
String savedSsid;        // empty = no Wi-Fi saved
String savedPass;

volatile int8_t  throttle = 0;          // -100..100
volatile bool    headlight = false;
volatile uint32_t lastDriveMs = 0;
volatile int     phonesConnected = 0;
volatile bool    statusDue = true;

BLECharacteristic* statusChar = nullptr;
BLECharacteristic* replyChar  = nullptr;

// Settings requests arrive on the Bluetooth task and are handled in loop().
struct Request { char text[224]; };
QueueHandle_t requests;

// Wi-Fi jobs, run one at a time from loop().
enum WifiJob { JOB_IDLE, JOB_SCANNING, JOB_JOINING, JOB_UPDATE_CONNECTING, JOB_UPDATE_READY, JOB_FETCH_CONNECTING };
WifiJob  wifiJob = JOB_IDLE;
uint32_t wifiJobStarted = 0;
bool     updateWanted = false;     // update mode asked for and not yet switched off
bool     otaRunning = false;
bool     otaBegun = false;
String   pendingSsid, pendingPass; // being tried by JOB_JOINING
volatile uint8_t lastWifiFailReason = 0;
int      lastOtaPercent = -1;
bool     newCodeOnTrial = false;   // true until this code has run long enough to be kept
bool     bluetoothDown = false;    // Bluetooth was shut down to make room for a download
String   lastFetchNote;            // how the last self-update went, shown on the phone

// Sounds: a list of notes. Each note is a pitch in hertz (0 = silence), a length
// in milliseconds, and an optional second pitch: when that is set the piezo flips
// quickly between the two, which sounds like a two-tone horn. Length 0 ends the list.
struct Note { uint16_t hz; uint16_t ms; uint16_t hz2; };
const Note SOUND_HELLO[]   = { {1500, 70, 0}, {0, 40, 0}, {2000, 110, 0}, {0, 0, 0} };
const Note SOUND_HORN_1[]  = { {277, 180, 330}, {0, 80, 0}, {277, 550, 330}, {0, 0, 0} };   // low two-tone
const Note SOUND_HORN_2[]  = { {185, 200, 0}, {0, 80, 0}, {185, 600, 0}, {0, 0, 0} };       // deep single tone
const Note SOUND_HORN_3[]  = { {370, 180, 466}, {0, 80, 0}, {370, 550, 466}, {0, 0, 0} };   // mid two-tone
const Note SOUND_CHUG[]    = { {130, 50, 0}, {0, 130, 0}, {110, 35, 0}, {0, 145, 0}, {110, 35, 0}, {0, 145, 0}, {110, 35, 0}, {0, 145, 0}, {0, 0, 0} };
const Note SOUND_REVERSE[] = { {1000, 350, 0}, {0, 350, 0}, {0, 0, 0} };
#define WARBLE_MS 15               // how fast a two-tone note flips between its pitches
const Note* playing = nullptr;     // the sound being played, or nullptr
const Note* repeating = nullptr;   // a sound that starts again whenever nothing else is playing
int      noteIndex = 0;
uint32_t noteEnds = 0;
uint32_t warbleFlips = 0;
bool     warbleHigh = false;
uint8_t  repeatMode = 0;           // 0 = none, 1 = forward chug, 2 = reverse beeper
volatile uint8_t soundWanted = 0;  // set by the phone: 1 to 3 = the three horns
volatile uint8_t repeatWanted = 255;  // set by the phone: a repeatMode value, 255 = no change

// Tell the board package that we decide when new code is "good" (see loop()).
extern "C" bool verifyRollbackLater() { return true; }

// ============================================================================
// Small helpers
// ============================================================================

uint16_t chipTag() { return (uint16_t)(ESP.getEfuseMac() >> 32); }

void setHeadlight(bool on) {
  headlight = on;
  digitalWrite(PIN_HEADLIGHT, on ? HIGH : LOW);
  statusDue = true;
}

void applyMotor() {
#if HAS_MOTOR
  // Motor drive goes here when the driver is wired.
#endif
}

void setThrottle(int value) {
  throttle = (int8_t)constrain(value, -100, 100);
  applyMotor();
  statusDue = true;
}

void startSound(const Note* sound) {
#if HAS_PIEZO
  playing = sound;
  noteIndex = -1;
  noteEnds = 0;
#endif
}

void soundOff() {
#if HAS_PIEZO
  ledcWriteTone(PIN_PIEZO, 0);
  playing = nullptr;
#endif
}

// Stops the repeating sound as well as whatever is playing.
void allSoundOff() {
  repeating = nullptr;
  repeatMode = 0;
  soundOff();
  statusDue = true;
}

// Plays the current sound one note at a time without holding anything else up.
void soundLoop() {
#if HAS_PIEZO
  if (repeatWanted != 255) {
    uint8_t mode = repeatWanted;
    repeatWanted = 255;
    repeatMode = (mode == 1 || mode == 2) ? mode : 0;
    repeating = repeatMode == 1 ? SOUND_CHUG : repeatMode == 2 ? SOUND_REVERSE : nullptr;
    if (playing == SOUND_CHUG || playing == SOUND_REVERSE) soundOff();
    statusDue = true;
  }
  if (soundWanted) {
    uint8_t which = soundWanted;
    soundWanted = 0;
    if (which == 1)      startSound(SOUND_HORN_1);
    else if (which == 2) startSound(SOUND_HORN_2);
    else if (which == 3) startSound(SOUND_HORN_3);
  }
  if (!playing) {
    if (!repeating) return;
    startSound(repeating);
  }
  uint32_t now = millis();
  if (noteIndex >= 0 && now < noteEnds) {
    const Note& current = playing[noteIndex];
    if (current.hz2 && now >= warbleFlips) {
      warbleHigh = !warbleHigh;
      warbleFlips = now + WARBLE_MS;
      ledcWriteTone(PIN_PIEZO, warbleHigh ? current.hz2 : current.hz);
    }
    return;
  }
  noteIndex++;
  const Note& note = playing[noteIndex];
  if (note.ms == 0) { soundOff(); return; }
  ledcWriteTone(PIN_PIEZO, note.hz);
  warbleHigh = false;
  warbleFlips = now + WARBLE_MS;
  noteEnds = now + note.ms;
#endif
}

// Send one line of text to the phone on the settings-reply channel.
void reply(const String& line) {
  if (bluetoothDown || !replyChar || phonesConnected == 0) return;
  replyChar->setValue(line);
  replyChar->notify();
  delay(12);                       // let the radio send it before the next one
}

String field(const String& text, int index) {
  int start = 0;
  for (int i = 0; i < index; i++) {
    int tab = text.indexOf('\t', start);
    if (tab < 0) return "";
    start = tab + 1;
  }
  int end = text.indexOf('\t', start);
  return end < 0 ? text.substring(start) : text.substring(start, end);
}

void sendInfo() {
  reply(String("INFO\t") + FIRMWARE_VERSION + "\t" + trainName + "\t" + savedSsid + "\t" + BOARD_LABEL + "\t" + hostName + "\t" + lastFetchNote);
}

void sendStatus() {
  if (bluetoothDown || !statusChar) return;
  uint32_t secs = millis() / 1000;
  uint8_t flags = 0;
  if (headlight)                        flags |= 0x01;
  if (updateWanted)                     flags |= 0x02;
  if (wifiJob == JOB_UPDATE_READY)      flags |= 0x04;
  if (savedSsid.length() > 0)           flags |= 0x08;
  if (otaRunning)                       flags |= 0x10;
#if HAS_PIEZO
  flags |= 0x20;                        // this train can make sounds
  if (repeatMode == 1)                  flags |= 0x40;
  if (repeatMode == 2)                  flags |= 0x80;
#endif
  uint8_t msg[8] = {
    1,                                  // layout version of this message
    flags,
    (uint8_t)throttle,
    (uint8_t)(secs & 0xFF), (uint8_t)((secs >> 8) & 0xFF), (uint8_t)((secs >> 16) & 0xFF), (uint8_t)((secs >> 24) & 0xFF),
    255                                 // battery level, 255 = not fitted
  };
  statusChar->setValue(msg, sizeof(msg));
  if (phonesConnected > 0) statusChar->notify();
}

// ============================================================================
// Wi-Fi: scan, join, update mode
// ============================================================================

void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    lastWifiFailReason = info.wifi_sta_disconnected.reason;
  }
}

String wifiFailText() {
  switch (lastWifiFailReason) {
    case WIFI_REASON_NO_AP_FOUND:              return "network not found";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:              return "wrong password";
    default:                                   return "could not join (code " + String(lastWifiFailReason) + ")";
  }
}

bool wifiBusy() {
  return wifiJob == JOB_SCANNING || wifiJob == JOB_JOINING || wifiJob == JOB_UPDATE_CONNECTING || wifiJob == JOB_FETCH_CONNECTING;
}

void wifiOff() {
  if (otaBegun) { ArduinoOTA.end(); otaBegun = false; }
  WiFi.scanDelete();
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  wifiJob = JOB_IDLE;
  statusDue = true;
}

// After a scan or a join test: go back to update mode if it was on, else off.
void wifiRest() {
  if (updateWanted && savedSsid.length() > 0) {
    if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == savedSsid) {
      wifiJob = JOB_UPDATE_READY;
    } else {
      startUpdateMode();
    }
  } else {
    wifiOff();
  }
}

void startScan() {
  if (wifiBusy()) {
    reply("ERR\tbusy with Wi-Fi, try again in a moment");
    return;
  }
  Serial.println("Wi-Fi: scanning for networks");
  WiFi.mode(WIFI_STA);
  WiFi.scanDelete();
  if (WiFi.scanNetworks(true) == WIFI_SCAN_FAILED) {   // true = in the background
    reply("SCAN\tfail");
    wifiRest();
    return;
  }
  wifiJob = JOB_SCANNING;
  wifiJobStarted = millis();
  reply("SCAN\tbegin");
}

void finishScan(int found) {
  // Strongest first, each network name once, hidden networks skipped.
  int order[64];
  int count = min(found, 64);
  for (int i = 0; i < count; i++) order[i] = i;
  for (int i = 0; i < count; i++)
    for (int j = i + 1; j < count; j++)
      if (WiFi.RSSI(order[j]) > WiFi.RSSI(order[i])) { int t = order[i]; order[i] = order[j]; order[j] = t; }

  String sent[MAX_NETWORKS_LISTED];
  int listed = 0;
  for (int i = 0; i < count && listed < MAX_NETWORKS_LISTED; i++) {
    String name = WiFi.SSID(order[i]);
    if (name.length() == 0) continue;
    bool repeat = false;
    for (int k = 0; k < listed; k++) if (sent[k] == name) repeat = true;
    if (repeat) continue;
    sent[listed++] = name;
    bool locked = WiFi.encryptionType(order[i]) != WIFI_AUTH_OPEN;
    reply("NET\t" + name + "\t" + String(WiFi.RSSI(order[i])) + "\t" + (locked ? "1" : "0"));
  }
  reply("SCAN\tend\t" + String(listed));
  Serial.printf("Wi-Fi: scan found %d networks, listed %d\n", found, listed);
  WiFi.scanDelete();
  wifiRest();
}

void startJoin(const String& ssid, const String& pass) {
  if (wifiBusy()) {
    reply("ERR\tbusy with Wi-Fi, try again in a moment");
    return;
  }
  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 63) {
    reply("WIFI\tfail\tname or password is the wrong length");
    return;
  }
  if (otaBegun) { ArduinoOTA.end(); otaBegun = false; }
  pendingSsid = ssid;
  pendingPass = pass;
  lastWifiFailReason = 0;
  Serial.print("Wi-Fi: trying to join \""); Serial.print(ssid); Serial.println("\"");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, false);
  delay(50);
  WiFi.setHostname(hostName.c_str());
  WiFi.begin(ssid.c_str(), pass.c_str());
  wifiJob = JOB_JOINING;
  wifiJobStarted = millis();
  reply("WIFI\tjoining\t" + ssid);
}

void startUpdateMode() {
  if (savedSsid.length() == 0) {
    updateWanted = false;
    reply("UPDATE\tfail\tno Wi-Fi saved yet");
    return;
  }
  updateWanted = true;
  lastWifiFailReason = 0;
  Serial.print("Update mode: joining \""); Serial.print(savedSsid); Serial.println("\"");
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(hostName.c_str());
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  wifiJob = JOB_UPDATE_CONNECTING;
  wifiJobStarted = millis();
  reply("UPDATE\tjoining\t" + savedSsid);
  statusDue = true;
}

void stopUpdateMode(const char* why) {
  updateWanted = false;
  wifiOff();
  Serial.printf("Update mode: off (%s)\n", why);
  reply(String("UPDATE\toff\t") + why);
}

void beginOta() {
  ArduinoOTA.setHostname(hostName.c_str());
  ArduinoOTA.onStart([]() {
    otaRunning = true;
    lastOtaPercent = -1;
    setThrottle(0);
    Serial.println("Update: new code arriving");
    reply("UPDATE\tloading\t0");
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    int percent = total ? (int)((done * 100ULL) / total) : 0;
    if (percent / 10 != lastOtaPercent / 10 || lastOtaPercent < 0) {
      lastOtaPercent = percent;
      reply("UPDATE\tloading\t" + String(percent));
    }
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("Update: finished, restarting");
    reply("UPDATE\tdone");
    delay(150);
  });
  ArduinoOTA.onError([](ota_error_t error) {
    otaRunning = false;
    Serial.printf("Update: failed, error %u\n", (unsigned)error);
    reply("UPDATE\terror\t" + String((unsigned)error));
  });
  ArduinoOTA.begin();
  otaBegun = true;
}

// ---- The train fetches its own update from GitHub ---------------------------

void startFetch() {
  if (wifiBusy() || otaRunning) { reply("ERR\tbusy with Wi-Fi, try again in a moment"); return; }
  if (savedSsid.length() == 0)  { reply("FETCH\tfail\tno Wi-Fi saved yet"); return; }
  setThrottle(0);
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == savedSsid) {
    runFetch();
    return;
  }
  lastWifiFailReason = 0;
  Serial.print("Fetch update: joining \""); Serial.print(savedSsid); Serial.println("\"");
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(hostName.c_str());
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  wifiJob = JOB_FETCH_CONNECTING;
  wifiJobStarted = millis();
  reply("FETCH\tjoining\t" + savedSsid);
}

String memoryNote() {
  return "free memory " + String(ESP.getFreeHeap() / 1024) + " KB, largest piece " + String(ESP.getMaxAllocHeap() / 1024) + " KB";
}

void noteFetch(const String& note) {
  lastFetchNote = note;
  store.putString("fetchnote", note);
}

// Asks GitHub which version is published. Returns "" and fills `why` if it could not.
String readPublishedVersion(String& why, bool& couldNotConnect) {
  couldNotConnect = false;
  NetworkClientSecure web;
  web.useBuiltinCACertBundle();            // checks it really is GitHub answering
  HTTPClient http;
  http.setTimeout(10000);
  if (!http.begin(web, String(UPDATE_BASE_URL) + UPDATE_VERSION_FILE)) { why = "could not start the request"; return ""; }
  int code = http.GET();
  if (code != 200) {
    char detail[96] = "";
    web.lastError(detail, sizeof(detail));
    http.end();
    couldNotConnect = (code < 0);
    why = "could not read the published version (code " + String(code) + (detail[0] ? String(", ") + detail : String("")) + "; " + memoryNote() + ")";
    return "";
  }
  String published = http.getString();
  http.end();
  published.trim();
  if (published.length() == 0 || published.length() > 16) { why = "the published version looks wrong"; return ""; }
  return published;
}

// The bench board cannot hold Bluetooth, Wi-Fi and a secure download at once.
// When that is the problem, Bluetooth is shut down for the download and the
// train restarts afterwards whatever happens. The outcome is kept for the phone.
void goQuiet() {
  Serial.println("Fetch update: not enough memory with Bluetooth on, switching Bluetooth off for the download");
  reply("FETCH\tquiet");
  noteFetch("started with Bluetooth off; no result recorded yet");
  delay(600);                              // let the phone receive that
  allSoundOff();
  bluetoothDown = true;
  BLEDevice::deinit(true);
  delay(300);
  Serial.print("Fetch update: Bluetooth is off, "); Serial.println(memoryNote());
}

// Runs to the end in one go (about half a minute).
void runFetch() {
  reply("FETCH\tchecking");
  Serial.print("Fetch update: asking GitHub which version is published, "); Serial.println(memoryNote());

  String why;
  bool couldNotConnect = false;
  String published = readPublishedVersion(why, couldNotConnect);
  if (published.length() == 0 && couldNotConnect && !bluetoothDown) {
    Serial.print("Fetch update: first try failed, "); Serial.println(why);
    goQuiet();
    published = readPublishedVersion(why, couldNotConnect);
  }
  if (published.length() == 0) {
    Serial.print("Fetch update: "); Serial.println(why);
    noteFetch("failed: " + why);
    if (bluetoothDown) { delay(300); ESP.restart(); }
    reply("FETCH\tfail\t" + why);
    wifiRest();
    return;
  }
  if (published == FIRMWARE_VERSION) {
    Serial.println("Fetch update: already up to date");
    noteFetch("already up to date at " + published);
    if (bluetoothDown) { delay(300); ESP.restart(); }
    reply("FETCH\tsame\t" + published);
    wifiRest();
    return;
  }

  Serial.print("Fetch update: downloading version "); Serial.println(published);
  reply("FETCH\tloading\t" + published + "\t0");
  otaRunning = true;
  lastOtaPercent = -1;
  static String fetching;
  fetching = published;

  NetworkClientSecure web;
  web.useBuiltinCACertBundle();
  HTTPUpdate updater(20000);
  updater.rebootOnUpdate(false);
  updater.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  updater.onProgress([](int done, int total) {
    int percent = total > 0 ? (int)((done * 100LL) / total) : 0;
    if (percent / 10 != lastOtaPercent / 10 || lastOtaPercent < 0) {
      lastOtaPercent = percent;
      Serial.printf("Fetch update: %d%%\n", percent);
      reply("FETCH\tloading\t" + fetching + "\t" + String(percent));
    }
  });
  t_httpUpdate_return result = updater.update(web, String(UPDATE_BASE_URL) + UPDATE_FILE);
  otaRunning = false;

  if (result == HTTP_UPDATE_OK) {
    Serial.println("Fetch update: new code stored, restarting");
    noteFetch("downloaded " + published + (bluetoothDown ? " (with Bluetooth off)" : ""));
    reply("FETCH\tdone\t" + published);
    delay(400);
    ESP.restart();
  } else {
    why = updater.getLastErrorString() + " (" + memoryNote() + ")";
    Serial.print("Fetch update: failed, "); Serial.println(why);
    noteFetch("failed: " + why);
    if (bluetoothDown) { delay(300); ESP.restart(); }
    reply("FETCH\tfail\t" + why);
    wifiRest();
  }
}

void wifiLoop() {
  uint32_t now = millis();
  switch (wifiJob) {
    case JOB_IDLE:
      break;

    case JOB_SCANNING: {
      int result = WiFi.scanComplete();
      if (result >= 0) finishScan(result);
      else if (result == WIFI_SCAN_FAILED || now - wifiJobStarted > 15000) {
        reply("SCAN\tfail");
        wifiRest();
      }
      break;
    }

    case JOB_JOINING:
      if (WiFi.status() == WL_CONNECTED) {
        savedSsid = pendingSsid;
        savedPass = pendingPass;
        store.putString("ssid", savedSsid);
        store.putString("pass", savedPass);
        pendingPass = "";
        Serial.print("Wi-Fi: joined and saved. Address "); Serial.println(WiFi.localIP());
        reply("WIFI\tok\t" + savedSsid + "\t" + WiFi.localIP().toString());
        sendInfo();
        wifiRest();
      } else if (now - wifiJobStarted > WIFI_JOIN_TIMEOUT_MS) {
        pendingPass = "";
        Serial.print("Wi-Fi: could not join, "); Serial.println(wifiFailText());
        reply("WIFI\tfail\t" + wifiFailText());
        WiFi.disconnect(true, false);
        wifiRest();
      }
      break;

    case JOB_UPDATE_CONNECTING:
      if (WiFi.status() == WL_CONNECTED) {
        beginOta();
        wifiJob = JOB_UPDATE_READY;
        wifiJobStarted = now;
        Serial.print("Update mode: ready at "); Serial.print(WiFi.localIP());
        Serial.print(" as "); Serial.println(hostName);
        reply("UPDATE\ton\t" + WiFi.localIP().toString() + "\t" + hostName);
        statusDue = true;
      } else if (now - wifiJobStarted > WIFI_JOIN_TIMEOUT_MS) {
        String why = wifiFailText();
        updateWanted = false;
        wifiOff();
        Serial.print("Update mode: could not join, "); Serial.println(why);
        reply("UPDATE\tfail\t" + why);
      }
      break;

    case JOB_FETCH_CONNECTING:
      if (WiFi.status() == WL_CONNECTED) {
        wifiJob = JOB_IDLE;
        runFetch();
      } else if (now - wifiJobStarted > WIFI_JOIN_TIMEOUT_MS) {
        String why = wifiFailText();
        Serial.print("Fetch update: could not join, "); Serial.println(why);
        reply("FETCH\tfail\t" + why);
        wifiRest();
      }
      break;

    case JOB_UPDATE_READY:
      ArduinoOTA.handle();
      if (!otaRunning && now - wifiJobStarted > (uint32_t)UPDATE_MODE_MINUTES * 60000UL) {
        stopUpdateMode("timed out");
      }
      break;
  }
}

// ============================================================================
// Settings requests from the phone (text, tab-separated)
// ============================================================================

void handleRequest(const String& text) {
  String verb = field(text, 0);

  if (verb == "INFO") {
    sendInfo();
    if (wifiJob == JOB_UPDATE_READY) reply("UPDATE\ton\t" + WiFi.localIP().toString() + "\t" + hostName);

  } else if (verb == "SCAN") {
    startScan();

  } else if (verb == "JOIN") {
    startJoin(field(text, 1), field(text, 2));

  } else if (verb == "FORGET") {
    if (updateWanted) stopUpdateMode("Wi-Fi forgotten");
    savedSsid = ""; savedPass = "";
    store.remove("ssid"); store.remove("pass");
    Serial.println("Wi-Fi: saved network forgotten");
    reply("WIFI\tforgotten");
    sendInfo();

  } else if (verb == "UPDATE") {
    if (field(text, 1) == "1") {
      if (wifiJob == JOB_UPDATE_READY) reply("UPDATE\ton\t" + WiFi.localIP().toString() + "\t" + hostName);
      else if (wifiJob != JOB_IDLE)    reply("ERR\tbusy with Wi-Fi, try again in a moment");
      else                             startUpdateMode();
    } else {
      stopUpdateMode("switched off");
    }

  } else if (verb == "FETCH") {
    startFetch();

  } else if (verb == "NAME") {
    String name = field(text, 1);
    name.trim();
    if (name.length() < 1 || name.length() > 20) { reply("ERR\tname must be 1 to 20 letters"); return; }
    trainName = name;
    store.putString("name", trainName);
    Serial.print("Name changed to \""); Serial.print(trainName); Serial.println("\" (shown in the picker after a restart)");
    reply("NAME\tok");
    sendInfo();

  } else if (verb == "RESTART") {
    reply("RESTART\tok");
    Serial.println("Restart asked for by the phone");
    delay(300);
    ESP.restart();

  } else {
    reply("ERR\tunknown request");
  }
}

// ============================================================================
// Bluetooth
// ============================================================================

class LinkEvents : public BLEServerCallbacks {
  void onConnect(BLEServer* server) override {
    phonesConnected = phonesConnected + 1;
    statusDue = true;
    Serial.printf("Phone connected (%d now)\n", (int)phonesConnected);
    if (phonesConnected < MAX_PHONES) BLEDevice::startAdvertising();   // leave room for the second phone
  }
  void onDisconnect(BLEServer* server) override {
    if (phonesConnected > 0) phonesConnected = phonesConnected - 1;
    Serial.printf("Phone disconnected (%d left)\n", (int)phonesConnected);
    if (phonesConnected == 0) repeatWanted = 0;      // no phone, no repeating sound
    BLEDevice::startAdvertising();
  }
};

// Drive commands: first byte is the command.
//   1, speed   speed is a signed byte, -100 (full reverse) to 100 (full forward)
//   2, on      headlight, 0 or 1
//   3          stop
//   4, sound   play a sound once: 1, 2 or 3 = the three horns
//   5, sound   repeating sound: 0 = none, 1 = forward chug, 2 = reverse beeper
class DriveEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    size_t len = c->getLength();
    uint8_t* data = c->getData();
    if (len < 1 || !data) return;
    switch (data[0]) {
      case 1: if (len >= 2) { setThrottle((int8_t)data[1]); lastDriveMs = millis(); } break;
      case 2: if (len >= 2) setHeadlight(data[1] != 0); break;
      case 3: setThrottle(0); break;
      case 4: if (len >= 2) soundWanted = data[1]; break;
      case 5: if (len >= 2) repeatWanted = data[1]; break;
    }
  }
};

class SettingsEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    Request r;
    String value = c->getValue();
    size_t n = min((size_t)value.length(), sizeof(r.text) - 1);
    memcpy(r.text, value.c_str(), n);
    r.text[n] = 0;
    xQueueSend(requests, &r, 0);
    c->setValue("");                 // do not leave a password sitting in the Bluetooth stack
  }
};

void startBluetooth() {
  BLEDevice::init(trainName.c_str());
  BLEDevice::setMTU(517);

  // Encrypt the link and remember each phone, with no code to type ("just works").
  BLESecurity::setCapability(ESP_IO_CAP_NONE);
  BLESecurity::setAuthenticationMode(true, false, true);   // bond, no passkey, secure connections

  BLEServer* server = BLEDevice::createServer();
  server->setCallbacks(new LinkEvents());
  server->advertiseOnDisconnect(false);                    // we restart advertising ourselves

  BLEService* service = server->createService(BLEUUID(SERVICE_UUID), 24);

  BLECharacteristic* driveChar = service->createCharacteristic(
      DRIVE_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  driveChar->setCallbacks(new DriveEvents());

  statusChar = service->createCharacteristic(
      STATUS_UUID, BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);

  BLECharacteristic* settingsChar = service->createCharacteristic(
      SETTINGS_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_ENC);
  settingsChar->setAccessPermissions(ESP_GATT_PERM_WRITE_ENCRYPTED);   // Wi-Fi password only over an encrypted link
  settingsChar->setCallbacks(new SettingsEvents());

  replyChar = service->createCharacteristic(REPLY_UUID, BLECharacteristic::PROPERTY_NOTIFY);

#if defined(CONFIG_BLUEDROID_ENABLED)
  statusChar->addDescriptor(new BLE2902());
  replyChar->addDescriptor(new BLE2902());
#endif

  service->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

// ============================================================================
// Setup and loop
// ============================================================================

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.printf("IKEA train firmware %s, built %s %s, %s\n", FIRMWARE_VERSION, __DATE__, __TIME__, BOARD_LABEL);

  pinMode(PIN_HEADLIGHT, OUTPUT);
  digitalWrite(PIN_HEADLIGHT, LOW);
#if HAS_PIEZO
  ledcAttach(PIN_PIEZO, 2000, 10);
  ledcWriteTone(PIN_PIEZO, 0);
#endif

  char buf[32];
  snprintf(buf, sizeof(buf), "IKEA Train %04X", chipTag());
  String defaultName = buf;
  snprintf(buf, sizeof(buf), "ikea-train-%04x", chipTag());
  hostName = buf;

  store.begin("train", false);
  trainName = store.getString("name", defaultName);
  savedSsid = store.getString("ssid", "");
  savedPass = store.getString("pass", "");
  lastFetchNote = store.getString("fetchnote", "");

  requests = xQueueCreate(4, sizeof(Request));

  WiFi.persistent(false);            // we keep the Wi-Fi details ourselves
  WiFi.onEvent(onWifiEvent);
  WiFi.mode(WIFI_OFF);

  startBluetooth();

  // Was this code just loaded by an update? Then it is on trial for a few seconds.
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t imageState;
  if (running && esp_ota_get_state_partition(running, &imageState) == ESP_OK && imageState == ESP_OTA_IMG_PENDING_VERIFY) {
    newCodeOnTrial = true;
    Serial.println("New code on trial: it will be kept once it has run for a few seconds");
  }

  Serial.print("Name: \""); Serial.print(trainName); Serial.println("\"");
  Serial.print("Saved Wi-Fi: "); Serial.println(savedSsid.length() ? savedSsid : String("none"));
  if (lastFetchNote.length()) { Serial.print("Last self-update: "); Serial.println(lastFetchNote); }
  Serial.print("Memory: "); Serial.println(memoryNote());
  Serial.print("Bluetooth ready ("); Serial.print(BLEDevice::getBLEStackString()); Serial.println("). Waiting for a phone.");
  startSound(SOUND_HELLO);
}

void loop() {
  uint32_t now = millis();
  static uint32_t lastStatus = 0;

  // Safety: a moving train must keep hearing from a phone.
  if (throttle != 0 && now - lastDriveMs > DRIVE_SILENCE_STOP_MS) {
    setThrottle(0);
    Serial.println("No drive command for a second: stopped");
  }

  // New code that has started Bluetooth and kept running is good: keep it.
  // If it crashes or restarts before this point, the board goes back to the old code.
  if (newCodeOnTrial && now > NEW_CODE_TRIAL_MS) {
    newCodeOnTrial = false;
    esp_ota_mark_app_valid_cancel_rollback();
    Serial.println("New code kept");
  }

  Request r;
  while (xQueueReceive(requests, &r, 0) == pdTRUE) {
    handleRequest(String(r.text));
    memset(r.text, 0, sizeof(r.text));
  }

  wifiLoop();
  soundLoop();

  if (statusDue || now - lastStatus >= STATUS_EVERY_MS) {
    statusDue = false;
    lastStatus = now;
    sendStatus();
  }

  delay(5);
}
