// Minimal "SD_PRO community firmware" compatible web API, so the geekmagic-hacs
// Home Assistant integration can render dashboards and push them to this clock.
//
// geekmagic-hacs detects the SD_PRO profile via GET /theme/list, then for each
// refresh uploads a 240x240 JPEG to POST /photo/upload (multipart field "file")
// and selects it through /photo/toggle, /theme/toggle, /photo/interval and
// /api/set?key=theme. Brightness goes through /api/set?key=lcd_brightness.
//
// Every request must carry HTTP Basic auth whose password is the web password
// (username "admin"; NVS clockweb/password, seeded from the display_key on
// first boot — see nvs_read_password/set_password below). In geekmagic-hacs,
// enter the device as admin:<password>@<ip>.
//
// RAM is too tight to hold a dashboard JPEG (about 49 KB free, largest block
// 35-45 KB), so uploads are streamed into the unused stock "spiffs" flash
// partition, used as a ring buffer, and decoded from flash. A new picture is
// written after the current one, so the shown picture stays intact until the
// new one is complete.
//
// The server runs in its own FreeRTOS task. It only stores the upload and sets
// flags; decoding, drawing, brightness and reboot happen on the ESPHome loop.
#pragma once
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <lwip/sockets.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <nvs.h>  // web password storage (NVS namespace "clockweb")
#include "esphome/components/display/display.h"
#include "esphome/core/log.h"
#include "esphome/components/tjpgd/tjpgd.h"

namespace geekdisp {

static const char *const TAG = "geekdisp";
static const size_t MAX_IMG = 200 * 1024;  // largest accepted upload
static const size_t MAX_HEAD = 2048;
static const size_t SECTOR = 4096;
static const size_t JPEG_POOL = 3600;  // TJpgDec work area (JD_FASTDECODE 1 needs ~3.5 KB)
static const int MAX_DIM = 240;        // largest accepted picture width/height (the screen)

struct State {
  SemaphoreHandle_t lock{nullptr};
  const esp_partition_t *part{nullptr};
  // Current picture: [img_off, img_off + img_len) in the partition. img_len 0 = none.
  size_t img_off{0}, img_len{0};
  char name[48]{};
  size_t next_off{0};  // where the next upload starts (sector aligned)
  std::string auth;    // expected Authorization header value (written ONLY under S.lock)
  std::string base_key;  // display_key passed to start(); set once before the task starts, read-only after
  std::atomic<bool> fresh{false};
  std::atomic<int> brightness_req{-1};
  std::atomic<int> brightness{99};
  std::atomic<bool> reboot_req{false};
  std::atomic<bool> show_pw_req{false};  // webui /api/recover sets it; the loop consumes the edge (D5 overlay)
  TaskHandle_t task{nullptr};  // the server task (start()); webui's /api/status reports its stack high-water mark
};
inline State S;

// Web dispatch hook (stage 5): webui::install() sets this to webui::handle_web.
// handle() calls it AFTER method/path parsing and BEFORE the Basic-auth check;
// returning true means the request is fully handled. Exact (method, path)
// dispatch, so SD_PRO's /api/set never collides with the web's /api/settings:
//
//   GET  /                          webui settings page (deflate) — no auth
//   GET  /favicon.ico               webui 204 — no auth
//   POST /api/login                 webui session login — no auth (lockout)
//   POST /api/recover               webui password-overlay trigger — no auth (10 s limit)
//   GET  /api/status                webui, session-gated
//   GET  /api/security/host         webui, session-gated
//   POST /api/security/logout_all   webui, session-gated
//   POST /api/security/password     webui, session-gated
//   (the full live 19-pair dispatch table is at handle_web in webui.h)
//
// Everything else — all SD_PRO routes (/theme/list, /photo/*, /config,
// /api/set, /restart) and unknown paths — keeps the original Basic-auth +
// 404 behaviour in handle().
//
// std::atomic: install() stores it from the loop task after the server task
// has started, while that task may be reading it.
inline std::atomic<bool (*)(int fd, const char *head, const char *pre, size_t pre_len)> g_web{nullptr};

inline bool has_image() { return S.img_len != 0; }

// ---- small helpers ------------------------------------------------------------

inline std::string base64(const std::string &in) {
  static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    uint32_t v = (uint8_t) in[i] << 16 | (uint8_t) in[i + 1] << 8 | (uint8_t) in[i + 2];
    out += T[v >> 18 & 63]; out += T[v >> 12 & 63]; out += T[v >> 6 & 63]; out += T[v & 63];
  }
  if (i + 1 == in.size()) {
    uint32_t v = (uint8_t) in[i] << 16;
    out += T[v >> 18 & 63]; out += T[v >> 12 & 63]; out += "==";
  } else if (i + 2 == in.size()) {
    uint32_t v = (uint8_t) in[i] << 16 | (uint8_t) in[i + 1] << 8;
    out += T[v >> 18 & 63]; out += T[v >> 12 & 63]; out += T[v >> 6 & 63]; out += '=';
  }
  return out;
}

// Constant time: no early exit, not even on a length mismatch. The loop always
// runs over max(256, a.size(), b.size()) bytes (the shorter side reads as 0)
// and the length difference is folded into the result, so the time depends
// only on the longer input once it exceeds 256 (secrets here are <= ~110 B).
inline bool equal_ct(const std::string &a, const std::string &b) {
  const size_t na = a.size(), nb = b.size();
  size_t n = na > nb ? na : nb;
  if (n < 256) n = 256;
  uint32_t d = (uint32_t) (na ^ nb);
  for (size_t i = 0; i < n; i++) {
    const uint8_t x = i < na ? (uint8_t) a[i] : 0, y = i < nb ? (uint8_t) b[i] : 0;
    d |= x ^ y;
  }
  return d == 0;
}

// ---- web password (NVS namespace "clockweb", key "password") -------------------
//
// The NVS string is the single source of truth for the web/Basic-auth password
// (plan D2): start() seeds it from the display_key when absent, the web
// password route (webui.h) changes it, reset_password() restores the display
// key. S.auth is only ever written here, under S.lock; handle() copies it out
// under the lock per request. NVS itself is thread-safe; the lock covers S.auth.

inline bool nvs_write_password(const std::string &pw) {
  nvs_handle_t h;
  if (nvs_open("clockweb", NVS_READWRITE, &h) != ESP_OK) return false;
  esp_err_t r = nvs_set_str(h, "password", pw.c_str());
  if (r == ESP_OK) r = nvs_commit(h);
  nvs_close(h);
  return r == ESP_OK;
}

// "" when absent/unreadable — callers treat that as "no valid password" (login
// must never succeed against an empty stored value). A stored password is
// 1..64 chars, so the stored length is 2..65 bytes incl. the NUL: the web page
// only sets 8..64 chars, but the display_key seed may be shorter than 8 (and
// is cut to 64, see key_password). len==1 (empty string) or anything longer is
// rejected here and re-seeded by start().
inline std::string nvs_read_password() {
  nvs_handle_t h;
  std::string out;
  if (nvs_open("clockweb", NVS_READONLY, &h) != ESP_OK) return out;
  size_t len = 0;
  if (nvs_get_str(h, "password", nullptr, &len) == ESP_OK && len >= 2 && len <= 65) {
    out.resize(len);  // len includes the NUL
    if (nvs_get_str(h, "password", &out[0], &len) == ESP_OK)
      out.pop_back();  // drop the NUL nvs_get_str wrote
    else
      out.clear();
  }
  nvs_close(h);
  return out;
}

// The display_key as a web password: its first 64 chars (the most
// nvs_read_password accepts). A longer key is cut, with an error in the log,
// so NVS, Basic auth and the web login all use the same value; enter those
// first 64 chars in geekmagic-hacs and on the web page.
inline std::string key_password() {
  if (S.base_key.size() > 64)
    ESP_LOGE(TAG, "display_key has %u chars; the web password is its first 64", (unsigned) S.base_key.size());
  return S.base_key.substr(0, 64);
}

// Persists `pw` and rebuilds S.auth (the Basic-auth value) under S.lock.
// Returns false when the NVS write failed (S.auth is then left untouched).
inline bool set_password(const std::string &pw) {
  if (!nvs_write_password(pw)) return false;
  if (S.lock != nullptr) {
    xSemaphoreTake(S.lock, portMAX_DELAY);
    S.auth = "Basic " + base64("admin:" + pw);
    xSemaphoreGive(S.lock);
  }
  return true;
}

// Restores the display key as the web password (HA button, task 3; and the
// forgotten-password path). Called from the loop task: NVS is thread-safe, the
// lock covers the S.auth rebuild.
inline bool reset_password() { return set_password(key_password()); }

// Value of a header (case-insensitive name) inside the raw header block.
inline std::string header(const char *head, const char *name) {
  size_t n = strlen(name);
  for (const char *p = strstr(head, "\r\n"); p != nullptr; p = strstr(p + 2, "\r\n")) {
    const char *line = p + 2;
    if (strncasecmp(line, name, n) == 0 && line[n] == ':') {
      const char *v = line + n + 1;
      while (*v == ' ') v++;
      const char *e = strstr(v, "\r\n");
      return std::string(v, e ? e - v : strlen(v));
    }
  }
  return "";
}

inline std::string qstr(const std::string &query, const char *key) {
  std::string k = std::string(key) + "=";
  size_t pos = 0;
  while ((pos = query.find(k, pos)) != std::string::npos) {
    if (pos == 0 || query[pos - 1] == '&') {
      size_t s = pos + k.size(), e = query.find('&', s);
      return query.substr(s, e == std::string::npos ? std::string::npos : e - s);
    }
    pos++;
  }
  return "";
}

// ---- connection deadline (server task only) ------------------------------------
//
// Every connection has a total time budget for headers + body: 10 s from
// accept by default; a route that expects a long body extends it
// (extend_deadline_ms). Before every recv of the header loop and of
// read_some(), SO_RCVTIMEO is set to min(5 s, time left), so no recv outlasts
// the deadline; a connection that hits it (a recv attempted after it, or one
// that timed out at it) is closed by serve() without draining. Sending has its own bound: the connection deadline plus
// SEND_GRACE_MS (SO_SNDTIMEO likewise capped by the time left), which lets the
// ~56 KB settings page go out at ~1.4 KB/s and caps how long a client that
// stops reading can hold the server. Millisecond times are uint32_t and
// compared through a signed difference (wrap-safe; the clock wraps every 49.7
// days).

static const uint32_t HEAD_DEADLINE_MS = 10000;
static const uint32_t UPLOAD_DEADLINE_MS = 30000;  // /photo/upload body
static const uint32_t SEND_GRACE_MS = 30000;       // sending may go on this long past the deadline
static const uint32_t SOCK_TIMEOUT_MS = 5000;      // per-recv/per-send cap

inline uint32_t g_deadline{0};
inline bool g_deadline_hit{false};
inline uint32_t g_rcvto{SOCK_TIMEOUT_MS}, g_sndto{SOCK_TIMEOUT_MS};  // current SO_RCVTIMEO/SO_SNDTIMEO (ms)

inline uint32_t now_ms() { return (uint32_t) (esp_timer_get_time() / 1000); }

// Moves the current connection's deadline to `ms_from_now` from now (never
// earlier than it already is). For routes on the server task only.
inline void extend_deadline_ms(uint32_t ms_from_now) {
  const uint32_t d = now_ms() + ms_from_now;
  if ((int32_t) (d - g_deadline) > 0) g_deadline = d;
}

// Sets SO_RCVTIMEO/SO_SNDTIMEO to min(5 s, left) when that changes it; left > 0.
inline void sock_timeout(int fd, int opt, int32_t left, uint32_t &cur) {
  const uint32_t ms = left < (int32_t) SOCK_TIMEOUT_MS ? (uint32_t) left : SOCK_TIMEOUT_MS;
  if (ms == cur) return;
  timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = ms % 1000 * 1000;
  ::setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof(tv));
  cur = ms;
}

// recv() unless the connection's deadline has passed (then -1).
inline int recv_dl(int fd, void *dst, size_t cap) {
  const int32_t left = (int32_t) (g_deadline - now_ms());
  if (g_deadline_hit || left <= 0) {
    g_deadline_hit = true;
    return -1;
  }
  sock_timeout(fd, SO_RCVTIMEO, left, g_rcvto);
  const int n = ::recv(fd, dst, cap, 0);
  // The timeout was the time left, so a timeout means the deadline is reached.
  if (n < 0 && left <= (int32_t) SOCK_TIMEOUT_MS && (errno == EAGAIN || errno == EWOULDBLOCK)) g_deadline_hit = true;
  return n;
}

// Sends everything unless the send bound (deadline + SEND_GRACE_MS) passes or
// send() fails (client gone, or it took nothing for the send timeout); then
// the connection is marked as past its deadline (serve() closes it without
// draining, and later sends/recvs on it return at once).
inline void send_all(int fd, const char *data, size_t len) {
  while (len > 0) {
    const int32_t left = (int32_t) (g_deadline + SEND_GRACE_MS - now_ms());
    if (g_deadline_hit || left <= 0) {
      g_deadline_hit = true;
      return;
    }
    sock_timeout(fd, SO_SNDTIMEO, left, g_sndto);
    int n = ::send(fd, data, len, 0);
    if (n <= 0) {
      g_deadline_hit = true;
      return;
    }
    data += n;
    len -= n;
  }
}

inline const char *reason(int code) {
  switch (code) {
    case 100: return "Continue";
    case 200: return "OK";
    case 204: return "No Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 421: return "Misdirected Request";
    case 423: return "Locked";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
  }
}

inline void respond(int fd, int code, const char *type, const std::string &body) {
  char head[256];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nConnection: close\r\n\r\n", code,
                   reason(code), type, (unsigned) body.size());
  send_all(fd, head, n);
  send_all(fd, body.data(), body.size());
}
inline void ok(int fd) { respond(fd, 200, "text/plain", "OK"); }
inline void json(int fd, const std::string &body) { respond(fd, 200, "application/json", body); }

// Sends the interim "100 Continue" when the request has Expect: 100-continue.
// Call after the route's early checks (a final error reply may replace it) and
// before reading the body.
inline void expect_continue(int fd, const char *head) {
  static const char k100[] = "HTTP/1.1 100 Continue\r\n\r\n";
  if (strcasecmp(header(head, "Expect").c_str(), "100-continue") == 0) send_all(fd, k100, sizeof(k100) - 1);
}

// Reads up to `cap` bytes: first from `pre` (bytes already read with the headers), else one recv().
// Returns <= 0 when the client is gone, the recv timed out or the connection's deadline passed.
inline int read_some(int fd, uint8_t *dst, size_t cap, const char *&pre, size_t &pre_len) {
  if (pre_len > 0) {
    size_t n = cap < pre_len ? cap : pre_len;
    memcpy(dst, pre, n);
    pre += n;
    pre_len -= n;
    return n;
  }
  return recv_dl(fd, dst, cap);
}

// ---- upload: stream the file part of the multipart body into flash ----------------

inline uint8_t g_buf[2048];  // upload receive buffer (server task only)
inline uint8_t g_cmp[256];   // flash compare/copy buffer (server task only)

// The boundary parameter of a multipart Content-Type, "" when missing or
// invalid. The value ends at ';' or whitespace; surrounding quotes are
// removed (RFC 2046: 1..70 chars).
inline std::string mp_boundary(const std::string &ctype) {
  size_t i = 0;
  for (;;) {
    i = ctype.find(';', i);
    if (i == std::string::npos) return "";
    i++;
    while (i < ctype.size() && (ctype[i] == ' ' || ctype[i] == '\t')) i++;
    if (strncasecmp(ctype.c_str() + i, "boundary=", 9) == 0) break;
  }
  i += 9;
  std::string b;
  if (i < ctype.size() && ctype[i] == '"') {
    size_t e = ctype.find('"', i + 1);
    if (e == std::string::npos) return "";
    b = ctype.substr(i + 1, e - i - 1);
  } else {
    size_t e = i;
    while (e < ctype.size() && ctype[e] != ';' && ctype[e] != ' ' && ctype[e] != '\t') e++;
    b = ctype.substr(i, e - i);
  }
  return b.size() >= 1 && b.size() <= 70 ? b : "";
}

// The part's filename (from its headers) reduced to [A-Za-z0-9._-] — other
// bytes become '_' — and at most `cap` chars, so it can go into JSON as is.
// "dashboard.jpg" when there is none.
inline std::string mp_filename(const std::string &part_head, size_t cap) {
  std::string raw;
  size_t p = part_head.find("filename=");
  if (p != std::string::npos) {
    p += 9;
    size_t e;
    if (p < part_head.size() && part_head[p] == '"') {
      e = part_head.find('"', ++p);
    } else {
      e = part_head.find_first_of("; \t\r\n", p);
    }
    raw = part_head.substr(p, e == std::string::npos ? std::string::npos : e - p);
  }
  std::string out;
  for (char ch : raw) {
    if (out.size() == cap) break;
    const bool keep = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                      ch == '.' || ch == '_' || ch == '-';
    out += keep ? ch : '_';
  }
  return out.empty() ? "dashboard.jpg" : out;
}

// Streaming search for the multipart delimiter "\r\n--<boundary>" (KMP), so a
// delimiter split across reads is still found. feed() passes the bytes before
// the delimiter to out(const uint8_t *, size_t) -> bool and returns how many
// input bytes it consumed: all of them while the delimiter is incomplete,
// else the count up to and including it (found is then set and the match
// state reset). The bytes of a partial match are held back; they are always a
// prefix of the delimiter, so when the match fails they are passed on from
// the delimiter itself. Returns ERR when out() fails.
struct Delim {
  static constexpr size_t ERR = (size_t) -1;
  char d[4 + 70];
  uint8_t fail[4 + 70];
  size_t n{0}, m{0};  // delimiter length; bytes of it matched (held back)
  bool found{false};

  void init(const std::string &boundary) {  // boundary: 1..70 chars (mp_boundary)
    memcpy(d, "\r\n--", 4);
    memcpy(d + 4, boundary.data(), boundary.size());
    n = 4 + boundary.size();
    fail[0] = 0;
    for (size_t i = 1, k = 0; i < n; i++) {
      while (k > 0 && d[i] != d[k]) k = fail[k - 1];
      if (d[i] == d[k]) k++;
      fail[i] = (uint8_t) k;
    }
    m = 0;
    found = false;
  }

  template<class Out> size_t feed(const uint8_t *p, size_t len, Out &&out) {
    size_t rs = 0;  // start of the pending data run in p (used while m == 0)
    for (size_t i = 0; i < len; i++) {
      const char c = (char) p[i];
      if (m == 0) {
        if (c != d[0]) continue;
        if (i > rs && !out(p + rs, i - rs)) return ERR;
        m = 1;
      } else {
        while (m > 0 && d[m] != c) {
          const size_t f = fail[m - 1];
          if (!out((const uint8_t *) d, m - f)) return ERR;
          m = f;
        }
        if (d[m] == c) {
          m++;
        } else {
          rs = i;  // m == 0 and c is data
          continue;
        }
      }
      if (m == n) {
        m = 0;
        found = true;
        return i + 1;
      }
    }
    if (m == 0 && len > rs && !out(p + rs, len - rs)) return ERR;
    return len;
  }
};

// Flash pacing: back-to-back erases/writes on this task (priority 5) would
// starve the ESPHome loop (priority 1), whose task-watchdog feed must come
// within 5 s (a prefix copy has no network waits, a fast upload barely any).
// Once 20 ms of flash time have built up, write() sleeps as long as the flash
// ops took, so the loop gets at least half of the CPU.
struct FlashWriter {
  size_t base, pos{0}, erased{0};  // pos and erased are relative to base
  int err{0};                      // why write() failed: 413 (over MAX_IMG) or 500 (flash erase/write error)
  int64_t busy_us{0};              // flash time since the last pacing sleep
  bool write(const uint8_t *data, size_t n) {
    if (pos + n > MAX_IMG) { err = 413; return false; }
    const int64_t t0 = esp_timer_get_time();
    while (pos + n > erased) {  // erase sectors just ahead of the data
      if (esp_partition_erase_range(S.part, base + erased, SECTOR) != ESP_OK) { err = 500; return false; }
      erased += SECTOR;
    }
    if (esp_partition_write(S.part, base + pos, data, n) != ESP_OK) { err = 500; return false; }
    pos += n;
    busy_us += esp_timer_get_time() - t0;
    if (busy_us >= 20000) {
      vTaskDelay(pdMS_TO_TICKS((uint32_t) (busy_us / 1000)));
      busy_us = 0;
    }
    return true;
  }
};

// Receives the file bytes. While they equal the current picture at the same
// offset nothing is erased or written, so an identical re-push (HA pushes
// every refresh, changed or not) costs no flash wear. At the first difference
// (or when the length turns out different) the matching prefix is copied from
// the current picture into the new slot and streaming continues there. The
// two areas never overlap: handle_upload() refuses a slot that would touch the
// current picture's sectors.
struct ImageSink {
  size_t cur_off, cur_len;  // current picture; cur_len 0 = none
  FlashWriter w;            // the new slot
  size_t pos{0};            // file bytes received
  bool same;                // everything so far equals the current picture (nothing written yet)

  ImageSink(size_t base, size_t off, size_t len) : cur_off(off), cur_len(len), w{base}, same(len != 0) {}

  bool flash_equal(size_t off, const uint8_t *p, size_t n) {
    for (size_t o = 0; o < n; o += sizeof(g_cmp)) {
      const size_t k = n - o < sizeof(g_cmp) ? n - o : sizeof(g_cmp);
      if (esp_partition_read(S.part, off + o, g_cmp, k) != ESP_OK || memcmp(g_cmp, p + o, k) != 0) return false;
    }
    return true;
  }
  bool diverge() {  // copy the matching prefix [0, pos) into the new slot
    same = false;
    for (size_t o = 0; o < pos; o += sizeof(g_cmp)) {
      const size_t k = pos - o < sizeof(g_cmp) ? pos - o : sizeof(g_cmp);
      if (esp_partition_read(S.part, cur_off + o, g_cmp, k) != ESP_OK) { w.err = 500; return false; }
      if (!w.write(g_cmp, k)) return false;
    }
    return true;
  }
  bool put(const uint8_t *p, size_t n) {
    if (same) {
      if (pos + n <= cur_len && flash_equal(cur_off + pos, p, n)) {
        pos += n;
        return true;
      }
      if (!diverge()) return false;
    }
    if (!w.write(p, n)) return false;
    pos += n;
    return true;
  }
  bool identical() const { return same && pos == cur_len; }
};

struct DecodeCtx {
  esphome::display::Display *it;  // nullptr for check_jpeg
  size_t off, len, pos;
  int y0, y1;  // draw: the strip's rows [y0, y1)
};
inline size_t jpeg_in(JDEC *jd, uint8_t *buf, size_t n) {
  auto *c = (DecodeCtx *) jd->device;
  if (n > c->len - c->pos) n = c->len - c->pos;
  if (buf != nullptr && esp_partition_read(S.part, c->off + c->pos, buf, n) != ESP_OK) return 0;
  c->pos += n;
  return n;
}

// Runs the decoder's header parse (jd_prepare, with the same pool size draw()
// uses) on [off, off + len): 200 when it can be drawn and fits the screen,
// 400 when not (progressive, unsupported sampling, too many tables for the
// pool, bigger than 240x240, ...), 503 when the temporary pool can't be
// allocated. The pool is on the heap only for the check (3.6 KB).
inline int check_jpeg(size_t off, size_t len) {
  void *pool = malloc(JPEG_POOL);
  if (pool == nullptr) return 503;
  DecodeCtx c{nullptr, off, len, 0, 0, 0};
  JDEC jd;
  const JRESULT r = jd_prepare(&jd, jpeg_in, pool, JPEG_POOL, &c);
  free(pool);
  if (r != JDR_OK) {
    ESP_LOGW(TAG, "upload rejected: not a drawable JPEG (TJpgDec %d)", (int) r);
    return 400;
  }
  if (jd.width > MAX_DIM || jd.height > MAX_DIM) {
    ESP_LOGW(TAG, "upload rejected: %ux%u is larger than %dx%d", (unsigned) jd.width, (unsigned) jd.height, MAX_DIM,
             MAX_DIM);
    return 400;
  }
  return 200;
}

inline void handle_upload(int fd, const char *head, const char *pre, size_t pre_len) {
  uint8_t *buf = g_buf;
  if (S.part == nullptr) { respond(fd, 500, "text/plain", "FAIL"); return; }
  const std::string boundary = mp_boundary(header(head, "Content-Type"));
  if (boundary.empty()) { respond(fd, 400, "text/plain", "FAIL"); return; }
  size_t remaining = strtoul(header(head, "Content-Length").c_str(), nullptr, 10);
  if (remaining == 0) { respond(fd, 411, "text/plain", "FAIL"); return; }
  if (remaining > MAX_IMG + 1024) { respond(fd, 413, "text/plain", "FAIL"); return; }
  expect_continue(fd, head);
  extend_deadline_ms(UPLOAD_DEADLINE_MS);

  // The new slot: after the current picture, wrapping to 0 when the whole body
  // (Content-Length, an upper bound for the file) would not fit before the end.
  // The slot must not touch the current picture's sectors (it stays shown, and
  // is compared/copied, until the new one is complete) nor run past the end;
  // only a partition smaller than about three maximum uploads can fail this.
  xSemaphoreTake(S.lock, portMAX_DELAY);
  size_t base = S.next_off;
  if (base + remaining > S.part->size) base = 0;  // wrap around the ring
  const size_t cur_end = (S.img_off + S.img_len + SECTOR - 1) / SECTOR * SECTOR;  // img_off is sector aligned
  const bool clash = base + remaining > S.part->size ||
                     (S.img_len != 0 && base < cur_end && S.img_off < base + remaining);
  ImageSink sink(base, S.img_off, S.img_len);
  xSemaphoreGive(S.lock);
  if (clash) {
    ESP_LOGE(TAG, "upload refused: the \"spiffs\" partition (%u B) has no slot for %u B next to the current picture",
             (unsigned) S.part->size, (unsigned) remaining);
    respond(fd, 500, "text/plain", "FAIL");
    return;
  }

  // Multipart: parts are separated by "\r\n--boundary". A CRLF fed in front of
  // the body lets the opening "--boundary" (no CRLF before it) match too; any
  // preamble and every part that isn't the file ("file" field or a filename)
  // are skipped. The file ends at its first delimiter; whatever follows it is
  // left for serve()'s drain.
  enum { P_SKIP, P_HEAD, P_FILE } phase = P_SKIP;
  static const size_t PART_HEAD_MAX = 1024;
  auto discard = [](const uint8_t *, size_t) { return true; };
  auto store = [&sink](const uint8_t *p, size_t n) { return sink.put(p, n); };
  Delim dl;
  dl.init(boundary);
  dl.feed((const uint8_t *) "\r\n", 2, discard);
  std::string part_head, fname;
  bool done = false;
  while (!done) {
    if (remaining == 0) { respond(fd, 400, "text/plain", "FAIL"); return; }  // body ended before the file did
    int n = read_some(fd, buf, remaining < sizeof(g_buf) ? remaining : sizeof(g_buf), pre, pre_len);
    if (n <= 0) return;
    remaining -= n;
    size_t i = 0;
    while (i < (size_t) n && !done) {
      if (phase == P_HEAD) {  // part headers: up to the blank line
        const size_t old = part_head.size();
        const size_t take = n - i < PART_HEAD_MAX - old ? n - i : PART_HEAD_MAX - old;
        part_head.append((const char *) buf + i, take);
        if (part_head.compare(0, 2, "--") == 0) { respond(fd, 400, "text/plain", "FAIL"); return; }  // close delimiter: no file
        const size_t e = part_head.find("\r\n\r\n");
        if (e == std::string::npos) {
          if (part_head.size() == PART_HEAD_MAX) { respond(fd, 400, "text/plain", "FAIL"); return; }
          i += take;
          continue;
        }
        i += e + 4 - old;
        part_head.resize(e);
        if (part_head.find("name=\"file\"") != std::string::npos || part_head.find("filename=") != std::string::npos) {
          fname = mp_filename(part_head, sizeof(S.name) - 1);
          phase = P_FILE;
        } else {
          phase = P_SKIP;
        }
        part_head.clear();
        part_head.shrink_to_fit();  // don't keep up to 1 KB of heap for the rest of the upload
      } else {
        const size_t used = phase == P_FILE ? dl.feed(buf + i, n - i, store) : dl.feed(buf + i, n - i, discard);
        if (used == Delim::ERR) { respond(fd, sink.w.err, "text/plain", "FAIL"); return; }
        i += used;
        if (dl.found) {
          dl.found = false;
          if (phase == P_FILE) done = true;
          else phase = P_HEAD;
        }
      }
    }
  }

  // Byte-for-byte the current picture: nothing was written; nothing changes.
  if (sink.identical()) { ok(fd); return; }
  if (sink.same && !sink.diverge()) { respond(fd, sink.w.err, "text/plain", "FAIL"); return; }  // a shorter prefix of it
  const size_t len = sink.pos;
  uint8_t magic[2] = {0, 0};
  if (len >= 4 && esp_partition_read(S.part, base, magic, 2) != ESP_OK) { respond(fd, 500, "text/plain", "FAIL"); return; }
  if (len < 4 || magic[0] != 0xFF || magic[1] != 0xD8) {  // must be a JPEG
    respond(fd, 400, "text/plain", "FAIL");
    return;
  }
  // Only a picture draw() can decode replaces the current one (which stays on
  // failure: img_off/img_len/next_off are untouched, the slot is reused).
  const int code = check_jpeg(base, len);
  if (code != 200) { respond(fd, code, "text/plain", "FAIL"); return; }

  xSemaphoreTake(S.lock, portMAX_DELAY);
  S.img_off = base;
  S.img_len = len;
  S.next_off = (base + len + SECTOR - 1) / SECTOR * SECTOR;
  snprintf(S.name, sizeof(S.name), "%s", fname.c_str());
  xSemaphoreGive(S.lock);
  S.fresh = true;
  ok(fd);
}

// ---- request dispatch -----------------------------------------------------------

inline char g_head[MAX_HEAD + 1];  // request headers (server task only); serve()'s drain reuses it

// Basic-auth failure limiter (server task only), per client IPv4 address:
// AUTH_MAX_FAILS consecutive wrong Authorization values from one address
// block that address for AUTH_BLOCK_MS (401 without a comparison); a success
// clears its entry. The table holds AUTH_PEERS addresses: a new address takes
// a free slot, else the least recently used idle one (unblocked, no failure
// within AUTH_BLOCK_MS); with neither, it gets 401 without a comparison. So
// addresses can't evict each other before reaching the limit, and even
// without the global ceiling a wrong password is compared at most
// AUTH_PEERS x AUTH_MAX_FAILS (80) times per rolling minute. On top, a
// global ceiling: when the last AUTH_GLOBAL_FAILS failures from all addresses
// fall within AUTH_BLOCK_MS (a rolling window), every Basic-auth check
// answers 401 without a comparison for AUTH_BLOCK_MS. Trade-off: guessing is
// capped at 30 per any rolling minute overall, but a LAN host can still keep
// the SD_PRO API blocked for a minute at a time. Requests without an Authorization header
// don't count. Separate from webui's login lockout on purpose: HA retrying a
// stale password after a password change must not lock the owner out of the
// web page. Timestamps are 64-bit monotonic ms (no wrap: an expired block can
// never read as active again), and expired state is cleared wherever it is read.
static const uint8_t AUTH_MAX_FAILS = 10;
static const uint8_t AUTH_GLOBAL_FAILS = 30;
static const int64_t AUTH_BLOCK_MS = 60000;
static const size_t AUTH_PEERS = 8;

struct AuthPeer {
  uint32_t ip{0};     // IPv4, network byte order
  uint32_t used{0};   // LRU stamp (g_auth_seq); 0 = free slot
  int64_t until{0};   // end of the block (when blocked), now_ms64() time
  int64_t last{0};    // time of the latest failure, now_ms64() time
  uint8_t fails{0};   // consecutive failures
  bool blocked{false};
};
inline AuthPeer g_auth_peers[AUTH_PEERS];
inline uint32_t g_auth_seq{0};
inline bool g_auth_ceiling{true};  // test hook (tests/test_geekdisp.cpp); nothing in the firmware clears it
inline int64_t g_auth_fail_at[AUTH_GLOBAL_FAILS];  // ring of the latest failure times (all addresses)
inline uint8_t g_auth_fail_pos{0}, g_auth_fail_n{0};
inline bool g_auth_all_blocked{false};
inline int64_t g_auth_all_until{0};

inline int64_t now_ms64() { return esp_timer_get_time() / 1000; }

// true when `given` is the right Authorization value and `ip` may try now.
inline bool auth_check(uint32_t ip, const std::string &given) {
  const int64_t now = now_ms64();
  if (g_auth_all_blocked && now >= g_auth_all_until) g_auth_all_blocked = false;
  AuthPeer *me = nullptr, *victim = nullptr;
  for (auto &p : g_auth_peers) {
    if (p.used != 0 && p.blocked && now >= p.until) p = AuthPeer{};  // block over: free slot
    if (p.used != 0 && p.ip == ip) {
      me = &p;
    } else if (p.used == 0) {
      if (victim == nullptr || victim->used != 0) victim = &p;
    } else if (!p.blocked && now - p.last >= AUTH_BLOCK_MS &&
               (victim == nullptr || (victim->used != 0 && p.used < victim->used))) {
      victim = &p;  // idle
    }
  }
  if (g_auth_all_blocked || (me != nullptr && me->blocked) || given.empty()) return false;
  if (me == nullptr && victim == nullptr) return false;  // no free or idle slot: no comparison
  // S.auth is written under S.lock (start/set_password); copy it out per request.
  std::string auth;
  xSemaphoreTake(S.lock, portMAX_DELAY);
  auth = S.auth;
  xSemaphoreGive(S.lock);
  if (equal_ct(given, auth)) {
    if (me != nullptr) *me = AuthPeer{};
    return true;
  }
  if (me == nullptr) {
    me = victim;
    *me = AuthPeer{};
    me->ip = ip;
  }
  me->used = ++g_auth_seq;
  me->last = now;
  const uint8_t *b = (const uint8_t *) &ip;
  if (++me->fails >= AUTH_MAX_FAILS) {
    me->blocked = true;
    me->until = now + AUTH_BLOCK_MS;
    ESP_LOGW(TAG, "%u wrong Basic-auth passwords from %u.%u.%u.%u: refusing it for %u s", (unsigned) AUTH_MAX_FAILS,
             b[0], b[1], b[2], b[3], (unsigned) (AUTH_BLOCK_MS / 1000));
  }
  g_auth_fail_at[g_auth_fail_pos] = now;
  g_auth_fail_pos = (g_auth_fail_pos + 1) % AUTH_GLOBAL_FAILS;
  if (g_auth_fail_n < AUTH_GLOBAL_FAILS) g_auth_fail_n++;
  // g_auth_fail_at[g_auth_fail_pos] is now the oldest of the last AUTH_GLOBAL_FAILS failures
  if (g_auth_ceiling && g_auth_fail_n == AUTH_GLOBAL_FAILS && now - g_auth_fail_at[g_auth_fail_pos] < AUTH_BLOCK_MS) {
    g_auth_all_blocked = true;
    g_auth_all_until = now + AUTH_BLOCK_MS;
    ESP_LOGW(TAG, "%u wrong Basic-auth passwords within %u s: refusing all SD_PRO requests for %u s",
             (unsigned) AUTH_GLOBAL_FAILS, (unsigned) (AUTH_BLOCK_MS / 1000), (unsigned) (AUTH_BLOCK_MS / 1000));
  }
  return false;
}

inline void handle(int fd) {
  char *head = g_head;
  size_t got = 0;
  char *end = nullptr;
  while (got < MAX_HEAD) {
    int n = recv_dl(fd, head + got, MAX_HEAD - got);
    if (n <= 0) return;
    got += n;
    head[got] = 0;
    if ((end = strstr(head, "\r\n\r\n")) != nullptr) break;
  }
  if (end == nullptr) { respond(fd, 400, "text/plain", "FAIL"); return; }
  end[2] = 0;  // headers become a C string ending in "\r\n"; the body starts at end + 4
  const char *pre = end + 4;
  size_t pre_len = head + got - pre;

  char method[8] = {0}, target[160] = {0};
  if (sscanf(head, "%7s %159s", method, target) != 2) { respond(fd, 400, "text/plain", "FAIL"); return; }

  std::string t(target);
  size_t q = t.find('?');
  std::string path = t.substr(0, q), query = q == std::string::npos ? "" : t.substr(q + 1);
  char buf[192];

  // Web dispatch (stage 5): exact (method, path) table in webui.h — runs BEFORE
  // the Basic-auth check, so web routes never see Basic auth and SD_PRO routes
  // never reach webui. true = the request is fully handled.
  auto *web = g_web.load();
  if (web != nullptr && web(fd, head, pre, pre_len)) return;

  // No WWW-Authenticate on 401: geekmagic-hacs (aiohttp) sends Basic
  // credentials up front, and without the challenge a browser never prompts
  // for or caches them. That matters because the SD_PRO routes act on any
  // method, GET included (as SD_PRO does; its clients may use GET): with no
  // cached credentials a cross-site <img src="http://clock/restart"> gets 401.
  sockaddr_in peer{};
  socklen_t peer_len = sizeof(peer);
  // No IPv4 peer (getpeername failed): all such requests share the address-0 entry.
  const uint32_t ip =
      ::getpeername(fd, (sockaddr *) &peer, &peer_len) == 0 && peer.sin_family == AF_INET ? peer.sin_addr.s_addr : 0;
  const bool authed = auth_check(ip, header(head, "Authorization"));
  if (!authed) {
    respond(fd, 401, "text/plain", "Unauthorized");
    return;
  }

  if (path == "/photo/upload" && strcmp(method, "POST") == 0) {
    handle_upload(fd, head, pre, pre_len);
  } else if (path == "/theme/list") {
    json(fd, "{\"interval\":10,\"themes\":[{\"id\":0,\"name\":\"Clock\",\"enabled\":false},"
             "{\"id\":2,\"name\":\"Photo\",\"enabled\":true}]}");
  } else if (path == "/config") {
    snprintf(buf, sizeof(buf), "{\"theme\":2,\"brightness\":%d}", S.brightness.load());
    json(fd, buf);
  } else if (path == "/photo/list") {
    xSemaphoreTake(S.lock, portMAX_DELAY);
    if (S.img_len != 0)  // S.name holds only [A-Za-z0-9._-] (mp_filename): no JSON escaping needed
      snprintf(buf, sizeof(buf),
               "{\"files\":[{\"name\":\"%s\",\"size\":%u,\"enabled\":true}],\"total\":%u,\"used\":%u,\"interval\":1}",
               S.name, (unsigned) S.img_len, (unsigned) MAX_IMG, (unsigned) S.img_len);
    else
      snprintf(buf, sizeof(buf), "{\"files\":[],\"total\":%u,\"used\":0,\"interval\":1}", (unsigned) MAX_IMG);
    xSemaphoreGive(S.lock);
    json(fd, buf);
  } else if (path == "/api/set") {
    if (qstr(query, "key") == "lcd_brightness") {
      int v = atoi(qstr(query, "value").c_str());
      if (v >= 0) S.brightness_req = v > 99 ? 99 : v;
    }
    ok(fd);  // other keys (theme, ...) are accepted and ignored: the Clock face select decides the page
  } else if (path == "/photo/delete") {
    xSemaphoreTake(S.lock, portMAX_DELAY);
    S.img_len = 0;
    S.name[0] = 0;
    xSemaphoreGive(S.lock);
    S.fresh = true;  // redraw: the dashboard page shows the picture is gone
    ok(fd);
  } else if (path == "/photo/toggle" || path == "/photo/interval" || path == "/theme/toggle" ||
             path == "/theme/interval") {
    ok(fd);
  } else if (path == "/restart") {
    ok(fd);
    S.reboot_req = true;
  } else {
    respond(fd, 404, "text/plain", "Not Found");
  }
}

// One connection: timeouts and deadline, the request, then the close. Before
// closing, the unread rest of the request is read and discarded (half-close
// first, then until EOF, an error or 250 ms of silence, at most ~1 s and 64 KB):
// lwIP answers close() with unread data by an RST that would destroy a reply
// sent before the body was read (401/400/411/413 here, webui's early errors).
// A connection that hit its deadline, or whose send failed, is closed at once.
inline void serve(int fd) {
  timeval tv{5, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  g_rcvto = g_sndto = SOCK_TIMEOUT_MS;
  g_deadline = now_ms() + HEAD_DEADLINE_MS;
  g_deadline_hit = false;
  handle(fd);
  if (!g_deadline_hit) {
    ::shutdown(fd, SHUT_WR);
    timeval quiet{0, 250000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &quiet, sizeof(quiet));
    const uint32_t t0 = now_ms();
    size_t total = 0;
    while (total < 64 * 1024 && now_ms() - t0 < 1000) {
      int n = ::recv(fd, g_head, sizeof(g_head), 0);
      if (n <= 0) break;
      total += n;
    }
  }
  ::close(fd);
}

inline void server_task(void *) {
  int ls;
  for (;;) {  // retry until the listening socket is up
    ls = ::socket(AF_INET, SOCK_STREAM, 0);
    if (ls >= 0) {
      int one = 1;
      ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(80);
      addr.sin_addr.s_addr = htonl(INADDR_ANY);
      // backlog 4: each queued connection can hold up to one TCP window
      // (2,880 B, CONFIG_LWIP_TCP_WND_DEFAULT) of request data on the heap and
      // one of the 10 lwIP netconns (shared with the ESPHome API and OTA);
      // connections are short now (10 s deadline), browsers retry refused SYNs.
      if (::bind(ls, (sockaddr *) &addr, sizeof(addr)) == 0 && ::listen(ls, 4) == 0) break;
    }
    const int e = errno;
    if (ls >= 0) ::close(ls);
    ESP_LOGE(TAG, "cannot listen on port 80 (errno %d); retrying in 5 s", e);
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
  for (;;) {
    int fd = ::accept(ls, nullptr, nullptr);
    if (fd < 0) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    serve(fd);
  }
}

// Call once, after the network stack is up.
inline void start(const char *key) {
  S.base_key = key;  // set once, before the server task exists; read-only after
  S.lock = xSemaphoreCreateMutex();
  if (S.lock == nullptr) {
    ESP_LOGE(TAG, "no memory for the lock: web server not started");
    return;
  }
  // The web password lives in NVS clockweb/password (plan D2). First boot seeds
  // it from the display_key so existing setups keep working until the owner
  // changes it on the web page; after that the NVS value is the source of truth.
  std::string pw = nvs_read_password();
  if (pw.empty()) {
    pw = key_password();
    if (!nvs_write_password(pw))
      ESP_LOGE(TAG, "storing the web password in NVS failed: Basic auth uses the display_key, web login fails");
  }
  xSemaphoreTake(S.lock, portMAX_DELAY);
  S.auth = "Basic " + base64("admin:" + pw);
  xSemaphoreGive(S.lock);
  S.part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
  if (S.part == nullptr) ESP_LOGE(TAG, "no \"spiffs\" partition: picture uploads are refused");
  // 6144 B (was 4096): the firmware-upload route's esp_ota_end (image
  // verification + its logging) runs deep on this stack. The handle feeds
  // GET /api/status "stack_free" (uxTaskGetStackHighWaterMark, bytes on IDF).
  if (xTaskCreate(server_task, "geekdisp", 6144, nullptr, 5, &S.task) != pdPASS) {
    S.task = nullptr;
    ESP_LOGE(TAG, "no memory for the server task: web server not started");
  }
}

// ---- drawing (ESPHome loop only) -------------------------------------------------

inline uint8_t g_pool[JPEG_POOL];             // TJpgDec work area for draw()
inline size_t g_draw_off{0}, g_draw_len{0};  // the frame's picture snapshot (draw(), y0 == 0)

inline int jpeg_out(JDEC *jd, void *bitmap, JRECT *r) {
  auto *c = (DecodeCtx *) jd->device;
  if (r->top >= c->y1) return 0;    // this MCU row starts at/below the strip: stop (jd_decomp returns JDR_INTR)
  if (r->bottom < c->y0) return 1;  // entirely above the strip: decoded (sequential stream) but not drawn
  int w = r->right - r->left + 1, h = r->bottom - r->top + 1;
  auto *px = (uint16_t *) bitmap;
  for (int i = 0; i < w * h; i++) px[i] = __builtin_bswap16(px[i]);  // display wants big-endian RGB565
  // Rows outside the current strip are dropped by the display's strip buffer.
  c->it->draw_pixels_at(r->left, r->top, w, h, (const uint8_t *) bitmap, esphome::display::COLOR_BITNESS_565, true);
  return 1;
}

// Draws rows [y0, y1) of the last uploaded picture: one display strip (the
// page lambda calls this once per strip, y0 = 0/60/120/180). The y0 == 0 call
// takes the (img_off, img_len) snapshot the whole frame uses, so an upload
// that lands mid-frame shows from the next frame on, never torn (if the lock
// times out there, the previous snapshot stays). Decoding stops at the first
// MCU row at or below y1. Only the picture's own pixels are drawn: a picture
// smaller than 240x240 leaves the rest of the strip as it was, so the caller
// paints the strip background first. Returns false if there is no picture or
// it can't be decoded.
inline bool draw(esphome::display::Display &it, int y0, int y1) {
  if (S.lock == nullptr) return false;
  if (y0 == 0 && xSemaphoreTake(S.lock, pdMS_TO_TICKS(300)) == pdTRUE) {
    g_draw_off = S.img_off;
    g_draw_len = S.img_len;
    xSemaphoreGive(S.lock);  // new uploads go after this picture; its area is only reused when the ring wraps
  }
  if (g_draw_len == 0) return false;
  DecodeCtx c{&it, g_draw_off, g_draw_len, 0, y0, y1};
  JDEC jd;
  if (jd_prepare(&jd, jpeg_in, g_pool, sizeof(g_pool), &c) != JDR_OK) return false;
  if (jd.height <= y0) return true;  // the picture ends above this strip
  const JRESULT r = jd_decomp(&jd, jpeg_out, 0);
  return r == JDR_OK || r == JDR_INTR;  // JDR_INTR: jpeg_out stopped below the strip
}

}  // namespace geekdisp
