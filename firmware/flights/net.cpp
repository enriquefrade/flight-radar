// Wi-Fi, settings page and fetching on the board: adsb.fi positions, adsbdb routes, and today's
// weather where the board's public IP address is (ipapi.co, Open-Meteo).
// Produces the same lines as bridge/bridge.py sends over serial, so the display code is shared.

#include "net.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "settings_page.h"


// Root certificates built into the ESP32 core, to check the APIs' HTTPS certificates.
extern const uint8_t kCertBundle[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t kCertBundleEnd[] asm("_binary_x509_crt_bundle_end");

namespace {

constexpr char kHostname[] = "flights";  // http://flights.local/
constexpr char kWifiFile[] = "/wifi.json";  // copied to the board by make flash
constexpr char kTimeZone[] = "CET-1CEST,M3.5.0,M10.5.0/3";  // Amsterdam
constexpr char kAdsbfiUrl[] = "https://opendata.adsb.fi/api/v3/lat/%.4f/lon/%.4f/dist/%d";
constexpr char kAdsbdbUrl[] = "https://api.adsbdb.com/v0/callsign/";
constexpr char kIpapiUrl[] = "https://ipapi.co/json/";
constexpr char kOpenMeteoUrl[] =
    "https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f&timezone=auto"
    "&forecast_days=1&current=temperature_2m&daily=weather_code,temperature_2m_max,temperature_2m_min";
constexpr uint32_t kWeatherMs = 30 * 60 * 1000, kWeatherRetryMs = 5 * 60 * 1000;
constexpr uint32_t kLocateMs = 6 * 3600 * 1000;
constexpr double kKmPerNm = 1.852;
constexpr int kRouteLookupsPerPoll = 10;
constexpr size_t kMaxRoutes = 300;

struct Settings {
  char place[25] = "Home";
  double lat = NAN, lon = NAN, radiusKm = 10;
  int pollS = 60;
  bool dark = false;
};

struct Row {
  std::string id, flight, reg, type, from = "?", to = "?";
  int altFt, speedKt;
  double km;
};

String g_wifiSsid;                  // from kWifiFile; set before the fetch task starts
String g_wifiError;                 // why Wi-Fi is not configured, or empty
Settings g_settings;                // guarded by g_lock
uint32_t g_generation = 0;          // guarded by g_lock; changes on every save
std::vector<std::string> g_lines;   // guarded by g_lock; waiting for the display
SemaphoreHandle_t g_lock;
TaskHandle_t g_fetchTask = nullptr;
WebServer g_server(80);
Preferences g_prefs;

class Locked {
 public:
  Locked() { xSemaphoreTake(g_lock, portMAX_DELAY); }
  ~Locked() { xSemaphoreGive(g_lock); }
};

void push(std::initializer_list<std::string> lines) {
  Locked l;
  g_lines.insert(g_lines.end(), lines);
}

std::string settingsUrl() { return "http://" + std::string(WiFi.localIP().toString().c_str()) + "/"; }

// Plain ASCII without the '|' separator or control characters, at most max characters.
std::string clean(const char *s, const char *fallback, size_t max) {
  std::string out;
  for (; s && *s; s++)
    if (*s >= 32 && *s < 127 && *s != '|') out += *s;
  const size_t a = out.find_first_not_of(' ');
  out = a == std::string::npos ? "" : out.substr(a, out.find_last_not_of(' ') - a + 1);
  return (out.empty() ? std::string(fallback) : out).substr(0, max);
}

double distanceKm(double lat1, double lon1, double lat2, double lon2) {
  const double p1 = radians(lat1), p2 = radians(lat2);
  const double a = pow(sin((p2 - p1) / 2), 2) +
                   cos(p1) * cos(p2) * pow(sin(radians(lon2 - lon1) / 2), 2);
  return 2 * 6371.0 * asin(sqrt(std::min(1.0, a)));
}

// HTTP status, or negative when there is no answer or the JSON is bad. 200 fills doc.
int getJson(const String &url, JsonDocument &doc, JsonDocument &filter, int *retryAfterS) {
  static const char *keep[] = {"Retry-After"};
  // A new client each time: in ESP32 core 3.3.1, closing a connection also drops the
  // certificate bundle, so a reused client fails its next HTTPS request.
  NetworkClientSecure tls;
  tls.setCACertBundle(kCertBundle, kCertBundleEnd - kCertBundle);
  HTTPClient http;
  http.setTimeout(10000);
  http.setUserAgent("esp32-client/1.0");
  if (!http.begin(tls, url)) return -1;
  http.addHeader("Accept", "application/json");
  http.collectHeaders(keep, 1);
  int code = http.GET();
  if (code == 200) {
    // Read the whole body first: parsing straight from the stream sometimes timed out.
    const String body = http.getString();
    const DeserializationError err =
        deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (err) {
      Serial.printf("GET %s: bad JSON (%s, %u bytes)\n", url.c_str(), err.c_str(), body.length());
      code = -2;
    }
  }
  if (retryAfterS) *retryAfterS = http.header("Retry-After").toInt();
  if (code != 200) {  // shown on the USB serial port, for diagnosis
    char reason[80] = "";
    tls.lastError(reason, sizeof(reason));
    Serial.printf("GET %s: %d %s\n", url.c_str(), code, code < 0 ? reason : "");
  }
  http.end();
  return code;
}

bool fetchFlights(const Settings &s, std::vector<Row> &rows, std::string &error, int &retryS) {
  char url[96];
  snprintf(url, sizeof(url), kAdsbfiUrl, s.lat, s.lon, (int)ceil(s.radiusKm / kKmPerNm));
  JsonDocument filter, doc;
  for (const char *key : {"hex", "flight", "r", "t", "alt_baro", "alt_geom", "gs", "lat", "lon"})
    filter["ac"][0][key] = true;
  const int code = getJson(url, doc, filter, &retryS);
  if (code != 200) {
    error = code == 429 ? "API rate limit reached"
            : code < 0  ? "Cannot reach adsb.fi"
                        : "API error HTTP " + std::to_string(code);
    return false;
  }
  JsonArray aircraft = doc["ac"];
  if (aircraft.isNull()) {
    error = "Unexpected API response";
    return false;
  }
  for (JsonObject a : aircraft) {
    if (!a["lat"].is<double>() || !a["lon"].is<double>() || !a["hex"].is<const char *>()) continue;
    JsonVariant alt = a["alt_baro"].isNull() ? a["alt_geom"] : a["alt_baro"];
    Row r;
    r.altFt = alt.is<const char *>() ? 0 : alt.as<int>();  // "ground"
    r.speedKt = a["gs"].as<int>();
    r.km = distanceKm(s.lat, s.lon, a["lat"], a["lon"]);
    if (r.altFt <= 0 || r.km > s.radiusKm) continue;
    r.flight = clean(a["flight"].as<const char *>(), "", 11);
    r.reg = clean(a["r"].as<const char *>(), "", 11);
    r.type = clean(a["t"].as<const char *>(), "-", 7);
    // The callsign keeps an aircraft's later flights apart.
    r.id = clean(a["hex"].as<const char *>(), "", 6) + "-" + r.flight.substr(0, 8);
    rows.push_back(r);
  }
  return true;
}

// callsign -> (origin, destination); empty when adsbdb does not know it. In memory only.
std::map<std::string, std::pair<std::string, std::string>> g_routes;

// Nearest first, a few lookups per poll. Failed lookups are tried again next poll.
void addRoutes(std::vector<Row> &rows) {
  std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.km < b.km; });
  int budget = kRouteLookupsPerPoll;
  for (Row &r : rows) {
    if (r.flight.empty() || !std::all_of(r.flight.begin(), r.flight.end(), [](char c) { return isalnum((unsigned char)c) != 0; })) continue;
    auto it = g_routes.find(r.flight);
    if (it == g_routes.end()) {
      if (budget == 0) continue;
      budget--;
      JsonDocument filter, doc;
      for (const char *end : {"origin", "destination"})
        for (const char *key : {"iata_code", "icao_code"})
          filter["response"]["flightroute"][end][key] = true;
      const int code = getJson(String(kAdsbdbUrl) + r.flight.c_str(), doc, filter, nullptr);
      std::pair<std::string, std::string> route;
      if (code == 200) {
        JsonObject fr = doc["response"]["flightroute"];
        auto code = [&](const char *end) {
          const char *c = fr[end]["iata_code"] | "";
          return *c ? c : fr[end]["icao_code"] | "";
        };
        const char *from = code("origin"), *to = code("destination");
        if (*from && *to) route = {clean(from, "?", 5), clean(to, "?", 5)};
      } else if (code < 400 || code >= 500 || code == 429) {
        budget = 0;  // adsbdb unavailable or limiting: cached routes only this poll
        continue;
      }  // other 4xx: unknown callsign
      if (g_routes.size() >= kMaxRoutes) g_routes.clear();
      it = g_routes.emplace(r.flight, route).first;
    }
    if (!it->second.first.empty()) {
      r.from = it->second.first;
      r.to = it->second.second;
    }
  }
}

// Same rules as Tracker.poll_lines in bridge/flights.py.
std::vector<std::string> pollLines(std::vector<Row> &rows, std::set<std::string> &near) {
  std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.km > b.km; });
  char stamp[6] = "--:--";
  const time_t now = time(nullptr);
  struct tm local;
  if (now > 1700000000 && localtime_r(&now, &local)) strftime(stamp, sizeof(stamp), "%H:%M", &local);

  std::vector<std::string> lines = {"begin"};
  std::set<std::string> found;
  char line[160];
  for (const Row &r : rows) {
    const char *name = !r.flight.empty() ? r.flight.c_str() : !r.reg.empty() ? r.reg.c_str() : "-";
    snprintf(line, sizeof(line), "%s %s|%s|%s|%s|%s|%d|%d|%.1f|%s",
             near.count(r.id) ? "upd" : "pass", r.id.c_str(), name, r.type.c_str(), r.from.c_str(),
             r.to.c_str(), r.altFt, r.speedKt, r.km, stamp);
    lines.push_back(line);
    found.insert(r.id);
  }
  near = found;
  lines.push_back("end");
  return lines;
}

struct Place {
  std::string city;
  double lat = NAN, lon = NAN;
};

bool locateIp(Place &place) {
  JsonDocument filter, doc;
  for (const char *key : {"city", "latitude", "longitude"}) filter[key] = true;
  if (getJson(kIpapiUrl, doc, filter, nullptr) != 200) return false;
  if (!doc["latitude"].is<double>() || !doc["longitude"].is<double>()) return false;
  place.city = clean(doc["city"].as<const char *>(), "Here", 20);
  place.lat = doc["latitude"];
  place.lon = doc["longitude"];
  return true;
}

// WMO weather codes, as used by Open-Meteo (same table as bridge/flights.py).
const char *describeWeather(int code) {
  static const struct { int from; const char *text; } kTable[] = {
      {95, "thunderstorm"}, {85, "snow showers"}, {80, "showers"}, {71, "snow"},
      {66, "freezing rain"}, {61, "rain"}, {56, "freezing drizzle"}, {51, "drizzle"},
      {45, "fog"}, {3, "overcast"}, {2, "partly cloudy"}, {1, "mostly clear"}};
  for (const auto &w : kTable)
    if (code >= w.from) return w.text;
  return "clear";
}

// Today's weather as a display line, or empty.
std::string weatherLine(const Place &place) {
  char url[256];
  snprintf(url, sizeof(url), kOpenMeteoUrl, place.lat, place.lon);
  JsonDocument filter, doc;
  filter["current"]["temperature_2m"] = true;
  for (const char *key : {"weather_code", "temperature_2m_max", "temperature_2m_min"})
    filter["daily"][key] = true;
  if (getJson(url, doc, filter, nullptr) != 200) return "";
  JsonVariant now = doc["current"]["temperature_2m"], code = doc["daily"]["weather_code"][0],
              lo = doc["daily"]["temperature_2m_min"][0], hi = doc["daily"]["temperature_2m_max"][0];
  if (!now.is<double>() || !code.is<int>() || !lo.is<double>() || !hi.is<double>()) return "";
  char line[96];
  snprintf(line, sizeof(line), "weather %s|%ld|%s|%ld|%ld", place.city.c_str(),
           lround(now.as<double>()), describeWeather(code.as<int>()), lround(lo.as<double>()),
           lround(hi.as<double>()));
  return line;
}

// Refreshes the weather when it is due. Called from the fetch task only.
void updateWeather() {
  static Place place;
  static uint32_t located = 0, next = 0;
  static bool due = true;
  if (!due && (int32_t)(millis() - next) < 0) return;
  if (isnan(place.lat) || millis() - located > kLocateMs) {
    Place found;
    if (locateIp(found)) {
      place = found;
      located = millis();
    }
  }
  const std::string line = isnan(place.lat) ? "" : weatherLine(place);
  if (!line.empty()) push({line});
  Serial.printf("%s\n", line.empty() ? "weather: not available, retrying in 5 minutes" : line.c_str());
  due = false;
  next = millis() + (line.empty() ? kWeatherRetryMs : kWeatherMs);
}

void fetchTask(void *) {
  std::set<std::string> near;
  double area[3] = {NAN, NAN, NAN};
  char text[96];
  for (;;) {
    Settings s;
    uint32_t generation;
    {
      Locked l;
      s = g_settings;
      generation = g_generation;
    }
    int waitS = s.pollS;
    const double now[3] = {s.lat, s.lon, s.radiusKm};
    if (memcmp(now, area, sizeof(area)) != 0) {  // compares bits, so an unset (NaN) area matches
      memcpy(area, now, sizeof(area));
      near.clear();
      push({"clear"});
    }
    snprintf(text, sizeof(text), "info %s|%g|adsb.fi", s.place, s.radiusKm);
    push({s.dark ? "colors dark" : "colors light", text});

    if (WiFi.status() == WL_CONNECTED) updateWeather();
    if (g_wifiError.length()) {
      push({std::string("msg ") + g_wifiError.c_str()});
      waitS = 3600;
    } else if (WiFi.status() != WL_CONNECTED) {
      push({std::string("msg Connecting to Wi-Fi ") + g_wifiSsid.c_str()});
      waitS = 5;
    } else if (isnan(s.lat) || isnan(s.lon)) {
      push({"addr " + settingsUrl(), "msg Set location: press KEY for the address"});
      waitS = 3600;  // woken by a save
    } else {
      std::vector<Row> rows;
      std::string error;
      int retryS = 0;
      if (!fetchFlights(s, rows, error, retryS)) {
        push({"begin", "msg " + error, "end"});
        waitS = std::max(waitS, retryS);
      } else {
        addRoutes(rows);
        Serial.printf("poll: %u flights, %u routes known, free heap %u\n", (unsigned)rows.size(),
                      (unsigned)g_routes.size(), (unsigned)ESP.getFreeHeap());
        std::vector<std::string> lines = pollLines(rows, near);
        lines.push_back("addr " + settingsUrl());
        lines.push_back("msg");
        Locked l;
        if (generation == g_generation)  // settings changed meanwhile: drop stale rows
          g_lines.insert(g_lines.end(), lines.begin(), lines.end());
      }
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitS * 1000));
  }
}

void loadSettings() {
  g_prefs.begin("flights", false);
  snprintf(g_settings.place, sizeof(g_settings.place), "%s",
           g_prefs.getString("place", "Home").c_str());
  g_settings.lat = g_prefs.getDouble("lat", NAN);
  g_settings.lon = g_prefs.getDouble("lon", NAN);
  g_settings.radiusKm = g_prefs.getDouble("radius_km", 10);
  g_settings.pollS = g_prefs.getInt("poll_s", 60);
  g_settings.dark = g_prefs.getBool("dark", false);
}

// Only IP addresses and local names, so a web site cannot reach this page by DNS rebinding.
bool allowedHost() {
  String host = g_server.hostHeader();
  const int colon = host.indexOf(':');
  if (colon >= 0) host = host.substring(0, colon);
  host.toLowerCase();
  IPAddress ip;
  return host == "localhost" || host.endsWith(".local") || ip.fromString(host);
}

bool number(JsonVariant v, double lo, double hi, double &out) {
  if (v.is<double>()) out = v.as<double>();
  else if (v.is<const char *>()) {
    char *end;
    out = strtod(v.as<const char *>(), &end);
    if (end == v.as<const char *>() || *end) return false;
  } else return false;
  return isfinite(out) && out >= lo && out <= hi;
}

// Returns an error message, or nothing when saved.
String save(const String &body) {
  JsonDocument doc;
  if (body.length() == 0 || body.length() > 4096 || deserializeJson(doc, body) ||
      !doc.is<JsonObject>())
    return "Expected a JSON object";
  Settings s;
  {
    Locked l;
    s = g_settings;
  }
  struct Field { const char *key, *label; double lo, hi, *out; };
  double poll = s.pollS;
  const Field fields[] = {{"lat", "Latitude", -90, 90, &s.lat},
                          {"lon", "Longitude", -180, 180, &s.lon},
                          {"radius_km", "Radius", 0.5, 100, &s.radiusKm},
                          {"poll_s", "Poll interval", 10, 3600, &poll}};
  char error[64];
  for (const Field &f : fields) {
    if (doc[f.key].isNull()) continue;
    if (!number(doc[f.key], f.lo, f.hi, *f.out)) {
      snprintf(error, sizeof(error), "%s must be a number between %g and %g", f.label, f.lo, f.hi);
      return error;
    }
  }
  s.pollS = (int)poll;
  if (!doc["colors"].isNull()) {
    const char *colors = doc["colors"] | "";
    if (strcmp(colors, "light") && strcmp(colors, "dark")) return "Colors must be light or dark";
    s.dark = !strcmp(colors, "dark");
  }
  if (!doc["place"].isNull())
    snprintf(s.place, sizeof(s.place), "%s", clean(doc["place"].as<const char *>(), "Home", 24).c_str());

  g_prefs.putString("place", s.place);
  g_prefs.putDouble("lat", s.lat);
  g_prefs.putDouble("lon", s.lon);
  g_prefs.putDouble("radius_km", s.radiusKm);
  g_prefs.putInt("poll_s", s.pollS);
  g_prefs.putBool("dark", s.dark);
  {
    Locked l;
    g_settings = s;
    g_generation++;
  }
  xTaskNotifyGive(g_fetchTask);
  return "";
}

void startServer() {
  static const char *keep[] = {"Content-Type"};
  g_server.collectHeaders(keep, 1);
  g_server.on("/", HTTP_GET, [] {
    if (!allowedHost()) return g_server.send(403, "text/plain", "forbidden\n");
    g_server.send_P(200, "text/html", kSettingsPage);
  });
  g_server.on("/config", HTTP_GET, [] {
    if (!allowedHost()) return g_server.send(403, "text/plain", "forbidden\n");
    JsonDocument doc;
    {
      Locked l;
      doc["place"] = g_settings.place;
      if (!isnan(g_settings.lat)) doc["lat"] = g_settings.lat;
      else doc["lat"] = nullptr;
      if (!isnan(g_settings.lon)) doc["lon"] = g_settings.lon;
      else doc["lon"] = nullptr;
      doc["radius_km"] = g_settings.radiusKm;
      doc["poll_s"] = g_settings.pollS;
      doc["colors"] = g_settings.dark ? "dark" : "light";
    }
    String out;
    serializeJson(doc, out);
    g_server.send(200, "application/json", out);
  });
  g_server.on("/config", HTTP_POST, [] {
    // Requiring JSON stops other sites' forms: browsers ask permission (CORS) first.
    if (!allowedHost() || g_server.header("Content-Type") != "application/json")
      return g_server.send(403, "text/plain", "forbidden\n");
    const String error = save(g_server.arg("plain"));
    if (error.length()) g_server.send(400, "text/plain; charset=utf-8", error);
    else g_server.send(204);
  });
  g_server.onNotFound([] { g_server.send(404, "text/plain", "not found\n"); });
  g_server.begin();
}

// Reads the Wi-Fi name and password from kWifiFile. Returns an error for the screen, or "".
String loadWifi(String &ssid, String &password) {
  if (!LittleFS.begin(false)) return "No Wi-Fi config: add wifi.json, run make flash";
  File f = LittleFS.open(kWifiFile, "r");
  if (!f) return "No Wi-Fi config: add wifi.json, run make flash";
  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, f);
  f.close();
  LittleFS.end();
  if (err) return "wifi.json is not valid JSON";
  ssid = doc["ssid"] | "";
  password = doc["password"] | "";
  if (ssid.isEmpty()) return "wifi.json has no ssid";
  return "";
}

}  // namespace

void netBegin() {
  g_lock = xSemaphoreCreateMutex();
  loadSettings();
  String password;
  g_wifiError = loadWifi(g_wifiSsid, password);
  Serial.printf("wifi config: %s\n", g_wifiError.length() ? g_wifiError.c_str() : g_wifiSsid.c_str());
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(kHostname);
  WiFi.setAutoReconnect(true);
  if (g_wifiError.isEmpty()) WiFi.begin(g_wifiSsid.c_str(), password.c_str());
  configTzTime(kTimeZone, "pool.ntp.org", "time.google.com");
  startServer();
  xTaskCreatePinnedToCore(fetchTask, "fetch", 16384, nullptr, 1, &g_fetchTask, 0);
}

void netLoop(void (*handle)(char *line)) {
  static bool online = false;
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected != online) {
    online = connected;
    if (connected) {
      Serial.printf("wifi connected, settings at %s\n", settingsUrl().c_str());
      MDNS.begin(kHostname);
      MDNS.addService("http", "tcp", 80);
      xTaskNotifyGive(g_fetchTask);
    } else Serial.println("wifi disconnected");
  }
  g_server.handleClient();

  std::vector<std::string> lines;
  {
    Locked l;
    lines.swap(g_lines);
  }
  static char line[256];
  for (const std::string &s : lines) {
    snprintf(line, sizeof(line), "%s", s.c_str());
    handle(line);
  }
}
