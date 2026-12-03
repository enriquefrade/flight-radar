// Shows the last 3 aircraft that passed near a location on the Waveshare
// ESP32-S3-RLCD-4.2 (400 x 300). On the board, net.cpp joins Wi-Fi and fetches the flights
// itself (settings at http://flights.local/). Flights can also arrive over serial, from
// bridge/bridge.py with the emulator or for testing.
//
// Serial lines (fields separated by '|'):
//   info <place>|<radius km>|<source>   header
//   msg <text>                          footer: an error or status; empty clears it
//   addr <url>                          settings address: KEY shows it for a while, KEY again hides it
//   weather <city>|<now C>|<today>|<min C>|<max C>   footer when there is no message
//   begin                               start of a poll: nothing is near until reported
//   pass <flight fields>                flight came within the radius: goes on top of the list
//   upd <flight fields>                 flight still near: updates it if it is in the list
//   end                                 end of a poll: redraw
//   clear                               empty the list
//   list                                print the list
//   colors light|dark                   dark text on light (default), or light on dark
//   battery [percent]                   print the battery reading; with a percent, show that
//                                       (for the emulator: the board reads its own battery)
//   room [<temp C>|<humidity %>]        print the room reading; with values, show those
//                                       (for the emulator: the board reads its SHTC3 sensor)
// Flight fields: id|flight|type|from|to|altitude ft|speed kt|distance km|HH:MM
//
// An airplane wanders along the header, between the radius and the source: it flies random
// distances, hovers now and then, and sometimes turns back.

#include <Arduino.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <waveshare_rlcd.h>
#include "display/ST7305_U8g2.h"

#if defined(ESP_PLATFORM)  // the real board, not the emulator
#include <Wire.h>
#include <esp_random.h>
#include "net.h"
#endif

namespace {

// Display pins, as in the synth firmware (same board).
ST7305_U8g2 g_lcd(11, 12, 5, 40, 41);
U8G2 *g_u8g2 = nullptr;

constexpr int kPinKey = 18;  // KEY button, low when pressed
constexpr int kPinBattery = 4;  // BAT_ADC: battery voltage through a 200k / 100k divider
constexpr int kBatteryDivider = 3;
constexpr uint32_t kBatteryMs = 10000;  // also how often the room sensor is read
constexpr int kPinSda = 13, kPinScl = 14;  // shared I2C bus
constexpr uint8_t kShtc3 = 0x70;            // temperature and humidity sensor
constexpr uint32_t kAddrShowMs = 15000;
constexpr uint32_t kStepMs = 200;  // plane animation step
constexpr int kMaxFlights = 3;
constexpr int kFields = 9;

struct Flight {
  char id[16], name[12], type[8], from[6], to[6], time[6];
  int altFt, speedKt;
  float closestKm;
  bool near;
};

Flight g_flights[kMaxFlights];  // newest first
int g_count = 0;
char g_place[32] = "Flights";
char g_radius[8] = "";
char g_source[8] = "";
char g_msg[64] = "Waiting for the bridge";
char g_addr[64] = "";
char g_weather[80] = "";
uint32_t g_addrUntil = 0;  // millis() until which the address is shown
uint32_t g_step = 0;       // animation step, millis() / kStepMs
int g_batteryPct = -1;     // -1: no battery, nothing shown
int g_batteryMv = 0;       // smoothed battery voltage
float g_roomC = NAN;       // room temperature; NaN: no reading, nothing shown
int g_roomRh = 0;          // room relative humidity, %
bool g_dark = false;  // light text on a dark background

template <size_t N>
void copy(char (&dst)[N], const char *src) {
  snprintf(dst, N, "%s", src);
}

// Splits s in place at '|'. Returns the number of fields.
int split(char *s, char **out, int max) {
  int n = 0;
  while (n < max) {
    out[n++] = s;
    s = strchr(s, '|');
    if (!s) break;
    *s++ = '\0';
  }
  return n;
}

// An airplane facing right, two frames: the light on the tail blinks. '#' is ink.
constexpr int kPlaneW = 24, kPlaneH = 9;
const char *const kPlane[2][kPlaneH] = {{
    "#                       ",
    "##                      ",
    "###                     ",
    "#####################   ",
    "####.#.#.#.#.#.#.#####  ",
    " ###################### ",
    "   ########   #######   ",
    "         #####          ",
    "          ###           "}, {
    "                        ",
    "##                      ",
    "###                     ",
    "#####################   ",
    "####.#.#.#.#.#.#.#####  ",
    " ###################### ",
    "   ########   #######   ",
    "         #####          ",
    "          ###           "}};

struct Plane {
  int x = 0;          // pixels from the start of the gap
  int dir = 1;        // 1: flying right, -1: flying left
  int walk = 30;      // steps left in this leg
  int rest = 0;       // steps left hovering
  uint32_t legs = 0;  // frame counter (tail light)
};
Plane g_plane;
int g_planeSpan = 0;  // room to fly, set by draw()
uint32_t g_rand = 1;  // xorshift state, seeded in setup()

uint32_t randomBelow(uint32_t n) {
  g_rand ^= g_rand << 13;
  g_rand ^= g_rand >> 17;
  g_rand ^= g_rand << 5;
  return g_rand % n;
}

// One animation step. Returns whether the plane changed.
bool movePlane() {
  Plane &m = g_plane;
  if (g_planeSpan < 4) return false;
  if (m.rest > 0) {
    m.rest--;
    return false;
  }
  if (m.walk <= 0) {  // end of a leg: maybe hover, maybe turn back, then fly a random distance
    if (randomBelow(100) < 50) m.rest = 5 + randomBelow(21);  // 1 to 5 seconds
    if (randomBelow(100) < 40) m.dir = -m.dir;
    m.walk = 6 + randomBelow(g_planeSpan);
    if (m.rest > 0) return true;  // shows the turn, if any
  }
  if (m.x + m.dir < 0 || m.x + m.dir > g_planeSpan) m.dir = -m.dir;  // turns at the ends
  m.x += m.dir;
  m.walk--;
  m.legs++;
  return true;
}

// Draws the plane in the gap between x0 and x1 on the header, facing where it flies.
void drawPlane(U8G2 *u, int x0, int x1) {
  g_planeSpan = x1 - x0 - kPlaneW;
  if (g_planeSpan < 4) return;
  const int x = x0 + (g_plane.x < g_planeSpan ? g_plane.x : g_planeSpan);
  const char *const *rows = kPlane[g_plane.legs / 2 % 2];
  for (int r = 0; r < kPlaneH; r++)
    for (int c = 0; rows[r][c]; c++)
      if (rows[r][c] == '#')
        u->drawPixel(g_plane.dir > 0 ? x + c : x + kPlaneW - 1 - c, 19 - kPlaneH + r);
}

#if defined(ESP_PLATFORM)
// Rough charge of a lithium-ion cell from its resting voltage. Reads high while charging.
int batteryPercent(int mv) {
  static const int kCurve[][2] = {{4200, 100}, {4100, 90}, {4000, 80}, {3900, 65}, {3800, 45},
                                  {3750, 30}, {3700, 15}, {3600, 5}, {3300, 0}};
  if (mv >= kCurve[0][0]) return 100;
  for (size_t i = 1; i < sizeof(kCurve) / sizeof(kCurve[0]); i++)
    if (mv >= kCurve[i][0])
      return kCurve[i][1] + (mv - kCurve[i][0]) * (kCurve[i - 1][1] - kCurve[i][1]) /
                                (kCurve[i - 1][0] - kCurve[i][0]);
  return 0;
}

// Reads the battery. Returns whether the shown percentage changed.
bool readBattery() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(kPinBattery);
  const int mv = (int)(sum / 16) * kBatteryDivider;
  g_batteryMv = g_batteryMv ? (g_batteryMv * 3 + mv) / 4 : mv;  // smooths out ADC noise
  const int pct = g_batteryMv < 2500 ? -1 : batteryPercent(g_batteryMv);  // below: no battery
  if (pct == g_batteryPct) return false;
  g_batteryPct = pct;
  return true;
}
#endif

#if defined(ESP_PLATFORM)
bool shtc3Command(uint16_t command) {
  Wire.beginTransmission(kShtc3);
  Wire.write(command >> 8);
  Wire.write(command & 0xFF);
  return Wire.endTransmission() == 0;
}

// CRC-8 of the SHTC3 (polynomial 0x31, start 0xFF).
uint8_t shtc3Crc(const uint8_t *data) {
  uint8_t crc = 0xFF;
  for (int i = 0; i < 2; i++) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; bit++) crc = crc & 0x80 ? (crc << 1) ^ 0x31 : crc << 1;
  }
  return crc;
}

// Reads the room temperature and humidity. Returns whether the shown values changed.
bool readRoom() {
  static bool started = false;
  if (!started) {
    Wire.begin(kPinSda, kPinScl);
    started = true;
  }
  float c = NAN;
  int rh = 0;
  uint8_t d[6];
  if (shtc3Command(0x3517)) {  // wake up
    delayMicroseconds(300);
    if (shtc3Command(0x7866) && (delay(15), Wire.requestFrom(kShtc3, (uint8_t)6) == 6)) {
      for (uint8_t &b : d) b = Wire.read();
      if (shtc3Crc(d) == d[2] && shtc3Crc(d + 3) == d[5]) {
        c = -45 + 175 * ((d[0] << 8) | d[1]) / 65536.0f;
        rh = (int)lroundf(100 * ((d[3] << 8) | d[4]) / 65536.0f);
      }
    }
    shtc3Command(0xB098);  // sleep
  }
  c = roundf(c * 10) / 10;  // as shown
  if ((isnan(c) && isnan(g_roomC)) || (c == g_roomC && rh == g_roomRh)) return false;
  g_roomC = c;
  g_roomRh = rh;
  return true;
}
#endif

// Room temperature and humidity with a house icon, ending at right. Returns its left edge.
int drawRoom(U8G2 *u, int right) {
  if (isnan(g_roomC)) return right;
  char text[24];
  snprintf(text, sizeof(text), "%.1f\xb0" "C %d%%", (double)g_roomC, g_roomRh);
  const int x = right - u->getStrWidth(text);
  u->drawStr(x, 292, text);
  const int hx = x - 13, hy = 282;  // house: roof and walls, 9 x 10
  u->drawLine(hx, hy + 4, hx + 4, hy);
  u->drawLine(hx + 4, hy, hx + 8, hy + 4);
  u->drawFrame(hx + 1, hy + 4, 7, 6);
  return hx;
}

// Battery icon and percentage at the right of the footer. Returns its left edge.
int drawBattery(U8G2 *u) {
  if (g_batteryPct < 0) return 400;
  char text[8];
  snprintf(text, sizeof(text), "%d%%", g_batteryPct);
  const int textX = 392 - u->getStrWidth(text);
  u->drawStr(textX, 292, text);
  const int x = textX - 24, y = 283;
  u->drawFrame(x, y, 18, 9);
  u->drawBox(x + 18, y + 2, 2, 5);
  u->drawBox(x + 2, y + 2, (g_batteryPct * 14 + 50) / 100, 5);
  return x;
}

void draw() {
  U8G2 *u = g_u8g2;
  u->clearBuffer();
  u->setDrawColor(1);

  u->setFont(u8g2_font_6x13_tf);
  char text[80];
  if (g_radius[0]) snprintf(text, sizeof(text), "%s  within %s km", g_place, g_radius);
  else snprintf(text, sizeof(text), "%s", g_place);
  u->drawStr(8, 14, text);
  const int sourceX = 392 - u->getStrWidth(g_source);
  u->drawStr(sourceX, 14, g_source);
  drawPlane(u, 8 + u->getStrWidth(text) + 8, sourceX - 8);
  u->drawHLine(0, 20, 400);

  for (int i = 0; i < g_count; i++) {
    const Flight &f = g_flights[i];
    const int y = 24 + i * 84;
    u->drawFrame(4, y, 392, 80);

    u->setFont(u8g2_font_helvB18_tf);
    u->drawStr(14, y + 27, f.name);
    snprintf(text, sizeof(text), "%s > %s", f.from, f.to);
    u->drawStr(150, y + 27, text);

    u->setFont(u8g2_font_6x13_tf);
    u->drawStr(386 - u->getStrWidth(f.time), y + 22, f.time);
    snprintf(text, sizeof(text), "%s   %d ft   %d kt", f.type, f.altFt, f.speedKt);
    u->drawStr(14, y + 48, text);
    snprintf(text, sizeof(text), "closest %.1f km", (double)f.closestKm);
    u->drawStr(14, y + 68, text);

    if (f.near) {
      u->drawBox(318, y + 50, 68, 20);
      u->setDrawColor(0);
      u->drawStr(330, y + 64, "NEARBY");
      u->setDrawColor(1);
    }
  }
  if (g_count == 0) {
    u->setFont(u8g2_font_helvB18_tf);
    const char *s = "No flights yet";
    u->drawStr((400 - u->getStrWidth(s)) / 2, 150, s);
  }

  u->setFont(u8g2_font_6x13_tf);
  // Footer: room and battery at the right; the text at the left is cut short before them.
  const int right = drawRoom(u, drawBattery(u) - 10);
  u->setClipWindow(0, 270, right - 8, 300);
  if (millis() < g_addrUntil && g_addr[0]) {
    snprintf(text, sizeof(text), "Settings: %s", g_addr);
    u->drawStr(8, 292, text);
  } else u->drawStr(8, 292, g_msg[0] ? g_msg : g_weather);
  u->setMaxClipWindow();
  if (g_dark) {  // invert the finished picture, so every element keeps its contrast
    uint8_t *buf = u->getBufferPtr();
    const size_t n = 8u * u->getBufferTileWidth() * u->getBufferTileHeight();
    for (size_t i = 0; i < n; i++) buf[i] = ~buf[i];
  }
  u->sendBuffer();
}

// addNew: put an unknown flight on top, dropping the oldest. Otherwise ignore it.
void report(char *args, bool addNew) {
  char *f[kFields];
  if (split(args, f, kFields) != kFields) {
    Serial.println("ERR flight needs 9 fields");
    return;
  }
  const float km = (float)atof(f[7]);
  int i = 0;
  while (i < g_count && strcmp(g_flights[i].id, f[0]) != 0) i++;
  if (i == g_count) {
    if (!addNew) return;
    if (g_count < kMaxFlights) g_count++;
    for (i = g_count - 1; i > 0; i--) g_flights[i] = g_flights[i - 1];
    copy(g_flights[0].id, f[0]);
    copy(g_flights[0].time, f[8]);
    g_flights[0].closestKm = km;
  }
  Flight &t = g_flights[i];
  copy(t.name, f[1]);
  copy(t.type, f[2]);
  copy(t.from, f[3]);
  copy(t.to, f[4]);
  t.altFt = atoi(f[5]);
  t.speedKt = atoi(f[6]);
  if (km < t.closestKm) t.closestKm = km;
  t.near = true;
}

void handle(char *line) {
  char *args = strchr(line, ' ');
  if (args) *args++ = '\0';
  else args = line + strlen(line);

  if (!strcmp(line, "pass")) report(args, true);
  else if (!strcmp(line, "upd")) report(args, false);
  else if (!strcmp(line, "begin")) {
    for (int i = 0; i < g_count; i++) g_flights[i].near = false;
  } else if (!strcmp(line, "end")) draw();
  else if (!strcmp(line, "clear")) { g_count = 0; draw(); }
  else if (!strcmp(line, "msg")) { copy(g_msg, args); draw(); }
  else if (!strcmp(line, "addr")) { copy(g_addr, args); }
  else if (!strcmp(line, "weather")) {
    char *f[5];
    if (split(args, f, 5) != 5) { Serial.println("ERR weather needs 5 fields"); return; }
    snprintf(g_weather, sizeof(g_weather), "%s  %s\xb0" "C   today %s, %s-%s\xb0" "C", f[0], f[1], f[2],
             f[3], f[4]);
    draw();
  }
  else if (!strcmp(line, "battery")) {
    if (!*args) {
      Serial.printf("battery %dmV %d%%\n", g_batteryMv, g_batteryPct);
      return;
    }
    char *end;
    const long pct = strtol(args, &end, 10);
    if (*end || pct < 0 || pct > 100) { Serial.println("ERR battery needs 0 to 100"); return; }
    g_batteryPct = (int)pct;
    draw();
  }
  else if (!strcmp(line, "room")) {
    if (!*args) {
      Serial.printf("room %.1fC %d%%\n", (double)g_roomC, g_roomRh);
      return;
    }
    char *f[2], *end1, *end2;
    const bool two = split(args, f, 2) == 2;
    const float c = two ? strtof(f[0], &end1) : NAN;
    const long rh = two ? strtol(f[1], &end2, 10) : -1;
    if (!two || *end1 || *end2 || !(c > -60 && c < 100) || rh < 0 || rh > 100) {
      Serial.println("ERR room needs <temp C>|<humidity 0 to 100>");
      return;
    }
    g_roomC = c;
    g_roomRh = (int)rh;
    draw();
  }
  else if (!strcmp(line, "colors")) {
    const bool dark = !strcmp(args, "dark");
    if (!dark && strcmp(args, "light")) { Serial.println("ERR colors needs light or dark"); return; }
    if (dark != g_dark) { g_dark = dark; draw(); }
  }
  else if (!strcmp(line, "info")) {
    char *f[3];
    if (split(args, f, 3) != 3) { Serial.println("ERR info needs 3 fields"); return; }
    copy(g_place, f[0]);
    copy(g_radius, f[1]);
    copy(g_source, f[2]);
    draw();
  } else if (!strcmp(line, "list")) {
    for (int i = 0; i < g_count; i++) {
      const Flight &f = g_flights[i];
      Serial.printf("%d %s %s %s>%s %dft %dkt %.1fkm %s %s\n", i + 1, f.name, f.type, f.from, f.to,
                    f.altFt, f.speedKt, (double)f.closestKm, f.time, f.near ? "near" : "gone");
    }
    Serial.printf("count=%d\n", g_count);
  } else if (line[0]) Serial.println("ERR unknown command");
}

}  // namespace

void setup() {
  Serial.begin(115200);
  g_lcd.begin(0, U8G2_R1);
  g_u8g2 = g_lcd.getU8g2();
  pinMode(kPinKey, INPUT_PULLUP);
#if defined(ESP_PLATFORM)
  g_rand = esp_random();
#else
  g_rand = (uint32_t)time(nullptr);
#endif
  if (g_rand == 0) g_rand = 1;
#if defined(ESP_PLATFORM)
  readBattery();
  readRoom();
  draw();
#endif
  draw();
#if defined(ESP_PLATFORM)
  netBegin();
#endif
}

void loop() {
  static char line[256];
  static size_t len = 0;
  static bool tooLong = false;
  while (Serial.available() > 0) {
    const int c = Serial.read();
    if (c == '\n' || c == '\r') {
      line[len] = '\0';
      if (!tooLong) handle(line);
      len = 0;
      tooLong = false;
    } else if (len < sizeof(line) - 1) line[len++] = (char)c;
    else tooLong = true;
  }
#if defined(ESP_PLATFORM)
  netLoop(handle);
#endif

  static bool wasDown = false;
  const bool down = digitalRead(kPinKey) == LOW;
  if (down && !wasDown) {  // KEY toggles the settings address in the footer
    g_addrUntil = millis() < g_addrUntil ? 0 : millis() + kAddrShowMs;
    draw();
  }
  wasDown = down;

#if defined(ESP_PLATFORM)
  static uint32_t lastBattery = 0;
  if (millis() - lastBattery >= kBatteryMs) {
    lastBattery = millis();
    const bool battery = readBattery();
    if (readRoom() || battery) draw();
  }
#endif

  const uint32_t step = millis() / kStepMs;
  if (step != g_step) {
    g_step = step;
    const bool hideAddr = g_addrUntil && millis() >= g_addrUntil;
    if (hideAddr) g_addrUntil = 0;
    if (movePlane() || hideAddr) draw();  // no redraw while the plane hovers
  }
  delay(5);
}
