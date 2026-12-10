#pragma once

// --- Device Configuration ---
constexpr const char *HOSTNAME = "sprinky";

// this code should work with any esp32/esp8266 relay board that is available
// from the usual chinese sources such as Alibaba. You will have to set up
// the exact relay mapping for your board in the array below, these are only typical examples

#define RELAY8  // comment this out if using a board with only 4 relays
#ifdef RELAY8  // if using a board with 8 relays
#if defined(ESP32)
static constexpr uint8_t relay[] = { 32, 33, 25, 26, 27, 14, 12, 13 };
#else
static constexpr uint8_t relay[] = { 16, 14, 12, 13, 15, 0, 4, 5 };
#endif
#else  
static constexpr uint8_t relay[] = { 16, 14, 12, 13 };
#endif

static constexpr uint8_t NUM_RELAYS = sizeof(relay) / sizeof(relay[0]) ;

#define LED_BUILTIN 2 // For ESP32 dev module, change if using different board

#define DS18B20  // compile in DS18B20 support; the A0 diode is always the fallback

// --- Silicon-diode temperature sensor on A0 (fallback when no DS18B20) ---
// Diode forward voltage at the A0 pin (1N914 biased at ~0.44 mA through 10k).
// Working in millivolts keeps one calibration valid on both ESP8266 and ESP32.
// Re-calibrate if the bias resistor or supply changes (e.g. 10k from 3.3V
// instead of 5V drops Vf ~12mV). These are the original ice/boiling-water
// points (625/393) shifted +17mV so the test unit reads 78F when it is 78F
// (it read 65F); a single-point fix, accurate near 78F only.
constexpr float DIODE_MV_AT_32F = 642.0f;
constexpr float DIODE_MV_AT_212F = 410.0f;
// A reading outside this window doesn't look like a forward-biased silicon
// diode (missing, open, shorted), so the reading defaults to 70F. Spans about
// -40F..160F on the calibration above.
constexpr float DIODE_MV_MIN = 460.0f;
constexpr float DIODE_MV_MAX = 718.0f;
// ESP8266 only: A0 full-scale voltage in mV. 1000 for a bare ESP-12E/F module;
// 3200 for NodeMCU/Wemos D1 boards with the on-board 220k/100k divider. (ESP32
// reads calibrated millivolts directly.)
constexpr float ESP8266_A0_FULL_SCALE_MV = 1000.0f;

// --- Temperature scaling (FAO-56 Hargreaves reference evapotranspiration) ---
// Run times are scaled by ET0(last 24h) / ET0(active season's reference day),
// so each season profile's configured minutes mean "a typical day in that
// season". Latitude sets the solar-radiation term (north positive).
// Fallback site location (north/east positive). Normally left alone: the
// location is looked up from the public IP address at boot or entered on the
// Setup page (weather.cpp); these apply only until one of those succeeds.
constexpr float LATITUDE_DEG = 33.0f;
constexpr float LONGITUDE_DEG = -117.0f;

// Typical day per season profile, in profile order Summer/Fall/Winter/Spring:
// day of year (mid-season), 24h mean temp (F), daily max-min swing (F), and
// Penman-Monteith ET0 (mm/day) -- the reference for the Open-Meteo source.
// Rough Southern California values -- tune them from the "ET0 ... Tmean/swing"
// lines logged on the Status page each run. The et0mm values are 2025
// Open-Meteo monthly means at 33N 117W; replace them with your site's from
// archive-api.open-meteo.com/v1/archive?...&daily=et0_fao_evapotranspiration
// or tune them from the "ET0 ... [Open-Meteo Penman-Monteith]" log lines.
struct EtReference {
  int dayOfYear;
  float meanF;
  float rangeF;
  float et0mm;
};
constexpr EtReference ET_REFERENCE[] = {
  { 196, 74.0f, 22.0f, 5.7f },  // Summer (mid-July)
  { 288, 67.0f, 22.0f, 3.4f },  // Fall   (mid-October)
  { 15, 56.0f, 20.0f, 3.0f },   // Winter (mid-January)
  { 105, 62.0f, 20.0f, 4.0f },  // Spring (mid-April)
};

// Safety clamp on the computed run-time factor.
constexpr float ET_SCALE_MIN = 0.25f;
constexpr float ET_SCALE_MAX = 2.0f;

// --- Rain skip ---
// A scheduled run is skipped if Open-Meteo reports at least `mm` of rain in
// the last `hours` (up to and including the current hour) for any tier. Rain
// covers roughly rain / daily ET0 days of watering; lengthen for clay soil,
// shorten for sand. Keep tiers in ascending `hours` order (the last sets how
// far back the request looks). Run Now is never skipped.
struct RainSkip {
  int hours;
  float mm;
};
constexpr RainSkip RAIN_SKIP[] = {
  { 24, 2.5f },   // 0.1"
  { 48, 13.0f },  // 0.5"
  { 72, 25.0f },  // 1"
};

// Rain credit: a run is also skipped while rain from the last 7 days is still
// in the soil. Each day's rain beyond RAIN_INTERCEPT_MM (the part that only
// wets leaves and mulch) is banked, up to RAIN_CREDIT_MAX_MM (what the root
// zone holds: lower for sand or shallow roots, higher for clay), and each
// day's ET0 uses it up. The run is skipped while at least half a day's ET0
// is left.
constexpr float RAIN_INTERCEPT_MM = 1.0f;
constexpr float RAIN_CREDIT_MAX_MM = 15.0f;

// Forecast skip: a run is skipped if at least RAIN_FORECAST_MM is forecast
// for the next 24 hours, counting only hours with a rain probability of
// RAIN_FORECAST_MIN_PROB percent or more. Never two runs in a row, and not
// when the next scheduled day is more than 2 days away.
constexpr float RAIN_FORECAST_MM = 5.0f;
constexpr int RAIN_FORECAST_MIN_PROB = 70;

// Freeze skip: a scheduled run is skipped when the outside temperature is
// below this (F) at start time.
constexpr float FREEZE_SKIP_F = 37.0f;
// With no real temperature yet (a board with no sensor, just after a reboot),
// a due run waits up to this long for the Open-Meteo reading. If none arrives
// it waters as usual. A fetch that fails (Wi-Fi back before the internet is)
// isn't retried for 15 minutes, so only a longer wait than that covers it.
constexpr unsigned long FREEZE_WAIT_MS = 120000;  // 2 min

// Relay active level. Some relay boards are active-low (a LOW signal closes the
// relay contact / opens the valve). Swap these if your valves energize backwards.
#define RELAY_ACTIVE HIGH
#define RELAY_INACTIVE LOW

// --- Master valve (optional) ---
// A valve upstream of all the zone valves, on its own relay: it opens whenever
// a zone valve is open and closes with it, so a zone valve that sticks open
// can't flood on its own. Set this to a spare GPIO that drives the extra
// relay; it must not be one of the relay[] pins. Driven at the same active
// level as the zone relays (RELAY_ACTIVE).
// #define MASTER_VALVE_PIN 4

// With this also defined, the master pin puts out a ~500 Hz square wave
// (instead of a steady level) while a valve is open, for the "dead-man"
// charge-pump circuit in the README: the master relay then drops out within
// about a second if the firmware stops running, whatever state the pin freezes
// in. RELAY_ACTIVE doesn't apply to the pulsed output.
// #define MASTER_VALVE_PULSED

// --- Hard limits (safety) ---
// Checked independently of the schedule and the run-time scaling, so a corrupt
// run time or scale factor can't hold a valve open.
// No valve stays open longer than this in one go. 2 h is the longest a normal
// run can be (the 60 min slider maximum at ET_SCALE_MAX).
constexpr unsigned long MAX_VALVE_SECONDS = 7200;
// Total valve-open time allowed per calendar day, all zones together. Past
// it, everything closes and nothing opens again until the next day (or a
// reboot: the count is kept in RAM). A cycle that won't fit in what's left
// has all its run times shortened by startCycle(), so no zone is left out.
constexpr unsigned long MAX_DAILY_SECONDS = 28800;  // 8 h

// --- Missed-run catch-up ---
// A scheduled run that couldn't start on time (power cut, reboot, the hour
// skipped when daylight saving starts) still starts if the controller is
// ready within this many minutes of the start time, on the same calendar day.
constexpr int CATCHUP_MINUTES = 180;
