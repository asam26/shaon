# Shaon · שעון

A custom Jewish halachic smartwatch built on Watchy v3. Displays zmanim,
Hebrew dates, holidays, the parasha, weather and a digital shiviti on a
200×200 e-paper panel, in Hebrew or English.

---

## Hardware

| | |
|---|---|
| Board | Watchy v3 — ESP32-S3FN8, 8 MB flash, no PSRAM |
| Display | GDEY0154D67, 1.54" 200×200 monochrome e-paper |
| Buttons | 4, one per corner |
| Hard reset | hold BACK + UP for >4s, release UP first, then BACK |

---

## Screens

Cycle with the bottom two buttons. Any of the first eight can be switched off
in Settings; Settings itself is always reachable.

1. **Digital Watch Face** — halachic time (Hebrew) or wall-clock time
   (English), Hebrew date, sun/moon, with בס״ד at the top of the page
2. **Analog Watch Face** — asymmetric halachic dial (Hebrew) or 24-hour
   wall-clock dial (English)
3. **Zmanim List** — dawn through nightfall
4. **Calendar Info** — Omer count, or next holiday and candle lighting
5. **Torah Quotes** — a quote from the week's parasha, with its reference
6. **Weather** — current conditions plus a 6-day forecast
7. **Tzedakah** — two teachings on giving, and a quick, guarded way to give
8. **2048** — the sliding game, played with the aleph-bet
9. **Settings** — language, units, GRA/MGA, screen toggles, WiFi/zip setup,
   Tzedakah setup, battery percentage, power off

### Tzedakah

Hold **top-right for 1 second** on this page to give: choose a charity, choose
an amount in steps of $10 (the smallest gift Daffy accepts), enter the PIN, then
hold top-right for 2 seconds to confirm. Doing nothing for a minute at any step
before that cancels.

Gifts go through [Daffy](https://www.daffy.org), a US donor-advised fund. You
put money into your fund on their site, and the watch gives from it. Everyone
uses their own account; none of its details are in this code.

**Setup:** create an API key in your Daffy settings, then Settings → *Tzedakah*
(hold). The watch opens its own password-protected WiFi network with a form for
the key, a 6-digit PIN (digits 1–4, one per corner button), a daily limit and up
to seven charities by tax ID (EIN). It then shows the name behind each number, to
catch typing mistakes.

**What protects a gift**

- PIN, two-second hold, daily limit across all charities ($20 unless changed), fixed charity list
- five wrong PINs lock giving for an hour
- a gift is never re-sent; if Daffy's answer is lost, giving stops until you
  have checked on their site
- a thank-you screen that offers to undo it, if Daffy hasn't processed it yet
- the page rests from candle lighting to havdalah, on Shabbat and Yom Tov

**What doesn't:** the key and PIN sit unencrypted in the watch's memory, so
someone who takes it apart could read them. As documented, a key can't draw on
your bank or card, only on what is already in the fund, so keep the fund small,
and revoke the key in Daffy's settings if the watch is lost.

### Games

**Aleph-Bet 2048.** Hold **top-right for 1 second** on the 2048 page to play.
Each button slides the letters the way its arrow points. Two alike become the
next letter: two א make ב, two ב make ג. Each step doubles, as in the original
game, so 2048 is the eleventh letter, **כ**. Hold bottom-left to leave, or
bottom-right to start over. The game is saved, and closes by itself after two
minutes. A how-to-play screen comes up before each new game.

**Dreidel.** During the eight days of Hanukkah only, hold **top-right for 1
second** on the Calendar Info page. You and the watch start with 5 gelt each.
To try it at another time of year, set `DREIDEL_ANY_DAY` to `true` in
`include/shaon_games.h`.

### Shiviti mode

Hold **top-right for 4 seconds** from most screens. Opens a digital shiviti, with the 22 Hebrew letters behind it — each showing the
square letter, its name, and its Paleo-Hebrew form. Paging wraps in both
directions. Either bottom button dismisses and returns to the screen you
were on.

While shiviti mode is active the watch skips its once-a-minute timer wake
entirely — the pages are static and e-paper holds its last frame at zero
power, so there is nothing to redraw. The clock does not update until you
dismiss it. There is no idle timeout.

### Power off

Hold **top-left for 4 seconds**, or use Settings → *Power Off*. The watch shows
a sleeping moon and stops updating. Hold **any button for 2 seconds** to turn
it back on: a waking sun and a loading bar appear while it resyncs the clock
and reloads the day's data. "Off" is deep sleep without the minute timer,
since the board has no power switch, so the battery still drains very slowly.
It still takes a battery reading every half hour, to notice charging.

---

## Buttons

Positions are physical corners.

**Screens 1–8**

| | tap | hold |
|---|---|---|
| top-left | refresh | 4s → power off |
| top-right | toggle Hebrew/English | 4s → shiviti (Tzedakah: 1s → give; 2048: 1s → play) |
| bottom-left | previous screen | — |
| bottom-right | next screen | — |

**Settings (screen 9)**

| | tap | hold |
|---|---|---|
| top-left | cursor up | activate row |
| top-right | cursor down | activate row |
| bottom-left / bottom-right | leave Settings | — |

**Shiviti mode**

| | |
|---|---|
| top-left | ◀ previous page |
| top-right | next page ▶ |
| either bottom button | dismiss |

The shiviti gesture is unavailable from Settings, Tzedakah and 2048 (and from
Calendar Info during Hanukkah), where a top-right hold has another use.

---

## Building

PlatformIO, `esp32s3` environment.

```bash
pio run                  # build
pio run --target upload  # build and flash
pio device monitor       # serial, 115200
```

Uploading needs the watch in upload mode, because it is asleep almost all the
time and can't be reset over USB: hold BACK + UP (both top buttons) for more
than 4 seconds, then release **BACK first**, then UP. After the upload, do the
hard reset from the table above (release **UP first**) to start it.

Native USB-CDC does **not** survive deep sleep on the ESP32-S3, so serial
is only reliable on the first wake after a reset.

---

## Setup

First boot, or after moving: Settings → *WiFi* or *Zip* (hold) opens a
captive portal on the `Shaon-Setup` access point. Enter the network and a
US zip code; everything else follows from those.
Any button closes it without saving. There are no built-in WiFi
credentials: they are stored only on the watch.

---

## Data sources

| | |
|---|---|
| [Hebcal](https://www.hebcal.com/home/195/jewish-calendar-rest-api) | zmanim, Hebrew dates, holidays, parasha, candle lighting |
| [Open-Meteo](https://open-meteo.com/) | weather, no API key |
| [Daffy](https://docs.daffy.org) | giving, with your own key; the only service here that needs one |
| [zippopotam.us](https://api.zippopotam.us/) | zip → city name |
| `data/torah_quotes.csv` | quotes and verse references, semicolon-delimited, fetched from this repo |

The location's UTC offset is read from Hebcal's own ISO timestamps rather
than hardcoded, so travel and daylight-saving are handled without the
firmware knowing any timezone rules.

---

## Notes for future work

Things that cost real debugging time and are easy to trip over again.

- **`RTC_DATA_ATTR` or it resets.** Deep sleep is a soft reboot of the data
  segment. Plain globals silently revert to their initialisers on every
  timer wake. This has caused at least two real bugs.
- **The clock drifts between NTP syncs.** It runs on the ESP32's internal
  oscillator while asleep, so it is re-synced at every sunset rollover and
  every six hours alongside a weather fetch.
- **The battery can't be measured near full, or while charging.** More than
  the ADC's 3.1V limit reaches the pin above roughly 85%, and also whenever USB
  is connected, and the charger's status pin (GPIO10) never changes. Those
  levels are estimated from time; the rest is measured, using a curve recorded
  over one full 67.6-hour discharge.
- **Call `display.hibernate()` before sleeping.** After a partial refresh the
  panel's booster otherwise stays on.
- **Buttons are sampled every 5ms while awake**, not read by interrupt: one
  missed release edge made a tap look like a 4-second hold. The watch also
  won't sleep with a button held down: sleep wakes on a LOW pin, so it would
  wake straight back up and count the same press twice.
- **`display.init(115200, freshBoot)`** — the two-argument form is required
  for true partial refresh on wake cycles.
- **`mktime()` drops DST offsets.** Parse ISO8601 UTC offsets directly.
- **u8g2 cannot stack combining marks.** It advances by glyph width, so
  nikkud renders beside its letter rather than under it. Pointed text has
  to be a pre-rendered bitmap.
- **u8g2's RLE encoder rejects glyphs above ~95px.** Point 68 (94px box) is
  the largest reliable Hebrew size with this subset. The ceiling is not
  monotonic — 69 fails while 70 passes.
- **`setFont()` turns the text background back on.** `setFontMode(1)` only lasts
  until the font changes, so white-on-black text needs both colors set.
- **`drawXBitmap`, not `drawBitmap`,** for XBM data. XBM is LSB-first;
  `drawBitmap` is MSB-first and mirrors every glyph.
- **`printHebrewCentered`/`printHebrewRight` skip RTL reversal in English
  mode.** Correct for UI text, wrong for text that stays Hebrew in both
  modes. Use the `…RTL` variants for those.
- **Verify font metrics, don't estimate them.** Use `getFontAscent()` /
  `getFontDescent()`, or measure per-glyph BDF boxes.

### Font provenance

The `shaon_quote_N` fonts (Torah Quotes page) are separate: google/fonts
`FrankRuhlLibre[wght].ttf` at weight 500, rendered by FreeType at N pixels per
em, then `bdfconv -b 0 -f 1`. They are the only Hebrew fonts here with a
period, maqaf and ellipsis; in the others those characters draw nothing.

`shaon_fonts.h` has mixed provenance. The 42/18/12 sizes came from a
520-glyph `FrankRuhlLibre-Regular.ttf` and regenerate byte-for-byte with
`otf2bdf -p N -r 100` + `bdfconv -f 1`, as does 68 with `-b 1`. The 12v2 size
came from a later 451-glyph build and does **not** reproduce from that source.

---

## License

Copyright © 2026 Andrew Samuels.

Shaon is free software: you can redistribute it and/or modify it under the
terms of the [GNU General Public License v3.0](LICENSE). It comes with no
warranty.

This covers the firmware, the artwork in `include/shaon_faces.h`, and the
English translations in `data/torah_quotes.csv`, which were translated from the
Hebrew for Shaon, with Claude.
The fonts and libraries below keep their own licenses.

---

## Attribution

Hebrew fonts in `include/shaon_fonts.h` are generated from **Frank Ruhl
Libre**, © 2015 The Frank Ruhl Libre Project Authors, licensed under the
[SIL Open Font License 1.1](https://openfontlicense.org/).

Paleo-Hebrew glyphs in `include/shaon_paleo.h` are generated from **Noto
Sans Phoenician** 2.000, © 2017 Google Inc., licensed under the SIL Open
Font License 1.1.

Several of the Hebrew verses in `data/torah_quotes.csv` were taken from
*Miqra according to the Masorah*, via [Sefaria](https://www.sefaria.org/).

Libraries: [GxEPD2](https://github.com/ZinggJM/GxEPD2) (GPL-3.0),
[Adafruit GFX](https://github.com/adafruit/Adafruit-GFX-Library) (BSD),
[U8g2 for Adafruit GFX](https://github.com/olikraus/U8g2_for_Adafruit_GFX)
(BSD-2-Clause), [ArduinoJson](https://github.com/bblanchon/ArduinoJson) (MIT)
and the [Arduino core for ESP32](https://github.com/espressif/arduino-esp32)
(LGPL-2.1).