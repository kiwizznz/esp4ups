// Desktop test of the HID parser and UPS decoder against a real APC Smart-UPS C 1500
// (SMC1500IC, firmware UPS 02.0 / ID=1061). The descriptor and the Feature reports
// below were read from the unit on 2026-12-17, when apcupsd reported:
//   STATUS ONLINE, BCHARGE 98 %, TIMELEFT 44.7 min, BATTV 27.1 V, NOMBATTV 24.0 V,
//   MANDATE 2024-07-19.
//
//   tests/run_tests.sh
#include "hid_parser.h"
#include "ups_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <vector>

using namespace esphome::hid_ups;

static int failures = 0;

#define CHECK(cond, ...)              \
  do {                                \
    if (!(cond)) {                    \
      failures++;                     \
      printf("FAIL %s:%d  ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);            \
      printf("\n");                   \
    }                                 \
  } while (0)

static bool near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

static std::vector<uint8_t> load(const char *path) {
  std::vector<uint8_t> buf(4096);
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return {};
  size_t n = fread(buf.data(), 1, buf.size(), fp);
  fclose(fp);
  buf.resize(n);
  return buf;
}

// GET_REPORT(Feature) replies, report ID first.
static const std::vector<std::vector<uint8_t>> SMC_FEATURE_REPORTS = {
    {0x06, 0x01, 0x02},
    {0x07, 0x0d, 0x00},        // PresentStatus: Charging, ACPresent, BatteryPresent
    {0x08, 0x96, 0x00},        // RemainingTimeLimit 150 s
    {0x09, 0xf3, 0x58},        // ManufactureDate 2024-07-19
    {0x0a, 0x60, 0x09},        // ConfigVoltage 2400 -> 24.00 V
    {0x0b, 0x92, 0x0a},        // Voltage 2706 -> 27.06 V
    {0x0c, 0x62},              // RemainingCapacity 98 %
    {0x0d, 0xa6, 0x0a, 0x00, 0x00},  // RunTimeToEmpty 2726 s
    {0x0f, 0x32},              // WarningCapacityLimit 50 %
    {0x11, 0x0a},              // RemainingCapacityLimit 10 %
    {0x12, 0xff, 0xff},        // DelayBeforeShutdown, short reply
    {0x13, 0xff, 0xff, 0xff, 0xff},  // DelayBeforeReboot -1
    {0x14, 0x01},              // AudibleAlarmControl: disabled
};

// A broken or hostile descriptor must not make the parser allocate without bound.
static void test_descriptor_limits() {
  // Usage Page (Power Device), Usage (UPS), Collection (Application), Report ID 1.
  const std::vector<uint8_t> head = {0x05, 0x84, 0x09, 0x04, 0xA1, 0x01, 0x85, 0x01};
  // Report Size 8, then 50 x [Report Count 65535, Usage (Voltage), Feature (Data, Var)].
  std::vector<uint8_t> huge = head;
  huge.insert(huge.end(), {0x75, 0x08});
  for (int i = 0; i < 50; i++)
    huge.insert(huge.end(), {0x96, 0xFF, 0xFF, 0x09, 0x30, 0xB1, 0x02});
  huge.push_back(0xC0);
  HidDescriptor a;
  CHECK(!a.parse(huge.data(), huge.size()), "65535-count report accepted");
  CHECK(a.fields().empty(), "huge report kept %zu fields", a.fields().size());
  // Report Size 1, Report Count 255, then 10 x [Usage, Feature]: 2550 one-bit fields.
  std::vector<uint8_t> many = head;
  many.insert(many.end(), {0x75, 0x01, 0x95, 0xFF});
  for (int i = 0; i < 10; i++)
    many.insert(many.end(), {0x09, 0x30, 0xB1, 0x02});
  many.push_back(0xC0);
  HidDescriptor b;
  CHECK(!b.parse(many.data(), many.size()), "too many fields accepted");
  CHECK(b.fields().size() == MAX_FIELDS, "kept %zu fields", b.fields().size());
}

static void test_charging_hold() {
  // Blip: on, off for one 6 s report, on again -> never shown as off.
  ChargingHold h;
  h.set_delay(20000);
  uint32_t t = 1000;
  CHECK(h.update(1, false, t) == 1, "hold start on");
  CHECK(h.update(0, false, t += 6000) == 1, "blip held");
  CHECK(!h.due(t + 1000), "not due yet");
  CHECK(h.update(1, false, t += 6000) == 1, "blip over");
  CHECK(!h.due(t + 60000), "nothing pending after blip");
  // Real stop: off for longer than the delay -> shown off once due.
  CHECK(h.update(0, false, t += 6000) == 1, "stop held at first");
  const uint32_t off_at = t;
  CHECK(!h.due(off_at + 19000), "not due at 19 s");
  CHECK(h.due(off_at + 20000), "due at 20 s");
  CHECK(h.update(0, false, off_at + 20000) == 0, "shown off at 20 s");
  CHECK(!h.due(off_at + 60000), "nothing pending once shown");
  CHECK(h.update(0, false, off_at + 26000) == 0, "stays off");
  CHECK(h.update(1, false, off_at + 32000) == 1, "on again at once");
  // On battery: off at once.
  CHECK(h.update(0, true, off_at + 38000) == 0, "on battery shows off at once");
  // Delay 0: off at once.
  ChargingHold z;
  z.set_delay(0);
  CHECK(z.update(1, false, 5) == 1 && z.update(0, false, 10) == 0, "delay 0 shows off at once");
  // Unknown passes through, and a first reading of off is shown as off.
  ChargingHold u;
  CHECK(u.update(-1, false, 5) == -1, "unknown passes through");
  CHECK(u.update(0, false, 10) == 0, "first reading off shown at once");
  // millis() wrap-around while waiting.
  ChargingHold w;
  w.set_delay(20000);
  CHECK(w.update(1, false, 0xFFFFF000u) == 1, "wrap start");
  CHECK(w.update(0, false, 0xFFFFF800u) == 1, "wrap held");
  CHECK(!w.due(0x00002000u), "wrap not due at ~10 s");
  CHECK(w.due(0x00004800u + 0x1000u), "wrap due after 20 s");
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "fixtures/smc1500ic_report_descriptor.bin";
  auto raw = load(path);
  CHECK(raw.size() == 452, "descriptor size %zu", raw.size());

  HidDescriptor desc;
  CHECK(desc.parse(raw.data(), raw.size()), "parse failed");
  CHECK(desc.has_power_page(), "no power page");
  CHECK(desc.uses_report_ids(), "no report ids");

  // Layout facts that differ from Back-UPS models (the reason for parsing at all).
  const HidField *status = desc.find({PAGE_BATTERY, 0xD0}, {PAGE_POWER, 0x02}, ReportType::INPUT);
  CHECK(status && status->report_id == 0x07 && status->bit_offset == 2, "ACPresent not at 0x07 bit 2");
  const HidField *runtime = desc.find({PAGE_BATTERY, 0x68}, {PAGE_POWER, 0x24}, ReportType::FEATURE);
  CHECK(runtime && runtime->report_id == 0x0D && runtime->bit_size == 32, "RunTimeToEmpty not 32 bits in 0x0D");

  UpsDecoder dec;
  CHECK(dec.bind(desc), "decoder did not bind");

  // Polls only what carries a value we use; vendor tunnel reports (0x89+) are excluded.
  for (uint8_t id : dec.poll_report_ids())
    CHECK(id < 0x80, "polls vendor report 0x%02X", id);
  for (uint8_t id : dec.poll_report_ids())
    CHECK(dec.feature_length(id) + 1 <= 56, "report 0x%02X too long for a 64-byte control transfer", id);

  UpsState s;
  for (const auto &r : SMC_FEATURE_REPORTS)
    dec.apply(r.data(), r.size(), ReportType::FEATURE, s);

  CHECK(near(s.get(Metric::BATTERY_CHARGE), 98, 0.01), "charge %f", s.get(Metric::BATTERY_CHARGE));
  CHECK(near(s.get(Metric::BATTERY_RUNTIME), 2726, 0.5), "runtime %f", s.get(Metric::BATTERY_RUNTIME));
  CHECK(near(s.get(Metric::BATTERY_VOLTAGE), 27.06f, 0.005), "battery V %f", s.get(Metric::BATTERY_VOLTAGE));
  CHECK(near(s.get(Metric::BATTERY_VOLTAGE_NOMINAL), 24.0f, 0.005), "nominal V %f",
        s.get(Metric::BATTERY_VOLTAGE_NOMINAL));
  CHECK(near(s.get(Metric::BATTERY_CHARGE_LOW), 10, 0.01), "charge low %f", s.get(Metric::BATTERY_CHARGE_LOW));
  CHECK(near(s.get(Metric::BATTERY_CHARGE_WARNING), 50, 0.01), "charge warning %f",
        s.get(Metric::BATTERY_CHARGE_WARNING));
  CHECK(near(s.get(Metric::BATTERY_RUNTIME_LOW), 150, 0.01), "runtime low %f", s.get(Metric::BATTERY_RUNTIME_LOW));
  CHECK(near(s.get(Metric::BEEPER), 1, 0.01), "beeper %f", s.get(Metric::BEEPER));
  CHECK(near(s.get(Metric::DELAY_REBOOT), -1, 0.01), "reboot delay %f", s.get(Metric::DELAY_REBOOT));
  CHECK(std::isnan(s.get(Metric::INPUT_VOLTAGE)), "SMC has no input voltage over HID");
  CHECK(std::isnan(s.get(Metric::LOAD)), "SMC has no load over HID");

  char date[16] = {0};
  CHECK(hid_date_to_string(static_cast<uint16_t>(s.get(Metric::UPS_MFR_DATE)), date, sizeof date), "date");
  CHECK(std::string_view(date) == "2024-07-19", "date %s", date);

  CHECK(s.get(Flag::AC_PRESENT) == 1, "ac");
  CHECK(s.get(Flag::CHARGING) == 1, "charging");
  CHECK(s.get(Flag::DISCHARGING) == 0, "discharging");
  CHECK(s.get(Flag::BATTERY_PRESENT) == 1, "battery present");
  CHECK(s.get(Flag::LOW_BATTERY) == 0, "low battery");
  CHECK(s.get(Flag::REPLACE_BATTERY) == 0, "replace");
  CHECK(s.get(Flag::OVERLOAD) == 0, "overload");
  CHECK(s.get(Flag::SHUTDOWN_IMMINENT) == 0, "shutdown imminent");
  CHECK(s.get(Flag::FULLY_CHARGED) == -1, "SMC declares no FullyCharged flag");

  // On battery, as an interrupt (Input) report: Discharging + BatteryPresent + Below limit.
  const uint8_t on_batt[] = {0x07, 0x1a, 0x00};
  dec.apply(on_batt, sizeof on_batt, ReportType::INPUT, s);
  CHECK(s.get(Flag::AC_PRESENT) == 0 && s.get(Flag::DISCHARGING) == 1 && s.get(Flag::LOW_BATTERY) == 1,
        "on-battery interrupt report");

  // A truncated report must not produce a value.
  UpsState t;
  const uint8_t short_runtime[] = {0x0d, 0xa6};
  dec.apply(short_runtime, sizeof short_runtime, ReportType::FEATURE, t);
  CHECK(std::isnan(t.get(Metric::BATTERY_RUNTIME)), "short report decoded");

  // Vendor tunnel report is ignored.
  std::vector<uint8_t> tunnel(64, 0x55);
  tunnel[0] = 0x89;
  CHECK(dec.apply(tunnel.data(), tunnel.size(), ReportType::INPUT, t) == 0, "tunnel report decoded");

  // While Microlink runs, the board reads the status flags on their own every few seconds.
  // On the SMC1500IC they're all in report 0x07 (PresentStatus), a small part of the poll.
  CHECK(!dec.status_report_ids().empty(), "no status reports");
  for (uint8_t id : dec.status_report_ids())
    CHECK(std::find(dec.poll_report_ids().begin(), dec.poll_report_ids().end(), id) != dec.poll_report_ids().end(),
          "status report 0x%02X is not polled", id);
  CHECK(std::find(dec.status_report_ids().begin(), dec.status_report_ids().end(), 0x07) !=
            dec.status_report_ids().end(),
        "PresentStatus report 0x07 missing from the status reports");
  CHECK(dec.status_report_ids().size() < dec.poll_report_ids().size(), "status poll is not a subset");

  printf("poll ids:");
  for (uint8_t id : dec.poll_report_ids())
    printf(" %02X", id);
  printf(", status ids:");
  for (uint8_t id : dec.status_report_ids())
    printf(" %02X", id);
  test_descriptor_limits();
  test_charging_hold();

  printf("\n%s (%d failures)\n", failures ? "FAILED" : "OK", failures);
  return failures ? 1 : 0;
}
