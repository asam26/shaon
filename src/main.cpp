// Shaon · שעון -- a Jewish halachic smartwatch for Watchy v3
// Copyright (C) 2026 Andrew Samuels
// SPDX-License-Identifier: GPL-3.0-only

#include <Arduino.h>
#include <GxEPD2_BW.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <esp_sleep.h>
#include <esp_sntp.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <time.h>
#include <vector>
#include <math.h>
#include <Preferences.h>
#include <LittleFS.h>
#include "shaon_fonts.h"
#include "shaon_paleo.h"
#include "shaon_faces.h"

Preferences prefs;

// ---- Config ----
// Set through the WiFi/Location setup portal (startProvisioning()), stored in
// NVS, and loaded on a fresh boot. The WiFi defaults are deliberately EMPTY:
// this repo is public, so real credentials must only ever live in NVS.
//
// RTC_DATA_ATTR is essential here and for all cached state below: deep sleep
// resets every plain global to its initial value on each wake.
//
// Sizes: SSID 32 + null, WPA2 passphrase 63 + null, 5-digit US zip.
RTC_DATA_ATTR char wifiSsid[33] = "";
RTC_DATA_ATTR char wifiPassword[64] = "";
RTC_DATA_ATTR char zipCode[8] = "";   // empty = not yet configured, falls back to GEONAMEID
RTC_DATA_ATTR float currentLatitude = 37.44;
RTC_DATA_ATTR float currentLongitude = -122.14;
// Only for the configTime() call in syncClockFromNtp(). Displayed times use
// localUtcOffsetSec instead; time() itself is always true UTC.
const long GMT_OFFSET_SEC = -8 * 3600;
const int  DST_OFFSET_SEC = 3600;

// ---- Live UTC offset, learned from Hebcal ----
// Hebcal's zmanim timestamps carry the location's own UTC offset, daylight
// saving included, so it is captured on every zmanim fetch. That makes travel
// and DST work without any timezone rules here. The default is only a
// placeholder until the first fetch.
RTC_DATA_ATTR long localUtcOffsetSec = -7 * 3600;

// ---- Clock sanity floor ----
// Deep sleep keeps the clock running, but a power loss or hard reset starts it
// at 0. Any time() below this means NTP has not landed yet, and everything
// derived from the clock would be garbage.
#define MIN_PLAUSIBLE_EPOCH 1767225600L   // 2026-01-01T00:00:00Z
static bool clockIsSynced() { time_t t; time(&t); return t >= MIN_PLAUSIBLE_EPOCH; }

// ---- Button pins and roles ----
//   MENU_BTN_PIN (7) = bottom-left      BACK_BTN_PIN (6) = top-left
//   DOWN_BTN_PIN (8) = bottom-right     UP_BTN_PIN   (0) = top-right
//
// SCREENS 1-6 (currentScreen 0-5):
//   bottom-left   tap: previous screen
//   bottom-right  tap: next screen
//   top-left      tap: full refresh             hold 4s: power off
//   top-right     tap: toggle Hebrew/English    hold 4s: open shiviti mode
//
// SETTINGS (currentScreen 6):
//   bottom-left   tap: previous screen
//   bottom-right  tap: next screen
//   top-left      tap: cursor up                hold: activate row
//   top-right     tap: cursor down              hold: activate row
//
// SHIVITI MODE (overrides everything above):
//   top-left      previous page
//   top-right     next page
//   bottom pair   dismiss, back to screenBeforeShiviti
#define MENU_BTN_PIN 7
#define BACK_BTN_PIN 6
#define UP_BTN_PIN   0
#define DOWN_BTN_PIN 8
// ---- Hold thresholds ----
// The 4-second holds are long on purpose: both share a button with an everyday
// tap, so they must be impossible to trigger by accident. A release before the
// threshold always counts as a tap (see pressWasHold()).
#define SETTINGS_HOLD_MS 600
#define SHIVITI_HOLD_MS  4000
#define POWER_OFF_HOLD_MS 4000
#define POWER_ON_HOLD_MS  2000   // any button, while off

#define BTN_PIN_MASK ((1ULL<<MENU_BTN_PIN)|(1ULL<<BACK_BTN_PIN)|(1ULL<<UP_BTN_PIN)|(1ULL<<DOWN_BTN_PIN))

// ---- Button capture ----
// All four pins are sampled every BTN_SAMPLE_MS for as long as the watch is
// awake, so presses made while it is drawing or on WiFi are queued, not lost.
// setup() does not sleep until the queue is empty.
//
// Sampled, not interrupt-driven, on purpose: with edge interrupts, one missed
// release made a tap look like a button still held down. A change counts once
// it has held for BTN_STABLE_SAMPLES in a row.
#define BTN_SAMPLE_MS 5
#define BTN_STABLE_SAMPLES 4
#define BTN_QUEUE_SIZE 16
#define BTN_RELEASE_TIMEOUT_MS 5000
#define BTN_SETTLE_MS 50
static const uint8_t BTN_PINS[4] = {MENU_BTN_PIN, BACK_BTN_PIN, UP_BTN_PIN, DOWN_BTN_PIN};

struct ButtonPress {
  volatile uint8_t  pin;
  volatile uint32_t pressMs;
  volatile uint32_t releaseMs;
  volatile bool     released;
};
static ButtonPress btnQueue[BTN_QUEUE_SIZE];
static volatile uint32_t btnHead = 0;          // next slot to write
static volatile uint32_t btnTail = 0;          // next slot to read
static volatile bool     btnDown[4];           // debounced state
static uint8_t           btnChanged[4];        // samples in a row that disagree with it
static volatile int      btnOpenSlot[4] = {-1, -1, -1, -1};  // latest press per button

// Buttons still held when we gave up waiting for their release. Left out of
// the wake mask so a jammed button can't wake the watch in a tight loop.
RTC_DATA_ATTR uint64_t stuckButtonMask = 0;

static void pushButtonPress(int b, uint32_t pressMs) {
  if (btnHead - btnTail >= BTN_QUEUE_SIZE) return;
  int slot = btnHead % BTN_QUEUE_SIZE;
  btnQueue[slot].pin = BTN_PINS[b];
  btnQueue[slot].pressMs = pressMs;
  btnQueue[slot].releaseMs = 0;
  btnQueue[slot].released = false;
  btnOpenSlot[b] = slot;
  btnHead = btnHead + 1;
}

static void sampleButtons(void*) {
  uint32_t nowMs = millis();
  for (int b = 0; b < 4; b++) {
    bool down = digitalRead(BTN_PINS[b]) == LOW;
    if (down == btnDown[b]) { btnChanged[b] = 0; continue; }
    if (++btnChanged[b] < BTN_STABLE_SAMPLES) continue;
    btnChanged[b] = 0;
    btnDown[b] = down;
    uint32_t changedMs = nowMs - (BTN_STABLE_SAMPLES - 1) * BTN_SAMPLE_MS;
    if (down) {
      btnOpenSlot[b] = -1;
      pushButtonPress(b, changedMs);
    } else if (btnOpenSlot[b] >= 0) {
      btnQueue[btnOpenSlot[b]].releaseMs = changedMs;
      btnQueue[btnOpenSlot[b]].released = true;
      btnOpenSlot[b] = -1;
    }
  }
}

// Call as early as possible after wake. wakeStatus is the EXT1 wake mask (0
// for a timer wake or fresh boot).
void beginButtonCapture(uint64_t wakeStatus, bool freshBoot) {
  uint32_t nowMs = millis();
  for (int b = 0; b < 4; b++) {
    uint64_t bit = 1ULL << BTN_PINS[b];
    pinMode(BTN_PINS[b], INPUT_PULLUP);
    bool down = digitalRead(BTN_PINS[b]) == LOW;
    if (!down) stuckButtonMask &= ~bit;
    btnDown[b] = down;
    btnChanged[b] = 0;
    // A button can also go down in the moment between a timer wake and here.
    // On a fresh boot, a low pin is just the tail of the reset combo.
    bool pressed = (wakeStatus & bit) || (down && !freshBoot && !(stuckButtonMask & bit));
    if (pressed) {
      pushButtonPress(b, 0);   // pressed before millis() started counting
      if (!down) {             // and already let go: a quick tap
        btnQueue[btnOpenSlot[b]].releaseMs = nowMs;
        btnQueue[btnOpenSlot[b]].released = true;
        btnOpenSlot[b] = -1;
      }
    }
  }
  esp_timer_create_args_t args = {};
  args.callback = sampleButtons;
  args.name = "buttons";
  esp_timer_handle_t timer;
  if (esp_timer_create(&args, &timer) == ESP_OK) esp_timer_start_periodic(timer, BTN_SAMPLE_MS * 1000);
}

bool buttonPending() { return btnHead != btnTail; }
void discardButtonPresses() { btnTail = btnHead; }

// True if this press lasted at least thresholdMs. Returns early on release,
// so a tap is never delayed, and works for presses that began (or even
// ended) while the screen was still drawing.
bool pressWasHold(const ButtonPress& p, uint32_t thresholdMs) {
  while (true) {
    if (p.released) return p.releaseMs - p.pressMs >= thresholdMs;
    if (millis() - p.pressMs >= thresholdMs) return true;
    delay(BTN_SAMPLE_MS);
  }
}

// Sleep wakes on any button being LOW, so sleeping with one still held would
// wake straight back up and read the same press as a second tap. Returns
// false as soon as a new press arrives; true when it is safe to sleep.
bool waitForButtonsUp() {
  uint32_t start = millis(), upSince = start;
  while (true) {
    if (buttonPending()) return false;
    uint64_t held = 0;
    for (int b = 0; b < 4; b++) {
      if (digitalRead(BTN_PINS[b]) == LOW) held |= 1ULL << BTN_PINS[b];
    }
    held &= ~stuckButtonMask;
    // Up, and past any contact bounce, which would wake us as a second press.
    if (held) upSince = millis();
    else if (millis() - upSince >= BTN_SETTLE_MS) return true;
    if (millis() - start >= BTN_RELEASE_TIMEOUT_MS) {
      stuckButtonMask |= held;
      return true;
    }
    delay(BTN_SAMPLE_MS);
  }
}

// ---- WiFi / Location setup (captive portal) ----
#define SETUP_AP_SSID "Shaon-Setup"
IPAddress SETUP_AP_IP(192, 168, 4, 1);

// ---- Screen navigation ----
#define NUM_SCREENS 7
RTC_DATA_ATTR int currentScreen = 0;   // survives deep sleep, resets on power loss

// ---- Shiviti mode ----
// An overlay opened by holding top-right on any screen except Settings. Page 0
// is the shiviti; pages 1..22 are the Hebrew letters, alef..tav. It is not part
// of the screen rotation: dismissing it returns to screenBeforeShiviti.
RTC_DATA_ATTR bool shivitiMode = false;
RTC_DATA_ATTR int  shivitiIndex = 0;          // 0 = shiviti, 1..22 = alef..tav
RTC_DATA_ATTR int  screenBeforeShiviti = 0;   // where to return on dismiss
#define SHIVITI_LAST_PAGE 22
// The shiviti plus alef..tav. Paging wraps in both directions.
#define SHIVITI_PAGE_COUNT (SHIVITI_LAST_PAGE + 1)

// ---- Display / pins ----
#define DISPLAY_CS 33
#define DISPLAY_DC 34
#define DISPLAY_RES 35
#define DISPLAY_BUSY 36
#define SPI_MOSI 48
#define SPI_MISO 46
#define SPI_SCK 47

GxEPD2_BW<GxEPD2_154_GDEY0154D67, GxEPD2_154_GDEY0154D67::HEIGHT> display(
  GxEPD2_154_GDEY0154D67(DISPLAY_CS, DISPLAY_DC, DISPLAY_RES, DISPLAY_BUSY));
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;

// ---- Cached data that survives deep sleep ----
RTC_DATA_ATTR bool   haveData = false;
// Drives the retry schedule in setup() after a failed fetch. Reset to 0 on
// success, so the next failure starts again with quick retries.
RTC_DATA_ATTR int    dataFetchRetryCount = 0;
RTC_DATA_ATTR time_t sunriseEpoch = 0;
RTC_DATA_ATTR time_t sunsetEpoch = 0;
RTC_DATA_ATTR time_t alotEpoch = 0;          // עלות השחר — dawn
RTC_DATA_ATTR time_t sofZmanShmaEpoch = 0;   // סוף זמן ק"ש — latest Shema (GRA)
RTC_DATA_ATTR time_t sofZmanShmaMGAEpoch = 0;// latest Shema (MGA) — Settings toggle picks between the two
RTC_DATA_ATTR time_t chatzotEpoch = 0;       // חצות — midday
RTC_DATA_ATTR time_t minchaGedolaEpoch = 0;  // מנחה גדולה — earliest Mincha
RTC_DATA_ATTR time_t tzeitEpoch = 0;         // צאת הכוכבים — nightfall (3 small stars, 8.5°)
RTC_DATA_ATTR int    omerDay = 0;            // 0 = not currently in the Omer count
RTC_DATA_ATTR char   heDay[24]   = "";
RTC_DATA_ATTR char   heMonth[24] = "";
RTC_DATA_ATTR char   heYear[24]  = "";
// Hebrew date for English mode: heDay/heMonth/heYear are gematria strings and
// can't be turned back into digits. Hebcal returns these alongside them.
RTC_DATA_ATTR int    heDayNum = 0;
RTC_DATA_ATTR int    heYearNum = 0;
RTC_DATA_ATTR char   heMonthEn[16] = "";
RTC_DATA_ATTR float  moonFrac = 0.0;
RTC_DATA_ATTR time_t lastSyncEpoch = 0;   // when data was last successfully fetched
// When data last loaded successfully, for Settings > Last Updated.
RTC_DATA_ATTR time_t lastSuccessfulUpdateEpoch = 0;
RTC_DATA_ATTR int    wakesSinceFullRefresh = 0;  // for periodic full-refresh to clear ghosting

// ---- Screen 4: next-holiday countdown (used when omerDay == 0) ----
RTC_DATA_ATTR char   nextHolidayHebrew[48] = "";
// English holiday name, from Hebcal's "title" field on the same item.
RTC_DATA_ATTR char   nextHolidayEn[48] = "";
RTC_DATA_ATTR int    nextHolidayY = 0, nextHolidayM = 0, nextHolidayD = 0; // Gregorian date, midnight UTC basis
RTC_DATA_ATTR bool   haveNextHoliday = false;
RTC_DATA_ATTR time_t nextCandleEpoch = 0;   // true UTC — next candle-lighting moment
RTC_DATA_ATTR bool   haveNextCandle = false;
RTC_DATA_ATTR char   nextCandleMemo[48] = "";

// ---- Screen 5 (Torah Quotes): this week's parasha ----
// Hebcal's own name without the "Parashat " prefix (e.g. "Bereshit",
// "Vayakhel-Pekudei"), used as-is to look up data/torah_quotes.csv. That file
// therefore needs rows for both the combined and the separate portions.
RTC_DATA_ATTR char   torahParashaName[32] = "";
RTC_DATA_ATTR bool   haveTorahParasha = false;

// ---- Screen 5: weather (Open-Meteo) ----
RTC_DATA_ATTR float  weatherTemp = 0;
RTC_DATA_ATTR int    weatherCode = -1;       // WMO weather code, -1 = no data yet
RTC_DATA_ATTR int    weatherHumidity = 0;
RTC_DATA_ATTR float  weatherWindSpeed = 0;
RTC_DATA_ATTR int    weatherWindDir = 0;     // degrees, 0-359
RTC_DATA_ATTR bool   haveWeather = false;
RTC_DATA_ATTR int    wakesSinceWeatherFetch = 999; // force a fetch on first real wake
// City name for the Weather screen, looked up from the zip code (US only). A
// failed lookup keeps the previous name.
RTC_DATA_ATTR char   cityName[32] = "";
RTC_DATA_ATTR bool   haveCityName = false;
#define FORECAST_DAYS 6
RTC_DATA_ATTR int forecastCode[FORECAST_DAYS];
RTC_DATA_ATTR int forecastTempMax[FORECAST_DAYS];
RTC_DATA_ATTR int forecastWeekday[FORECAST_DAYS]; // 0=Sunday .. 6=Saturday

// ---- Settings (persisted to NVS via Preferences, mirrored here for fast
// access across deep-sleep wakes without a flash read every minute) ----
RTC_DATA_ATTR bool zmanimMethodMGA = false;   // false = GRA (default), true = MGA
RTC_DATA_ATTR bool tempFahrenheit = true;     // false = Celsius
RTC_DATA_ATTR bool languageEnglish = false;   // false = Hebrew/gematria (default), true = English/Arabic numerals
RTC_DATA_ATTR bool screenEnabled[6] = {true, true, true, true, true, true}; // indices 0-5 (Settings itself, index 6, is always on)
RTC_DATA_ATTR int  settingsCursor = 0;        // 0=language, 1=temp unit, 2=GRA/MGA, 3-8=screenEnabled[0..5], 9=WiFi, 10=Zip, 11=Serve Debug Log, 12=Power Off

// ---- Battery / charge pins (Watchy v3) ----
#define BATT_ADC_PIN 9
#define CHRG_STATUS_PIN 10
#define USB_DET_PIN 21   // official Watchy v3 pin for USB-plugged-in detection
#define SYNC_STALE_SECONDS (25 * 3600)     // 25h without a sync => stale

// Running battery estimate, 0-100; negative = nothing known yet.
RTC_DATA_ATTR float  battEstimate = -1;
RTC_DATA_ATTR time_t battEstimateEpoch = 0;
RTC_DATA_ATTR bool   battSawCharging = false;   // charger pin has gone LOW since USB was plugged in
int  battPinMv = 0;      // latest raw readings, kept for the wake log
int  battChrgRaw = -1;
bool battUsb = false;

bool isDaytime = true;

// ---- Persistent wake log ----
#define LOG_FILE_PATH "/shaon_wake_log.txt"
#define LOG_MAX_BYTES (600 * 1024)
bool littleFsReady = false;

void ensureLittleFsMounted() {
  if (littleFsReady) return;
  littleFsReady = LittleFS.begin(true);
  if (!littleFsReady) {
    Serial.println("ensureLittleFsMounted: LittleFS mount+format failed -- logging disabled this session");
  }
}

void wakeLogAppend(const String& line) {
  ensureLittleFsMounted();
  if (!littleFsReady) return;
  File f = LittleFS.open(LOG_FILE_PATH, FILE_APPEND);
  if (!f) {
    Serial.println("wakeLogAppend: failed to open log file for append");
    return;
  }
  f.println(line);
  f.close();

  File check = LittleFS.open(LOG_FILE_PATH, FILE_READ);
  if (check) {
    size_t sz = check.size();
    if (sz > LOG_MAX_BYTES) {
      check.close();
      // Trim to the newer half by streaming complete lines through a temp file.
      // Reading the whole log into a String needs more heap than there is, and
      // Arduino's String truncates silently when an allocation fails.
      const char* logTmpPath = "/shaon_wake_log.tmp";
      File src = LittleFS.open(LOG_FILE_PATH, FILE_READ);
      File dst = LittleFS.open(logTmpPath, FILE_WRITE);
      if (src && dst) {
        size_t kept = 0;
        src.seek(sz / 2);
        src.readStringUntil('\n');   // discard the partial line at the cut point
        while (src.available()) {
          String ln = src.readStringUntil('\n');
          ln.trim();                 // println() emits \r\n; strip the stray \r
          if (ln.length()) { dst.println(ln); kept += ln.length() + 2; }
        }
        src.close();
        dst.close();
        LittleFS.remove(LOG_FILE_PATH);
        LittleFS.rename(logTmpPath, LOG_FILE_PATH);
        Serial.printf("wakeLogAppend: log exceeded %d bytes, trimmed to ~%d bytes\n",
          LOG_MAX_BYTES, (int)kept);
      } else {
        if (src) src.close();
        if (dst) dst.close();
        Serial.println("wakeLogAppend: trim failed to open files -- leaving log as-is");
      }
    } else {
      check.close();
    }
  }
}

// ---- Torah Quotes CSV cache ----
// Downloaded from data/torah_quotes.csv in this repo.
#define TORAH_CSV_PATH "/torah_quotes.csv"
#define TORAH_CSV_URL "https://raw.githubusercontent.com/asam26/shaon/main/data/torah_quotes.csv"

// Hebcal's English titles use curly apostrophes (Tisha B’Av). The stock u8g2
// fonts have no glyph for those and would silently drop them, so turn them
// into plain ones, in place.
void normalizeApostrophes(char* s) {
  char* src = s; char* dst = s;
  while (*src) {
    unsigned char c0 = (unsigned char)src[0];
    if (c0 == 0xE2 && (unsigned char)src[1] == 0x80 &&
        ((unsigned char)src[2] == 0x99 || (unsigned char)src[2] == 0x98)) {
      *dst++ = '\'';
      src += 3;
    } else {
      *dst++ = *src++;
    }
  }
  *dst = '\0';
}

// ---- Hebrew RTL helpers ----
String reverseUTF8(const char* str) {
  std::vector<String> chars; int i = 0;
  while (str[i] != '\0') {
    unsigned char c = str[i]; int len = 1;
    if ((c&0x80)==0x00) len=1; else if ((c&0xE0)==0xC0) len=2;
    else if ((c&0xF0)==0xE0) len=3; else if ((c&0xF8)==0xF0) len=4;
    chars.push_back(String(str).substring(i, i+len)); i += len;
  }
  String out=""; for (int j=chars.size()-1;j>=0;j--) out+=chars[j];
  return out;
}
void printHebrewCentered(const char* s, int cx, int y) {
  String r = languageEnglish ? String(s) : reverseUTF8(s);
  int w=u8g2Fonts.getUTF8Width(r.c_str());
  u8g2Fonts.setCursor(cx-w/2, y); u8g2Fonts.print(r);
}
void printHebrewRight(const char* s, int rx, int y) {
  String r = languageEnglish ? String(s) : reverseUTF8(s);
  int w=u8g2Fonts.getUTF8Width(r.c_str());
  u8g2Fonts.setCursor(rx-w, y); u8g2Fonts.print(r);
}
void printHebrewLeft(const char* s, int lx, int y) {
  String r = languageEnglish ? String(s) : reverseUTF8(s);
  u8g2Fonts.setCursor(lx, y); u8g2Fonts.print(r);
}
void printPlainCentered(const char* s, int cx, int y) {
  int w = u8g2Fonts.getUTF8Width(s);
  u8g2Fonts.setCursor(cx - w/2, y); u8g2Fonts.print(s);
}

void printBilingualCentered(const char* heText, const char* enText, int cx, int y,
                             const uint8_t* heFont, const uint8_t* enFont) {
  if (languageEnglish) {
    u8g2Fonts.setFont(enFont);
    printPlainCentered(enText, cx, y);
  } else {
    u8g2Fonts.setFont(heFont);
    printHebrewCentered(heText, cx, y);
  }
}
void printBilingualRight(const char* heText, const char* enText, int rx, int y,
                          const uint8_t* heFont, const uint8_t* enFont) {
  if (languageEnglish) {
    u8g2Fonts.setFont(enFont);
    int w = u8g2Fonts.getUTF8Width(enText);
    u8g2Fonts.setCursor(rx - w, y); u8g2Fonts.print(enText);
  } else {
    u8g2Fonts.setFont(heFont);
    printHebrewRight(heText, rx, y);
  }
}

// ---- Hebrew numeral conversion (for the halachic time display) ----
String hebrewNumeral(int n) {
  if (languageEnglish) return String(n);
  const char* units[] = {"", "א","ב","ג","ד","ה","ו","ז","ח","ט"};
  const char* tens[]  = {"", "י","כ","ל","מ","נ"};
  if (n <= 0) return "";
  if (n == 15) return "טו";
  if (n == 16) return "טז";
  if (n <= 9) return String(units[n]);
  int t = n/10, u = n%10;
  return String(tens[t]) + String(units[u]);
}

// ---- Wall-clock formatting for Screen 3 (Zmanim List) ----
void epochToLocalHM(time_t trueUtcEpoch, int *outHour, int *outMin) {
  time_t shifted = trueUtcEpoch + localUtcOffsetSec;
  struct tm tmv; gmtime_r(&shifted, &tmv);
  *outHour = tmv.tm_hour;
  *outMin  = tmv.tm_min;
}
// Local calendar date of an epoch. Deliberately avoids localtime_r(): the
// timezone it relies on is set by configTime() and lost in deep sleep, and a
// wrong date here fetches zmanim for the wrong day.
void epochToLocalYMD(time_t trueUtcEpoch, int *outY, int *outM, int *outD) {
  time_t shifted = trueUtcEpoch + localUtcOffsetSec;
  struct tm tmv; gmtime_r(&shifted, &tmv);
  *outY = tmv.tm_year + 1900;
  *outM = tmv.tm_mon + 1;
  *outD = tmv.tm_mday;
}
// 12-hour "H:MM", no AM/PM, for English mode.
String epochToWallClockTime(time_t trueUtcEpoch) {
  if (trueUtcEpoch <= 0) return "—";
  int h24, m; epochToLocalHM(trueUtcEpoch, &h24, &m);
  int h12 = h24;
  if (h12 == 0) h12 = 12;
  else if (h12 > 12) h12 -= 12;
  char buf[8];
  snprintf(buf, sizeof(buf), "%d:%02d", h12, m);
  return String(buf);
}

// ---- WiFi ----
// abortOnButton: background fetches give up as soon as a button is pressed,
// so the press is answered instead of waiting out a 15-second timeout.
bool wifiConnect(bool abortOnButton = false) {
  if (wifiSsid[0] == '\0') return false;   // not set up yet
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true);
  delay(300);
  WiFi.setSleep(false);
  WiFi.begin(wifiSsid, wifiPassword);
  int a=0;
  while (WiFi.status()!=WL_CONNECTED && a<60 && !(abortOnButton && buttonPending())) {delay(250);a++;}
  return WiFi.status()==WL_CONNECTED;
}
void wifiOff(){ WiFi.disconnect(true); WiFi.mode(WIFI_OFF); }

// ---- NTP ----
// Between syncs the clock runs on the ESP32's internal oscillator, which
// drifts, and halachic times drift with it. It is re-synced at each sunset
// rollover, and alongside a weather fetch once NTP_MAX_AGE_SECONDS has passed.
//
// Success means an NTP reply actually arrived; checking for a sensible year
// would pass at once whenever the clock was already roughly right.
#define NTP_MAX_AGE_SECONDS (6 * 3600)
RTC_DATA_ATTR time_t lastNtpEpoch = 0;
static volatile bool ntpReplyArrived = false;
static void onNtpReply(struct timeval*) { ntpReplyArrived = true; }
String logClockFix = "n/a";   // seconds the last sync moved the clock

bool syncClockFromNtp(uint32_t timeoutMs) {
  bool wasSynced = clockIsSynced();
  struct timeval before, after;
  ntpReplyArrived = false;
  sntp_set_time_sync_notification_cb(onNtpReply);
  gettimeofday(&before, NULL);
  uint32_t startMs = millis();
  configTime(GMT_OFFSET_SEC, DST_OFFSET_SEC, "pool.ntp.org", "time.google.com");
  while (!ntpReplyArrived && millis() - startMs < timeoutMs) delay(20);
  if (!ntpReplyArrived) {
    Serial.println("NTP: no reply");
    logClockFix = "noReply";
    return false;
  }
  uint32_t elapsedMs = millis() - startMs;
  gettimeofday(&after, NULL);
  lastNtpEpoch = after.tv_sec;
  if (wasSynced) {
    double fix = (double)(after.tv_sec - before.tv_sec)
               + (after.tv_usec - before.tv_usec) / 1e6 - elapsedMs / 1000.0;
    char buf[24];
    snprintf(buf, sizeof(buf), "%+.1fs", fix);
    logClockFix = buf;
  } else {
    logClockFix = "firstSync";
  }
  Serial.printf("NTP: synced, clock moved %s\n", logClockFix.c_str());
  return true;
}

// ---- WiFi / Location Setup (captive portal) ----
WebServer provisionServer(80);
DNSServer provisionDns;
bool provisionSubmitted = false;

const char* PROVISION_FORM_HTML =
  "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>Shaon Setup</title>"
  "<style>body{font-family:sans-serif;max-width:400px;margin:24px auto;padding:0 16px;}"
  "h2{margin-bottom:4px;}label{display:block;margin-top:16px;font-weight:bold;}"
  "input{width:100%%;padding:8px;font-size:16px;box-sizing:border-box;margin-top:4px;}"
  "button{margin-top:24px;width:100%%;padding:12px;font-size:16px;background:#222;color:#fff;border:none;border-radius:4px;}"
  "</style></head><body>"
  "<h2>&#1513;&#1506;&#1493;&#1503; Setup</h2>"
  "<p>Enter your WiFi network and zip code below.</p>"
  "<form action='/save' method='POST'>"
  "<label>WiFi Network Name</label><input name='ssid' value='%s' maxlength='32' required>"
  "<label>WiFi Password</label><input name='pass' type='password' maxlength='63' placeholder='Leave blank to keep the saved one'>"
  "<label>Zip Code</label><input name='zip' value='%s' maxlength='5' pattern='[0-9]{5}' inputmode='numeric'>"
  "<button type='submit'>Save &amp; Connect</button>"
  "</form></body></html>";

// The saved password is never written into this page: the setup network is
// open, so anyone in range could otherwise read it out of the HTML.
void handleProvisionRoot() {
  char page[1400];
  snprintf(page, sizeof(page), PROVISION_FORM_HTML, wifiSsid, zipCode);
  provisionServer.send(200, "text/html", page);
}

void handleProvisionSave() {
  String newSsid = provisionServer.arg("ssid");
  String newPass = provisionServer.arg("pass");
  String newZip  = provisionServer.arg("zip");

  bool zipOk = newZip.length() == 0 || newZip.length() == 5;
  if (newSsid.length() == 0 || !zipOk) {
    provisionServer.send(400, "text/html",
      "<html><body><h3>Please go back and check your entries.</h3>"
      "<p>WiFi name is required. Zip code must be 5 digits or left blank.</p>"
      "<a href='/'>Back</a></body></html>");
    return;
  }

  // Blank password + unchanged network = keep the saved password (e.g. only
  // the zip changed). Blank + a different network = an open network.
  bool keepPassword = newPass.length() == 0 && newSsid == wifiSsid;
  newSsid.toCharArray(wifiSsid, sizeof(wifiSsid));
  if (!keepPassword) newPass.toCharArray(wifiPassword, sizeof(wifiPassword));
  newZip.toCharArray(zipCode, sizeof(zipCode));

  prefs.putString("wifiSsid", wifiSsid);
  prefs.putString("wifiPass", wifiPassword);
  prefs.putString("zipCode", zipCode);

  provisionServer.send(200, "text/html",
    "<html><body><h3>Saved! Shaon will now reconnect.</h3>"
    "<p>You can close this page.</p></body></html>");
  provisionSubmitted = true;
}

void drawProvisioningScreen(bool waitingForSubmit);

void startProvisioning() {
  Serial.println("Entering WiFi/Location setup mode");
  provisionSubmitted = false;

  WiFi.mode(WIFI_AP);
  bool apCfgOk = WiFi.softAPConfig(SETUP_AP_IP, SETUP_AP_IP, IPAddress(255,255,255,0));
  bool apOk = WiFi.softAP(SETUP_AP_SSID);
  Serial.printf("softAPConfig()=%s  softAP()=%s  AP IP=%s\n",
    apCfgOk ? "OK" : "FAIL", apOk ? "OK" : "FAIL",
    WiFi.softAPIP().toString().c_str());

  provisionDns.start(53, "*", SETUP_AP_IP);
  provisionServer.on("/", handleProvisionRoot);
  provisionServer.on("/save", HTTP_POST, handleProvisionSave);
  provisionServer.onNotFound(handleProvisionRoot);
  provisionServer.begin();
  Serial.println("provisionServer.begin() called -- HTTP server should be listening on port 80");

  display.setFullWindow();
  display.firstPage();
  do { drawProvisioningScreen(true); } while (display.nextPage());

  unsigned long startMs = millis();
  const unsigned long PROVISION_TIMEOUT_MS = 5UL * 60UL * 1000UL;
  unsigned long lastStatusPrint = 0;
  while (!provisionSubmitted && (millis() - startMs) < PROVISION_TIMEOUT_MS) {
    provisionDns.processNextRequest();
    provisionServer.handleClient();
    if (millis() - lastStatusPrint > 5000) {
      Serial.printf("Provisioning: waiting... stations connected=%d\n", WiFi.softAPgetStationNum());
      lastStatusPrint = millis();
    }
    delay(2);
  }

  provisionServer.stop();
  provisionDns.stop();
  WiFi.softAPdisconnect(true);

  if (!provisionSubmitted) {
    Serial.println("WiFi/Location setup timed out with no submission");
  } else {
    Serial.println("WiFi/Location setup: new credentials saved");
  }
}

WebServer logServer(80);

void handleLogRoot() {
  ensureLittleFsMounted();
  if (!littleFsReady) {
    logServer.send(200, "text/plain", "LittleFS not mounted -- no log available this session.\n");
    return;
  }
  File f = LittleFS.open(LOG_FILE_PATH, FILE_READ);
  if (!f) {
    logServer.send(200, "text/plain", "No log file yet (no wake has completed since last flash/format).\n");
    return;
  }
  logServer.setContentLength(f.size());
  logServer.send(200, "text/plain", "");
  WiFiClient client = logServer.client();
  uint8_t buf[512];
  while (f.available()) {
    size_t n = f.read(buf, sizeof(buf));
    client.write(buf, n);
  }
  f.close();
}

void handleLogNotFound() {
  logServer.sendHeader("Location", "/log", true);
  logServer.send(302, "text/plain", "");
}

void startLogServer() {
  Serial.println("Entering debug-log server mode");

  WiFi.mode(WIFI_AP);
  bool apCfgOk = WiFi.softAPConfig(SETUP_AP_IP, SETUP_AP_IP, IPAddress(255,255,255,0));
  bool apOk = WiFi.softAP(SETUP_AP_SSID);
  Serial.printf("Log server: softAPConfig()=%s  softAP()=%s  AP IP=%s\n",
    apCfgOk ? "OK" : "FAIL", apOk ? "OK" : "FAIL",
    WiFi.softAPIP().toString().c_str());

  DNSServer logDns;
  logDns.start(53, "*", SETUP_AP_IP);
  int logFetchCount = 0;
  logServer.on("/log", HTTP_GET, [&logFetchCount](){ handleLogRoot(); logFetchCount++; });
  logServer.onNotFound(handleLogNotFound);
  logServer.begin();

  unsigned long startMs = millis();
  const unsigned long LOG_SERVER_TIMEOUT_MS = 3UL * 60UL * 1000UL;
  unsigned long lastScreenUpdate = 0;
  while ((millis() - startMs) < LOG_SERVER_TIMEOUT_MS) {
    logDns.processNextRequest();
    logServer.handleClient();
    if (millis() - lastScreenUpdate > 5000) {
      unsigned long remainingSec = (LOG_SERVER_TIMEOUT_MS - (millis() - startMs)) / 1000;
      display.setFullWindow();
      display.firstPage();
      do {
        display.fillScreen(GxEPD_WHITE);
        u8g2Fonts.setFont(u8g2_font_helvB12_tf);
        printPlainCentered("Debug Log Server", 100, 30);
        display.drawLine(8, 40, 192, 40, GxEPD_BLACK);
        u8g2Fonts.setFont(u8g2_font_5x7_tf);
        u8g2Fonts.setCursor(12, 60);  u8g2Fonts.print("1. Connect to WiFi:");
        u8g2Fonts.setFont(u8g2_font_helvB12_tf);
        printPlainCentered(SETUP_AP_SSID, 100, 78);
        u8g2Fonts.setFont(u8g2_font_5x7_tf);
        u8g2Fonts.setCursor(12, 100); u8g2Fonts.print("2. Visit this address:");
        u8g2Fonts.setFont(u8g2_font_helvB12_tf);
        printPlainCentered("192.168.4.1/log", 100, 120);
        u8g2Fonts.setFont(u8g2_font_5x7_tf);
        char statusLine[48];
        snprintf(statusLine, sizeof(statusLine), "Served %d time(s). %lus left.", logFetchCount, remainingSec);
        u8g2Fonts.setCursor(12, 190); u8g2Fonts.print(statusLine);
      } while (display.nextPage());
      lastScreenUpdate = millis();
    }
    delay(2);
  }

  logServer.stop();
  logDns.stop();
  WiFi.softAPdisconnect(true);
  Serial.printf("Debug log server: window elapsed, served %d time(s) total\n", logFetchCount);
}

// ---- Fetch the Torah Quotes CSV ----
// Needs WiFi up. Replaces the cached copy only after a complete download, so a
// failure keeps the old one.
bool fetchTorahQuotesCSV() {
  ensureLittleFsMounted();
  if (!littleFsReady) {
    Serial.println("fetchTorahQuotesCSV: LittleFS not mounted, skipping");
    return false;
  }

  HTTPClient http;
  http.begin(TORAH_CSV_URL);
  int code = http.GET();
  if (code != 200) {
    Serial.printf("Torah quotes CSV HTTP %d -- keeping previous cached copy\n", code);
    http.end();
    return false;
  }

  // Stream directly to a temp file, then rename over the real one only
  // once the full download has succeeded -- avoids leaving a
  // half-written file in place if the connection drops mid-transfer.
  const char* tmpPath = "/torah_quotes.csv.tmp";
  File f = LittleFS.open(tmpPath, FILE_WRITE);
  if (!f) {
    Serial.println("fetchTorahQuotesCSV: failed to open temp file for write");
    http.end();
    return false;
  }
  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[512];
  size_t total = 0;
  while (http.connected() && (http.getSize() > 0 || http.getSize() == -1)) {
    size_t avail = stream->available();
    if (avail == 0) { delay(2); continue; }
    size_t n = stream->readBytes(buf, min(avail, sizeof(buf)));
    if (n == 0) break;
    f.write(buf, n);
    total += n;
    if (http.getSize() > 0 && total >= (size_t)http.getSize()) break;
  }
  f.close();
  http.end();

  if (total == 0) {
    Serial.println("fetchTorahQuotesCSV: downloaded 0 bytes -- keeping previous cached copy");
    LittleFS.remove(tmpPath);
    return false;
  }

  // Swap the temp file into place, replacing any previous cached copy.
  LittleFS.remove(TORAH_CSV_PATH);
  LittleFS.rename(tmpPath, TORAH_CSV_PATH);
  Serial.printf("fetchTorahQuotesCSV: downloaded %d bytes, cached successfully\n", (int)total);
  return true;
}

// ---- Hebrew parasha names ----
// Keyed by Hebcal's English name, which is also the key in torah_quotes.csv.
// Covers the 54 portions plus the 7 combined ones.
struct ParshaNamePair { const char* en; const char* he; };
static const ParshaNamePair PARSHA_NAME_TABLE[] = {
  {"Bereshit", "בְּרֵאשִׁית"},
  {"Noach", "נֹחַ"},
  {"Lech-Lecha", "לֶךְ־לְךָ"},
  {"Vayera", "וַיֵּרָא"},
  {"Chayei Sara", "חַיֵּי שָׂרָה"},
  {"Toldot", "תּוֹלְדֹת"},
  {"Vayetzei", "וַיֵּצֵא"},
  {"Vayishlach", "וַיִּשְׁלַח"},
  {"Vayeshev", "וַיֵּשֶׁב"},
  {"Miketz", "מִקֵּץ"},
  {"Vayigash", "וַיִּגַּשׁ"},
  {"Vayechi", "וַיְחִי"},
  {"Shemot", "שְׁמוֹת"},
  {"Vaera", "וָאֵרָא"},
  {"Bo", "בֹּא"},
  {"Beshalach", "בְּשַׁלַּח"},
  {"Yitro", "יִתְרוֹ"},
  {"Mishpatim", "מִּשְׁפָּטִים"},
  {"Terumah", "תְּרוּמָה"},
  {"Tetzaveh", "תְּצַוֶּה"},
  {"Ki Tisa", "כִּי תִשָּׂא"},
  {"Vayakhel-Pekudei", "וַיַּקְהֵל־פְקוּדֵי"},
  {"Vayakhel", "וַיַּקְהֵל"},
  {"Pekudei", "פְקוּדֵי"},
  {"Vayikra", "וַיִּקְרָא"},
  {"Tzav", "צַו"},
  {"Shmini", "שְּׁמִינִי"},
  {"Tazria-Metzora", "תַזְרִיעַ־מְּצֹרָע"},
  {"Tazria", "תַזְרִיעַ"},
  {"Metzora", "מְּצֹרָע"},
  {"Achrei Mot-Kedoshim", "אַחֲרֵי מוֹת־קְדֹשִׁים"},
  {"Achrei Mot", "אַחֲרֵי מוֹת"},
  {"Kedoshim", "קְדֹשִׁים"},
  {"Emor", "אֱמֹר"},
  {"Behar-Bechukotai", "בְּהַר־בְּחֻקֹּתַי"},
  {"Behar", "בְּהַר"},
  {"Bechukotai", "בְּחֻקֹּתַי"},
  {"Bamidbar", "בְּמִדְבַּר"},
  {"Nasso", "נָשֹׂא"},
  {"Beha'alotcha", "בְּהַעֲלֹתְךָ"},
  {"Sh'lach", "שְׁלַח"},
  {"Korach", "קֹרַח"},
  {"Chukat-Balak", "חֻקַּת־בָּלָק"},
  {"Chukat", "חֻקַּת"},
  {"Balak", "בָּלָק"},
  {"Pinchas", "פִּינְחָס"},
  {"Matot-Masei", "מַטּוֹת־מַסְעֵי"},
  {"Matot", "מַטּוֹת"},
  {"Masei", "מַסְעֵי"},
  {"Devarim", "דְּבָרִים"},
  {"Vaetchanan", "וָאֶתְחַנַּן"},
  {"Eikev", "עֵקֶב"},
  {"Re'eh", "רְאֵה"},
  {"Shoftim", "שֹׁפְטִים"},
  {"Ki Teitzei", "כִּי־תֵצֵא"},
  {"Ki Tavo", "כִּי־תָבוֹא"},
  {"Nitzavim-Vayeilech", "נִצָּבִים־וַיֵּלֶךְ"},
  {"Nitzavim", "נִצָּבִים"},
  {"Vayeilech", "וַיֵּלֶךְ"},
  {"Ha'azinu", "הַאֲזִינוּ"},
  {"Vezot Haberakhah", "וְזֹאת הַבְּרָכָה"},
};
static const int PARSHA_NAME_TABLE_SIZE = sizeof(PARSHA_NAME_TABLE) / sizeof(PARSHA_NAME_TABLE[0]);

// Hebrew name for an English parasha name; unknown names come back unchanged.
String parshaNameToHebrew(const String& enName) {
  for (int i = 0; i < PARSHA_NAME_TABLE_SIZE; i++) {
    if (enName == PARSHA_NAME_TABLE[i].en) {
      return String(PARSHA_NAME_TABLE[i].he);
    }
  }
  return enName; // fallback: unrecognized name, show as-is rather than blank
}

bool findTodayQuote(const String& parshaName, int day, String& outHe, String& outEn, String& outRef) {
  ensureLittleFsMounted();
  if (!littleFsReady) return false;

  File f = LittleFS.open(TORAH_CSV_PATH, FILE_READ);
  if (!f) {
    Serial.println("findTodayQuote: no cached CSV file yet");
    return false;
  }

  bool skippedHeader = false;
  String dayStr = String(day);

  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    if (!skippedHeader) { skippedHeader = true; continue; }

    // Fields: ParshaName;Day;ParshaHebrew;AliyahRange;QuoteHebrew;QuoteEnglish;
    // Location. Split on ';' except inside "...", which wraps any quote that
    // contains a semicolon; "" inside a quoted field means one quote mark.
    String fields[7];
    int fieldNum = 1;
    bool inQuotes = false;
    for (int i = 0; i < (int)line.length(); i++) {
      char c = line[i];
      if (c == '"') {
        if (inQuotes && line[i + 1] == '"') { fields[fieldNum - 1] += c; i++; }
        else inQuotes = !inQuotes;
      } else if (c == ';' && !inQuotes) {
        if (fieldNum == 7) break;
        fieldNum++;
      } else {
        fields[fieldNum - 1] += c;
      }
    }
    if (fieldNum < 6) continue; // malformed row, skip rather than crash

    if (fields[0] == parshaName && fields[1] == dayStr) {
      outHe = fields[4];
      outEn = fields[5];
      outRef = fields[6];
      f.close();
      return outHe.length() > 0 || outEn.length() > 0; // honest: row exists but may still be unfilled
    }
  }
  f.close();
  return false;
}

// Day of the week, 1=Sunday .. 7=Shabbat, following the JEWISH day in local
// time. sunsetEpoch is always the sunset that ENDS the current Jewish day, so
// its local date gives the right weekday.
int computeTodayDayOfWeek(time_t nowUTC) {
  time_t dayEnd = (haveData && nowUTC <= sunsetEpoch) ? sunsetEpoch : nowUTC;
  long localDays = (long)((dayEnd + localUtcOffsetSec) / 86400L);
  return (int)((localDays + 4) % 7) + 1; // 1970-01-01 was a Thursday; 1=Sunday .. 7=Shabbat
}

// ---- Battery ----
// The battery reaches BATT_ADC_PIN through a divider: Vbat = pin * 460/360
// (sqfmi/Watchy, src/Watchy.h, for this board). The ESP32-S3 can't measure
// more than ~3.1V on a pin, so anything above ~3.95V reads as the same
// clipped number, about 3114mV.
//
//   Below the ceiling: use the measured voltage.
//   Above it (roughly the top 30%): count down from the last known level.
//   On USB: count up by TIME charged, so a 5-second top-up adds nothing.
//     Voltage reads high while charging, so there it is only an upper limit.
//
// The two rates are assumptions. They only matter in the top 30% and while
// charging; the measured voltage takes over below that.
#define BATT_DIVIDER (460.0f / 360.0f)
#define BATT_PIN_CEILING_MV 3080
#define BATT_CEILING_PCT 68.0f           // level at which the pin clips
#define BATT_DRAIN_PCT_PER_HOUR 1.0f     // ~4 days per charge
#define BATT_CHARGE_PCT_PER_HOUR 33.0f   // ~3 hours from empty

// Typical resting LiPo curve; far from linear between full and empty.
float lipoPercent(float v) {
  static const float V[]   = {3.27, 3.61, 3.69, 3.73, 3.77, 3.80, 3.84, 3.87, 3.95, 4.02, 4.11, 4.20};
  static const float PCT[] = {   0,    5,   10,   20,   30,   40,   50,   60,   70,   80,   90,  100};
  if (v <= V[0]) return 0;
  for (int i = 1; i < 12; i++) {
    if (v < V[i]) return PCT[i-1] + (PCT[i] - PCT[i-1]) * (v - V[i-1]) / (V[i] - V[i-1]);
  }
  return 100;
}

// Pure step function: everything it needs comes in as arguments.
float nextBatteryEstimate(float est, float hours, bool usb, bool chargeDone, int pinMv) {
  bool readable = pinMv < BATT_PIN_CEILING_MV;
  float measured = readable ? lipoPercent(pinMv / 1000.0f * BATT_DIVIDER) : 0;

  if (est < 0) est = readable ? measured : (usb ? BATT_CEILING_PCT : 85.0f);
  if (usb) {
    est += hours * BATT_CHARGE_PCT_PER_HOUR;
    if (readable && est > measured) est = measured;
    if (chargeDone) est = 100;
  } else {
    est -= hours * BATT_DRAIN_PCT_PER_HOUR;
    if (readable) {
      // Follow the voltage down. Ignore small rises, which are just the cell
      // recovering after WiFi, so the gauge doesn't bob up and down.
      if (est > measured || measured - est > 8) est = measured;
    } else if (est < BATT_CEILING_PCT) {
      est = BATT_CEILING_PCT;
    }
  }
  return est < 0 ? 0 : (est > 100 ? 100 : est);
}

int readBatteryPct() {
  pinMode(USB_DET_PIN, INPUT);
  pinMode(CHRG_STATUS_PIN, INPUT_PULLUP);
  battUsb = digitalRead(USB_DET_PIN) == HIGH;
  battChrgRaw = digitalRead(CHRG_STATUS_PIN);

  analogSetPinAttenuation(BATT_ADC_PIN, ADC_11db);
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BATT_ADC_PIN);
  battPinMv = sum / 16;

  // The charger should pull its status pin LOW while charging and let go when
  // finished. HIGH alone proves nothing (it could be unconnected), so it only
  // counts as "full" after we have seen it LOW on this same plug-in.
  if (!battUsb) battSawCharging = false;
  else if (battChrgRaw == LOW) battSawCharging = true;
  bool chargeDone = battUsb && battSawCharging && battChrgRaw == HIGH;

  time_t now; time(&now);
  float hours = 0;
  if (now >= MIN_PLAUSIBLE_EPOCH) {
    if (battEstimateEpoch >= MIN_PLAUSIBLE_EPOCH && now > battEstimateEpoch)
      hours = (now - battEstimateEpoch) / 3600.0f;
    battEstimateEpoch = now;
  }
  battEstimate = nextBatteryEstimate(battEstimate, hours, battUsb, chargeDone, battPinMv);
  Serial.printf("Battery: pin %dmV (%.2fV%s) usb=%d chrg=%d -> %.0f%%\n",
    battPinMv, battPinMv / 1000.0f * BATT_DIVIDER,
    battPinMv >= BATT_PIN_CEILING_MV ? "+, clipped" : "", battUsb, battChrgRaw, battEstimate);
  return (int)(battEstimate + 0.5f);
}

// Plugged in and not yet full. Call after readBatteryPct().
bool isCharging() { return battUsb && battEstimate < 99.5f; }

static time_t utcTmToEpoch(int y, int mo, int d, int h, int mi, int s) {
  int yy = y - (mo <= 2 ? 1 : 0);
  long era = (yy >= 0 ? yy : yy - 399) / 400;
  unsigned yoe = (unsigned)(yy - era * 400);
  unsigned mp = (mo + 9) % 12;
  unsigned doy = (153 * mp + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long daysSinceEpoch = era * 146097L + (long)doe - 719468L;
  return (time_t)daysSinceEpoch * 86400L + h * 3600L + mi * 60L + s;
}

// Sentinel meaning "this ISO string carried no UTC offset field". Real
// offsets are bounded by roughly +/-14 hours (+/-50400 sec), so LONG_MAX
// can never collide with a legitimate value.
#define ISO_OFFSET_UNKNOWN 2147483647L

// ISO8601 with offset -> true UTC epoch. Parses the offset itself because
// mktime() drops daylight-saving offsets. outOffsetSec, if given, receives the
// timestamp's own UTC offset.
time_t parseISOToEpoch(const char* iso, long* outOffsetSec = nullptr) {
  int y,mo,d,h,mi,s;
  char offSign = '+'; int offH = 0, offM = 0;
  int n = sscanf(iso, "%d-%d-%dT%d:%d:%d%c%d:%d",
                 &y,&mo,&d,&h,&mi,&s,&offSign,&offH,&offM);
  if (n < 6) {
    if (outOffsetSec) *outOffsetSec = ISO_OFFSET_UNKNOWN;
    return 0;
  }
  time_t utcIfFieldsWereUTC = utcTmToEpoch(y,mo,d,h,mi,s);
  long offsetSec = 0;
  if (n >= 9) {
    offsetSec = offH * 3600L + offM * 60L;
    if (offSign == '-') offsetSec = -offsetSec;
  }
  if (outOffsetSec) *outOffsetSec = (n >= 9) ? offsetSec : ISO_OFFSET_UNKNOWN;
  return utcIfFieldsWereUTC - offsetSec;
}

float calcMoonFraction(int year, int month, int day) {
  int a = (14 - month) / 12;
  long y = year + 4800 - a;
  int m = month + 12 * a - 3;
  long jdn = day + (153L * m + 2) / 5 + 365L * y + y / 4 - y / 100 + y / 400 - 32045;
  double daysSinceNew = (double)jdn - 2451550.26;
  double newMoons = daysSinceNew / 29.530588853;
  double frac = newMoons - floor(newMoons);
  if (frac < 0) frac += 1.0;
  return (float)frac;
}

#define GEONAMEID 5380748
void appendLocationParam(char* buf, size_t bufSize) {
  if (zipCode[0] != '\0') {
    snprintf(buf, bufSize, "zip=%s", zipCode);
  } else {
    snprintf(buf, bufSize, "geonameid=%d", GEONAMEID);
  }
}
bool fetchZmanim(int gy,int gm,int gd) {
  char locParam[24];
  appendLocationParam(locParam, sizeof(locParam));
  HTTPClient http; char url[224];
  snprintf(url,sizeof(url),
    "https://www.hebcal.com/zmanim?cfg=json&%s&date=%04d-%02d-%02d",
    locParam, gy, gm, gd);
  Serial.printf("Zmanim URL: %s\n", url);
  http.begin(url);
  int code = http.GET();
  if (code != 200){ Serial.printf("Zmanim HTTP %d\n",code); http.end(); return false; }

  String payload = http.getString();
  http.end();

  JsonDocument filter;
  filter["times"]["sunrise"]      = true;
  filter["times"]["sunset"]       = true;
  filter["times"]["alotHaShachar"] = true;
  filter["times"]["sofZmanShma"]   = true;
  filter["times"]["sofZmanShmaMGA"] = true;
  filter["times"]["chatzot"]       = true;
  filter["times"]["minchaGedola"]  = true;
  filter["times"]["tzeit85deg"]    = true;
  filter["location"]["latitude"]  = true;
  filter["location"]["longitude"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload,
                                           DeserializationOption::Filter(filter));
  if (e){ Serial.printf("Zmanim JSON err: %s\n", e.c_str()); return false; }

  const char* sr = doc["times"]["sunrise"];
  const char* ss = doc["times"]["sunset"];
  if (!sr || !ss){ Serial.println("Zmanim missing sunrise/sunset"); return false; }
  // Learn the location's UTC offset; keep the last good one if this response
  // carries none.
  long isoOffset = ISO_OFFSET_UNKNOWN;
  sunriseEpoch = parseISOToEpoch(sr, &isoOffset);
  sunsetEpoch  = parseISOToEpoch(ss);
  if (isoOffset != ISO_OFFSET_UNKNOWN) {
    if (isoOffset != localUtcOffsetSec) {
      Serial.printf("Local UTC offset CHANGED: %+ld -> %+ld sec (%.1f -> %.1f hours)\n",
        localUtcOffsetSec, isoOffset, localUtcOffsetSec / 3600.0, isoOffset / 3600.0);
    }
    localUtcOffsetSec = isoOffset;
    Serial.printf("Local UTC offset from Hebcal: %+ld sec (%.1f hours)\n",
      localUtcOffsetSec, localUtcOffsetSec / 3600.0);
  } else {
    Serial.printf("Zmanim response carried no UTC offset -- keeping %+ld sec\n",
      localUtcOffsetSec);
  }

  if (!doc["location"]["latitude"].isNull() && !doc["location"]["longitude"].isNull()) {
    currentLatitude  = doc["location"]["latitude"]  | currentLatitude;
    currentLongitude = doc["location"]["longitude"] | currentLongitude;
    Serial.printf("Location updated from Hebcal: lat=%.4f lon=%.4f\n", currentLatitude, currentLongitude);
  }

  const char* alot   = doc["times"]["alotHaShachar"];
  const char* shma    = doc["times"]["sofZmanShma"];
  const char* shmaMGA  = doc["times"]["sofZmanShmaMGA"];
  const char* chatzot = doc["times"]["chatzot"];
  const char* mgedola  = doc["times"]["minchaGedola"];
  const char* tzeit    = doc["times"]["tzeit85deg"];
  alotEpoch         = alot    ? parseISOToEpoch(alot)    : 0;
  sofZmanShmaEpoch  = shma    ? parseISOToEpoch(shma)    : 0;
  sofZmanShmaMGAEpoch = shmaMGA ? parseISOToEpoch(shmaMGA) : 0;
  chatzotEpoch      = chatzot ? parseISOToEpoch(chatzot) : 0;
  minchaGedolaEpoch = mgedola ? parseISOToEpoch(mgedola) : 0;
  tzeitEpoch        = tzeit   ? parseISOToEpoch(tzeit)   : 0;

  Serial.printf("Sunrise: %s (%ld)\nSunset: %s (%ld)\n", sr, sunriseEpoch, ss, sunsetEpoch);
  return true;
}

bool fetchOmerDay(int gy,int gm,int gd) {
  HTTPClient http; char url[256]; char dateStr[16];
  snprintf(dateStr,sizeof(dateStr),"%04d-%02d-%02d",gy,gm,gd);
  snprintf(url,sizeof(url),
    "https://www.hebcal.com/hebcal?cfg=json&v=1&start=%s&end=%s&o=on&maj=off&min=off&mod=off&nx=off&ss=off&mf=off",
    dateStr,dateStr);
  http.begin(url);
  int code = http.GET();
  if (code != 200){ Serial.printf("Omer HTTP %d\n",code); http.end(); return false; }

  String payload = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload);
  if (e){ Serial.printf("Omer JSON err: %s\n", e.c_str()); return false; }

  omerDay = 0;
  JsonArray items = doc["items"].as<JsonArray>();
  for (JsonObject item : items) {
    const char* cat = item["category"];
    if (cat && strcmp(cat, "omer") == 0) {
      const char* countEn = item["omer"]["count"]["en"];
      int day = 0;
      if (countEn && sscanf(countEn, "Today is %d", &day) == 1) {
        omerDay = day;
      }
      break;
    }
  }
  Serial.printf("Omer day: %d\n", omerDay);
  return true;
}

// ---- Next holiday, next candle lighting and this week's parasha ----
// All from one Hebcal response covering the next 120 days.
bool fetchNextHoliday(int gy,int gm,int gd, time_t nowUTC) {
  time_t startEpoch = utcTmToEpoch(gy,gm,gd,0,0,0);
  time_t endEpochT   = startEpoch + 120L*86400L;
  struct tm endTm; time_t endEpochCopy = endEpochT; gmtime_r(&endEpochCopy, &endTm);
  char startStr[16], endStr[16];
  snprintf(startStr,sizeof(startStr),"%04d-%02d-%02d",gy,gm,gd);
  snprintf(endStr,sizeof(endStr),"%04d-%02d-%02d",endTm.tm_year+1900,endTm.tm_mon+1,endTm.tm_mday);

  HTTPClient http; char url[360];
  char locParam[24];
  appendLocationParam(locParam, sizeof(locParam));
  // s=on already enables parashat items in the response (confirmed via
  // real Hebcal API docs/examples: category=="parashat" items appear
  // whenever s=on is set, alongside the candle-lighting memo behavior
  // this flag was originally added for).
  snprintf(url,sizeof(url),
    "https://www.hebcal.com/hebcal?cfg=json&v=1&start=%s&end=%s&maj=on&min=on&mod=off&nx=off&ss=off&mf=off&o=off&s=on&leyning=off"
    "&%s&c=on",
    startStr, endStr, locParam);
  http.begin(url);
  int code = http.GET();
  if (code != 200){ Serial.printf("Holiday HTTP %d\n",code); http.end(); return false; }

  String payload = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload);
  if (e){ Serial.printf("Holiday JSON err: %s\n", e.c_str()); return false; }

  haveNextHoliday = false;
  haveNextCandle = false;
  haveTorahParasha = false;
  // 6 days, not 7: on Shabbat itself a 7-day window would also catch next
  // week's parasha.
  time_t parashaWindowEnd = startEpoch + 6L*86400L;

  JsonArray items = doc["items"].as<JsonArray>();
  for (JsonObject item : items) {
    const char* cat = item["category"];
    if (!cat) continue;

    if (!haveNextHoliday && strcmp(cat, "holiday") == 0) {
      const char* dateStr = item["date"];
      int hy,hm,hd;
      if (dateStr && sscanf(dateStr, "%d-%d-%d", &hy,&hm,&hd) == 3) {
        time_t itemEpoch = utcTmToEpoch(hy,hm,hd,0,0,0);
        if (itemEpoch > startEpoch) {
          const char* heb = item["hebrew"];
          const char* titleEn = item["title"];
          nextHolidayY = hy; nextHolidayM = hm; nextHolidayD = hd;
          strncpy(nextHolidayHebrew, heb ? heb : "", sizeof(nextHolidayHebrew)-1);
          strncpy(nextHolidayEn, titleEn ? titleEn : "", sizeof(nextHolidayEn)-1);
          normalizeApostrophes(nextHolidayEn);
          haveNextHoliday = true;
        }
      }
    }

    if (!haveNextCandle && strcmp(cat, "candles") == 0) {
      const char* dateStr = item["date"];
      if (dateStr) {
        time_t itemEpoch = parseISOToEpoch(dateStr);
        if (itemEpoch > nowUTC) {
          nextCandleEpoch = itemEpoch;
          const char* memo = item["memo"];
          strncpy(nextCandleMemo, memo ? memo : "", sizeof(nextCandleMemo)-1);
          normalizeApostrophes(nextCandleMemo);
          haveNextCandle = true;
        }
      }
    }

    if (!haveTorahParasha && strcmp(cat, "parashat") == 0) {
      const char* dateStr = item["date"];
      int py, pm, pd;
      if (dateStr && sscanf(dateStr, "%d-%d-%d", &py,&pm,&pd) == 3) {
        time_t itemEpoch = utcTmToEpoch(py,pm,pd,0,0,0);
        if (itemEpoch >= startEpoch && itemEpoch <= parashaWindowEnd) {
          const char* titleFull = item["title"]; // e.g. "Parashat Bereshit"
          const char* bare = titleFull;
          if (titleFull && strncmp(titleFull, "Parashat ", 9) == 0) {
            bare = titleFull + 9;
          }
          strncpy(torahParashaName, bare ? bare : "", sizeof(torahParashaName)-1);
          haveTorahParasha = true;
        }
      }
    }

    if (haveNextHoliday && haveNextCandle && haveTorahParasha) break; // items are date-ordered
  }
  Serial.printf("Next holiday: %s / %s (%d-%02d-%02d), found=%s\n",
    nextHolidayHebrew, nextHolidayEn, nextHolidayY, nextHolidayM, nextHolidayD,
    haveNextHoliday ? "yes" : "no");
  Serial.printf("Next candle lighting: epoch=%ld, memo='%s', found=%s\n",
    (long)nextCandleEpoch, nextCandleMemo, haveNextCandle ? "yes" : "no");
  Serial.printf("This week's parasha: '%s', found=%s\n",
    torahParashaName, haveTorahParasha ? "yes" : "no");
  return haveNextHoliday;
}

int daysUntilNextHoliday(time_t nowUTC) {
  if (!haveNextHoliday) return -1;
  time_t holidayEpoch = utcTmToEpoch(nextHolidayY, nextHolidayM, nextHolidayD, 0, 0, 0);
  double diffDays = (double)(holidayEpoch - nowUTC) / 86400.0;
  return (int)ceil(diffDays);
}

// Zip -> city name via zippopotam.us (US only, no API key). Called from
// fetchWeather() while WiFi is up; without a zip the Weather screen simply
// leaves the city line out.
bool fetchCityName() {
  if (zipCode[0] == '\0') return false;
  HTTPClient http; char url[64];
  snprintf(url, sizeof(url), "https://api.zippopotam.us/us/%s", zipCode);
  http.begin(url);
  int code = http.GET();
  if (code != 200) { Serial.printf("City-name HTTP %d\n", code); http.end(); return false; }

  String payload = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload);
  if (e) { Serial.printf("City-name JSON err: %s\n", e.c_str()); return false; }

  JsonArray places = doc["places"].as<JsonArray>();
  if (places.size() == 0) return false;
  const char* place = places[0]["place name"];
  const char* state = places[0]["state abbreviation"];
  if (!place) return false;

  char buf[32];
  if (state) snprintf(buf, sizeof(buf), "%s, %s", place, state);
  else       snprintf(buf, sizeof(buf), "%s", place);
  strncpy(cityName, buf, sizeof(cityName) - 1);
  cityName[sizeof(cityName) - 1] = '\0';
  haveCityName = true;
  Serial.printf("City name resolved: %s\n", cityName);
  return true;
}

bool fetchWeather() {
  HTTPClient http; char url[320];
  snprintf(url,sizeof(url),
    "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
    "&current=temperature_2m,relative_humidity_2m,wind_speed_10m,wind_direction_10m,weather_code"
    "&daily=weather_code,temperature_2m_max&temperature_unit=%s&wind_speed_unit=mph"
    "&forecast_days=%d&timezone=auto",
    currentLatitude, currentLongitude, tempFahrenheit ? "fahrenheit" : "celsius", FORECAST_DAYS + 1);
  http.begin(url);
  int code = http.GET();
  if (code != 200){ Serial.printf("Weather HTTP %d\n",code); http.end(); return false; }

  String payload = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload);
  if (e){ Serial.printf("Weather JSON err: %s\n", e.c_str()); return false; }

  weatherTemp     = doc["current"]["temperature_2m"]      | 0.0;
  weatherHumidity = doc["current"]["relative_humidity_2m"] | 0;
  weatherWindSpeed = doc["current"]["wind_speed_10m"]      | 0.0;
  weatherWindDir  = doc["current"]["wind_direction_10m"]   | 0;
  weatherCode     = doc["current"]["weather_code"]         | -1;

  JsonArray dailyCode = doc["daily"]["weather_code"].as<JsonArray>();
  JsonArray dailyMax  = doc["daily"]["temperature_2m_max"].as<JsonArray>();
  JsonArray dailyTime = doc["daily"]["time"].as<JsonArray>();
  Serial.printf("Weather daily array sizes: code=%d max=%d time=%d (want %d)\n",
    (int)dailyCode.size(), (int)dailyMax.size(), (int)dailyTime.size(), FORECAST_DAYS + 1);

  for (int i = 0; i < FORECAST_DAYS; i++) {
    int srcIdx = i + 1;
    if (srcIdx < (int)dailyCode.size() && srcIdx < (int)dailyMax.size()) {
      forecastCode[i] = dailyCode[srcIdx] | -1;
      forecastTempMax[i] = (int)round((double)(dailyMax[srcIdx] | 0.0));
      const char* dateStr = dailyTime[srcIdx];
      int y,m,d;
      if (dateStr && sscanf(dateStr, "%d-%d-%d", &y,&m,&d) == 3) {
        long daysSinceEpoch = utcTmToEpoch(y,m,d,0,0,0) / 86400L;
        int weekday = (int)(((daysSinceEpoch % 7) + 7 + 4) % 7);
        forecastWeekday[i] = weekday;
      } else {
        forecastWeekday[i] = -1;
      }
      Serial.printf("  forecast[%d]: code=%d tempMax=%d weekday=%d\n",
        i, forecastCode[i], forecastTempMax[i], forecastWeekday[i]);
    } else {
      forecastCode[i] = -1;
      forecastTempMax[i] = 0;
      forecastWeekday[i] = -1;
    }
  }

  haveWeather = true;
  Serial.printf("Weather: %.1f%s code=%d humidity=%d%% wind=%.1fmph dir=%d\n",
    weatherTemp, tempFahrenheit ? "F" : "C", weatherCode, weatherHumidity, weatherWindSpeed, weatherWindDir);
  fetchCityName(); // best-effort; leaves previous cached name in place on failure
  return true;
}

const char* compassDirection(int deg) {
  static const char* DIRS[8] = {"N","NE","E","SE","S","SW","W","NW"};
  int idx = (int)round(deg / 45.0) % 8;
  if (idx < 0) idx += 8;
  return DIRS[idx];
}

enum WeatherIconCat { ICON_SUN, ICON_CLOUD, ICON_RAIN };
WeatherIconCat weatherCodeToIcon(int code) {
  if (code == 0 || code == 1) return ICON_SUN;
  if (code == 2 || code == 3 || code == 45 || code == 48) return ICON_CLOUD;
  return ICON_RAIN;
}

// ---- Hebrew date, as gematria and as numbers ----
bool fetchHebrewDate(int gy,int gm,int gd) {
  HTTPClient http; char url[224];
  snprintf(url,sizeof(url),
    "https://www.hebcal.com/converter?cfg=json&gy=%d&gm=%d&gd=%d&g2h=1&strict=1",gy,gm,gd);
  http.begin(url);
  int code=http.GET();
  if (code!=200){ Serial.printf("Converter HTTP %d\n",code); http.end(); return false; }

  String payload = http.getString();
  http.end();

  JsonDocument filter;
  filter["heDateParts"]["d"] = true;
  filter["heDateParts"]["m"] = true;
  filter["heDateParts"]["y"] = true;
  filter["hy"] = true;
  filter["hm"] = true;
  filter["hd"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload,
                                           DeserializationOption::Filter(filter));
  if (e){ Serial.printf("Converter JSON err: %s\n", e.c_str()); return false; }

  const char* d=doc["heDateParts"]["d"];
  const char* m=doc["heDateParts"]["m"];
  const char* y=doc["heDateParts"]["y"];
  if(!d||!m||!y){ Serial.println("Converter missing parts"); return false; }
  strncpy(heDay,d,sizeof(heDay)-1);
  strncpy(heMonth,m,sizeof(heMonth)-1);
  strncpy(heYear,y,sizeof(heYear)-1);

  heDayNum  = doc["hd"] | 0;
  heYearNum = doc["hy"] | 0;
  const char* hmEn = doc["hm"];
  strncpy(heMonthEn, hmEn ? hmEn : "", sizeof(heMonthEn)-1);

  Serial.printf("Hebrew date: %s %s %s (numeric: %d %s %d)\n", heDay, heMonth, heYear,
    heDayNum, heMonthEn, heYearNum);
  return true;
}

// ---- Current halachic time (GRA) ----
// Hours are 1-indexed: sunrise starts hour 1 (alef). Hebrew mode only; English
// mode shows wall-clock time.
String computeHalachicTime(time_t now) {
  if (sunsetEpoch <= sunriseEpoch) return "—";

  if (now >= sunriseEpoch && now <= sunsetEpoch) {
    isDaytime = true;
    double dayLen = (double)(sunsetEpoch - sunriseEpoch);
    double halHour = dayLen / 12.0;
    double elapsed = (double)(now - sunriseEpoch);
    int hourNum = (int)(elapsed / halHour) + 1;
    if (hourNum > 12) hourNum = 12;
    double intoHour = fmod(elapsed, halHour);
    int minNum = (int)((intoHour / halHour) * 60.0);
    String minStr = (minNum == 0) ? (languageEnglish ? String("0") : String("א")) : hebrewNumeral(minNum);
    return hebrewNumeral(hourNum) + ":" + minStr;
  } else {
    isDaytime = false;
    double dayLen = (double)(sunsetEpoch - sunriseEpoch);
    double nightLen = 86400.0 - dayLen;
    double halHour = nightLen / 12.0;
    double elapsed;
    if (now > sunsetEpoch) {
      elapsed = (double)(now - sunsetEpoch);
    } else {
      elapsed = nightLen - (double)(sunriseEpoch - now);
      if (elapsed < 0) elapsed = 0;
    }
    int hourNum = (int)(elapsed / halHour) + 1;
    if (hourNum > 12) hourNum = 12;
    double intoHour = fmod(elapsed, halHour);
    int minNum = (int)((intoHour / halHour) * 60.0);
    String minStr = (minNum == 0) ? (languageEnglish ? String("0") : String("א")) : hebrewNumeral(minNum);
    return hebrewNumeral(hourNum) + ":" + minStr;
  }
}

// ---- Rendering ----
void drawBattery(int x,int y,int pct,bool charging){
  display.drawRect(x,y,24,11,GxEPD_BLACK);
  display.fillRect(x+24,y+3,2,5,GxEPD_BLACK);
  if (pct < 0) {
    for (int xx = x+2; xx < x+22; xx += 3) {
      display.drawLine(xx, y+2, xx+6, y+8, GxEPD_BLACK);
    }
  } else {
    int w=(int)(20*(pct/100.0)); if(w>0) display.fillRect(x+2,y+2,w,7,GxEPD_BLACK);
  }
  if (charging) {
    int cx = x + 12, cy = y + 5;
    display.fillRect(cx-4, cy-4, 9, 9, GxEPD_WHITE);
    display.fillRect(cx-1, cy-3, 3, 7, GxEPD_BLACK);
    display.fillRect(cx-3, cy-1, 7, 3, GxEPD_BLACK);
  }
}
// Lit fraction of the disc: each row draws hw * (1 - termFactor) of its 2 * hw
// width, so termFactor = 1 - 2 * illum makes the lit share equal illum.
void drawMoon(int cx,int cy,int r,float frac){
  float illum = (float)((1.0 - cos(frac * 2.0 * M_PI)) / 2.0);
  bool waxing = (frac < 0.5);
  float termFactor = (float)(1.0 - 2.0 * illum);

  for(int yy=-r; yy<=r; yy++){
    int hw=(int)sqrt((float)(r*r - yy*yy));
    int termX = (int)(termFactor * hw);
    for(int xx=-hw; xx<=hw; xx++){
      bool lit;
      if (waxing) lit = (xx > termX);
      else        lit = (xx < -termX);
      if (lit){
        int px=cx+xx, py=cy+yy;
        if(((px%3)==0)&&((py%3)==0)) display.drawPixel(px,py,GxEPD_BLACK);
      }
    }
  }
  for(int s=0;s<72;s++){float a0=2*M_PI*s/72,a1=2*M_PI*(s+1)/72;
    display.drawLine(cx+cos(a0)*r,cy+sin(a0)*r,cx+cos(a1)*r,cy+sin(a1)*r,GxEPD_BLACK);}
}

void drawSun(int cx,int cy,int r){
  int core = (int)(r * 0.55);
  for(int yy=-core; yy<=core; yy++)
    for(int xx=-core; xx<=core; xx++)
      if(xx*xx+yy*yy <= core*core){
        int px=cx+xx, py=cy+yy;
        if(((px%3)==0)&&((py%3)==0)) display.drawPixel(px,py,GxEPD_BLACK);
      }
  for(int s=0;s<48;s++){float a0=2*M_PI*s/48,a1=2*M_PI*(s+1)/48;
    display.drawLine(cx+cos(a0)*core,cy+sin(a0)*core,cx+cos(a1)*core,cy+sin(a1)*core,GxEPD_BLACK);}
  for(int i=0;i<12;i++){
    float a=i*(2*M_PI/12);
    int x1=cx+(int)(cos(a)*(r*0.72)), y1=cy+(int)(sin(a)*(r*0.72));
    int x2=cx+(int)(cos(a)*r),        y2=cy+(int)(sin(a)*r);
    display.drawLine(x1,y1,x2,y2,GxEPD_BLACK);
  }
}

void drawCloudIcon(int cx, int cy, int r) {
  int r1 = (int)(r * 0.42), r2 = (int)(r * 0.52), r3 = (int)(r * 0.38);
  int x1 = cx - (int)(r*0.4), y1 = cy + (int)(r*0.1);
  int x2 = cx + (int)(r*0.05), y2 = cy - (int)(r*0.15);
  int x3 = cx + (int)(r*0.5), y3 = cy + (int)(r*0.1);
  display.drawCircle(x1, y1, r1, GxEPD_BLACK);
  display.drawCircle(x2, y2, r2, GxEPD_BLACK);
  display.drawCircle(x3, y3, r3, GxEPD_BLACK);
  display.drawLine(x1 - r1/2, y1 + r1, x3 + r3/2, y3 + r3, GxEPD_BLACK);
}

void drawRainIcon(int cx, int cy, int r) {
  drawCloudIcon(cx, cy - (int)(r*0.2), (int)(r*0.8));
  for (int i = -1; i <= 1; i++) {
    int x = cx + i * (int)(r*0.4);
    display.drawLine(x, cy + (int)(r*0.35), x - (int)(r*0.12), cy + (int)(r*0.75), GxEPD_BLACK);
  }
}

void drawWeatherIcon(WeatherIconCat cat, int cx, int cy, int r) {
  switch (cat) {
    case ICON_SUN:   drawSun(cx, cy, r); break;
    case ICON_CLOUD: drawCloudIcon(cx, cy, r); break;
    case ICON_RAIN:  drawRainIcon(cx, cy, r); break;
  }
}

// ---- Hero time ----
// Drawn in parts because frankruhl_hebrew_42 has no digits: "0" and "—" need a
// stock font even in Hebrew mode. For Hebrew, reverse the WHOLE "hour:minute"
// string first and split it at the colon afterwards; reversing the parts one by
// one puts the hour on the wrong side.
void drawHeroHalachicTime(const String& heroTime, int cx, int cy) {
  String displayStr = languageEnglish ? heroTime : reverseUTF8(heroTime.c_str());
  int colonIdx = displayStr.indexOf(':');
  String leftPart  = (colonIdx >= 0) ? displayStr.substring(0, colonIdx) : displayStr;
  String rightPart = (colonIdx >= 0) ? displayStr.substring(colonIdx + 1) : String("");

  // Each part needs a digit-capable font if it's the explicit "0"
  // fallback, the "—" no-data placeholder, or if we're in English mode
  // (where every numeral is always a plain digit, never a Hebrew letter).
  auto needsDigitFont = [&](const String& seg) -> bool {
    return languageEnglish || seg == "0" || seg == "—";
  };

  const uint8_t* leftFont  = needsDigitFont(leftPart)  ? u8g2_font_fur42_tf : frankruhl_hebrew_42;
  const uint8_t* rightFont = needsDigitFont(rightPart) ? u8g2_font_fur42_tf : frankruhl_hebrew_42;

  // Measured heights, used to size the colon below.
  u8g2Fonts.setFont(frankruhl_hebrew_42);
  int8_t heAscent = u8g2Fonts.getFontAscent();
  int8_t heDescent = u8g2Fonts.getFontDescent();
  u8g2Fonts.setFont(u8g2_font_fur42_tf);
  int8_t enAscent = u8g2Fonts.getFontAscent();
  int8_t enDescent = u8g2Fonts.getFontDescent();

  // The colon is two drawn dots rather than the font's own glyph, for an equal
  // gap on both sides and centring on the numerals. English numerals are thinner
  // and a little taller, so there the dots sit further apart.
  int realFontHeight = languageEnglish ? (enAscent - enDescent) : (heAscent - heDescent);
  const float englishSeparationBoost = languageEnglish ? 1.5f : 1.0f;
  const int gap = (int)(realFontHeight * 0.12); // equal gap on each side of the colon
  const int colonDotR = (int)(realFontHeight * 0.06);
  const int colonDotSeparation = (int)(realFontHeight * 0.26 * englishSeparationBoost);
  const int colonMidpointAboveBaseline = (int)(realFontHeight * 0.35);
  const int colonVisualWidth = colonDotR * 2 + gap * 2; // total horizontal space this colon representation occupies

  u8g2Fonts.setFont(leftFont);
  int leftW = u8g2Fonts.getUTF8Width(leftPart.c_str());

  u8g2Fonts.setFont(rightFont);
  int rightW = (colonIdx >= 0) ? u8g2Fonts.getUTF8Width(rightPart.c_str()) : 0;

  int colonSpace = (colonIdx >= 0) ? colonVisualWidth : 0;
  int totalW = leftW + colonSpace + rightW;
  int startX = cx - totalW / 2;

  u8g2Fonts.setFont(leftFont);
  u8g2Fonts.setCursor(startX, cy);
  u8g2Fonts.print(leftPart);

  if (colonIdx >= 0) {
    int colonCenterX = startX + leftW + gap + colonDotR;
    int upperDotY = cy - colonMidpointAboveBaseline - colonDotSeparation / 2;
    int lowerDotY = cy - colonMidpointAboveBaseline + colonDotSeparation / 2;
    display.fillCircle(colonCenterX, upperDotY, colonDotR, GxEPD_BLACK);
    display.fillCircle(colonCenterX, lowerDotY, colonDotR, GxEPD_BLACK);

    u8g2Fonts.setFont(rightFont);
    u8g2Fonts.setCursor(startX + leftW + colonSpace, cy);
    u8g2Fonts.print(rightPart);
  }
}

// ============================================================
// Screen 1 (case 0) — Digital Watch Face
// Hebrew: halachic time. English: wall-clock time.
// ============================================================
void drawScreen1(time_t now, const String& heroTime, int battPct, bool charging){
  display.fillScreen(GxEPD_WHITE);
  drawBattery(16,12,battPct,charging);
  // English numerals are 3px taller above the baseline (ascent 42 vs 39), so
  // their baseline sits 3px lower to line up the tops.
  String displayTime = languageEnglish ? epochToWallClockTime(now) : heroTime;
  int heroY = languageEnglish ? 79 : 76;
  drawHeroHalachicTime(displayTime, 100, heroY);

  if (languageEnglish) {
    char dayBuf[4], yearBuf[6];
    snprintf(dayBuf, sizeof(dayBuf), "%d", heDayNum);
    snprintf(yearBuf, sizeof(yearBuf), "%d", heYearNum);
    u8g2Fonts.setFont(u8g2_font_helvB12_tf);
    int w1 = u8g2Fonts.getUTF8Width(dayBuf);
    u8g2Fonts.setCursor(188 - w1, 128); u8g2Fonts.print(dayBuf);
    int w2 = u8g2Fonts.getUTF8Width(heMonthEn);
    u8g2Fonts.setCursor(188 - w2, 154); u8g2Fonts.print(heMonthEn);
    int w3 = u8g2Fonts.getUTF8Width(yearBuf);
    u8g2Fonts.setCursor(188 - w3, 180); u8g2Fonts.print(yearBuf);
  } else {
    u8g2Fonts.setFont(frankruhl_hebrew_18);
    printHebrewRight(heDay,188,128);
    printHebrewRight(heMonth,188,154);
    printHebrewRight(heYear,188,180);
  }

  if (isDaytime) drawSun(52,154,38);
  else           drawMoon(52,154,38,moonFrac);
}

// ============================================================
// Screen 2 (case 1) — Analog Watch Face
// Hebrew: halachic dial, 12 day hours and 12 night hours stretched or squeezed
// to the real length of the day. English: fixed 24-hour wall-clock dial.
// ============================================================
static const int16_t SH2_CX = 100, SH2_CY = 100, SH2_R = 92;

static float sh2_tickAngle(float i, float sunriseA, float sunsetA,
                            float daySweep, float nightSweep) {
  if (i < 12.0f) return sunriseA + (i / 12.0f) * daySweep;
  return sunsetA + ((i - 12.0f) / 12.0f) * nightSweep;
}

static void sh2_drawSolidArc(int16_t cx, int16_t cy, int16_t r,
                              float startA, float endA, int16_t lineWidth) {
  float arcLen = fabsf(endA - startA) * r;
  int steps = max(2, (int)arcLen);
  float da = (endA - startA) / steps;
  for (int w = 0; w < lineWidth; w++) {
    int16_t rr = r - (lineWidth / 2) + w;
    int16_t px = cx + (int16_t)roundf(cosf(startA) * rr);
    int16_t py = cy + (int16_t)roundf(sinf(startA) * rr);
    for (int s = 1; s <= steps; s++) {
      float a = startA + da * s;
      int16_t x = cx + (int16_t)roundf(cosf(a) * rr);
      int16_t y = cy + (int16_t)roundf(sinf(a) * rr);
      display.drawLine(px, py, x, y, GxEPD_BLACK);
      px = x; py = y;
    }
  }
}

static void sh2_drawDottedArc(int16_t cx, int16_t cy, int16_t r,
                               float startA, float endA, int16_t lineWidth,
                               int16_t dashOn = 2, int16_t dashOff = 2) {
  float arcLen = fabsf(endA - startA) * r;
  int steps = max(2, (int)arcLen);
  float da = (endA - startA) / steps;
  int period = dashOn + dashOff;
  for (int w = 0; w < lineWidth; w++) {
    int16_t rr = r - (lineWidth / 2) + w;
    for (int s = 0; s <= steps; s++) {
      if ((s % period) >= dashOn) continue;
      float a = startA + da * s;
      int16_t x = cx + (int16_t)roundf(cosf(a) * rr);
      int16_t y = cy + (int16_t)roundf(sinf(a) * rr);
      display.drawPixel(x, y, GxEPD_BLACK);
    }
  }
}

static void sh2_drawTick(int16_t cx, int16_t cy, float a,
                          int16_t rOuter, int16_t rInner, int16_t lineWidth) {
  int16_t x1 = cx + (int16_t)roundf(cosf(a) * rOuter);
  int16_t y1 = cy + (int16_t)roundf(sinf(a) * rOuter);
  int16_t x2 = cx + (int16_t)roundf(cosf(a) * rInner);
  int16_t y2 = cy + (int16_t)roundf(sinf(a) * rInner);
  for (int w = 0; w < lineWidth; w++) {
    int16_t off = w - lineWidth / 2;
    display.drawLine(x1 + off, y1, x2 + off, y2, GxEPD_BLACK);
  }
}

static float sh2_currentHourIdx(time_t now, time_t sunrise, time_t sunset,
                                 time_t nextSunrise) {
  if (now >= sunrise && now <= sunset) {
    float frac = (float)(now - sunrise) / (float)(sunset - sunrise);
    return frac * 12.0f;
  } else {
    double nightLen = 86400.0 - (double)(sunset - sunrise);
    double elapsed;
    if (now > sunset) {
      elapsed = (double)(now - sunset);
    } else {
      elapsed = nightLen - (double)(nextSunrise - now);
      if (elapsed < 0) elapsed = 0;
    }
    float frac = (float)(elapsed / (nightLen > 0 ? nightLen : 1.0));
    return 12.0f + frac * 12.0f;
  }
}

void drawHalachicAnalog(time_t now) {
  display.fillScreen(GxEPD_WHITE);
  if (sunsetEpoch <= sunriseEpoch) return;

  const float TWO_PI_F = 2.0f * PI;
  const float topA  = -PI / 2.0f;

  if (languageEnglish) {
    // ---- English: 24-hour wall-clock dial ----
    // Noon is always at the top and midnight at the bottom; sunrise and sunset
    // fall wherever they really are. angle = top + (fraction of day - 0.5) * 2 PI.
    auto wallClockAngle = [&](time_t epoch) -> float {
      time_t shifted = epoch + localUtcOffsetSec;
      struct tm tmv; gmtime_r(&shifted, &tmv);
      float secondsSinceMidnight = tmv.tm_hour * 3600.0f + tmv.tm_min * 60.0f + tmv.tm_sec;
      float frac = secondsSinceMidnight / 86400.0f;
      return topA + (frac - 0.5f) * TWO_PI_F;
    };

    float sunriseA = wallClockAngle(sunriseEpoch);
    float sunsetA  = wallClockAngle(sunsetEpoch);

    // Day arc (dotted) runs through the top, night arc (solid) through the bottom.
    sh2_drawDottedArc(SH2_CX, SH2_CY, SH2_R, sunriseA, sunsetA, 3, 2, 2);
    sh2_drawSolidArc(SH2_CX, SH2_CY, SH2_R, sunsetA, sunriseA + TWO_PI_F, 3);

    sh2_drawTick(SH2_CX, SH2_CY, sunriseA, SH2_R + 5, SH2_R - 9, 3);
    sh2_drawTick(SH2_CX, SH2_CY, sunsetA,  SH2_R + 5, SH2_R - 9, 3);

    // 24 ticks, one per hour.
    for (int h = 0; h < 24; h++) {
      float a = topA + ((h / 24.0f) - 0.5f) * TWO_PI_F;
      sh2_drawTick(SH2_CX, SH2_CY, a, SH2_R - 2, SH2_R - 9, 1);
    }

    // Label every 3rd hour. The angle uses the 24-hour value; the printed number
    // is its 12-hour form.
    for (int h = 0; h < 24; h += 3) {
      float a = topA + ((h / 24.0f) - 0.5f) * TWO_PI_F;
      float lr = SH2_R - 20;
      int16_t x = SH2_CX + (int16_t)roundf(cosf(a) * lr);
      int16_t y = SH2_CY + (int16_t)roundf(sinf(a) * lr);
      int h12 = h;
      if (h12 == 0) h12 = 12;
      else if (h12 > 12) h12 -= 12;
      char buf[3];
      snprintf(buf, sizeof(buf), "%d", h12);
      u8g2Fonts.setFont(u8g2_font_8x13_tf);
      printPlainCentered(buf, x, y + 4);
    }

    float handA = wallClockAngle(now);
    int16_t hx = SH2_CX + (int16_t)roundf(cosf(handA) * (SH2_R - 16));
    int16_t hy = SH2_CY + (int16_t)roundf(sinf(handA) * (SH2_R - 16));
    display.drawLine(SH2_CX, SH2_CY, hx, hy, GxEPD_BLACK);
    display.drawLine(SH2_CX + 1, SH2_CY, hx + 1, hy, GxEPD_BLACK);
    display.fillCircle(SH2_CX, SH2_CY, 3, GxEPD_BLACK);

    // Digital readout, on whichever half matches day or night. isDaytime was set
    // by computeHalachicTime() earlier in this wake.
    String digitalTime = epochToWallClockTime(now);
    int digitalRadius = (SH2_R - 20) / 2;
    int baseY = isDaytime ? (SH2_CY + digitalRadius) : (SH2_CY - digitalRadius);
    u8g2Fonts.setFont(u8g2_font_helvB12_tf);
    printPlainCentered(digitalTime.c_str(), SH2_CX, baseY);
    return;
  }

  // ---- Hebrew: halachic dial ----
  float dayFraction = (float)(sunsetEpoch - sunriseEpoch) / 86400.0f;
  float daySweep    = dayFraction * TWO_PI_F;
  float nightSweep  = TWO_PI_F - daySweep;
  float sunriseA = topA - daySweep / 2.0f;
  float sunsetA  = topA + daySweep / 2.0f;

  sh2_drawDottedArc(SH2_CX, SH2_CY, SH2_R, sunriseA, sunsetA, 3, 2, 2);
  sh2_drawSolidArc(SH2_CX, SH2_CY, SH2_R, sunsetA, sunriseA + TWO_PI_F, 3);

  sh2_drawTick(SH2_CX, SH2_CY, sunriseA, SH2_R + 5, SH2_R - 9, 3);
  sh2_drawTick(SH2_CX, SH2_CY, sunsetA,  SH2_R + 5, SH2_R - 9, 3);

  for (int i = 0; i < 24; i++) {
    float a = sh2_tickAngle((float)i, sunriseA, sunsetA, daySweep, nightSweep);
    sh2_drawTick(SH2_CX, SH2_CY, a, SH2_R - 2, SH2_R - 9, 1);
  }

  for (int k = 0; k < 8; k++) {
    int i = k * 3;
    float a = sh2_tickAngle((float)i, sunriseA, sunsetA, daySweep, nightSweep);
    float lr = SH2_R - 20;
    int16_t x = SH2_CX + (int16_t)roundf(cosf(a) * lr);
    int16_t y = SH2_CY + (int16_t)roundf(sinf(a) * lr);
    // Day ticks (i < 12) and night ticks (i >= 12) both count hours 1-12.
    int displayHour = (i < 12) ? (i + 1) : (i - 12 + 1);
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    String numeral = hebrewNumeral(displayHour);
    printHebrewCentered(numeral.c_str(), x, y + 4);
  }

  float hourIdx = sh2_currentHourIdx(now, sunriseEpoch, sunsetEpoch, sunriseEpoch);
  float handA = sh2_tickAngle(hourIdx, sunriseA, sunsetA, daySweep, nightSweep);
  int16_t hx = SH2_CX + (int16_t)roundf(cosf(handA) * (SH2_R - 16));
  int16_t hy = SH2_CY + (int16_t)roundf(sinf(handA) * (SH2_R - 16));
  display.drawLine(SH2_CX, SH2_CY, hx, hy, GxEPD_BLACK);
  display.drawLine(SH2_CX + 1, SH2_CY, hx + 1, hy, GxEPD_BLACK);
  display.fillCircle(SH2_CX, SH2_CY, 3, GxEPD_BLACK);

  // Digital time readout: halachic notation (1-indexed, aleph for hour
  // 1), positioned between the dial center and the numeral ring.
  String digitalTime = haveData ? computeHalachicTime(now) : "—";
  int digitalRadius = (SH2_R - 20) / 2;
  int baseY = isDaytime ? (SH2_CY + digitalRadius) : (SH2_CY - digitalRadius);
  u8g2Fonts.setFont(frankruhl_hebrew_18);
  printHebrewCentered(digitalTime.c_str(), SH2_CX, baseY);
}

// ============================================================
// Screen 3 (case 2) — Zmanim List
// ============================================================
// Halachic hour:minute for any epoch, not just now. Dawn falls before sunrise,
// so it uses the same night-side math as computeHalachicTime().
String epochToHalachicTime(time_t epoch) {
  if (epoch <= 0 || sunsetEpoch <= sunriseEpoch) return "—";

  if (epoch >= sunriseEpoch && epoch <= sunsetEpoch) {
    double dayLen = (double)(sunsetEpoch - sunriseEpoch);
    double halHour = dayLen / 12.0;
    double elapsed = (double)(epoch - sunriseEpoch);
    int hourNum = (int)(elapsed / halHour) + 1;
    if (hourNum > 12) hourNum = 12;
    double intoHour = fmod(elapsed, halHour);
    int minNum = (int)((intoHour / halHour) * 60.0);
    String minStr = (minNum == 0) ? (languageEnglish ? String("0") : String("א")) : hebrewNumeral(minNum);
    return hebrewNumeral(hourNum) + ":" + minStr;
  } else {
    double dayLen = (double)(sunsetEpoch - sunriseEpoch);
    double nightLen = 86400.0 - dayLen;
    double halHour = nightLen / 12.0;
    double elapsed;
    if (epoch > sunsetEpoch) {
      elapsed = (double)(epoch - sunsetEpoch);
    } else {
      elapsed = nightLen - (double)(sunriseEpoch - epoch);
      if (elapsed < 0) elapsed = 0;
    }
    int hourNum = (int)(elapsed / halHour) + 1;
    if (hourNum > 12) hourNum = 12;
    double intoHour = fmod(elapsed, halHour);
    int minNum = (int)((intoHour / halHour) * 60.0);
    String minStr = (minNum == 0) ? (languageEnglish ? String("0") : String("א")) : hebrewNumeral(minNum);
    return hebrewNumeral(hourNum) + ":" + minStr;
  }
}

void drawZmanimList() {
  display.fillScreen(GxEPD_WHITE);

  printBilingualRight("זמנים", "ZMANIM", 188, 26, frankruhl_hebrew_18, u8g2_font_helvB12_tf);
  if (!languageEnglish) {
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    String dateStr = String(heDay) + " " + String(heMonth);
    printHebrewLeft(dateStr.c_str(), 12, 26);
  } else {
    u8g2Fonts.setFont(u8g2_font_6x12_tf);
    char dayBuf[4];
    snprintf(dayBuf, sizeof(dayBuf), "%d", heDayNum);
    String dateStr = String(dayBuf) + " " + String(heMonthEn);
    printHebrewLeft(dateStr.c_str(), 12, 26); // safe: printHebrewLeft skips RTL reversal in English mode
  }

  display.drawLine(8, 36, 192, 36, GxEPD_BLACK);

  struct ZmanRow { const char* he; const char* en; time_t epoch; };
  ZmanRow rows[] = {
    { "עלות השחר",     "Dawn",           alotEpoch },
    { "נץ החמה",        "Sunrise",       sunriseEpoch },
    { "סוף זמן ק\"ש",   "Latest Shema",  zmanimMethodMGA ? sofZmanShmaMGAEpoch : sofZmanShmaEpoch },
    { "חצות",           "Midday",        chatzotEpoch },
    { "מנחה גדולה",     "Earliest Mincha", minchaGedolaEpoch },
    { "שקיעה",          "Sunset",        sunsetEpoch },
    { "צאת הכוכבים",    "Nightfall",     tzeitEpoch },
  };
  const int rowCount = sizeof(rows) / sizeof(rows[0]);
  int y = 56;
  for (int i = 0; i < rowCount; i++) {
    printBilingualRight(rows[i].he, rows[i].en, 188, y, frankruhl_hebrew_12, u8g2_font_6x12_tf);
    // English shows wall-clock time, Hebrew the halachic hour.
    String timeStr = languageEnglish ? epochToWallClockTime(rows[i].epoch) : epochToHalachicTime(rows[i].epoch);
    u8g2Fonts.setFont(languageEnglish ? u8g2_font_6x12_tf : frankruhl_hebrew_12);
    printHebrewLeft(timeStr.c_str(), 12, y);
    y += 20;
    if (i < rowCount - 1) {
      for (int xx = 12; xx < 188; xx += 5) {
        display.drawPixel(xx, y - 13, GxEPD_BLACK);
      }
    }
  }
}

// ============================================================
// Screen 4 (case 3) — Calendar Info: Omer count, or next holiday and candle
// lighting
// ============================================================
void drawCalendarInfo(time_t nowUTC) {
  display.fillScreen(GxEPD_WHITE);

  if (omerDay > 0) {
    printBilingualCentered("ספירת העומר", "OMER COUNT", 100, 26, frankruhl_hebrew_18, u8g2_font_helvB12_tf);

    char dayBuf[4];
    snprintf(dayBuf, sizeof(dayBuf), "%d", omerDay);
    u8g2Fonts.setFont(u8g2_font_helvB18_tf); // digit-capable stock font -- frankruhl_hebrew_18 has no ASCII digits
    printPlainCentered(dayBuf, 100, 76);

    String captionHe = String("יום ") + hebrewNumeral(omerDay) + " בעומר";
    String captionEn = String("Day ") + String(omerDay) + " of the Omer";
    printBilingualCentered(captionHe.c_str(), captionEn.c_str(), 100, 96, frankruhl_hebrew_12, u8g2_font_6x12_tf);

    int barX = 24, barY = 104, barW = 152, barH = 7;
    display.drawRect(barX, barY, barW, barH, GxEPD_BLACK);
    int fillW = (int)((barW - 2) * (omerDay / 49.0));
    for (int yy = barY + 1; yy < barY + barH - 1; yy += 3) {
      for (int xx = barX + 1; xx < barX + 1 + fillW; xx += 3) {
        display.drawPixel(xx, yy, GxEPD_BLACK);
      }
    }
  } else if (haveNextHoliday) {
    printBilingualCentered("חגים", "HOLIDAYS", 100, 26, frankruhl_hebrew_18, u8g2_font_helvB12_tf);
    display.drawLine(8, 36, 192, 36, GxEPD_BLACK);

    if (languageEnglish) {
      u8g2Fonts.setFont(u8g2_font_helvB12_tf);
      printPlainCentered(nextHolidayEn, 100, 68);
    } else {
      u8g2Fonts.setFont(frankruhl_hebrew_18);
      printHebrewCentered(nextHolidayHebrew, 100, 68);
    }

    int days = daysUntilNextHoliday(nowUTC);
    String captionHe, captionEn;
    if (days <= 0) { captionHe = "היום"; captionEn = "Today"; }
    else if (days == 1) { captionHe = "מחר"; captionEn = "Tomorrow"; }
    else {
      captionHe = String("בעוד ") + hebrewNumeral(days) + " ימים";
      captionEn = String("in ") + String(days) + " days";
    }
    printBilingualCentered(captionHe.c_str(), captionEn.c_str(), 100, 90, frankruhl_hebrew_12, u8g2_font_6x12_tf);

    display.drawLine(8, 108, 192, 108, GxEPD_BLACK);
    printBilingualCentered("הדלקת נרות הבאה", "NEXT CANDLE LIGHTING", 100, 124,
                            frankruhl_hebrew_12, u8g2_font_6x12_tf);
    if (haveNextCandle) {
      // English shows wall-clock time. Hebrew shows the halachic hour, worked out
      // from TODAY's day length: a small approximation for a later date.
      String timeStr = languageEnglish ? epochToWallClockTime(nextCandleEpoch) : epochToHalachicTime(nextCandleEpoch);
      int candleDays = (int)floor((double)(nextCandleEpoch - nowUTC) / 86400.0);
      String dayLabelHe, dayLabelEn;
      if (candleDays <= 0) { dayLabelHe = "היום"; dayLabelEn = "today"; }
      else if (candleDays == 1) { dayLabelHe = "מחר"; dayLabelEn = "tomorrow"; }
      else { dayLabelHe = String("בעוד ") + hebrewNumeral(candleDays) + " ימים"; dayLabelEn = String("in ") + String(candleDays) + " days"; }

      // Occasion line. A memo naming a parasha means an ordinary Shabbat, so it just
      // says "Shabbat"; a holiday eve names the holiday.
      if (nextCandleMemo[0] != '\0') {
        String memo = String(nextCandleMemo);
        const char* prefix = "Parashat ";
        if (memo.startsWith(prefix)) {
          if (languageEnglish) {
            u8g2Fonts.setFont(u8g2_font_6x12_tf);
            printPlainCentered("Shabbat", 100, 140);
          } else {
            u8g2Fonts.setFont(frankruhl_hebrew_12);
            printHebrewCentered("שבת", 100, 140);
          }
        } else {
          // Holiday eve. There is no Hebrew table for these names, so Hebrew mode shows
          // the English one.
          String occasionEn = String("for ") + memo;
          u8g2Fonts.setFont(u8g2_font_6x12_tf);
          printPlainCentered(occasionEn.c_str(), 100, 140);
        }
      }

      u8g2Fonts.setFont(languageEnglish ? u8g2_font_helvB12_tf : frankruhl_hebrew_18);
      printPlainCentered(timeStr.c_str(), 100, 164);
      printBilingualCentered(dayLabelHe.c_str(), dayLabelEn.c_str(), 100, 184, frankruhl_hebrew_12, u8g2_font_6x12_tf);
    } else {
      printBilingualCentered("אין נתונים", "no data", 100, 152, frankruhl_hebrew_12, u8g2_font_6x12_tf);
    }
  } else {
    printBilingualCentered("לוח שנה", "CALENDAR", 100, 26, frankruhl_hebrew_18, u8g2_font_helvB12_tf);
    display.drawLine(8, 36, 192, 36, GxEPD_BLACK);
    printBilingualCentered("אין נתוני חג", "No holiday data", 100, 100, frankruhl_hebrew_12, u8g2_font_6x12_tf);
  }
}

// ============================================================
// Screen 5 (case 4) — Torah Quotes
//   - header: this week's parasha
//   - body: today's quote, at one fixed size per language
//   - footer: the verse it comes from
// ============================================================
struct QuoteFont {
  const uint8_t* font;
  int above;        // tallest letter above the baseline
  int lineHeight;
};
// The FIRST size in each list is the page's size, the same every week: every
// quote in data/torah_quotes.csv fits at it. The rest are only a safety net,
// so that a much longer quote added later shrinks instead of being cut off.
static const QuoteFont HEBREW_QUOTE_FONTS[] = {
  { shaon_quote_34, 27, 33 },
  { shaon_quote_30, 24, 29 },
  { shaon_quote_24, 19, 24 },
  { shaon_quote_18, 14, 18 },
};
static const QuoteFont ENGLISH_QUOTE_FONTS[] = {
  { u8g2_font_helvB14_tf, 14, 20 },
  { u8g2_font_helvB12_tf, 12, 17 },
  { u8g2_font_helvB10_tf, 11, 14 },
};
#define QUOTE_FONT_COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

// Vowel points and cantillation can't be drawn by u8g2 (see README), so take
// them out rather than rely on missing glyphs. Keeps letters and maqaf.
String stripHebrewMarks(String in) {
  in.replace("\u00A0", " ");    // no-break and thin spaces around a paseq
  in.replace("\u2009", " ");
  in.replace("\u200A", " ");
  String out;
  for (int i = 0; i < (int)in.length(); i++) {
    uint8_t c = in[i], n = (i + 1 < (int)in.length()) ? in[i + 1] : 0;
    bool mark = (c == 0xD6 && n >= 0x91 && n != 0xBE)       // U+0591..05BF, not maqaf
             || (c == 0xD7 && n >= 0x80 && n <= 0x87);      // U+05C0..05C7
    if (mark) { i++; continue; }
    if (c == ' ' && (out.length() == 0 || out[out.length() - 1] == ' ')) continue;
    out += (char)c;
  }
  return out;
}

// The stock English fonts stop at Latin-1, so typographic punctuation would
// silently vanish.
String plainPunctuation(String s) {
  s.replace("…", "...");
  s.replace("—", " - ");
  s.replace("–", "-");
  s.replace("’", "'");
  s.replace("‘", "'");
  s.replace("“", "\"");
  s.replace("”", "\"");
  return s;
}

// Wrap at spaces and, if breakJoined, also after a maqaf or hyphen (which
// stays at the end of its line). Returns false if some single piece is wider
// than maxWidth on its own.
bool wrapQuote(const String& text, int maxWidth, bool breakJoined, std::vector<String>& lines) {
  lines.clear();
  bool fits = true;
  String line;
  bool joinTight = true;     // previous piece ended in a maqaf: no space
  int start = 0, len = text.length();
  while (start < len) {
    int end = start;
    bool maqaf = false;
    while (end < len && text[end] != ' ') {
      int joiner = 0;
      if ((uint8_t)text[end] == 0xD6 && end + 1 < len && (uint8_t)text[end + 1] == 0xBE) joiner = 2;
      else if (text[end] == '-' && end > start) joiner = 1;
      if (joiner && breakJoined) {
        end += joiner;
        maqaf = true;
        break;
      }
      end++;
    }
    String piece = text.substring(start, end);
    if (piece.length() > 0) {
      String candidate = line + (joinTight ? "" : " ") + piece;
      if (line.length() > 0 && u8g2Fonts.getUTF8Width(candidate.c_str()) > maxWidth) {
        lines.push_back(line);
        candidate = piece;
      }
      line = candidate;
      if (u8g2Fonts.getUTF8Width(line.c_str()) > maxWidth) fits = false;
      joinTight = maqaf;
    }
    start = maqaf ? end : end + 1;
    if (maqaf && start < len && text[start] == ' ') { start++; joinTight = false; }
  }
  if (line.length() > 0) lines.push_back(line);
  return fits;
}

// "Exodus 1:12" -> "שמות א׳ י״ב". Falls back to the input if it isn't in
// that shape.
String referenceToHebrew(const String& ref) {
  static const char* EN[] = {"Genesis", "Exodus", "Leviticus", "Numbers", "Deuteronomy"};
  static const char* HE[] = {"בראשית", "שמות", "ויקרא", "במדבר", "דברים"};
  static const char* UNITS[] = {"", "א", "ב", "ג", "ד", "ה", "ו", "ז", "ח", "ט"};
  static const char* TENS[]  = {"", "י", "כ", "ל", "מ", "נ", "ס", "ע", "פ", "צ"};
  int space = ref.indexOf(' '), colon = ref.indexOf(':');
  if (space < 0 || colon < space) return ref;
  String out;
  for (int i = 0; i < 5; i++) if (ref.substring(0, space) == EN[i]) out = HE[i];
  if (out.length() == 0) return ref;
  int nums[2] = { (int)ref.substring(space + 1, colon).toInt(), (int)ref.substring(colon + 1).toInt() };
  for (int n : nums) {
    if (n < 1 || n > 99) return ref;
    out += " ";
    if (n == 15) out += "ט״ו";
    else if (n == 16) out += "ט״ז";
    else if (n % 10 == 0) out += String(TENS[n / 10]) + "׳";
    else if (n < 10) out += String(UNITS[n]) + "׳";
    else out += String(TENS[n / 10]) + "״" + UNITS[n % 10];
  }
  return out;
}

// Lays text out in the first font that fits maxWidth x maxHeight. At each
// size, keeps joined words (אל־תירא) whole if possible. Returns the font's
// index in fonts[]; if nothing fits, that is the last one.
int fitQuote(const String& text, const QuoteFont* fonts, int fontCount,
             int maxWidth, int maxHeight, std::vector<String>& lines) {
  int fi = 0;
  bool breakJoined = false, fits = false;
  for (; fi < fontCount; fi++) {
    u8g2Fonts.setFont(fonts[fi].font);
    for (int pass = 0; pass < 2 && !fits; pass++) {
      breakJoined = (pass == 1);
      fits = wrapQuote(text, maxWidth, breakJoined, lines) &&
             (int)lines.size() * fonts[fi].lineHeight <= maxHeight;
    }
    if (fits) break;
  }
  if (!fits) fi = fontCount - 1;

  // Same number of lines, but as even as possible: no lone word at the end.
  std::vector<String> tighter;
  for (int w = maxWidth - 4; w > 40; w -= 4) {
    if (!wrapQuote(text, w, breakJoined, tighter) || tighter.size() != lines.size()) break;
    lines = tighter;
  }
  return fi;
}

void drawTorahQuotes(time_t nowUTC) {
  const int MAX_W = 188, ENGLISH_MAX_W = 176;
  display.fillScreen(GxEPD_WHITE);

  // Header: parasha name, a size smaller only if it is too wide.
  String title = languageEnglish ? String("TORAH QUOTES") : String("דברי תורה");
  if (haveTorahParasha) {
    title = languageEnglish ? String(torahParashaName)
                            : stripHebrewMarks(parshaNameToHebrew(String(torahParashaName)));
    if (languageEnglish) title.toUpperCase();
  }
  const uint8_t* titleFonts[3] = { shaon_quote_30, shaon_quote_24, shaon_quote_18 };
  if (languageEnglish) {
    titleFonts[0] = u8g2_font_helvB14_tf;
    titleFonts[1] = u8g2_font_helvB12_tf;
    titleFonts[2] = u8g2_font_helvB10_tf;
  }
  for (int i = 0; i < 3; i++) {
    u8g2Fonts.setFont(titleFonts[i]);
    if (u8g2Fonts.getUTF8Width(title.c_str()) <= MAX_W) break;
  }
  printHebrewCentered(title.c_str(), 100, languageEnglish ? 25 : 27);  // reverses only in Hebrew mode
  display.drawLine(8, 35, 192, 35, GxEPD_BLACK);

  String quoteHe, quoteEn, ref;
  bool found = haveTorahParasha &&
               findTodayQuote(String(torahParashaName), computeTodayDayOfWeek(nowUTC), quoteHe, quoteEn, ref);
  String text = languageEnglish ? plainPunctuation(quoteEn) : stripHebrewMarks(quoteHe);
  text.trim();
  if (!found || text.length() == 0) {
    printBilingualCentered("טרם נטען ציטוט ליום זה", "No quote loaded for today yet", 100, 110,
                            shaon_quote_18, u8g2_font_6x12_tf);
    return;
  }

  // Footer: where the quote is from.
  int bodyBottom = 196;
  if (ref.length() > 0) {
    bodyBottom = 177;
    display.drawLine(8, 179, 192, 179, GxEPD_BLACK);
    u8g2Fonts.setFont(languageEnglish ? u8g2_font_helvB10_tf : shaon_quote_18);
    String shown = languageEnglish ? ref : referenceToHebrew(ref);
    // An unrecognised reference stays in English even in Hebrew mode.
    if (!languageEnglish && shown == ref) {
      u8g2Fonts.setFont(u8g2_font_helvB10_tf);
      printPlainCentered(shown.c_str(), 100, 194);
    } else {
      printHebrewCentered(shown.c_str(), 100, 195);
    }
  }

  // Body: one fixed size per language (see the font lists above).
  const int bodyTop = 39;
  std::vector<String> lines;
  const QuoteFont* fonts = languageEnglish ? ENGLISH_QUOTE_FONTS : HEBREW_QUOTE_FONTS;
  int fontCount = languageEnglish ? QUOTE_FONT_COUNT(ENGLISH_QUOTE_FONTS) : QUOTE_FONT_COUNT(HEBREW_QUOTE_FONTS);
  int fi = fitQuote(text, fonts, fontCount, languageEnglish ? ENGLISH_MAX_W : MAX_W, bodyBottom - bodyTop, lines);

  const QuoteFont& qf = fonts[fi];
  int y = bodyTop + (bodyBottom - bodyTop - (int)lines.size() * qf.lineHeight) / 2 + qf.above;
  for (const String& line : lines) {
    printHebrewCentered(line.c_str(), 100, y);
    y += qf.lineHeight;
  }
}

// ============================================================
// Screen 6 (case 5) — Weather
// ============================================================
static const char* HEBREW_WEEKDAY[7] = {"א׳","ב׳","ג׳","ד׳","ה׳","ו׳","שבת"};
static const char* ENGLISH_WEEKDAY[7] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};

void drawWeather() {
  display.fillScreen(GxEPD_WHITE);
  printBilingualCentered("מזג אוויר", "WEATHER", 100, 24, frankruhl_hebrew_18, u8g2_font_helvB12_tf);
  display.drawLine(8, 36, 192, 36, GxEPD_BLACK);

  // City name: a proper noun, so not translated.
  if (haveCityName && cityName[0] != '\0') {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    printPlainCentered(cityName, 100, 48);
  }

  if (!haveWeather) {
    printBilingualCentered("אין נתונים", "No data yet", 100, 100, frankruhl_hebrew_12, u8g2_font_5x7_tf);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, 190);
    u8g2Fonts.print("Weather fetch pending/failed");
    return;
  }

  WeatherIconCat cat = weatherCodeToIcon(weatherCode);

  char tempBuf[8];
  snprintf(tempBuf, sizeof(tempBuf), "%d\xB0", (int)round(weatherTemp));
  u8g2Fonts.setFont(u8g2_font_helvB18_tf);
  int tempW = u8g2Fonts.getUTF8Width(tempBuf);

  // Centre icon + gap + temperature as one group, using the measured text width.
  const int mainIconR = 20;
  const int iconTempGap = 14; // px between icon's right edge and the temp text
  int groupW = mainIconR * 2 + iconTempGap + tempW;
  int groupStartX = 100 - groupW / 2;
  int iconCx = groupStartX + mainIconR;
  int tempCx = groupStartX + mainIconR * 2 + iconTempGap + tempW / 2;

  drawWeatherIcon(cat, iconCx, 78, mainIconR);
  printPlainCentered(tempBuf, tempCx, 86);

  char humNum[8], windNum[24];
  snprintf(humNum, sizeof(humNum), "%d%%", weatherHumidity);
  snprintf(windNum, sizeof(windNum), "%d %s", (int)round(weatherWindSpeed), compassDirection(weatherWindDir));
  if (languageEnglish) {
    char humBuf[16], windBuf[28];
    snprintf(humBuf, sizeof(humBuf), "HUMIDITY %s", humNum);
    snprintf(windBuf, sizeof(windBuf), "WIND %s", windNum);
    u8g2Fonts.setFont(u8g2_font_6x12_tf);
    int humW = u8g2Fonts.getUTF8Width(humBuf);
    int windW = u8g2Fonts.getUTF8Width(windBuf);
    const int groupGap = 16;
    int totalW = humW + groupGap + windW;
    int startX = 100 - totalW / 2;
    u8g2Fonts.setCursor(startX, 122); u8g2Fonts.print(humBuf);
    u8g2Fonts.setCursor(startX + humW + groupGap, 122); u8g2Fonts.print(windBuf);
  } else {
    const int pairGap = 8;     // px between a value and its own label
    const int groupGap = 20;   // px between the humidity pair and the wind pair
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    String humLabel = reverseUTF8("לחות");
    String windLabel = reverseUTF8("רוח");
    int humLabelW = u8g2Fonts.getUTF8Width(humLabel.c_str());
    int windLabelW = u8g2Fonts.getUTF8Width(windLabel.c_str());

    u8g2Fonts.setFont(u8g2_font_6x12_tf);
    int humNumW = u8g2Fonts.getUTF8Width(humNum);
    int windNumW = u8g2Fonts.getUTF8Width(windNum);

    int humPairW = humNumW + pairGap + humLabelW;
    int windPairW = windNumW + pairGap + windLabelW;
    int totalW = humPairW + groupGap + windPairW;
    int startX = 100 - totalW / 2;

    u8g2Fonts.setFont(u8g2_font_6x12_tf);
    u8g2Fonts.setCursor(startX, 122); u8g2Fonts.print(humNum);
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    u8g2Fonts.setCursor(startX + humNumW + pairGap, 122); u8g2Fonts.print(humLabel);

    int windPairStartX = startX + humPairW + groupGap;
    u8g2Fonts.setFont(u8g2_font_6x12_tf);
    u8g2Fonts.setCursor(windPairStartX, 122); u8g2Fonts.print(windNum);
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    u8g2Fonts.setCursor(windPairStartX + windNumW + pairGap, 122); u8g2Fonts.print(windLabel);
  }

  display.drawLine(8, 134, 192, 134, GxEPD_BLACK);

  int weekdayY = 154;
  int iconY = 170;
  int iconR = 10;
  int tempY = 192;

  int colW = (192 - 12) / FORECAST_DAYS;
  for (int i = 0; i < FORECAST_DAYS; i++) {
    int cx = 12 + colW * i + colW / 2;
    if (forecastWeekday[i] >= 0 && forecastWeekday[i] < 7) {
      if (languageEnglish) {
        u8g2Fonts.setFont(u8g2_font_6x12_tf);
        printPlainCentered(ENGLISH_WEEKDAY[forecastWeekday[i]], cx, weekdayY);
      } else {
        u8g2Fonts.setFont(frankruhl_hebrew_12);
        printHebrewCentered(HEBREW_WEEKDAY[forecastWeekday[i]], cx, weekdayY);
      }
    }
    if (forecastCode[i] >= 0) {
      drawWeatherIcon(weatherCodeToIcon(forecastCode[i]), cx, iconY, iconR);
    }
    char t[6]; snprintf(t, sizeof(t), "%d\xB0", forecastTempMax[i]);
    u8g2Fonts.setFont(u8g2_font_6x12_tf);
    int tw = u8g2Fonts.getUTF8Width(t);
    u8g2Fonts.setCursor(cx - tw/2, tempY);
    u8g2Fonts.print(t);
    if (i < FORECAST_DAYS - 1) {
      display.drawLine(12 + colW * (i+1), 140, 12 + colW * (i+1), 186, GxEPD_BLACK);
    }
  }
}

// Names for the on/off list in Settings.
static const char* SCREEN_NAMES[6] = {
  "Digital Watch Face", "Analog Watch Face", "Zmanim List",
  "Calendar Info", "Torah Quotes", "Weather"
};

static const int SETTINGS_CONTENT_TOP = 36;
static const int SETTINGS_CONTENT_BOTTOM = 184;
static const int SETTINGS_FOOTER_Y = 195;

void drawProvisioningScreen(bool waitingForSubmit) {
  display.fillScreen(GxEPD_WHITE);
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered("WiFi / Location Setup", 100, 30);
  display.drawLine(8, 40, 192, 40, GxEPD_BLACK);

  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  u8g2Fonts.setCursor(12, 60);  u8g2Fonts.print("1. On your phone, connect to WiFi:");
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered(SETUP_AP_SSID, 100, 78);

  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  u8g2Fonts.setCursor(12, 100); u8g2Fonts.print("2. A setup page should open");
  u8g2Fonts.setCursor(12, 112); u8g2Fonts.print("   automatically. If not, go to:");
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered("192.168.4.1", 100, 130);

  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  u8g2Fonts.setCursor(12, 150); u8g2Fonts.print("3. Enter WiFi name/password and");
  u8g2Fonts.setCursor(12, 162); u8g2Fonts.print("   zip code, then tap Save.");

  display.drawLine(8, 176, 192, 176, GxEPD_BLACK);
  u8g2Fonts.setCursor(12, 192);
  u8g2Fonts.print(waitingForSubmit ? "Waiting... (times out in 5 min)" : "Done.");
}

// ============================================================
// Screen 7 (case 6) — Settings
// English only, on purpose: no Hebrew font stays legible at the size this many
// rows need.
// ============================================================
void drawSettings() {
  display.fillScreen(GxEPD_WHITE);
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered("Settings", 100, 22);
  display.drawLine(8, 32, 192, 32, GxEPD_BLACK);

  // rowY[] holds one position per cursor stop; headers and the Last Updated line
  // are not stops.
  int rowY[13];
  int headerY[5];
  int simY = 44;
  headerY[0] = simY;            simY += 14; rowY[0] = simY;
  simY += 12; simY += 12;
  headerY[1] = simY;            simY += 14; rowY[1] = simY;
  simY += 12; simY += 12;
  headerY[2] = simY;            simY += 14; rowY[2] = simY;
  simY += 12; simY += 12;
  headerY[3] = simY;            simY += 14;
  int screenRowY[6];
  for (int i = 0; i < 6; i++) { screenRowY[i] = simY; simY += 13; }
  for (int i = 0; i < 6; i++) rowY[3 + i] = screenRowY[i];
  simY += 12; simY += 12;
  headerY[4] = simY;            simY += 14; rowY[9] = simY;   // WiFi
  simY += 13; rowY[10] = simY;                                // Zip (NOW a real cursor stop)
  simY += 13; rowY[11] = simY;                                // Serve Debug Log
  simY += 13; rowY[12] = simY;                                // Power Off
  simY += 12; int lastUpdatedRowY = simY;
  simY += 12; // room for the section-divider line under Setup
  int totalContentBottom = simY;

  int boxTopMargin = (settingsCursor == 0) ? 12 : 9;
  int selectedY = rowY[settingsCursor];
  int scrollOffset = 0;
  if (selectedY + 3 > SETTINGS_CONTENT_BOTTOM) {
    scrollOffset = (selectedY + 3) - SETTINGS_CONTENT_BOTTOM;
  } else if (selectedY - boxTopMargin < SETTINGS_CONTENT_TOP) {
    scrollOffset = (selectedY - boxTopMargin) - SETTINGS_CONTENT_TOP;
  }
  int maxScroll = totalContentBottom - SETTINGS_CONTENT_BOTTOM;
  if (maxScroll < 0) maxScroll = 0;
  // Last Updated sits below the last cursor stop, so scroll all the way down
  // there or it could never be seen.
  if (settingsCursor == 12) {
    scrollOffset = maxScroll;
  }
  if (scrollOffset > maxScroll) scrollOffset = maxScroll;
  if (scrollOffset < 0) scrollOffset = 0;

  auto visible = [&](int yPos) -> bool {
    int scrolledY = yPos - scrollOffset;
    return scrolledY >= SETTINGS_CONTENT_TOP - 2 && scrolledY <= SETTINGS_CONTENT_BOTTOM + 2;
  };

  int y;

  // Row 0: Language (Hebrew / English)
  if (visible(headerY[0])) {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, headerY[0] - scrollOffset);
    u8g2Fonts.print("LANGUAGE");
  }
  y = rowY[0] - scrollOffset;
  if (visible(rowY[0])) {
    bool selected = (settingsCursor == 0);
    if (selected) display.drawRect(8, y - 12, 184, 15, GxEPD_BLACK);
    display.drawCircle(24, y - 3, 4, GxEPD_BLACK);
    if (!languageEnglish) display.fillCircle(24, y - 3, 2, GxEPD_BLACK);
    // Each language is named in itself, so you can always find your way back.
    u8g2Fonts.setFont(frankruhl_hebrew_12v2);
    printHebrewLeft("עברית", 34, y);
    display.drawCircle(84, y - 3, 4, GxEPD_BLACK);
    if (languageEnglish) display.fillCircle(84, y - 3, 2, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(94, y); u8g2Fonts.print("English");
  }
  if (visible(rowY[0] + 12)) {
    display.drawLine(8, rowY[0] + 12 - scrollOffset, 192, rowY[0] + 12 - scrollOffset, GxEPD_BLACK);
  }

  // Row 1: Temperature unit (F / C)
  if (visible(headerY[1])) {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, headerY[1] - scrollOffset);
    u8g2Fonts.print("TEMPERATURE");
  }
  y = rowY[1] - scrollOffset;
  if (visible(rowY[1])) {
    bool selected = (settingsCursor == 1);
    if (selected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    display.drawCircle(24, y - 3, 4, GxEPD_BLACK);
    if (tempFahrenheit) display.fillCircle(24, y - 3, 2, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(34, y); u8g2Fonts.print("\xB0" "F");
    display.drawCircle(84, y - 3, 4, GxEPD_BLACK);
    if (!tempFahrenheit) display.fillCircle(84, y - 3, 2, GxEPD_BLACK);
    u8g2Fonts.setCursor(94, y); u8g2Fonts.print("\xB0" "C");
  }
  if (visible(rowY[1] + 12)) {
    display.drawLine(8, rowY[1] + 12 - scrollOffset, 192, rowY[1] + 12 - scrollOffset, GxEPD_BLACK);
  }

  // Row 2: Zmanim method (GRA / MGA)
  if (visible(headerY[2])) {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, headerY[2] - scrollOffset);
    u8g2Fonts.print("ZMANIM METHOD");
  }
  y = rowY[2] - scrollOffset;
  if (visible(rowY[2])) {
    bool selected = (settingsCursor == 2);
    if (selected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    display.drawCircle(24, y - 3, 4, GxEPD_BLACK);
    if (!zmanimMethodMGA) display.fillCircle(24, y - 3, 2, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(34, y); u8g2Fonts.print("GRA");
    display.drawCircle(84, y - 3, 4, GxEPD_BLACK);
    if (zmanimMethodMGA) display.fillCircle(84, y - 3, 2, GxEPD_BLACK);
    u8g2Fonts.setCursor(94, y); u8g2Fonts.print("MGA");
  }
  if (visible(rowY[2] + 12)) {
    display.drawLine(8, rowY[2] + 12 - scrollOffset, 192, rowY[2] + 12 - scrollOffset, GxEPD_BLACK);
  }

  // "SCREENS (ON/OFF)" header + 6 checkbox rows
  if (visible(headerY[3])) {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, headerY[3] - scrollOffset);
    u8g2Fonts.print("SCREENS (ON/OFF)");
  }
  for (int i = 0; i < 6; i++) {
    if (!visible(screenRowY[i])) continue;
    y = screenRowY[i] - scrollOffset;
    bool selected = (settingsCursor == i + 3);
    if (selected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    display.drawRect(20, y - 8, 10, 10, GxEPD_BLACK);
    if (screenEnabled[i]) {
      display.drawLine(22, y - 3, 24, y - 1, GxEPD_BLACK);
      display.drawLine(24, y - 1, 28, y - 7, GxEPD_BLACK);
    }
    // Set the font every time: when the header above has scrolled out of view,
    // nothing else has set it.
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(38, y);
    u8g2Fonts.print(SCREEN_NAMES[i]);
  }

  // 12px above the next header, like every other divider.
  int screensToSetupDividerY = headerY[4] - 12;
  if (visible(screensToSetupDividerY)) {
    display.drawLine(8, screensToSetupDividerY - scrollOffset, 192, screensToSetupDividerY - scrollOffset, GxEPD_BLACK);
  }

  // "SETUP" header, then WiFi, Zip, Serve Debug Log and Power Off
  if (visible(headerY[4])) {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, headerY[4] - scrollOffset);
    u8g2Fonts.print("SETUP");
  }

  // Row 9: WiFi
  if (visible(rowY[9])) {
    y = rowY[9] - scrollOffset;
    bool wifiSelected = (settingsCursor == 9);
    if (wifiSelected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, y);
    u8g2Fonts.print("WiFi: ");
    if (wifiSsid[0] != '\0') {
      u8g2Fonts.print(wifiSsid);
    } else {
      u8g2Fonts.print("not set");
    }
    if (wifiSelected) {
      const char* hint = "HOLD to configure";
      int hintW = u8g2Fonts.getUTF8Width(hint);
      u8g2Fonts.setCursor(188 - hintW, y);
      u8g2Fonts.print(hint);
    }
  }

  // Row 10: Zip. Opens the same setup portal as WiFi.
  if (visible(rowY[10])) {
    y = rowY[10] - scrollOffset;
    bool zipSelected = (settingsCursor == 10);
    if (zipSelected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, y);
    u8g2Fonts.print("Zip: ");
    if (zipCode[0] != '\0') {
      u8g2Fonts.print(zipCode);
    } else {
      u8g2Fonts.print("not set");
    }
    if (zipSelected) {
      const char* hint = "HOLD to configure";
      int hintW = u8g2Fonts.getUTF8Width(hint);
      u8g2Fonts.setCursor(188 - hintW, y);
      u8g2Fonts.print(hint);
    }
  }

  // Row 11: Serve Debug Log
  if (visible(rowY[11])) {
    y = rowY[11] - scrollOffset;
    bool selected = (settingsCursor == 11);
    if (selected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, y);
    u8g2Fonts.print("Serve Debug Log");
    if (selected) {
      const char* hint = "HOLD to activate";
      int hintW = u8g2Fonts.getUTF8Width(hint);
      u8g2Fonts.setCursor(188 - hintW, y);
      u8g2Fonts.print(hint);
    }
  }

  // Row 12: Power Off
  if (visible(rowY[12])) {
    y = rowY[12] - scrollOffset;
    bool selected = (settingsCursor == 12);
    if (selected) display.drawRect(8, y - 9, 184, 12, GxEPD_BLACK);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, y);
    u8g2Fonts.print("Power Off");
    if (selected) {
      const char* hint = "HOLD to power off";
      u8g2Fonts.setCursor(188 - u8g2Fonts.getUTF8Width(hint), y);
      u8g2Fonts.print(hint);
    }
  }

  // Last Updated: information only, not a cursor stop.
  if (visible(lastUpdatedRowY)) {
    y = lastUpdatedRowY - scrollOffset;
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    u8g2Fonts.setCursor(12, y);
    if (lastSuccessfulUpdateEpoch > 0) {
      struct tm updTm;
      time_t shifted = lastSuccessfulUpdateEpoch + localUtcOffsetSec;
      gmtime_r(&shifted, &updTm);
      char buf[40];
      snprintf(buf, sizeof(buf), "Last Updated: %02d:%02d, %02d/%02d/%04d",
        updTm.tm_hour, updTm.tm_min, updTm.tm_mon+1, updTm.tm_mday, updTm.tm_year+1900);
      u8g2Fonts.print(buf);
    } else {
      u8g2Fonts.print("Last Updated: never");
    }
  }

  if (visible(lastUpdatedRowY + 10)) {
    display.drawLine(8, lastUpdatedRowY + 10 - scrollOffset, 192, lastUpdatedRowY + 10 - scrollOffset, GxEPD_BLACK);
  }

  // Footer, fixed below the scrolling rows.
  display.drawLine(8, SETTINGS_FOOTER_Y - 9, 192, SETTINGS_FOOTER_Y - 9, GxEPD_BLACK);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  u8g2Fonts.setCursor(12, SETTINGS_FOOTER_Y);
  u8g2Fonts.print("TOP BUTTONS: move   HOLD: select");
}

// ---- Always-RTL print helpers ----
// The normal helpers skip the RTL reversal in English mode, where they are
// handed English text. Shiviti text is Hebrew in BOTH modes, so these always
// reverse.
void printHebrewCenteredRTL(const char* s, int cx, int y) {
  String r = reverseUTF8(s);
  int w = u8g2Fonts.getUTF8Width(r.c_str());
  u8g2Fonts.setCursor(cx - w/2, y); u8g2Fonts.print(r);
}
void printHebrewRightRTL(const char* s, int rx, int y) {
  String r = reverseUTF8(s);
  int w = u8g2Fonts.getUTF8Width(r.c_str());
  u8g2Fonts.setCursor(rx - w, y); u8g2Fonts.print(r);
}

// ============================================================
// Shiviti mode, page 0 — the shiviti itself
// Unpointed, because u8g2 can't stack nikkud. The baselines were placed from
// measured ink; re-measure if you change a font size.
// ============================================================
void drawShivitiScreen() {
  display.fillScreen(GxEPD_WHITE);

  // Corner brackets, matching the HUD framing used across the other screens.
  const int in = 6, arm = 17;
  for (int c = 0; c < 4; c++) {
    int x = (c & 1) ? 200 - in : in;
    int y = (c & 2) ? 200 - in : in;
    int dx = (c & 1) ? -arm : arm;
    int dy = (c & 2) ? -arm : arm;
    display.drawLine(x, y, x + dx, y, GxEPD_BLACK);
    display.drawLine(x, y, x, y + dy, GxEPD_BLACK);
    display.drawLine(x, y + (dy > 0 ? 1 : -1), x + dx, y + (dy > 0 ? 1 : -1), GxEPD_BLACK);
    display.drawLine(x + (dx > 0 ? 1 : -1), y, x + (dx > 0 ? 1 : -1), y + dy, GxEPD_BLACK);
  }
  display.drawRect(14, 14, 172, 172, GxEPD_BLACK);

  u8g2Fonts.setFont(frankruhl_hebrew_18);
  printHebrewCenteredRTL("שויתי", 100, 74);

  u8g2Fonts.setFont(frankruhl_hebrew_42);
  printHebrewCenteredRTL("יהוה", 100, 126);

  u8g2Fonts.setFont(frankruhl_hebrew_18);
  printHebrewCenteredRTL("לנגדי תמיד", 100, 166);
}

// ============================================================
// Shiviti mode, pages 1..22 — one Hebrew letter each
// Position bar on top, paleo form bottom-left, letter name bottom-right. The
// paleo glyphs are XBM bitmaps (no u8g2 font has them): use drawXBitmap, since
// drawBitmap would mirror them.
// ============================================================
static const char* const SHIVITI_LETTERS[22] = {
  "א","ב","ג","ד","ה","ו","ז","ח","ט","י","כ","ל",
  "מ","נ","ס","ע","פ","צ","ק","ר","ש","ת"
};
static const char* const SHIVITI_LETTER_NAMES[22] = {
  "אלף","בית","גימל","דלת","הא","וו","זין","חית","טית","יוד","כף","למד",
  "מם","נון","סמך","עין","פא","צדי","קוף","ריש","שין","תו"
};

void drawShivitiLetter(int i) {
  if (i < 0 || i > 21) return;
  display.fillScreen(GxEPD_WHITE);

  const int in = 6, arm = 14;
  for (int c = 0; c < 4; c++) {
    int x = (c & 1) ? 200 - in : in;
    int y = (c & 2) ? 200 - in : in;
    int dx = (c & 1) ? -arm : arm;
    int dy = (c & 2) ? -arm : arm;
    display.drawLine(x, y, x + dx, y, GxEPD_BLACK);
    display.drawLine(x, y, x, y + dy, GxEPD_BLACK);
  }

  // Position bar: 22 segments, filled up to the current letter.
  const int x0 = 22, x1 = 178;
  const float segW = (float)(x1 - x0 - 21 * 2) / 22.0f;
  for (int k = 0; k < 22; k++) {
    int x = x0 + (int)(k * (segW + 2));
    if (k <= i) display.fillRect(x, 20, (int)segW + 1, 3, GxEPD_BLACK);
    else        display.drawLine(x, 21, x + (int)segW, 21, GxEPD_BLACK);
  }

  // Baseline 115 centres a typical letter (55px, no descent) between the bar and
  // the footer rule, and still clears lamed (76px up) and qof (15px down).
  u8g2Fonts.setFont(frankruhl_hebrew_68);
  printHebrewCenteredRTL(SHIVITI_LETTERS[i], 100, 115);

  display.drawLine(14, 152, 186, 152, GxEPD_BLACK);

  // Paleo form, bottom-left.
  const unsigned char* glyph =
    (const unsigned char*)pgm_read_ptr(&PALEO_GLYPHS[i]);
  display.drawXBitmap(20, 158, glyph, PALEO_W, PALEO_H, GxEPD_BLACK);

  // Name, bottom-right.
  u8g2Fonts.setFont(frankruhl_hebrew_18);
  printHebrewRightRTL(SHIVITI_LETTER_NAMES[i], 182, 182);
}

// ---- Screen dispatch ----
void drawCurrentScreen(time_t now, const String& heroTime, int battPct, bool charging) {
  // Shiviti mode is an overlay, not a member of the screen rotation, so it is
  // checked before currentScreen is consulted at all.
  if (shivitiMode) {
    if (shivitiIndex == 0) drawShivitiScreen();
    else                   drawShivitiLetter(shivitiIndex - 1);
    return;
  }
  switch (currentScreen) {
    case 0:  drawScreen1(now, heroTime, battPct, charging); break;
    case 1:  drawHalachicAnalog(now); break;
    case 2:  drawZmanimList(); break;
    case 3:  drawCalendarInfo(now); break;
    case 4:  drawTorahQuotes(now); break;
    case 5:  drawWeather(); break;
    case 6:  drawSettings(); break;
    default: drawScreen1(now, heroTime, battPct, charging); break;
  }
}

// ---- Fetch everything for the current Jewish day ----
// Needs WiFi up and the clock set; turns WiFi off when done.
// loadPercent drives the bar on the wake-up screen.
static volatile int loadPercent = 0;

bool fetchDayData() {
  time_t now; time(&now);
  int gy, gm, gd;
  epochToLocalYMD(now, &gy, &gm, &gd);
  bool okZ = fetchZmanim(gy,gm,gd);
  if (okZ && now > sunsetEpoch) {
    // Already past today's sunset: the Jewish day is tomorrow's date. Go
    // straight there rather than leave it to the rollover to fetch it again.
    epochToLocalYMD(now + 86400, &gy, &gm, &gd);
    okZ = fetchZmanim(gy,gm,gd);
  }
  loadPercent = 50;
  bool okD = fetchHebrewDate(gy,gm,gd);
  loadPercent = 60;
  fetchOmerDay(gy,gm,gd);
  loadPercent = 70;
  fetchNextHoliday(gy,gm,gd,now);
  moonFrac = calcMoonFraction(gy,gm,gd);
  loadPercent = 80;
  fetchWeather();
  wakesSinceWeatherFetch = 0;
  loadPercent = 90;
  fetchTorahQuotesCSV();
  wifiOff();
  loadPercent = 100;
  if (!okZ || !okD) return false;
  haveData = true;
  time(&lastSyncEpoch);
  time(&lastSuccessfulUpdateEpoch);
  return true;
}

// ---- WiFi, clock, then everything else ----
// Used on a fresh boot, after WiFi/zip setup, and for retries. On failure the
// existing data is left alone and the caller decides what to do next.
bool attemptInitialDataFetch() {
  Serial.println("Attempting initial data fetch (WiFi + NTP + zmanim/date/weather)");
  if (!wifiConnect()) {
    Serial.println("attemptInitialDataFetch: WiFi connect failed");
    return false;
  }
  // If NTP doesn't answer but the clock was already set earlier this power
  // cycle, carry on with it: slightly drifted beats no data at all.
  if (!syncClockFromNtp(30000) && !clockIsSynced()) {
    Serial.println("attemptInitialDataFetch: NTP sync failed");
    wifiOff();
    return false;
  }
  return fetchDayData();
}

// Set by anything that needs the slower full refresh on the next draw.
static bool fullRefreshRequested = false;
static bool powerOffRequested = false;

// Wakes on any button (LOW), or at the next minute boundary.
void goToSleepUntilNextMinute() {
  pinMode(MENU_BTN_PIN,INPUT_PULLUP);
  pinMode(BACK_BTN_PIN,INPUT_PULLUP);
  pinMode(UP_BTN_PIN,INPUT_PULLUP);
  pinMode(DOWN_BTN_PIN,INPUT_PULLUP);
  Serial.flush();
  time_t nowForSleep; time(&nowForSleep);
  struct tm stm; localtime_r(&nowForSleep, &stm);
  int secsToNextMin = 60 - stm.tm_sec;
  if (secsToNextMin <= 0) secsToNextMin = 60;
  esp_sleep_enable_timer_wakeup((uint64_t)secsToNextMin * 1000000ULL);
  uint64_t wakeMask = BTN_PIN_MASK & ~stuckButtonMask;
  if (wakeMask) esp_sleep_enable_ext1_wakeup(wakeMask, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}

void activateSettingsRow() {
  Serial.printf("Settings row %d activated\n", settingsCursor);
    if (settingsCursor >= 9) fullRefreshRequested = true;  // full-screen takeovers
    if (settingsCursor == 0) {
      languageEnglish = !languageEnglish;
      prefs.putBool("lang", languageEnglish);
    } else if (settingsCursor == 1) {
      tempFahrenheit = !tempFahrenheit;
      prefs.putBool("tempF", tempFahrenheit);
      if (wifiConnect()) {
        fetchWeather();
        wifiOff();
      }
      wakesSinceWeatherFetch = 0;
    } else if (settingsCursor == 2) {
      zmanimMethodMGA = !zmanimMethodMGA;
      prefs.putBool("mga", zmanimMethodMGA);
    } else if (settingsCursor >= 3 && settingsCursor <= 8) {
      int idx = settingsCursor - 3;
      screenEnabled[idx] = !screenEnabled[idx];
      char key[8]; snprintf(key, sizeof(key), "scr%d", idx);
      prefs.putBool(key, screenEnabled[idx]);
    } else if (settingsCursor == 9 || settingsCursor == 10) {
      startProvisioning();
      discardButtonPresses();
      // This must go through attemptInitialDataFetch(), which waits for a real clock.
      // Fetching with an unset clock loads zmanim for 1970 and, by marking the data
      // as good, switches off the retries that would have fixed it.
      if (attemptInitialDataFetch()) {
        Serial.println("Post-provisioning fetch succeeded");
        dataFetchRetryCount = 0;
      } else {
        Serial.println("Post-provisioning fetch failed -- backoff retry will keep trying");
      }
    } else if (settingsCursor == 11) {
      startLogServer();
      discardButtonPresses();
    } else if (settingsCursor == 12) {
      powerOffRequested = true;
    }
}

// ---- Button actions ----
// Handles every queued press. Returns whether there were any.
bool handleButtonPresses() {
  bool any = false;
  while (buttonPending() && !powerOffRequested) {
    const uint32_t mySlot = btnTail;
    const ButtonPress& p = btnQueue[mySlot % BTN_QUEUE_SIZE];
    any = true;

    if (shivitiMode) {
      // Top pair pages through shiviti -> alef .. tav; either bottom button
      // dismisses and restores the screen underneath. No holds in here: a
      // long press on the top pair is simply a page turn. These pages stay up
      // indefinitely with no later refresh to tidy them, so always draw clean.
      fullRefreshRequested = true;
      if (p.pin == BACK_BTN_PIN) {
        shivitiIndex = (shivitiIndex + SHIVITI_PAGE_COUNT - 1) % SHIVITI_PAGE_COUNT;
      } else if (p.pin == UP_BTN_PIN) {
        shivitiIndex = (shivitiIndex + 1) % SHIVITI_PAGE_COUNT;
      } else {
        shivitiMode = false;
        shivitiIndex = 0;
        currentScreen = screenBeforeShiviti;
      }

    } else if (p.pin == MENU_BTN_PIN || p.pin == DOWN_BTN_PIN) {
      // Bottom pair: previous / next enabled screen. Settings (6) is always on.
      int step = (p.pin == DOWN_BTN_PIN) ? 1 : NUM_SCREENS - 1;
      int target = currentScreen;
      for (int tries = 0; tries < NUM_SCREENS; tries++) {
        target = (target + step) % NUM_SCREENS;
        if (target == 6 || screenEnabled[target]) break;
      }
      currentScreen = target;

    } else if (currentScreen == 6) {
      // Settings, top pair: tap moves the cursor, hold activates the row.
      if (pressWasHold(p, SETTINGS_HOLD_MS)) {
        activateSettingsRow();
      } else {
        // 13 cursor stops (0-12); +12 is -1 modulo 13.
        settingsCursor = (settingsCursor + (p.pin == BACK_BTN_PIN ? 12 : 1)) % 13;
      }

    } else if (p.pin == BACK_BTN_PIN) {
      // Top-left: tap redraws cleanly, long hold powers off. Not when
      // top-right is down too: that is the hardware reset combo.
      if (pressWasHold(p, POWER_OFF_HOLD_MS) && digitalRead(UP_BTN_PIN) == HIGH) powerOffRequested = true;
      else fullRefreshRequested = true;

    } else if (pressWasHold(p, SHIVITI_HOLD_MS)) {
      screenBeforeShiviti = currentScreen;
      shivitiMode = true;
      shivitiIndex = 0;
      fullRefreshRequested = true;

    } else {
      // Any release before SHIVITI_HOLD_MS is a tap, so there is no
      // in-between duration that does nothing.
      languageEnglish = !languageEnglish;
      prefs.putBool("lang", languageEnglish);
    }

    // A setup screen may already have discarded the queue.
    if (btnTail == mySlot) btnTail = mySlot + 1;
  }
  return any;
}

// ---- Wake-cycle steps ----
// Separate functions, so a wake can draw first and fetch second, and draw again
// if a button is pressed while it is still awake.
static String logRollover = "n/a";
static String logWeather  = "n/a";
static String logRetry    = "n/a";
static int    lastBattPct = -1;
static bool   lastSyncFresh = false;

// Button-driven draws use the quick partial refresh (~0.5s) rather than the
// flashing full one (~2s). Switching between whole screens leaves more
// ghosting than a ticking minute does, so each one counts as several minutes
// towards the periodic full refresh that clears it.
#define FULL_REFRESH_EVERY 60
#define BUTTON_DRAW_GHOST_WEIGHT 8

void renderNow(bool forceFull, int ghostWeight) {
  time_t now; time(&now);
  String heroTime = haveData ? computeHalachicTime(now) : "—";
  lastBattPct = readBatteryPct();
  bool charging = isCharging();
  lastSyncFresh = haveData && lastSyncEpoch > 0 &&
                  (now - lastSyncEpoch) < SYNC_STALE_SECONDS;

  bool full = forceFull || fullRefreshRequested || wakesSinceFullRefresh >= FULL_REFRESH_EVERY;
  fullRefreshRequested = false;
  if (full) {
    wakesSinceFullRefresh = 0;
    display.setFullWindow();
  } else {
    wakesSinceFullRefresh += ghostWeight;
    display.setPartialWindow(0, 0, display.width(), display.height());
  }
  display.firstPage();
  do { drawCurrentScreen(now, heroTime, lastBattPct, charging); } while (display.nextPage());
  Serial.printf("Rendered screen %d (%s), halachic %s\n",
    currentScreen, full ? "full" : "partial", heroTime.c_str());
}

// An unset clock makes every comparison here meaningless, hence the check.
bool rolloverDue() {
  time_t now; time(&now);
  return haveData && clockIsSynced() && now > sunsetEpoch;
}

// afterButton: running behind a screen the user just asked for, so stand
// aside if they press something else. The next wake picks it up again.
void runSunsetRollover(bool afterButton) {
  Serial.println("Past sunset — Jewish day rolled over, re-fetching");
  time_t oldSunset = sunsetEpoch;
  bool rolloverOk = false;
  bool wifiOk = wifiConnect(afterButton);
  if (!wifiOk && afterButton && buttonPending()) {
    wifiOff();
    logRollover = "postponed";
    return;
  }
  if (wifiOk) {
    // Correct the clock before deciding which day to fetch. If it turns out
    // the clock was fast and sunset hasn't happened yet, there is nothing to
    // roll over: keep today's data and let a later wake do it.
    syncClockFromNtp(20000);
    if (!rolloverDue()) {
      wifiOff();
      logRollover = "early(clockWasFast)";
      return;
    }
    time_t now; time(&now);
    int gy, gm, gd;
    epochToLocalYMD(now + 86400, &gy, &gm, &gd);
    bool okZ = fetchZmanim(gy,gm,gd);
    fetchHebrewDate(gy,gm,gd);
    fetchOmerDay(gy,gm,gd);
    fetchNextHoliday(gy,gm,gd,now); // always -- also refreshes parasha
    moonFrac = calcMoonFraction(gy,gm,gd);
    // Refresh the Torah Quotes CSV once per Jewish day on this same WiFi
    // connection. A failed fetch leaves the previous cached copy in place.
    fetchTorahQuotesCSV();
    wifiOff();
    if (okZ && sunsetEpoch > oldSunset) {
      rolloverOk = true;
      time(&lastSyncEpoch);
      time(&lastSuccessfulUpdateEpoch);
    } else {
      Serial.println("Rollover fetch did not produce a newer sunset — will retry next wake");
    }
  } else {
    Serial.println("WiFi failed during sunset rollover — will retry next wake");
  }
  if (!rolloverOk) haveData = false;
  logRollover = String(wifiOk ? "wifiOK" : "wifiFAIL") + "/" + (rolloverOk ? "rolloverOK" : "rolloverFAIL");
}

// Runs after the minute has been drawn, so slow WiFi never holds up the time.
// New weather appears on the next draw, at most a minute later.
void runWeatherUpdate() {
  if (wakesSinceWeatherFetch < 30) {
    wakesSinceWeatherFetch++;
    return;
  }
  bool wifiOk = wifiConnect(true);
  if (!wifiOk && buttonPending()) {
    wifiOff();
    logWeather = "postponed";   // counter untouched, so the next wake retries
    return;
  }
  bool weatherOk = false;
  if (wifiOk) {
    time_t now; time(&now);
    long ntpAge = (long)(now - lastNtpEpoch);
    if (ntpAge < 0 || ntpAge > NTP_MAX_AGE_SECONDS) syncClockFromNtp(8000);
    weatherOk = fetchWeather();
    wifiOff();
  }
  logWeather = String(wifiOk ? "wifiOK" : "wifiFAIL") + "/" + (weatherOk ? "fetchOK" : "fetchFAIL");
  wakesSinceWeatherFetch = 0;
}

// ---- Power off ----
// The board has no real power switch, so "off" is deep sleep with no minute
// timer: no drawing, no WiFi, nothing until a button is held for
// POWER_ON_HOLD_MS. The picture stays up because e-paper needs no power to
// hold it.
RTC_DATA_ATTR bool poweredOff = false;

void drawLoadingBar(int percent) {
  display.drawRoundRect(40, 174, 120, 12, 5, GxEPD_BLACK);
  int w = 114 * percent / 100;
  if (w >= 6) display.fillRoundRect(43, 177, w, 6, 3, GxEPD_BLACK);
}

void drawPowerScreen(bool awake) {
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.drawXBitmap(0, 0, awake ? shaon_face_awake : shaon_face_asleep,
                        SHAON_FACE_W, SHAON_FACE_H, GxEPD_BLACK);
    printBilingualCentered(awake ? "שלום" : "לילה טוב", awake ? "Hello" : "Good night",
                           100, languageEnglish ? 157 : 160, shaon_quote_30, u8g2_font_helvB14_tf);
    if (awake) drawLoadingBar(0);
    else printBilingualCentered("להדלקה: לחיצה ארוכה", "Hold any button to wake",
                                100, languageEnglish ? 183 : 185, shaon_quote_16, u8g2_font_6x12_tf);
  } while (display.nextPage());
}

// ---- Loading on power-on ----
// The fetches run in their own task so the bar can redraw (about half a
// second each time) without holding them up.
static volatile bool loadDone = false;
static volatile bool loadOk = false;

static void loadTask(void*) {
  if (wifiConnect(true)) {     // a button press gives up waiting for WiFi
    loadPercent = 25;
    if (syncClockFromNtp(10000) || clockIsSynced()) {
      loadPercent = 35;
      loadOk = fetchDayData();
    }
  }
  wifiOff();
  loadDone = true;
  vTaskDelete(NULL);
}

bool loadWithProgressBar() {
  loadPercent = 5;
  loadDone = loadOk = false;
  if (xTaskCreatePinnedToCore(loadTask, "load", 16384, NULL, 1, NULL, 1) != pdPASS) return false;
  int shown = 0;
  while (!loadDone || (loadOk && shown < 100)) {
    int pct = loadPercent;
    if (pct != shown) {
      shown = pct;
      display.setPartialWindow(32, 168, 136, 24);
      display.firstPage();
      do {
        display.fillScreen(GxEPD_WHITE);
        drawLoadingBar(shown);
      } while (display.nextPage());
    }
    delay(20);
  }
  return loadOk;
}

// Does not return.
void sleepPoweredOff() {
  // Going to sleep with a button down would wake us straight back up.
  uint32_t start = millis();
  uint64_t held;
  do {
    held = 0;
    for (int b = 0; b < 4; b++) {
      if (digitalRead(BTN_PINS[b]) == LOW) held |= 1ULL << BTN_PINS[b];
    }
    delay(10);
  } while (held && millis() - start < 30000);
  stuckButtonMask = held;
  Serial.flush();
  uint64_t wakeMask = BTN_PIN_MASK & ~stuckButtonMask;
  if (!wakeMask) wakeMask = BTN_PIN_MASK;   // never leave it with no way back on
  esp_sleep_enable_ext1_wakeup(wakeMask, ESP_EXT1_WAKEUP_ANY_LOW);
  esp_deep_sleep_start();
}

// Does nothing unless power-off was asked for; if it was, does not return.
void powerOffIfRequested() {
  if (!powerOffRequested) return;
  lastBattPct = readBatteryPct();
  time_t now; time(&now);
  wakeLogAppend(String(now) + "\tpowerOff\tbattPct=" + String(lastBattPct) + "\tbattMv=" + String(battPinMv));
  if (currentScreen == 6) currentScreen = 0;   // come back to the time, not to Settings
  settingsCursor = 0;
  poweredOff = true;
  drawPowerScreen(false);
  display.hibernate();
  sleepPoweredOff();
}

void setup(){
  esp_sleep_wakeup_cause_t wake = esp_sleep_get_wakeup_cause();
  bool freshBoot = (wake!=ESP_SLEEP_WAKEUP_TIMER && wake!=ESP_SLEEP_WAKEUP_EXT1);
  beginButtonCapture(wake == ESP_SLEEP_WAKEUP_EXT1 ? esp_sleep_get_ext1_wakeup_status() : 0, freshBoot);
  // Powered off: only a deliberate hold turns the watch back on.
  bool powerOn = false;
  if (freshBoot) poweredOff = false;
  if (poweredOff) {
    if (!buttonPending() || !pressWasHold(btnQueue[btnTail % BTN_QUEUE_SIZE], POWER_ON_HOLD_MS)) sleepPoweredOff();
    poweredOff = false;
    powerOn = true;
    discardButtonPresses();
  }

  Serial.begin(115200);
  if (freshBoot) delay(3000);   // lets a USB serial monitor attach

  // ---- Shiviti mode: skip timer wakes entirely ----
  // The pages are static and e-paper holds them without power, so there is
  // nothing to redraw. The clock does not update until the shiviti is dismissed.
  if (shivitiMode && wake == ESP_SLEEP_WAKEUP_TIMER && !buttonPending()) {
    goToSleepUntilNextMinute();
  }

  ensureLittleFsMounted();
  prefs.begin("shaon", false);

  SPI.begin(SPI_SCK,SPI_MISO,SPI_MOSI,DISPLAY_CS);
  display.init(115200, freshBoot);
  u8g2Fonts.begin(display);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setForegroundColor(GxEPD_BLACK);
  u8g2Fonts.setBackgroundColor(GxEPD_WHITE);

  // On a fresh boot, presses wait until settings are loaded and drawn.
  bool buttonWake = powerOn || (!freshBoot && handleButtonPresses());
  powerOffIfRequested();
  time_t lastSyncBefore = lastSyncEpoch;

  if (powerOn) {
    // The clock has drifted and the day may have changed: reload everything.
    drawPowerScreen(true);
    battEstimateEpoch = 0;   // don't charge the time spent off to the battery
    dataFetchRetryCount = 0;
    if (!loadWithProgressBar() && rolloverDue()) haveData = false;  // yesterday's; the retry takes over
    discardButtonPresses();
    fullRefreshRequested = true;
  }

  if (freshBoot) {
    zmanimMethodMGA = prefs.getBool("mga", false);
    tempFahrenheit = prefs.getBool("tempF", true);
    languageEnglish = prefs.getBool("lang", false);
    for (int i = 0; i < 6; i++) {
      char key[8]; snprintf(key, sizeof(key), "scr%d", i);
      screenEnabled[i] = prefs.getBool(key, true);
    }
    String savedSsid = prefs.getString("wifiSsid", wifiSsid);
    String savedPass = prefs.getString("wifiPass", wifiPassword);
    String savedZip  = prefs.getString("zipCode", zipCode);
    savedSsid.toCharArray(wifiSsid, sizeof(wifiSsid));
    savedPass.toCharArray(wifiPassword, sizeof(wifiPassword));
    savedZip.toCharArray(zipCode, sizeof(zipCode));
    if (prefs.isKey("partdump")) prefs.remove("partdump");  // old diagnostic leftover
    Serial.println("Fresh boot: NTP sync + initial data fetch");
    bool fetchOk = attemptInitialDataFetch();
    if (fetchOk) {
      dataFetchRetryCount = 0;
    } else {
      Serial.println("Fresh boot initial data fetch failed -- will retry on subsequent wakes with backoff");
      dataFetchRetryCount = 0;
    }
  }

  // ---- Retry after a failed fetch ----
  // Every wake for the first 5 tries, then every 5 minutes, then hourly after
  // about an hour, so being away from WiFi doesn't drain the battery. Skipped on
  // a button wake: the press gets its screen first, and the timer wake at the
  // next minute does the retry.
  if (!haveData && !freshBoot && !buttonWake) {
    const int FAST_RETRY_COUNT = 5;
    const int SLOW_RETRY_INTERVAL_WAKES = 5;
    const int IDLE_AFTER_COUNT = 65;            // ~1 hour at 1 wake/minute
    const int IDLE_RETRY_INTERVAL_WAKES = 60;   // then once per hour
    bool shouldRetryNow;
    const char* retryPhase;
    if (dataFetchRetryCount < FAST_RETRY_COUNT) {
      shouldRetryNow = true;
      retryPhase = "fast";
    } else if (dataFetchRetryCount < IDLE_AFTER_COUNT) {
      int wakesSinceFastPhase = dataFetchRetryCount - FAST_RETRY_COUNT;
      shouldRetryNow = (wakesSinceFastPhase % SLOW_RETRY_INTERVAL_WAKES) == 0;
      retryPhase = "slow";
    } else {
      int wakesSinceFastPhase = dataFetchRetryCount - FAST_RETRY_COUNT;
      shouldRetryNow = (wakesSinceFastPhase % IDLE_RETRY_INTERVAL_WAKES) == 0;
      retryPhase = "idle";
    }

    if (shouldRetryNow) {
      Serial.printf("Retrying initial data fetch (attempt count=%d, %s phase)\n",
        dataFetchRetryCount, retryPhase);
      bool retryOk = attemptInitialDataFetch();
      if (retryOk) {
        Serial.println("Retry succeeded -- data fetch recovered");
        dataFetchRetryCount = 0;
        logRetry = "attempted/succeeded";
      } else {
        Serial.println("Retry failed -- will try again per backoff schedule");
        logRetry = "attempted/failed";
      }
    } else {
      logRetry = String("skipped(") + retryPhase + ")";
    }
    dataFetchRetryCount++;
  }

  if (!buttonWake && rolloverDue()) runSunsetRollover(false);

  renderNow(freshBoot, buttonWake ? BUTTON_DRAW_GHOST_WEIGHT : 1);

  if (buttonWake) {
    // Normally the minute timer has already handled this. The exception is
    // coming back from shiviti mode, which can span a sunset or several.
    if (!shivitiMode && rolloverDue()) {
      runSunsetRollover(true);
      renderNow(false, 1);
    }
  } else if (!freshBoot) {
    runWeatherUpdate();
  }

  // Answer anything pressed while we were busy, and don't sleep until every
  // button is up (see waitForButtonsUp()).
  while (true) {
    bool handled = handleButtonPresses();
    powerOffIfRequested();
    if (handled) renderNow(false, BUTTON_DRAW_GHOST_WEIGHT);
    else if (waitForButtonsUp()) break;
  }

  // Log every wake where something happened, and otherwise one in fifteen: a
  // line for every minute would fill the log in well under a day.
  static RTC_DATA_ATTR int quietWakes = 0;
  static RTC_DATA_ATTR bool lastLoggedUsb = false;
  bool eventful = wake != ESP_SLEEP_WAKEUP_TIMER || btnHead > 0 || battUsb != lastLoggedUsb ||
                  logRollover != "n/a" || logWeather != "n/a" || logClockFix != "n/a" ||
                  logRetry.startsWith("attempted") || !clockIsSynced();
  if (eventful || ++quietWakes >= 15) {
    quietWakes = 0;
    lastLoggedUsb = battUsb;
    time_t nowUTC; time(&nowUTC);
    const char* wakeReason = powerOn ? "powerOn" : freshBoot ? "freshBoot" : (wake == ESP_SLEEP_WAKEUP_EXT1 ? "button" : "timer");
    String line = String(nowUTC) + "\t" + wakeReason +
      "\trollover=" + logRollover +
      "\tweather=" + logWeather +
      "\tretry=" + logRetry +
      "\tsyncBefore=" + String((long)lastSyncBefore) +
      "\tsyncAfter=" + String((long)lastSyncEpoch) +
      "\tsyncFresh=" + (lastSyncFresh ? "yes" : "no") +
      // Whether the clock is real; a sync recorded against an unset clock is a bug.
      "\tclockOk=" + (clockIsSynced() ? "yes" : "no") +
      "\tutcOffset=" + String(localUtcOffsetSec) +
      "\tclockFix=" + logClockFix +
      "\tpresses=" + String((unsigned)btnHead) +
      "\tawakeMs=" + String(millis()) +
      "\tbattPct=" + String(lastBattPct) +
      "\tbattMv=" + String(battPinMv) +
      "\tusb=" + String((int)battUsb) +
      "\tchrg=" + String(battChrgRaw) +
      "\tmoonFrac=" + String(moonFrac, 3);
    wakeLogAppend(line);
  }

  // A partial refresh leaves the panel's voltage booster running; this turns it
  // off. The image and the controller's copy of it both survive.
  display.hibernate();
  goToSleepUntilNextMinute();
}

void loop(){}