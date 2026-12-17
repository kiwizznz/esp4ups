#pragma once

// HID report descriptor parser for USB Power Devices (UPSs).
//
// Plain C++ with no ESP-IDF or ESPHome dependencies, so it is unit-tested on a
// desktop against the real descriptor of an APC Smart-UPS C 1500 (SMC1500IC);
// see tests/test_hid_parser.cpp.
//
// Why parse the descriptor at all: each UPS model puts its values in different
// reports at different bit offsets. On the SMC1500IC, for example, the status
// flags are in report 0x07, where Back-UPS models put them in 0x16. Reading the
// layout from the device, the way NUT's usbhid-ups does, avoids hard-coding it.
//
// Reference: USB Device Class Definition for HID 1.11, section 6.2.2, and
// Usage Tables for HID Power Devices 1.0 (pages 0x84 and 0x85).

#include <cstddef>
#include <cstdint>
#include <vector>

namespace esphome::hid_ups {

static constexpr uint16_t PAGE_POWER = 0x84;
static constexpr uint16_t PAGE_BATTERY = 0x85;

enum class ReportType : uint8_t { INPUT = 0, OUTPUT = 1, FEATURE = 2 };

struct Usage {
  uint16_t page{0};
  uint16_t id{0};
  bool operator==(const Usage &o) const { return page == o.page && id == o.id; }
};

static constexpr size_t MAX_PATH = 6;
// Limits on what a descriptor may describe, so a broken or hostile USB device can't make
// the parser allocate without bound. The SMC1500IC has 253 fields and reports under 64 bytes.
static constexpr size_t MAX_FIELDS = 1024;
static constexpr uint32_t MAX_REPORT_BITS = 8 * 1024;

struct HidField {
  uint8_t report_id{0};
  ReportType type{ReportType::INPUT};
  Usage usage{};
  // Enclosing collections, outermost first (e.g. UPS, PowerSummary, PresentStatus).
  Usage path[MAX_PATH]{};
  uint8_t path_len{0};
  // Bit position within the report payload, i.e. after the report ID byte.
  uint16_t bit_offset{0};
  uint8_t bit_size{0};
  int32_t logical_min{0};
  int32_t logical_max{0};
  int8_t unit_exponent{0};
  uint32_t unit{0};

  bool in_collection(Usage c) const;
};

class HidDescriptor {
 public:
  // Returns false if the descriptor is malformed. Fields parsed before the error are kept.
  bool parse(const uint8_t *data, size_t len);
  void clear();

  const std::vector<HidField> &fields() const { return this->fields_; }
  bool has_power_page() const { return this->has_power_page_; }
  bool uses_report_ids() const { return this->uses_report_ids_; }

  // Payload length in bytes (excluding the report ID byte) of a report.
  size_t report_length(uint8_t report_id, ReportType type) const;

  // First field with this leaf usage whose collection path contains `collection`
  // (any position). Pass a zero collection to match the leaf alone.
  const HidField *find(Usage leaf, Usage collection = {}, ReportType type = ReportType::FEATURE) const;

 protected:
  std::vector<HidField> fields_;
  bool has_power_page_{false};
  bool uses_report_ids_{false};
};

// Raw value of a field from a report payload (bytes after the report ID).
// Returns false if the payload is too short. Sign-extends only when logical_min < 0.
bool hid_extract(const HidField &f, const uint8_t *payload, size_t payload_len, int32_t *out);

// Real-world value: raw * 10^unit_exponent, with the SI-linear CGS unit correction
// applied (a HID volt is 10^-7 V, so APC's exponent of 5 on volts means 10^-2).
float hid_scale(const HidField &f, int32_t raw);

const char *hid_usage_name(Usage u);

}  // namespace esphome::hid_ups
