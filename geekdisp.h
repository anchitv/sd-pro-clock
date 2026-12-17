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
#include <nvs.h>  // web password storage (NVS namespace "clockweb")
#include "esphome/components/display/display.h"
#include "tjpgd/tjpgd.h"

namespace geekdisp {

static const size_t MAX_IMG = 200 * 1024;  // largest accepted upload
static const size_t MAX_HEAD = 2048;
static const size_t SECTOR = 4096;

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
static State S;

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
inline bool (*g_web)(int fd, const char *head, const char *pre, size_t pre_len){nullptr};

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

inline bool equal_ct(const std::string &a, const std::string &b) {  // constant time for equal lengths
  if (a.size() != b.size()) return false;
  uint8_t d = 0;
  for (size_t i = 0; i < a.size(); i++) d |= a[i] ^ b[i];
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
// must never succeed against an empty stored value). A valid stored password
// is 8..64 chars, so the stored length is 9..65 bytes incl. the NUL; len==1
// (empty string) is rejected here and re-seeded by start().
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
inline bool reset_password() { return set_password(S.base_key); }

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

inline void send_all(int fd, const char *data, size_t len) {
  while (len > 0) {
    int n = ::send(fd, data, len, 0);
    if (n <= 0) return;
    data += n;
    len -= n;
  }
}

inline void respond(int fd, int code, const char *type, const std::string &body, const char *extra = "") {
  const char *reason = code == 200 ? "OK" : code == 401 ? "Unauthorized" : code == 404 ? "Not Found"
                     : code == 411 ? "Length Required" : code == 413 ? "Payload Too Large" : "Bad Request";
  char head[256];
  int n = snprintf(head, sizeof(head),
                   "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%sConnection: close\r\n\r\n", code,
                   reason, type, (unsigned) body.size(), extra);
  send_all(fd, head, n);
  send_all(fd, body.data(), body.size());
}
inline void ok(int fd) { respond(fd, 200, "text/plain", "OK"); }
inline void json(int fd, const std::string &body) { respond(fd, 200, "application/json", body); }

// Reads up to `cap` bytes: first from `pre` (bytes already read with the headers), else one recv().
inline int read_some(int fd, uint8_t *dst, size_t cap, const char *&pre, size_t &pre_len) {
  if (pre_len > 0) {
    size_t n = cap < pre_len ? cap : pre_len;
    memcpy(dst, pre, n);
    pre += n;
    pre_len -= n;
    return n;
  }
  return ::recv(fd, dst, cap, 0);
}

// ---- upload: stream the file part of the multipart body into flash ----------------

struct FlashWriter {
  size_t base, pos{0}, erased{0};  // pos and erased are relative to base
  bool write(const uint8_t *data, size_t n) {
    if (pos + n > MAX_IMG) return false;
    while (pos + n > erased) {  // erase sectors just ahead of the data
      if (esp_partition_erase_range(S.part, base + erased, SECTOR) != ESP_OK) return false;
      erased += SECTOR;
    }
    if (esp_partition_write(S.part, base + pos, data, n) != ESP_OK) return false;
    pos += n;
    return true;
  }
};

inline void handle_upload(int fd, const char *head, const char *pre, size_t pre_len) {
  static uint8_t buf[2048];
  std::string ctype = header(head, "Content-Type");
  size_t bpos = ctype.find("boundary=");
  if (bpos == std::string::npos || S.part == nullptr) { respond(fd, 400, "text/plain", "FAIL"); return; }
  std::string boundary = "\r\n--" + ctype.substr(bpos + 9);
  if (boundary.size() > 4 && boundary.back() == '"') boundary.pop_back();
  if (boundary.size() > 4 && boundary[4] == '"') boundary.erase(4, 1);
  size_t remaining = strtoul(header(head, "Content-Length").c_str(), nullptr, 10);
  if (remaining == 0) { respond(fd, 411, "text/plain", "FAIL"); return; }
  if (remaining > MAX_IMG + 1024) { respond(fd, 413, "text/plain", "FAIL"); return; }

  // 1. Part headers: read until the blank line that ends them.
  size_t have = 0;
  const uint8_t *data = nullptr;
  while (data == nullptr) {
    if (have == sizeof(buf) || remaining == 0) { respond(fd, 400, "text/plain", "FAIL"); return; }
    size_t want = sizeof(buf) - have < remaining ? sizeof(buf) - have : remaining;
    int n = read_some(fd, buf + have, want, pre, pre_len);
    if (n <= 0) return;
    have += n;
    remaining -= n;
    auto *e = (const uint8_t *) memmem(buf, have, "\r\n\r\n", 4);
    if (e != nullptr) data = e + 4;
  }
  std::string part_head((const char *) buf, data - buf);
  size_t fpos = part_head.find("filename=\"");
  std::string fname = fpos == std::string::npos ? "dashboard.jpg"
                      : part_head.substr(fpos + 10, part_head.find('"', fpos + 10) - fpos - 10);

  // 2. Everything after that goes to flash (file data plus the closing boundary, trimmed below).
  xSemaphoreTake(S.lock, portMAX_DELAY);
  size_t base = S.next_off;
  if (base + MAX_IMG > S.part->size) base = 0;  // wrap around the ring
  xSemaphoreGive(S.lock);
  FlashWriter w{base};
  if (!w.write(data, buf + have - data)) { respond(fd, 413, "text/plain", "FAIL"); return; }
  while (remaining > 0) {
    int n = read_some(fd, buf, remaining < sizeof(buf) ? remaining : sizeof(buf), pre, pre_len);
    if (n <= 0) return;
    remaining -= n;
    if (!w.write(buf, n)) { respond(fd, 413, "text/plain", "FAIL"); return; }
  }

  // 3. Find where the file ends: the boundary in the last bytes written.
  size_t tail = w.pos < 256 ? w.pos : 256;
  esp_partition_read(S.part, base + w.pos - tail, buf, tail);
  auto *b = (const uint8_t *) memmem(buf, tail, boundary.data(), boundary.size());
  size_t len = b ? w.pos - tail + (b - buf) : 0;
  uint8_t magic[2] = {0, 0};
  if (len >= 4) esp_partition_read(S.part, base, magic, 2);
  if (len < 4 || magic[0] != 0xFF || magic[1] != 0xD8) {  // must be a JPEG
    respond(fd, 400, "text/plain", "FAIL");
   
    return;
  }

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

inline void handle(int fd) {
  static char head[MAX_HEAD + 1];
  size_t got = 0;
  char *end = nullptr;
  while (got < MAX_HEAD) {
    int n = ::recv(fd, head + got, MAX_HEAD - got, 0);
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
  if (g_web != nullptr && g_web(fd, head, pre, pre_len)) return;

  // S.auth is written under S.lock (start/set_password); copy it out per request.
  std::string auth;
  xSemaphoreTake(S.lock, portMAX_DELAY);
  auth = S.auth;
  xSemaphoreGive(S.lock);
  if (!equal_ct(header(head, "Authorization"), auth)) {
    respond(fd, 401, "text/plain", "Unauthorized", "WWW-Authenticate: Basic realm=\"sd-pro-clock\"\r\n");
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
    if (S.img_len != 0)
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

inline void server_task(void *) {
  int ls = ::socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  ::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(80);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(ls, (sockaddr *) &addr, sizeof(addr)) != 0 || ::listen(ls, 2) != 0) {  // 2: each queued connection can hold up to one TCP window (5,760 B) of request data on the heap; browsers retry refused SYNs
    ::close(ls);
    vTaskDelete(nullptr);
    return;
  }
  for (;;) {
    int fd = ::accept(ls, nullptr, nullptr);
    if (fd < 0) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    handle(fd);
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
  }
}

// Call once, after the network stack is up.
inline void start(const char *key) {
  S.base_key = key;  // set once, before the server task exists; read-only after
  S.lock = xSemaphoreCreateMutex();
  // The web password lives in NVS clockweb/password (plan D2). First boot seeds
  // it from the display_key so existing setups keep working until the owner
  // changes it on the web page; after that the NVS value is the source of truth.
  std::string pw = nvs_read_password();
  if (pw.empty()) {
    pw = key;
    nvs_write_password(pw);
  }
  xSemaphoreTake(S.lock, portMAX_DELAY);
  S.auth = "Basic " + base64("admin:" + pw);
  xSemaphoreGive(S.lock);
  S.part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
  // 6144 B (was 4096): the firmware-upload route's esp_ota_end (image
  // verification + its logging) runs deep on this stack. The handle feeds
  // GET /api/status "stack_free" (uxTaskGetStackHighWaterMark, bytes on IDF).
  xTaskCreate(server_task, "geekdisp", 6144, nullptr, 5, &S.task);
}

// ---- drawing (ESPHome loop only) -------------------------------------------------

struct DecodeCtx {
  esphome::display::Display *it;
  size_t off, len, pos;
};
inline size_t jpeg_in(JDEC *jd, uint8_t *buf, size_t n) {
  auto *c = (DecodeCtx *) jd->device;
  if (n > c->len - c->pos) n = c->len - c->pos;
  if (buf != nullptr && esp_partition_read(S.part, c->off + c->pos, buf, n) != ESP_OK) return 0;
  c->pos += n;
  return n;
}
inline int jpeg_out(JDEC *jd, void *bitmap, JRECT *r) {
  auto *c = (DecodeCtx *) jd->device;
  int w = r->right - r->left + 1, h = r->bottom - r->top + 1;
  auto *px = (uint16_t *) bitmap;
  for (int i = 0; i < w * h; i++) px[i] = __builtin_bswap16(px[i]);  // display wants big-endian RGB565
  c->it->draw_pixels_at(r->left, r->top, w, h, (const uint8_t *) bitmap, esphome::display::COLOR_BITNESS_565, true);
  return 1;
}

// Draws the last uploaded picture. Returns false if there is none (or it can't be decoded).
inline bool draw(esphome::display::Display &it) {
  if (S.lock == nullptr || xSemaphoreTake(S.lock, pdMS_TO_TICKS(300)) != pdTRUE) return false;
  DecodeCtx c{&it, S.img_off, S.img_len, 0};
  xSemaphoreGive(S.lock);  // new uploads go after this picture; its area is only reused when the ring wraps
  if (c.len == 0) return false;
  static uint8_t pool[3600];  // TJpgDec work area (JD_FASTDECODE 1 needs ~3.5 KB)
  JDEC jd;
  if (jd_prepare(&jd, jpeg_in, pool, sizeof(pool), &c) != JDR_OK) return false;
  return jd_decomp(&jd, jpeg_out, 0) == JDR_OK;
}

}  // namespace geekdisp
