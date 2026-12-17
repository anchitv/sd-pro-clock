// Timezone + location fallback by IP geolocation (owner request 2026-12-17).
//
// Home Assistant stays the clock's primary source for the timezone and the
// sun elevation. While it has not provided them, the 100 ms tick
// (sd-pro-clock.yaml) falls back to the UTC offset and lat/lon of ONE lookup:
//   GET http://ip-api.com/json/?fields=status,timezone,offset,lat,lon
// PRIVACY: the request sends the clock's public IP address to ip-api.com (a
// free, key-less, HTTP-only service); the owner accepted this.
// The answer's `offset` is the CURRENT UTC offset in seconds, DST included;
// the tick repeats the lookup every 6 h, which picks up DST changes.
//
// Threading: start() creates a one-shot FreeRTOS task (6 KB stack, the 1 KB
// response buffer on the heap; the task deletes itself when done, so neither
// is held between lookups). The task never touches ESPHome state and never
// blocks the loop: it writes impl::result, then publishes it with a release
// store of impl::state (kDone / kFailed). The loop reads result only after
// an acquire load sees kDone, and only start() (loop task, state kIdle) sets
// kRunning again, so the two tasks never access result at the same time.
//
// The pure parts (response parser, sun elevation, the elevation hold) are in
// geo_logic.h, tested by tests/test_geo_logic.cpp.
#pragma once

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include "esphome/components/time/real_time_clock.h"
#include "esphome/core/log.h"
#include "geo_logic.h"

namespace geo {

enum : int { kIdle = 0, kRunning = 1, kDone = 2, kFailed = 3 };

namespace impl {

inline std::atomic<int> state{kIdle};
inline Saved result{};

constexpr size_t kMaxResponse = 1024;  // headers + the ~100 B JSON body
constexpr int64_t kDeadlineUs = 20000000;  // connect + send + receive, in total
constexpr uint32_t kStackBytes = 6144;

// Time left until the deadline as a timeval (0 when it has passed).
inline timeval left(int64_t deadline_us) {
  int64_t us = deadline_us - esp_timer_get_time();
  if (us < 0) us = 0;
  return timeval{(time_t) (us / 1000000), (suseconds_t) (us % 1000000)};
}

// One HTTP/1.0 GET (no chunked encoding, the server closes the connection).
// DNS has lwIP's own timeouts; connect + send + receive share ONE 20 s
// deadline (a server trickling a byte at a time cannot hold the lookup).
inline bool fetch(Saved &out) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *ai = nullptr;
  if (lwip_getaddrinfo("ip-api.com", "80", &hints, &ai) != 0 || ai == nullptr) return false;
  const int64_t deadline = esp_timer_get_time() + kDeadlineUs;
  bool ok = false;
  char *buf = nullptr;
  const int fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
  if (fd >= 0) {
    // A blocking lwIP connect waits out the whole SYN retry chain: connect
    // non-blocking and bound it with select (lwip_select: VFS select is not
    // enabled in this build).
    lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int r = lwip_connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (r != 0 && errno == EINPROGRESS) {
      fd_set w;
      FD_ZERO(&w);
      FD_SET(fd, &w);
      timeval tv = left(deadline);
      int err = -1;
      socklen_t len = sizeof(err);
      r = (lwip_select(fd + 1, nullptr, &w, nullptr, &tv) == 1 &&
           lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0)
              ? 0
              : -1;
    }
    if (r == 0) {
      lwip_fcntl(fd, F_SETFL, lwip_fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);
      timeval tv = left(deadline);
      lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
      static const char kReq[] =
          "GET /json/?fields=status,timezone,offset,lat,lon HTTP/1.0\r\n"
          "Host: ip-api.com\r\nConnection: close\r\n\r\n";
      buf = (char *) malloc(kMaxResponse + 1);
      // (a zero timeout would mean "none" to lwIP: no send once the deadline passed)
      if (buf != nullptr && (tv.tv_sec > 0 || tv.tv_usec >= 1000) && lwip_send(fd, kReq, sizeof(kReq) - 1, 0) == (int) (sizeof(kReq) - 1)) {
        size_t n = 0;
        bool timed_out = false;
        while (n < kMaxResponse) {  // until the server closes, the deadline, or the cap
          tv = left(deadline);
          if (tv.tv_sec == 0 && tv.tv_usec < 1000) {  // < 1 ms left (0 would mean "no timeout")
            timed_out = true;
            break;
          }
          lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
          const int k = lwip_recv(fd, buf + n, kMaxResponse - n, 0);
          if (k < 0) timed_out = true;  // receive timeout (= the deadline) or an error
          if (k <= 0) break;
          n += (size_t) k;
        }
        buf[n] = 0;
        ok = !timed_out && parse_response(buf, out);
      }
    }
    lwip_close(fd);
  }
  free(buf);
  lwip_freeaddrinfo(ai);
  return ok;
}

inline void task(void *) {
  Saved r{};
  const bool ok = fetch(r);
  if (ok) result = r;
  // for checking kStackBytes on the device (compiled in at logger level DEBUG)
  ESP_LOGD("geo", "lookup %s, stack high water mark %u B", ok ? "ok" : "failed",
           (unsigned) uxTaskGetStackHighWaterMark(nullptr));
  state.store(ok ? kDone : kFailed, std::memory_order_release);
  vTaskDelete(nullptr);
}

}  // namespace impl

// Loop task only. Starts a lookup when none is running; false when the task
// could not be created (no heap) — the caller treats that as a failure.
inline bool start() {
  if (impl::state.load(std::memory_order_acquire) != kIdle) return false;
  impl::state.store(kRunning, std::memory_order_relaxed);
  // 6 KB stack: with CONFIG_LWIP_TCPIP_CORE_LOCKING=y, DNS, the connect SYN
  // and the send run the whole lwIP -> esp_netif -> Wi-Fi TX path on THIS
  // task's stack (the stack canary turns an overflow into a reboot). Heap,
  // and only while the lookup runs. Priority 1, the loop task's — the lookup
  // mostly waits on the network.
  if (xTaskCreate(impl::task, "geo", impl::kStackBytes, nullptr, 1, nullptr) != pdPASS) {
    impl::state.store(kIdle, std::memory_order_relaxed);
    return false;
  }
  return true;
}

// kIdle / kRunning / kDone / kFailed. After kDone the result is in `out`;
// kDone and kFailed are consumed (back to kIdle) by this call.
inline int poll(Saved &out) {
  const int st = impl::state.load(std::memory_order_acquire);
  if (st == kDone) out = impl::result;
  if (st == kDone || st == kFailed) impl::state.store(kIdle, std::memory_order_relaxed);
  return st;
}

// ---- "has Home Assistant provided a timezone?" --------------------------------
// ESPHome 2026.11.3 keeps no flag for it. APIConnection::on_get_time_response
// first sets the epoch — which runs ha_time's on_time_sync callbacks — and
// then, only when HA sent a pre-parsed timezone (HA 2026.3+), calls
// time::set_global_tz(). arm_tz_probe() (called from on_time_sync) marks the
// current global timezone by shifting its standard offset by 1 s;
// tz_probe_result() (the next 100 ms tick, the same loop task, so after
// on_get_time_response has returned) sees whether the mark was overwritten:
// overwritten = HA provided a timezone; still marked = it did not (an older
// HA), and the mark is undone. A real timezone offset is whole minutes, so it
// can never equal the mark. The mark is visible for < 100 ms (1 s off).
namespace impl {
inline esphome::time::ParsedTimezone probe_saved{};
inline bool probe_armed = false;
}  // namespace impl

inline void arm_tz_probe() {
  if (impl::probe_armed) return;
  impl::probe_saved = esphome::time::get_global_tz();
  esphome::time::ParsedTimezone t = impl::probe_saved;
  t.std_offset_seconds += 1;
  esphome::time::set_global_tz(t);
  impl::probe_armed = true;
}

// True when Home Assistant overwrote the mark (= provided a timezone).
inline bool tz_probe_result() {
  if (!impl::probe_armed) return false;
  impl::probe_armed = false;
  if (esphome::time::get_global_tz().std_offset_seconds == impl::probe_saved.std_offset_seconds + 1) {
    esphome::time::set_global_tz(impl::probe_saved);  // HA sent no timezone: undo the mark
    return false;
  }
  return true;
}

// The geolocated fixed offset as the global timezone (no DST rules; the 6 h
// refresh follows DST). POSIX sign: positive = WEST of UTC, so +36000
// (UTC+10, POSIX "<+10>-10") is std_offset_seconds = -36000, and non-hour
// offsets (+19800 UTC+5:30, +20700 UTC+5:45) carry over exactly.
inline void apply_offset(int32_t offset_s) {
  esphome::time::ParsedTimezone tz{};
  tz.std_offset_seconds = posix_offset(offset_s);
  tz.dst_offset_seconds = posix_offset(offset_s);
  esphome::time::set_global_tz(tz);
}

}  // namespace geo
