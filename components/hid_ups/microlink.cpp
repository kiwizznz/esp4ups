// APC Microlink, read only. See microlink.h.
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported from Network UPS Tools' experimental apcmicrolink driver: drivers/apcmicrolink.c,
// Copyright (C) 2026 Lukas Schmid and Nicolai Brogaard, and drivers/apcmicrolink-maps.c,
// Copyright (C) 2026 Lukas Schmid, both GPL-2.0-or-later.

#include "microlink.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace esphome::hid_ups {

namespace microlink {

void checksum(const uint8_t *buf, size_t len, uint8_t *c0, uint8_t *c1) {
  unsigned s0 = 0, s1 = 0;
  for (size_t i = 0; i < len; i++) {
    s0 = (s0 + buf[i]) % 255u;
    s1 = (s1 + s0) % 255u;
  }
  *c0 = static_cast<uint8_t>(255u - ((s0 + s1) % 255u));
  *c1 = static_cast<uint8_t>(255u - ((s0 + *c0) % 255u));
}

bool checksum_ok(const uint8_t *frame, size_t len) {
  if (len < 3)
    return false;
  uint8_t c0, c1;
  checksum(frame, len - 2, &c0, &c1);
  return frame[len - 2] == c0 && frame[len - 1] == c1;
}

namespace {

// Descriptor tokens. 0x01-0xDF are value IDs; these are operators.
constexpr uint8_t OP_RECURSE = 0xF4;
constexpr uint8_t OP_SKIP_NEXT = 0xF5;
constexpr uint8_t OP_EXIT_BLOCK = 0xF6;
constexpr uint8_t OP_NOOP = 0xF7;
constexpr uint8_t OP_ENTER_BLOCK = 0xF8;
constexpr uint8_t OP_SKIP_USAGE_ALT = 0xF9;
constexpr uint8_t OP_DOUBLE_SKIP = 0xFA;
constexpr uint8_t OP_SKIP_USAGE = 0xFB;
constexpr uint8_t OP_USAGE_SIZE = 0xFC;
constexpr uint8_t OP_COLLECTION = 0xFD;
constexpr uint8_t OP_CHILD_NEXT = 0xFE;
constexpr uint8_t OP_BLOCK_END = 0xFF;
constexpr uint8_t OP_MIN = 0xF4;
constexpr uint8_t USAGE_MAX = 0xDF;

class Walker {
 public:
  Walker(const uint8_t *blob, size_t len, uint32_t data_offset, const UsageFn &fn)
      : blob_(blob), len_(len), data_(data_offset), fn_(fn) {}

  // Returns the position after the block, or 0 on error.
  size_t block(size_t pos, const char *path, unsigned depth) {
    if (depth > MAX_DEPTH)
      return 0;
    bool skip_next = false;
    while (pos < this->len_) {
      if (++this->steps_ > MAX_STEPS)
        return 0;
      const uint8_t token = this->blob_[pos++];
      switch (token) {
        case OP_RECURSE:
          pos = this->block(pos, path, depth + 1);
          if (pos == 0)
            return 0;
          break;
        case OP_SKIP_NEXT:
          skip_next = true;
          break;
        case OP_EXIT_BLOCK:
        case OP_BLOCK_END:
          return pos;
        case OP_NOOP:
          break;
        case OP_ENTER_BLOCK:
        case OP_CHILD_NEXT: {
          if (pos >= this->len_)
            return 0;
          char child[MAX_PATH];
          // A new object starts a path of its own ("2:"); a child extends this one ("2:4.").
          const int n = token == OP_ENTER_BLOCK ? snprintf(child, sizeof child, "%X:", this->blob_[pos])
                                                : snprintf(child, sizeof child, "%s%X.", path, this->blob_[pos]);
          pos++;
          if (n < 0 || static_cast<size_t>(n) >= sizeof child)
            return 0;
          pos = this->block(pos, child, depth + 1);
          if (pos == 0)
            return 0;
          break;
        }
        case OP_COLLECTION: {
          // An array: the same block, once per entry. Like NUT, an empty one is an error,
          // since nothing then says where its block ends.
          if (pos + 1 >= this->len_)
            return 0;
          const uint8_t id = this->blob_[pos++];
          const uint8_t entries = this->blob_[pos++];
          const size_t start = pos;
          size_t end = 0;
          for (unsigned i = 0; i < entries; i++) {
            char child[MAX_PATH];
            const int n = snprintf(child, sizeof child, "%s%X[%u].", path, id, i);
            if (n < 0 || static_cast<size_t>(n) >= sizeof child)
              return 0;
            end = this->block(start, child, depth + 1);
            if (end == 0)
              return 0;
          }
          if (end == 0)
            return 0;
          pos = end;
          break;
        }
        default:
          if (token == 0x00 || token >= OP_MIN || token > USAGE_MAX)
            return 0;
          pos = this->usage(pos, path, token, skip_next);
          if (pos == 0)
            return 0;
          skip_next = false;
          break;
      }
    }
    return pos;
  }

 protected:
  size_t usage(size_t pos, const char *path, uint8_t id, bool skipped) {
    char full[MAX_PATH];
    const size_t plen = strlen(path);
    const bool dot = plen > 0 && path[plen - 1] != ':' && path[plen - 1] != '.';
    const int n = snprintf(full, sizeof full, dot ? "%s.%X" : "%s%X", path, id);
    if (n < 0 || static_cast<size_t>(n) >= sizeof full)
      return 0;
    // A value is 2 bytes unless a size token says otherwise. The skip tokens carry the
    // value's default or limits inside the descriptor itself; they are passed over.
    unsigned size = 2;
    while (pos < this->len_) {
      const uint8_t t = this->blob_[pos];
      if (t == OP_USAGE_SIZE) {
        if (pos + 1 >= this->len_)
          return 0;
        size = this->blob_[pos + 1];
        pos += 2;
      } else if (t == OP_SKIP_USAGE || t == OP_SKIP_USAGE_ALT) {
        if (pos + 1 + size > this->len_)
          return 0;
        pos += 1 + size;
      } else if (t == OP_DOUBLE_SKIP) {
        if (pos + 1 + 2 * size > this->len_)
          return 0;
        pos += 1 + 2 * size;
      } else {
        break;
      }
    }
    if (++this->usages_ > MAX_USAGES)
      return 0;
    this->fn_(full, this->data_, static_cast<uint8_t>(size), skipped);
    this->data_ += size;
    return pos;
  }

  const uint8_t *blob_;
  size_t len_;
  uint32_t data_;
  const UsageFn &fn_;
  size_t steps_{0};
  size_t usages_{0};
};

}  // namespace

bool parse_descriptor(const uint8_t *blob, size_t blob_len, size_t table_start, uint32_t data_offset,
                      const UsageFn &fn) {
  if (blob == nullptr || table_start >= blob_len)
    return false;
  Walker w(blob, blob_len, data_offset, fn);
  return w.block(table_start, "", 0) != 0;
}

bool date_to_string(uint32_t days, char *out, size_t out_size) {
  if (days > 3000000)
    return false;
  // Days since 1970-01-01 to a civil date (Howard Hinnant's civil_from_days).
  int64_t z = static_cast<int64_t>(days) + 10957 + 719468;
  const int64_t era = z / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  y += m <= 2;
  const int n = snprintf(out, out_size, "%04d-%02u-%02u", static_cast<int>(y), m, d);
  return n > 0 && static_cast<size_t>(n) < out_size;
}

const char *transfer_reason_text(uint32_t code) {
  // APC's UPSStatusChangeCause codes, as in NUT's ups_status_change_cause_map.
  static const char *const TEXT[] = {
      "System initialization",
      "High input voltage",
      "Low input voltage",
      "Distorted input",
      "Rapid change of input voltage",
      "High input frequency",
      "Low input frequency",
      "Frequency or phase difference",
      "Acceptable input",
      "Automatic test",
      "Test ended",
      "Local UI command",
      "Protocol command",
      "Low battery voltage",
      "General error",
      "Power system error",
      "Battery system error",
      "Error cleared",
      "Automatic restart",
      "Distorted inverter output",
      "Inverter output acceptable",
      "EPO interface",
      "Input phase delta out of range",
      "Input neutral not connected",
      "ATS transfer",
      "Configuration change",
      "Alert asserted",
      "Alert cleared",
      "Plug rating exceeded",
      "Outlet group state change",
      "Failure bypass expired",
      "Internal command",
      "USB command",
      "SmartSlot 1 command",
      "Internal network 1 command",
      "Following system controller",
  };
  return code < sizeof(TEXT) / sizeof(TEXT[0]) ? TEXT[code] : nullptr;
}

const char *battery_lifetime_text(uint32_t bits) {
  static const char *const TEXT[] = {
      "OK",
      "Near end",
      "Exceeded",
      "Near end, acknowledged",
      "Exceeded, acknowledged",
      "Measured near end",
      "Measured near end, acknowledged",
  };
  for (unsigned i = 0; i < sizeof(TEXT) / sizeof(TEXT[0]); i++) {
    if (bits & (1u << i))
      return TEXT[i];
  }
  return nullptr;
}

}  // namespace microlink

namespace {

using namespace microlink;

// Page 0
constexpr size_t PAGE0_MIN = 12;
constexpr uint8_t FLAG_LOGIN_REQUIRED = 1u << 0;
constexpr uint8_t FLAG_STUFFING = 1u << 1;  // byte stuffing, which no known device uses
constexpr uint8_t FLAG_DESCRIPTOR = 1u << 3;
constexpr size_t DESCRIPTOR_START = 12;  // the descriptor follows the 12-byte header in page 0
constexpr uint16_t LOGIN_STATUS_VALID = 1u << 0;
constexpr size_t RX_MAX = 512;

struct ValueSpec {
  const char *path;
  bool is_signed;
  uint8_t bin_point;  // fixed point: the raw value divided by 2^bin_point
  // A rating or setting. The UPS sends its page far less often than the measurements': about
  // every 45 s when asked for 8 pages a second, so it is kept for SLOW_FRESH_MS.
  bool slow;
};

// Indexed by MlValue.
constexpr ValueSpec VALUES[ML_VALUE_COUNT] = {
    /* LOAD */ {"2:4.7.28", false, 8, false},
    /* LOAD_APPARENT */ {"2:4.7.49", false, 8, false},
    /* REAL_POWER_NOMINAL */ {"2:4.7.2A", false, 0, true},
    /* APPARENT_POWER_NOMINAL */ {"2:4.7.2B", false, 0, true},
    /* INPUT_VOLTAGE */ {"2:4.6.25", false, 6, false},
    /* INPUT_FREQUENCY */ {"2:4.6.27", false, 7, false},
    /* OUTPUT_VOLTAGE */ {"2:4.7.25", false, 6, false},
    /* OUTPUT_CURRENT */ {"2:4.7.26", false, 5, false},
    /* OUTPUT_FREQUENCY */ {"2:4.7.27", false, 7, false},
    /* TEMPERATURE */ {"2:4.5.22", true, 7, false},
    /* EFFICIENCY */ {"3:17", true, 7, false},
    /* OUTPUT_ENERGY */ {"3:26", false, 0, false},
    /* BATTERY_VOLTAGE */ {"2:4.5.21", true, 5, false},
    /* BATTERY_CHARGE */ {"2:4.5.20", false, 9, false},
    /* BATTERY_RUNTIME */ {"2:4.5.9F", false, 0, false},
    /* TRANSFER_HIGH */ {"2:4.7.D", false, 0, true},
    /* TRANSFER_LOW */ {"2:4.7.E", false, 0, true},
    /* BATTERY_TRANSFERS */ {"2:4.5.F.59", false, 0, false},
    /* STATUS */ {"2:4.A", false, 0, false},
    /* TRANSFER_REASON */ {"2:B", false, 0, false},
    /* BATTERY_DATE */ {"2:4.5.48", false, 0, true},
    /* BATTERY_REPLACE_DATE */ {"2:4.5.19", false, 0, true},
    /* BATTERY_LIFETIME */ {"2:4.5.74", false, 0, true},
};

// For the login. Indexed by Microlink::Login.
constexpr const char *LOGIN_PATHS[] = {
    "2:4.9.40",  // serial number
    "2:4.8.6",   // master password: a challenge from the UPS, new each session
    "2:4.8.5",   // slave password: where the answer goes
    "2:4.8.9",   // authentication status; bit 0 once the answer is accepted
};

void login_sum(uint8_t *s0, uint8_t *s1, const uint8_t *data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    *s0 = static_cast<uint8_t>((*s0 + data[i]) % 255u);
    *s1 = static_cast<uint8_t>((*s1 + *s0) % 255u);
  }
}

}  // namespace

void Microlink::log_(Level level, const char *fmt, ...) {
  if (!this->log_fn_)
    return;
  char buf[192];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof buf, fmt, args);
  va_end(args);
  this->log_fn_(level, buf);
}

uint8_t Microlink::random_byte_() {
  // xorshift32
  uint32_t x = this->rng_;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  this->rng_ = x;
  return static_cast<uint8_t>(x >> 24);
}

// ---- Lifecycle ----

void Microlink::start(uint32_t now) {
  if (this->state_ == State::IDLE && !this->gave_up_)
    this->begin_session_(now);
}

bool Microlink::awaiting_reply(uint32_t now) const {
  switch (this->state_) {
    case State::STARTING:
      // After the INIT that follows each STOP; the STOP itself has no answer.
      return this->attempts_ > 0 && !this->send_init_ && now - this->last_request_ms_ < INIT_RETRY_MS;
    case State::RUNNING:
      return !this->want_next_ && now - this->last_request_ms_ < REPLY_TIMEOUT_MS;
    default:
      return false;
  }
}

void Microlink::retry_now(uint32_t now) {
  // Not after a refused login: that wait is the UPS's to set, not ours.
  if (this->state_ != State::BACKOFF || this->gave_up_ || this->backoff_ms_ == REFUSED_BACKOFF_MS)
    return;
  this->next_backoff_ms_ = BACKOFF_MIN_MS;
  this->begin_session_(now);
}

void Microlink::stop() {
  this->state_ = State::IDLE;
  this->login_pending_ = false;
  this->send_init_ = false;
  this->want_next_ = false;
  this->rx_.clear();
}

void Microlink::reset() {
  this->stop();
  this->clear_layout_();
  this->gave_up_ = false;
  this->refusals_ = 0;
  this->next_backoff_ms_ = BACKOFF_MIN_MS;
  this->frames_ = 0;
  this->timeouts_ = 0;
}

void Microlink::give_up_(const char *why) {
  this->log_(Level::WARN, "Stopped reading Microlink: %s. The standard USB readings carry on.", why);
  this->stop();
  this->gave_up_ = true;
}

void Microlink::clear_layout_() {
  memset(this->header_, 0, sizeof this->header_);
  this->width_ = 0;
  this->count_ = 0;
  this->flags_ = 0;
  this->descriptor_version_ = 0;
  this->series_ = 0;
  this->data_offset_ = 0;
  this->layout_ok_ = false;
  this->layout_failed_ = false;
  this->usages_ = 0;
  for (auto &p : this->values_)
    p = Pos{};
  for (auto &p : this->login_)
    p = Pos{};
  this->pages_.clear();
  this->page_ms_.clear();
  this->page_session_.clear();
  this->login_ok_ = false;
  this->login_sent_ = false;
}

void Microlink::begin_session_(uint32_t now) {
  this->state_ = State::STARTING;
  this->state_ms_ = now;
  this->session_++;
  this->attempts_ = 0;
  this->send_init_ = false;
  this->want_next_ = false;
  this->last_frame_ms_ = now;
  this->last_request_ms_ = now;
  this->rx_.clear();
  // The UPS expects a fresh login answer in every session: its challenge changes.
  this->login_pending_ = false;
  this->login_sent_ = false;
  this->login_ok_ = false;
}

void Microlink::back_off_(uint32_t now, uint32_t ms) {
  this->state_ = State::BACKOFF;
  this->state_ms_ = now;
  this->backoff_ms_ = ms;
  this->login_pending_ = false;
  this->send_init_ = false;
  this->want_next_ = false;
  this->login_ok_ = false;
  this->rx_.clear();
}

// ---- Sending ----

size_t Microlink::poll(uint32_t now, uint8_t *out, size_t out_size) {
  if (out == nullptr || out_size == 0)
    return 0;

  // Forget pages that have gone stale, so their timestamps can't wrap around into "fresh".
  if (now - this->last_sweep_ms_ >= 1000) {
    this->last_sweep_ms_ = now;
    for (size_t i = 0; i < this->page_session_.size(); i++) {
      if (this->page_session_[i] != 0 && now - this->page_ms_[i] > SLOW_FRESH_MS)
        this->page_session_[i] = 0;
    }
  }

  switch (this->state_) {
    case State::IDLE:
      return 0;

    case State::BACKOFF:
      if (now - this->state_ms_ < this->backoff_ms_)
        return 0;
      this->log_(Level::INFO, "Trying again");
      this->begin_session_(now);
      return 0;

    case State::STARTING:
      if (this->send_init_) {
        this->send_init_ = false;
        this->last_request_ms_ = now;
        out[0] = INIT;
        return 1;
      }
      if (this->attempts_ > 0 && now - this->last_request_ms_ < INIT_RETRY_MS)
        return 0;
      if (this->attempts_ >= INIT_ATTEMPTS) {
        this->log_(Level::WARN, "No answer to %u session starts; trying again in %u s", INIT_ATTEMPTS,
                   (unsigned) (this->next_backoff_ms_ / 1000));
        this->back_off_(now, this->next_backoff_ms_);
        this->next_backoff_ms_ = std::min(this->next_backoff_ms_ * 2, BACKOFF_MAX_MS);
        return 0;
      }
      // STOP then INIT, as PowerChute does to recover a session.
      this->attempts_++;
      this->send_init_ = true;
      this->last_request_ms_ = now;
      out[0] = STOP;
      return 1;

    case State::RUNNING:
      if (this->login_pending_) {
        if (out_size < sizeof this->login_frame_)
          return 0;
        this->login_pending_ = false;
        this->login_sent_ = true;
        this->login_ms_ = now;
        // Only a status page that comes after the answer can say whether it was accepted.
        const Pos &st = this->login_[L_STATUS];
        if (st.size != 0) {
          for (uint32_t p = st.offset / this->width_; p <= (st.offset + st.size - 1) / this->width_; p++)
            this->page_session_[p] = 0;
        }
        memcpy(out, this->login_frame_, sizeof this->login_frame_);
        return sizeof this->login_frame_;
      }
      if (this->login_sent_ && !this->login_ok_ && now - this->login_ms_ >= LOGIN_GRACE_MS) {
        this->refusals_++;
        if (this->refusals_ >= MAX_REFUSALS) {
          this->give_up_("the UPS did not accept the login answer, several times");
          return 0;
        }
        this->log_(Level::WARN,
                   "The UPS did not accept the login answer within %u s, so it won't send live readings; "
                   "trying again in %u min",
                   (unsigned) (LOGIN_GRACE_MS / 1000), (unsigned) (REFUSED_BACKOFF_MS / 60000));
        this->back_off_(now, REFUSED_BACKOFF_MS);
        return 0;
      }
      if (now - this->last_frame_ms_ >= SESSION_TIMEOUT_MS) {
        this->log_(Level::WARN, "No page for %u s; starting a new session", (unsigned) (SESSION_TIMEOUT_MS / 1000));
        this->begin_session_(now);
        return 0;
      }
      if (this->want_next_) {
        if (now - this->last_frame_ms_ < this->gap_ms_)
          return 0;
        this->want_next_ = false;
        this->last_request_ms_ = now;
        out[0] = NEXT;
        return 1;
      }
      if (now - this->last_request_ms_ >= REPLY_TIMEOUT_MS) {
        // No page for that request; ask again.
        this->timeouts_++;
        this->last_request_ms_ = now;
        out[0] = NEXT;
        return 1;
      }
      return 0;
  }
  return 0;
}

// ---- Receiving ----

void Microlink::feed(const uint8_t *data, size_t len, uint32_t now) {
  if (this->state_ == State::IDLE || this->state_ == State::BACKOFF || data == nullptr || len == 0)
    return;
  if (this->rx_.size() + len > RX_MAX) {
    this->log_(Level::DEBUG, "Receive buffer full; dropping %u bytes", (unsigned) this->rx_.size());
    this->rx_.clear();
  }
  this->rx_.insert(this->rx_.end(), data, data + len);
  while (this->extract_frame_(now)) {
  }
  // Each frame comes in its own report, zero-padded to the report size. Padding left over
  // once the frames are taken out is dropped; anything else is the start of a frame that
  // continues in the next report.
  if (std::all_of(this->rx_.begin(), this->rx_.end(), [](uint8_t b) { return b == 0; }))
    this->rx_.clear();
}

size_t Microlink::frame_len_at_(size_t start) const {
  if (this->width_ != 0)
    return this->width_ + 3u;
  // Until page 0 has given the width, only page 0 can be recognised: it starts with its
  // page number 0, and its third byte is the width.
  if (this->rx_.size() - start < 3 || this->rx_[start] != 0)
    return 0;
  return this->rx_[start + 2] + 3u;
}

bool Microlink::extract_frame_(uint32_t now) {
  size_t skip = 0;
  while (skip < this->rx_.size() && this->rx_[skip] == NEXT)
    skip++;
  for (size_t start = skip; start < this->rx_.size(); start++) {
    if (this->rx_[start] == NEXT)
      continue;
    const size_t flen = this->frame_len_at_(start);
    if (flen < PAGE0_MIN + 3 || start + flen > this->rx_.size())
      continue;
    if (!checksum_ok(&this->rx_[start], flen))
      continue;
    if (start > skip)
      this->log_(Level::DEBUG, "Skipped %u stray bytes", (unsigned) (start - skip));
    // Copy out first: processing may clear the buffer.
    uint8_t frame[256 + 3];
    memcpy(frame, &this->rx_[start], flen);
    this->rx_.erase(this->rx_.begin(), this->rx_.begin() + start + flen);
    this->process_frame_(frame, flen, now);
    return true;
  }
  if (skip > 0)
    this->rx_.erase(this->rx_.begin(), this->rx_.begin() + skip);
  return false;
}

bool Microlink::on_page0_(const uint8_t *d, size_t len) {
  // A real page 0 states the width of the frame it came in. Some UPSs send a corrupt copy
  // after their last page (NUT saw width 247 in a 16-byte frame on a Smart-UPS X).
  if (len < PAGE0_MIN || d[1] != len) {
    this->log_(Level::DEBUG, "Ignoring an implausible page 0 (width %u in %u bytes)", d[1], (unsigned) len);
    return false;
  }
  const uint8_t width = d[1];
  const uint8_t count = d[2];
  const uint16_t series = static_cast<uint16_t>(d[3] << 8 | d[4]);
  const uint8_t flags = d[6];
  const uint8_t descriptor_version = d[8];
  const uint16_t ptr = static_cast<uint16_t>(d[10] << 8 | d[11]);
  const uint32_t data_offset = (ptr >> 8) * static_cast<uint32_t>(width) + (ptr & 0xFF);
  if (count == 0) {
    this->log_(Level::DEBUG, "Ignoring a page 0 that lists no pages");
    return false;
  }
  // Any change in the header (new firmware, say) means reading the layout again.
  if (this->width_ != 0 && memcmp(this->header_, d, PAGE0_MIN) == 0)
    return true;

  if (this->width_ != 0)
    this->log_(Level::WARN, "The UPS's page layout changed; reading it again");
  this->clear_layout_();
  memcpy(this->header_, d, PAGE0_MIN);
  this->width_ = width;
  this->count_ = count;
  this->series_ = series;
  this->flags_ = flags;
  this->descriptor_version_ = descriptor_version;
  this->data_offset_ = data_offset;
  this->pages_.assign(static_cast<size_t>(width) * count, 0);
  this->page_ms_.assign(count, 0);
  this->page_session_.assign(count, 0);
  this->log_(Level::INFO, "Protocol version %u, %u pages of %u bytes, series %u, flags 0x%02X", d[0], count, width,
             series, flags);
  if (flags & FLAG_STUFFING)
    this->log_(Level::WARN, "The UPS asks for byte stuffing, which this doesn't support; expect bad frames");
  return true;
}

void Microlink::process_frame_(const uint8_t *f, size_t len, uint32_t now) {
  // Starting a session: a page from before the start message went out belongs to the old one.
  if (this->state_ == State::STARTING && (this->send_init_ || this->attempts_ == 0))
    return;
  const uint8_t id = f[0];
  const uint8_t *d = f + 1;
  const size_t dlen = len - 3;
  if (id == 0 && !this->on_page0_(d, dlen))
    return;
  if (this->width_ == 0 || id >= this->count_ || dlen != this->width_)
    return;

  memcpy(&this->pages_[static_cast<size_t>(id) * this->width_], d, this->width_);
  this->page_ms_[id] = now;
  this->page_session_[id] = this->session_;
  this->frames_++;
  this->last_frame_ms_ = now;
  this->want_next_ = true;

  if (this->state_ == State::STARTING) {
    this->state_ = State::RUNNING;
    this->state_ms_ = now;
    this->log_(Level::INFO, "Session %u started after %u attempt%s", (unsigned) this->session_, this->attempts_,
               this->attempts_ == 1 ? "" : "s");
    if (!(this->flags_ & FLAG_LOGIN_REQUIRED)) {
      this->login_ok_ = true;
      this->live_since_ms_ = now;
    }
  }

  if (!(this->flags_ & FLAG_DESCRIPTOR) || this->descriptor_version_ != 1) {
    this->give_up_("the UPS has no descriptor this understands");
    return;
  }
  if (!this->layout_ok_ && !this->layout_failed_ && this->structure_seen_())
    this->parse_layout_();
  if (this->layout_failed_) {
    this->give_up_("its descriptor could not be read");
    return;
  }

  // Answer the login once per session, like NUT: after the last page of a pass, by which
  // time the page with this session's challenge has come.
  if (this->layout_ok_ && (this->flags_ & FLAG_LOGIN_REQUIRED) && !this->login_sent_ && !this->login_pending_ &&
      id == this->count_ - 1) {
    const Built built = this->build_login_();
    if (built == Built::IMPOSSIBLE) {
      this->give_up_("it wants a login, but its descriptor lacks the fields for one");
      return;
    }
    this->login_pending_ = built == Built::OK;
  }

  this->check_login_(now);

  if (this->live() && now - this->live_since_ms_ >= STABLE_MS)
    this->next_backoff_ms_ = BACKOFF_MIN_MS;
}

bool Microlink::structure_seen_() const {
  if (!(this->flags_ & FLAG_DESCRIPTOR) || this->width_ == 0)
    return false;
  // The descriptor fills the pages before the data. All of them must have come.
  const size_t pages = std::min<size_t>(this->count_, (this->data_offset_ + this->width_ - 1) / this->width_);
  for (size_t i = 0; i < pages; i++) {
    if (this->page_session_[i] == 0)
      return false;
  }
  return true;
}

void Microlink::parse_layout_() {
  const size_t blob_len = this->pages_.size();
  if (this->data_offset_ <= DESCRIPTOR_START || this->data_offset_ > blob_len) {
    this->log_(Level::WARN, "The descriptor points outside the pages (offset %u); no values can be read",
               (unsigned) this->data_offset_);
    this->layout_failed_ = true;
    return;
  }
  for (auto &p : this->values_)
    p = Pos{};
  for (auto &p : this->login_)
    p = Pos{};
  unsigned count = 0;
  auto on_usage = [this, &count, blob_len](const char *path, uint32_t offset, uint8_t size, bool skipped) {
    count++;
    if (skipped || size == 0 || offset + size > blob_len)
      return;
    // The first value with a path wins, as in NUT.
    for (size_t i = 0; i < ML_VALUE_COUNT; i++) {
      if (this->values_[i].size == 0 && strcmp(path, VALUES[i].path) == 0)
        this->values_[i] = Pos{offset, size};
    }
    for (size_t i = 0; i < L_COUNT; i++) {
      if (this->login_[i].size == 0 && strcmp(path, LOGIN_PATHS[i]) == 0)
        this->login_[i] = Pos{offset, size};
    }
  };
  // The descriptor can't run into the data that follows it.
  const bool ok = parse_descriptor(this->pages_.data(), this->data_offset_, DESCRIPTOR_START, this->data_offset_,
                                   on_usage);
  this->usages_ = static_cast<uint16_t>(std::min<unsigned>(count, UINT16_MAX));
  if (!ok) {
    this->log_(Level::WARN, "The UPS's descriptor could not be read (%u values before the error)", count);
    this->layout_failed_ = true;
    for (auto &p : this->values_)
      p = Pos{};
    for (auto &p : this->login_)
      p = Pos{};
    return;
  }
  unsigned found = 0;
  for (const auto &p : this->values_)
    found += p.size != 0;
  this->log_(Level::INFO, "Descriptor read: %u values, %u of the %u this reads", count, found,
             (unsigned) ML_VALUE_COUNT);
  if (found == 0) {
    this->layout_failed_ = true;
    return;
  }
  this->layout_ok_ = true;
}

Microlink::Built Microlink::build_login_() {
  const Pos &serial = this->login_[L_SERIAL];
  const Pos &master = this->login_[L_MASTER];
  const Pos &answer = this->login_[L_SLAVE];
  const Pos &status = this->login_[L_STATUS];
  const uint32_t page = answer.offset / this->width_;
  const uint32_t at = answer.offset % this->width_;
  // The answer must fit in one page: a write names one page and an offset in it.
  if (serial.size == 0 || master.size < 2 || answer.size != 4 || status.size == 0 || status.size > 4 ||
      page > 0xFF || at + answer.size > this->width_)
    return Built::IMPOSSIBLE;
  // The challenge must be this session's.
  if (!this->seen_in_session_(master, this->session_) || !this->seen_in_session_(serial, 0))
    return Built::NOT_YET;

  // Running sums over the page 0 header, the serial number and the first two bytes of
  // the challenge, seeded from the series ID in page 0.
  const uint8_t *data = this->pages_.data();
  uint8_t s0 = data[4];
  uint8_t s1 = data[3];
  login_sum(&s0, &s1, data, 8);
  login_sum(&s0, &s1, data + serial.offset, serial.size);
  login_sum(&s0, &s1, data + master.offset, 2);

  // A write frame: page, offset in the page, length, the bytes, two check bytes.
  // The first two answer bytes are our own challenge, which PowerChute also randomises.
  uint8_t *f = this->login_frame_;
  f[0] = static_cast<uint8_t>(page);
  f[1] = static_cast<uint8_t>(at);
  f[2] = 4;
  f[3] = this->random_byte_();
  f[4] = this->random_byte_();
  f[5] = s0;
  f[6] = s1;
  checksum(f, 7, &f[7], &f[8]);
  this->log_(Level::INFO, "Sending the login answer");
  return Built::OK;
}

void Microlink::check_login_(uint32_t now) {
  if (!this->login_sent_ || this->login_ok_)
    return;
  const Pos &st = this->login_[L_STATUS];
  // Sending the answer marked the status page unseen: only a copy that came after counts.
  if (!this->seen_in_session_(st, this->session_))
    return;
  uint32_t bits = 0;
  for (unsigned i = 0; i < st.size; i++)
    bits = bits << 8 | this->pages_[st.offset + i];
  if (bits & LOGIN_STATUS_VALID) {
    this->login_ok_ = true;
    this->refusals_ = 0;
    this->live_since_ms_ = now;
    this->log_(Level::INFO, "The UPS accepted the login after %u ms", (unsigned) (now - this->login_ms_));
  }
}

// ---- Values ----

bool Microlink::seen_in_session_(const Pos &p, uint32_t session) const {
  if (p.size == 0 || this->width_ == 0 || p.offset + p.size > this->pages_.size())
    return false;
  for (uint32_t i = p.offset / this->width_; i <= (p.offset + p.size - 1) / this->width_; i++) {
    if (session == 0 ? this->page_session_[i] == 0 : this->page_session_[i] != session)
      return false;
  }
  return true;
}

bool Microlink::fresh_(const Pos &p, uint32_t now, uint32_t max_age) const {
  if (p.size == 0 || this->width_ == 0 || p.offset + p.size > this->pages_.size())
    return false;
  for (uint32_t i = p.offset / this->width_; i <= (p.offset + p.size - 1) / this->width_; i++) {
    if (this->page_session_[i] == 0 || now - this->page_ms_[i] > max_age)
      return false;
  }
  return true;
}

bool Microlink::read_(const Pos &p, uint32_t now, uint32_t max_age, uint32_t *out) const {
  if (p.size > 4 || !this->fresh_(p, now, max_age))
    return false;
  uint32_t raw = 0;
  for (unsigned i = 0; i < p.size; i++)
    raw = raw << 8 | this->pages_[p.offset + i];
  *out = raw;
  return true;
}

static uint32_t max_age_(size_t value) { return VALUES[value].slow ? Microlink::SLOW_FRESH_MS : Microlink::FRESH_MS; }

bool Microlink::get_raw(MlValue v, uint32_t now, uint32_t *out) const {
  const size_t i = static_cast<size_t>(v);
  return i < ML_VALUE_COUNT && this->read_(this->values_[i], now, max_age_(i), out);
}

bool Microlink::get(MlValue v, uint32_t now, float *out) const {
  const size_t i = static_cast<size_t>(v);
  uint32_t raw;
  if (i >= ML_VALUE_COUNT || !this->read_(this->values_[i], now, max_age_(i), &raw))
    return false;
  const ValueSpec &spec = VALUES[i];
  const unsigned bits = this->values_[i].size * 8u;
  double value;
  if (spec.is_signed && bits < 32 && (raw & (1u << (bits - 1))))
    value = static_cast<double>(static_cast<int64_t>(raw) - (int64_t{1} << bits));
  else if (spec.is_signed && bits == 32)
    value = static_cast<double>(static_cast<int32_t>(raw));
  else
    value = static_cast<double>(raw);
  *out = static_cast<float>(value / static_cast<double>(1u << spec.bin_point));
  return true;
}

bool Microlink::real_power(uint32_t now, float *watts) const {
  float load, rating;
  if (!this->get(MlValue::LOAD, now, &load) || !this->get(MlValue::REAL_POWER_NOMINAL, now, &rating))
    return false;
  *watts = load * rating / 100.0f;
  return true;
}

bool Microlink::apparent_power(uint32_t now, float *va) const {
  float load, rating;
  if (!this->get(MlValue::LOAD_APPARENT, now, &load) || !this->get(MlValue::APPARENT_POWER_NOMINAL, now, &rating))
    return false;
  *va = load * rating / 100.0f;
  return true;
}

}  // namespace esphome::hid_ups
