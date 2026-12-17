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
