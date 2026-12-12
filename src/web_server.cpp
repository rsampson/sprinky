#include "web_server.h"
#include "web_assets.h"
#include "sprinky.h"
#include "weather.h"
#include <ArduinoJson.h>
#include <AsyncJson.h>
#include <TimeLib.h>
#if defined(ESP32)
#include <atomic>
#endif

#if defined(ESP32)
#include <WiFi.h>
#else
#include <ESP8266WiFi.h>
#endif

AsyncWebServer server(80);

extern bool valveIsOpen[];

// Active season profile (0=Summer, 1=Fall, 2=Winter, 3=Spring). Only the
// per-valve run times are stored per season, under "s<n>_slide<i>" keys; the
// start time, watering days and valve names are global. Only one season's run
// times are loaded into `state` at a time. Also read by relay.cpp to pick the
// season's ET reference day for temperature scaling.
uint8_t curSeason = 0;
static const uint8_t NUM_SEASONS = 4;

// Build a season-scoped Preferences key, e.g. seasonKey(buf, 2, "slide3") -> "s2_slide3".
// NVS keys are capped at 15 chars on ESP32; the longest here is "s0_activeDays" (13).
static void seasonKey(char *out, uint8_t s, const char *base) {
  sprintf(out, "s%u_%s", s, base);
}

static const char *seasonName(uint8_t s) {
  static const char *names[NUM_SEASONS] = { "Summer", "Fall", "Winter", "Spring" };
  return (s < NUM_SEASONS) ? names[s] : "?";
}

// Load one season's persisted per-valve run times into state; mirrors
// handleSchedule()'s per-season writes. Declared here so both
// handleSchedule() and handleSeason() can call it (defined further below).
static void loadSeason(uint8_t s);
static void loadSchedule();

// The valve names, kept in RAM so /api/status (polled every second) doesn't
// read them from flash each time. Filled by loadSchedule(), updated by
// handleSchedule(). 14 characters, the dashboard's field limit.
static char valveName[NUM_RELAYS][15];

static void sendJson(AsyncWebServerRequest *request, JsonDocument &doc) {
  AsyncResponseStream *response = request->beginResponseStream("application/json");
  serializeJson(doc, *response);
  request->send(response);
}

static void handleStatus(AsyncWebServerRequest *request) {
  DynamicJsonDocument doc(4096);

  char timeBuf[10];
  char dateBuf[7];
  time_t t = now();
  sprintf(timeBuf, "%02d:%02d:%02d", hour(t), minute(t), second(t));
  sprintf(dateBuf, "%02d/%02d", month(t), day(t));
  doc["hostname"] = HOSTNAME;
  doc["time"] = timeBuf;
  doc["date"] = dateBuf;
  doc["timezone"] = tzName();
  doc["timezoneCode"] = tzCode();
  doc["clock"] = clockSource();
#ifdef MASTER_VALVE_PIN
  doc["master"] = masterIsOpen;  // absent without a master valve: the dashboard hides its indicator
#endif
  doc["tempF"] = (int)state.cur_temp;
  doc["avgTempF"] = state.avg_temp;
  doc["rssi"] = WiFi.RSSI();
  doc["freeHeap"] = ESP.getFreeHeap();
#if defined(ESP32)
  doc["maxBlock"] = ESP.getMaxAllocHeap();
#else
  doc["maxBlock"] = ESP.getMaxFreeBlockSize();  // largest contiguous allocation (fragmentation)
#endif
  doc["ip"] = WiFi.localIP().toString();
  doc["lastRunMinutes"] = state.lastRunMinutes;
  doc["disabled"] = state.wateringDisabled;
  doc["tempScaling"] = state.tempScaling;
  doc["etSource"] = etSource;
  if (weatherRainCredit() >= 0) doc["rainCreditMm"] = (int)(weatherRainCredit() * 10 + 0.5f) / 10.0f;
  doc["lastSkip"] = lastSkipReason();  // const char*: pointer stored, not copied
  doc["runHour"] = state.runHour;
  doc["runMinute"] = state.runMinute;
  doc["activeDays"] = state.activeDays;
  doc["season"] = curSeason;
  doc["ssid"] = stored_ssid;
  doc["apMode"] = ap_mode;
  doc["lat"] = siteLat;
  doc["lon"] = siteLon;
  doc["locSource"] = siteLocSource();

  // const char*: ArduinoJson stores the pointer, not a copy of the text.
  doc["log"] = (const char *)logBuf;

  JsonArray valves = doc.createNestedArray("valves");
  for (int i = 0; i < NUM_RELAYS; i++) {
    JsonObject v = valves.createNestedObject();
    v["name"] = (const char *)valveName[i];
    v["runtime"] = state.runtime[i];
    v["on"] = valveIsOpen[i];
    v["enabled"] = (state.valveEnabled >> i) & 1;
  }

  sendJson(request, doc);
}

// --- Valve/timer commands from the web UI, carried out by loop() ---
// On ESP32 the request handlers run in the AsyncTCP task, concurrently with
// loop(). arduino-timer and the valve state aren't thread-safe, so a handler
// touching them could, e.g., have a just-armed valve shutoff wiped by
// loop()'s timer.tick(). Handlers therefore only post a command here and
// processWebCommands(), called from loop(), does the work: only loop() ever
// touches the timer or the valves. One slot, latest request wins -- an
// earlier, unprocessed request is superseded by the newer one, which is what
// the user asked for last. Reboot has its own flag so nothing overwrites it.
enum : int {
  CMD_NONE = 0,
  CMD_STOP,           // close all valves, end any cycle
  CMD_RUN,            // start a watering cycle now
  CMD_VALVE_ON = 16,  // + index: manual valve test
};
#if defined(ESP32)
template <typename T> using CmdSlot = std::atomic<T>;
#else
// ESP8266: ESPAsyncTCP callbacks run only while loop() yields, never in the
// middle of it, so a plain read-then-clear can't be interrupted. (Its
// toolchain also lacks the __atomic_exchange helpers std::atomic needs.)
template <typename T> struct CmdSlot {
  volatile T v;
  CmdSlot(T init) : v(init) {}
  void operator=(T x) { v = x; }
  T exchange(T x) { T old = v; v = x; return old; }
};
#endif
static CmdSlot<int> pendingCmd{ CMD_NONE };
static CmdSlot<bool> pendingReboot{ false };

void processWebCommands() {
  static unsigned long rebootAtMs = 0;
  if (pendingReboot.exchange(false)) {
    rebootAtMs = millis() + 500;  // let the HTTP response go out first
    if (rebootAtMs == 0) rebootAtMs = 1;
  }
  if (rebootAtMs != 0 && (long)(millis() - rebootAtMs) >= 0) {
    allOff();
    ESP.restart();
  }

  int cmd = pendingCmd.exchange(CMD_NONE);
  if (cmd == CMD_STOP) {
    shutOff(nullptr);  // also clears runCycle
  } else if (cmd == CMD_RUN) {
    startCycle();
  } else if (cmd >= CMD_VALVE_ON && cmd < CMD_VALVE_ON + NUM_RELAYS) {
    // Ends any schedule-driven cycle first (shutOff clears runCycle), so
    // controlRelays() stops sequencing and relayOn() arms the manual limit.
    shutOff(nullptr);
    relayOn(cmd - CMD_VALVE_ON);
    timer.in(60000, shutOff);
  }
}

static void handleValve(AsyncWebServerRequest *request, JsonVariant &json, int index) {
  if (index < 0 || index >= NUM_RELAYS) {
    request->send(400, "text/plain", "invalid valve index");
    return;
  }
  JsonObject body = json.as<JsonObject>();
  bool on = body["on"] | false;
  pendingCmd = on ? CMD_VALVE_ON + index : CMD_STOP;
  request->send(200, "text/plain", "ok");
}

static void handleWatering(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  bool disable = body["disable"] | false;
  state.wateringDisabled = disable;
  // Disabling must stop any watering already in progress, not just block future
  // cycles: controlRelays() returns early when state.wateringDisabled is set, so
  // without this an open valve would stay open until the cycle's safety timer.
  if (disable) {
    pendingCmd = CMD_STOP;
  }
  preferences.putBool("disable", disable);
  request->send(200, "text/plain", "ok");
}

static void handleTempScaling(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  state.tempScaling = body["enabled"] | false;
  preferences.putBool("tempScale", state.tempScaling);
  webPrint("Temperature scaling turned %s\n", state.tempScaling ? "ON" : "OFF");
  request->send(200, "text/plain", "ok");
}

static void handleRun(AsyncWebServerRequest *request) {
  pendingCmd = CMD_RUN;
  request->send(200, "text/plain", "ok");
}

static void handleStop(AsyncWebServerRequest *request) {
  pendingCmd = CMD_STOP;
  webPrint("Watering sequence cancelled\n");
  request->send(200, "text/plain", "ok");
}

static void handleSchedule(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();

  int hour = body["hour"] | state.runHour;
  int minute = body["minute"] | state.runMinute;
  if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
    request->send(400, "text/plain", "invalid hour/minute");
    return;
  }

  // A Save may also switch which season the run times belong to. Load that
  // season's own saved run times first, so any run time this request doesn't
  // specify defaults to its saved value -- not whatever was left in `state`
  // from the previously active season, which would otherwise silently
  // overwrite the target season's profile with stale data.
  uint8_t season = body["season"] | curSeason;
  const bool switched = season < NUM_SEASONS && season != curSeason;
  if (switched) {
    noteSeasonPicked();  // before loadSeason(): loop() mustn't see the new time first
    curSeason = season;
    preferences.putUChar("curSeason", curSeason);
    loadSeason(curSeason);
  }

  uint8_t prevHour = state.runHour;
  uint8_t prevMinute = state.runMinute;
  state.runHour = (uint8_t)hour;
  state.runMinute = (uint8_t)minute;
  state.activeDays = body["activeDays"] | state.activeDays;
  // Only clear the once-per-day auto-run latch if the run time itself
  // changed -- saving for an unrelated reason (renaming a valve, toggling a
  // day) shouldn't risk re-firing a cycle that already ran today. A season
  // switch is covered by noteSeasonPicked() above and keeps the latch.
  if (!switched && (state.runHour != prevHour || state.runMinute != prevMinute)) {
    resetAutoRunLatch();
  }

  char key[14];
  preferences.putString("hour", String(state.runHour));
  preferences.putString("minute", String(state.runMinute));
  preferences.putUChar("activeDays", state.activeDays);

  JsonArray valves = body["valves"].as<JsonArray>();
  uint8_t enabled = state.valveEnabled;
  for (int i = 0; i < NUM_RELAYS && i < (int)valves.size(); i++) {
    JsonObject v = valves[i].as<JsonObject>();
    if (v.containsKey("enabled")) enabled = (enabled & ~(1 << i)) | ((v["enabled"].as<bool>() ? 1 : 0) << i);
    const char *name = v["name"] | "";
    int runtime = v["runtime"] | (int)state.runtime[i];
    // Clamp to a sane range: an unvalidated negative value would wrap to a
    // huge one when stored into the unsigned runtime field, letting a valve
    // stay open far longer than intended (see relay.cpp's temp_adjust math).
    if (runtime < 0) runtime = 0;
    if (runtime > 3600) runtime = 3600;  // 60 min/valve cap

    state.runtime[i] = (unsigned long)runtime;

    char base[10];
    sprintf(base, "name%d", i + 1);
    strlcpy(valveName[i], name, sizeof(valveName[i]));
    preferences.putString(base, valveName[i]);

    sprintf(base, "slide%d", i + 1);
    seasonKey(key, curSeason, base);
    preferences.putString(key, String(runtime));
  }
  if (enabled != state.valveEnabled) {
    state.valveEnabled = enabled;
    preferences.putUChar("valveEn", enabled);
  }
  webPrint("Saved schedule (%s run times): start %02d:%02d, days 0x%02X\n",
           seasonName(curSeason), state.runHour, state.runMinute, state.activeDays);
  request->send(200, "text/plain", "ok");
}

// Switch the active season profile and load its stored schedule into `state`,
// so controlRelays() starts running the newly selected season immediately.
static void handleSeason(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  int season = body["season"] | -1;
  if (season < 0 || season >= NUM_SEASONS) {
    request->send(400, "text/plain", "invalid season");
    return;
  }
  if (season != curSeason) noteSeasonPicked();  // before loadSeason(), as in handleSchedule()
  curSeason = (uint8_t)season;
  preferences.putUChar("curSeason", curSeason);
  loadSeason(curSeason);
  webPrint("Loaded %s run times\n", seasonName(curSeason));
  request->send(200, "text/plain", "ok");
}

static void handleWifi(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  stored_ssid = body["ssid"] | stored_ssid;
  stored_pass = body["pass"] | stored_pass;
  preferences.putString("ssid", stored_ssid);
  preferences.putString("pass", stored_pass);
  request->send(200, "text/plain", "ok");
}

// {"lat":..,"lon":..} sets the site location by hand; {"auto":true} goes back
// to the IP lookup. Applied by updateWeather() in loop() (see weather.cpp).
static void handleLocation(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  if (body["auto"] | false) {
    requestAutoLocation();
    request->send(200, "text/plain", "ok");
    return;
  }
  if (!body["lat"].is<float>() || !body["lon"].is<float>()) {
    request->send(400, "text/plain", "invalid location");
    return;
  }
  const float lat = body["lat"], lon = body["lon"];
  if (lat < -90.0f || lat > 90.0f || lon < -180.0f || lon > 180.0f) {
    request->send(400, "text/plain", "invalid location");
    return;
  }
  requestManualLocation(lat, lon);
  request->send(200, "text/plain", "ok");
}

static void handleTimezone(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  String tzstring = body["tz"] | "UTC";
  tz = TZstringToPointer(tzstring);
  preferences.putString("timezone", tzstring);
  printTZ();
  time_t t = currentLocalTime();
  if (t) setTime(t);  // 0 = no trustworthy NTP time; keep the current clock
  request->send(200, "text/plain", "ok");
}

// {"epoch": <UTC seconds>} from a browser with the dashboard open, sent while
// the clock isn't on NTP. Applied by clockService() in loop(), and ignored
// once NTP time is available.
static void handleTime(AsyncWebServerRequest *request, JsonVariant &json) {
  JsonObject body = json.as<JsonObject>();
  if (!requestBrowserTime(body["epoch"] | 0UL)) {
    request->send(400, "text/plain", "invalid time");
    return;
  }
  request->send(200, "text/plain", "ok");
}

static void handleReboot(AsyncWebServerRequest *request) {
  request->send(200, "text/plain", "rebooting");
  pendingReboot = true;  // processWebCommands() restarts after ~500ms
}

static AsyncCallbackJsonWebHandler *jsonHandler(const char *uri, ArJsonRequestHandlerFunction fn) {
  return new AsyncCallbackJsonWebHandler(uri, fn);
}

// Load one season's persisted per-valve run times into
// state; mirrors handleSchedule()'s per-season writes. tempScaling is a global
// sensor setting, not per-season, so it stays under its own key.
static void loadSeason(uint8_t s) {
  char key[14];
  state.tempScaling = preferences.getBool("tempScale", false);  // default off: set up baseline run times first

  for (int i = 0; i < NUM_RELAYS; i++) {
    char base[10];
    sprintf(base, "slide%d", i + 1);
    seasonKey(key, s, base);
    // Clamp like handleSchedule() does on save: a corrupted or legacy NVS
    // value (e.g. "-1" -> ~4.3e9 as unsigned) would otherwise open a valve
    // for days.
    long runtime = preferences.getString(key, "300").toInt();
    if (runtime < 0) runtime = 0;
    if (runtime > 3600) runtime = 3600;  // 60 min/valve cap
    state.runtime[i] = (unsigned long)runtime;
  }
}

// Load the schedule settings shared by all seasons: start time, watering days
// and valve names. Stored under the plain keys "hour", "minute", "activeDays",
// "name<i>".
static void loadSchedule() {
  state.runHour = preferences.getString("hour", "8").toInt();
  state.runMinute = preferences.getString("minute", "0").toInt();
  state.activeDays = preferences.getUChar("activeDays", 0x7F);
  for (int i = 0; i < NUM_RELAYS; i++) {
    char base[10];
    sprintf(base, "name%d", i + 1);
    char defVal[15];
    sprintf(defVal, "valve %d", i + 1);
    strlcpy(valveName[i], preferences.getString(base, defVal).c_str(), sizeof(valveName[i]));
  }
}

// One-time migration for firmware that stored hour/minute/days/names per
// season: copy the active season's values to the global keys, unless those
// already exist. Old s<n>_hour/minute/activeDays/name keys are left unread.
static void migrateSeasonalSchedule() {
  if (preferences.isKey("hour")) return;
  char key[14];
  seasonKey(key, curSeason, "hour");
  if (!preferences.isKey(key)) return;  // fresh device, or only legacy keys
  preferences.putString("hour", preferences.getString(key, "8"));
  seasonKey(key, curSeason, "minute");
  preferences.putString("minute", preferences.getString(key, "0"));
  seasonKey(key, curSeason, "activeDays");
  preferences.putUChar("activeDays", preferences.getUChar(key, 0x7F));
  for (int i = 0; i < NUM_RELAYS; i++) {
    char base[10];
    sprintf(base, "name%d", i + 1);
    seasonKey(key, curSeason, base);
    if (preferences.isKey(key)) preferences.putString(base, preferences.getString(key, ""));
  }
}

// One-time migration: if no season profiles exist yet, seed Summer (season 0)
// run times from the pre-seasonal flat "slide<i>" keys so a deployed device
// keeps its schedule. The legacy hour/minute/activeDays/name keys are already
// the global keys and stay where they are.
static void seedSeasonFromLegacy() {
  if (preferences.isKey("curSeason") || preferences.isKey("s0_slide1")) return;

  char key[14];
  for (int i = 0; i < NUM_RELAYS; i++) {
    char base[10];
    sprintf(base, "slide%d", i + 1);
    if (preferences.isKey(base)) {
      seasonKey(key, 0, base);
      preferences.putString(key, preferences.getString(base, "300"));
      preferences.remove(base);
    }
  }
}

// Calendar (meteorological) season for a date, as a profile index:
// Jun-Aug Summer, Sep-Nov Fall, Dec-Feb Winter, Mar-May Spring. Flipped for
// the southern hemisphere (negative latitude).
static uint8_t calendarSeason(time_t t) {
  static const uint8_t byMonth[12] = { 2, 2, 3, 3, 3, 0, 0, 0, 1, 1, 1, 2 };  // Jan..Dec
  uint8_t s = byMonth[month(t) - 1];
  return (siteLat < 0) ? (s + 2) % NUM_SEASONS : s;
}

// Switch the active season profile when the calendar crosses a season
// boundary (Mar/Jun/Sep/Dec 1). Only boundary crossings switch -- the last
// calendar season seen is persisted as "calSeason" -- so a manual pick from
// the dropdown holds until the next boundary. A device with no "calSeason"
// yet treats its first synced boot as a crossing. Called from loop().
void updateAutoSeason() {
  time_t t = now();
  if (year(t) < 2024) return;      // clock not NTP-synced yet
  if (state.runCycle) return;      // never swap run times mid-cycle; retry after

  uint8_t cal = calendarSeason(t);
  if (preferences.isKey("calSeason") && preferences.getUChar("calSeason", 0) == cal) return;

  preferences.putUChar("calSeason", cal);
  if (cal == curSeason) return;  // already on it (e.g. picked manually ahead of time)
  curSeason = cal;
  preferences.putUChar("curSeason", curSeason);
  loadSeason(curSeason);
  webPrint("Season auto-switched to %s run times\n", seasonName(curSeason));
}

void setUpWebServer() {
  curSeason = preferences.getUChar("curSeason", 0);
  if (curSeason >= NUM_SEASONS) curSeason = 0;
  seedSeasonFromLegacy();
  migrateSeasonalSchedule();
  loadSeason(curSeason);
  loadSchedule();
  state.valveEnabled = preferences.getUChar("valveEn", 0xFF);  // global, not per-season; default all enabled

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send_P(200, "text/html", INDEX_HTML);
  });
  server.on("/style.css", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send_P(200, "text/css", STYLE_CSS);
  });
  server.on("/app.js", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send_P(200, "application/javascript", APP_JS);
  });

  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/run", HTTP_POST, handleRun);
  server.on("/api/stop", HTTP_POST, handleStop);
  server.on("/api/reboot", HTTP_POST, handleReboot);

  server.addHandler(jsonHandler("/api/watering", handleWatering));
  server.addHandler(jsonHandler("/api/tempscaling", handleTempScaling));
  server.addHandler(jsonHandler("/api/schedule", handleSchedule));
  server.addHandler(jsonHandler("/api/season", handleSeason));
  server.addHandler(jsonHandler("/api/wifi", handleWifi));
  server.addHandler(jsonHandler("/api/timezone", handleTimezone));
  server.addHandler(jsonHandler("/api/time", handleTime));
  server.addHandler(jsonHandler("/api/location", handleLocation));

  for (int i = 0; i < NUM_RELAYS; i++) {
    char uri[16];
    sprintf(uri, "/api/valve/%d", i);
    // captured by value into the lambda, one handler per valve index
    server.addHandler(new AsyncCallbackJsonWebHandler(uri, [i](AsyncWebServerRequest *request, JsonVariant &json) {
      handleValve(request, json, i);
    }));
  }

  server.begin();
}
