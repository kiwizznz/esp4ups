#pragma once

// APC Microlink, read only, over the USB HID tunnel of APC Smart-UPS models.
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Some APC Smart-UPS models, such as the Smart-UPS C (SMC), report load, power and mains
// readings only through Microlink, APC's own protocol, not through standard USB HID. Over
// USB it travels inside two vendor HID reports (usage page 0xFF86: usage 0xFC from the
// host, 0xFD from the UPS). The UPS keeps its data in fixed-width pages; the host sends
// one byte to ask for a page and the UPS answers with the next one in its rotation. Page 0
// gives the page size and count, and a descriptor across the first pages names every
// value and says where it sits in the data pages.
//
// The protocol logic is a port of the experimental apcmicrolink driver in Network UPS
// Tools (drivers/apcmicrolink.c, Copyright (C) 2026 Lukas Schmid and Nicolai Brogaard,
// GPL-2.0-or-later), cut down to reading.
//
// Read only: the client sends the three one-byte control messages (next page, start,
// stop) and one write, the login answer that APC's PowerChute also sends when it connects
// (see Microlink::build_login_). The UPS serves no live readings until it gets that answer.
// There is no code path that writes anything else, so this cannot switch outlets, start
// tests or change settings.
//
// Plain C++ with no ESP-IDF or ESPHome dependencies, so it is unit-tested on a desktop
// (tests/test_microlink.cpp).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace esphome::hid_ups {

namespace microlink {

// One-byte messages from the host.
static constexpr uint8_t NEXT = 0xFE;  // acknowledge the last page and ask for the next
static constexpr uint8_t INIT = 0xFD;  // start a session
static constexpr uint8_t STOP = 0xF7;  // end a session; sent just before INIT, as PowerChute does

// The two check bytes that close every frame: a Fletcher-style sum, modulo 255.
void checksum(const uint8_t *buf, size_t len, uint8_t *c0, uint8_t *c1);
bool checksum_ok(const uint8_t *frame, size_t len);

// Limits, so a broken or hostile device can't make the descriptor walk recurse, loop or
// report without bound. The SMC1500IC's descriptor nests 9 deep, with 292 values and
// paths of up to 15 characters.
static constexpr size_t MAX_PATH = 48;
static constexpr unsigned MAX_DEPTH = 16;
static constexpr size_t MAX_USAGES = 1024;
static constexpr size_t MAX_STEPS = 65536;

// Called for every value the descriptor declares: its path (such as "2:4.7.28"), where its
// bytes start in the page data and how many there are. Skipped values take up space but
// hold nothing.
using UsageFn = std::function<void(const char *path, uint32_t offset, uint8_t size, bool skipped)>;

// Walks the descriptor in blob[table_start, blob_len). The first value's bytes are at
// data_offset, and each value follows the one before. Returns false if the descriptor is
// malformed or exceeds the limits above (values already reported are still reported).
bool parse_descriptor(const uint8_t *blob, size_t blob_len, size_t table_start, uint32_t data_offset,
                      const UsageFn &fn);

// Microlink dates count days from 2000-01-01. Writes YYYY-MM-DD.
bool date_to_string(uint32_t days, char *out, size_t out_size);

// Readable text for the cause of the UPS's last status change (MlValue::TRANSFER_REASON),
// or nullptr for a code it doesn't know.
const char *transfer_reason_text(uint32_t code);

// Readable text for the battery lifetime bits (MlValue::BATTERY_LIFETIME), or nullptr.
const char *battery_lifetime_text(uint32_t bits);

}  // namespace microlink

// The values this client reads. Paths and scales follow NUT's apcmicrolink maps.
enum class MlValue : uint8_t {
  LOAD,                    // % of the real power rating
  LOAD_APPARENT,           // % of the apparent power rating
  REAL_POWER_NOMINAL,      // W
  APPARENT_POWER_NOMINAL,  // VA
  INPUT_VOLTAGE,           // V
  INPUT_FREQUENCY,         // Hz
  OUTPUT_VOLTAGE,          // V
  OUTPUT_CURRENT,          // A
  OUTPUT_FREQUENCY,        // Hz
  TEMPERATURE,             // degrees C
  EFFICIENCY,              // %; negative values are codes such as -2 "load too low"
  OUTPUT_ENERGY,           // running total of energy delivered (unit not documented)
  BATTERY_VOLTAGE,         // V
  BATTERY_CHARGE,          // %
  BATTERY_RUNTIME,         // s
  TRANSFER_HIGH,           // V: above this the UPS goes to battery
  TRANSFER_LOW,            // V: below this the UPS goes to battery
  BATTERY_TRANSFERS,       // times the UPS has gone to battery
  STATUS,                  // bits: 1 online, 2 on battery, 3 bypass, 4 output off, 7 test, 21 overload
  TRANSFER_REASON,         // code, see microlink::transfer_reason_text()
  BATTERY_DATE,            // days since 2000-01-01: when the battery was fitted, as set in the UPS
  BATTERY_REPLACE_DATE,    // days since 2000-01-01: when the UPS says to replace the battery
  BATTERY_LIFETIME,        // bits, see microlink::battery_lifetime_text()
  COUNT
};
static constexpr size_t ML_VALUE_COUNT = static_cast<size_t>(MlValue::COUNT);

class Microlink {
 public:
  enum class State : uint8_t {
    IDLE,      // not talking to the UPS
    STARTING,  // sending stop + start until the UPS answers
    RUNNING,   // in a session, asking for one page after another
    BACKOFF,   // the UPS didn't answer or refused the login; waiting before trying again
  };
  enum class Level : uint8_t { ERROR, WARN, INFO, DEBUG };
  using LogFn = std::function<void(Level level, const char *msg)>;

  // Timings. NUT measured 25 ms per page on an SMC1500IC; the UPS sends 105 pages.
  static constexpr uint32_t INIT_RETRY_MS = 1000;       // between start attempts
  static constexpr unsigned INIT_ATTEMPTS = 10;         // before backing off
  static constexpr uint32_t REPLY_TIMEOUT_MS = 1000;    // ask again if no page comes
  static constexpr uint32_t SESSION_TIMEOUT_MS = 10000; // start a new session after this long without a page
  static constexpr uint32_t LOGIN_GRACE_MS = 15000;     // for the UPS to accept the login
  static constexpr uint32_t FRESH_MS = 30000;           // measurements older than this are not reported
  static constexpr uint32_t SLOW_FRESH_MS = 600000;     // nor ratings and settings older than this
  static constexpr uint32_t BACKOFF_MIN_MS = 30000;
  static constexpr uint32_t BACKOFF_MAX_MS = 300000;
  static constexpr uint32_t REFUSED_BACKOFF_MS = 900000;
  static constexpr unsigned MAX_REFUSALS = 3;           // refused logins before giving up until reset()
  static constexpr uint32_t STABLE_MS = 60000;          // live this long: reset the backoff

  void set_log(LogFn fn) { this->log_fn_ = std::move(fn); }
  // Seeds the two random bytes in the login answer.
  void set_seed(uint32_t seed) { this->rng_ = seed ? seed : 0x9E3779B9u; }
  // Wait this long after a page before asking for the next. 0 asks at once, as PowerChute does.
  void set_request_gap(uint32_t ms) { this->gap_ms_ = ms; }

  void start(uint32_t now);      // start talking, if idle and not given up
  void stop();                   // stop talking; keeps what was learned
  void reset();                  // forget the device too (unplugged); allows trying again
  void retry_now(uint32_t now);  // if waiting to retry, start a session now

  // The payload of one tunnel Input report: the bytes after the report ID.
  void feed(const uint8_t *data, size_t len, uint32_t now);
  // The next message for the UPS, if one is due: copies it to `out` and returns its
  // length, or returns 0. Send each message before asking for the next.
  size_t poll(uint32_t now, uint8_t *out, size_t out_size);

  // A value from pages received in the last FRESH_MS (SLOW_FRESH_MS for ratings and settings).
  // False if this UPS doesn't have it, or it hasn't been read recently.
  bool get(MlValue v, uint32_t now, float *out) const;
  bool get_raw(MlValue v, uint32_t now, uint32_t *out) const;
  // Power drawn from the outputs: the load % of the UPS's real (W) and apparent (VA) ratings.
  bool real_power(uint32_t now, float *watts) const;
  bool apparent_power(uint32_t now, float *va) const;

  State state() const { return this->state_; }
  // In a session, logged in (or no login needed) and receiving pages.
  bool live() const { return this->state_ == State::RUNNING && this->login_ok_; }
  // A message has gone out and the UPS's answer hasn't come, nor has the wait for it run out.
  bool awaiting_reply(uint32_t now) const;
  // Stopped for good (until reset()): the UPS has nothing this can read, or refused the
  // login MAX_REFUSALS times.
  bool gave_up() const { return this->gave_up_; }
  bool layout_known() const { return this->layout_ok_; }
  uint8_t page_width() const { return this->width_; }
  uint8_t page_count() const { return this->count_; }
  uint16_t value_count() const { return this->usages_; }
  uint32_t frames() const { return this->frames_; }
  uint32_t timeouts() const { return this->timeouts_; }
  uint32_t sessions() const { return this->session_; }

 protected:
  struct Pos {
    uint32_t offset{0};
    uint8_t size{0};  // 0: this UPS doesn't have the value
  };
  enum Login : uint8_t { L_SERIAL, L_MASTER, L_SLAVE, L_STATUS, L_COUNT };
  enum class Built : uint8_t { OK, NOT_YET, IMPOSSIBLE };

  void log_(Level level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
  void begin_session_(uint32_t now);
  void back_off_(uint32_t now, uint32_t ms);
  void give_up_(const char *why);
  bool extract_frame_(uint32_t now);
  size_t frame_len_at_(size_t start) const;
  void process_frame_(const uint8_t *frame, size_t len, uint32_t now);
  bool on_page0_(const uint8_t *data, size_t len);
  void clear_layout_();
  bool structure_seen_() const;
  void parse_layout_();
  Built build_login_();
  void check_login_(uint32_t now);
  bool seen_in_session_(const Pos &p, uint32_t session) const;
  bool fresh_(const Pos &p, uint32_t now, uint32_t max_age) const;
  bool read_(const Pos &p, uint32_t now, uint32_t max_age, uint32_t *out) const;
  uint8_t random_byte_();

  LogFn log_fn_;
  State state_{State::IDLE};
  bool gave_up_{false};
  uint32_t state_ms_{0};
  uint32_t backoff_ms_{0};
  uint32_t next_backoff_ms_{BACKOFF_MIN_MS};
  uint32_t rng_{0x9E3779B9u};
  uint32_t gap_ms_{0};

  // Session
  uint32_t session_{0};
  unsigned attempts_{0};
  bool send_init_{false};
  bool want_next_{false};
  uint32_t last_request_ms_{0};
  uint32_t last_frame_ms_{0};
  uint32_t live_since_ms_{0};
  uint32_t last_sweep_ms_{0};
  std::vector<uint8_t> rx_;

  // Layout, from page 0 and the descriptor
  uint8_t header_[12]{};  // page 0's header, as last read
  uint8_t width_{0};
  uint8_t count_{0};
  uint8_t flags_{0};
  uint8_t descriptor_version_{0};
  uint16_t series_{0};
  uint32_t data_offset_{0};
  bool layout_ok_{false};
  bool layout_failed_{false};
  uint16_t usages_{0};
  Pos values_[ML_VALUE_COUNT];
  Pos login_[L_COUNT];

  // Page cache
  std::vector<uint8_t> pages_;
  std::vector<uint32_t> page_ms_;       // when each page last came
  std::vector<uint32_t> page_session_;  // in which session (0: never, or too long ago)

  // Login
  uint8_t login_frame_[9]{};
  bool login_pending_{false};
  bool login_sent_{false};
  bool login_ok_{false};
  uint32_t login_ms_{0};
  unsigned refusals_{0};

  // Counters for the logs
  uint32_t frames_{0};
  uint32_t timeouts_{0};
};

}  // namespace esphome::hid_ups
