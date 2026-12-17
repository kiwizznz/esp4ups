#include "ups_decoder.h"

#include <algorithm>
#include <cstdio>

namespace esphome::hid_ups {

namespace {

constexpr Usage P(uint16_t id) { return Usage{PAGE_POWER, id}; }
constexpr Usage B(uint16_t id) { return Usage{PAGE_BATTERY, id}; }

// Collections
constexpr Usage POWER_SUMMARY = P(0x24);
constexpr Usage BATTERY = P(0x12);
constexpr Usage INPUT = P(0x1A);
constexpr Usage OUTPUT = P(0x1C);
constexpr Usage PRESENT_STATUS = P(0x02);
constexpr Usage NONE{};

struct Rule {
  Usage leaf;
  // Tried in order; the first collection with a matching field wins.
  Usage collections[2];
};

const Rule METRIC_RULES[METRIC_COUNT] = {
    /* BATTERY_CHARGE */ {B(0x66), {POWER_SUMMARY, BATTERY}},
    /* BATTERY_RUNTIME */ {B(0x68), {POWER_SUMMARY, BATTERY}},
    /* BATTERY_VOLTAGE */ {P(0x30), {POWER_SUMMARY, BATTERY}},
    /* BATTERY_VOLTAGE_NOMINAL */ {P(0x40), {POWER_SUMMARY, BATTERY}},
    /* BATTERY_CHARGE_LOW */ {B(0x29), {POWER_SUMMARY, BATTERY}},
    /* BATTERY_CHARGE_WARNING */ {B(0x8C), {POWER_SUMMARY, BATTERY}},
    /* BATTERY_RUNTIME_LOW */ {B(0x2A), {POWER_SUMMARY, BATTERY}},
    /* INPUT_VOLTAGE */ {P(0x30), {INPUT, NONE}},
    /* INPUT_FREQUENCY */ {P(0x32), {INPUT, NONE}},
    /* OUTPUT_VOLTAGE */ {P(0x30), {OUTPUT, NONE}},
    /* LOAD */ {P(0x35), {OUTPUT, POWER_SUMMARY}},
    /* DELAY_SHUTDOWN */ {P(0x57), {POWER_SUMMARY, NONE}},
    /* DELAY_REBOOT */ {P(0x55), {POWER_SUMMARY, NONE}},
    /* BEEPER */ {P(0x5A), {POWER_SUMMARY, NONE}},
    // NUT reads PowerSummary.ManufactureDate as the UPS's date (ups.mfr.date) and
    // Battery.ManufactureDate as the battery's. The SMC only has the first.
    /* UPS_MFR_DATE */ {B(0x85), {POWER_SUMMARY, NONE}},
};

const Usage FLAG_LEAVES[FLAG_COUNT] = {
    /* AC_PRESENT */ B(0xD0),
    /* CHARGING */ B(0x44),
    /* DISCHARGING */ B(0x45),
    /* BATTERY_PRESENT */ B(0xD1),
    /* LOW_BATTERY */ B(0x42),
    /* RUNTIME_EXPIRED */ B(0x43),
    /* SHUTDOWN_IMMINENT */ P(0x69),
    /* REPLACE_BATTERY */ B(0x4B),
    /* OVERLOAD */ P(0x65),
    /* FULLY_CHARGED */ B(0x46),
};

// Battery voltage must not come from a collection that also sits under Input or Output.
bool excluded(const HidField &f, Metric m) {
  if (m == Metric::BATTERY_VOLTAGE || m == Metric::BATTERY_VOLTAGE_NOMINAL)
    return f.in_collection(INPUT) || f.in_collection(OUTPUT);
  return false;
}

const HidField *find_metric(const HidDescriptor &d, Metric m, ReportType type) {
  const Rule &r = METRIC_RULES[static_cast<size_t>(m)];
  for (const Usage &c : r.collections) {
    if (c.page == 0)
      continue;
    for (const auto &f : d.fields()) {
      if (f.type == type && f.usage == r.leaf && f.in_collection(c) && !excluded(f, m))
        return &f;
    }
  }
  return nullptr;
}

const HidField *find_flag(const HidDescriptor &d, Usage leaf, ReportType type) {
  // Prefer PresentStatus over other status collections such as ChangedStatus.
  for (const auto &f : d.fields()) {
    if (f.type == type && f.usage == leaf && f.in_collection(PRESENT_STATUS))
      return &f;
  }
  return nullptr;
}

}  // namespace

void UpsDecoder::clear() {
  for (auto &b : this->metric_)
    b = Binding{};
  for (auto &b : this->flag_)
    b = Binding{};
  this->poll_ids_.clear();
  this->status_ids_.clear();
  this->desc_ = nullptr;
  this->str_model_report_ = 0;
  this->bound_ = false;
}

bool UpsDecoder::bind(const HidDescriptor &desc) {
  this->clear();
  this->desc_ = &desc;
  const ReportType types[2] = {ReportType::INPUT, ReportType::FEATURE};
  for (size_t m = 0; m < METRIC_COUNT; m++) {
    for (int t = 0; t < 2; t++)
      this->metric_[m].field[t] = find_metric(desc, static_cast<Metric>(m), types[t]);
  }
  for (size_t fl = 0; fl < FLAG_COUNT; fl++) {
    for (int t = 0; t < 2; t++)
      this->flag_[fl].field[t] = find_flag(desc, FLAG_LEAVES[fl], types[t]);
  }

  auto add_id = [](std::vector<uint8_t> &ids, const HidField *f) {
    if (f != nullptr && std::find(ids.begin(), ids.end(), f->report_id) == ids.end())
      ids.push_back(f->report_id);
  };
  for (auto &b : this->metric_)
    add_id(this->poll_ids_, b.field[1]);
  for (auto &b : this->flag_) {
    add_id(this->poll_ids_, b.field[1]);
    add_id(this->status_ids_, b.field[1]);
  }
  std::sort(this->poll_ids_.begin(), this->poll_ids_.end());
  std::sort(this->status_ids_.begin(), this->status_ids_.end());

  const HidField *model = desc.find(P(0xFE), POWER_SUMMARY, ReportType::FEATURE);
  if (model != nullptr)
    this->str_model_report_ = model->report_id;

  const Binding &charge = this->metric_[static_cast<size_t>(Metric::BATTERY_CHARGE)];
  this->bound_ = desc.has_power_page() && (charge.field[0] != nullptr || charge.field[1] != nullptr);
  return this->bound_;
}

size_t UpsDecoder::feature_length(uint8_t report_id) const {
  if (this->desc_ == nullptr)
    return 0;
  return this->desc_->report_length(report_id, ReportType::FEATURE);
}

int UpsDecoder::apply(const uint8_t *data, size_t len, ReportType type, UpsState &state) const {
  if (!this->bound_ || len < 1)
    return 0;
  const uint8_t id = data[0];
  const uint8_t *payload = data + 1;
  const size_t payload_len = len - 1;
  int updated = 0;

  // Interrupt reports are declared as Input, but some devices send Feature-only
  // reports that way too, so fall back to the Feature layout for the same ID.
  auto pick = [&](const Binding &b) -> const HidField * {
    const HidField *primary = b.field[type == ReportType::INPUT ? 0 : 1];
    if (primary != nullptr && primary->report_id == id)
      return primary;
    const HidField *other = b.field[type == ReportType::INPUT ? 1 : 0];
    if (type == ReportType::INPUT && other != nullptr && other->report_id == id)
      return other;
    return nullptr;
  };

  for (size_t m = 0; m < METRIC_COUNT; m++) {
    const HidField *f = pick(this->metric_[m]);
    int32_t raw;
    if (f == nullptr || !hid_extract(*f, payload, payload_len, &raw))
      continue;
    float v;
    switch (static_cast<Metric>(m)) {
      case Metric::BATTERY_CHARGE:
      case Metric::BATTERY_CHARGE_LOW:
      case Metric::BATTERY_CHARGE_WARNING:
      case Metric::LOAD:
      case Metric::BEEPER:
      case Metric::UPS_MFR_DATE:
        // Percentages, enums and dates are plain integers; no unit scaling.
        v = static_cast<float>(raw);
        break;
      case Metric::DELAY_SHUTDOWN:
      case Metric::DELAY_REBOOT:
        // A short reply (2 of 4 bytes) of 0xFFFF means "not counting down".
        v = (raw < 0 || raw == 0xFFFF) ? -1.0f : static_cast<float>(raw);
        break;
      default:
        v = hid_scale(*f, raw);
        break;
    }
    state.metrics[m] = v;
    updated++;
  }
  for (size_t fl = 0; fl < FLAG_COUNT; fl++) {
    const HidField *f = pick(this->flag_[fl]);
    int32_t raw;
    if (f == nullptr || !hid_extract(*f, payload, payload_len, &raw))
      continue;
    state.flags[fl] = raw != 0 ? 1 : 0;
    updated++;
  }
  return updated;
}

int8_t ChargingHold::update(int8_t raw, bool on_battery, uint32_t now_ms) {
  if (raw != 0 || on_battery || this->delay_ms_ == 0 || this->shown_ != 1) {
    this->holding_ = false;
    this->shown_ = raw;
    return raw;
  }
  if (!this->holding_) {
    this->holding_ = true;
    this->off_since_ = now_ms;
  }
  if (now_ms - this->off_since_ >= this->delay_ms_) {
    this->holding_ = false;
    this->shown_ = 0;
  }
  return this->shown_;
}

bool hid_date_to_string(uint16_t raw, char *out, size_t out_size) {
  int year = 1980 + (raw >> 9);
  int month = (raw >> 5) & 0x0F;
  int day = raw & 0x1F;
  if (raw == 0 || month < 1 || month > 12 || day < 1)
    return false;
  snprintf(out, out_size, "%04d-%02d-%02d", year, month, day);
  return true;
}

}  // namespace esphome::hid_ups
