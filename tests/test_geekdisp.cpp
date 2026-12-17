// tests/test_geekdisp.cpp — host-side tests for geekdisp.h (SD_PRO image API,
// connection handling, JPEG strip drawing).
//
// geekdisp.h is compiled as is against small stubs in tests/stub_geekdisp/
// (FreeRTOS, esp_partition backed by a RAM "flash" that counts erases and
// catches writes to unerased bytes, a controllable esp_timer clock, NVS, an
// ESPHome Display that records pixels, ESP_LOG to stderr; lwip/sockets.h maps
// to the host's BSD sockets). The real TJpgDec (components/tjpgd/tjpgd.c,
// reached through a forwarding stub of its ESPHome include path) decodes. The
// connection tests run serve() over TCP loopback.
//
// Run it through the project's single test entry point, from the project root:
//   tools/run_tests.sh
// or build and run it directly from the project root (zig's bundled clang;
// tjpgd.c is C and must be compiled separately, as C):
//   zig cc -c -O1 components/tjpgd/tjpgd.c -o /tmp/tjpgd.o && \
//   zig c++ -std=gnu++20 -O1 -Wall -Wextra -fsanitize=address,undefined \
//       -Itests/stub_geekdisp -I. -Icomponents/sd_pro_clock tests/test_geekdisp.cpp /tmp/tjpgd.o \
//       -lpthread -o /tmp/tgd && /tmp/tgd
// 32-bit: add `-target x86-linux-musl -static` to both commands and drop
// -fsanitize. g++/gcc work the same way.
// Per-file flags for tools/run_tests.sh:
//   RUN_TESTS_FLAGS: -O1 -Itests/stub_geekdisp -Icomponents/sd_pro_clock -lpthread
//   RUN_TESTS_C_SOURCES: components/tjpgd/tjpgd.c   (compile as C, then link)
//
// Must run from the project root: the fixtures are read from
// tests/fixtures/geekdisp/. They were made with ffmpeg (lavfi testsrc, one
// frame, -q:v 4) and tools/enc422.py:
//   a.jpg, b.jpg       240x240 4:2:0  (b: testsrc=...:rate=1 -ss 3)
//   big.jpg            320x240 4:2:0  (larger than the screen: rejected)
//   small420.jpg       200x150 4:2:0  (smaller than the screen: accepted)
//   odd_sampling.jpg   200x150 yuvj444p as ffmpeg writes it (Y sampled 1x2:
//                      TJpgDec JDR_FMT3, rejected)
//   c422.jpg           240x232 4:2:2 (Y 2x1, chroma 1x1; ffmpeg's yuvj422p
//                      output is Y 2x2 / chroma 1x2, which TJpgDec rejects):
//                      python3 tools/enc422.py c422.jpg 240 232
//
// The tests that need other loopback source addresses (127.0.0.2..,
// 127.0.1.x: per-IP Basic-auth limiter) are skipped, with a note, where those
// addresses can't be bound (e.g. macOS). Runs in a few seconds.
//
// Prints "N checks passed" and returns 0 on success; prints each failed check
// and returns 1 otherwise.
#include <atomic>
#include <chrono>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <netinet/tcp.h>

#include "esp_partition.h"
uint8_t g_flash[0x170000];
int g_erase_count[0x170000 / 4096];
int g_bad_writes = 0;
long g_reads = 0;
esp_partition_t g_part{0x170000};
int g_lock_fail = 0;
long long g_erase_cost_us = 0;
static long g_delay_total_ms = 0;
static int g_delay_calls = 0;
static std::vector<uint32_t> g_delays;

static std::atomic<int64_t> g_clock_us{1000000};
static std::atomic<int> g_clock_speed{0};  // 0: manual; N: real time x N
static auto g_t0 = std::chrono::steady_clock::now();
int64_t esp_timer_get_time() {
  if (g_clock_speed)
    return g_clock_us + std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_t0)
                                .count() * g_clock_speed;
  return g_clock_us;
}

void fake_advance(long long us) { g_clock_us += us; }
void stub_delay(uint32_t ms) {
  g_delay_total_ms += ms;
  g_delay_calls++;
  g_delays.push_back(ms);
  if (!g_clock_speed) g_clock_us += (int64_t) ms * 1000;
}

#include "geekdisp.h"

static int g_checks = 0;
static int g_fail = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    ++g_checks;                                                                  \
    if (!(cond)) {                                                               \
      ++g_fail;                                                                  \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                \
    }                                                                            \
  } while (0)

static std::string slurp(const char *name) {
  const std::string path = std::string("tests/fixtures/geekdisp/") + name;
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::printf("cannot read %s (run from the project root)\n", path.c_str());
    std::exit(1);
  }
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

// true when a socket can be bound to this local IPv4 address (Linux: all of 127/8).
static bool can_bind(const char *ip) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  inet_pton(AF_INET, ip, &a.sin_addr);
  const bool ok = fd >= 0 && bind(fd, (sockaddr *) &a, sizeof(a)) == 0;
  if (fd >= 0) close(fd);
  return ok;
}

// ---------------------------------------------------------------- pure helpers
static void test_boundary() {
  using geekdisp::mp_boundary;
  CHECK(mp_boundary("multipart/form-data; boundary=abc") == "abc");
  CHECK(mp_boundary("multipart/form-data;boundary=abc") == "abc");
  CHECK(mp_boundary("multipart/form-data; boundary=\"a b;c\"") == "a b;c");
  CHECK(mp_boundary("multipart/form-data; boundary=abc; charset=utf-8") == "abc");
  CHECK(mp_boundary("multipart/form-data; charset=utf-8; BOUNDARY=xyz  ") == "xyz");
  CHECK(mp_boundary("multipart/form-data; boundary=abc\t") == "abc");
  CHECK(mp_boundary("multipart/form-data") == "");
  CHECK(mp_boundary("multipart/form-data; boundary=") == "");
  CHECK(mp_boundary("multipart/form-data; boundary=\"abc") == "");
  CHECK(mp_boundary("multipart/form-data; xboundary=abc") == "");
  CHECK(mp_boundary("multipart/form-data; boundary=" + std::string(70, 'x')) == std::string(70, 'x'));
  CHECK(mp_boundary("multipart/form-data; boundary=" + std::string(71, 'x')) == "");
}

static void test_filename() {
  using geekdisp::mp_filename;
  CHECK(mp_filename("\r\nContent-Disposition: form-data; name=\"file\"; filename=\"dash.jpg\"", 47) == "dash.jpg");
  CHECK(mp_filename("x; filename=\"a\\\"", 47) == "a_");
  CHECK(mp_filename("x; filename=\"a\x01\x7f\xc3\xa9<>{}\"", 47) == "a________");
  CHECK(mp_filename("x; filename=plain.jpg; y", 47) == "plain.jpg");
  CHECK(mp_filename("x; name=\"file\"", 47) == "dashboard.jpg");
  CHECK(mp_filename("x; filename=\"\"", 47) == "dashboard.jpg");
  CHECK(mp_filename("x; filename=\"" + std::string(100, 'q') + "\"", 47).size() == 47);
}

static void test_equal_ct() {
  using geekdisp::equal_ct;
  CHECK(equal_ct("", ""));
  CHECK(equal_ct("abc", "abc"));
  CHECK(!equal_ct("abc", "abd"));
  CHECK(!equal_ct("abc", "abcd"));
  CHECK(!equal_ct("abcd", "abc"));
  CHECK(!equal_ct("", "a"));
  CHECK(!equal_ct(std::string("ab\0", 3), "ab"));  // length folded even when the extra byte is 0
  CHECK(equal_ct(std::string(300, 'z'), std::string(300, 'z')));
  CHECK(!equal_ct(std::string(300, 'z'), std::string(299, 'z') + "y"));
}

// Delim: random data with random chunking against a reference search.
static void test_delim() {
  std::mt19937 rng(1);
  const char *bounds[] = {"x", "--", "\r\n--", "abcabd", "aaaa", "----WebKitFormBoundaryABC", "ab\r\nab"};
  for (int iter = 0; iter < 20000; iter++) {
    std::string b = bounds[iter % 7];
    std::string delim = "\r\n--" + b;
    // data from a small alphabet so near-matches are frequent
    const char alpha[] = {'\r', '\n', '-', 'a', 'b', 'x', 'c', 'd'};
    std::string data;
    int len = rng() % 60;
    for (int i = 0; i < len; i++) data += alpha[rng() % 8];
    bool put = rng() % 3 != 0;
    std::string stream = data + (put ? delim + "TAIL" : "");
    size_t ref = stream.find(delim);
    std::string want_out = ref == std::string::npos ? std::string() : stream.substr(0, ref);
    geekdisp::Delim dl;
    dl.init(b);
    std::string out;
    auto sink = [&](const uint8_t *p, size_t n) { out.append((const char *) p, n); return true; };
    size_t i = 0, consumed_total = 0;
    bool found = false;
    while (i < stream.size()) {
      size_t k = 1 + rng() % 7;
      if (k > stream.size() - i) k = stream.size() - i;
      size_t used = dl.feed((const uint8_t *) stream.data() + i, k, sink);
      if (dl.found) { found = true; consumed_total = i + used; break; }
      CHECK(used == k);
      i += k;
    }
    if (ref == std::string::npos) {
      CHECK(!found);
      // everything except a held-back partial match must have been emitted, in order
      CHECK(stream.compare(0, out.size(), out) == 0);
      CHECK(stream.size() - out.size() == dl.m);
    } else {
      CHECK(found);
      CHECK(out == want_out);
      CHECK(consumed_total == ref + delim.size());
      if (out != want_out) {
        fprintf(stderr, "b=%s data=%zu\n", b.c_str(), data.size());
        break;
      }
    }
  }
}

// ---------------------------------------------------------------- end to end over TCP loopback
static int g_listen = -1;
static int g_port = 0;
static void setup_listener() {
  g_listen = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind(g_listen, (sockaddr *) &a, sizeof(a));
  listen(g_listen, 4);
  socklen_t l = sizeof(a);
  getsockname(g_listen, (sockaddr *) &a, &l);
  g_port = ntohs(a.sin_port);
}

// Sends `req` (optionally slowly), runs serve() on the accepted socket, returns all the client received.
struct Result {
  std::string resp;
  bool reset{false};
  int64_t served_ms{0};
};
// client_shut: half-close after the request, so serve()'s drain ends at EOF instead of waiting 250 ms.
static Result exchange(const std::string &req, int drip_ms = 0, bool client_shut = true, const char *src = nullptr) {
  int c = socket(AF_INET, SOCK_STREAM, 0);
  if (src != nullptr) {
    sockaddr_in me{};
    me.sin_family = AF_INET;
    inet_pton(AF_INET, src, &me.sin_addr);
    if (bind(c, (sockaddr *) &me, sizeof(me)) != 0) perror("bind src");
  }
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(g_port);
  connect(c, (sockaddr *) &a, sizeof(a));
  int s = accept(g_listen, nullptr, nullptr);
  std::thread writer([&] {
    if (drip_ms) {
      for (char ch : req) {
        if (send(c, &ch, 1, MSG_NOSIGNAL) != 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(drip_ms));
      }
    } else {
      size_t o = 0;
      while (o < req.size()) {
        ssize_t n = send(c, req.data() + o, req.size() - o, MSG_NOSIGNAL);
        if (n <= 0) break;
        o += n;
      }
    }
    if (client_shut) shutdown(c, SHUT_WR);
  });
  auto t = std::chrono::steady_clock::now();
  geekdisp::serve(s);
  Result r;
  r.served_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
  writer.join();
  char buf[4096];
  for (;;) {
    ssize_t n = recv(c, buf, sizeof(buf), 0);
    if (n < 0) { r.reset = errno == ECONNRESET; break; }
    if (n == 0) break;
    r.resp.append(buf, n);
  }
  close(c);
  return r;
}

static const std::string AUTH = "Authorization: Basic " + geekdisp::base64("admin:secret123") + "\r\n";

static std::string get(const char *path, const std::string &auth = AUTH) {
  return std::string("GET ") + path + " HTTP/1.1\r\nHost: x\r\n" + auth + "\r\n";
}

static std::string upload_req(const std::string &file, const std::string &ctype_params = "boundary=BND",
                              const std::string &boundary = "BND", const std::string &before = "",
                              const std::string &after = "", const std::string &fname = "dash.jpg",
                              const std::string &extra_hdr = "") {
  std::string body = before + "--" + boundary + "\r\nContent-Type: image/jpeg\r\n"
                     "Content-Disposition: form-data; name=\"file\"; filename=\"" + fname + "\"\r\n\r\n" +
                     file + "\r\n--" + boundary + after + "--\r\n";
  return "POST /photo/upload HTTP/1.1\r\nHost: x\r\n" + AUTH + extra_hdr +
         "Content-Type: multipart/form-data; " + ctype_params + "\r\nContent-Length: " +
         std::to_string(body.size()) + "\r\n\r\n" + body;
}

static int status(const std::string &resp) {
  // last status line (skip a 100 Continue)
  size_t p = resp.rfind("HTTP/1.1 ");
  return p == std::string::npos ? 0 : atoi(resp.c_str() + p + 9);
}

static int total_erases() {
  int t = 0;
  for (int e : g_erase_count) t += e;
  return t;
}

static std::string cur_image() {
  return std::string((const char *) g_flash + geekdisp::S.img_off, geekdisp::S.img_len);
}

// Fake display: renders into a 240x240 RGB565 (big-endian) frame, records drawn rows.
struct FakeDisp : esphome::display::Display {
  uint16_t fb[240 * 240];
  int clip0 = 0, clip1 = 240;  // the strip
  long px = 0;
  int min_y = 1000, max_y = -1;
  void draw_pixels_at(int x, int y, int w, int h, const uint8_t *ptr, esphome::display::ColorBitness, bool) override {
    for (int j = 0; j < h; j++)
      for (int i = 0; i < w; i++) {
        int yy = y + j, xx = x + i;
        if (yy < clip0 || yy >= clip1 || xx >= 240) continue;
        fb[yy * 240 + xx] = ((const uint16_t *) ptr)[j * w + i];
        px++;
      }
    if (y < min_y) min_y = y;
    if (y + h - 1 > max_y) max_y = y + h - 1;
  }
};

static void test_e2e() {
  using namespace geekdisp;
  memset(g_flash, 0xff, sizeof(g_flash));
  S.lock = xSemaphoreCreateMutex();
  S.part = &g_part;
  S.auth = "Basic " + base64("admin:secret123");
  setup_listener();

  const std::string A = slurp("a.jpg"), B = slurp("b.jpg"), BIG = slurp("big.jpg"),
                    SMALL = slurp("small420.jpg");

  // 1. plain aiohttp-style upload
  Result r = exchange(upload_req(A));
  CHECK(status(r.resp) == 200);
  CHECK(!r.reset);
  CHECK(cur_image() == A);
  CHECK(S.fresh.exchange(false));
  CHECK(std::string(S.name) == "dash.jpg");
  CHECK(r.resp.find("WWW-Authenticate") == std::string::npos);
  size_t off1 = S.img_off;

  // 2. identical re-push: no erase, no write, not fresh, same slot
  int e0 = total_erases();
  r = exchange(upload_req(A));
  CHECK(status(r.resp) == 200);
  CHECK(total_erases() == e0);
  CHECK(!S.fresh.load());
  CHECK(S.img_off == off1);

  // 3. different picture: goes to the next slot, prefix copied correctly
  r = exchange(upload_req(B));
  CHECK(status(r.resp) == 200);
  CHECK(cur_image() == B);
  CHECK(S.img_off == (off1 + A.size() + 4095) / 4096 * 4096);
  CHECK(S.fresh.exchange(false));

  // 4. same bytes as current but longer (current is a prefix): written
  std::string B2 = B + "XYZ";  // trailing garbage after EOI is fine for jd_prepare
  r = exchange(upload_req(B2));
  CHECK(status(r.resp) == 200);
  CHECK(cur_image() == B2);
  // 5. a strict prefix of the current one (shorter): copied, not "identical"
  r = exchange(upload_req(B));
  CHECK(status(r.resp) == 200);
  CHECK(cur_image() == B);
  CHECK(S.fresh.exchange(false));

  // 6. bad images keep the previous picture
  size_t keep_off = S.img_off, keep_len = S.img_len;
  std::string prog = A;
  size_t sof = prog.find("\xff\xc0");
  prog[sof + 1] = (char) 0xc2;
  std::string dqt4 = std::string("\xff\xdb\x01\x06", 4);  // DQT, 4 tables (4 * 65 + 2 = 262 = 0x106)
  for (int t = 0; t < 4; t++) { dqt4 += (char) t; dqt4 += std::string(64, (char) 1); }
  std::string memhog = A.substr(0, 2) + dqt4 + dqt4 + A.substr(2);
  std::string notjpeg = "GIF89a" + std::string(100, 'x');
  const std::string ODD = slurp("odd_sampling.jpg");  // Y sampled 1x2: TJpgDec FMT3
  for (const std::string *bad : std::initializer_list<const std::string *>{&prog, &BIG, &memhog, &notjpeg, &ODD}) {
    r = exchange(upload_req(*bad));
    CHECK(status(r.resp) == 400);
    CHECK(S.img_off == keep_off && S.img_len == keep_len);
    CHECK(!S.fresh.load());
  }
  // consistency: what check_jpeg rejects, draw cannot decode (MEM1 case)
  {
    S.img_off = 0x100000; memcpy(g_flash + 0x100000, memhog.data(), memhog.size()); S.img_len = memhog.size();
    FakeDisp d;
    CHECK(!draw(d, 0, 60));
    S.img_off = keep_off; S.img_len = keep_len;
  }

  // 7. smaller 4:2:0 picture accepted
  r = exchange(upload_req(SMALL));
  CHECK(status(r.resp) == 200);
  CHECK(cur_image() == SMALL);

  // 8. boundary variants, a field part before the file, a big trailing part, unusual boundary
  r = exchange(upload_req(A, "boundary=\"q b\"; charset=utf-8", "q b"));
  CHECK(status(r.resp) == 200 && cur_image() == A);
  r = exchange(upload_req(B, "charset=utf-8; boundary=zz  ", "zz",
                          "preamble\r\n--zz\r\nContent-Disposition: form-data; name=\"other\"\r\n\r\nvalue\r\n"));
  CHECK(status(r.resp) == 200 && cur_image() == B);
  r = exchange(upload_req(A, "boundary=BND", "BND", "",
                          "\r\nContent-Disposition: form-data; name=\"pad\"\r\n\r\n" + std::string(5000, 'p') +
                              "\r\n--BND"));
  CHECK(status(r.resp) == 200 && cur_image() == A);
  // close delimiter with no file part
  {
    std::string body = "--BND\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\nv\r\n--BND--\r\n";
    r = exchange("POST /photo/upload HTTP/1.1\r\n" + AUTH + "Content-Type: multipart/form-data; boundary=BND\r\n"
                 "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(status(r.resp) == 400);
  }
  // no delimiter after the file: body ends first
  {
    std::string body = "--BND\r\nContent-Disposition: form-data; name=\"file\"\r\n\r\n" + B;
    r = exchange("POST /photo/upload HTTP/1.1\r\n" + AUTH + "Content-Type: multipart/form-data; boundary=BND\r\n"
                 "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    CHECK(status(r.resp) == 400);
    CHECK(cur_image() == A);
  }
  // missing boundary, missing length, too large
  r = exchange("POST /photo/upload HTTP/1.1\r\n" + AUTH + "Content-Type: multipart/form-data\r\nContent-Length: 5\r\n\r\nhello");
  CHECK(status(r.resp) == 400);
  r = exchange("POST /photo/upload HTTP/1.1\r\n" + AUTH + "Content-Type: multipart/form-data; boundary=x\r\n\r\n");
  CHECK(status(r.resp) == 411);
  {
    // 413 early while the client is still sending a 60 KB body: the drain lets the reply arrive (no RST)
    std::string body(60000, 'z');
    r = exchange("POST /photo/upload HTTP/1.1\r\n" + AUTH + "Content-Type: multipart/form-data; boundary=x\r\n"
                 "Content-Length: 300000\r\n\r\n" + body, 0, true);
    CHECK(status(r.resp) == 413);
    CHECK(r.resp.find("Payload Too Large") != std::string::npos);
    CHECK(!r.reset);
  }

  // 9. filename sanitising and /photo/list JSON
  r = exchange(upload_req(B, "boundary=BND", "BND", "", "", "a\\\x01<x>.jpg"));
  CHECK(status(r.resp) == 200);
  r = exchange(get("/photo/list"));
  CHECK(r.resp.find("\"name\":\"a___x_.jpg\"") != std::string::npos);

  // 10. Expect: 100-continue
  r = exchange(upload_req(A, "boundary=BND", "BND", "", "", "e.jpg", "Expect: 100-continue\r\n"));
  CHECK(r.resp.rfind("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK", 0) == 0);

  // 11. /photo/delete sets fresh
  S.fresh = false;
  r = exchange(get("/photo/delete"));
  CHECK(status(r.resp) == 200 && S.img_len == 0 && S.fresh.load());
  S.fresh = false;
  // re-upload after delete is a real write (nothing to compare with)
  r = exchange(upload_req(A));
  CHECK(status(r.resp) == 200 && cur_image() == A && S.fresh.exchange(false));

  // 12. auth: 401 without WWW-Authenticate; 401 with an unread body still arrives (drain)
  const std::string BAD = "Authorization: Basic " + base64("admin:wrong") + "\r\n";
  r = exchange("POST /photo/upload HTTP/1.1\r\n" + BAD + "Content-Type: multipart/form-data; boundary=x\r\n"
               "Content-Length: 40000\r\n\r\n" + std::string(40000, 'y'), 0, true);
  CHECK(status(r.resp) == 401 && !r.reset);
  CHECK(r.resp.find("WWW-Authenticate") == std::string::npos);
  CHECK(r.resp.find("Unauthorized") != std::string::npos);
  // no header: not counted
  for (int i = 0; i < 20; i++) exchange(get("/config", ""));
  r = exchange(get("/config"));
  CHECK(status(r.resp) == 200);
  if (!can_bind("127.0.0.2") || !can_bind("127.0.1.10")) {
    std::printf("SKIP per-IP Basic-auth limiter over loopback: 127.0.0.2 / 127.0.1.10 not bindable here "
                "(the direct limiter tests still run)\n");
  } else {
    auto st = [&](const std::string &auth, const char *ip) { return status(exchange(get("/config", auth), 0, true, ip).resp); };
    // per IP: 9 failures then a success clears; 10 failures block that IP only
    for (int i = 0; i < 9; i++) CHECK(st(BAD, "127.0.0.2") == 401);
    CHECK(st(AUTH, "127.0.0.2") == 200);
    for (int i = 0; i < 10; i++) CHECK(st(BAD, "127.0.0.2") == 401);
    CHECK(st(AUTH, "127.0.0.2") == 401);            // blocked: no comparison
    CHECK(st(AUTH, "127.0.0.1") == 200);            // another client is unaffected (global count 19 < 30)
    g_clock_us += 59000 * 1000LL;
    CHECK(st(AUTH, "127.0.0.2") == 401);
    g_clock_us += 1000 * 1000LL;
    CHECK(st(AUTH, "127.0.0.2") == 200);
    g_clock_us += 61000 * 1000LL;                   // fresh global window
    // a blocked entry is never evicted, nor one with a failure in the last 60 s: block .3, then 8
    // other IPs fail once; the 8th finds no free or idle slot and is refused without a comparison
    for (int i = 0; i < 10; i++) CHECK(st(BAD, "127.0.0.3") == 401);
    const uint8_t pos0 = g_auth_fail_pos;
    for (int k = 40; k < 48; k++) CHECK(st(BAD, ("127.0.0." + std::to_string(k)).c_str()) == 401);
    CHECK((g_auth_fail_pos + 30 - pos0) % 30 == 7);  // only 7 of the 8 were compared
    CHECK(st(AUTH, "127.0.0.3") == 401);            // still blocked (17 failures: global not reached)
    CHECK(st(AUTH, "127.0.0.1") == 401);            // table full of active entries: even the right password waits
    g_clock_us += 61000 * 1000LL;
    CHECK(st(AUTH, "127.0.0.3") == 200);
    CHECK(st(AUTH, "127.0.0.1") == 200);
    // every slot blocked: a new IP gets 401 without a comparison until a slot frees
    for (auto &p : g_auth_peers) { p = AuthPeer{}; p.ip = 0x01020304; p.used = ++g_auth_seq; p.blocked = true; p.until = now_ms64() + 30000; }
    CHECK(st(AUTH, "127.0.0.4") == 401);
    g_clock_us += 30000 * 1000LL;
    CHECK(st(AUTH, "127.0.0.4") == 200);
    // 12-IP cycling attack: capped by the global ceiling (30 comparisons, then everyone gets 401 for 60 s)
    g_clock_us += 61000 * 1000LL;
    for (auto &p : g_auth_peers) p = AuthPeer{};
    int compares = 0;
    for (int i = 0; i < 200 && !g_auth_all_blocked; i++) {
      const uint8_t pos = g_auth_fail_pos;
      CHECK(st(BAD, ("127.0.1." + std::to_string(10 + i % 12)).c_str()) == 401);
      compares += g_auth_fail_pos != pos;
    }
    CHECK(compares == 30 && g_auth_all_blocked);
    const uint8_t pos1 = g_auth_fail_pos;
    for (int i = 0; i < 50; i++) st(BAD, ("127.0.1." + std::to_string(10 + i % 12)).c_str());
    CHECK(g_auth_fail_pos == pos1 && g_auth_all_blocked);  // nothing compared while globally blocked
    CHECK(st(AUTH, "127.0.0.1") == 401);
    g_clock_us += 60000 * 1000LL;
    CHECK(st(AUTH, "127.0.0.1") == 200);
    g_clock_us += 61000 * 1000LL;
  }

  // 12b. no IPv4 peer (an AF_UNIX socketpair: getpeername gives no AF_INET address) -> the address-0 entry
  {
    auto st_unix = [&](const std::string &auth) {
      int sv[2];
      socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
      const std::string req = get("/config", auth);
      CHECK(send(sv[1], req.data(), req.size(), 0) == (ssize_t) req.size());
      shutdown(sv[1], SHUT_WR);
      serve(sv[0]);  // closes sv[0]
      std::string resp;
      char buf[1024];
      ssize_t n;
      while ((n = recv(sv[1], buf, sizeof(buf), 0)) > 0) resp.append(buf, n);
      close(sv[1]);
      return status(resp);
    };
    g_clock_us += 61000 * 1000LL;
    for (auto &p : g_auth_peers) p = AuthPeer{};
    for (int i = 0; i < 10; i++) CHECK(st_unix(BAD) == 401);
    bool zero_blocked = false;
    for (auto &p : g_auth_peers) zero_blocked |= p.used != 0 && p.ip == 0 && p.blocked;
    CHECK(zero_blocked);
    CHECK(st_unix(AUTH) == 401);
    CHECK(status(exchange(get("/config")).resp) == 200);  // 127.0.0.1 has its own entry
    g_clock_us += 61000 * 1000LL;
    CHECK(st_unix(AUTH) == 200);
  }

  // 13. reason phrases
  CHECK(strcmp(reason(500), "Internal Server Error") == 0 && strcmp(reason(429), "Too Many Requests") == 0 &&
        strcmp(reason(421), "Misdirected Request") == 0 && strcmp(reason(304), "Not Modified") == 0);

  // 14. deadline: a header byte every 20 ms with the clock running x200 (10 s = 50 ms real)
  {
    g_clock_speed = 200;
    r = exchange("GET /config HTTP/1.1\r\nHost: x\r\nX-Slow: " + std::string(200, 'a') + "\r\n\r\n", 20);
    CHECK(g_deadline_hit);
    CHECK(r.resp.empty());
    CHECK(r.served_ms < 400);
    // upload gets 30 s: a body arriving within that finishes (x200: 150 ms); drip 1 byte/ms
    g_clock_speed = 100;  // 30 s = 300 ms real
    std::string req = upload_req(A);
    size_t hdr = req.find("\r\n\r\n") + 4;
    // headers fast, body over ~ (A.size() / 64) ms
    int c = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(g_port);
    connect(c, (sockaddr *) &a, sizeof(a));
    int s = accept(g_listen, nullptr, nullptr);
    std::thread w([&] {
      send(c, req.data(), hdr, MSG_NOSIGNAL);
      for (size_t o = hdr; o < req.size(); o += 1024) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));  // ~10 chunks*15ms=150 ms real = 15 s fake
        send(c, req.data() + o, std::min<size_t>(1024, req.size() - o), MSG_NOSIGNAL);
      }
    });
    serve(s);
    w.join();
    char buf[512];
    ssize_t n = recv(c, buf, sizeof(buf) - 1, 0);
    buf[n > 0 ? n : 0] = 0;
    CHECK(strstr(buf, "200 OK") != nullptr);  // beyond the 10 s header deadline, within 30 s
    close(c);
    g_clock_speed = 0;
  }

  // 15. ring wrap uses Content-Length (not MAX_IMG): a slot near the end is used when the body fits
  {
    S.next_off = g_part.size - 12 * 4096;  // 48 KB left: enough for a 9 KB body, not for MAX_IMG
    r = exchange(upload_req(B));
    CHECK(status(r.resp) == 200 && S.img_off == g_part.size - 12 * 4096 && cur_image() == B);
    r = exchange(upload_req(A));  // next_off now ~ size - 9 sectors... still fits
    CHECK(status(r.resp) == 200 && cur_image() == A);
    S.next_off = g_part.size - 4096;  // too small for the body: wraps to 0
    r = exchange(upload_req(B));
    CHECK(status(r.resp) == 200 && S.img_off == 0 && cur_image() == B);
  }
  // 16. the current picture's sectors are never erased by a failed, diverging or wrapped upload
  {
    auto range_erases = [](size_t off, size_t len) {
      int t = 0;
      for (size_t s = off / 4096; s < (off + len + 4095) / 4096; s++) t += g_erase_count[s];
      return t;
    };
    S.next_off = 0x40000;
    CHECK(status(exchange(upload_req(A)).resp) == 200);
    size_t o = S.img_off, l = S.img_len;
    int e = range_erases(o, l);
    CHECK(status(exchange(upload_req(prog)).resp) == 400);             // failed
    CHECK(range_erases(o, l) == e && S.img_off == o);
    CHECK(status(exchange(upload_req(A + "Q")).resp) == 200);           // diverging at the very end
    CHECK(range_erases(o, l) == e && S.img_off != o);
    o = S.img_off; l = S.img_len; e = range_erases(o, l);
    S.next_off = g_part.size - 4096;                                     // wraps to 0
    CHECK(status(exchange(upload_req(B)).resp) == 200 && S.img_off == 0);
    CHECK(range_erases(o, l) == e);
    // too small a partition: the wrapped slot would hit the current picture -> refused, nothing erased
    size_t keep = g_part.size;
    g_part.size = 6 * 4096;
    memcpy(g_flash + 4096, A.data(), A.size());
    S.img_off = 4096; S.img_len = A.size(); S.next_off = 4 * 4096;
    int all = total_erases();
    CHECK(status(exchange(upload_req(B)).resp) == 500);
    CHECK(total_erases() == all && cur_image() == A);
    g_part.size = 2 * 4096;                                              // smaller than the body
    S.img_len = 0; S.next_off = 0;
    CHECK(status(exchange(upload_req(B)).resp) == 500);
    CHECK(total_erases() == all);
    g_part.size = keep;
  }

  // 17. flash pacing: once >= 20 ms of flash time built up, the writer sleeps that long
  for (long long cost : {45000LL, 8000LL}) {  // per sector erase: one erase over / under the 20 ms slice
    S.next_off = 0x60000;
    CHECK(status(exchange(upload_req(B)).resp) == 200);
    g_erase_cost_us = cost;
    g_delays.clear(); g_delay_total_ms = 0;
    int e0 = total_erases();
    CHECK(status(exchange(upload_req(B + "Q")).resp) == 200);           // diverges at the end: prefix copy
    int erases = total_erases() - e0;
    CHECK(erases == 3);
    const long flash_ms = (long) (erases * cost / 1000);  // the fake flash only spends time erasing
    CHECK(!g_delays.empty());
    CHECK(g_delay_total_ms >= flash_ms - 20);               // at most one slice left unslept
    CHECK(g_delay_total_ms <= flash_ms + 20);               // no more than the flash time (+ one slice)
    for (uint32_t d : g_delays) CHECK(d >= 20);             // never a sleep below the threshold
    g_erase_cost_us = 0;
  }
  CHECK(g_bad_writes == 0);  // every write landed on erased flash
}

// ---------------------------------------------------------------- limiter, direct
static void reset_limiter() {
  using namespace geekdisp;
  for (auto &p : g_auth_peers) p = AuthPeer{};
  g_auth_fail_n = g_auth_fail_pos = 0;
  g_auth_all_blocked = false;
  g_auth_ceiling = true;
}
static void test_limiter() {
  using namespace geekdisp;
  const std::string GOOD = "Basic " + base64("admin:secret123"), WRONG = "Basic " + base64("admin:nope");
  const int64_t DAY = 86400000LL * 1000;  // us
  auto compared = [&](uint32_t ip) {      // one wrong attempt; true when it was compared (a failure recorded)
    const uint8_t pos = g_auth_fail_pos, n = g_auth_fail_n;
    CHECK(!auth_check(ip, WRONG));
    return g_auth_fail_pos != pos || g_auth_fail_n != n;
  };
  // stale per-IP block far past expiry (+25 d, +50 d: beyond 2^31 and 2^32 ms)
  for (int64_t jump : {25 * DAY, 50 * DAY}) {
    reset_limiter();
    for (int i = 0; i < 10; i++) compared(5);
    CHECK(!auth_check(5, GOOD));
    g_clock_us += jump;
    CHECK(auth_check(5, GOOD));
    for (int i = 0; i < 10; i++) compared(5);      // block again, then leave it unread past expiry
    g_clock_us += jump;
    CHECK(auth_check(6, GOOD));                     // another IP fine
    CHECK(auth_check(5, GOOD));
  }
  // stale global block far past expiry
  for (int64_t jump : {25 * DAY, 50 * DAY}) {
    reset_limiter();
    for (int i = 0; i < 30; i++) compared(100 + i % 8);
    CHECK(g_auth_all_blocked && !auth_check(1, GOOD));
    g_clock_us += jump;
    CHECK(auth_check(1, GOOD) && !g_auth_all_blocked);
  }
  // 12-IP cycling, one attempt per 300 ms for 15 min: <= 30 comparisons in every rolling 60 s
  reset_limiter();
  g_clock_us += DAY;
  std::vector<int64_t> at;
  for (int i = 0; i < 3000; i++) {
    if (compared(200 + i % 12)) at.push_back(now_ms64());
    g_clock_us += 300 * 1000;
  }
  size_t worst = 0;
  for (size_t i = 0, j = 0; i < at.size(); i++) {
    while (at[i] - at[j] >= 60000) j++;
    worst = std::max(worst, i - j + 1);
  }
  CHECK(worst == 30);
  CHECK(at.size() >= 200 && at.size() <= 30 * (900 / 60 + 1));
  // boundary burst: 29 failures, then just under 60 s later a burst -> only 1 more compared
  reset_limiter();
  g_clock_us += DAY;
  for (int i = 0; i < 29; i++) CHECK(compared(300 + i % 8));  // 8 IPs: all get a slot
  g_clock_us += 59999 * 1000;
  int n = 0;
  for (int i = 0; i < 40; i++) n += compared(300 + i % 8);
  CHECK(n == 1 && g_auth_all_blocked);
  // ... while 1 ms later (the first 29 aged out) a fresh burst of 29 more would have been allowed
  reset_limiter();
  g_clock_us += DAY;
  for (int i = 0; i < 29; i++) compared(300 + i % 8);
  g_clock_us += 60000 * 1000;
  n = 0;
  for (int i = 0; i < 40; i++) n += compared(400 + i % 8);  // the old entries are idle now
  CHECK(n == 30 && g_auth_all_blocked);  // the oldest 29 are outside the window: 30 new ones, then blocked
  // without the global ceiling (test hook), cycling 12 or 20 IPs is still capped by the slots:
  // an entry is only evicted when idle, so <= 8 x 10 comparisons per rolling 60 s
  for (int nip : {12, 20}) {
    reset_limiter();
    g_auth_ceiling = false;
    g_clock_us += DAY;
    std::vector<int64_t> at2;
    for (int i = 0; i < 6000; i++) {  // one attempt per 100 ms for 10 min
      if (compared(500 + i % nip)) at2.push_back(now_ms64());
      g_clock_us += 100 * 1000;
    }
    size_t worst2 = 0;
    for (size_t i = 0, j = 0; i < at2.size(); i++) {
      while (at2[i] - at2[j] >= 60000) j++;
      worst2 = std::max(worst2, i - j + 1);
    }
    CHECK(worst2 <= 80);
    CHECK(worst2 > 30);  // the ceiling really was off
  }
  // a correct client on another IP is unaffected by one blocked IP
  reset_limiter();
  g_clock_us += DAY;
  for (int i = 0; i < 10; i++) compared(7);
  CHECK(!auth_check(7, GOOD) && auth_check(8, GOOD));
  reset_limiter();
  g_clock_us += DAY;
}

// ---------------------------------------------------------------- recv/send bounds (real time)
static void test_bounds() {
  using namespace geekdisp;
  g_clock_speed = 1;
  // recv: SO_RCVTIMEO follows the time left, so a recv can't outlast the deadline
  int sv[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  timeval tv{5, 0};
  setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  g_rcvto = g_sndto = SOCK_TIMEOUT_MS;
  g_deadline = now_ms() + 300;
  g_deadline_hit = false;
  auto t = std::chrono::steady_clock::now();
  char b;
  CHECK(recv_dl(sv[0], &b, 1) < 0);
  long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
  CHECK(ms >= 250 && ms < 1000);
  CHECK(g_deadline_hit);  // a recv that timed out at the deadline marks it (serve() then skips the drain)
  CHECK(recv_dl(sv[0], &b, 1) < 0 && g_deadline_hit);
  close(sv[0]); close(sv[1]);
  // send: a client that stops reading is cut at deadline + SEND_GRACE_MS
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  g_rcvto = g_sndto = SOCK_TIMEOUT_MS;
  g_deadline = now_ms() - SEND_GRACE_MS + 300;
  g_deadline_hit = false;
  std::string big(4 << 20, 'x');
  t = std::chrono::steady_clock::now();
  send_all(sv[0], big.data(), big.size());
  ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
  CHECK(ms >= 250 && ms < 1000 && g_deadline_hit);
  close(sv[0]); close(sv[1]);
  // past the bare deadline but within SEND_GRACE_MS, a reply still goes out
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  g_rcvto = g_sndto = SOCK_TIMEOUT_MS;
  g_deadline = now_ms() - 1000;
  g_deadline_hit = false;
  send_all(sv[0], "hello", 5);
  char got5[8] = {0};
  CHECK(recv(sv[1], got5, sizeof(got5), 0) == 5 && strcmp(got5, "hello") == 0 && !g_deadline_hit);
  close(sv[0]); close(sv[1]);
  // a slow but live reader gets a 56 KB page
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  int small = 4096;
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
  setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
  g_rcvto = g_sndto = SOCK_TIMEOUT_MS;
  g_deadline = now_ms() + 10000;
  g_deadline_hit = false;
  std::string page(56 * 1024, 'p');
  size_t got = 0;
  std::thread rd([&] {
    char buf[2048];
    while (got < page.size()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      ssize_t n = recv(sv[1], buf, sizeof(buf), 0);
      if (n <= 0) break;
      got += n;
    }
  });
  send_all(sv[0], page.data(), page.size());
  rd.join();
  CHECK(got == page.size() && !g_deadline_hit);
  close(sv[0]); close(sv[1]);
  g_clock_speed = 0;
}

// ---------------------------------------------------------------- strip drawing
static void test_draw() {
  using namespace geekdisp;
  const std::string A = slurp("a.jpg"), SMALL = slurp("small420.jpg"), C422 = slurp("c422.jpg");
  for (const std::string *img : {&A, &SMALL, &C422}) {
    memcpy(g_flash + 0x80000, img->data(), img->size());
    S.img_off = 0x80000;
    S.img_len = img->size();
    // reference: one full decode
    FakeDisp ref;
    memset(ref.fb, 0, sizeof(ref.fb));
    {
      DecodeCtx c{&ref, S.img_off, S.img_len, 0, 0, 240};
      JDEC jd;
      CHECK(jd_prepare(&jd, jpeg_in, g_pool, sizeof(g_pool), &c) == JDR_OK);
      CHECK(jd_decomp(&jd, jpeg_out, 0) == JDR_OK);
    }
    FakeDisp d;
    memset(d.fb, 0, sizeof(d.fb));
    for (int y0 = 0; y0 < 240; y0 += 60) {
      d.clip0 = y0; d.clip1 = y0 + 60;
      d.min_y = 1000; d.max_y = -1;
      if (y0 == 60) {  // an upload lands mid-frame: this frame keeps its snapshot
        S.img_off = 0; S.img_len = 0;
      }
      CHECK(draw(d, y0, y0 + 60));
      if (d.max_y >= 0) {
        CHECK(d.max_y >= y0);             // nothing drawn entirely above the strip
        CHECK(d.min_y < y0 + 60);         // nothing starting at/below the strip
        CHECK(d.min_y > y0 - 16);
      }
    }
    CHECK(memcmp(d.fb, ref.fb, sizeof(d.fb)) == 0);
    // next frame sees the change
    CHECK(!draw(d, 0, 60));
    // lock timeout at y0 == 0 keeps the previous snapshot
    S.img_off = 0x80000; S.img_len = img->size();
    CHECK(draw(d, 0, 60));
    S.img_len = 0;
    g_lock_fail = 1;
    CHECK(draw(d, 0, 60));
    g_lock_fail = 0;
  }
}

int main() {
  test_boundary();
  test_filename();
  test_equal_ct();
  test_delim();
  test_e2e();
  test_draw();
  test_bounds();
  test_limiter();
  if (g_fail) {
    std::printf("%d of %d checks failed\n", g_fail, g_checks);
    return 1;
  }
  std::printf("%d checks passed\n", g_checks);
  return 0;
}
