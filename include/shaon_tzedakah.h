// ============================================================
// Tzedakah — the page, its setup form, and giving through Daffy
//
// Included once, by main.cpp, after the helpers it uses.
//
// Daffy (daffy.org) is a donor-advised fund: money goes into the fund on their
// site, and an API key can then recommend gifts from it to a US charity. As
// documented, a key cannot move money from a bank or card into the fund, so the
// most a stolen key can give away is what the fund already holds.
//
// The API has no sandbox and no protection against sending the same gift twice,
// so this file has to be careful instead:
//   - The gift is written to flash BEFORE it is sent. If the answer never
//     arrives, giving stays blocked until the wearer has checked with Daffy.
//   - Nothing is ever re-sent automatically.
//   - Daffy's certificate is verified. Never use setInsecure() in here: the key
//     goes out with every request.
//   - A PIN, a two-second hold, a daily limit and a fixed list of charities
//     stand between a stray button press and a gift.
//
// The key and PIN are stored in plain NVS. The PIN stops a passer-by, not
// someone who takes the watch apart.
// ============================================================

#define TZ_MAX_CHARITIES 7             // as many as fit on the screen
#define TZ_STEP 10                    // dollars; also the smallest gift Daffy accepts
#define TZ_DEFAULT_LIMIT 20           // dollars per day, all charities together
#define TZ_MAX_LIMIT 300
#define TZ_PIN_LENGTH 6
#define TZ_MAX_WRONG_PINS 5
#define TZ_LOCK_SECONDS 3600
#define TZ_START_HOLD_MS 1000         // top-right, on the page itself
#define TZ_CONFIRM_HOLD_MS 2000
#define TZ_IDLE_MS 60000              // no press for this long cancels
#define TZ_HOST "https://public.daffy.org"

// Mozilla's root certificates, built into the ESP32 SDK.
extern const uint8_t tzRootCerts[] asm("_binary_x509_crt_bundle_start");

// ---- Stored settings ----
String tzKey(const char* base, int i) { return String(base) + String(i); }
int  tzLimit()    { return prefs.getInt("tzLimit", TZ_DEFAULT_LIMIT); }
bool tzHasLogin() { return prefs.getString("tzApi", "").length() > 0 && prefs.getString("tzPin", "").length() == TZ_PIN_LENGTH; }

struct TzCharity { String ein, name; };

// Only charities whose number Daffy has recognised; the rest have no name.
std::vector<TzCharity> tzCharities() {
  std::vector<TzCharity> list;
  for (int i = 0; i < TZ_MAX_CHARITIES; i++) {
    TzCharity c = { prefs.getString(tzKey("tzEin", i).c_str(), ""), prefs.getString(tzKey("tzName", i).c_str(), "") };
    if (c.ein.length() == 9 && c.name.length()) list.push_back(c);
  }
  return list;
}

// ---- Daily total ----
int tzToday(time_t now) { return (int)((now + localUtcOffsetSec) / 86400L); }
int tzGivenToday(time_t now) { return prefs.getInt("tzDay", 0) == tzToday(now) ? prefs.getInt("tzSum", 0) : 0; }
void tzAddToday(time_t now, int dollars) {
  int sum = tzGivenToday(now) + dollars;
  prefs.putInt("tzSum", sum < 0 ? 0 : sum);
  prefs.putInt("tzDay", tzToday(now));
}

// ---- PIN ----
// Digits are button positions: 1 top-left, 2 top-right, 3 bottom-left,
// 4 bottom-right.
long tzLockSecondsLeft(time_t now) {
  long left = (long)(prefs.getLong64("tzLock", 0) - (int64_t)now);
  return left > 0 && left <= TZ_LOCK_SECONDS ? left : 0;
}

bool tzCheckPin(const String& pin, time_t now) {
  if (tzLockSecondsLeft(now)) return false;
  if (pin.length() == TZ_PIN_LENGTH && pin == prefs.getString("tzPin", "")) {
    prefs.putInt("tzFails", 0);
    return true;
  }
  int fails = prefs.getInt("tzFails", 0) + 1;
  if (fails >= TZ_MAX_WRONG_PINS) {
    prefs.putLong64("tzLock", (int64_t)now + TZ_LOCK_SECONDS);
    fails = 0;
  }
  prefs.putInt("tzFails", fails);
  return false;
}

// ---- Shabbat and Yom Tov ----
enum TzDayState { TZ_OPEN, TZ_REST, TZ_UNKNOWN };
TzDayState tzDayState(time_t now) {
  if (!haveData || !clockIsSynced() || restEndEpoch == 0) return TZ_UNKNOWN;
  return now >= restStartEpoch && now < restEndEpoch ? TZ_REST : TZ_OPEN;
}

// ---- Daffy ----
// Returns the HTTP status, or a negative HTTPClient error.
int daffyCall(const char* method, const String& path, const String& body, String& reply) {
  WiFiClientSecure client;
  client.setCACertBundle(tzRootCerts);
  HTTPClient http;
  http.setTimeout(20000);
  if (!http.begin(client, String(TZ_HOST) + path)) return HTTPC_ERROR_CONNECTION_REFUSED;
  http.addHeader("X-Api-Key", prefs.getString("tzApi", ""));
  if (body.length()) http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, body);
  reply = code > 0 ? http.getString() : String();
  http.end();
  Serial.printf("Daffy: %s -> %d\n", method, code);   // never log the key or body
  return code;
}

// The newest gift on the first page of the list, or -1 if it can't be read. If
// ein is given, only a gift to that charity newer than afterId counts.
long daffyNewestGift(long afterId = 0, const char* ein = nullptr, int dollars = 0) {
  String reply;
  if (daffyCall("GET", "/v1/donations", "", reply) != 200) return -1;
  JsonDocument filter;
  filter["items"][0]["id"] = true;
  filter["items"][0]["amount"] = true;
  filter["items"][0]["non_profit"]["ein"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, reply, DeserializationOption::Filter(filter)) || !doc["items"].is<JsonArray>()) return -1;
  long newest = 0;
  for (JsonObject gift : doc["items"].as<JsonArray>()) {
    long id = gift["id"] | 0L;
    if (ein && (id <= afterId || gift["non_profit"]["ein"].as<String>() != ein ||
                (int)lround(gift["amount"].as<double>()) != dollars)) continue;
    if (id > newest) newest = id;
  }
  return newest;
}

enum TzResult { TZ_SENT, TZ_REFUSED, TZ_UNSURE };

// Sends one gift. Only TZ_REFUSED means it certainly did not happen.
TzResult daffyGive(const TzCharity& to, int dollars, time_t now, long newestBefore, long& giftId, int& code) {
  prefs.putString("tzPending", String("$") + dollars + " to " + to.name);
  tzAddToday(now, dollars);
  giftId = 0;

  // Without that record the double-gift protection is gone, so don't send.
  if (prefs.getString("tzPending", "").length() == 0) { code = 0; tzAddToday(now, -dollars); return TZ_REFUSED; }

  JsonDocument body;
  body["amount"] = dollars;
  body["ein"] = to.ein;
  body["private_memo"] = "Given from Shaon";
  String json, reply;
  serializeJson(body, json);
  code = daffyCall("POST", "/v1/donations", json, reply);

  if (code >= 200 && code < 300) {
    JsonDocument doc;
    deserializeJson(doc, reply);
    giftId = doc["id"] | 0L;
    prefs.remove("tzPending");
    return TZ_SENT;
  }
  // Never connected, or Daffy read the request and said no.
  bool saidNo = code >= 400 && code < 500 && code != 408 && code != 409;
  if (code == HTTPC_ERROR_CONNECTION_REFUSED || saidNo) {
    prefs.remove("tzPending");
    tzAddToday(now, -dollars);
    return TZ_REFUSED;
  }
  // The answer got lost. Look for the gift; finding nothing proves nothing.
  if (newestBefore >= 0) {
    long found = daffyNewestGift(newestBefore, to.ein.c_str(), dollars);
    if (found > 0) {
      giftId = found;
      prefs.remove("tzPending");
      return TZ_SENT;
    }
  }
  return TZ_UNSURE;
}

bool daffyCancel(long giftId) {
  String reply;
  int code = daffyCall("DELETE", String("/v1/donations/") + giftId, "", reply);
  return code >= 200 && code < 300;
}

// ---- Drawing ----
void tzShow(std::function<void()> draw, bool full = false) {
  if (full) display.setFullWindow();
  else      display.setPartialWindow(0, 0, display.width(), display.height());
  display.firstPage();
  do { display.fillScreen(GxEPD_WHITE); draw(); } while (display.nextPage());
}

void tzTitle(const char* he, const char* en) {
  printBilingualCentered(he, en, 100, 24, frankruhl_hebrew_18, u8g2_font_helvB12_tf);
  display.drawLine(8, 36, 192, 36, GxEPD_BLACK);
}

// Small print along the bottom: what the buttons do.
void tzFooter(const char* line1, const char* line2 = "") {
  display.drawLine(8, 166, 192, 166, GxEPD_BLACK);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  printPlainCentered(line1, 100, 178);
  printPlainCentered(line2, 100, 190);
}

// The same strip when all four buttons do something: each label sits in the
// corner nearest its button.
void tzButtons(const char* topLeft, const char* topRight, const char* bottomLeft, const char* bottomRight) {
  display.drawLine(8, 166, 192, 166, GxEPD_BLACK);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  auto label = [](const char* where, const char* what, bool right, int y) {
    String s = String(where) + what;
    u8g2Fonts.setCursor(right ? 197 - u8g2Fonts.getUTF8Width(s.c_str()) : 3, y);
    u8g2Fonts.print(s);
  };
  label("Top-left: ", topLeft, false, 178);
  label("Top-right: ", topRight, true, 178);
  label("Bottom-left: ", bottomLeft, false, 191);
  label("Bottom-right: ", bottomRight, true, 191);
}

// Centred, wrapped on spaces, ending in "..." if it needs more than maxLines.
// Returns the baseline after the last line.
int tzWrapped(const String& text, int y, int lineHeight, int maxLines) {
  String rest = text;
  for (int line = 0; line < maxLines && rest.length(); line++) {
    int take = rest.length();
    while (take > 0 && u8g2Fonts.getUTF8Width(rest.substring(0, take).c_str()) > 180) {
      int space = rest.lastIndexOf(' ', take - 1);
      take = space > 0 ? space : take - 1;
    }
    String part = rest.substring(0, take);
    rest = rest.substring(take);
    rest.trim();
    if (line == maxLines - 1 && rest.length()) {
      while (part.length() && u8g2Fonts.getUTF8Width((part + "...").c_str()) > 180) part.remove(part.length() - 1);
      part += "...";
    }
    printPlainCentered(part.c_str(), 100, y);
    y += lineHeight;
  }
  return y;
}

void tzMessage(const char* he, const char* en, const String& text, const char* footer, bool full = false) {
  tzShow([&]() {
    tzTitle(he, en);
    u8g2Fonts.setFont(u8g2_font_helvR10_tf);
    tzWrapped(text, 64, 17, 6);
    tzFooter(footer);
  }, full);
}

// The page itself, in the normal screen rotation.
void drawTzedakah(time_t now) {
  display.fillScreen(GxEPD_WHITE);
  tzTitle("צדקה", "TZEDAKAH");

  if (languageEnglish) {
    u8g2Fonts.setFont(u8g2_font_helvB12_tf);
    printPlainCentered("Justice, justice", 100, 60);
    printPlainCentered("you shall pursue", 100, 77);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    printPlainCentered("Deuteronomy 16:20", 100, 91);
    u8g2Fonts.setFont(u8g2_font_helvB12_tf);
    printPlainCentered("Tzedakah saves", 100, 114);
    printPlainCentered("from death", 100, 131);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    printPlainCentered("Proverbs 10:2", 100, 145);
  } else {
    u8g2Fonts.setFont(frankruhl_hebrew_18);
    printHebrewCentered("צדק צדק תרדף", 100, 64);
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    printHebrewCentered("דברים טז כ", 100, 84);
    u8g2Fonts.setFont(frankruhl_hebrew_18);
    printHebrewCentered("וצדקה תציל ממות", 100, 118);
    u8g2Fonts.setFont(frankruhl_hebrew_12);
    printHebrewCentered("משלי י ב", 100, 138);
  }

  display.drawLine(8, 154, 192, 154, GxEPD_BLACK);
  TzDayState day = tzDayState(now);
  const uint8_t* en = u8g2_font_6x12_tf;
  if (day == TZ_REST) {
    printBilingualCentered("נח בשבת ובמועד", "Resting: Shabbat / Yom Tov", 100, 180, frankruhl_hebrew_12, en);
    return;
  }
  long toCandles = (long)(nextCandleEpoch - now);
  int y = 180;
  if (day == TZ_OPEN && haveNextCandle && toCandles > 0 && toCandles < 6 * 3600L) {
    printBilingualCentered("לפני הדלקת נרות", "Before candle lighting", 100, 169, frankruhl_hebrew_12, en);
    y = 188;
  }
  if (!tzHasLogin()) {
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    printPlainCentered("Set up in Settings > Tzedakah", 100, y);
  } else {
    printBilingualCentered("לתת", "Hold top-right to give", languageEnglish ? 100 : 60, y, frankruhl_hebrew_12, en);
    if (!languageEnglish) {
      u8g2Fonts.setFont(u8g2_font_5x7_tf);
      u8g2Fonts.setCursor(84, y - 1);
      u8g2Fonts.print("HOLD TOP-RIGHT");
    }
  }
}

// ---- Input ----
// Waits for the next press. Returns its pin, or -1 if nobody presses anything.
int tzWaitPress(bool* held = nullptr, uint32_t holdMs = 0, uint32_t timeoutMs = TZ_IDLE_MS) {
  uint32_t start = millis();
  while (!buttonPending()) {
    if (millis() - start >= timeoutMs) return -1;
    delay(BTN_SAMPLE_MS);
  }
  const ButtonPress& p = btnQueue[btnTail % BTN_QUEUE_SIZE];
  int pin = p.pin;
  if (held) *held = pressWasHold(p, holdMs);
  btnTail = btnTail + 1;
  return pin;
}

// Leaves a message up until a button is pressed.
void tzNotice(const char* he, const char* en, const String& text) {
  wifiOff();
  tzMessage(he, en, text, "Any button: close");
  discardButtonPresses();
  tzWaitPress();
}

// For the list only: without this, every "American Friends of ..." is cut off
// before the part that tells them apart. The full name shows at every later step.
String tzListName(const String& name) {
  const char* prefix = "American Friends of ";
  bool friends = strncasecmp(name.c_str(), prefix, strlen(prefix)) == 0;
  return friends && name.length() > strlen(prefix) ? name.substring(strlen(prefix)) : name;
}

// Shared by the charity and amount steps. Returns false on back or timeout.
bool tzChoose(int count, int& index, std::function<void()> draw) {
  while (true) {
    tzShow(draw);
    int pin = tzWaitPress();
    if (pin == BACK_BTN_PIN)      index = (index + count - 1) % count;
    else if (pin == UP_BTN_PIN)   index = (index + 1) % count;
    else                          return pin == DOWN_BTN_PIN;
  }
}

bool tzAskPin(String& pin) {
  pin = "";
  discardButtonPresses();
  while ((int)pin.length() < TZ_PIN_LENGTH) {
    tzShow([&]() {
      tzTitle("קוד", "PIN");
      for (int i = 0; i < TZ_PIN_LENGTH; i++) {
        if (i < (int)pin.length()) display.fillCircle(50 + i * 20, 100, 6, GxEPD_BLACK);
        else                       display.drawCircle(50 + i * 20, 100, 6, GxEPD_BLACK);
      }
      u8g2Fonts.setFont(u8g2_font_helvB12_tf);
      u8g2Fonts.setCursor(12, 60);   u8g2Fonts.print("1");
      u8g2Fonts.setCursor(180, 60);  u8g2Fonts.print("2");
      u8g2Fonts.setCursor(12, 156);  u8g2Fonts.print("3");
      u8g2Fonts.setCursor(180, 156); u8g2Fonts.print("4");
      tzFooter("Press the corner buttons for 1-4", "To cancel, wait one minute");
    });
    // Take everything pressed during the redraw before drawing again.
    do {
      switch (tzWaitPress()) {
        case BACK_BTN_PIN: pin += '1'; break;
        case UP_BTN_PIN:   pin += '2'; break;
        case MENU_BTN_PIN: pin += '3'; break;
        case DOWN_BTN_PIN: pin += '4'; break;
        default: return false;
      }
    } while (buttonPending() && (int)pin.length() < TZ_PIN_LENGTH);
  }
  return true;
}

// ---- Giving ----
// Runs start to finish while awake: charity, amount, PIN, checks, hold to
// confirm. Stopping or waiting at any step before the hold gives nothing.
void runTzedakah() {
  time_t now; time(&now);
  if (!tzHasLogin()) return;
  if (tzDayState(now) == TZ_REST) return;
  if (tzDayState(now) == TZ_UNKNOWN) { tzNotice("צדקה", "TZEDAKAH", "The calendar hasn't loaded yet, so Shabbat can't be checked. Try again soon."); return; }

  String pending = prefs.getString("tzPending", "");
  if (pending.length()) {
    tzMessage("לבדוק", "PLEASE CHECK", "Not sure this went through: " + pending + ". Look at daffy.org before giving again.",
              "Top-right: HOLD once you've checked");
    discardButtonPresses();
    bool held = false;
    if (tzWaitPress(&held, TZ_CONFIRM_HOLD_MS) != UP_BTN_PIN || !held) return;
    prefs.remove("tzPending");
  }

  std::vector<TzCharity> list = tzCharities();
  if (list.empty()) { tzNotice("צדקה", "TZEDAKAH", "No charities yet. Add them in Settings > Tzedakah."); return; }
  if (tzLockSecondsLeft(now)) { tzNotice("צדקה", "TZEDAKAH", "Too many wrong PINs. Try again in an hour."); return; }
  int choices = (tzLimit() - tzGivenToday(now)) / TZ_STEP;
  if (choices < 1) { tzNotice("תודה", "THANK YOU", "Today's giving is complete. The daily limit is $" + String(tzLimit()) + "."); return; }

  int which = 0, step = 0;
  while (true) {
    if (!tzChoose(list.size(), which, [&]() {
      tzTitle("למי", "GIVE TO");
      for (int i = 0; i < (int)list.size(); i++) {
        int y = 53 + i * 17;
        u8g2Fonts.setFont(i == which ? u8g2_font_helvB10_tf : u8g2_font_helvR10_tf);
        if (i == which) display.drawRect(8, y - 13, 184, 17, GxEPD_BLACK);
        String name = tzListName(list[i].name);
        bool cut = false;
        while (name.length() && u8g2Fonts.getUTF8Width((name + (cut ? "..." : "")).c_str()) > 174) { name.remove(name.length() - 1); cut = true; }
        u8g2Fonts.setCursor(13, y);
        u8g2Fonts.print(cut ? name + "..." : name);
      }
      tzButtons("up", "down", "cancel", "next");
    })) return;

    if (tzChoose(choices, step, [&]() {
      tzTitle("כמה", "HOW MUCH");
      u8g2Fonts.setFont(u8g2_font_helvB24_tf);
      printPlainCentered((String("$") + (step + 1) * TZ_STEP).c_str(), 100, 88);
      u8g2Fonts.setFont(u8g2_font_helvR10_tf);
      tzWrapped(list[which].name, 116, 16, 2);
      tzButtons("less", "more", "back", "next");
    })) break;
  }
  const TzCharity to = list[which];
  const int dollars = (step + 1) * TZ_STEP;

  String pin;
  if (!tzAskPin(pin)) return;
  time(&now);
  if (!tzCheckPin(pin, now)) {
    tzNotice("קוד", "PIN", tzLockSecondsLeft(now) ? "Too many wrong PINs. Giving is locked for an hour." : "That PIN isn't right. Nothing was given.");
    return;
  }

  // Everything that can fail without moving money goes before the confirmation.
  tzMessage("רגע", "ONE MOMENT", "Checking with Daffy...", "nothing has been sent");
  if (!wifiConnect()) { tzNotice("צדקה", "TZEDAKAH", "No WiFi. Nothing was given."); return; }
  syncClockFromNtp(8000);
  time(&now);
  if (tzDayState(now) != TZ_OPEN || tzGivenToday(now) + dollars > tzLimit()) {
    tzNotice("צדקה", "TZEDAKAH", "Not available now. Nothing was given.");
    return;
  }
  String reply;
  int code = daffyCall("GET", "/v1/users/me/balance", "", reply);
  JsonDocument bal;
  if (code != 200 || deserializeJson(bal, reply) || !bal["available_balance"].is<double>()) {
    tzNotice("צדקה", "TZEDAKAH", code == 401 || code == 403 ? "Daffy didn't accept the key. Nothing was given."
                                                            : "Couldn't reach Daffy (" + String(code) + "). Nothing was given.");
    return;
  }
  double balance = bal["available_balance"].as<double>();
  if (balance < dollars) {
    double coming = bal["pending_deposit_balance"] | 0.0;
    tzNotice("צדקה", "TZEDAKAH", "Your Daffy fund has $" + String(balance, 2) + " ready to give. " +
             (coming > 0 ? "$" + String(coming, 2) + " more is on its way." : String("New deposits can take several days to arrive.")) +
             " Nothing was given.");
    return;
  }
  long newestBefore = daffyNewestGift();

  tzShow([&]() {
    tzTitle("לאשר", "CONFIRM");
    u8g2Fonts.setFont(u8g2_font_helvB24_tf);
    printPlainCentered((String("$") + dollars).c_str(), 100, 76);
    u8g2Fonts.setFont(u8g2_font_helvB10_tf);
    int y = tzWrapped(to.name, 98, 15, 3);
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    printPlainCentered((String("Tax ID ") + to.ein).c_str(), 100, y + 1);
    printPlainCentered((String("Fund balance $") + String(balance, 2)).c_str(), 100, y + 13);
    tzFooter("Top-right: HOLD 2 seconds to give", "Any other button: cancel");
  }, true);
  discardButtonPresses();   // only a press made after seeing this counts
  bool held = false;
  time(&now);
  if (tzWaitPress(&held, TZ_CONFIRM_HOLD_MS) != UP_BTN_PIN || !held) {
    tzNotice("צדקה", "TZEDAKAH", "Cancelled. Nothing was given.");
    return;
  }
  time(&now);
  if (tzDayState(now) != TZ_OPEN) { tzNotice("צדקה", "TZEDAKAH", "Not available now. Nothing was given."); return; }

  tzMessage("שולח", "SENDING", String("$") + dollars + " to " + to.name, "please wait");
  long giftId;
  TzResult result = daffyGive(to, dollars, now, newestBefore, giftId, code);

  if (result == TZ_REFUSED) {
    tzNotice("צדקה", "TZEDAKAH", "Daffy didn't take the gift (" + String(code) + "). Nothing was given.");
  } else if (result == TZ_UNSURE) {
    tzNotice("לבדוק", "PLEASE CHECK", "No answer from Daffy, so the gift may or may not have gone through. Check daffy.org before giving again.");
  } else {
    tzShow([&]() {
      tzTitle("תודה", "THANK YOU");
      u8g2Fonts.setFont(u8g2_font_helvB24_tf);
      printPlainCentered((String("$") + dollars).c_str(), 100, 80);
      u8g2Fonts.setFont(u8g2_font_helvR10_tf);
      tzWrapped(to.name, 104, 16, 3);
      tzFooter(giftId ? "Bottom-left: HOLD 2 seconds to undo" : "Undo at daffy.org", "Any other button: close");
    }, true);
    discardButtonPresses();
    held = false;
    if (tzWaitPress(&held, TZ_CONFIRM_HOLD_MS) == MENU_BTN_PIN && held && giftId) {
      tzMessage("רגע", "ONE MOMENT", "Cancelling the gift...", "please wait");
      if (daffyCancel(giftId)) {
        tzAddToday(now, -dollars);
        tzNotice("צדקה", "TZEDAKAH", "The gift was cancelled.");
      } else {
        tzNotice("לבדוק", "PLEASE CHECK", "Couldn't confirm the cancellation. Check daffy.org.");
      }
    }
  }
  wifiOff();
}

// ---- Setup form ----
// Served on its own WiFi network, which has a new random password every time:
// the form carries the API key, so it must not travel over an open network.
String tzHtml(const String& s) {
  String out;
  for (unsigned i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '<') out += "&lt;"; else if (c == '>') out += "&gt;"; else if (c == '&') out += "&amp;";
    else if (c == '\'') out += "&#39;"; else if (c == '"') out += "&quot;"; else out += c;
  }
  return out;
}

String tzOnlyDigits(const String& s) {
  String out;
  for (unsigned i = 0; i < s.length(); i++) if (isdigit((unsigned char)s[i])) out += s[i];
  return out;
}

// The key and PINs are visible while typing, so they can be checked. Saved ones
// are never sent back to the form.
void handleTzedakahRoot() {
  bool again = tzHasLogin();
  String page =
    "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Tzedakah Setup</title>"
    "<style>body{font-family:sans-serif;max-width:400px;margin:24px auto;padding:0 16px;}"
    "label{display:block;margin-top:16px;font-weight:bold;}small{color:#555;}"
    "input{width:100%;padding:8px;font-size:16px;box-sizing:border-box;margin-top:4px;}"
    "button{margin-top:24px;width:100%;padding:12px;font-size:16px;background:#222;color:#fff;border:none;border-radius:4px;}"
    "</style></head><body><h2>&#1510;&#1491;&#1511;&#1492; Tzedakah</h2>"
    "<form action='/save' method='POST' autocomplete='off'>";
  if (again) page += "<label>Current PIN</label><small>Needed for any change, unless you enter a new key.</small>"
                     "<input name='old' type='text' autocomplete='off' inputmode='numeric' maxlength='6'>";
  page += String("<label>Daffy API key</label><input name='key' type='text' autocomplete='off' autocapitalize='none' autocorrect='off' spellcheck='false' maxlength='200'") +
          (again ? " placeholder='Leave blank to keep the saved one'>" : " required>");
  page += String("<label>") + (again ? "New PIN" : "Choose a PIN") + "</label><small>6 digits, only 1-4. Each is a corner button: "
          "1 top-left, 2 top-right, 3 bottom-left, 4 bottom-right.</small>"
          "<input name='pin' type='text' autocomplete='off' inputmode='numeric' maxlength='6' pattern='[1-4]{6}'" +
          (again ? " placeholder='Leave blank to keep the saved one'>" : " required>");
  page += String("<label>Daily limit ($)</label><input name='limit' type='number' step='10' min='") + TZ_STEP + "' max='" + TZ_MAX_LIMIT +
          "' value='" + tzLimit() + "'>";
  page += "<label>Charities</label><small>The 9-digit tax ID (EIN) of each. The watch shows you the name it belongs to.</small>";
  for (int i = 0; i < TZ_MAX_CHARITIES; i++) {
    String name = prefs.getString(tzKey("tzName", i).c_str(), "");
    page += String("<input name='e") + i + "' inputmode='numeric' maxlength='11' placeholder='12-3456789' value='" +
            tzHtml(prefs.getString(tzKey("tzEin", i).c_str(), "")) + "'>";
    if (name.length()) page += "<small>" + tzHtml(name) + "</small>";
  }
  page += "<button type='submit'>Save</button></form></body></html>";
  provisionServer.send(200, "text/html", page);
}

void handleTzedakahSave() {
  auto refuse = [](const char* why) {
    provisionServer.send(400, "text/html", String("<html><body><h3>Not saved</h3><p>") + why + "</p><a href='javascript:history.back()'>Go back and fix it</a></body></html>");
  };
  String key = provisionServer.arg("key"), pin = provisionServer.arg("pin");
  key.trim();
  bool again = tzHasLogin();
  time_t now; time(&now);

  for (unsigned i = 0; i < key.length(); i++) {
    if (key[i] <= ' ' || key[i] > '~') { refuse("The key has a space or an unusual character in it."); return; }
  }
  if (!again && (!key.length() || !pin.length())) { refuse("A key and a PIN are both needed."); return; }
  if (pin.length()) {
    bool ok = pin.length() == TZ_PIN_LENGTH;
    for (unsigned i = 0; i < pin.length(); i++) ok = ok && pin[i] >= '1' && pin[i] <= '4';
    if (!ok) { refuse("The PIN must be 6 digits, using only 1, 2, 3 and 4."); return; }
  }
  int limit = provisionServer.arg("limit").toInt();
  if (limit < TZ_STEP || limit > TZ_MAX_LIMIT) { refuse("The daily limit must be between $10 and $300."); return; }
  String eins[TZ_MAX_CHARITIES];
  for (int i = 0; i < TZ_MAX_CHARITIES; i++) {
    eins[i] = tzOnlyDigits(provisionServer.arg(String("e") + i));
    if (eins[i].length() && eins[i].length() != 9) { refuse("Each tax ID must have 9 digits."); return; }
  }
  // Last, so a typing mistake elsewhere doesn't use up an attempt. A new key
  // needs no PIN: it replaces the old one, so the old fund is out of reach.
  if (again && !key.length() && !tzCheckPin(provisionServer.arg("old"), now)) {
    refuse(tzLockSecondsLeft(now) ? "Too many wrong PINs. Try again in an hour." : "The current PIN isn't right.");
    return;
  }

  if (key.length()) {
    prefs.putString("tzApi", key);
    prefs.putInt("tzFails", 0);
    prefs.remove("tzLock");
  }
  if (pin.length()) prefs.putString("tzPin", pin);
  prefs.putInt("tzLimit", limit);
  for (int i = 0; i < TZ_MAX_CHARITIES; i++) {
    if (eins[i] != prefs.getString(tzKey("tzEin", i).c_str(), "")) prefs.remove(tzKey("tzName", i).c_str());
    prefs.putString(tzKey("tzEin", i).c_str(), eins[i]);
  }
  provisionServer.send(200, "text/html",
    "<html><body><h3>Saved.</h3><p>Now look at the watch: it is checking each charity's name.</p></body></html>");
  provisionSubmitted = true;
}

void drawTzedakahSetup(const char* network, const char* password) {
  tzTitle("צדקה", "TZEDAKAH SETUP");
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  u8g2Fonts.setCursor(12, 52); u8g2Fonts.print("1. On your phone, join this WiFi:");
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered(network, 100, 70);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  printPlainCentered("password", 100, 84);
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered(password, 100, 102);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  u8g2Fonts.setCursor(12, 122); u8g2Fonts.print("2. If no page opens, go to:");
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered("192.168.4.1", 100, 140);
  tzFooter("3. Fill in the form, then tap Save", "times out in 15 minutes");
}

// After the form: ask Daffy who each tax ID belongs to, and show the answers. A
// mistyped number would otherwise send money to a stranger.
void verifyTzedakah() {
  tzMessage("רגע", "ONE MOMENT", "Looking up the charities...", "no money is involved");
  if (!wifiConnect()) { tzNotice("צדקה", "TZEDAKAH", "No WiFi, so the charities aren't checked. Run this setup again."); return; }
  if (!clockIsSynced()) syncClockFromNtp(20000);   // certificates have dates
  String lines[TZ_MAX_CHARITIES];
  int n = 0;
  for (int i = 0; i < TZ_MAX_CHARITIES; i++) {
    String ein = prefs.getString(tzKey("tzEin", i).c_str(), "");
    if (!ein.length()) continue;
    String reply;
    int code = daffyCall("GET", "/v1/non_profits/" + ein, "", reply);
    if (code == 401 || code == 403) { tzNotice("צדקה", "TZEDAKAH", "Daffy didn't accept the key. Run this setup again."); return; }
    JsonDocument doc;
    String name;
    if (code == 200 && !deserializeJson(doc, reply) && doc["ein"].as<String>() == ein) name = doc["name"] | "";
    if (name.length() > 60) name = name.substring(0, 60);
    if (name.length()) prefs.putString(tzKey("tzName", i).c_str(), name);
    else if (code > 0 && code < 500) prefs.remove(tzKey("tzName", i).c_str());
    lines[n++] = name.length() ? name : ein + (code == 200 || code == 404 ? ": not found" : ": error " + String(code));
  }
  wifiOff();
  tzShow([&]() {
    tzTitle("לבדוק", "ARE THESE RIGHT?");
    u8g2Fonts.setFont(u8g2_font_helvR08_tf);
    if (!n) printPlainCentered("No charities entered", 100, 90);
    for (int i = 0; i < n; i++) {
      String s = lines[i];
      bool cut = false;
      while (s.length() && u8g2Fonts.getUTF8Width((s + (cut ? "..." : "")).c_str()) > 180) { s.remove(s.length() - 1); cut = true; }
      u8g2Fonts.setCursor(12, 53 + i * 17);
      u8g2Fonts.print(cut ? s + "..." : s);
    }
    tzFooter("wrong name? run the setup again", "any button: close");
  }, true);
  discardButtonPresses();
  tzWaitPress(nullptr, 0, 3 * TZ_IDLE_MS);
}
