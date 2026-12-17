#pragma once

// Turns HID reports into UPS values, using the field layout from HidDescriptor.
// No ESP-IDF or ESPHome dependencies, so it is tested on a desktop
// (tests/test_hid_parser.cpp) with reports captured from a real SMC1500IC.
//
// The usage paths follow NUT's usbhid-ups / apc-hid mapping.

#include "hid_parser.h"

#include <cmath>
#include <cstdint>
#include <vector>

namespace esphome::hid_ups {

enum class Metric : uint8_t {
  BATTERY_CHARGE,          // %
  BATTERY_RUNTIME,         // s
  BATTERY_VOLTAGE,         // V
  BATTERY_VOLTAGE_NOMINAL, // V
  BATTERY_CHARGE_LOW,      // % at which the UPS signals low battery
  BATTERY_CHARGE_WARNING,  // %
  BATTERY_RUNTIME_LOW,     // s
  INPUT_VOLTAGE,           // V (not on SMC models)
  INPUT_FREQUENCY,         // Hz (not on SMC models)
  OUTPUT_VOLTAGE,          // V (not on SMC models)
  LOAD,                    // % (not on SMC models)
  DELAY_SHUTDOWN,          // s, -1 when no shutdown is pending
  DELAY_REBOOT,            // s, -1 when none is pending
  BEEPER,                  // 1 disabled, 2 enabled, 3 muted
  UPS_MFR_DATE,            // raw HID date: UPS.PowerSummary.ManufactureDate (NUT ups.mfr.date)
  COUNT
};

enum class Flag : uint8_t {
  AC_PRESENT,
  CHARGING,
  DISCHARGING,
  BATTERY_PRESENT,
  LOW_BATTERY,           // BelowRemainingCapacityLimit
  RUNTIME_EXPIRED,       // RemainingTimeLimitExpired
  SHUTDOWN_IMMINENT,
  REPLACE_BATTERY,       // NeedReplacement
  OVERLOAD,
  FULLY_CHARGED,
  COUNT
};

static constexpr size_t METRIC_COUNT = static_cast<size_t>(Metric::COUNT);
static constexpr size_t FLAG_COUNT = static_cast<size_t>(Flag::COUNT);

struct UpsState {
  float metrics[METRIC_COUNT];
  // -1 unknown, 0 false, 1 true
  int8_t flags[FLAG_COUNT];
  UpsState() { this->reset(); }
  void reset() {
    for (auto &m : this->metrics)
      m = NAN;
    for (auto &f : this->flags)
      f = -1;
  }
  float get(Metric m) const { return this->metrics[static_cast<size_t>(m)]; }
  int8_t get(Flag f) const { return this->flags[static_cast<size_t>(f)]; }
};

class UpsDecoder {
 public:
  // Resolve which descriptor field carries each value. Returns false when the
  // device does not look like a UPS (no Power Device page or no charge field).
  bool bind(const HidDescriptor &desc);
  void clear();

  // Apply one report. `data` starts with the report ID byte. `type` is INPUT for
  // interrupt-endpoint reports and FEATURE for GET_REPORT replies. Returns the
  // number of values it updated.
  int apply(const uint8_t *data, size_t len, ReportType type, UpsState &state) const;

  // Distinct Feature report IDs that carry a value we use, to poll with GET_REPORT.
  const std::vector<uint8_t> &poll_report_ids() const { return this->poll_ids_; }
  // The subset of those that carry a status flag (on mains, charging, low battery...).
  const std::vector<uint8_t> &status_report_ids() const { return this->status_ids_; }
  // Payload length (without the ID byte) of a Feature report.
  size_t feature_length(uint8_t report_id) const;

  // String descriptor indices the UPS names for these, or 0 if it names none.
  uint8_t string_index_report_model() const { return this->str_model_report_; }

  bool bound() const { return this->bound_; }

 protected:
  struct Binding {
    const HidField *field[2]{nullptr, nullptr};  // [INPUT, FEATURE]
  };
  Binding metric_[METRIC_COUNT];
  Binding flag_[FLAG_COUNT];
  std::vector<uint8_t> poll_ids_;
  std::vector<uint8_t> status_ids_;
  const HidDescriptor *desc_{nullptr};
  uint8_t str_model_report_{0};
  bool bound_{false};
};

// While topping up a full battery, the SMC1500IC clears its charging flag for a single
// 6-second report about once a minute (measured 2026-12-17). ChargingHold shows "not
// charging" only once the flag has stayed off for `delay_ms`, so Home Assistant isn't
// full of blips. On battery (or with delay_ms 0) it follows the UPS at once.
class ChargingHold {
 public:
  void set_delay(uint32_t delay_ms) { this->delay_ms_ = delay_ms; }
  // raw: the UPS's charging flag (-1 unknown, 0, 1). Returns the value to show.
  int8_t update(int8_t raw, bool on_battery, uint32_t now_ms);
  // True once a held-back drop has lasted `delay_ms`: call update() to show it.
  bool due(uint32_t now_ms) const { return this->holding_ && now_ms - this->off_since_ >= this->delay_ms_; }
  void reset() {
    this->shown_ = -1;
    this->holding_ = false;
  }

 protected:
  uint32_t delay_ms_{20000};
  uint32_t off_since_{0};  // when the flag went off while shown as on
  bool holding_{false};
  int8_t shown_{-1};
};

// HID dates are (year - 1980) * 512 + month * 32 + day. Writes YYYY-MM-DD.
bool hid_date_to_string(uint16_t raw, char *out, size_t out_size);

}  // namespace esphome::hid_ups
