#pragma once

#if defined(USE_ESP32_VARIANT_ESP32S2) || defined(USE_ESP32_VARIANT_ESP32S3) || defined(USE_ESP32_VARIANT_ESP32P4)

#include "esphome/components/usb_host/usb_host.h"
#include "esphome/core/component.h"
#include "esphome/core/defines.h"
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif
#ifdef USE_BINARY_SENSOR
#include "esphome/components/binary_sensor/binary_sensor.h"
#endif
#ifdef USE_TEXT_SENSOR
#include "esphome/components/text_sensor/text_sensor.h"
#endif

#include "hid_parser.h"
#include "microlink.h"
#include "ups_decoder.h"

#include <atomic>
#include <mutex>

namespace esphome::hid_ups {

// Readings that only APC Microlink provides (see microlink.h).
enum class MlSensor : uint8_t {
  REAL_POWER,
  APPARENT_POWER,
  OUTPUT_CURRENT,
  OUTPUT_FREQUENCY,
  TEMPERATURE,
  EFFICIENCY,
  BATTERY_TRANSFERS,
  REAL_POWER_NOMINAL,
  APPARENT_POWER_NOMINAL,
  TRANSFER_HIGH,
  TRANSFER_LOW,
  COUNT
};
static constexpr size_t ML_SENSOR_COUNT = static_cast<size_t>(MlSensor::COUNT);

// A UPS that speaks the USB HID Power Device class, read over the ESP32-S3's
// USB host port. The report layout comes from the UPS's own HID descriptor.
class HidUpsComponent : public usb_host::USBClient {
 public:
  HidUpsComponent(uint16_t vid, uint16_t pid) : usb_host::USBClient(vid, pid) {}

  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_update_interval(uint32_t ms) { this->update_interval_ms_ = ms; }
  void set_charging_off_delay(uint32_t ms) { this->charging_hold_.set_delay(ms); }
  void set_microlink(bool on) { this->microlink_enabled_ = on; }
  void set_microlink_request_gap(uint32_t ms) { this->ml_.set_request_gap(ms); }

  // How the board is doing, for a status light: 0 all good, 1 standard readings fine but
  // Microlink isn't (stuck, stopped or waiting to retry), 2 the UPS stopped sending data,
  // 3 no UPS connected.
  enum class Health : uint8_t { OK = 0, MICROLINK = 1, NO_DATA = 2, DISCONNECTED = 3 };
  Health health() const {
    if (!this->ready_)
      return Health::DISCONNECTED;
    if (this->stale_)
      return Health::NO_DATA;
    if (this->microlink_enabled_ && this->ml_ready_ &&
        (this->out_stuck_ || this->ml_.gave_up() || this->ml_.state() == Microlink::State::BACKOFF))
      return Health::MICROLINK;
    return Health::OK;
  }

#ifdef USE_SENSOR
  void set_metric_sensor(Metric m, sensor::Sensor *s) { this->metric_sensors_[static_cast<size_t>(m)] = s; }
  void set_ml_sensor(MlSensor m, sensor::Sensor *s) { this->ml_sensors_[static_cast<size_t>(m)] = s; }
#endif
#ifdef USE_BINARY_SENSOR
  void set_flag_sensor(Flag f, binary_sensor::BinarySensor *s) { this->flag_sensors_[static_cast<size_t>(f)] = s; }
  void set_online_sensor(binary_sensor::BinarySensor *s) { this->online_sensor_ = s; }
  void set_connected_sensor(binary_sensor::BinarySensor *s) { this->connected_sensor_ = s; }
#endif
#ifdef USE_TEXT_SENSOR
  void set_status_sensor(text_sensor::TextSensor *s) { this->status_sensor_ = s; }
  void set_model_sensor(text_sensor::TextSensor *s) { this->model_sensor_ = s; }
  void set_serial_sensor(text_sensor::TextSensor *s) { this->serial_sensor_ = s; }
  void set_manufacture_date_sensor(text_sensor::TextSensor *s) { this->manufacture_date_sensor_ = s; }
  void set_beeper_sensor(text_sensor::TextSensor *s) { this->beeper_sensor_ = s; }
  void set_transfer_reason_sensor(text_sensor::TextSensor *s) { this->transfer_reason_sensor_ = s; }
  void set_battery_date_sensor(text_sensor::TextSensor *s) { this->battery_date_sensor_ = s; }
  void set_battery_replace_date_sensor(text_sensor::TextSensor *s) { this->battery_replace_date_sensor_ = s; }
  void set_battery_lifetime_sensor(text_sensor::TextSensor *s) { this->battery_lifetime_sensor_ = s; }
  void set_microlink_status_sensor(text_sensor::TextSensor *s) { this->microlink_status_sensor_ = s; }
#endif

 protected:
  void on_connected() override;
  void on_disconnected() override;
  bool reports_connection_itself() const override { return true; }

  bool find_hid_interface_();
  void start_descriptor_read_();
  void on_descriptor_(const uint8_t *data, size_t len);
  void start_interrupt_in_();
  void poll_next_feature_();
  // Read every polled report (status_only false) or just the status flags' reports.
  void start_poll_(bool status_only, uint32_t now);
  // No Microlink message is waiting for its answer, so a feature report read may start.
  bool tunnel_quiet_(uint32_t now) const;
  void drain_reports_();
  void publish_all_();
  void publish_flags_();
  void publish_connected_(bool connected);
  void publish_identity_();
  void check_health_(uint32_t now);
  static void descriptor_transfer_cb_(usb_transfer_t *xfer);

  void setup_microlink_();
  void run_microlink_(uint32_t now);
  void publish_microlink_(uint32_t now);
  void publish_microlink_status_();
  void log_microlink_summary_(uint32_t now);
  // Whether Microlink was live recently enough to keep its last values rather than clear them.
  bool ml_holding_(uint32_t now) const;

  // The last USB exchanges, logged when the UPS stops taking Microlink messages, to show what
  // came just before. Kinds: 'O' message out (its first byte), 'o' the UPS took it, 'P' Microlink
  // page in (its first byte), 'F' feature report asked for, 'f' feature report in, 'H' other
  // interrupt report in.
  struct TraceEntry {
    uint32_t ms;
    char kind;
    uint8_t value;
  };
  static constexpr size_t TRACE_LEN = 24;
  TraceEntry trace_buf_[TRACE_LEN]{};
  uint8_t trace_pos_{0};
  bool out_open_{false};  // an 'O' has no 'o' yet
  uint32_t ml_activity_ms_{0};  // the last Microlink message taken or page received
  uint32_t poll_start_ms_{0};
  uint32_t poll_end_ms_{0};
  void trace_(char kind, uint8_t value) {
    this->trace_buf_[this->trace_pos_] = TraceEntry{millis(), kind, value};
    this->trace_pos_ = (this->trace_pos_ + 1) % TRACE_LEN;
  }
  void log_trace_(uint32_t now);

  // Software re-plug: switch the USB port off and on, as if the UPS's cable were pulled out and
  // plugged back in. Returns false if it can't start one now.
  bool replug_(uint32_t now, const char *why);
  void run_replug_(uint32_t now);

  // A report captured in the USB task, applied on the main loop.
  struct Report {
    uint8_t data[64];
    uint8_t len;
    ReportType type;
  };
  // Microlink pages come every ~25 ms; this rides out a busy main loop.
  static constexpr size_t REPORT_QUEUE = 16;
  Report queue_[REPORT_QUEUE];
  size_t queue_head_{0};
  size_t queue_count_{0};
  uint32_t dropped_reports_{0};
  std::mutex queue_mutex_;
  void push_report_(const uint8_t *data, size_t len, ReportType type);

  // Device state (main loop only)
  HidDescriptor descriptor_;
  UpsDecoder decoder_;
  UpsState state_;
  uint8_t interface_{0};
  uint8_t in_ep_{0};
  uint16_t in_mps_{0};
  bool interface_claimed_{false};
  std::atomic<bool> ready_{false};

  // Descriptor read uses its own transfer: at 452 bytes on an SMC it is larger than
  // the host pool's packet-sized buffers.
  usb_transfer_t *desc_transfer_{nullptr};
  std::atomic<bool> desc_done_{false};
  bool desc_pending_{false};

  std::atomic<bool> in_started_{false};
  std::atomic<bool> in_failed_{false};

  // Feature polling (main loop only)
  size_t poll_index_{0};
  bool polling_{false};
  bool poll_status_only_{false};
  uint32_t status_poll_ms_{0};
  uint32_t last_hid_input_ms_{0};  // the last interrupt report that wasn't Microlink
  std::atomic<bool> feature_in_flight_{false};
  uint32_t feature_sent_ms_{0};
  uint32_t last_data_ms_{0};
  ChargingHold charging_hold_;
  bool stale_{false};
  uint32_t last_poll_ms_{0};
  uint32_t update_interval_ms_{30000};
  uint32_t interrupt_reports_{0};
  uint16_t interrupt_ids_[256]{};  // interrupt reports per report ID since the last summary
  uint32_t interrupt_last_ms_[256]{};  // when each report ID last arrived by interrupt
  uint32_t feature_reports_{0};

  // Microlink. Main loop only, apart from the OUT transfer flag.
  bool microlink_enabled_{false};
  Microlink ml_;
  uint8_t out_ep_{0};
  uint16_t out_mps_{0};
  uint8_t ml_in_id_{0};    // the tunnel's Input report (UPS to host)
  uint8_t ml_out_id_{0};   // the tunnel's Output report (host to UPS)
  uint8_t ml_out_len_{0};  // the Output report's size, without its ID
  bool ml_ready_{false};   // the UPS has the tunnel, and Microlink is turned on
  std::atomic<bool> out_in_flight_{false};
  std::atomic<bool> out_failed_{false};
  uint32_t out_sent_ms_{0};
  uint32_t out_failures_{0};
  uint32_t ml_status_{0};
  bool ml_status_known_{false};
  bool ml_publish_due_{false};
  uint32_t ml_publish_ms_{0};
  uint8_t ml_shown_state_{0xFF};
  uint32_t ml_frames_at_summary_{0};
  uint32_t ml_summary_ms_{0};
  // The UPS can stop taking OUT reports for minutes. The report waiting then stays queued:
  // cancelling it means halting the endpoint, which can wait forever on the USB controller.
  bool out_stuck_{false};
  uint32_t ml_stalls_{0};
  uint32_t ml_dropped_{0};  // messages not sent because the UPS still held the last one
  bool ml_seen_live_{false};
  uint32_t ml_live_ms_{0};        // when Microlink was last live
  uint32_t ml_live_since_ms_{0};  // when the current live stretch began

  // Software re-plug, and keeping Home Assistant's values steady while it runs.
  bool replug_off_{false};  // the port is off, waiting to come back on
  uint32_t replug_ms_{0};
  bool replugged_{false};
  uint32_t last_replug_ms_{0};
  uint32_t replugs_{0};
  uint8_t replug_tries_{0};  // re-plugs since the UPS last took a message
  bool quiet_{false};  // don't publish "disconnected" for a re-plug unless the UPS stays away
  uint32_t quiet_ms_{0};

#ifdef USE_SENSOR
  sensor::Sensor *metric_sensors_[METRIC_COUNT]{};
  sensor::Sensor *ml_sensors_[ML_SENSOR_COUNT]{};
#endif
#ifdef USE_BINARY_SENSOR
  binary_sensor::BinarySensor *flag_sensors_[FLAG_COUNT]{};
  binary_sensor::BinarySensor *online_sensor_{nullptr};
  binary_sensor::BinarySensor *connected_sensor_{nullptr};
#endif
#ifdef USE_TEXT_SENSOR
  text_sensor::TextSensor *status_sensor_{nullptr};
  text_sensor::TextSensor *model_sensor_{nullptr};
  text_sensor::TextSensor *serial_sensor_{nullptr};
  text_sensor::TextSensor *manufacture_date_sensor_{nullptr};
  text_sensor::TextSensor *beeper_sensor_{nullptr};
  text_sensor::TextSensor *transfer_reason_sensor_{nullptr};
  text_sensor::TextSensor *battery_date_sensor_{nullptr};
  text_sensor::TextSensor *battery_replace_date_sensor_{nullptr};
  text_sensor::TextSensor *battery_lifetime_sensor_{nullptr};
  text_sensor::TextSensor *microlink_status_sensor_{nullptr};
#endif
};

}  // namespace esphome::hid_ups

#endif
