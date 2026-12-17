// Desktop test of the Microlink client (components/hid_ups/microlink.cpp).
//
// The fixture, fixtures/smc1500ic_microlink_pages.bin, is the page memory of an APC
// Smart-UPS C 1500 (SMC1500IC, firmware UPS 02.0 / ID=1061), read over Microlink on
// 2026-12-08: 105 pages of 32 bytes. Pages 0-63 (header and descriptor) are as the UPS
// sent them. In the data pages only the readings this client uses are kept; everything
// else is zeroed, and the serial number and login challenge are made up.
//
// A simulated UPS below serves those pages the way the real one did, so the tests cover
// the whole exchange: starting a session, reading the descriptor, the login, and the
// readings. Every message the client sends is checked against the read-only rule.
//
//   tests/run_tests.sh
#include "microlink.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

using namespace esphome::hid_ups;

static int failures = 0;

#define CHECK(cond, ...)                          \
  do {                                            \
    if (!(cond)) {                                \
      failures++;                                 \
      printf("FAIL %s:%d  ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
    }                                             \
  } while (0)

static std::vector<uint8_t> load(const char *path) {
  std::vector<uint8_t> buf(8192);
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return {};
  size_t n = fread(buf.data(), 1, buf.size(), fp);
  fclose(fp);
  buf.resize(n);
  return buf;
}

// Where this model keeps the login fields (as found by hand in the descriptor; the client
// finds them itself).
constexpr size_t WIDTH = 32;
constexpr size_t COUNT = 105;
constexpr size_t SERIAL_AT = 64 * WIDTH;           // 2:4.9.40, 16 bytes
constexpr size_t CHALLENGE_AT = 101 * WIDTH + 6;   // 2:4.8.6, 4 bytes
constexpr size_t ANSWER_PAGE = 101, ANSWER_OFFSET = 10;  // 2:4.8.5, 4 bytes
constexpr size_t STATUS_AT = 104 * WIDTH + 30;     // 2:4.8.9, 2 bytes
constexpr size_t TEMPERATURE_AT = 94 * WIDTH + 16; // 2:4.5.22
constexpr size_t EFFICIENCY_AT = 94 * WIDTH + 2;   // 3:17

// ---- Frames from the real UPS, with its own check bytes ----

static const uint8_t REAL_PAGE_0[] = {
    0x00, 0x0a, 0x20, 0x69, 0x04, 0x25, 0x01, 0x09, 0x00, 0x01, 0x00, 0x40, 0x00, 0xf8, 0x02, 0xfe, 0x04, 0xfe,
    0x09, 0x40, 0xfc, 0x10, 0x42, 0xfc, 0x10, 0x44, 0xfc, 0x20, 0xf8, 0x04, 0x16, 0xfc, 0x10, 0x79, 0x5a};
static const uint8_t REAL_PAGE_1[] = {
    0x01, 0xff, 0x02, 0x19, 0xf8, 0x04, 0x0f, 0xfc, 0x04, 0xff, 0x1c, 0xfa, 0x7f, 0xff, 0x00, 0x00, 0xf9, 0x05,
    0x1d, 0x1b, 0xfa, 0x7f, 0xff, 0x00, 0x00, 0x1a, 0xfa, 0x7f, 0xff, 0x00, 0x00, 0x48, 0xf8, 0x82, 0x36};
static const uint8_t REAL_PAGE_63[] = {
    0x3f, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7,
    0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0xf7, 0x2b, 0x96};

static void test_checksum() {
  CHECK(microlink::checksum_ok(REAL_PAGE_0, sizeof REAL_PAGE_0), "page 0 check bytes");
  CHECK(microlink::checksum_ok(REAL_PAGE_1, sizeof REAL_PAGE_1), "page 1 check bytes");
  CHECK(microlink::checksum_ok(REAL_PAGE_63, sizeof REAL_PAGE_63), "page 63 check bytes");
  uint8_t bad[sizeof REAL_PAGE_1];
  memcpy(bad, REAL_PAGE_1, sizeof bad);
  bad[5] ^= 0x01;
  CHECK(!microlink::checksum_ok(bad, sizeof bad), "corrupted page accepted");
  CHECK(!microlink::checksum_ok(bad, 2), "2-byte frame accepted");
}

// ---- The descriptor ----

struct Seen {
  std::string path;
  uint32_t offset;
  uint8_t size;
  bool skipped;
};

static std::vector<Seen> walk(const std::vector<uint8_t> &blob, size_t end, bool *ok) {
  std::vector<Seen> out;
  *ok = microlink::parse_descriptor(blob.data(), end, 12, 2048, [&](const char *p, uint32_t o, uint8_t s, bool k) {
    out.push_back({p, o, s, k});
  });
  return out;
}

static const Seen *find(const std::vector<Seen> &v, const char *path) {
  for (const auto &s : v) {
    if (s.path == path)
      return &s;
  }
  return nullptr;
}

static void test_descriptor(const std::vector<uint8_t> &pages) {
  bool ok = false;
  auto all = walk(pages, 2048, &ok);
  CHECK(ok, "descriptor parse");
  CHECK(all.size() == 292, "%zu values, NUT found 292", all.size());
  struct {
    const char *path;
    uint32_t offset;
    uint8_t size;
  } want[] = {
      {"2:4.9.40", 2048, 16},       {"2:4.9.44", 2080, 32},          {"4:16", 2112, 16},
      {"2:4.7.28", 93 * 32 + 16, 2}, {"2:4.6.25", 93 * 32 + 28, 2},   {"3:26", 94 * 32 + 10, 4},
      {"2:4.A", 97 * 32 + 6, 4},     {"2:4.8.6", CHALLENGE_AT, 4},    {"2:4.8.5", ANSWER_PAGE * 32 + ANSWER_OFFSET, 4},
      {"2:4.5.9F", 102 * 32, 4},     {"2:4.8.9", STATUS_AT, 2},
  };
  for (const auto &w : want) {
    const Seen *s = find(all, w.path);
    CHECK(s && s->offset == w.offset && s->size == w.size, "%s at %u size %u, want %u size %u", w.path,
          s ? s->offset : 0, s ? s->size : 0, w.offset, w.size);
  }
  // Arrays get an index in the path.
  CHECK(find(all, "4:13.8.1A[1].43") != nullptr, "array entry path");
  uint32_t end = 0;
  for (const auto &s : all)
    end = std::max<uint32_t>(end, s.offset + s.size);
  CHECK(end <= COUNT * WIDTH, "values end at %u, past the pages", end);
}

static bool parses(std::vector<uint8_t> d, size_t *count = nullptr) {
  size_t n = 0;
  bool ok = microlink::parse_descriptor(d.data(), d.size(), 0, 0, [&](const char *, uint32_t, uint8_t, bool) { n++; });
  if (count)
    *count = n;
  return ok;
}

// A broken or hostile descriptor must fail cleanly: no deep recursion, endless loop,
// overflow or unbounded output. Run under the sanitizers.
static void test_descriptor_limits() {
  size_t n = 0;
  CHECK(parses({0xF8, 0x02, 0xFE, 0x04, 0x28, 0x2A, 0xFC, 0x04, 0x30, 0xFF, 0xFF}, &n) && n == 3, "simple, %zu", n);

  std::vector<uint8_t> deep(200, 0xF4);  // RECURSE, nested
  CHECK(!parses(deep), "recursion depth not limited");

  std::vector<uint8_t> long_path;
  for (int i = 0; i < 8; i++) {  // arrays of one: each adds "AB[0]." to the path
    long_path.push_back(0xFD);
    long_path.push_back(0xAB);
    long_path.push_back(0x01);
  }
  long_path.push_back(0x01);
  CHECK(!parses(long_path), "path length not limited");
  std::vector<uint8_t> long_child;
  for (int i = 0; i < 16; i++) {  // children: each adds "AB."
    long_child.push_back(0xFE);
    long_child.push_back(0xAB);
  }
  CHECK(!parses(long_child), "child path length not limited");

  // Arrays of 255 inside arrays of 255: 255^4 walks without the step limit.
  std::vector<uint8_t> bomb = {0xFD, 0x01, 0xFF, 0xFD, 0x02, 0xFF, 0xFD, 0x03, 0xFF, 0xFD, 0x04, 0xFF,
                               0x05, 0xFF, 0xFF, 0xFF, 0xFF};
  CHECK(!parses(bomb, &n), "array bomb not limited");
  CHECK(n <= microlink::MAX_USAGES, "array bomb reported %zu values", n);
  // The same with no values in it: only the step limit stops it.
  CHECK(!parses({0xFD, 0x01, 0xFF, 0xFD, 0x02, 0xFF, 0xFD, 0x03, 0xFF, 0xF7, 0xFF, 0xFF, 0xFF}, &n) && n == 0,
        "empty array bomb not limited");

  std::vector<uint8_t> many(microlink::MAX_USAGES + 10, 0x01);
  CHECK(!parses(many, &n) && n == microlink::MAX_USAGES, "value count not limited (%zu)", n);

  CHECK(!parses({0xFD, 0x05, 0x00, 0x01, 0xFF}), "empty array accepted");
  CHECK(!parses({0x01, 0x00}), "token 0x00 accepted");
  CHECK(!parses({0x01, 0xE5}), "token 0xE5 accepted");
  CHECK(!parses({0x01, 0xFC}), "truncated size accepted");
  CHECK(!parses({0xFE}), "truncated child accepted");
  CHECK(!parses({0xFD, 0x05}), "truncated array accepted");
  CHECK(!parses({0x01, 0xFC, 0xFF, 0xFB, 0x00}), "skip past the end accepted");
  CHECK(!parses({0x01, 0xFA, 0x00}), "double skip past the end accepted");
  CHECK(!microlink::parse_descriptor(nullptr, 10, 0, 0, [](const char *, uint32_t, uint8_t, bool) {}), "null");
  CHECK(parses({0x01}, &n) && n == 1, "a lone value");
}

static void test_text() {
  char d[16];
  CHECK(microlink::date_to_string(0x286d, d, sizeof d) && std::string_view(d) == "2028-05-02", "date %s", d);
  CHECK(microlink::date_to_string(0x2306, d, sizeof d) && std::string_view(d) == "2024-07-19", "date %s", d);
  CHECK(microlink::date_to_string(0, d, sizeof d) && std::string_view(d) == "2000-01-01", "date %s", d);
  CHECK(microlink::date_to_string(59, d, sizeof d) && std::string_view(d) == "2000-02-29", "leap day %s", d);
  char tiny[4];
  CHECK(!microlink::date_to_string(0x286d, tiny, sizeof tiny), "date overflowed a small buffer");
  CHECK(std::string_view(microlink::transfer_reason_text(8)) == "Acceptable input", "reason 8");
  CHECK(std::string_view(microlink::transfer_reason_text(2)) == "Low input voltage", "reason 2");
  CHECK(microlink::transfer_reason_text(36) == nullptr, "reason 36");
  CHECK(std::string_view(microlink::battery_lifetime_text(1)) == "OK", "lifetime 1");
  CHECK(std::string_view(microlink::battery_lifetime_text(4)) == "Exceeded", "lifetime 4");
  CHECK(microlink::battery_lifetime_text(0) == nullptr, "lifetime 0");
}

// ---- A simulated UPS ----

static void login_sum(uint8_t *s0, uint8_t *s1, const uint8_t *p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    *s0 = static_cast<uint8_t>((*s0 + p[i]) % 255);
    *s1 = static_cast<uint8_t>((*s1 + *s0) % 255);
  }
}

class FakeUps {
 public:
  explicit FakeUps(const std::vector<uint8_t> &pages) : mem_(pages) {}

  // How it behaves
  unsigned ignore_inits{4};  // the real one answered the fifth start
  uint32_t latency_ms{25};
  bool silent{false};
  bool refuse_logins{false};
  unsigned corrupt_every{0};
  unsigned noise_every{0};   // put stray bytes before every Nth frame

  // What the client did
  unsigned stops{0}, inits{0}, nexts{0}, logins{0}, accepted{0}, sessions{0};
  std::vector<std::string> violations;
  uint8_t last_answer[2]{};

  uint8_t *mem() { return this->mem_.data(); }

  void receive(const uint8_t *m, size_t len, uint32_t now) {
    if (len == 1 && m[0] == microlink::STOP) {
      this->stops++;
      this->in_session_ = false;
      return;
    }
    if (len == 1 && m[0] == microlink::INIT) {
      this->inits++;
      if (this->silent)
        return;
      if (this->ignore_inits > 0) {
        this->ignore_inits--;
        return;
      }
      this->start_session_();
      this->send_(now);
      return;
    }
    if (len == 1 && m[0] == microlink::NEXT) {
      this->nexts++;
      if (!this->in_session_ || this->silent)
        return;
      this->advance_();
      this->send_(now);
      return;
    }
    // Anything else must be the login answer: 4 bytes to the slave password.
    if (len == 9 && m[0] == ANSWER_PAGE && m[1] == ANSWER_OFFSET && m[2] == 4 && microlink::checksum_ok(m, len)) {
      this->logins++;
      if (this->logins_this_session_++ > 0)
        this->violations.push_back("second login in one session");
      this->last_answer[0] = m[5];
      this->last_answer[1] = m[6];
      uint8_t s0 = this->mem_[4], s1 = this->mem_[3];
      login_sum(&s0, &s1, this->mem_.data(), 8);
      login_sum(&s0, &s1, this->mem_.data() + SERIAL_AT, 16);
      login_sum(&s0, &s1, this->mem_.data() + CHALLENGE_AT, 2);
      if (!this->refuse_logins && m[5] == s0 && m[6] == s1) {
        this->accepted++;
        // Like the real one: a few more status pages saying "not yet", then the rotation.
        this->seq_ = {104, 104, 104, 104, 101, 64};
        this->new_seq_ = true;
        this->authed_after_ = 4;
      }
      return;
    }
    char buf[96];
    int at = snprintf(buf, sizeof buf, "unexpected message (%zu bytes):", len);
    for (size_t i = 0; i < len && i < 12 && at < 80; i++)
      at += snprintf(buf + at, sizeof buf - at, " %02x", m[i]);
    this->violations.push_back(buf);
  }

  // A report due by `now`.
  bool next_report(uint32_t now, std::vector<uint8_t> *out) {
    if (this->outbox_.empty() || this->outbox_.front().first > now)
      return false;
    *out = std::move(this->outbox_.front().second);
    this->outbox_.pop_front();
    return true;
  }

  void inject(uint32_t at, std::vector<uint8_t> report) { this->outbox_.emplace_back(at, std::move(report)); }

 protected:
  void start_session_() {
    this->sessions++;
    this->in_session_ = true;
    this->authed_ = false;
    this->authed_after_ = -1;
    this->logins_this_session_ = 0;
    // A new challenge every session.
    this->mem_[CHALLENGE_AT] = static_cast<uint8_t>(0x5A + 17 * (this->sessions - 1));
    this->mem_[CHALLENGE_AT + 1] = static_cast<uint8_t>(0xC3 + 29 * (this->sessions - 1));
    this->mem_[STATUS_AT] = this->mem_[STATUS_AT + 1] = 0;
    // Page 0 five times, then the header and descriptor pages and the static data, then the
    // login pages (the order the real one used).
    this->seq_.clear();
    for (int i = 0; i < 5; i++)
      this->seq_.push_back(0);
    for (int p = 1; p <= 0x5c; p++)
      this->seq_.push_back(static_cast<uint8_t>(p));
    this->seq_.push_back(101);
    this->seq_.push_back(104);
    this->pos_ = 0;
    this->new_seq_ = false;
  }

  void advance_() {
    if (this->authed_after_ > 0 && --this->authed_after_ == 0) {
      this->authed_ = true;
      this->mem_[STATUS_AT + 1] = 0x01;
    }
    if (this->new_seq_) {
      this->new_seq_ = false;
      this->pos_ = 0;
      return;
    }
    this->pos_++;
    if (this->pos_ < this->seq_.size())
      return;
    this->pos_ = 0;
    if (!this->authed_ && this->authed_after_ < 0) {
      // Not logged in: the header, descriptor, static and login pages again.
      this->seq_.clear();
      for (int p = 0; p <= 0x5c; p++)
        this->seq_.push_back(static_cast<uint8_t>(p));
      this->seq_.push_back(101);
      this->seq_.push_back(104);
      return;
    }
    // Logged in: the live pages, then one static page, round and round.
    this->seq_.clear();
    for (int p = 0x5d; p <= 0x68; p++)
      this->seq_.push_back(static_cast<uint8_t>(p));
    this->seq_.push_back(static_cast<uint8_t>(0x40 + this->static_next_));
    this->static_next_ = (this->static_next_ + 1) % (0x5d - 0x40);
  }

  void send_(uint32_t now) {
    const uint8_t id = this->seq_[this->pos_];
    std::vector<uint8_t> report;
    this->replies_++;
    if (this->noise_every && this->replies_ % this->noise_every == 0) {
      report.push_back(microlink::NEXT);
      report.push_back(0x42);
      report.push_back(0x99);
    }
    const size_t start = report.size();
    report.push_back(id);
    report.insert(report.end(), this->mem_.begin() + id * WIDTH, this->mem_.begin() + (id + 1) * WIDTH);
    uint8_t c0, c1;
    microlink::checksum(report.data() + start, WIDTH + 1, &c0, &c1);
    if (this->corrupt_every && this->replies_ % this->corrupt_every == 0)
      c1 ^= 0x5A;
    report.push_back(c0);
    report.push_back(c1);
    report.resize(63, 0);  // the Input report's size
    this->outbox_.emplace_back(now + this->latency_ms, std::move(report));
  }

  std::vector<uint8_t> mem_;
  bool in_session_{false};
  bool authed_{false};
  bool new_seq_{false};
  int authed_after_{-1};
  unsigned logins_this_session_{0};
  std::vector<uint8_t> seq_;
  size_t pos_{0};
  unsigned static_next_{0x16};
  unsigned replies_{0};
  std::deque<std::pair<uint32_t, std::vector<uint8_t>>> outbox_;
};

// Runs the client against the simulated UPS, one millisecond at a time.
struct Bench {
  explicit Bench(const std::vector<uint8_t> &pages) : ups(pages) {
    this->ml.set_seed(1);
    this->ml.set_log([this](Microlink::Level, const char *msg) { this->log.push_back(msg); });
  }

  void run(uint32_t ms) {
    const uint32_t end = this->now + ms;
    for (; this->now < end; this->now++) {
      std::vector<uint8_t> report;
      while (this->ups.next_report(this->now, &report))
        this->ml.feed(report.data(), report.size(), this->now);
      uint8_t out[64];
      size_t n;
      while ((n = this->ml.poll(this->now, out, sizeof out)) != 0) {
        this->sent++;
        this->ups.receive(out, n, this->now);
      }
    }
  }

  // Runs until the client is live, or `limit` ms pass. Returns the time it took.
  uint32_t run_until_live(uint32_t limit) {
    const uint32_t start = this->now;
    while (!this->ml.live() && this->now - start < limit)
      this->run(1);
    return this->now - start;
  }

  bool logged(const char *text) const {
    for (const auto &l : this->log) {
      if (l.find(text) != std::string::npos)
        return true;
    }
    return false;
  }

  void check_read_only(const char *what) {
    for (const auto &v : this->ups.violations)
      CHECK(false, "%s: %s", what, v.c_str());
  }

  Microlink ml;
  FakeUps ups;
  uint32_t now{0};
  unsigned sent{0};
  std::vector<std::string> log;
};

static float value(const Microlink &ml, MlValue v, uint32_t now) {
  float f = NAN;
  return ml.get(v, now, &f) ? f : NAN;
}

static bool near(float a, double b, double tol) { return std::fabs(a - b) <= tol; }

static void test_session(const std::vector<uint8_t> &pages) {
  Bench b(pages);
  b.ml.start(b.now);
  const uint32_t took = b.run_until_live(30000);
  CHECK(b.ml.live(), "not live after 30 s");
  // Five tries a second apart, then ~100 pages at 25 ms, then a few to log in.
  CHECK(took > 4000 && took < 9000, "live after %u ms", took);
  CHECK(b.ups.stops == 5 && b.ups.inits == 5, "%u stops, %u inits", b.ups.stops, b.ups.inits);
  CHECK(b.ups.logins == 1 && b.ups.accepted == 1, "%u logins, %u accepted", b.ups.logins, b.ups.accepted);
  // The answer the reference implementation gives for this serial number and challenge.
  CHECK(b.ups.last_answer[0] == 0x0F && b.ups.last_answer[1] == 0x6C, "login answer %02X %02X, want 0F 6C",
        b.ups.last_answer[0], b.ups.last_answer[1]);
  CHECK(b.ml.value_count() == 292, "values %u", b.ml.value_count());
  CHECK(b.ml.page_width() == 32 && b.ml.page_count() == 105, "layout %u x %u", b.ml.page_width(), b.ml.page_count());

  // A few seconds of the live rotation refreshes every live page.
  b.run(5000);
  CHECK(b.ml.live(), "dropped out");
  const uint32_t t = b.now;
  struct {
    MlValue v;
    const char *name;
    double want;
    double tol;
  } exp[] = {
      {MlValue::LOAD, "load", 32.121094, 1e-4},
      {MlValue::LOAD_APPARENT, "apparent load", 23.265625, 1e-4},
      {MlValue::REAL_POWER_NOMINAL, "W rating", 900, 0},
      {MlValue::APPARENT_POWER_NOMINAL, "VA rating", 1500, 0},
      {MlValue::INPUT_VOLTAGE, "input V", 234.875, 1e-4},
      {MlValue::INPUT_FREQUENCY, "input Hz", 49.914062, 1e-4},
      {MlValue::OUTPUT_VOLTAGE, "output V", 234.875, 1e-4},
      {MlValue::OUTPUT_CURRENT, "output A", 1.46875, 1e-5},
      {MlValue::OUTPUT_FREQUENCY, "output Hz", 49.914062, 1e-4},
      {MlValue::TEMPERATURE, "temperature", 27.640625, 1e-5},
      {MlValue::EFFICIENCY, "efficiency", 97.367188, 1e-4},
      {MlValue::OUTPUT_ENERGY, "energy", 309288, 0},
      {MlValue::BATTERY_VOLTAGE, "battery V", 26.03125, 1e-5},
      {MlValue::BATTERY_CHARGE, "charge", 100, 0},
      {MlValue::BATTERY_RUNTIME, "runtime", 859, 0},
      {MlValue::TRANSFER_HIGH, "transfer high", 253, 0},
      {MlValue::TRANSFER_LOW, "transfer low", 207, 0},
      {MlValue::BATTERY_TRANSFERS, "transfers", 114, 0},
      {MlValue::STATUS, "status", 0x2002, 0},
      {MlValue::TRANSFER_REASON, "transfer reason", 8, 0},
      {MlValue::BATTERY_DATE, "battery date", 0x2306, 0},
      {MlValue::BATTERY_REPLACE_DATE, "replace date", 0x286d, 0},
      {MlValue::BATTERY_LIFETIME, "battery lifetime", 1, 0},
  };
  static_assert(sizeof exp / sizeof exp[0] == ML_VALUE_COUNT, "every value is checked");
  for (const auto &e : exp) {
    const float v = value(b.ml, e.v, t);
    CHECK(near(v, e.want, e.tol), "%s = %f, want %f", e.name, v, e.want);
  }
  // Power: the load % of the ratings.
  float w = NAN, va = NAN;
  CHECK(b.ml.real_power(t, &w) && near(w, 289.09, 0.01), "real power %f", w);
  CHECK(b.ml.apparent_power(t, &va) && near(va, 348.98, 0.01), "apparent power %f", va);
  // Pages come about every 25 ms, and the client keeps asking without gaps.
  CHECK(b.ml.frames() > 280, "only %u pages", b.ml.frames());
  CHECK(b.ml.timeouts() == 0, "%u timeouts", b.ml.timeouts());
  b.check_read_only("session");

  // The UPS goes quiet: values stay for 30 s after their page last came, then go.
  b.ups.silent = true;
  b.run(5000);
  CHECK(!std::isnan(value(b.ml, MlValue::LOAD, b.now)), "load dropped after 5 s");
  CHECK(b.ml.timeouts() >= 3, "no retries while quiet (%u)", b.ml.timeouts());
  b.run(6000);  // over 10 s without a page: a new session
  CHECK(b.ml.state() == Microlink::State::STARTING, "no new session after 10 s quiet");
  b.run(20000);
  CHECK(std::isnan(value(b.ml, MlValue::LOAD, b.now)), "stale load still reported");
  CHECK(std::isnan(value(b.ml, MlValue::TEMPERATURE, b.now)), "stale temperature still reported");
  CHECK(!b.ml.real_power(b.now, &w), "stale power still reported");

  // It comes back: a new session, a new challenge, a new login.
  b.ups.silent = false;
  b.run_until_live(400000);
  CHECK(b.ml.live(), "not live again");
  CHECK(b.ups.logins == 2 && b.ups.accepted == 2, "second session: %u logins, %u accepted", b.ups.logins,
        b.ups.accepted);
  b.run(5000);
  CHECK(near(value(b.ml, MlValue::INPUT_VOLTAGE, b.now), 234.875, 1e-4), "values after reconnect");
  b.check_read_only("reconnect");
}

static void test_values(const std::vector<uint8_t> &pages) {
  // Signed values: -4 degrees C, and efficiency code -2 ("load too low").
  Bench b(pages);
  b.ups.mem()[TEMPERATURE_AT] = 0xFE;
  b.ups.mem()[TEMPERATURE_AT + 1] = 0x00;
  b.ups.mem()[EFFICIENCY_AT] = 0xFF;
  b.ups.mem()[EFFICIENCY_AT + 1] = 0x00;
  b.ml.start(b.now);
  b.run_until_live(30000);
  b.run(5000);
  CHECK(near(value(b.ml, MlValue::TEMPERATURE, b.now), -4.0, 1e-6), "temperature %f",
        value(b.ml, MlValue::TEMPERATURE, b.now));
  CHECK(near(value(b.ml, MlValue::EFFICIENCY, b.now), -2.0, 1e-6), "efficiency %f",
        value(b.ml, MlValue::EFFICIENCY, b.now));
  // Not read yet, or not on this UPS.
  Microlink fresh;
  float f;
  CHECK(!fresh.get(MlValue::LOAD, 0, &f), "value before any page");
  CHECK(!fresh.get(MlValue::COUNT, 0, &f), "out of range value");
  b.check_read_only("values");
}

static void test_noise(const std::vector<uint8_t> &pages) {
  // Bad check bytes on every 7th page and stray bytes before every 5th: it still gets there.
  Bench b(pages);
  b.ups.corrupt_every = 7;
  b.ups.noise_every = 5;
  b.ml.start(b.now);
  b.run_until_live(60000);
  CHECK(b.ml.live(), "not live with noise");
  b.run(5000);
  CHECK(near(value(b.ml, MlValue::LOAD, b.now), 32.121094, 1e-4), "load with noise");
  CHECK(b.ml.timeouts() > 0, "corrupt pages were not dropped");

  // A page 0 that disagrees with its own frame size (as some UPSs send) changes nothing.
  std::vector<uint8_t> bogus = {0x00, 0x0a, 0xf7, 0x69};
  bogus.resize(33, 0x00);
  uint8_t c0, c1;
  microlink::checksum(bogus.data(), bogus.size(), &c0, &c1);
  bogus.push_back(c0);
  bogus.push_back(c1);
  bogus.resize(63, 0);
  b.ups.inject(b.now, bogus);
  b.run(1000);
  CHECK(b.ml.page_width() == 32 && b.ml.value_count() == 292 && b.ml.live(), "bogus page 0 changed the layout");

  // Garbage reports, full of junk or longer than any frame, don't break anything.
  std::vector<uint8_t> junk(63);
  for (size_t i = 0; i < junk.size(); i++)
    junk[i] = static_cast<uint8_t>(i * 37 + 11);
  for (int i = 0; i < 20; i++)
    b.ml.feed(junk.data(), junk.size(), b.now);
  b.run(3000);
  CHECK(b.ml.live(), "junk broke the session");
  b.check_read_only("noise");
}

static void test_refused(const std::vector<uint8_t> &pages) {
  // A UPS that never accepts the login: wait 15 s, back off 15 min, give up after three.
  Bench b(pages);
  b.ups.refuse_logins = true;
  b.ml.start(b.now);
  b.run(30000);
  CHECK(b.ups.logins == 1, "%u logins", b.ups.logins);
  CHECK(b.ml.state() == Microlink::State::BACKOFF, "not backing off after a refused login");
  CHECK(!b.ml.live(), "live without a login");
  float f;
  CHECK(!b.ml.get(MlValue::LOAD, b.now, &f), "load without a login");
  const unsigned sent = b.sent;
  b.run(10 * 60 * 1000);
  CHECK(b.sent == sent, "sent %u messages while backing off", b.sent - sent);
  b.run(2 * 60 * 60 * 1000);
  CHECK(b.ups.logins == 3, "%u logins in total", b.ups.logins);
  CHECK(b.ml.gave_up() && b.ml.state() == Microlink::State::IDLE, "didn't give up");
  const unsigned after = b.sent;
  b.ml.start(b.now);  // stays stopped
  b.run(60 * 60 * 1000);
  CHECK(b.sent == after, "sent %u messages after giving up", b.sent - after);
  CHECK(b.logged("did not accept the login"), "no log line for the refusal");
  // Unplugging the UPS (reset) allows another go.
  b.ml.reset();
  CHECK(!b.ml.gave_up(), "reset kept the give-up");
  b.check_read_only("refused");
}

static void test_no_answer(const std::vector<uint8_t> &pages) {
  // A UPS that never answers (no Microlink at all): ten tries, then longer and longer waits.
  Bench b(pages);
  b.ups.silent = true;
  b.ml.start(b.now);
  b.run(10500);
  CHECK(b.ups.stops == 10 && b.ups.inits == 10, "%u stops, %u inits in the first try", b.ups.stops, b.ups.inits);
  CHECK(b.ml.state() == Microlink::State::BACKOFF, "not backing off");
  b.run(29000);
  CHECK(b.ups.inits == 10, "retried during the 30 s wait");
  b.run(12000);
  CHECK(b.ups.inits == 20, "%u inits after the first wait", b.ups.inits);
  b.run(58000);
  CHECK(b.ups.inits == 20, "retried during the 60 s wait (%u)", b.ups.inits);
  // An hour later it's still trying, at most every 5 minutes.
  const unsigned before = b.ups.inits;
  b.run(60 * 60 * 1000);
  const unsigned tries = (b.ups.inits - before) / 10;
  CHECK(tries >= 10 && tries <= 14, "%u tries in an hour", tries);
  CHECK(b.ups.nexts == 0, "asked for pages without a session");
  b.check_read_only("no answer");
}

static void test_layout_change(const std::vector<uint8_t> &pages) {
  // The UPS's page 0 changes between sessions (new firmware): the client reads it all again.
  Bench b(pages);
  b.ml.start(b.now);
  b.run_until_live(30000);
  b.ups.silent = true;
  b.run(12000);
  b.ups.mem()[5] ^= 0x01;  // series data version
  b.ups.silent = false;
  b.run_until_live(400000);
  CHECK(b.ml.live() && b.ml.value_count() == 292, "not live after a layout change");
  CHECK(b.logged("layout changed"), "layout change not noticed");
  b.check_read_only("layout change");
}

static void test_retry_now(const std::vector<uint8_t> &pages) {
  // Waiting to retry, it starts at once when asked (the board asks when a stuck message finally
  // goes through), but not while sitting out a refused login.
  Bench b(pages);
  b.ups.silent = true;
  b.ml.start(b.now);
  b.run(10500);
  CHECK(b.ml.state() == Microlink::State::BACKOFF, "not backing off");
  b.ml.retry_now(b.now);
  CHECK(b.ml.state() == Microlink::State::STARTING, "retry_now didn't start a session");
  b.run(500);
  CHECK(b.ups.inits == 11, "%u inits after retry_now", b.ups.inits);
  b.ml.retry_now(b.now);  // already starting: nothing changes
  CHECK(b.ml.state() == Microlink::State::STARTING, "retry_now disturbed a start");

  Bench r(pages);
  r.ups.refuse_logins = true;
  r.ml.start(r.now);
  r.run(60000);
  CHECK(r.ml.state() == Microlink::State::BACKOFF, "not backing off after a refused login");
  r.ml.retry_now(r.now);
  CHECK(r.ml.state() == Microlink::State::BACKOFF, "retry_now cut short a refused login's wait");
  r.check_read_only("retry_now");
  b.check_read_only("retry_now");
}

static void test_turns(const std::vector<uint8_t> &pages) {
  // The board lets the UPS answer before reading feature reports: awaiting_reply() says when.
  Bench b(pages);
  b.ml.set_request_gap(100);
  b.ml.start(b.now);
  b.run_until_live(30000);
  unsigned waiting = 0, idle = 0;
  const unsigned nexts = b.ups.nexts;
  for (int i = 0; i < 10000; i++) {
    b.run(1);
    if (b.ml.awaiting_reply(b.now))
      waiting++;
    else
      idle++;
  }
  // 25 ms for each answer, then a 100 ms gap: about a fifth of the time waiting.
  CHECK(waiting > 1500 && waiting < 2500, "%u ms waiting, %u idle", waiting, idle);
  const unsigned asked = b.ups.nexts - nexts;
  CHECK(asked >= 70 && asked <= 90, "%u pages asked for in 10 s with a 100 ms gap", asked);
  b.check_read_only("turns");
}

static void test_slow_values(const std::vector<uint8_t> &pages) {
  // Measurements go stale after 30 s without their page; ratings after 10 minutes.
  Bench b(pages);
  b.ml.start(b.now);
  b.run_until_live(30000);
  b.run(3000);
  float f;
  CHECK(b.ml.get(MlValue::LOAD, b.now, &f) && b.ml.get(MlValue::REAL_POWER_NOMINAL, b.now, &f), "values missing");
  b.ups.silent = true;
  b.run(31000);
  CHECK(!b.ml.get(MlValue::LOAD, b.now, &f), "load still reported after 31 s without its page");
  CHECK(!b.ml.real_power(b.now, &f), "power still reported without the load");
  CHECK(b.ml.get(MlValue::REAL_POWER_NOMINAL, b.now, &f) && near(f, 900, 0.5), "power rating lost after 31 s");
  b.run(570000);
  CHECK(!b.ml.get(MlValue::REAL_POWER_NOMINAL, b.now, &f), "power rating still reported after 10 minutes");
  b.check_read_only("slow values");
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "tests/fixtures/smc1500ic_microlink_pages.bin";
  const std::vector<uint8_t> pages = load(path);
  if (pages.size() != WIDTH * COUNT) {
    printf("can't read %s (%zu bytes)\n", path, pages.size());
    return 2;
  }
  test_checksum();
  test_descriptor(pages);
  test_descriptor_limits();
  test_text();
  test_session(pages);
  test_values(pages);
  test_noise(pages);
  test_refused(pages);
  test_no_answer(pages);
  test_layout_change(pages);
  test_retry_now(pages);
  test_turns(pages);
  test_slow_values(pages);
  printf("microlink: %s (%d failures)\n", failures ? "FAILED" : "OK", failures);
  return failures ? 1 : 0;
}
