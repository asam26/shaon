// ============================================================
// Pages that stay awake and run on button presses
//
// Shared by Tzedakah and the games. Included once, by main.cpp. A press must be
// taken with waitForPress(); the caller discards leftovers when it is done.
// ============================================================

#define PAGE_IDLE_MS 60000   // no press for this long counts as leaving

void showPage(std::function<void()> draw, bool full = false) {
  if (full) display.setFullWindow();
  else      display.setPartialWindow(0, 0, display.width(), display.height());
  display.firstPage();
  do { display.fillScreen(GxEPD_WHITE); draw(); } while (display.nextPage());
}

void pageTitle(const char* he, const char* en) {
  printBilingualCentered(he, en, 100, 24, frankruhl_hebrew_18, u8g2_font_helvB12_tf);
  display.drawLine(8, 36, 192, 36, GxEPD_BLACK);
}

// Small print along the bottom: what the buttons do.
void pageFooter(const char* line1, const char* line2 = "") {
  display.drawLine(8, 166, 192, 166, GxEPD_BLACK);
  u8g2Fonts.setFont(u8g2_font_5x7_tf);
  printPlainCentered(line1, 100, 178);
  printPlainCentered(line2, 100, 190);
}

// The same strip when all four buttons do something: each label sits in the
// corner nearest its button.
void pageButtons(const char* topLeft, const char* topRight, const char* bottomLeft, const char* bottomRight) {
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
int printWrapped(const String& text, int y, int lineHeight, int maxLines) {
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

// Waits for the next press. Returns its pin, or -1 if nobody presses anything.
int waitForPress(bool* held = nullptr, uint32_t holdMs = 0, uint32_t timeoutMs = PAGE_IDLE_MS) {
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
