// ============================================================
// Games — Aleph-Bet 2048, and the Hanukkah dreidel
//
// Included once, by main.cpp, after shaon_pages.h. Both keep the watch awake
// while they are open, and close themselves when left alone.
// ============================================================

// ---- Aleph-Bet 2048 ----
// 2048 with letters: two alef make a bet, two bet a gimel, and so on. Each step
// doubles, starting from 2, so the 2048 tile is the eleventh letter, kaf.
#define G48_WIN 11
#define G48_IDLE_MS 120000
#define G48_HOLD_MS 800
#define G48_FULL_REFRESH_EVERY 40     // moves between clean redraws

struct Game2048 {
  uint8_t  cell[16];   // 0 = empty, 1 = alef, 2 = bet ...
  uint32_t score, best;
  bool     won;        // kaf already celebrated in this game
};
RTC_DATA_ATTR Game2048 g48 = {};
RTC_DATA_ATTR bool g48Loaded = false;
static int g48Newest = -1;   // the tile that just appeared

enum { G48_LEFT, G48_RIGHT, G48_UP, G48_DOWN };

bool g48Started() {
  for (uint8_t c : g48.cell) if (c) return true;
  return false;
}

void g48AddTile() {
  int empty[16], n = 0;
  for (int i = 0; i < 16; i++) if (!g48.cell[i]) empty[n++] = i;
  if (!n) return;
  g48Newest = empty[esp_random() % n];
  g48.cell[g48Newest] = esp_random() % 10 == 0 ? 2 : 1;
}

void g48NewGame() {
  memset(g48.cell, 0, sizeof(g48.cell));
  g48.score = 0;
  g48.won = false;
  g48AddTile();
  g48AddTile();
}

// Slides everything one way. Returns false if nothing could move.
bool g48Slide(int dir) {
  bool moved = false;
  for (int line = 0; line < 4; line++) {
    // The line's four cells, starting from the edge being slid towards.
    int at[4];
    for (int k = 0; k < 4; k++) {
      int d = (dir == G48_RIGHT || dir == G48_DOWN) ? 3 - k : k;
      at[k] = (dir == G48_LEFT || dir == G48_RIGHT) ? line * 4 + d : d * 4 + line;
    }
    uint8_t out[4] = {0, 0, 0, 0};
    int n = 0;
    bool canMerge = false;   // a tile made by a merge doesn't merge again
    for (int k = 0; k < 4; k++) {
      uint8_t c = g48.cell[at[k]];
      if (!c) continue;
      if (canMerge && out[n - 1] == c) {
        out[n - 1]++;
        g48.score += 1UL << out[n - 1];
        canMerge = false;
      } else {
        out[n++] = c;
        canMerge = true;
      }
    }
    for (int k = 0; k < 4; k++) {
      if (g48.cell[at[k]] != out[k]) moved = true;
      g48.cell[at[k]] = out[k];
    }
  }
  if (g48.score > g48.best) g48.best = g48.score;
  return moved;
}

bool g48CanMove() {
  for (int i = 0; i < 16; i++) {
    if (!g48.cell[i]) return true;
    if (i % 4 < 3 && g48.cell[i] == g48.cell[i + 1]) return true;
    if (i < 12 && g48.cell[i] == g48.cell[i + 4]) return true;
  }
  return false;
}

uint8_t g48Highest() {
  uint8_t top = 0;
  for (uint8_t c : g48.cell) if (c > top) top = c;
  return top;
}

// The board lives in RTC memory, with a copy in NVS for a flat battery.
void g48Load() {
  if (g48Loaded) return;
  g48Loaded = true;
  Game2048 saved;
  if (prefs.getBytes("g2048", &saved, sizeof(saved)) == sizeof(saved)) g48 = saved;
}

// dark = white on black. Both colors must be set: setFont() turns the text
// background back on every time the font changes.
void g48DrawLetter(int level, int cx, int baseline, bool dark = false) {
  static const char* LETTERS[] = {"א","ב","ג","ד","ה","ו","ז","ח","ט","י","כ","ל","מ","נ","ס","ע","פ","צ"};
  const char* letter = LETTERS[level - 1];   // 4x4 can't go past the 17th
  u8g2Fonts.setFont(shaon_quote_34);
  u8g2Fonts.setForegroundColor(dark ? GxEPD_WHITE : GxEPD_BLACK);
  u8g2Fonts.setBackgroundColor(dark ? GxEPD_BLACK : GxEPD_WHITE);
  u8g2Fonts.setCursor(cx - u8g2Fonts.getUTF8Width(letter) / 2, baseline);
  u8g2Fonts.print(letter);
  u8g2Fonts.setForegroundColor(GxEPD_BLACK);
  u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
}

void g48DrawBoard() {
  const int X = 20, Y = 18, SIZE = 40;
  u8g2Fonts.setFont(u8g2_font_6x12_tf);
  u8g2Fonts.setCursor(X, 12);
  u8g2Fonts.print(String("Score ") + String((unsigned long)g48.score));
  String best = String("Best ") + String((unsigned long)g48.best);
  u8g2Fonts.setCursor(X + 4 * SIZE - u8g2Fonts.getUTF8Width(best.c_str()), 12);
  u8g2Fonts.print(best);

  for (int i = 0; i < 16; i++) {
    int x = X + (i % 4) * SIZE, y = Y + (i / 4) * SIZE;
    display.drawRect(x, y, SIZE + 1, SIZE + 1, GxEPD_BLACK);
    int level = g48.cell[i];
    if (!level) continue;
    bool dark = level >= 7;   // zayin and up stand out from the small tiles
    if (dark) display.fillRect(x + 2, y + 2, SIZE - 3, SIZE - 3, GxEPD_BLACK);
    g48DrawLetter(level, x + SIZE / 2, y + 30, dark);
    if (i == g48Newest) display.fillCircle(x + 5, y + 5, 2, GxEPD_BLACK);
  }

  // An arrow beside each button, showing which way it slides the letters.
  display.fillTriangle(3, 50, 15, 50, 9, 40, GxEPD_BLACK);         // top-left: up
  display.fillTriangle(3, 146, 15, 146, 9, 156, GxEPD_BLACK);      // bottom-left: down
  display.fillTriangle(186, 39, 186, 51, 196, 45, GxEPD_BLACK);    // top-right: right
  display.fillTriangle(196, 145, 196, 157, 186, 151, GxEPD_BLACK); // bottom-right: left
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  printPlainCentered("Hold bottom-left: leave, right: new", 100, 193);
}

// The title page, in the normal screen rotation.
void draw2048Page() {
  g48Load();
  display.fillScreen(GxEPD_WHITE);
  u8g2Fonts.setFont(u8g2_font_helvB18_tf);
  printPlainCentered("2048", 100, 30);
  display.drawLine(8, 40, 192, 40, GxEPD_BLACK);
  for (int i = 0; i < 3; i++) {
    display.drawRect(22 + i * 58, 54, 41, 41, GxEPD_BLACK);
    g48DrawLetter(i < 2 ? 1 : 2, 42 + i * 58, 84);
  }
  u8g2Fonts.setFont(u8g2_font_helvB12_tf);
  printPlainCentered("+", 71, 80);
  printPlainCentered("=", 129, 80);
  printBilingualCentered("שתי אותיות זהות", "Two letters alike", 100, 120, frankruhl_hebrew_12, u8g2_font_6x12_tf);
  printBilingualCentered("הופכות לאות הבאה", "become the next letter.", 100, 137, frankruhl_hebrew_12, u8g2_font_6x12_tf);
  printBilingualCentered("המטרה: כ", "Reach kaf to win.", 100, 157, frankruhl_hebrew_12, u8g2_font_6x12_tf);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  if (g48Started()) {
    printPlainCentered((String("Saved game ") + String((unsigned long)g48.score) + "   Best " + String((unsigned long)g48.best)).c_str(), 100, 176);
  }
  printPlainCentered(g48Started() ? "Hold top-right to continue" : "Hold top-right to play", 100, 193);
}

// How to play. Shown the first time ever, and before each game started from the
// title page. Returns false if nobody answers.
bool g48Help() {
  showPage([]() {
    pageTitle("איך משחקים", "HOW TO PLAY");
    static const char* EN[] = {"A button slides ALL letters", "as far as they can go.", "Two alike that meet become", "the next letter:",
                               "Every move adds a new letter.", "Full board, no pairs: it's over."};
    static const char* HE[] = {"כל לחיצה מזיזה", "את כל האותיות", "שתי אותיות זהות שנפגשות", "הופכות לאות הבאה:",
                               "אחרי כל מהלך נוספת אות", "הלוח מלא: סוף המשחק"};
    static const int Y[] = {52, 65, 81, 94, 133, 146};
    for (int i = 0; i < 6; i++) printBilingualCentered(HE[i], EN[i], 100, Y[i], frankruhl_hebrew_12, u8g2_font_6x12_tf);
    // Laid out left to right in both languages, like the title page.
    static const char* SUM[] = {"א", "+", "א", "=", "ב"};
    for (int i = 0; i < 5; i++) {
      u8g2Fonts.setFont(i % 2 ? u8g2_font_helvB12_tf : frankruhl_hebrew_18);
      u8g2Fonts.setCursor(56 + i * 22 - u8g2Fonts.getUTF8Width(SUM[i]) / 2, 116);
      u8g2Fonts.print(SUM[i]);
    }
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    printPlainCentered("PRESS ANY BUTTON TO START", 100, 161);
    pageButtons("up", "right", "down", "left");
  }, true);
  discardButtonPresses();
  if (waitForPress(nullptr, 0, G48_IDLE_MS) < 0) return false;
  prefs.putBool("g48seen", true);
  return true;
}

// A full-page question or message with one big letter. True for top-right.
bool g48Ask(const char* he, const char* en, const char* line, const char* yes, const char* no) {
  showPage([&]() {
    pageTitle(he, en);
    display.fillRect(75, 54, 50, 50, GxEPD_BLACK);
    g48DrawLetter(g48Highest(), 100, 89, true);
    u8g2Fonts.setFont(u8g2_font_helvR10_tf);
    printPlainCentered(line, 100, 130);
    printPlainCentered((String("Score ") + String((unsigned long)g48.score)).c_str(), 100, 150);
    pageFooter(yes, no);
  }, true);
  discardButtonPresses();
  return waitForPress(nullptr, 0, G48_IDLE_MS) == UP_BTN_PIN;
}

void play2048() {
  g48Load();
  g48Newest = -1;
  if ((!g48Started() || !prefs.getBool("g48seen", false)) && !g48Help()) return;
  if (!g48Started()) g48NewGame();
  discardButtonPresses();
  bool full = true, leaving = false;
  int draws = 0;

  while (!leaving) {
    if (++draws >= G48_FULL_REFRESH_EVERY) full = true;
    if (full) draws = 0;
    showPage([]() { g48DrawBoard(); }, full);
    full = false;

    // Play every press made during the redraw before drawing again.
    do {
      bool held = false;
      int pin = waitForPress(&held, G48_HOLD_MS, G48_IDLE_MS);
      if (pin < 0 || (held && pin == MENU_BTN_PIN)) { leaving = true; break; }
      if (held && pin == DOWN_BTN_PIN) {
        if (g48Ask("מחדש", "START OVER?", "This game will be lost.", "Top-right: start over", "Any other button: keep playing")) g48NewGame();
        full = true;
        break;
      }
      int dir = pin == BACK_BTN_PIN ? G48_UP : pin == MENU_BTN_PIN ? G48_DOWN : pin == UP_BTN_PIN ? G48_RIGHT : G48_LEFT;
      if (!g48Slide(dir)) continue;
      g48AddTile();

      if (!g48.won && g48Highest() >= G48_WIN) {
        g48.won = true;
        g48Ask("כל הכבוד", "KAF!", "You made 2048.", "Any button: keep going", "");
        full = true;
        break;
      }
      if (!g48CanMove()) {
        showPage([]() { g48DrawBoard(); });
        delay(1500);
        bool again = g48Ask("סוף המשחק", "GAME OVER", "No moves left.", "Top-right: new game", "Any other button: leave");
        if (again) g48NewGame();
        else { memset(g48.cell, 0, sizeof(g48.cell)); g48.score = 0; g48.won = false; leaving = true; }
        full = true;
        break;
      }
    } while (buttonPending());
  }
  prefs.putBytes("g2048", &g48, sizeof(g48));
}

// ---- Dreidel ----
// Opens from Calendar Info, during Hanukkah only. Set to true to try it on any
// other day.
#define DREIDEL_ANY_DAY false
#define DREIDEL_START_GELT 5   // each; 10 made games of 90 rounds

// Days from the epoch of the Hebrew calendar to the start of a year.
long hebrewYearStart(int y) {
  auto molad = [](long year) {
    long months = (235 * year - 234) / 19;
    long parts = 12084 + 13753 * months;
    long day = months * 29 + parts / 25920;
    return (3 * (day + 1)) % 7 < 3 ? day + 1 : day;
  };
  long before = molad(y - 1), start = molad(y), after = molad(y + 1);
  if (after - start == 356) return start + 2;
  if (start - before == 382) return start + 1;
  return start;
}

// 25 Kislev and the seven days after it. heDayNum already turns over at sunset.
// It ends on 2 or 3 Tevet, because Kislev has 29 days in some years and 30 in
// others.
bool isHanukkah() {
  if (DREIDEL_ANY_DAY) return true;
  if (!haveData || heYearNum == 0) return false;
  if (strcmp(heMonthEn, "Kislev") == 0) return heDayNum >= 25;
  if (strcmp(heMonthEn, "Tevet") != 0) return false;
  bool shortKislev = (hebrewYearStart(heYearNum + 1) - hebrewYearStart(heYearNum)) % 10 == 3;
  return heDayNum <= (shortKislev ? 3 : 2);
}

void drawDreidelHint() {
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  printPlainCentered("HOLD TOP-RIGHT: DREIDEL", 100, 198);
}

struct DreidelGame {
  int gelt[2] = {DREIDEL_START_GELT, DREIDEL_START_GELT};   // you, the watch
  int pot = 0;
  int face = 1;       // 0 nun, 1 gimel, 2 he, 3 shin
  int loser = -1;

  // Everyone puts one in whenever the pot is empty.
  void ante() {
    if (pot > 0) return;
    for (int i = 0; i < 2; i++) if (gelt[i] == 0) { loser = i; return; }
    gelt[0]--; gelt[1]--; pot = 2;
  }

  // Returns how much changed hands.
  int apply(int who) {
    int n = 0;
    if (face == 1) n = pot;
    if (face == 2) n = (pot + 1) / 2;
    if (face == 3) {
      if (gelt[who] == 0) { loser = who; return 0; }
      gelt[who]--; pot++;
      return 1;
    }
    gelt[who] += n; pot -= n;
    return n;
  }
};

void drawDreidel(const DreidelGame& g, const char* he, const String& en, const char* line1, const char* line2) {
  static const char* FACES[] = {"נ", "ג", "ה", "ש"};
  pageTitle("סביבון", "DREIDEL");
  display.fillRect(97, 41, 7, 10, GxEPD_BLACK);
  display.drawRect(74, 51, 53, 44, GxEPD_BLACK);
  display.drawRect(75, 52, 51, 42, GxEPD_BLACK);
  display.fillTriangle(74, 95, 126, 95, 100, 116, GxEPD_BLACK);
  u8g2Fonts.setFont(frankruhl_hebrew_42);
  u8g2Fonts.setCursor(100 - u8g2Fonts.getUTF8Width(FACES[g.face]) / 2, 90);
  u8g2Fonts.print(FACES[g.face]);

  printBilingualCentered(he, en.c_str(), 100, 129, frankruhl_hebrew_12, u8g2_font_helvR10_tf);
  const int x[] = {35, 100, 165}, n[] = {g.gelt[0], g.pot, g.gelt[1]};
  static const char* HE[] = {"אני", "קופה", "שעון"};
  static const char* EN[] = {"You", "Pot", "Shaon"};
  for (int i = 0; i < 3; i++) {
    u8g2Fonts.setFont(u8g2_font_helvB12_tf);
    printPlainCentered(String(n[i]).c_str(), x[i], 146);
    printBilingualCentered(HE[i], EN[i], x[i], 159, frankruhl_hebrew_12, u8g2_font_6x12_tf);
  }
  pageFooter(line1, line2);
}

void playDreidel() {
  DreidelGame g;
  g.ante();
  bool full = true;
  const char* he = "התור שלי";
  String en = "Your turn";

  while (true) {
    showPage([&]() { drawDreidel(g, he, en, "Top-right: spin", "Bottom-left: leave"); }, full);
    full = false;
    int pin;
    do { pin = waitForPress(); } while (pin == BACK_BTN_PIN || pin == DOWN_BTN_PIN);
    if (pin != UP_BTN_PIN) return;

    for (int who = 0; who < 2 && g.loser < 0; who++) {
      // Spinning: a few faces go by, never the same one twice running.
      for (int i = 0; i < 4; i++) {
        g.face = (g.face + 1 + esp_random() % 3) % 4;
        showPage([&]() { drawDreidel(g, who ? "שעון מסובב" : "מסובבים", who ? "Shaon spins..." : "Spinning...", "", ""); });
      }
      g.face = esp_random() % 4;
      int n = g.apply(who);
      static const char* HE[2][4] = {{"אני: נון כלום", "אני: גימל הכל", "אני: הא חצי", "אני: שין לשלם"},
                                     {"שעון: נון כלום", "שעון: גימל הכל", "שעון: הא חצי", "שעון: שין לשלם"}};
      const char* name = who ? "Shaon" : "You";
      he = HE[who][g.face];
      en = String(name) + (g.face == 0 ? ": Nun, nothing" : g.face == 1 ? ": Gimel, all " + String(n) :
                           g.face == 2 ? ": He, half (" + String(n) + ")" : String(": Shin, pay 1"));
      if (g.loser < 0) g.ante();
      if (who == 0 && g.loser < 0) {
        showPage([&]() { drawDreidel(g, he, en, "", ""); });
        delay(1500);
      }
    }

    if (g.loser >= 0) {
      showPage([&]() { drawDreidel(g, he, en, "", ""); });
      delay(1500);
      bool won = g.loser == 1;
      showPage([&]() {
        drawDreidel(g, won ? "ניצחון" : "שעון ניצח", won ? "You win!" : "Shaon wins!", "Top-right: play again", "Any other button: leave");
      }, true);
      discardButtonPresses();
      if (waitForPress() != UP_BTN_PIN) return;
      g = DreidelGame();
      g.ante();
      he = "התור שלי";
      en = "Your turn";
      full = true;
    }
    discardButtonPresses();   // taps made during the spins don't queue up more
  }
}
