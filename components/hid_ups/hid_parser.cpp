#include "hid_parser.h"

#include <cmath>

namespace esphome::hid_ups {

bool HidField::in_collection(Usage c) const {
  size_t n = this->path_len < MAX_PATH ? this->path_len : MAX_PATH;
  for (size_t i = 0; i < n; i++) {
    if (this->path[i] == c)
      return true;
  }
  return false;
}

namespace {

struct Globals {
  uint16_t usage_page{0};
  int32_t logical_min{0};
  int32_t logical_max{0};
  int8_t unit_exponent{0};
  uint32_t unit{0};
  uint8_t report_size{0};
  uint8_t report_id{0};
  uint16_t report_count{0};
};

struct ReportCursor {
  uint8_t report_id;
  ReportType type;
  uint16_t bits;
};

uint32_t read_unsigned(const uint8_t *p, size_t size) {
  uint32_t v = 0;
  for (size_t i = 0; i < size; i++)
    v |= static_cast<uint32_t>(p[i]) << (8 * i);
  return v;
}

int32_t read_signed(const uint8_t *p, size_t size) {
  uint32_t v = read_unsigned(p, size);
  if (size == 1)
    return static_cast<int8_t>(v);
  if (size == 2)
    return static_cast<int16_t>(v);
  return static_cast<int32_t>(v);
}

}  // namespace

void HidDescriptor::clear() {
  this->fields_.clear();
  this->has_power_page_ = false;
  this->uses_report_ids_ = false;
}

bool HidDescriptor::parse(const uint8_t *data, size_t len) {
  this->clear();

  static constexpr size_t MAX_STACK = 4;
  static constexpr size_t MAX_USAGES = 64;
  Globals g;
  Globals g_stack[MAX_STACK];
  size_t g_depth = 0;

  Usage collections[MAX_PATH + 4];
  size_t coll_depth = 0;

  Usage usages[MAX_USAGES];
  size_t n_usages = 0;
  uint32_t usage_min = 0, usage_max = 0;
  bool have_min = false, have_max = false;

  std::vector<ReportCursor> cursors;
  auto cursor_for = [&cursors](uint8_t id, ReportType type) -> uint16_t & {
    for (auto &c : cursors) {
      if (c.report_id == id && c.type == type)
        return c.bits;
    }
    cursors.push_back({id, type, 0});
    return cursors.back().bits;
  };

  // A usage given with a 4-byte item carries its own page in the high word.
  auto make_usage = [&g](uint32_t v, size_t size) -> Usage {
    if (size == 4)
      return Usage{static_cast<uint16_t>(v >> 16), static_cast<uint16_t>(v & 0xFFFF)};
    return Usage{g.usage_page, static_cast<uint16_t>(v)};
  };

  auto reset_locals = [&]() {
    n_usages = 0;
    have_min = have_max = false;
  };

  size_t i = 0;
  while (i < len) {
    uint8_t prefix = data[i];
    if (prefix == 0xFE) {  // long item: skip
      if (i + 2 >= len)
        return false;
      i += 3 + data[i + 1];
      continue;
    }
    size_t size = prefix & 0x03;
    if (size == 3)
      size = 4;
    uint8_t type = (prefix >> 2) & 0x03;
    uint8_t tag = (prefix >> 4) & 0x0F;
    if (i + 1 + size > len)
      return false;
    const uint8_t *p = data + i + 1;
    uint32_t uval = read_unsigned(p, size);
    i += 1 + size;

    if (type == 0) {  // Main
      switch (tag) {
        case 0x8:    // Input
        case 0x9:    // Output
        case 0xB: {  // Feature
          ReportType rt = tag == 0x8 ? ReportType::INPUT : (tag == 0x9 ? ReportType::OUTPUT : ReportType::FEATURE);
          uint16_t &bits = cursor_for(g.report_id, rt);
          if (bits + static_cast<uint32_t>(g.report_count) * g.report_size > MAX_REPORT_BITS)
            return false;  // no UPS report is this long
          // Constant items are padding only when they have no usage. UPSs (APC included)
          // mark many read-only values as Constant, so those still carry data.
          bool variable = uval & 0x02;
          // Expand a Usage Minimum/Maximum range into individual usages.
          if (n_usages == 0 && have_min && have_max) {
            for (uint32_t u = usage_min; u <= usage_max && n_usages < MAX_USAGES; u++)
              usages[n_usages++] = make_usage(u, (usage_min >> 16) ? 4 : 0);
          }
          for (uint16_t k = 0; k < g.report_count; k++) {
            if (n_usages > 0) {
              if (this->fields_.size() >= MAX_FIELDS)
                return false;
              HidField f;
              f.report_id = g.report_id;
              f.type = rt;
              // Array items share one usage list; variables take one usage each and
              // the last usage repeats for any remaining count (HID 1.11 6.2.2.8).
              f.usage = variable ? usages[k < n_usages ? k : n_usages - 1] : usages[0];
              f.path_len = static_cast<uint8_t>(coll_depth);
              for (size_t c = 0; c < coll_depth && c < MAX_PATH; c++)
                f.path[c] = collections[c];
              f.bit_offset = bits;
              f.bit_size = g.report_size;
              f.logical_min = g.logical_min;
              f.logical_max = g.logical_max;
              f.unit_exponent = g.unit_exponent;
              f.unit = g.unit;
              this->fields_.push_back(f);
            }
            bits += g.report_size;
          }
          reset_locals();
          break;
        }
        case 0xA: {  // Collection
          Usage u = n_usages > 0 ? usages[0] : Usage{};
          if (coll_depth < sizeof(collections) / sizeof(collections[0]))
            collections[coll_depth] = u;
          coll_depth++;
          reset_locals();
          break;
        }
        case 0xC:  // End Collection
          if (coll_depth == 0)
            return false;
          coll_depth--;
          reset_locals();
          break;
        default:
          reset_locals();
          break;
      }
    } else if (type == 1) {  // Global
      switch (tag) {
        case 0x0:
          g.usage_page = static_cast<uint16_t>(uval);
          if (g.usage_page == PAGE_POWER)
            this->has_power_page_ = true;
          break;
        case 0x1:
          g.logical_min = read_signed(p, size);
          break;
        case 0x2:
          // Logical Maximum is signed per the spec, but devices commonly encode 255 as 0xFF.
          g.logical_max = (g.logical_min >= 0) ? static_cast<int32_t>(uval) : read_signed(p, size);
          break;
        case 0x5: {  // Unit Exponent: a signed 4-bit nibble
          int32_t e = static_cast<int32_t>(uval & 0x0F);
          g.unit_exponent = static_cast<int8_t>(e > 7 ? e - 16 : e);
          break;
        }
        case 0x6:
          g.unit = uval;
          break;
        case 0x7:
          g.report_size = static_cast<uint8_t>(uval);
          break;
        case 0x8:
          g.report_id = static_cast<uint8_t>(uval);
          this->uses_report_ids_ = true;
          break;
        case 0x9:
          g.report_count = static_cast<uint16_t>(uval);
          break;
        case 0xA:  // Push
          if (g_depth < MAX_STACK)
            g_stack[g_depth++] = g;
          break;
        case 0xB:  // Pop
          if (g_depth > 0)
            g = g_stack[--g_depth];
          break;
        default:
          break;
      }
    } else if (type == 2) {  // Local
      switch (tag) {
        case 0x0:
          if (n_usages < MAX_USAGES)
            usages[n_usages++] = make_usage(uval, size);
          break;
        case 0x1:
          usage_min = uval;
          have_min = true;
          break;
        case 0x2:
          usage_max = uval;
          have_max = true;
          break;
        default:
          break;
      }
    }
  }
  return coll_depth == 0;
}

size_t HidDescriptor::report_length(uint8_t report_id, ReportType type) const {
  uint32_t end = 0;
  for (const auto &f : this->fields_) {
    if (f.report_id == report_id && f.type == type) {
      uint32_t e = f.bit_offset + f.bit_size;
      if (e > end)
        end = e;
    }
  }
  return (end + 7) / 8;
}

const HidField *HidDescriptor::find(Usage leaf, Usage collection, ReportType type) const {
  for (const auto &f : this->fields_) {
    if (f.type != type || !(f.usage == leaf))
      continue;
    if (collection.page == 0 || f.in_collection(collection))
      return &f;
  }
  return nullptr;
}

bool hid_extract(const HidField &f, const uint8_t *payload, size_t payload_len, int32_t *out) {
  if (f.bit_size == 0 || f.bit_size > 32)
    return false;
  size_t end_bit = static_cast<size_t>(f.bit_offset) + f.bit_size;
  if ((end_bit + 7) / 8 > payload_len)
    return false;
  uint32_t v = 0;
  for (uint8_t b = 0; b < f.bit_size; b++) {
    size_t bit = f.bit_offset + b;
    if (payload[bit / 8] & (1u << (bit % 8)))
      v |= (1u << b);
  }
  if (f.logical_min < 0 && f.bit_size < 32 && (v & (1u << (f.bit_size - 1))))
    v |= ~((1u << f.bit_size) - 1);
  *out = static_cast<int32_t>(v);
  return true;
}

static int nibble(uint32_t unit, int n) {
  int v = (unit >> (4 * n)) & 0x0F;
  return v > 7 ? v - 16 : v;
}

float hid_scale(const HidField &f, int32_t raw) {
  int exp = f.unit_exponent;
  // SI Linear system (nibble 0 == 1) is centimetre-gram-second: convert to metres and kilograms.
  if ((f.unit & 0x0F) == 1)
    exp += -2 * nibble(f.unit, 1) - 3 * nibble(f.unit, 2);
  return static_cast<float>(raw) * std::pow(10.0f, static_cast<float>(exp));
}

const char *hid_usage_name(Usage u) {
  if (u.page == PAGE_POWER) {
    switch (u.id) {
      case 0x02: return "PresentStatus";
      case 0x04: return "UPS";
      case 0x10: return "BatterySystem";
      case 0x12: return "Battery";
      case 0x16: return "PowerConverter";
      case 0x1A: return "Input";
      case 0x1C: return "Output";
      case 0x24: return "PowerSummary";
      case 0x30: return "Voltage";
      case 0x31: return "Current";
      case 0x32: return "Frequency";
      case 0x33: return "ApparentPower";
      case 0x34: return "ActivePower";
      case 0x35: return "PercentLoad";
      case 0x36: return "Temperature";
      case 0x40: return "ConfigVoltage";
      case 0x53: return "LowVoltageTransfer";
      case 0x54: return "HighVoltageTransfer";
      case 0x55: return "DelayBeforeReboot";
      case 0x56: return "DelayBeforeStartup";
      case 0x57: return "DelayBeforeShutdown";
      case 0x58: return "Test";
      case 0x5A: return "AudibleAlarmControl";
      case 0x62: return "Good";
      case 0x65: return "Overload";
      case 0x69: return "ShutdownImminent";
      case 0xFD: return "iManufacturer";
      case 0xFE: return "iProduct";
      case 0xFF: return "iSerialNumber";
      default: return nullptr;
    }
  }
  if (u.page == PAGE_BATTERY) {
    switch (u.id) {
      case 0x29: return "RemainingCapacityLimit";
      case 0x2A: return "RemainingTimeLimit";
      case 0x2C: return "CapacityMode";
      case 0x42: return "BelowRemainingCapacityLimit";
      case 0x43: return "RemainingTimeLimitExpired";
      case 0x44: return "Charging";
      case 0x45: return "Discharging";
      case 0x46: return "FullyCharged";
      case 0x4B: return "NeedReplacement";
      case 0x66: return "RemainingCapacity";
      case 0x67: return "FullChargeCapacity";
      case 0x68: return "RunTimeToEmpty";
      case 0x83: return "DesignCapacity";
      case 0x85: return "ManufactureDate";
      case 0x89: return "iDeviceChemistry";
      case 0x8B: return "Rechargeable";
      case 0x8C: return "WarningCapacityLimit";
      case 0x8F: return "iOEMInformation";
      case 0xD0: return "ACPresent";
      case 0xD1: return "BatteryPresent";
      case 0xDB: return "VoltageNotRegulated";
      default: return nullptr;
    }
  }
  return nullptr;
}

}  // namespace esphome::hid_ups
