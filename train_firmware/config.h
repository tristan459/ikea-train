// config.h - everything that differs between boards or that we may want to tune.
// The same code runs on the bench board (ESP32-WROOM-32) and the final train
// board (ESP32-C3-Zero). Pins are chosen below by chip type.

#pragma once
#include <Arduino.h>

#define FIRMWARE_VERSION "0.3.1"

// ---- Hardware fitted (0 = not wired yet, the code skips it) -----------------
#define HAS_MOTOR   0
#define HAS_SLIDER  0
#define HAS_BATTERY 0
// HAS_PIEZO is set per board, below

// ---- Pins -------------------------------------------------------------------
#if CONFIG_IDF_TARGET_ESP32C3
  // Final train board: Waveshare ESP32-C3-Zero (see "Final train wiring.pdf")
  #define BOARD_LABEL       "ESP32-C3 train board"
  #define UPDATE_FILE       "train-esp32c3.bin"
  #define HAS_PIEZO         0
  #define PIN_HEADLIGHT     6
  #define PIN_MOTOR_ENABLE  3
  #define PIN_MOTOR_PHASE   4
  #define PIN_DRIVER_POWER  5
  #define PIN_BATTERY       0
  #define PIN_SLIDER        1
  #define PIN_PIEZO         7
#else
  // Bench board: duinotech ESP32-WROOM-32 (see "Bench wiring guide.pdf")
  #define BOARD_LABEL       "ESP32 bench board"
  #define UPDATE_FILE       "train-esp32.bin"
  #define HAS_PIEZO         1     // bench step 1: piezo on IO33
  #define PIN_HEADLIGHT     2     // test LED for now; the bench guide uses 32
  #define PIN_MOTOR_ENABLE  27
  #define PIN_MOTOR_DIR_A   25
  #define PIN_MOTOR_DIR_B   26
  #define PIN_PIEZO         33
#endif

// ---- Bluetooth --------------------------------------------------------------
#define SERVICE_UUID   "7a1e0001-3f2b-4c6d-9e10-5b0c2d7a4e11"
#define DRIVE_UUID     "7a1e0002-3f2b-4c6d-9e10-5b0c2d7a4e11"  // phone -> train, driving
#define STATUS_UUID    "7a1e0003-3f2b-4c6d-9e10-5b0c2d7a4e11"  // train -> phone, state
#define SETTINGS_UUID  "7a1e0004-3f2b-4c6d-9e10-5b0c2d7a4e11"  // phone -> train, grown-up settings (encrypted)
#define REPLY_UUID     "7a1e0005-3f2b-4c6d-9e10-5b0c2d7a4e11"  // train -> phone, settings answers

#define MAX_PHONES 2                    // two devices may drive one train

// ---- Timings (milliseconds unless the name says otherwise) ------------------
#define DRIVE_SILENCE_STOP_MS   1000    // stop if no drive command for this long
#define STATUS_EVERY_MS         1000
#define WIFI_JOIN_TIMEOUT_MS    20000
#define UPDATE_MODE_MINUTES     10      // Wi-Fi switches itself off after this
#define MAX_NETWORKS_LISTED     12

// ---- Updates the train fetches for itself -----------------------------------
// The train only ever downloads from this address (it is not sent by the phone).
// GitHub builds the files there from the code in the repository.
#define UPDATE_BASE_URL         "https://tristan459.github.io/ikea-train/fw/"
#define UPDATE_VERSION_FILE     "version.txt"
#define NEW_CODE_TRIAL_MS       15000   // new code must run this long or the train goes back to the old code
