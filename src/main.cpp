// Desk display for the Ulanzi TC001.
//
// The clock only serves HTTP; desk.py on the Mac pushes data to it and polls it.
//
// Desk mode: shows one of the pages the Mac sends; left/right switch page. A plain page is a label, a
// right-aligned value and an optional bar. A dual page has a sprite (a cat that runs
// faster as the Mac's CPU load rises, or a clock) plus two coloured meters. An image
// page is a full 32x8 picture drawn by the Mac. Left/right
// buttons switch pages. When a PR waits for review, the top-right pixel blinks and
// the middle button opens it.
//
// Brightness: on the page the Mac marks as the settings page, the middle button
// opens brightness. Left = dimmer, right = brighter, middle = save and leave. One
// step below the dimmest is AUTO, which follows the light sensor.
//
// The display switches off at OFF_HOUR and the clock then sleeps with Wi-Fi off. A
// button press wakes it for the rest of the day; otherwise it comes back the next
// morning once the Mac feeds it (see "Sleep" below).
//
// Review mode: the PR scrolls by. Left = thumbs up, right = thumbs down, middle =
// confirm (or leave, when nothing is selected).

#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <FastLED.h>
#include <FastLED_NeoMatrix.h>
#include <Fonts/TomThumb.h>
#include <Preferences.h>
#include <Ticker.h>
#include <Update.h>
#include <WebServer.h>
#include <Wire.h>
#include <WiFiManager.h>
#include <driver/gpio.h>
#include <esp_ota_ops.h>
#include <esp_sleep.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>

#include "ota_pubkey.h"

#ifndef API_TOKEN
#error "API_TOKEN is not set; see secrets.ini"
#endif

#define PIN_BUZZER 15
#define PIN_LED_MATRIX 32
#define PIN_BUTTON_LEFT 26
#define PIN_BUTTON_MIDDLE 27
#define PIN_BUTTON_RIGHT 14
#define PIN_BATTERY 34
#define PIN_LIGHT 35
#define SHT3X_ADDRESS 0x44

#define ADJUST_IDLE_MS 8000
#define OFF_HOUR 18 // display off from this hour
#define ON_HOUR 7   // earliest hour it may come back by itself the next day
#define SENSOR_INTERVAL_MS 5000

#define MATRIX_WIDTH 32
#define MATRIX_HEIGHT 8

#define CAT_WIDTH 11
#define MAX_PAGES 8

#define DATA_STALE_MS 30000
#define REVIEW_IDLE_MS 30000
#define SELECT_TIMEOUT_MS 10000
#define RESULT_SHOW_MS 4000

CRGB leds[MATRIX_WIDTH * MATRIX_HEIGHT];
FastLED_NeoMatrix matrix(leds, MATRIX_WIDTH, MATRIX_HEIGHT,
                         NEO_MATRIX_TOP + NEO_MATRIX_LEFT + NEO_MATRIX_ROWS + NEO_MATRIX_ZIGZAG);
WebServer server(80);

// Running cat, facing right. Played in the order of CAT_ORDER.
const char *const CAT_FRAMES[4][MATRIX_HEIGHT] = {
    {// stretched out
     "........#.#",
     "#.......###",
     ".#......###",
     "..########.",
     "..########.",
     ".#.......#.",
     "#.........#",
     "..........."},
    {// legs gathered under the body
     "...........",
     "........#.#",
     "##......###",
     "..#.....###",
     "..########.",
     "..########.",
     "...##..##..",
     "....#..#..."},
    {// legs crossing
     "........#.#",
     "........###",
     "#.......###",
     ".#########.",
     "..########.",
     "...##.##...",
     "....##.....",
     "..........."},
    {// pushing off
     "........#.#",
     ".#......###",
     "#.......###",
     "..########.",
     "..########.",
     "..#.....#.#",
     ".#......#..",
     ".#........."},
};
const uint8_t CAT_ORDER[] = {0, 2, 1, 3};

enum Sprite { SPRITE_NONE, SPRITE_CAT, SPRITE_CLOCK };

const uint8_t THUMB_UP[8] PROGMEM = {
    0b00001000,
    0b00011000,
    0b00011000,
    0b11011110,
    0b11011111,
    0b11011111,
    0b11011110,
    0b11011100,
};
const uint8_t THUMB_DOWN[8] PROGMEM = {
    0b11011100,
    0b11011110,
    0b11011111,
    0b11011111,
    0b11011110,
    0b00011000,
    0b00011000,
    0b00001000,
};

const uint16_t GREEN = matrix.Color(0, 220, 60);
const uint16_t RED = matrix.Color(255, 30, 30);
const uint16_t AMBER = matrix.Color(255, 140, 0);
const uint16_t WHITE = matrix.Color(200, 200, 200);
const uint16_t DIM = matrix.Color(40, 40, 40);
const uint16_t MINUTE_GREY = matrix.Color(120, 120, 120);

struct Page {
  char label[10];
  char value[6];
  uint16_t color;
  int8_t bar; // 0-100, or -1 for no bar
  uint8_t sprite; // a Sprite value
  bool image;     // pixels come from pageImage/pagePalette instead of the fields here
  uint16_t color2; // colour of the value, or of the second meter on a dual page
  // Second meter. When value2 is set the page is "dual": sprite plus two meters.
  char value2[6];
  int8_t bar2;
};

enum Mode { DESK, SHOW_PR, SELECTED, SENT, RESULT, ADJUST };

// Brightness steps in percent; the matrix gets percent * 255 / 100.
const uint8_t BRIGHTNESS_STEPS[] = {5, 10, 15, 20, 30, 40, 50, 60, 80, 100};
const uint8_t BRIGHTNESS_STEP_COUNT = sizeof(BRIGHTNESS_STEPS);
uint8_t brightnessStep = 2;
int8_t settingsPage = -1; // index of the page where the middle button opens brightness
Preferences preferences;

bool autoBrightness = false;
float autoLevel = 30; // percent, follows the light sensor

uint8_t brightnessPercent() { return autoBrightness ? (uint8_t)autoLevel : BRIGHTNESS_STEPS[brightnessStep]; }
void applyBrightness() { matrix.setBrightness((uint16_t)brightnessPercent() * 255 / 100); }

Mode mode = DESK;
unsigned long modeSince = 0;

// Desk state
uint8_t cpu = 0;
Page pages[MAX_PAGES];
// Image pages: one palette index per pixel, row by row; 255 is off.
uint8_t pageImage[MAX_PAGES][MATRIX_WIDTH * MATRIX_HEIGHT];
uint16_t pagePalette[MAX_PAGES][16];
uint8_t pageCount = 0;
uint8_t pageIndex = 0;
unsigned long dataSince = 0;
bool haveData = false;
uint8_t catStep = 0;
unsigned long catSince = 0;

// Review state
String prId;       // chosen by the Mac side; empty when nothing waits for review
String prText;     // what scrolls on the display
int8_t choice = 0; // +1 thumbs up, -1 thumbs down
const char *decision = "none";
bool resultOk = false;
int16_t scrollX = MATRIX_WIDTH;

bool lastLeft = HIGH, lastMiddle = HIGH, lastRight = HIGH;

void setMode(Mode next) {
  mode = next;
  modeSince = millis();
  scrollX = MATRIX_WIDTH;
}

// Buttons are active low. Returns true once per press.
bool pressed(uint8_t pin, bool &last) {
  bool now = digitalRead(pin);
  bool hit = last == HIGH && now == LOW;
  last = now;
  return hit;
}

// Keep only characters that are safe to echo inside JSON and that the font can draw.
String sanitize(const String &in, size_t maxLen) {
  String out;
  for (size_t i = 0; i < in.length() && out.length() < maxLen; i++) {
    char c = in[i];
    if (c >= 32 && c < 127 && c != '"' && c != '\\') out += c;
  }
  return out;
}

void confirmFirmware();

bool authorized() {
  if (server.arg("token") == API_TOKEN) {
    confirmFirmware(); // the Mac reached us: this firmware works well enough to keep
    return true;
  }
  server.send(401, "text/plain", "bad token\n");
  return false;
}

// Time of day, as last told by the Mac and carried on with millis().
bool haveTime = false;
uint32_t syncSeconds = 0; // seconds since local midnight at the last sync
uint32_t syncDay = 0;     // day number at the last sync
unsigned long syncMillis = 0;
bool displayOff = false;
uint32_t offDay = 0; // the day the display last switched off by schedule

// Local time as a day number and seconds since midnight.
void localNow(uint32_t &day, uint32_t &seconds) {
  uint32_t total = syncSeconds + (millis() - syncMillis) / 1000;
  day = syncDay + total / 86400;
  seconds = total % 86400;
}

void checkSchedule() {
  if (!haveTime) return;
  uint32_t day, seconds;
  localNow(day, seconds);
  if (!displayOff && day != offDay && seconds >= OFF_HOUR * 3600UL) {
    displayOff = true;
    offDay = day;
  } else if (displayOff && day != offDay && seconds >= ON_HOUR * 3600UL && seconds < OFF_HOUR * 3600UL
             && millis() - dataSince < DATA_STALE_MS) {
    displayOff = false; // a new day and the Mac is feeding us again
  }
}

// Device readings, refreshed every SENSOR_INTERVAL_MS.
int batteryRaw = 0;
float batteryMv = 0; // smoothed voltage at the battery pin, after the board's divider
int lightRaw = 0;
float temperature = 0;
float humidity = 0;
bool climateOk = false;

// One single-shot measurement from the SHT3x temperature/humidity sensor.
bool readClimate() {
  Wire.beginTransmission(SHT3X_ADDRESS);
  Wire.write(0x24); // high repeatability, no clock stretching
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  delay(20);
  if (Wire.requestFrom(SHT3X_ADDRESS, 6) != 6) return false;
  uint8_t data[6];
  for (uint8_t i = 0; i < 6; i++) data[i] = Wire.read();
  temperature = -45 + 175 * (((data[0] << 8) | data[1]) / 65535.0);
  humidity = 100 * (((data[3] << 8) | data[4]) / 65535.0);
  return true;
}

void readSensors() {
  batteryRaw = analogRead(PIN_BATTERY);
  // One read swings by tens of millivolts with the LED load, so average 16 calibrated
  // reads and ease the result; the Mac turns it into a percentage.
  uint32_t sum = 0;
  for (uint8_t i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_BATTERY);
  float mv = sum / 16.0;
  batteryMv = batteryMv == 0 ? mv : batteryMv * 0.8 + mv * 0.2;
  lightRaw = analogRead(PIN_LIGHT);
  // Dark room -> 5%, bright room -> 80%, eased so it doesn't flicker.
  float target = constrain(map(lightRaw, 300, 3500, 5, 80), 5, 80);
  autoLevel = autoLevel * 0.7 + target * 0.3;
  if (autoBrightness) applyBrightness();
  climateOk = readClimate();
}

String firmwareMd5;           // of the running firmware, so the Mac can tell which build this is
bool firmwarePending = false; // freshly updated and not yet proven to work

String stateJson() {
  String json = "{\"id\":\"" + prId + "\",\"decision\":\"" + decision + "\",\"mode\":" + String((int)mode);
  json += ",\"battery_mv\":" + String((int)batteryMv) + ",\"battery_raw\":" + String(batteryRaw);
  json += ",\"light_raw\":" + String(lightRaw) + ",\"brightness\":" + String(brightnessPercent());
  json += ",\"auto\":" + String(autoBrightness ? 1 : 0) + ",\"display\":" + String(displayOff ? 0 : 1);
  if (climateOk) json += ",\"temperature\":" + String(temperature, 1) + ",\"humidity\":" + String(humidity, 0);
  json += ",\"md5\":\"" + firmwareMd5 + "\",\"pending\":" + String(firmwarePending ? 1 : 0);
  return json + "}";
}

void handleState() { server.send(200, "application/json", stateJson()); }

// Returns field number `index` of a "a|b|c" string.
String field(const String &raw, uint8_t index) {
  int start = 0;
  for (uint8_t i = 0; i < index; i++) {
    start = raw.indexOf('|', start) + 1;
    if (start == 0) return "";
  }
  int end = raw.indexOf('|', start);
  return end < 0 ? raw.substring(start) : raw.substring(start, end);
}

// "@<256 pixels>|<palette>": each pixel is a hex palette index or '.' for off, the
// palette is up to 16 colours of RRGGBB without separators.
void parseImage(uint8_t index, const String &arg) {
  for (uint16_t p = 0; p < MATRIX_WIDTH * MATRIX_HEIGHT; p++) {
    char c = p + 1 < arg.length() ? arg[p + 1] : '.';
    pageImage[index][p] = isdigit(c) ? c - '0' : (c >= 'a' && c <= 'f' ? c - 'a' + 10 : 255);
  }
  int bar = arg.indexOf('|');
  for (uint8_t c = 0; c < 16; c++) {
    String hex = bar < 0 ? "" : arg.substring(bar + 1 + c * 6, bar + 7 + c * 6);
    uint32_t rgb = hex.length() == 6 ? strtoul(hex.c_str(), nullptr, 16) : 0;
    pagePalette[index][c] = matrix.Color(rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF);
  }
}

// cpu=0..100, n=page count,
// p0..p7 = "label|RRGGBB|value|bar|sprite", optionally followed by "|RRGGBB" (the
// value's colour, white by default) and "|value2|bar2" (which makes it a dual page),
// or an image page as parseImage() describes.
// Answers with the same JSON as /state, so the Mac needs one call per round: every
// call wakes the radio from modem sleep.
void handleData() {
  if (!authorized()) return;
  cpu = constrain(server.arg("cpu").toInt(), 0, 100);

  uint8_t count = constrain(server.arg("n").toInt(), 0, MAX_PAGES);
  for (uint8_t i = 0; i < count; i++) {
    String arg = server.arg("p" + String(i));
    pages[i].image = arg.startsWith("@");
    if (pages[i].image) {
      pages[i].sprite = SPRITE_NONE;
      parseImage(i, arg);
      continue;
    }
    String raw = sanitize(arg, 64);
    field(raw, 0).toCharArray(pages[i].label, sizeof(pages[i].label));
    uint32_t rgb = strtoul(field(raw, 1).c_str(), nullptr, 16);
    pages[i].color = matrix.Color(rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF);
    field(raw, 2).toCharArray(pages[i].value, sizeof(pages[i].value));
    pages[i].bar = constrain(field(raw, 3).toInt(), -1, 100);
    pages[i].sprite = constrain(field(raw, 4).toInt(), SPRITE_NONE, SPRITE_CLOCK);
    String hex2 = field(raw, 5);
    uint32_t rgb2 = strtoul(hex2.c_str(), nullptr, 16);
    pages[i].color2 = hex2.length() ? matrix.Color(rgb2 >> 16, (rgb2 >> 8) & 0xFF, rgb2 & 0xFF) : WHITE;
    field(raw, 6).toCharArray(pages[i].value2, sizeof(pages[i].value2));
    pages[i].bar2 = constrain(field(raw, 7).toInt(), -1, 100);
  }
  pageCount = count;
  settingsPage = server.hasArg("settings") ? server.arg("settings").toInt() : -1;
  if (server.hasArg("time") && server.hasArg("day")) {
    syncSeconds = server.arg("time").toInt();
    syncDay = server.arg("day").toInt();
    syncMillis = millis();
    haveTime = true;
  }
  if (pageIndex >= pageCount) pageIndex = 0;

  haveData = true;
  dataSince = millis();
  server.send(200, "application/json", stateJson());
}

void handlePr() {
  if (!authorized()) return;
  prId = sanitize(server.arg("id"), 120);
  prText = sanitize(server.arg("text"), 120);
  choice = 0;
  decision = "none";
  if (mode != DESK) setMode(DESK);
  server.send(200, "text/plain", "ok\n");
}

void handleResult() {
  if (!authorized()) return;
  resultOk = server.arg("ok") == "1";
  setMode(RESULT);
  server.send(200, "text/plain", "ok\n");
}

void drawThumb(int8_t which) {
  matrix.drawBitmap(0, 0, which > 0 ? THUMB_UP : THUMB_DOWN, 8, 8, which > 0 ? GREEN : RED);
}

// Default 5x7 font, top-left at (x, 0).
void drawText(int16_t x, const char *text, uint16_t color) {
  matrix.setFont(nullptr);
  matrix.setTextColor(color);
  matrix.setCursor(x, 0);
  matrix.print(text);
}

// 3x5 font on rows 1-5, which leaves row 7 free for the bar.
void drawSmallText(int16_t x, const char *text, uint16_t color) {
  matrix.setFont(&TomThumb);
  matrix.setTextColor(color);
  matrix.setCursor(x, 6);
  matrix.print(text);
}

void drawCat(bool stale) {
  unsigned long interval = stale ? 0 : 400 - cpu * 35 / 10; // 400 ms idle, 50 ms at full load
  if (!stale && millis() - catSince >= interval) {
    catSince = millis();
    catStep = (catStep + 1) % sizeof(CAT_ORDER);
  }
  uint16_t color = stale ? DIM : (cpu >= 80 ? RED : WHITE);
  const char *const *frame = CAT_FRAMES[stale ? 1 : CAT_ORDER[catStep]];
  for (uint8_t y = 0; y < MATRIX_HEIGHT; y++) {
    for (uint8_t x = 0; x < CAT_WIDTH; x++) {
      if (frame[y][x] == '#') matrix.drawPixel(x, y, color);
    }
  }
}

// Hours and minutes in the small font on columns 0-14, the minutes in grey so they
// stay apart from the hours with only a 1 px gap.
void drawClock(bool stale) {
  if (!haveTime) return;
  uint32_t day, seconds;
  localNow(day, seconds);
  char hours[3], minutes[3];
  snprintf(hours, sizeof(hours), "%02lu", (unsigned long)(seconds / 3600));
  snprintf(minutes, sizeof(minutes), "%02lu", (unsigned long)(seconds / 60 % 60));
  drawSmallText(0, hours, stale ? DIM : WHITE);
  drawSmallText(8, minutes, stale ? DIM : MINUTE_GREY);
}

// A value right-aligned in [x, x + width) with a bar under it. Red from 90%.
void drawMeter(uint8_t x, uint8_t width, const char *value, uint16_t valueColor, uint16_t barColor, int8_t bar) {
  bool hot = bar >= 90;
  // Digits are 4 px apart in the small font.
  drawSmallText(x + width - 4 * strlen(value) + 1, value, hot ? RED : valueColor);
  if (bar < 0) return;
  uint8_t filled = (uint16_t)bar * width / 100;
  if (bar > 0 && filled == 0) filled = 1;
  matrix.drawFastHLine(x, 7, width, DIM);
  // Adafruit GFX draws 2 px for a 0 px line, so skip it.
  if (filled) matrix.drawFastHLine(x, 7, filled, hot ? RED : barColor);
}

// A PR waits for review: blink the top-right pixel, whatever page is showing.
void drawReviewBlink() {
  if (prId.length() && (millis() / 500) % 2) matrix.drawPixel(MATRIX_WIDTH - 1, 0, AMBER);
}

void drawDesk() {
  bool stale = !haveData || millis() - dataSince > DATA_STALE_MS;
  if (stale || pageCount == 0) {
    drawClock(true);
    drawSmallText(17, "zzz", DIM);
    return;
  }

  const Page &page = pages[pageIndex];
  if (page.image) {
    for (uint16_t p = 0; p < MATRIX_WIDTH * MATRIX_HEIGHT; p++) {
      uint8_t color = pageImage[pageIndex][p];
      if (color < 16) matrix.drawPixel(p % MATRIX_WIDTH, p / MATRIX_WIDTH, pagePalette[pageIndex][color]);
    }
    drawReviewBlink();
    return;
  }
  if (page.sprite == SPRITE_CLOCK) {
    drawClock(false);
  } else if (page.sprite == SPRITE_CAT) {
    drawCat(false);
  }

  if (page.value2[0]) {
    // Dual page: two meters to the right of the sprite, each in its own colour; the
    // clock is wider than the cat, so they shrink from 9 to 7 px next to it.
    if (page.sprite == SPRITE_CLOCK) {
      drawMeter(17, 7, page.value, page.color, page.color, page.bar);
      drawMeter(25, 7, page.value2, page.color2, page.color2, page.bar2);
    } else {
      drawMeter(12, 9, page.value, page.color, page.color, page.bar);
      drawMeter(23, 9, page.value2, page.color2, page.color2, page.bar2);
    }
  } else {
    drawSmallText(page.sprite != SPRITE_NONE ? CAT_WIDTH + 1 : 0, page.label, page.color);
    drawMeter(0, MATRIX_WIDTH, page.value, page.color2, page.color, page.bar);
  }

  drawReviewBlink();
}

void handleButtons() {
  bool left = pressed(PIN_BUTTON_LEFT, lastLeft);
  bool middle = pressed(PIN_BUTTON_MIDDLE, lastMiddle);
  bool right = pressed(PIN_BUTTON_RIGHT, lastRight);

  if (displayOff) {
    // Any button wakes the display; that press does nothing else.
    if (left || middle || right) displayOff = false;
    return;
  }
  if (mode == DESK) {
    if (middle && pageIndex == settingsPage) {
      setMode(ADJUST);
    } else if (middle && prId.length()) {
      setMode(SHOW_PR);
    } else if ((left || right) && pageCount > 0) {
      pageIndex = (pageIndex + (right ? 1 : pageCount - 1)) % pageCount;
    }
    return;
  }
  if (mode == ADJUST) {
    if (left || right) {
      if (autoBrightness) {
        if (right) autoBrightness = false; // back to the dimmest fixed step
      } else if (right && brightnessStep < BRIGHTNESS_STEP_COUNT - 1) {
        brightnessStep++;
      } else if (left && brightnessStep > 0) {
        brightnessStep--;
      } else if (left) {
        autoBrightness = true;
      }
      applyBrightness();
      modeSince = millis();
    } else if (middle || millis() - modeSince > ADJUST_IDLE_MS) {
      preferences.putUChar("step", brightnessStep);
      preferences.putBool("auto", autoBrightness);
      setMode(DESK);
    }
    return;
  }
  if (mode != SHOW_PR && mode != SELECTED) return;

  if (left || right) {
    choice = left ? 1 : -1;
    setMode(SELECTED);
  } else if (middle && mode == SELECTED) {
    decision = choice > 0 ? "up" : "down";
    setMode(SENT);
  } else if (middle || (mode == SHOW_PR && millis() - modeSince > REVIEW_IDLE_MS)) {
    setMode(DESK);
  } else if (mode == SELECTED && millis() - modeSince > SELECT_TIMEOUT_MS) {
    choice = 0;
    setMode(SHOW_PR);
  }
}

void draw() {
  matrix.fillScreen(0);
  if (displayOff) {
    matrix.show();
    return;
  }
  switch (mode) {
    case DESK:
      drawDesk();
      break;
    case SHOW_PR:
      drawText(scrollX, prText.c_str(), WHITE);
      // Default GFX font is 6 px per character.
      if (--scrollX < -(int16_t)(prText.length() * 6)) scrollX = MATRIX_WIDTH;
      break;
    case SELECTED:
      drawThumb(choice);
      if ((millis() / 400) % 2) drawText(11, "OK?", AMBER);
      break;
    case SENT:
      drawThumb(choice);
      drawText(11, "...", WHITE);
      break;
    case ADJUST: {
      static const uint8_t SUN[5] PROGMEM = {0b10101000, 0b01110000, 0b11111000, 0b01110000, 0b10101000};
      const uint16_t yellow = matrix.Color(255, 201, 23);
      matrix.drawBitmap(0, 1, SUN, 5, 5, yellow);
      if (autoBrightness) drawSmallText(7, "AUTO", yellow);
      drawMeter(0, MATRIX_WIDTH, String(brightnessPercent()).c_str(), WHITE, yellow, brightnessPercent());
      break;
    }
    case RESULT:
      drawThumb(choice);
      drawText(11, resultOk ? "OK" : "ERR", resultOk ? GREEN : RED);
      if (millis() - modeSince > RESULT_SHOW_MS) {
        if (resultOk) {
          prId = "";
          prText = "";
          setMode(DESK);
        } else {
          setMode(SHOW_PR);
        }
        choice = 0;
        decision = "none";
      }
      break;
  }
  matrix.show();
}

// --- Wi-Fi ------------------------------------------------------------------------------
// The clock remembers the last few networks it was set up on and joins whichever one
// is in range. With none in range it opens the "TC001-Setup" access point, where a new
// network can be entered; that one is then remembered too.
#define WIFI_SLOTS 5
#define WIFI_CONNECT_MS 12000
#define WIFI_PORTAL_SECONDS 180
#define WIFI_LOST_MS 20000

Preferences wifiStore;
bool serverRunning = false;

String wifiKey(char kind, uint8_t slot) { return String(kind) + String(slot); }

bool waitForWifi() {
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_CONNECT_MS) delay(100);
  return WiFi.status() == WL_CONNECTED;
}

// Store the network we are on now; the oldest one makes room when all slots are taken.
void rememberWifi() {
  String ssid = WiFi.SSID(), password = WiFi.psk();
  if (ssid.isEmpty()) return;
  uint8_t count = min<uint8_t>(wifiStore.getUChar("n", 0), WIFI_SLOTS);
  for (uint8_t i = 0; i < count; i++) {
    if (wifiStore.getString(wifiKey('s', i).c_str(), "") != ssid) continue;
    if (wifiStore.getString(wifiKey('p', i).c_str(), "") != password) wifiStore.putString(wifiKey('p', i).c_str(), password);
    return;
  }
  if (count == WIFI_SLOTS) {
    for (uint8_t i = 1; i < count; i++) {
      wifiStore.putString(wifiKey('s', i - 1).c_str(), wifiStore.getString(wifiKey('s', i).c_str(), ""));
      wifiStore.putString(wifiKey('p', i - 1).c_str(), wifiStore.getString(wifiKey('p', i).c_str(), ""));
    }
    count--;
  }
  wifiStore.putString(wifiKey('s', count).c_str(), ssid);
  wifiStore.putString(wifiKey('p', count).c_str(), password);
  wifiStore.putUChar("n", count + 1);
}

// Join the strongest remembered network that is in range.
bool joinKnownWifi() {
  uint8_t count = min<uint8_t>(wifiStore.getUChar("n", 0), WIFI_SLOTS);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("tc001-desk");
  if (count == 0) {
    // Nothing remembered yet: use the network the chip itself still has stored.
    WiFi.begin();
    return waitForWifi();
  }
  int16_t found = WiFi.scanNetworks(); // strongest first
  bool tried[WIFI_SLOTS] = {};
  for (int16_t n = 0; n < found; n++) {
    String ssid = WiFi.SSID(n);
    for (uint8_t i = 0; i < count; i++) {
      if (tried[i] || wifiStore.getString(wifiKey('s', i).c_str(), "") != ssid) continue;
      tried[i] = true;
      WiFi.begin(ssid.c_str(), wifiStore.getString(wifiKey('p', i).c_str(), "").c_str());
      if (waitForWifi()) {
        WiFi.scanDelete();
        return true;
      }
      WiFi.disconnect();
    }
  }
  WiFi.scanDelete();
  return false;
}

void showStatus(const char *text) {
  matrix.fillScreen(0);
  drawText(text[4] ? 2 : 4, text, AMBER);
  matrix.show();
}

// Blocks until the clock is online, alternating between the remembered networks and
// the setup access point. Quiet: one try at the remembered networks, nothing on the
// display; false when none of them is in range.
bool connectWifi(bool quiet = false) {
  wifiStore.begin("wifi");
  if (serverRunning) server.stop(); // the setup page needs port 80
  while (WiFi.status() != WL_CONNECTED) {
    if (!quiet) showStatus("WIFI");
    if (joinKnownWifi()) break;
    if (quiet) return false;
    showStatus("SETUP");
    WiFiManager wifiManager;
    wifiManager.setHostname("tc001-desk");
    wifiManager.setConfigPortalTimeout(WIFI_PORTAL_SECONDS);
    wifiManager.startConfigPortal("TC001-Setup");
  }
  rememberWifi();
  if (serverRunning) server.begin();
  Serial.print("IP: ");
  Serial.println(WiFi.localIP());
  return true;
}

// --- Firmware updates over Wi-Fi -----------------------------------------------------------
// POST /update?token=..&sig=<hex>&size=<bytes> with the firmware as a file upload.
//
// Three things keep a bad update from leaving the clock dead:
// - The image must carry an ECDSA signature made with ota_private.pem on the Mac; we
//   only hold the public key. Anything else is thrown away before it can boot.
// - The update goes into the spare firmware slot. The running version stays where it is.
// - A new version boots on probation. Until the Mac has reached it with a valid token
//   it is not confirmed; a crash, a hang, or OTA_CONFIRM_SECONDS without contact puts
//   the previous version back (the bootloader does that after a crash, the timer below
//   in the other cases).
// POST /rollback, or holding the left and right button for ROLLBACK_HOLD_MS, switches
// back to the previous version by hand.
#define OTA_CONFIRM_SECONDS 180
#define ROLLBACK_HOLD_MS 8000

// Tells the Arduino core not to confirm a new firmware by itself at boot.
extern "C" bool verifyRollbackLater() { return true; }

Ticker probation;
mbedtls_md_context_t otaHash;
bool otaActive = false;
String otaError;
size_t otaReceived = 0;

void confirmFirmware() {
  if (!firmwarePending) return;
  firmwarePending = false;
  probation.detach();
  esp_ota_mark_app_valid_cancel_rollback();
  Serial.println("firmware confirmed");
}

void startProbation() {
  esp_ota_img_states_t state;
  firmwarePending = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK
                    && state == ESP_OTA_IMG_PENDING_VERIFY;
  if (firmwarePending) {
    Serial.println("new firmware on probation");
    probation.once(OTA_CONFIRM_SECONDS, []() { esp_ota_mark_app_invalid_rollback_and_reboot(); });
  }
}

bool signatureValid(const uint8_t *hash) {
  String hex = server.arg("sig");
  uint8_t signature[80];
  size_t length = hex.length() / 2;
  if (hex.length() % 2 || length == 0 || length > sizeof(signature)) return false;
  for (size_t i = 0; i < length; i++) {
    signature[i] = strtoul(hex.substring(i * 2, i * 2 + 2).c_str(), nullptr, 16);
  }
  mbedtls_pk_context key;
  mbedtls_pk_init(&key);
  bool ok = mbedtls_pk_parse_public_key(&key, (const unsigned char *)OTA_PUBLIC_KEY, sizeof(OTA_PUBLIC_KEY)) == 0
            && mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, hash, 32, signature, length) == 0;
  mbedtls_pk_free(&key);
  return ok;
}

void handleUpdateUpload() {
  HTTPUpload &upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    otaActive = false;
    otaReceived = 0;
    otaError = "";
    if (server.arg("token") != API_TOKEN) {
      otaError = "bad token";
    } else if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      otaError = Update.errorString();
    } else {
      mbedtls_md_init(&otaHash);
      mbedtls_md_setup(&otaHash, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
      mbedtls_md_starts(&otaHash);
      otaActive = true;
      matrix.setBrightness(40);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE && otaActive) {
    mbedtls_md_update(&otaHash, upload.buf, upload.currentSize);
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      otaError = Update.errorString();
      otaActive = false;
      mbedtls_md_free(&otaHash);
      Update.abort();
      return;
    }
    otaReceived += upload.currentSize;
    long total = max(server.arg("size").toInt(), 1L);
    matrix.fillScreen(0);
    drawSmallText(4, "UPDATE", AMBER);
    matrix.drawFastHLine(0, 7, min<long>(MATRIX_WIDTH, otaReceived * MATRIX_WIDTH / total), AMBER);
    matrix.show();
  } else if (upload.status == UPLOAD_FILE_END && otaActive) {
    uint8_t hash[32];
    mbedtls_md_finish(&otaHash, hash);
    mbedtls_md_free(&otaHash);
    otaActive = false;
    if (!signatureValid(hash)) {
      otaError = "bad signature";
      Update.abort();
    } else if (!Update.end(true)) {
      otaError = Update.errorString();
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED && otaActive) {
    otaActive = false;
    otaError = "upload aborted";
    mbedtls_md_free(&otaHash);
    Update.abort();
  }
}

void handleUpdateDone() {
  applyBrightness();
  if (otaError.length() || !Update.isFinished()) {
    server.send(400, "text/plain", (otaError.length() ? otaError : String("no firmware received")) + "\n");
    return;
  }
  server.send(200, "text/plain", "ok\n");
  delay(500);
  ESP.restart();
}

bool rollBack() {
  if (!Update.canRollBack() || !Update.rollBack()) return false;
  showStatus("BACK");
  delay(800);
  ESP.restart();
  return true;
}

void handleRollback() {
  if (!authorized()) return;
  if (!Update.canRollBack()) {
    server.send(409, "text/plain", "no previous version to go back to\n");
    return;
  }
  server.send(200, "text/plain", "ok\n");
  delay(300);
  rollBack();
}

void handlePing() {
  if (authorized()) server.send(200, "text/plain", "ok\n");
}

void checkRollbackButtons() {
  static unsigned long heldSince = 0;
  if (digitalRead(PIN_BUTTON_LEFT) == LOW && digitalRead(PIN_BUTTON_RIGHT) == LOW) {
    if (heldSince == 0) heldSince = millis();
    else if (millis() - heldSince > ROLLBACK_HOLD_MS) {
      heldSince = 0;
      rollBack();
    }
  } else {
    heldSince = 0;
  }
}

// --- Sleep ---------------------------------------------------------------------------------
// While the display is off the clock is in light sleep with Wi-Fi off, so it can't be
// reached. A button wakes it at once. Otherwise it sleeps until ON_HOUR and from then
// on looks for the Mac every MAC_CHECK_SECONDS: join Wi-Fi, stay up for MAC_WAIT_MS,
// and sleep again when nothing fed it.
#define MAC_WAIT_MS 60000
#define MAC_CHECK_SECONDS 600

const gpio_num_t BUTTON_PINS[] = {(gpio_num_t)PIN_BUTTON_LEFT, (gpio_num_t)PIN_BUTTON_MIDDLE,
                                  (gpio_num_t)PIN_BUTTON_RIGHT};
unsigned long awakeSince = 0;

// Sleeps until a button is pressed or the time is up; true for a button. Leaves Wi-Fi off.
bool lightSleep(uint32_t seconds) {
  matrix.fillScreen(0);
  matrix.show();
  delay(200); // let the answer to the request that sent us to sleep get out
  WiFi.mode(WIFI_OFF);
  delay(100); // let the Wi-Fi task notice, or WiFi.status() still says connected afterwards
  Serial.flush();
  for (gpio_num_t pin : BUTTON_PINS) gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup(seconds * 1000000ULL);
  esp_light_sleep_start();
  for (gpio_num_t pin : BUTTON_PINS) gpio_wakeup_disable(pin);
  return esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO;
}

void sleepWhileOff() {
  // A firmware on probation has to stay reachable for the Mac to confirm it.
  while (displayOff && haveTime && !firmwarePending && mode == DESK) {
    uint32_t day, seconds;
    localNow(day, seconds);
    bool morning = day != offDay && seconds >= ON_HOUR * 3600UL && seconds < OFF_HOUR * 3600UL;
    if (morning && millis() - awakeSince < MAC_WAIT_MS) return; // the Mac may still turn up
    uint32_t untilOn = (seconds < ON_HOUR * 3600UL ? 0 : 86400UL) + ON_HOUR * 3600UL - seconds + 1;
    if (lightSleep(morning ? MAC_CHECK_SECONDS : untilOn)) {
      displayOff = false;
      lastLeft = lastMiddle = lastRight = LOW; // the press that woke us does nothing else
      connectWifi();
      return;
    }
    awakeSince = millis();
    if (!connectWifi(true)) awakeSince -= MAC_WAIT_MS; // no network here: straight back to sleep
  }
}

void setup() {
  // 80 MHz is the slowest clock Wi-Fi works at and plenty for this; it saves some
  // 20 mA against the default 240 MHz.
  setCpuFrequencyMhz(80);
  Serial.begin(115200);

  // A floating buzzer pin makes the buzzer whine.
  pinMode(PIN_BUZZER, INPUT_PULLDOWN);
  pinMode(PIN_BUTTON_LEFT, INPUT_PULLUP);
  pinMode(PIN_BUTTON_MIDDLE, INPUT_PULLUP);
  pinMode(PIN_BUTTON_RIGHT, INPUT_PULLUP);
  pinMode(PIN_BATTERY, INPUT);
  pinMode(PIN_LIGHT, INPUT);
  Wire.begin(); // SDA 21, SCL 22

  FastLED.addLeds<NEOPIXEL, PIN_LED_MATRIX>(leds, MATRIX_WIDTH * MATRIX_HEIGHT);
  matrix.begin();
  matrix.setTextWrap(false);
  preferences.begin("desk");
  brightnessStep = min<uint8_t>(preferences.getUChar("step", brightnessStep), BRIGHTNESS_STEP_COUNT - 1);
  autoBrightness = preferences.getBool("auto", false);
  // Cap the LED current: full white at 100% would draw far more than USB gives.
  FastLED.setMaxPowerInVoltsAndMilliamps(5, 1200);
  applyBrightness();

  startProbation();
  firmwareMd5 = ESP.getSketchMD5();
  connectWifi();

  server.on("/state", HTTP_GET, handleState);
  server.on("/data", HTTP_POST, handleData);
  server.on("/pr", HTTP_POST, handlePr);
  server.on("/result", HTTP_POST, handleResult);
  server.on("/ping", HTTP_POST, handlePing);
  server.on("/rollback", HTTP_POST, handleRollback);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.begin();
  serverRunning = true;
}

void loop() {
  static unsigned long offlineSince = 0;
  if (WiFi.status() == WL_CONNECTED) {
    offlineSince = 0;
  } else if (offlineSince == 0) {
    offlineSince = millis();
  } else if (millis() - offlineSince > WIFI_LOST_MS) {
    offlineSince = 0;
    connectWifi();
  }

  server.handleClient();
  checkRollbackButtons();
  handleButtons();
  checkSchedule();
  sleepWhileOff();

  static unsigned long lastSensors = 0;
  if (lastSensors == 0 || millis() - lastSensors >= SENSOR_INTERVAL_MS) {
    lastSensors = millis();
    readSensors();
  }

  static unsigned long lastDraw = 0;
  if (millis() - lastDraw >= 50) {
    lastDraw = millis();
    draw();
  }
  delay(5); // let the CPU idle instead of spinning; buttons and HTTP don't notice 5 ms
}
