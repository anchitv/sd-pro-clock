// webui.h — stage-5 settings web UI: IDF-side server wiring (tasks 2b + 3b + 4).
//
// The HTTP surface for the settings page (plan
// docs/superpowers/plans/2026-12-13-clock-settings-web.md, Design D1–D3 +
// FROZEN API CONTRACT). The pure, host-tested logic (password rules, lockout,
// sessions, cookie parsing, JSON builders, settings validation) lives in
// webui_logic.h — include it, never rewrite it.
//
// Wiring (task 3c adds the yaml on_boot calls):
//   webui::init(ap_password, weather_entity)
//                             — G state + NVS night/cycle load (once, before
//                               traffic; both pointers must outlive the program)
//   webui::install()          — geekdisp::g_web = &handle_web (the dispatch hook)
//
// The hook runs in geekdisp's server task, AFTER method/path parsing and
// BEFORE the Basic-auth check, so web routes never fall through to Basic auth
// and SD_PRO routes never reach webui. Exact (method, path) dispatch — see the
// table at handle_web() and at geekdisp::g_web.
//
// THREAD DISCIPLINE (plan Review Focus 2): everything in this file runs on the
// geekdisp server task ONLY. It never touches ESPHome entities, clockui::look,
// or any display state — only G (under G.lock), NVS, geekdisp State (under
// S.lock, via geekdisp::set_password), and read-only IDF APIs. The loop task
// (task 3c) consumes G.pending (entity fields), reads G.night / G.cycle /
// G.select / G.weather, and refreshes G.status + G.select + G.weather every
// tick under G.lock.
//
// RAM: no page buffer (the page streams from rodata in <=512 B chunks);
// request bodies are heap-allocated and capped at kJsonBodyCap; G is ~0.6 KB
// of static RAM (session table, G struct with the select/weather snapshots —
// the plan's ~3 KB budget). Task 4 additions: the wifi scan records are a
// static 12 x 92 B array (1,104 B — inside the task-4 brief's ~1.2 KB
// criterion; stage-5 static tally +2,368 B of ~3 KB) and the firmware upload
// streams through HEAP buffers (1,024 B chunk + 256 B sliding tail) that are
// freed on every path — no new static RAM for OTA. Review fixes (2026-12)
// add ~0.6 KB to G: 64-bit session times (+64 B: 4 x 56 B slots) and the
// LockoutTable (520 B on RV32 — 8 x 40 B entries + the 20-entry failure ring;
// static_assert'ed in webui_logic.h) instead of one 8-byte Lockout.

#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <esp_random.h>         // esp_fill_random (session tokens)
#include <esp_system.h>         // esp_get_free_heap_size / esp_get_minimum_free_heap_size
#include <esp_heap_caps.h>      // heap_caps_get_largest_free_block
#include <esp_timer.h>          // esp_timer_get_time (64-bit session clock)
#include <esp_netif.h>          // esp_netif_get_handle_from_ifkey / get_ip_info (read-only)
#include <esp_netif_ip_addr.h>  // esp_ip4_addr1..4 byte accessors
#include <esp_wifi.h>           // task 4 wifi routes: the scan. The yaml ALSO
                                // lists <esp_wifi.h> as a system include (for the frame interval's
                                // status snapshot); including it here makes webui.h self-contained
                                // — the include guard makes the double include a no-op (same TU).
#include <esp_ota_ops.h>        // task 4 firmware upload: esp_ota_begin/write/end/abort/
                                // set_boot_partition (esp_partition.h arrives via geekdisp.h)
#include <nvs.h>                // night/cycle settings persistence (namespace "clockweb")
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "esphome/core/application.h"      // esphome::App.get_name() (Host check)
#include "esphome/core/hal.h"              // esphome::millis()
#include "esphome/core/version.h"          // ESPHOME_VERSION
#include "esphome/core/build_info_data.h"  // esphome::ESPHOME_BUILD_TIME_STR

#include "geekdisp.h"

// webui_logic.h sits next to this file in the project root. ESPHome copies
// THIS file into .esphome/build/<name>/src/ at build time but does not copy
// unlisted headers, and the project root is not on the include path — so from
// the build copy we reach the original four directories up
// (.esphome/build/<name>/src -> <config>). If webui_logic.h is ever added to
// the yaml includes:, the direct include wins.
#if __has_include("webui_logic.h")
#include "webui_logic.h"
#else
#include "../../../../webui_logic.h"
#endif

// The generated page header (task 6: tools/gen_web_page.py web/index.html ->
// web/web_page.h, then listed in the yaml includes). Until it exists, GET /
// answers 503 page_not_built. It defines namespace webui { PAGE_DEFLATED,
// PAGE_DEFLATED_LEN } — the same namespace this file continues below.
#if __has_include("web_page.h")
#include "web_page.h"
#define WEBUI_PAGE_BUILT 1
#else
#define WEBUI_PAGE_BUILT 0
#endif

namespace webui {

using namespace webui_logic;

// ---------------------------------------------------------------------------
// G — shared state between the server task (this file) and the loop task (T3c).
// One mutex (G.lock, same pattern as geekdisp's S.lock) guards every member
// except ap_password / weather_entity (set once by init(), read-only after).
// The loop task:
//  - consumes G.pending (apply + clear under G.lock),
//  - reads G.night / G.cycle for dimming + rotation,
//  - refreshes G.status / G.select / G.weather every tick (under G.lock).
// The server task: routes below + NVS persistence of night/cycle on change.
// ---------------------------------------------------------------------------

// Current night-dimming settings (web-only, NVS-backed; NOT an HA entity —
// plan D3/D4). Defaults: off, empty window [0,0), dim to 10%. The page always
// POSTs the complete object, so defaults only matter on a fresh NVS.
struct NightSettings {
  bool on{false};
  int from_min{0};     // 0..1439, local minutes from midnight
  int to_min{0};       // 0..1439; window [from, to) wraps midnight (loop, task 3)
  int brightness{10};  // 0..kBrightnessCap
};

// Current cycle-rotation settings (web-only, NVS-backed; NOT an HA entity).
// Defaults per plan D4's reset defaults: every 10 s, all four faces checked,
// show_for 0. faces order: [Digital, Analog, Weather, Dashboard]; if NONE is
// checked the loop falls back to all four (ruling).
struct CycleSettings {
  int interval_s{10};  // one of 5/10/15/30/60
  bool faces[4]{true, true, true, true};
  int show_for{0};  // 0 Digital / 1 Analog / 2 Weather
};

// Status snapshot for GET /api/status. The loop task (T3) refreshes the scalars
// every tick under G.lock; wifi_ssid is a plain array — writers and readers
// touch it under G.lock only. wifi_ssid is the SSID of the access point the
// station is associated with ("" when not associated); wifi_rssi is only
// meaningful while wifi_rssi_valid (both filled from esp_wifi_sta_get_ap_info).
// face/render_as use -1 as "unknown" -> the JSON shows "". face: 0 Digital,
// 1 Analog, 2 Weather, 3 Cycle, 4 Dashboard (the yaml select order).
// render_as: 0 digital, 1 analog, 2 weather, 3 dashboard.
struct StatusSnap {
  std::atomic<int16_t> chip_temp_x10{0};     // chip temperature x10 degC (523 = 52.3)
  std::atomic<bool> chip_temp_valid{false};  // false -> chip_temp_c is null in the JSON
  std::atomic<bool> ha_connected{false};
  std::atomic<int16_t> wifi_rssi{0};  // dBm (valid only while wifi_rssi_valid)
  std::atomic<bool> wifi_connected{false};   // station associated with an AP
  std::atomic<bool> wifi_rssi_valid{false};  // false -> signal is null in the JSON
  std::atomic<int8_t> face{-1};       // -1 unknown -> ""
  std::atomic<int8_t> render_as{-1};  // -1 unknown -> ""
  std::atomic<bool> image{false};     // a dashboard picture is shown
  char wifi_ssid[33]{0};              // associated AP's SSID, NUL-terminated, <=32 chars (under G.lock)
};

// Current select/appearance values for GET /api/settings (plan D4). The fields
// hold CONTRACT values, not select indices (task 3c maps the select states to
// them); the loop task refreshes them every tick under G.lock. The defaults
// ARE the plan D4 reset defaults, so a fresh boot answers valid settings JSON
// before the first tick. Brightness is NOT here: the settings route reads
// G.user_brightness (the loop publishes look.user_brightness — the day-time
// user value, NOT the live light level, which is the night value inside the
// dimming window; capped at kBrightnessCap — owner ruling 2026-12-15).
struct SelectSnap {
  int8_t face{3};         // 0-4 (yaml select order: 0 Digital..4 Dashboard);
                          // 3 = Cycle (D4 default) until the loop's first tick
  int8_t bg{0};           // 0-9
  int8_t no_data_fun{0};  // 0-7
  bool icon_white{false};
  int8_t wlayout{0};      // 0-2
  int8_t design{0};       // 0-5
  bool around{false};     // 0/1
  int8_t fps{kFpsDefault};  // 1, 2, 3, 4 or 8 (the fps itself, not the select index)
  bool night_rate{true};
  bool pause_dim{true};
  bool hour12{false};
  bool fahrenheit{false};
};

// Weather snapshot for GET /api/weather (frozen contract: the temps are in the
// DISPLAY unit, x10 int — task 3c stores them already converted, like
// look.temp). cond / wind_unit are NUL-terminated arrays touched under G.lock
// only (task 3c must NUL-terminate them: <=32 / <=16 chars). changed_ms is
// millis() of the last weather state change (0 = never — updated_ago_s is then
// null). Defaults: no data, everything empty/0/false.
struct WeatherSnap {
  bool has_data{false};
  char cond[33]{0};       // the raw HA weather.* state string
  int16_t temp_x10{0};    // display-unit temperature x10 (215 = 21.5)
  bool temp_valid{false};
  int16_t humidity_x10{0};    // humidity x10 (455 = 45.5 %)
  bool humidity_valid{false};
  int16_t wind_x10{0};        // wind speed x10
  bool wind_valid{false};
  char wind_unit[17]{0};      // wind unit string, <=16 chars ("" = unknown)
  int16_t el_x10{0};          // sun elevation the sky uses x10 (-345 = -34.5)
  bool el_valid{false};
  uint32_t changed_ms{0};     // millis() of the last state change; 0 = never
};

// Per-field pending settings requests (plan D3): one set-flag + value per leaf
// of the frozen GET/POST /api/settings shape (23 leaves; booleans are 0/1, per
// webui_logic::validate_setting). The settings/restore routes validate every
// leaf and set flag+value under G.lock; the loop task consumes them (entity
// control() / backlight path) and clears the flags under G.lock. The routes do
// NOT set the night/cycle flags below: night.*/cycle.* leaves are applied
// straight to G.night / G.cycle (+ NVS) at request time — the loop reads those
// directly every tick, so the authoritative current values live there.
struct Pending {
  bool face{false};         int face_v{0};           // 0..4
  bool bg{false};           int bg_v{0};             // 0..9
  bool no_data_fun{false};  int no_data_fun_v{0};    // 0..7
  bool icon_white{false};   int icon_white_v{0};     // 0/1
  bool wlayout{false};      int wlayout_v{0};        // 0..2
  bool design{false};       int design_v{0};         // 0..5
  bool around{false};       int around_v{0};         // 0/1
  bool fps{false};          int fps_v{kFpsDefault};  // 1, 2, 3, 4 or 8
  bool night_rate{false};   int night_rate_v{1};     // 0/1
  bool pause_dim{false};    int pause_dim_v{1};      // 0/1
  bool hour12{false};       int hour12_v{0};         // 0/1
  bool fahrenheit{false};   int fahrenheit_v{0};     // 0/1
  bool brightness{false};   int brightness_v{0};     // 0..kBrightnessCap
  bool night_on{false};         int night_on_v{0};           // 0/1
  bool night_from_min{false};   int night_from_min_v{0};     // 0..1439
  bool night_to_min{false};     int night_to_min_v{0};       // 0..1439
  bool night_brightness{false}; int night_brightness_v{10};  // 0..kBrightnessCap
  bool cycle_interval_s{false}; int cycle_interval_s_v{10};  // 5/10/15/30/60
  bool cycle_show_for{false};   int cycle_show_for_v{0};     // 0..2
  bool cycle_face[4]{false};    int cycle_face_v[4]{0};      // 0/1 each
  void clear() { *this = Pending(); }
};

struct GState {
  SemaphoreHandle_t lock{nullptr};  // guards everything below except the two pointers
  Pending pending;
  NightSettings night;
  CycleSettings cycle;
  StatusSnap status;
  SelectSnap select;           // loop-refreshed contract values for GET /api/settings
  WeatherSnap weather;         // loop-refreshed weather snapshot for GET /api/weather
  Sessions sessions;          // webui_logic: 4 slots, evict-oldest, 1 h idle / 24 h max
                              // (server task, plus on_password_reset from the loop task)
  LockoutTable lockout;       // webui_logic: per client IP, 5 fails -> 60 s lock; plus 20 fails per
                              // rolling 60 s across all clients -> 60 s global lock (server task only)
  uint32_t last_show_ms{0};   // /api/recover rate limit; 0 = never shown
  int user_brightness{70};    // loop-published look.user_brightness (0..kBrightnessCap) for
                              // GET /api/settings + backup; 70 = the default until the first tick
  // POST /api/wifi/join hand-off: the route validates and copies the credentials
  // here, then the LOOP task consumes them (save_wifi_sta + reboot) — ESPHome's
  // preference store and WiFiComponent state are loop-task-only. join_pw is
  // zeroed as soon as the loop has copied it.
  bool join_pending{false};
  char join_ssid[33]{0};      // NUL-terminated, 1..32 bytes (validate_ssid)
  char join_pw[65]{0};        // NUL-terminated, "" or 8..63 bytes (validate_wifi_password)
  const char *ap_password{nullptr};       // set once by init(); task 4's wifi routes read it
  const char *weather_entity{""};         // set once by init(); GET /api/weather's "entity"
};
inline GState G;

// ---------------------------------------------------------------------------
// Small helpers (server task only)
// ---------------------------------------------------------------------------

inline constexpr const char *kCookieName = "session";
inline constexpr const char *kApSsid = "SD-Pro-Clock";  // the fallback hotspot's SSID: must match the
                                                        // yaml's wifi: ap: ssid (coupled by comment
                                                        // only — change BOTH). /api/wifi + /api/status
inline constexpr size_t kJsonBodyCap = 1024;     // max request body parsed: login/password <200 B;
                                                 // settings/restore bodies fit (~400 B max — task 3a).
inline constexpr uint32_t kRecoverMinMs = 60000;  // /api/recover rate limit: one per 60 s. Must be >= the
                                                  // password overlay's on-screen time (60 s, the yaml's
                                                  // show_pw_until = now_ms + 60000), else an unauthenticated
                                                  // client could keep the password on screen indefinitely.
inline constexpr uint16_t kScanMaxRecords = 12;   // wifi scan: static record slots. sizeof(wifi_ap_record_t)
                                                  // is 92 B on this target (measured with the build's RISC-V
                                                  // toolchain): 12 x 92 = 1,104 B, inside the task-4 brief's
                                                  // ~1.2 KB static criterion (review focus 3: "scan records
                                                  // static"). The driver returns scan results sorted by RSSI
                                                  // descending and esp_wifi_scan_get_ap_records fills up to
                                                  // the given capacity, so the slots hold the 12 STRONGEST
                                                  // records. Trade-off (documented): in a very dense RF
                                                  // environment only the 12 strongest (pre-dedupe) appear.
inline constexpr size_t kOtaChunkSize = 1024;  // firmware upload: HEAP chunk buffer (task 4 brief: 512-1024 B)
inline constexpr size_t kOtaTailSize = 256;    // firmware upload: HEAP sliding tail buffer (~256 B per the
                                               // brief; the closing boundary "\r\n--<boundary>" is <= ~78 B,
                                               // so 256 leaves ample straddle room)
inline constexpr size_t kOtaBodySlack = 1024;  // firmware upload: the early Content-Length check allows the
                                               // multipart overhead (~200 B) on top of the partition size

inline uint32_t now_ms() { return esphome::millis(); }

// JSON response with the contract's content type; `extra` is inserted before
// Connection: close (Set-Cookie etc.). The reason table covers every code this
// file answers with (and 304/404 for completeness); an unlisted code gets the
// generic "Error" rather than a wrong specific phrase.
inline void respond(int fd, int code, const std::string &body, const char *extra = "") {
  const char *reason =
      code == 200 ? "OK"
      : code == 204 ? "No Content"
      : code == 304 ? "Not Modified"
      : code == 400 ? "Bad Request"
      : code == 401 ? "Unauthorized"
      : code == 403 ? "Forbidden"
      : code == 404 ? "Not Found"
      : code == 409 ? "Conflict"
      : code == 413 ? "Payload Too Large"
      : code == 415 ? "Unsupported Media Type"
      : code == 423 ? "Locked"
      : code == 429 ? "Too Many Requests"
      : code == 503 ? "Service Unavailable"
                    : "Error";
  char head[320];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %u\r\n%s"
                   "Connection: close\r\n\r\n",
                   code, reason, (unsigned) body.size(), extra);
  geekdisp::send_all(fd, head, (size_t) n);
  geekdisp::send_all(fd, body.data(), body.size());
}

// Current IPv4 for the page + the host string: the STA address when connected,
// else the AP address (192.168.4.1 — the owner is on the AP then), else "".
// Read-only esp_netif calls (thread-safe); ESPHome's wifi component creates
// both netifs with the standard IDF default keys (wifi_component_esp_idf.cpp
// calls esp_netif_create_default_wifi_sta/ap).
inline std::string local_ip() {
  static const char *kIfKeys[] = {"WIFI_STA_DEF", "WIFI_AP_DEF"};
  char buf[16];
  for (const char *key : kIfKeys) {
    esp_netif_t *n = esp_netif_get_handle_from_ifkey(key);
    if (n == nullptr) continue;
    esp_netif_ip_info_t info{};
    if (esp_netif_get_ip_info(n, &info) != ESP_OK) continue;
    if (info.ip.addr == 0) continue;  // no address assigned (interface down)
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", (unsigned) esp_ip4_addr1(&info.ip),
             (unsigned) esp_ip4_addr2(&info.ip), (unsigned) esp_ip4_addr3(&info.ip),
             (unsigned) esp_ip4_addr4(&info.ip));
    return buf;
  }
  return "";
}

// "2026.11.3 (2026-12-13)" — ESPHome version + the generated build date
// (ESPHOME_BUILD_TIME_STR is "YYYY-MM-DD HH:MM:SS +ZZZZ", flash-resident).
inline std::string firmware_label() {
  std::string bt = esphome::ESPHOME_BUILD_TIME_STR;
  const size_t sp = bt.find(' ');
  if (sp != std::string::npos) bt.resize(sp);
  return std::string(ESPHOME_VERSION) + " (" + bt + ")";
}

inline const char *face_name(int8_t f) {
  if (f < 0 || f > 4) return "";
  static const char *kNames[] = {"Digital", "Analog", "Weather", "Cycle", "Dashboard"};
  return kNames[f];
}

inline const char *render_as_name(int8_t r) {
  if (r < 0 || r > 3) return "";
  static const char *kNames[] = {"digital", "analog", "weather", "dashboard"};
  return kNames[r];
}

// Appends an x10 snapshot value as a one-decimal JSON number with integer
// arithmetic only (written when the build used newlib-nano, which had no float
// printf — task 2b report §4; kept: it needs no float formatting either way).
// 215 -> "21.5", -5 -> "-0.5". Used by /api/status
// (chip_temp_c) and /api/weather (temp/humidity/wind/el).
inline void append_x10(std::string &out, int16_t v) {
  int x = v;
  if (x < 0) {
    out += '-';
    x = -x;
  }
  out += std::to_string(x / 10);
  out += '.';
  out += std::to_string(x % 10);
}

// Appends a JSON number (via append_x10) or null for an invalid snapshot value.
inline void append_x10_or_null(std::string &out, bool valid, int16_t v) {
  if (valid) append_x10(out, v);
  else out += "null";
}

// ---------------------------------------------------------------------------
// Request bodies: read_json_body (socket side) + webui_logic's JSON parsers.
//
// JSON PARSING (task 3a): every body parser lives in webui_logic.h sections
// 7-8 — host-tested (tests/test_webui_logic.cpp): json_get_string/number/bool/object for
// single top-level members, json_get_dotted for nested access, and
// json_settings_leaves for the settings/restore leaf flattening. webui.h's
// former local string extractor is DELETED: its semantics were copied into
// the tested layer (task 3a report, decision 1) and the login/password routes
// call webui_logic::json_get_string (via the using-directive below). This
// file only moves bytes off the socket.
// ---------------------------------------------------------------------------

// Reads a request body (Content-Length bytes, capped at kJsonBodyCap) into
// `out`, consuming whatever the header parse already left in pre/pre_len.
// Returns false on missing/oversized length or a truncated body. Chunked
// transfer-encoding is NOT supported (the page's fetch always sends a plain
// Content-Length body; documented).
inline bool read_json_body(int fd, const char *head, const char *&pre, size_t &pre_len, std::string &out) {
  size_t len = 0;
  const std::string cl = geekdisp::header(head, "Content-Length");
  if (!cl.empty()) len = (size_t) strtoul(cl.c_str(), nullptr, 10);
  if (len == 0 || len > kJsonBodyCap) return false;
  out.resize(len);
  size_t have = 0;
  while (have < len) {
    const int r = geekdisp::read_some(fd, (uint8_t *) out.data() + have, len - have, pre, pre_len);
    if (r <= 0) return false;
    have += (size_t) r;
  }
  return true;
}

// 64-bit ms since boot for the session table (never wraps; millis() would
// after ~49.7 days).
inline uint64_t now_ms64() { return (uint64_t) (esp_timer_get_time() / 1000); }

// Session gate for the gated routes: Cookie -> sessions_check (expired
// sessions die here: 1 h idle / 24 h after sign-in; a hit restarts the idle
// timer); a miss answers 401 bad_credentials. The page treats ANY 401 as
// "session died -> sign in", which is why session misses share the
// login-failure slug.
inline bool require_session(int fd, const char *head) {
  const std::string tok = parse_cookie(geekdisp::header(head, "Cookie"), kCookieName);
  const uint64_t now = now_ms64();
  bool ok;
  xSemaphoreTake(G.lock, portMAX_DELAY);
  ok = sessions_check(G.sessions, tok.c_str(), now) >= 0;
  xSemaphoreGive(G.lock);
  if (!ok) respond(fd, 401, json_err(slug::kBadCredentials));
  return ok;
}

// The geekmagic-hacs host string for a password (plan D2 migration):
// admin:<password>@<ip>.
inline std::string host_string(const std::string &password) {
  return "admin:" + password + "@" + local_ip();
}

// ---------------------------------------------------------------------------
// Night/cycle settings persistence (NVS namespace "clockweb", keys "night" and
// "cycle" — CSV strings; the loop never reads these, only the server task, at
// init and on every change):
//   "night" = "<on>,<from_min>,<to_min>,<brightness>"       e.g. "1,1320,360,10"
//   "cycle" = "<interval_s>,<f0>,<f1>,<f2>,<f3>,<show_for>" e.g. "10,1,1,1,1,0"
// Values are range-checked with validate_setting on load; a malformed record
// falls back to the struct defaults. Two values are repaired instead of
// rejected, so a record written by older firmware keeps working: night
// brightness above kBrightnessCap is clamped to the cap (as the day
// brightness is in nvs_load_brightness), and cycle show_for 3 (the old
// Dashboard choice, no longer offered) becomes 0. Callers hold G.lock when mutating
// G.night / G.cycle (the save helpers take plain values, so the NVS write does
// not have to happen under the lock).
// ---------------------------------------------------------------------------

inline void nvs_load_night_cycle() {  // call under G.lock (writes G.night/G.cycle)
  nvs_handle_t h;
  if (nvs_open("clockweb", NVS_READONLY, &h) != ESP_OK) return;
  char buf[48];
  size_t len = sizeof(buf);
  if (nvs_get_str(h, "night", buf, &len) == ESP_OK) {
    int on = 0, from = 0, to = 0, bri = 0;
    const int got = sscanf(buf, "%d,%d,%d,%d", &on, &from, &to, &bri);
    if (got == 4 && bri > kBrightnessCap && bri <= 99) bri = kBrightnessCap;  // 0-99 hardware scale
    if (got == 4 &&
        validate_setting("night.on", on) && validate_setting("night.from_min", from) &&
        validate_setting("night.to_min", to) && validate_setting("night.brightness", bri)) {
      G.night.on = on != 0;
      G.night.from_min = from;
      G.night.to_min = to;
      G.night.brightness = bri;
    }
  }
  len = sizeof(buf);
  if (nvs_get_str(h, "cycle", buf, &len) == ESP_OK) {
    int iv = 0, f0 = 0, f1 = 0, f2 = 0, f3 = 0, sf = 0;
    const int got = sscanf(buf, "%d,%d,%d,%d,%d,%d", &iv, &f0, &f1, &f2, &f3, &sf);
    if (sf == 3) sf = 0;
    if (got == 6 &&
        validate_setting("cycle.interval_s", iv) && validate_setting("cycle.faces.0", f0) &&
        validate_setting("cycle.faces.1", f1) && validate_setting("cycle.faces.2", f2) &&
        validate_setting("cycle.faces.3", f3) && validate_setting("cycle.show_for", sf)) {
      G.cycle.interval_s = iv;
      G.cycle.faces[0] = f0 != 0;
      G.cycle.faces[1] = f1 != 0;
      G.cycle.faces[2] = f2 != 0;
      G.cycle.faces[3] = f3 != 0;
      G.cycle.show_for = sf;
    }
  }
  nvs_close(h);
}

inline bool nvs_save_night(const NightSettings &n) {
  nvs_handle_t h;
  if (nvs_open("clockweb", NVS_READWRITE, &h) != ESP_OK) return false;
  char buf[48];
  snprintf(buf, sizeof(buf), "%d,%d,%d,%d", n.on ? 1 : 0, n.from_min, n.to_min, n.brightness);
  esp_err_t r = nvs_set_str(h, "night", buf);
  if (r == ESP_OK) r = nvs_commit(h);
  nvs_close(h);
  return r == ESP_OK;
}

inline bool nvs_save_cycle(const CycleSettings &c) {
  nvs_handle_t h;
  if (nvs_open("clockweb", NVS_READWRITE, &h) != ESP_OK) return false;
  char buf[48];
  snprintf(buf, sizeof(buf), "%d,%d,%d,%d,%d,%d", c.interval_s, c.faces[0] ? 1 : 0,
           c.faces[1] ? 1 : 0, c.faces[2] ? 1 : 0, c.faces[3] ? 1 : 0, c.show_for);
  esp_err_t r = nvs_set_str(h, "cycle", buf);
  if (r == ESP_OK) r = nvs_commit(h);
  nvs_close(h);
  return r == ESP_OK;
}

// User (day-time) brightness persistence (NVS namespace "clockweb", key
// "bright", i32 — spec 8.2: settings survive restarts). Called from the LOOP
// task (the yaml interval loads once on its first tick and saves debounced,
// ~5 s after the value settles) and from route_reset (saves the default);
// NVS itself is thread-safe and skips writes of an unchanged value.
// Missing/invalid (outside the 0-99 hardware scale) -> 70, the owner default
// (clockface.h Look::user_brightness); the result is clamped to 0..kBrightnessCap.
inline int nvs_load_brightness() {
  int32_t v = -1;
  nvs_handle_t h;
  if (nvs_open("clockweb", NVS_READONLY, &h) == ESP_OK) {
    if (nvs_get_i32(h, "bright", &v) != ESP_OK) v = -1;
    nvs_close(h);
  }
  if (v < 0 || v > 99) return 70;
  return v > kBrightnessCap ? kBrightnessCap : (int) v;
}

inline bool nvs_save_brightness(int v) {
  nvs_handle_t h;
  if (nvs_open("clockweb", NVS_READWRITE, &h) != ESP_OK) return false;
  esp_err_t r = nvs_set_i32(h, "bright", (int32_t) v);
  if (r == ESP_OK) r = nvs_commit(h);
  nvs_close(h);
  return r == ESP_OK;
}

// ---------------------------------------------------------------------------
// Settings assembly + apply (shared by the settings/backup/restore routes)
// ---------------------------------------------------------------------------

// The frozen GET /api/settings body — ONE assembler, shared with the backup
// route (which wraps it as {"version":1,"settings":{...}}). The key order is
// frozen (plan contract). Values come from G.select (loop-refreshed contract
// values) + G.night + G.cycle + G.user_brightness (the day-time user value,
// not the live light level) under G.lock. Defensive clamps keep the output
// inside the contract even if a snapshot member is out of range: face -> 3
// (D4 default) outside 0-4, brightness clamped to 0-kBrightnessCap.
inline std::string settings_json() {
  SelectSnap sel;
  NightSettings night;
  CycleSettings cycle;
  int bri;
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    sel = G.select;
    night = G.night;
    cycle = G.cycle;
    bri = G.user_brightness;
    xSemaphoreGive(G.lock);
  }
  int face = sel.face;
  if (face < 0 || face > 4) face = 3;
  if (bri < 0) bri = 0;
  if (bri > kBrightnessCap) bri = kBrightnessCap;  // report within the user domain
  std::string out = "{\"face\":";
  out += std::to_string(face);
  out += ",\"cycle\":{\"interval_s\":";
  out += std::to_string(cycle.interval_s);
  out += ",\"faces\":[";
  out += cycle.faces[0] ? "true" : "false";
  out += ',';
  out += cycle.faces[1] ? "true" : "false";
  out += ',';
  out += cycle.faces[2] ? "true" : "false";
  out += ',';
  out += cycle.faces[3] ? "true" : "false";
  out += "],\"show_for\":";
  out += std::to_string(cycle.show_for);
  out += "},\"bg\":";
  out += std::to_string((int) sel.bg);
  out += ",\"no_data_fun\":";
  out += std::to_string((int) sel.no_data_fun);
  out += ",\"icon_white\":";
  out += sel.icon_white ? "true" : "false";
  out += ",\"wlayout\":";
  out += std::to_string((int) sel.wlayout);
  out += ",\"design\":";
  out += std::to_string((int) sel.design);
  out += ",\"around\":";
  out += sel.around ? "1" : "0";  // frozen contract: a number 0/1 (POST/restore also take booleans)
  out += ",\"fps\":";
  out += std::to_string((int) sel.fps);
  out += ",\"night_rate\":";
  out += sel.night_rate ? "true" : "false";
  out += ",\"pause_dim\":";
  out += sel.pause_dim ? "true" : "false";
  out += ",\"hour12\":";
  out += sel.hour12 ? "true" : "false";
  out += ",\"fahrenheit\":";
  out += sel.fahrenheit ? "true" : "false";
  out += ",\"brightness\":";
  out += std::to_string(bri);
  out += ",\"night\":{\"on\":";
  out += night.on ? "true" : "false";
  out += ",\"from_min\":";
  out += std::to_string(night.from_min);
  out += ",\"to_min\":";
  out += std::to_string(night.to_min);
  out += ",\"brightness\":";
  out += std::to_string(night.brightness);
  out += "}}";
  return out;
}

// ATOMIC apply of a settings leaf set (task 3a decision 2) — shared by
// POST /api/settings and POST /api/system/restore:
//  - pass 1 validates EVERY leaf with validate_setting BEFORE anything is
//    staged: one bad leaf rejects the whole request, all-or-nothing;
//  - pass 2 stages: entity fields -> G.pending flag+value (the loop task
//    applies + clears them); night.*/cycle.* -> G.night / G.cycle DIRECTLY
//    (no pending flags — the loop reads those every tick), copying the struct
//    out under G.lock and NVS-saving OUTSIDE the lock.
// lv.ok must already be true (shape/structural errors are the caller's).
// changed[] carries the applied leaf names in body order (dotted for
// night/cycle); on failure nothing is staged, bad_field names the offending
// leaf and false is returned.
inline bool apply_settings_leaves(const SettingsLeaves &lv, std::vector<std::string> &changed,
                                  std::string &bad_field) {
  for (const auto &lf : lv.leaves)  // pass 1: validate everything first
    if (!validate_setting(lf.first, lf.second)) {
      bad_field = lf.first;
      return false;
    }
  bool night_dirty = false, cycle_dirty = false;
  NightSettings night_copy;
  CycleSettings cycle_copy;
  xSemaphoreTake(G.lock, portMAX_DELAY);
  for (const auto &lf : lv.leaves) {  // pass 2: stage (pass 1 proved every name known)
    const std::string &name = lf.first;
    const int v = (int) lf.second;
    if (name == "face") { G.pending.face = true; G.pending.face_v = v; }
    else if (name == "bg") { G.pending.bg = true; G.pending.bg_v = v; }
    else if (name == "no_data_fun") { G.pending.no_data_fun = true; G.pending.no_data_fun_v = v; }
    else if (name == "icon_white") { G.pending.icon_white = true; G.pending.icon_white_v = v; }
    else if (name == "wlayout") { G.pending.wlayout = true; G.pending.wlayout_v = v; }
    else if (name == "design") { G.pending.design = true; G.pending.design_v = v; }
    else if (name == "around") { G.pending.around = true; G.pending.around_v = v; }
    else if (name == "fps") { G.pending.fps = true; G.pending.fps_v = v; }
    else if (name == "night_rate") { G.pending.night_rate = true; G.pending.night_rate_v = v; }
    else if (name == "pause_dim") { G.pending.pause_dim = true; G.pending.pause_dim_v = v; }
    else if (name == "hour12") { G.pending.hour12 = true; G.pending.hour12_v = v; }
    else if (name == "fahrenheit") { G.pending.fahrenheit = true; G.pending.fahrenheit_v = v; }
    else if (name == "brightness") { G.pending.brightness = true; G.pending.brightness_v = v; }
    else if (name == "night.on") { G.night.on = v != 0; night_dirty = true; }
    else if (name == "night.from_min") { G.night.from_min = v; night_dirty = true; }
    else if (name == "night.to_min") { G.night.to_min = v; night_dirty = true; }
    else if (name == "night.brightness") { G.night.brightness = v; night_dirty = true; }
    else if (name == "cycle.interval_s") { G.cycle.interval_s = v; cycle_dirty = true; }
    else if (name == "cycle.show_for") { G.cycle.show_for = v; cycle_dirty = true; }
    else if (name.rfind("cycle.faces.", 0) == 0) {  // validated: index is 0..3
      G.cycle.faces[name[name.size() - 1] - '0'] = v != 0;
      cycle_dirty = true;
    }
    changed.push_back(name);
  }
  if (night_dirty) night_copy = G.night;
  if (cycle_dirty) cycle_copy = G.cycle;
  xSemaphoreGive(G.lock);
  if (night_dirty) nvs_save_night(night_copy);  // NVS writes OUTSIDE G.lock
  if (cycle_dirty) nvs_save_cycle(cycle_copy);
  return true;
}

// ---------------------------------------------------------------------------
// Routes (FROZEN API CONTRACT shapes; dispatch table at handle_web below)
// ---------------------------------------------------------------------------

// GET / — the settings page: zlib-deflate stream straight from rodata in
// <=512 B chunks (no RAM copy). Until task 6 generates web/web_page.h:
// 503 {"ok":false,"error":"page_not_built"}. No auth (the page has no secrets;
// sign-in is client-side — plan D1). Revalidated on every load
// (Cache-Control: no-cache) against PAGE_ETAG, the page hash web_page.h
// carries: an If-None-Match equal to it answers 304 with no body, so a
// reload costs one round trip instead of the ~60 KB page.
inline bool route_page(int fd, const char *head) {
#if WEBUI_PAGE_BUILT
  if (trim_ws(geekdisp::header(head, "If-None-Match")) == PAGE_ETAG) {
    char nm[160];
    const int n = snprintf(nm, sizeof(nm),
                           "HTTP/1.1 304 Not Modified\r\nETag: %s\r\nCache-Control: no-cache\r\n"
                           "Connection: close\r\n\r\n",
                           PAGE_ETAG);
    geekdisp::send_all(fd, nm, (size_t) n);
    return true;
  }
  char hdr[256];
  const int n = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                         "Content-Encoding: deflate\r\nContent-Length: %u\r\n"
                         "Cache-Control: no-cache\r\nETag: %s\r\nConnection: close\r\n\r\n",
                         (unsigned) PAGE_DEFLATED_LEN, PAGE_ETAG);
  geekdisp::send_all(fd, hdr, (size_t) n);
  const uint8_t *p = PAGE_DEFLATED;
  size_t left = PAGE_DEFLATED_LEN;
  while (left > 0) {
    const size_t chunk = left < 512 ? left : 512;
    geekdisp::send_all(fd, (const char *) p, chunk);  // rodata, no copy; send() failure just truncates
    p += chunk;
    left -= chunk;
  }
#else
  (void) head;
  respond(fd, 503, json_err(slug::kPageNotBuilt));
#endif
  return true;
}

// GET /favicon.ico — 204 No Content keeps browser consoles quiet. No auth.
inline bool route_favicon(int fd) {
  static const char kResp[] =
      "HTTP/1.1 204 No Content\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
  geekdisp::send_all(fd, kResp, sizeof(kResp) - 1);
  return true;
}

// The client's IPv4 address (network byte order), the lockout table key; 0
// ("unknown", one shared entry) if getpeername fails. geekdisp listens on an
// AF_INET socket, so the peer is always a sockaddr_in.
inline uint32_t peer_ipv4(int fd) {
  struct sockaddr_in sa {};
  socklen_t len = sizeof(sa);
  if (::getpeername(fd, (struct sockaddr *) &sa, &len) != 0 || sa.sin_family != AF_INET) return 0;
  return sa.sin_addr.s_addr;
}

// POST /api/login and /api/recover: the body must be declared
// application/json, else 415 bad_content_type (a cross-site page can only
// send that type after a CORS preflight, which the clock never grants — so a
// foreign page cannot drive these unauthenticated routes). true = rejected.
inline bool reject_non_json(int fd, const char *head) {
  if (content_type_is_json(geekdisp::header(head, "Content-Type"))) return false;
  respond(fd, 415, json_err(slug::kBadContentType));
  return true;
}

// POST /api/login {"username","password"} — no auth (this IS the auth).
// Order (plan D1 + task 2a semantics): Content-Type check (415
// bad_content_type); then the lockout check for THIS client's IP (423 locked +
// retry_after_s); then body/JSON/username (400 bad_request); then the password
// against NVS, constant-time; failure -> lockout_on_failure for the client's
// IP -> 401 bad_credentials + tries_left (423 locked when this failure trips
// a lock); success -> lockout_on_success (frees the client's entry) +
// esp_fill_random(16) -> session token + Set-Cookie (session cookie: no
// Max-Age; HttpOnly; SameSite=Strict; Path=/) + {"ok":true}. An empty stored
// password (NVS unreadable) never matches. The lockout (webui_logic
// LockoutTable) is per client IP — one host's failures do not lock out the
// others — with a global ceiling of 20 failures per rolling 60 s across all
// clients (60 s lock for everyone): at most 20 failed password checks per
// rolling 60 s however many addresses an attacker uses; in exchange a LAN host can
// keep the owner locked out for as long as it keeps failing (a cross-site
// page cannot: application/json only). A locked or recently failing entry
// is never evicted; when no slot is free or idle, a new client gets 423 too.
inline bool route_login(int fd, const char *head, const char *&pre, size_t &pre_len) {
  if (reject_non_json(fd, head)) return true;
  const uint64_t now = now_ms64();  // the lockout uses the never-wrapping clock too; this
                                    // early `now` only serves the pre-check (locks only relax)
  const uint32_t ip = peer_ipv4(fd);
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    const bool locked = lockout_locked(G.lockout, ip, now);
    const uint32_t retry = lockout_retry_after_s(G.lockout, ip, now);
    xSemaphoreGive(G.lock);
    if (locked) {
      respond(fd, 423, json_err_retry_after(slug::kLocked, retry));
      return true;
    }
  }
  std::string body;
  if (!read_json_body(fd, head, pre, pre_len, body)) {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  std::string user, pass;
  if (!json_get_string(body, "username", user) || !json_get_string(body, "password", pass)) {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  if (user != "admin") {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  const std::string pw = geekdisp::nvs_read_password();
  const bool ok = !pw.empty() && geekdisp::equal_ct(pass, pw);
  uint32_t retry = 0;
  int tries = 0;
  bool now_locked = false;
  char tok[33] = {0};
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    // A FRESH time for the outcome: the body read above can take seconds, and
    // a stale `now` would date the failure (and every lock it starts) early.
    const uint64_t t_done = now_ms64();
    if (ok) {
      lockout_on_success(G.lockout, ip);
      uint8_t rand16[16];
      esp_fill_random(rand16, sizeof(rand16));
      sessions_issue(G.sessions, rand16, t_done, tok);
    } else {
      lockout_on_failure(G.lockout, ip, t_done);
      now_locked = lockout_locked(G.lockout, ip, t_done);
      retry = lockout_retry_after_s(G.lockout, ip, t_done);
      tries = lockout_tries_left(G.lockout, ip);
    }
    xSemaphoreGive(G.lock);
  }
  if (!ok) {
    if (now_locked)
      respond(fd, 423, json_err_retry_after(slug::kLocked, retry));
    else
      respond(fd, 401, json_err_tries_left(slug::kBadCredentials, tries));
    return true;
  }
  const std::string cookie = std::string("Set-Cookie: ") + kCookieName + "=" + tok +
                             "; HttpOnly; SameSite=Strict; Path=/\r\n";
  respond(fd, 200, json_ok(), cookie.c_str());
  return true;
}

// POST /api/recover — NO auth (the forgotten-password path): Content-Type
// must be application/json (415 bad_content_type); rate-limited to one per
// kRecoverMinMs = 60 s, the overlay's own length, so the password is never on
// screen longer than one overlay per minute (429 rate_limited +
// retry_after_s); otherwise sets geekdisp::S.show_pw_req (the loop shows the
// password overlay for 60 s, plan D5 — task 3 consumes the edge) and answers
// {"ok":true}. The body is ignored.
inline bool route_recover(int fd, const char *head) {
  if (reject_non_json(fd, head)) return true;
  const uint32_t now = now_ms();
  uint32_t elapsed = 0;
  bool limited = false;
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    // last_show_ms == 0 means "never shown": the first request is always
    // allowed, even within 60 s of boot. Unsigned arithmetic is wrap-safe.
    elapsed = now - G.last_show_ms;
    limited = G.last_show_ms != 0 && elapsed < kRecoverMinMs;
    if (!limited) G.last_show_ms = now;
    xSemaphoreGive(G.lock);
  }
  if (limited) {
    respond(fd, 429, json_err_retry_after(slug::kRateLimited, (kRecoverMinMs - elapsed + 999) / 1000));
    return true;
  }
  geekdisp::S.show_pw_req = true;  // atomic; the loop consumes the edge (task 3)
  respond(fd, 200, json_ok());
  return true;
}

// GET /api/status — the frozen contract shape. Fields task 3 has not wired yet
// come from G.status defaults (face "" / render_as "" / chip_temp_c null /
// ha_connected false / ssid "" signal null connected false / image false).
// wifi: {"ssid":<associated AP's SSID or "">,"signal":<dBm int, or null when
// not connected or no valid reading>,"connected":<bool>,"ap_ssid":<the
// fallback hotspot's SSID, kApSsid — the same value /api/wifi reports, so the
// page can show it without fetching /api/wifi and its AP password>}. name/ip/firmware/
// uptime_s/free_heap are computed here. chip_temp_c is formatted with
// append_x10 (integer arithmetic, no printf %f). "stack_free" (an
// addition beyond the frozen shape; the page ignores unknown fields) is the
// geekdisp server task's stack high-water mark in bytes (ESP-IDF FreeRTOS
// counts stack in bytes), -1 if the task handle is missing.
inline bool route_status(int fd, const char *head) {
  if (!require_session(fd, head)) return true;  // status carries ssid/IP/heap — gated (plan D1)
  int16_t temp_x10;
  bool temp_valid, ha_connected, image, wifi_connected, rssi_valid;
  int16_t rssi;
  int8_t face, render_as;
  char ssid[33];
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    temp_x10 = G.status.chip_temp_x10.load();
    temp_valid = G.status.chip_temp_valid.load();
    ha_connected = G.status.ha_connected.load();
    rssi = G.status.wifi_rssi.load();
    wifi_connected = G.status.wifi_connected.load();
    rssi_valid = G.status.wifi_rssi_valid.load();
    face = G.status.face.load();
    render_as = G.status.render_as.load();
    image = G.status.image.load();
    memcpy(ssid, G.status.wifi_ssid, sizeof(ssid));
    xSemaphoreGive(G.lock);
  }
  std::string out = "{\"name\":\"SD Pro Clock\",\"ip\":\"";
  out += json_escape(local_ip());
  out += "\",\"firmware\":\"";
  out += json_escape(firmware_label());
  out += "\",\"wifi\":{\"ssid\":\"";
  out += json_escape(std::string(ssid));
  out += "\",\"signal\":";
  out += (wifi_connected && rssi_valid) ? std::to_string((int) rssi) : std::string("null");
  out += ",\"connected\":";
  out += wifi_connected ? "true" : "false";
  out += ",\"ap_ssid\":\"";
  out += json_escape(kApSsid);
  out += "\"},\"uptime_s\":";
  out += std::to_string((unsigned long) (now_ms() / 1000));
  out += ",\"free_heap\":";
  out += std::to_string((unsigned long) esp_get_free_heap_size());
  out += ",\"min_free_heap\":";
  out += std::to_string((unsigned long) esp_get_minimum_free_heap_size());
  out += ",\"largest_free_block\":";
  out += std::to_string((unsigned long) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  out += ",\"chip_temp_c\":";
  append_x10_or_null(out, temp_valid, temp_x10);
  out += ",\"ha_connected\":";
  out += ha_connected ? "true" : "false";
  out += ",\"face\":\"";
  out += face_name(face);
  out += "\",\"render_as\":\"";
  out += render_as_name(render_as);
  out += "\",\"image\":";
  out += image ? "true" : "false";
  out += ",\"stack_free\":";
  out += geekdisp::S.task != nullptr
             ? std::to_string((unsigned long) uxTaskGetStackHighWaterMark(geekdisp::S.task))
             : std::string("-1");
  out += "}";
  respond(fd, 200, out);
  return true;
}

// GET /api/settings — the frozen contract shape (key order frozen); the
// assembler settings_json() is shared with the backup route.
inline bool route_settings_get(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  respond(fd, 200, settings_json());
  return true;
}

// POST /api/settings <subset of the GET shape> — body -> json_settings_leaves
// -> the SAME atomic validate+apply helper as restore (apply_settings_leaves:
// one bad leaf rejects the whole request, nothing is staged) ->
// {"ok":true,"changed":[applied leaf names]}. Errors (task 3a decision 3):
// shape/structural problem -> 400 bad_value WITHOUT the field key; a bad leaf
// -> 400 bad_value + field. An unreadable/oversized body -> 400 bad_request
// (the generic slug the sibling POST routes use; the contract lists no other
// request-level error). Entity fields are queued for the loop (G.pending);
// night.*/cycle.* land in G + NVS at once (the loop reads G every tick — no
// pending flags for them).
inline bool route_settings_post(int fd, const char *head, const char *&pre, size_t &pre_len) {
  if (!require_session(fd, head)) return true;
  std::string body;
  if (!read_json_body(fd, head, pre, pre_len, body)) {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  const SettingsLeaves lv = json_settings_leaves(body);
  if (!lv.ok) {
    respond(fd, 400, lv.error_field.empty() ? json_err(slug::kBadValue)
                                            : json_err_field(slug::kBadValue, lv.error_field));
    return true;
  }
  std::vector<std::string> changed;
  std::string bad_field;
  if (!apply_settings_leaves(lv, changed, bad_field)) {
    respond(fd, 400, json_err_field(slug::kBadValue, bad_field));
    return true;
  }
  respond(fd, 200, json_ok_changed(changed));
  return true;
}

// GET /api/weather — from G.weather (loop-refreshed; temps are stored already
// converted, x10 int, in the DISPLAY unit) + G.weather_entity. !has_data
// answers the contract's empty shape (cond/wind_unit "", values null).
// updated_ago_s = (now - changed_ms)/1000, null when !has_data or changed_ms
// is 0 (never updated); the unsigned subtraction is millis-wrap-safe.
// No printf %f anywhere: the x10 values format via append_x10 (one decimal).
inline bool route_weather(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  WeatherSnap w;
  const char *entity;
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    w = G.weather;
    entity = G.weather_entity;  // points at a program-lived literal (init)
    xSemaphoreGive(G.lock);
  }
  std::string out = "{\"entity\":\"";
  out += json_escape(entity);
  out += "\",\"has_data\":";
  out += w.has_data ? "true" : "false";
  out += ",\"cond\":\"";
  out += w.has_data ? json_escape(std::string(w.cond)) : std::string();
  out += "\",\"temp\":";
  append_x10_or_null(out, w.has_data && w.temp_valid, w.temp_x10);
  out += ",\"humidity\":";
  append_x10_or_null(out, w.has_data && w.humidity_valid, w.humidity_x10);
  out += ",\"wind\":";
  append_x10_or_null(out, w.has_data && w.wind_valid, w.wind_x10);
  out += ",\"wind_unit\":\"";
  out += w.has_data ? json_escape(std::string(w.wind_unit)) : std::string();
  out += "\",\"el\":";
  append_x10_or_null(out, w.has_data && w.el_valid, w.el_x10);
  out += ",\"updated_ago_s\":";
  if (w.has_data && w.changed_ms != 0) {
    out += std::to_string((now_ms() - w.changed_ms) / 1000);
  } else {
    out += "null";
  }
  out += "}";
  respond(fd, 200, out);
  return true;
}

// POST /api/system/restart — respond {"ok":true} FIRST, then set
// geekdisp::S.reboot_req; the loop's existing line (yaml interval) reboots
// ~100 ms later, so the response always reaches the client before the reset.
inline bool route_restart(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  respond(fd, 200, json_ok());
  geekdisp::S.reboot_req = true;
  return true;
}

// GET /api/system/backup — the settings object wrapped as
// {"version":1,"settings":{...}} with a Content-Disposition attachment.
// Settings ONLY: no Wi-Fi credentials, no password — by construction, since
// the body is the frozen settings shape and nothing else (plan D4).
inline bool route_backup(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  const std::string body = std::string("{\"version\":1,\"settings\":") + settings_json() + "}";
  const char *extra = "Content-Disposition: attachment; filename=\"sd-pro-clock-backup.json\"\r\n";
  respond(fd, 200, body, extra);
  return true;
}

// POST /api/system/restore {"version":1,"settings":{...}} — version must be 1
// AND "settings" must be a JSON object, else 400 bad_backup (an unreadable or
// oversized body is a bad backup too — the contract lists no other envelope
// error). The inner object then goes through the SAME validate+apply helper
// as POST /api/settings (task 3a decision 5): leaf errors are 400 bad_value
// [+ field]; success {"ok":true,"changed":[...]}. kJsonBodyCap (1024) fits
// the ~400 B restore bodies. A backup's cycle.show_for 3 (the old Dashboard
// choice, no longer offered) is restored as 0 instead of being rejected.
inline bool route_restore(int fd, const char *head, const char *&pre, size_t &pre_len) {
  if (!require_session(fd, head)) return true;
  std::string body;
  if (!read_json_body(fd, head, pre, pre_len, body)) {
    respond(fd, 400, json_err(slug::kBadBackup));
    return true;
  }
  long version = 0;
  std::string sub;
  if (!json_get_number(body, "version", version) || version != 1 ||
      !json_get_object(body, "settings", sub)) {
    respond(fd, 400, json_err(slug::kBadBackup));
    return true;
  }
  SettingsLeaves lv = json_settings_leaves(sub);
  if (!lv.ok) {
    respond(fd, 400, lv.error_field.empty() ? json_err(slug::kBadValue)
                                            : json_err_field(slug::kBadValue, lv.error_field));
    return true;
  }
  for (auto &lf : lv.leaves)
    if (lf.first == "cycle.show_for" && lf.second == 3) lf.second = 0;
  std::vector<std::string> changed;
  std::string bad_field;
  if (!apply_settings_leaves(lv, changed, bad_field)) {
    respond(fd, 400, json_err_field(slug::kBadValue, bad_field));
    return true;
  }
  respond(fd, 200, json_ok_changed(changed));
  return true;
}

// POST /api/system/reset — stage EVERY plan-D4 default: entity fields ->
// G.pending (the loop applies + publishes to HA); G.night/G.cycle -> the
// defaults directly under G.lock + NVS-save outside it. Answers
// {"ok":true,"changed":[all 23 leaf names]} in the contract's key order.
// Brightness 70 is the owner default (ruling 2026-12-15; plan D4's 100 "full"
// predates the kBrightnessCap=80 cap): the loop applies 70/99.0f and
// user_brightness settles at 70 — the 0-cap GET contract holds. The NVS
// brightness is saved as 70 right here (the loop's debounced save would also
// land it ~5 s later; NVS skips the identical write). The vector is
// stack/heap (no static RAM).
inline bool route_reset(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  NightSettings night_copy;
  CycleSettings cycle_copy;
  {
    xSemaphoreTake(G.lock, portMAX_DELAY);
    Pending &p = G.pending;
    p.face = true;         p.face_v = 3;    // Cycle
    p.bg = true;           p.bg_v = 0;
    p.no_data_fun = true;  p.no_data_fun_v = 0;
    p.icon_white = true;   p.icon_white_v = 0;
    p.wlayout = true;      p.wlayout_v = 0;
    p.design = true;       p.design_v = 0;
    p.around = true;       p.around_v = 0;
    p.fps = true;          p.fps_v = kFpsDefault;  // 8
    p.night_rate = true;   p.night_rate_v = 1;
    p.pause_dim = true;    p.pause_dim_v = 1;
    p.hour12 = true;       p.hour12_v = 0;
    p.fahrenheit = true;   p.fahrenheit_v = 0;
    p.brightness = true;   p.brightness_v = 70;   // owner default (was 100 under plan D4)
    G.night = NightSettings();  // off, window [0,0), brightness 10
    G.cycle = CycleSettings();  // 10 s, all four faces, show_for 0
    night_copy = G.night;
    cycle_copy = G.cycle;
    xSemaphoreGive(G.lock);
  }
  nvs_save_night(night_copy);  // OUTSIDE G.lock
  nvs_save_cycle(cycle_copy);
  nvs_save_brightness(70);     // spec 8.2: the reset default survives a restart at once
  const std::vector<std::string> all(std::begin(kSettingNames), std::end(kSettingNames));  // contract order
  respond(fd, 200, json_ok_changed(all));
  return true;
}

// GET /api/security/host — session-gated reveal of the geekmagic-hacs host
// string. (The frozen contract line shows {"host":...}; the task 2b brief
// specifies {"ok":true,"host":...} — json_ok_host; the page reads either.)
// The host string carries the plaintext password, so a session is as good as
// the password while it lives: sessions expire (1 h idle / 24 h), and a
// password change or the HA reset button revokes the others.
inline bool route_host(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  respond(fd, 200, json_ok_host(host_string(geekdisp::nvs_read_password())));
  return true;
}

// POST /api/security/logout_all — every session dies, including the caller's;
// the cookie is cleared with Max-Age=0.
inline bool route_logout_all(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  xSemaphoreTake(G.lock, portMAX_DELAY);
  sessions_revoke_all(G.sessions);
  xSemaphoreGive(G.lock);
  const std::string clear = std::string("Set-Cookie: ") + kCookieName +
                            "=; Max-Age=0; HttpOnly; SameSite=Strict; Path=/\r\n";
  respond(fd, 200, json_ok(), clear.c_str());
  return true;
}

// POST /api/security/password {"current","new","confirm"} — session-gated.
// Order per the brief: current constant-time vs NVS (401 bad_current);
// validate_password(new) (400 bad_password); new != confirm (400
// confirm_mismatch); else persist + rebuild S.auth under S.lock, revoke every
// OTHER session (the caller stays signed in), and answer
// {"ok":true,"host":"admin:<new>@<ip>"} (the host carries the NEW password so
// the page can copy it immediately). An NVS write failure answers 400
// bad_request and leaves the old credential and every session in place.
inline bool route_password(int fd, const char *head, const char *&pre, size_t &pre_len) {
  if (!require_session(fd, head)) return true;
  std::string body;
  if (!read_json_body(fd, head, pre, pre_len, body)) {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  std::string cur, nw, conf;
  if (!json_get_string(body, "current", cur) || !json_get_string(body, "new", nw) ||
      !json_get_string(body, "confirm", conf)) {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  const std::string pw = geekdisp::nvs_read_password();
  if (pw.empty() || !geekdisp::equal_ct(cur, pw)) {
    respond(fd, 401, json_err(slug::kBadCurrent));
    return true;
  }
  if (validate_password(nw.data(), nw.size()) != kPasswordOk) {
    respond(fd, 400, json_err(slug::kBadPassword));
    return true;
  }
  if (nw != conf) {
    respond(fd, 400, json_err(slug::kConfirmMismatch));
    return true;
  }
  if (!geekdisp::set_password(nw)) {  // NVS write + S.auth rebuild under S.lock
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  const std::string tok = parse_cookie(geekdisp::header(head, "Cookie"), kCookieName);
  xSemaphoreTake(G.lock, portMAX_DELAY);
  sessions_revoke_except(G.sessions, tok.c_str());
  xSemaphoreGive(G.lock);
  respond(fd, 200, json_ok_host(host_string(nw)));
  return true;
}

// Revokes every web session after the password was reset to the display key
// outside the web UI (the Home Assistant "Reset web password" button: the
// yaml calls this after a successful geekdisp::reset_password()). Runs on
// the LOOP task; G.sessions is guarded by G.lock. A no-op before init().
inline void on_password_reset() {
  if (G.lock == nullptr) return;
  xSemaphoreTake(G.lock, portMAX_DELAY);
  sessions_revoke_all(G.sessions);
  xSemaphoreGive(G.lock);
}

// ---------------------------------------------------------------------------
// Wi-Fi routes (plan D6, task 4). <esp_wifi.h> is included at the top of this
// file (and the yaml lists it as a system include for the frame interval —
// same translation unit, include-guarded).
// ---------------------------------------------------------------------------

// GET /api/wifi — {"current_ssid":…,"connected":…,"ap_ssid":"SD-Pro-Clock",
// "ap_password":…}. current_ssid: the SSID of the access point the station is
// associated with right now, "" when not associated (G.status.wifi_ssid, which
// the yaml interval fills from esp_wifi_sta_get_ap_info — NOT the configured
// SSID, which would show a network the clock is failing to join); connected:
// G.status.wifi_connected. ap_ssid: kApSsid, hardcoded to match the yaml's
// wifi:ap block (ssid "SD-Pro-Clock"); the yaml is not webui's to read, so the
// coupling is by comment only — change BOTH together. ap_password: G.ap_password (set once by init() from the yaml
// secret; a program-lived literal — plan D6 passes it for exactly this route).
inline bool route_wifi_get(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  char ssid[33];
  bool connected;
  xSemaphoreTake(G.lock, portMAX_DELAY);
  memcpy(ssid, G.status.wifi_ssid, sizeof(ssid));
  connected = G.status.wifi_connected.load();
  xSemaphoreGive(G.lock);
  ssid[32] = 0;  // defensive: the writer NUL-terminates
  std::string out = "{\"current_ssid\":\"";
  out += json_escape(std::string(ssid));
  out += "\",\"connected\":";
  out += connected ? "true" : "false";
  out += ",\"ap_ssid\":\"";
  out += json_escape(kApSsid);
  out += "\",\"ap_password\":\"";
  out += json_escape(G.ap_password != nullptr ? G.ap_password : "");
  out += "\"}";
  respond(fd, 200, out);
  return true;
}

// Bounded equality of two scan-record ssid fields (the 33-byte field is not
// NUL-guaranteed in general; cap at the 32-byte SSID maximum — a record whose
// ssid fills all 32 bytes compares equal only to another such record).
inline bool scan_ssid_eq(const uint8_t *a, const uint8_t *b) {
  for (size_t i = 0; i < 32; ++i) {
    if (a[i] != b[i]) return false;
    if (a[i] == 0) return true;
  }
  return true;
}

// POST /api/wifi/scan — {"networks":[{"ssid":…,"rssi":…,"secure":…},…]}.
// Takes 2-4 s: the BLOCKING esp_wifi_scan_start(NULL,true) runs ON THE SERVER
// TASK (plan D6) — the loop task and the display are unaffected (separate
// tasks). The radio leaves the home channel per scan channel, so a brief
// connection hiccup is possible; the driver reconnects and the SD-Pro-Clock
// AP is the fallback. ESPHome's own SCAN_DONE handler observes this scan's
// event and stores the results in its lock-protected scan_result_; idle-
// connected it consumes nothing there, and the data is genuine environment
// data its retry logic would collect anyway.
//
// RAM decision (task 4 brief): the records are a STATIC array of
// kScanMaxRecords (12 x 92 B = 1,104 B, inside the ~1.2 KB criterion) — see
// the constant's comment for the full rationale + trade-off. The driver sorts
// by RSSI descending, so the slots receive the 12 STRONGEST records; the
// dedupe below keeps the first (strongest) occurrence of each ssid, and a
// defensive index-sort re-establishes the order regardless of driver order.
// Hidden SSIDs do not appear (the default scan config has show_hidden=false).
inline bool route_wifi_scan(int fd, const char *head) {
  if (!require_session(fd, head)) return true;
  static wifi_ap_record_t recs[kScanMaxRecords];
  if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
    // Scan failure (ESP_FAIL / ESP_ERR_WIFI_STATE while the driver is
    // connecting / radio not up) -> 409 {"ok":false,"error":"busy"}. The
    // frozen contract lists no scan error; "busy" is the contract's existing
    // busy slug and 409 its natural code — the page shows its generic inline
    // error (task 4 brief: document the choice).
    respond(fd, 409, json_err(slug::kBusy));
    return true;
  }
  uint16_t num = 0;
  if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0) {
    // Nothing retrievable (the scan itself succeeded): free any driver-held
    // list defensively and answer the contract's empty list.
    esp_wifi_clear_ap_list();
    respond(fd, 200, "{\"networks\":[]}");
    return true;
  }
  uint16_t cap = kScanMaxRecords;  // in: capacity; out: records actually returned
  if (esp_wifi_scan_get_ap_records(&cap, recs) != ESP_OK) {
    esp_wifi_clear_ap_list();  // the list may still be held by the driver
    respond(fd, 409, json_err(slug::kBusy));
    return true;
  }
  // (get_ap_records freed the driver's scan list — no clear needed here.)

  // Dedupe by ssid keeping the STRONGEST rssi: the driver's list is
  // RSSI-descending, so the FIRST occurrence of each ssid is the strongest.
  // Compact the survivors in place (n_out <= i, so the write never precedes
  // the read of recs[i]; their relative order is preserved).
  uint16_t n_out = 0;
  for (uint16_t i = 0; i < cap; ++i) {
    bool dup = false;
    for (uint16_t j = 0; j < n_out; ++j)
      if (scan_ssid_eq(recs[j].ssid, recs[i].ssid)) { dup = true; break; }
    if (dup) continue;
    recs[n_out++] = recs[i];
  }
  // Defensive sort by RSSI descending (the driver documents the list as
  // already sorted; this guarantees the contract order regardless). Index
  // sort — no 92-byte record moves on the 4 KB task stack.
  uint8_t order[kScanMaxRecords];
  for (uint16_t i = 0; i < n_out; ++i) order[i] = (uint8_t) i;
  for (uint16_t i = 1; i < n_out; ++i) {
    const uint8_t k = order[i];
    uint16_t j = i;
    while (j > 0 && recs[order[j - 1]].rssi < recs[k].rssi) {
      order[j] = order[j - 1];
      --j;
    }
    order[j] = k;
  }
  std::string out = "{\"networks\":[";
  for (uint16_t i = 0; i < n_out; ++i) {
    const wifi_ap_record_t &r = recs[order[i]];
    char ssid[33];
    size_t sl = 0;
    while (sl < 32 && r.ssid[sl] != 0) sl++;  // bounded copy (33-byte field)
    memcpy(ssid, r.ssid, sl);
    ssid[sl] = 0;
    if (i) out += ',';
    out += "{\"ssid\":\"";
    out += json_escape(std::string(ssid));
    out += "\",\"rssi\":";
    out += std::to_string((int) r.rssi);
    out += ",\"secure\":";
    out += (r.authmode != WIFI_AUTH_OPEN) ? "true" : "false";
    out += "}";
  }
  out += "]}";
  respond(fd, 200, out);
  return true;
}

// POST /api/wifi/join {"ssid","password"} — validate -> {"ok":true,
// "restarting":true} -> stage the credentials in G (join_pending) for the LOOP
// task, which persists them via WiFiComponent::save_wifi_sta (ESPHome's
// preference store, the old captive portal's mechanism) and then reboots.
//
// !! PERSISTENCE VERIFICATION (task 4 brief / plan D6 — findings in
// task-4-report.md §1, kept because they explain WHY this route does NOT use
// esp_wifi_set_config): esp_wifi_set_config does NOT persist across a reboot
// here. CONFIG_ESP_WIFI_NVS_ENABLED=y, but ESPHome's WiFi component calls
// esp_wifi_set_storage(WIFI_STORAGE_RAM) after EVERY esp_wifi_init
// (wifi_component_esp_idf.cpp) — "All configuration will only store in the
// memory" (esp_wifi_types_generic.h). The credentials this device runs on were
// persisted by the OLD captive portal through ESPHome's OWN preference store
// (WiFiComponent::save_wifi_sta -> SavedWifiSettings in global_preferences,
// reloaded by WiFiComponent::start() at every boot — which is also why the yaml
// needs no sta: block). A direct set_config + reboot would NOT only fail to
// save the new network: start() would re-apply the OLD saved settings and
// REVERT to the old network. Hence save_wifi_sta (the portal's own mechanism)
// — landed by the orchestrator fix round on 2026-12-14 (T4 correctly STOPped
// at 503 "unavailable" per its brief until then; see the route body for the
// coupling caveat and the recovery path).
inline bool route_wifi_join(int fd, const char *head, const char *&pre, size_t &pre_len) {
  if (!require_session(fd, head)) return true;
  std::string body;
  if (!read_json_body(fd, head, pre, pre_len, body)) {
    respond(fd, 400, json_err(slug::kBadRequest));
    return true;
  }
  std::string ssid, pw;
  if (!json_get_string(body, "ssid", ssid) || !json_get_string(body, "password", pw)) {
    respond(fd, 400, json_err(slug::kBadRequest));  // malformed body (the page
    return true;                                    // always sends both fields)
  }
  if (!validate_ssid(ssid.data(), ssid.size())) {
    respond(fd, 400, json_err(slug::kBadSsid));
    return true;
  }
  if (!validate_wifi_password(pw.data(), pw.size())) {
    respond(fd, 400, json_err(slug::kBadPassword));
    return true;
  }
  // Persistence (orchestrator fix round, 2026-12-14 — mechanism per task-4-report §1):
  // ESPHome's OWN preference store, exactly how the old captive portal persisted —
  // save_wifi_sta writes SavedWifiSettings, syncs the preference immediately and
  // flags the credentials for the WiFi state machine. The driver's set_config path
  // is inert here (ESPHome forces WIFI_STORAGE_RAM after esp_wifi_init), which is
  // why neither this route nor the loop calls it.
  // THREAD SAFETY (fix round 2026-12-15): save_wifi_sta must NOT run on this
  // task — it touches ESPHome's unlocked pending-preference vector and the
  // WiFiComponent state the loop task owns. The route only validates and stages
  // ssid/password in G under G.lock (AFTER the response is written, so the
  // reply is already out when the loop picks it up); the yaml interval consumes
  // join_pending in its pending-copy block, calls save_wifi_sta on the loop
  // task, zeroes its password copy and sets geekdisp::S.reboot_req (the next
  // tick reboots — >= 100 ms after this response).
  // The reboot makes the join clean: WiFiComponent::start() reloads the saved
  // settings at boot and connects; wrong credentials -> join fails -> the
  // SD-Pro-Clock AP opens (existing wifi:ap config) -> owner rejoins via the
  // hotspot and retries.
  // COUPLING CAVEAT (re-check on any ESPHome update or wifi-yaml change): the
  // SavedWifiSettings layout and the FIXED preference hash 88491487UL — the hash
  // becomes App.get_config_version_hash() the moment a `sta:` block is ever added
  // to the yaml (wifi_component.cpp), which would orphan these saved settings.
  if (esphome::wifi::global_wifi_component == nullptr) {
    respond(fd, 503, json_err(slug::kUnavailable));  // defensive; cannot happen post-setup
    return true;
  }
  respond(fd, 200, json_ok_restarting());  // respond BEFORE staging (the loop reboots after)
  xSemaphoreTake(G.lock, portMAX_DELAY);
  memcpy(G.join_ssid, ssid.data(), ssid.size());  // validated: 1..32 bytes, no NUL
  G.join_ssid[ssid.size()] = 0;
  memcpy(G.join_pw, pw.data(), pw.size());        // validated: 0 or 8..63 bytes, no NUL
  G.join_pw[pw.size()] = 0;
  G.join_pending = true;
  xSemaphoreGive(G.lock);
  return true;
}

// ---------------------------------------------------------------------------
// Firmware upload (plan D7, task 4) — streamed OTA, session-gated.
//
// SAFETY MODEL (review focus 4): an interrupted/oversize/bad-magic upload can
// NEVER leave the device unbootable. esp_ota_set_boot_partition + reboot_req
// happen ONLY after esp_ota_end returned ESP_OK (the image is validated);
// every earlier failure aborts the OTA handle and leaves otadata selecting
// the CURRENT firmware. Multipart parsing mirrors geekdisp::handle_upload
// (boundary from Content-Type; part headers read until the blank line; then
// the body streams) — but to the OTA partition instead of the spiffs ring,
// with HEAP buffers (the plan D3 shared 2 KB static buffer is geekdisp's and
// is not reachable from here; no new static RAM), and with a SLIDING tail
// buffer instead of handle_upload's read-back-from-flash trick (the OTA
// target cannot be read back mid-write the way the ring can). The stream
// state machine itself is webui_logic::ota_stream (host-tested); this route
// supplies the socket + esp_ota_* calls and maps its result to a response.
//
// ABORT-PATH MAP (every failure -> what the device does):
//   no/invalid boundary / no Content-Length / headers oversized / not field "file"
//       -> 400 bad_request; OTA never opened; device unchanged.
//   Content-Length > partition size + kOtaBodySlack -> 413 too_large BEFORE
//       writing anything; OTA never opened; device unchanged. (The body
//       carries ~200 B of multipart headers/boundaries, so the early check
//       allows 1 KB of slack over the partition; the exact file-size check
//       repeats in the stream loop and esp_ota_write bounds the image.)
//   no update partition / malloc failure / esp_ota_begin failure /
//   esp_ota_write failure -> 503 update_failed (device-side errors; the
//       frozen contract lists no slug for them — the page shows its generic
//       HTTP error); OTA aborted where opened; device unchanged.
//   first file byte != 0xE9 -> 400 bad_image; checked BEFORE esp_ota_begin
//       when phase 1 buffered file bytes (the common case — a bad file never
//       touches the partition); when phase 1 ended exactly at the header
//       boundary the check runs after the first read (the OTA is already open
//       -> esp_ota_abort; otadata untouched).
//   client disconnect mid-stream -> esp_ota_abort; NO response (socket dead);
//       otadata untouched; device boots the current firmware.
//   body exhausted (Content-Length) without a closing boundary ->
//       esp_ota_abort + 400 bad_image (truncated/malformed).
//   boundary found, file length 0 -> esp_ota_abort + 400 bad_image.
//   boundary found, file length > partition size (only a file within the
//       pre-check's slack can get here) -> esp_ota_abort + 413 too_large.
//   esp_ota_end failure (image validation failed) -> 400 bad_image; NO abort
//       (esp_ota_ops.h: the handle is freed regardless of the result — abort
//       would be a guaranteed ESP_ERR_NOT_FOUND no-op); the partial image
//       stays in the update partition, otadata untouched -> current firmware.
//   esp_ota_end OK + esp_ota_set_boot_partition failure -> 503
//       update_failed; image written but NOT selected; otadata untouched ->
//       the device boots the CURRENT firmware; never reboot into an
//       unselected slot.
//   success -> respond {"ok":true,"restarting":true} FIRST, then reboot_req
//       (the loop reboots ~100 ms later).
// Statuses: 200, 400 bad_request / bad_image, 401, 413 too_large, 503
// update_failed. Early error replies are sent before the body is consumed;
// geekdisp drains the unread request bytes before closing, so they reach
// the client instead of being lost to a TCP reset.
//
// ROLLBACK STORY (task 4 brief): CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y in
// this build's sdkconfig and USE_OTA_ROLLBACK is defined (ESPHome's ota
// component), so ESPHome's arch_init() does NOT mark the running app valid
// (esp32/hal.cpp); the safe_mode component marks it valid once the boot
// has run for boot_is_good_after (default 60 s). Consequences:
//  (a) for the first ~60 s after booting a NEWLY flashed image the running
//      app is ESP_OTA_IMG_PENDING_VERIFY and esp_ota_begin fails with
//      ESP_ERR_OTA_ROLLBACK_INVALID_STATE -> this route answers 503
//      update_failed (nothing written; retry a minute later). After a
//      normal boot (or once confirmed) begin works;
//  (b) after the reboot the new image stays pending until safe_mode
//      confirms it; an image that crashes or reboots before then is rolled
//      back by the bootloader. Rollback is the SECOND safety net —
//      esp_ota_end validation is the first.
// ---------------------------------------------------------------------------

// webui_logic::ota_stream's IO: the socket (through geekdisp::read_some, so
// the header-read leftovers come first) and the esp_ota_* calls.
struct OtaIo {
  int fd;
  const char *&pre;
  size_t &pre_len;
  const esp_partition_t *next;
  esp_ota_handle_t ota{0};
  int read(uint8_t *dst, size_t cap) { return geekdisp::read_some(fd, dst, cap, pre, pre_len); }
  // OTA_WITH_SEQUENTIAL_WRITES: esp_ota_write erases each sector just ahead
  // of the data instead of esp_ota_begin erasing the whole 1.25 MB slot up
  // front (seconds of flash erase on this server task while nothing streams);
  // the uploads are strictly sequential, which is what the mode requires.
  bool begin() { return esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &ota) == ESP_OK; }
  bool write(const uint8_t *p, size_t n) { return esp_ota_write(ota, p, n) == ESP_OK; }
  bool end() { return esp_ota_end(ota) == ESP_OK; }  // frees the handle either way
  void abort() { esp_ota_abort(ota); }
};

inline bool route_firmware(int fd, const char *head, const char *&pre, size_t &pre_len) {
  if (!require_session(fd, head)) return true;

  // Multipart pre-checks (mirror geekdisp::handle_upload). mp_boundary is
  // geekdisp's parameter parser ("" when missing/invalid; quotes stripped,
  // ends at ';' or whitespace); the stream searches for "\r\n--<boundary>".
  const std::string bparam = geekdisp::mp_boundary(geekdisp::header(head, "Content-Type"));
  if (bparam.empty()) {
    respond(fd, 400, json_err(slug::kBadRequest));  // not a multipart upload
    return true;
  }
  const std::string boundary = "\r\n--" + bparam;

  size_t remaining = strtoul(geekdisp::header(head, "Content-Length").c_str(), nullptr, 10);
  if (remaining == 0) {
    respond(fd, 400, json_err(slug::kBadRequest));  // no body / no Content-Length
    return true;
  }

  const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
  if (next == nullptr) {
    respond(fd, 503, json_err(slug::kUpdateFailed));  // no OTA slot: device misconfig
    return true;
  }
  if (remaining > next->size + kOtaBodySlack) {  // 413 BEFORE writing anything (plan D7)
    respond(fd, 413, json_err(slug::kTooLarge));
    return true;
  }

  // HEAP buffers, freed on EVERY path (task 4 brief: no new static RAM).
  uint8_t *chunk = (uint8_t *) malloc(kOtaChunkSize);
  uint8_t *tail = (uint8_t *) malloc(kOtaTailSize);
  if (chunk == nullptr || tail == nullptr) {
    free(chunk);
    free(tail);
    respond(fd, 503, json_err(slug::kUpdateFailed));
    return true;
  }

  // Early checks passed: answer a client's Expect: 100-continue, then lift
  // geekdisp's per-connection deadline (which bounds every other request)
  // for this upload only — the body takes minutes over this link.
  geekdisp::expect_continue(fd, head);
  geekdisp::extend_deadline_ms(180000);
  OtaIo io{fd, pre, pre_len, next};
  const int res = ota_stream(io, boundary, remaining, next->size, chunk, kOtaChunkSize, tail, kOtaTailSize);
  free(chunk);
  free(tail);
  switch (res) {
    case kOtaOk:
      // ONLY now commit the boot switch: respond FIRST, then the reboot
      // request (the loop reboots ~100 ms later; the client always gets the
      // response — same pattern as /api/system/restart).
      if (esp_ota_set_boot_partition(next) != ESP_OK) {
        respond(fd, 503, json_err(slug::kUpdateFailed));  // written but NOT selected
        break;                                            // -> current firmware boots
      }
      respond(fd, 200, json_ok_restarting());
      geekdisp::S.reboot_req = true;
      break;
    case kOtaBadRequest: respond(fd, 400, json_err(slug::kBadRequest)); break;
    case kOtaBadImage: respond(fd, 400, json_err(slug::kBadImage)); break;
    case kOtaTooLarge: respond(fd, 413, json_err(slug::kTooLarge)); break;
    case kOtaUpdateFailed: respond(fd, 503, json_err(slug::kUpdateFailed)); break;
    default: break;  // kOtaDisconnected: socket dead, no reply possible
  }
  return true;
}

// ---------------------------------------------------------------------------
// Dispatch + wiring
// ---------------------------------------------------------------------------

// The web dispatch hook (geekdisp::g_web). Exact (method, path) pairs only —
// anything else returns false and geekdisp's Basic-auth + SD_PRO dispatch
// handles it unchanged (so SD_PRO's /api/set never collides with webui's
// /api/settings, and unknown paths still 404 under Basic auth):
//
//   GET  /                          route_page          (no auth — the page has no secrets)
//   GET  /favicon.ico               route_favicon       (no auth)
//   POST /api/login                 route_login         (no auth — JSON only, per-IP + global lockout)
//   POST /api/recover               route_recover       (no auth — JSON only, 60 s rate limit)
//   GET  /api/status                route_status        (session)
//   GET  /api/settings              route_settings_get  (session)
//   POST /api/settings              route_settings_post (session)
//   GET  /api/weather               route_weather       (session)
//   POST /api/system/restart        route_restart       (session — responds before rebooting)
//   GET  /api/system/backup         route_backup        (session — attachment download)
//   POST /api/system/restore        route_restore       (session)
//   POST /api/system/reset          route_reset         (session — stages the D4 defaults)
//   GET  /api/security/host         route_host          (session)
//   POST /api/security/logout_all   route_logout_all    (session)
//   POST /api/security/password     route_password      (session)
//   GET  /api/wifi                  route_wifi_get      (session)
//   POST /api/wifi/scan             route_wifi_scan     (session — blocking scan, 2-4 s)
//   POST /api/wifi/join             route_wifi_join     (session — validate -> restarting
//                                                        -> the loop's save_wifi_sta + reboot)
//   POST /api/firmware              route_firmware      (session — streamed OTA; abort-path
//                                                        map at the route)
//
// Method mismatches on known web paths (e.g. GET /api/login) fall through to
// Basic auth + 404 — the contract defines no 405.
//
// Every matched route first passes web_gate (DNS-rebinding / cross-site
// defence, webui_logic section 10): a Host that is not missing, an IPv4
// literal, <App name> or <App name>.local -> 403 bad_host; a POST whose
// Origin header is present but names another authority than Host -> 403
// bad_origin.

// true = rejected (the 403 is already sent).
inline bool web_gate(int fd, const char *head, bool post) {
  const std::string host = geekdisp::header(head, "Host");
  const esphome::StringRef app = esphome::App.get_name();
  const std::string_view app_name = app.empty() ? std::string_view() : std::string_view(app.c_str(), app.size());
  if (!host_allowed(host, app_name)) {
    respond(fd, 403, json_err(slug::kBadHost));
    return true;
  }
  if (post) {
    const std::string origin = geekdisp::header(head, "Origin");
    if (!origin.empty() && !origin_matches_host(origin, host)) {
      respond(fd, 403, json_err(slug::kBadOrigin));
      return true;
    }
  }
  return false;
}

inline bool handle_web(int fd, const char *head, const char *pre, size_t pre_len) {
  char method[8] = {0}, target[160] = {0};
  if (sscanf(head, "%7s %159s", method, target) != 2) return false;  // geekdisp answers 400
  const std::string t(target);
  const size_t q = t.find('?');
  const std::string path = t.substr(0, q);  // query string ignored (no web route takes one)
  const bool get = strcmp(method, "GET") == 0;
  const bool post = strcmp(method, "POST") == 0;

  if (path == "/" && get) return web_gate(fd, head, post) || route_page(fd, head);
  if (path == "/favicon.ico" && get) return web_gate(fd, head, post) || route_favicon(fd);
  if (path == "/api/login" && post) return web_gate(fd, head, post) || route_login(fd, head, pre, pre_len);
  if (path == "/api/recover" && post) return web_gate(fd, head, post) || route_recover(fd, head);
  if (path == "/api/status" && get) return web_gate(fd, head, post) || route_status(fd, head);
  if (path == "/api/settings" && get) return web_gate(fd, head, post) || route_settings_get(fd, head);
  if (path == "/api/settings" && post) return web_gate(fd, head, post) || route_settings_post(fd, head, pre, pre_len);
  if (path == "/api/weather" && get) return web_gate(fd, head, post) || route_weather(fd, head);
  if (path == "/api/system/restart" && post) return web_gate(fd, head, post) || route_restart(fd, head);
  if (path == "/api/system/backup" && get) return web_gate(fd, head, post) || route_backup(fd, head);
  if (path == "/api/system/restore" && post) return web_gate(fd, head, post) || route_restore(fd, head, pre, pre_len);
  if (path == "/api/system/reset" && post) return web_gate(fd, head, post) || route_reset(fd, head);
  if (path == "/api/security/host" && get) return web_gate(fd, head, post) || route_host(fd, head);
  if (path == "/api/security/logout_all" && post) return web_gate(fd, head, post) || route_logout_all(fd, head);
  if (path == "/api/security/password" && post)
    return web_gate(fd, head, post) || route_password(fd, head, pre, pre_len);
  if (path == "/api/wifi" && get) return web_gate(fd, head, post) || route_wifi_get(fd, head);
  if (path == "/api/wifi/scan" && post) return web_gate(fd, head, post) || route_wifi_scan(fd, head);
  if (path == "/api/wifi/join" && post) return web_gate(fd, head, post) || route_wifi_join(fd, head, pre, pre_len);
  if (path == "/api/firmware" && post) return web_gate(fd, head, post) || route_firmware(fd, head, pre, pre_len);
  return false;  // not a web route: SD_PRO / Basic auth / 404 as before
}

// Installs the dispatch hook. Idempotent; creates G.lock if needed so the hook
// is safe even if init() has not run yet. Task 3c wires both in on_boot:
// init() FIRST, then install(), so NVS state is loaded before any traffic.
inline void install() {
  if (G.lock == nullptr) G.lock = xSemaphoreCreateMutex();
  if (G.lock == nullptr) return;  // no mutex: leave the hook out (web routes stay dark)
  geekdisp::g_web = &handle_web;
}

// ===== T3c YAML HANDOFF (the signature changed in task 3b) =================
//   substitutions:
//     ap_password: !secret ap_password          # NEW — display_key proves
//                                               # secrets work in substitutions
//     weather_entity: !secret weather_entity    # NEW — e.g. weather.forecast_home
//                                               # (T3c picks the source; the value
//                                               # is echoed by GET /api/weather)
//   on_boot (FIRST lambda, before webui::install()):
//     - lambda: |-
//         webui::init("${ap_password}", "${weather_entity}");
//         webui::install();
// Both pointers must OUTLIVE THE PROGRAM (yaml substitutions expand to string
// literals — safe, same as the existing display_key). init() stores the AP
// password (task 4's wifi routes read G.ap_password) and the weather entity id
// (GET /api/weather's "entity" field, G.weather_entity), then loads the
// NVS-backed night/cycle settings into G. The NVS WEB-password seeding lives
// in geekdisp::start — one owner, plan D2. Call once, before install().
inline void init(const char *ap_password, const char *weather_entity) {
  if (G.lock == nullptr) G.lock = xSemaphoreCreateMutex();
  G.ap_password = ap_password;
  G.weather_entity = weather_entity;
  if (G.lock == nullptr) return;  // NVS load needs the lock
  xSemaphoreTake(G.lock, portMAX_DELAY);
  nvs_load_night_cycle();
  xSemaphoreGive(G.lock);
}

}  // namespace webui
