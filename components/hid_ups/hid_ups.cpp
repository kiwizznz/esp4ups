#if defined(USE_ESP32_VARIANT_ESP32S2) || defined(USE_ESP32_VARIANT_ESP32S3) || defined(USE_ESP32_VARIANT_ESP32P4)

#include "hid_ups.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cmath>
#include <cstring>
#include <string>

namespace esphome::hid_ups {

static const char *const TAG = "hid_ups";

static constexpr uint8_t HID_GET_REPORT = 0x01;
static constexpr uint8_t HID_REPORT_TYPE_FEATURE = 0x03;
static constexpr uint8_t USB_DESC_TYPE_HID_REPORT = 0x22;
static constexpr size_t DESC_MAX = 1024;
// A GET_REPORT reply that never arrives is abandoned after this long.
static constexpr uint32_t FEATURE_TIMEOUT_MS = 3000;
// No report of any kind for this long: tell Home Assistant the data is stale.
static constexpr uint32_t STALE_MS = 120000;
// Some APC firmware stops answering control requests until it is re-enumerated. If the UPS
// stays silent (or the control pipe stays stuck) this long, restart the board.
static constexpr uint32_t RECOVER_MS = 600000;
// Gap between feature requests, so a slow UPS controller is not flooded.
static constexpr uint32_t FEATURE_GAP_MS = 20;

void HidUpsComponent::setup() {
  usb_host::USBClient::setup();
  if (this->is_failed())
    return;
  if (usb_host_transfer_alloc(DESC_MAX + usb_host::SETUP_PACKET_SIZE, 0, &this->desc_transfer_) != ESP_OK) {
    this->mark_failed(LOG_STR("Descriptor transfer alloc failed"));
    return;
  }
  this->desc_transfer_->context = this;
  this->publish_connected_(false);
}

void HidUpsComponent::dump_config() {
  ESP_LOGCONFIG(TAG,
                "HID UPS:\n"
                "  Update interval: %" PRIu32 " ms",
                this->update_interval_ms_);
  usb_host::USBClient::dump_config();
  if (this->ready_) {
    ESP_LOGCONFIG(TAG, "  Descriptor fields: %u, polled reports: %u", (unsigned) this->descriptor_.fields().size(),
                  (unsigned) this->decoder_.poll_report_ids().size());
  }
}

// ---- Device lifecycle (main loop) ----

bool HidUpsComponent::find_hid_interface_() {
  const usb_config_desc_t *config;
  if (usb_host_get_active_config_descriptor(this->device_handle_, &config) != ESP_OK)
    return false;
  for (uint8_t n = 0; n < config->bNumInterfaces; n++) {
    int offset = 0;
    const usb_intf_desc_t *intf = usb_parse_interface_descriptor(config, n, 0, &offset);
    if (intf == nullptr || intf->bInterfaceClass != USB_CLASS_HID)
      continue;
    for (int e = 0; e < intf->bNumEndpoints; e++) {
      int ep_offset = offset;
      const usb_ep_desc_t *ep = usb_parse_endpoint_descriptor_by_index(intf, e, config->wTotalLength, &ep_offset);
      if (ep != nullptr && (ep->bEndpointAddress & 0x80) && (ep->bmAttributes & 0x03) == USB_BM_ATTRIBUTES_XFER_INT) {
        this->interface_ = intf->bInterfaceNumber;
        this->in_ep_ = ep->bEndpointAddress;
        this->in_mps_ = ep->wMaxPacketSize;
        return true;
      }
    }
  }
  return false;
}

void HidUpsComponent::on_connected() {
  if (!this->find_hid_interface_()) {
    ESP_LOGW(TAG, "Device has no HID interface with an interrupt IN endpoint");
    this->disconnect();
    return;
  }
  esp_err_t err = usb_host_interface_claim(this->handle_, this->device_handle_, this->interface_, 0);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Claiming interface %u failed: %s", this->interface_, esp_err_to_name(err));
    this->disconnect();
    return;
  }
  this->interface_claimed_ = true;
  ESP_LOGI(TAG, "UPS attached: HID interface %u, interrupt endpoint 0x%02X (%u bytes)", this->interface_,
           this->in_ep_, this->in_mps_);

  this->start_descriptor_read_();
}

void HidUpsComponent::publish_identity_() {
  // get_device_info() only answers once the device has been reported connected.
#ifdef USE_TEXT_SENSOR
  usb_host::UsbDeviceInfo info;
  if (this->get_device_info(info)) {
    std::string model = info.product;
    while (!model.empty() && model.back() == ' ')
      model.pop_back();
    std::string serial = info.serial_number;
    while (!serial.empty() && serial.back() == ' ')
      serial.pop_back();
    ESP_LOGI(TAG, "Model: %s, serial: %s", model.c_str(), serial.c_str());
    if (this->model_sensor_ != nullptr)
      this->model_sensor_->publish_state(model);
    if (this->serial_sensor_ != nullptr)
      this->serial_sensor_->publish_state(serial);
  }
#endif
}

void HidUpsComponent::start_descriptor_read_() {
  usb_transfer_t *x = this->desc_transfer_;
  auto *setup = reinterpret_cast<usb_setup_packet_t *>(x->data_buffer);
  setup->bmRequestType = usb_host::USB_DIR_IN | usb_host::USB_TYPE_STANDARD | usb_host::USB_RECIP_INTERFACE;
  setup->bRequest = USB_B_REQUEST_GET_DESCRIPTOR;
  setup->wValue = USB_DESC_TYPE_HID_REPORT << 8;
  setup->wIndex = this->interface_;
  setup->wLength = DESC_MAX;
  x->device_handle = this->device_handle_;
  x->bEndpointAddress = 0;
  x->num_bytes = usb_host::SETUP_PACKET_SIZE + DESC_MAX;
  x->callback = descriptor_transfer_cb_;
  this->desc_done_.store(false);
  esp_err_t err = usb_host_transfer_submit_control(this->handle_, x);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Report descriptor request failed: %s", esp_err_to_name(err));
    this->report_connected_();
    return;
  }
  this->desc_pending_ = true;
}

// CALLBACK CONTEXT: USB task
void HidUpsComponent::descriptor_transfer_cb_(usb_transfer_t *xfer) {
  auto *self = static_cast<HidUpsComponent *>(xfer->context);
  self->desc_done_.store(true, std::memory_order_release);
  self->enable_loop_soon_any_context();
  App.wake_loop_threadsafe();
}

void HidUpsComponent::on_descriptor_(const uint8_t *data, size_t len) {
  bool parsed = this->descriptor_.parse(data, len);
  ESP_LOGI(TAG, "Report descriptor: %u bytes, %u fields%s", (unsigned) len,
           (unsigned) this->descriptor_.fields().size(), parsed ? "" : " (malformed)");
  if (!this->decoder_.bind(this->descriptor_)) {
    ESP_LOGE(TAG, "Not a usable UPS: the descriptor has no HID Power Device battery charge field");
    this->report_connected_();
    return;
  }
  char ids[3 * 32 + 1] = {0};
  size_t pos = 0;
  for (uint8_t id : this->decoder_.poll_report_ids()) {
    if (pos + 4 > sizeof(ids))
      break;
    pos += snprintf(ids + pos, sizeof(ids) - pos, " %02X", id);
  }
  ESP_LOGI(TAG, "Polling feature reports:%s", ids);
  this->state_.reset();
  this->ready_ = true;
  this->polling_ = true;  // read everything once straight away
  this->poll_index_ = 0;
  this->last_poll_ms_ = millis();
  this->last_data_ms_ = millis();
  this->stale_ = false;
  this->start_interrupt_in_();
  this->report_connected_();
  this->publish_identity_();
  this->publish_connected_(true);
}

void HidUpsComponent::on_disconnected() {
  ESP_LOGW(TAG, "UPS disconnected");
  this->ready_ = false;
  this->polling_ = false;
  if (this->in_ep_ != 0 && this->device_handle_ != nullptr) {
    usb_host_endpoint_halt(this->device_handle_, this->in_ep_);
    usb_host_endpoint_flush(this->device_handle_, this->in_ep_);
  }
  if (this->interface_claimed_) {
    usb_host_interface_release(this->handle_, this->device_handle_, this->interface_);
    this->interface_claimed_ = false;
  }
  this->in_ep_ = 0;
  this->in_started_.store(false);
  this->in_failed_.store(false);
  this->feature_in_flight_.store(false);
  this->desc_pending_ = false;
  this->decoder_.clear();
  this->descriptor_.clear();
  this->state_.reset();
  this->charging_hold_.reset();
  {
    std::lock_guard<std::mutex> lock(this->queue_mutex_);
    this->queue_count_ = 0;
  }
  this->publish_connected_(false);
  this->publish_all_();
  usb_host::USBClient::on_disconnected();
}

// ---- Transfers ----

void HidUpsComponent::push_report_(const uint8_t *data, size_t len, ReportType type) {
  if (len == 0)
    return;
  std::lock_guard<std::mutex> lock(this->queue_mutex_);
  if (this->queue_count_ == REPORT_QUEUE) {
    this->dropped_reports_++;
    return;
  }
  Report &r = this->queue_[(this->queue_head_ + this->queue_count_) % REPORT_QUEUE];
  r.len = static_cast<uint8_t>(len > sizeof(r.data) ? sizeof(r.data) : len);
  memcpy(r.data, data, r.len);
  r.type = type;
  this->queue_count_++;
}

// THREAD CONTEXT: main loop, and the USB task when restarting after a report
void HidUpsComponent::start_interrupt_in_() {
  bool expected = false;
  if (!this->in_started_.compare_exchange_strong(expected, true))
    return;
  // CALLBACK CONTEXT: USB task
  auto callback = [this](const usb_host::TransferStatus &status) {
    this->in_started_.store(false);
    if (!status.success) {
      this->in_failed_.store(true);
      this->enable_loop_soon_any_context();
      return;
    }
    this->push_report_(status.data, status.data_len, ReportType::INPUT);
    this->enable_loop_soon_any_context();
    App.wake_loop_threadsafe();
    if (this->ready_)
      this->start_interrupt_in_();
  };
  uint16_t len = this->in_mps_ > 0 ? this->in_mps_ : 64;
  if (!this->transfer_in(this->in_ep_, callback, len)) {
    this->in_started_.store(false);
    this->in_failed_.store(true);
  }
}

void HidUpsComponent::poll_next_feature_() {
  const auto &ids = this->decoder_.poll_report_ids();
  if (this->poll_index_ >= ids.size()) {
    this->polling_ = false;
    this->publish_all_();
    return;
  }
  uint8_t id = ids[this->poll_index_++];
  size_t len = this->decoder_.feature_length(id) + 1;
  // CALLBACK CONTEXT: USB task
  auto callback = [this](const usb_host::TransferStatus &status) {
    if (status.success && status.data_len > usb_host::SETUP_PACKET_SIZE) {
      this->push_report_(status.data + usb_host::SETUP_PACKET_SIZE, status.data_len - usb_host::SETUP_PACKET_SIZE,
                         ReportType::FEATURE);
    }
    this->feature_in_flight_.store(false);
    this->enable_loop_soon_any_context();
    App.wake_loop_threadsafe();
  };
  this->feature_in_flight_.store(true);
  this->feature_sent_ms_ = millis();
  bool ok = this->control_transfer(usb_host::USB_DIR_IN | usb_host::USB_TYPE_CLASS | usb_host::USB_RECIP_INTERFACE,
                                   HID_GET_REPORT, (HID_REPORT_TYPE_FEATURE << 8) | id, this->interface_, callback,
                                   std::vector<uint8_t>(len));
  if (!ok) {
    ESP_LOGW(TAG, "GET_REPORT 0x%02X could not be sent", id);
    this->feature_in_flight_.store(false);
  }
}

void HidUpsComponent::drain_reports_() {
  bool flags_changed = false;
  while (true) {
    Report r;
    {
      std::lock_guard<std::mutex> lock(this->queue_mutex_);
      if (this->queue_count_ == 0)
        break;
      r = this->queue_[this->queue_head_];
      this->queue_head_ = (this->queue_head_ + 1) % REPORT_QUEUE;
      this->queue_count_--;
    }
    this->last_data_ms_ = millis();
    uint32_t since_last = 0;
    if (r.type == ReportType::INPUT) {
      this->interrupt_reports_++;
      if (r.len > 0) {
        const uint8_t id = r.data[0];
        if (this->interrupt_ids_[id] < UINT16_MAX)
          this->interrupt_ids_[id]++;
        const uint32_t t = millis();
        since_last = this->interrupt_last_ms_[id] ? t - this->interrupt_last_ms_[id] : 0;
        this->interrupt_last_ms_[id] = t;
      }
    }
    else
      this->feature_reports_++;
    int8_t before[FLAG_COUNT];
    memcpy(before, this->state_.flags, sizeof(before));
    int n = this->decoder_.apply(r.data, r.len, r.type, this->state_);
    ESP_LOGV(TAG, "%s report 0x%02X (%u bytes): %d values", r.type == ReportType::INPUT ? "Interrupt" : "Feature",
             r.data[0], r.len, n);
    if (memcmp(before, this->state_.flags, sizeof(before)) != 0) {
      flags_changed = true;
      // The gap shows whether the UPS sent this as soon as the status changed, or in
      // its regular cycle of reports.
      if (r.type == ReportType::INPUT)
        ESP_LOGI(TAG, "Status changed: interrupt report %02X, %u ms after the previous one", r.data[0],
                 (unsigned) since_last);
      else
        ESP_LOGI(TAG, "Status changed: feature report %02X", r.data[0]);
    }
  }
  // Power events (mains lost, low battery) go out at once, not at the next poll.
  if (flags_changed && this->ready_ && !this->polling_)
    this->publish_flags_();
}

void HidUpsComponent::loop() {
  this->process_usb_events_();

  if (this->desc_pending_ && this->desc_done_.load(std::memory_order_acquire)) {
    this->desc_pending_ = false;
    this->desc_done_.store(false);
    usb_transfer_t *x = this->desc_transfer_;
    if (x->status == USB_TRANSFER_STATUS_COMPLETED && x->actual_num_bytes > (int) usb_host::SETUP_PACKET_SIZE) {
      this->on_descriptor_(x->data_buffer + usb_host::SETUP_PACKET_SIZE,
                           x->actual_num_bytes - usb_host::SETUP_PACKET_SIZE);
    } else {
      ESP_LOGE(TAG, "Report descriptor read failed: status %d", x->status);
      this->report_connected_();
    }
  }

  this->drain_reports_();

  if (!this->ready_)
    return;

  const uint32_t now = millis();
  this->check_health_(now);
  if (this->charging_hold_.due(now))
    this->publish_flags_();  // the charging flag has now stayed off long enough to show
  if (this->in_failed_.exchange(false)) {
    ESP_LOGD(TAG, "Interrupt transfer ended; restarting");
    this->start_interrupt_in_();
  }

  if (!this->polling_ && now - this->last_poll_ms_ >= this->update_interval_ms_) {
    this->polling_ = true;
    this->poll_index_ = 0;
    this->last_poll_ms_ = now;
  }
  if (this->polling_) {
    if (this->feature_in_flight_.load()) {
      if (now - this->feature_sent_ms_ > FEATURE_TIMEOUT_MS) {
        // The UPS did not answer. The request still owns its slot until the host stack
        // completes it, so stop this round instead of piling more requests on top.
        ESP_LOGW(TAG, "Feature report request timed out; skipping the rest of this poll");
        this->polling_ = false;
        this->publish_all_();
      }
    } else if (now - this->feature_sent_ms_ >= FEATURE_GAP_MS) {
      this->poll_next_feature_();
    }
  }
}

void HidUpsComponent::check_health_(uint32_t now) {
  const uint32_t silent = now - this->last_data_ms_;
  if (!this->stale_ && silent > STALE_MS) {
    ESP_LOGW(TAG, "No reports from the UPS for %u s; marking data stale", (unsigned) (silent / 1000));
    this->stale_ = true;
    this->publish_connected_(false);
    this->publish_flags_();
  } else if (this->stale_ && silent < STALE_MS) {
    ESP_LOGI(TAG, "UPS reports resumed");
    this->stale_ = false;
    this->publish_connected_(true);
    this->publish_all_();
  }
  const bool control_stuck = this->feature_in_flight_.load() && now - this->feature_sent_ms_ > RECOVER_MS;
  // The uptime check stops a UPS that never answers from causing a fast reboot loop.
  if ((silent > RECOVER_MS || control_stuck) && now > RECOVER_MS) {
    ESP_LOGE(TAG, "UPS %s for %u min; restarting to recover the USB link",
             control_stuck ? "control requests stuck" : "silent", (unsigned) (RECOVER_MS / 60000));
    App.safe_reboot();
  }
}

// ---- Publishing ----

void HidUpsComponent::publish_connected_(bool connected) {
#ifdef USE_BINARY_SENSOR
  if (this->connected_sensor_ != nullptr)
    this->connected_sensor_->publish_state(connected);
#endif
}

void HidUpsComponent::publish_flags_() {
  const UpsState &s = this->state_;
  const bool on_battery = s.get(Flag::AC_PRESENT) == 0 || s.get(Flag::DISCHARGING) == 1;
  const int8_t charging = this->charging_hold_.update(s.get(Flag::CHARGING), on_battery, millis());
#ifdef USE_BINARY_SENSOR
  for (size_t i = 0; i < FLAG_COUNT; i++) {
    auto *bs = this->flag_sensors_[i];
    if (bs == nullptr)
      continue;
    const int8_t v = i == static_cast<size_t>(Flag::CHARGING) ? charging : s.flags[i];
    if (v < 0)
      bs->invalidate_state();
    else
      bs->publish_state(v == 1);
  }
  if (this->online_sensor_ != nullptr) {
    int8_t ac = s.get(Flag::AC_PRESENT);
    if (ac < 0)
      this->online_sensor_->invalidate_state();
    else
      this->online_sensor_->publish_state(ac == 1);
  }
#endif
#ifdef USE_TEXT_SENSOR
  if (this->status_sensor_ != nullptr) {
    // NUT-style status words, which Home Assistant's NUT integration also uses.
    std::string st;
    auto add = [&st](const char *w) {
      if (!st.empty())
        st += ' ';
      st += w;
    };
    if (!this->ready_) {
      st = "Disconnected";
    } else if (this->stale_) {
      st = "No data";
    } else if (s.get(Flag::AC_PRESENT) < 0) {
      st = "Unknown";
    } else {
      add(s.get(Flag::AC_PRESENT) == 1 ? "OL" : "OB");
      if (charging == 1)
        add("CHRG");
      if (s.get(Flag::DISCHARGING) == 1)
        add("DISCHRG");
      if (s.get(Flag::LOW_BATTERY) == 1 || s.get(Flag::RUNTIME_EXPIRED) == 1 || s.get(Flag::SHUTDOWN_IMMINENT) == 1)
        add("LB");
      if (s.get(Flag::REPLACE_BATTERY) == 1)
        add("RB");
      if (s.get(Flag::OVERLOAD) == 1)
        add("OVER");
    }
    if (this->status_sensor_->get_state() != st || !this->status_sensor_->has_state())
      this->status_sensor_->publish_state(st);
  }
#endif
}

void HidUpsComponent::publish_all_() {
  const UpsState &s = this->state_;
#ifdef USE_SENSOR
  for (size_t i = 0; i < METRIC_COUNT; i++) {
    auto *sens = this->metric_sensors_[i];
    if (sens == nullptr)
      continue;
    float v = s.metrics[i];
    if (std::isnan(v) && !sens->has_state())
      continue;
    sens->publish_state(v);
  }
#endif
#ifdef USE_TEXT_SENSOR
  if (this->manufacture_date_sensor_ != nullptr) {
    float raw = s.get(Metric::UPS_MFR_DATE);
    char date[16];
    if (!std::isnan(raw) && hid_date_to_string(static_cast<uint16_t>(raw), date, sizeof(date)) &&
        this->manufacture_date_sensor_->get_state() != date)
      this->manufacture_date_sensor_->publish_state(date);
  }
  if (this->beeper_sensor_ != nullptr) {
    float b = s.get(Metric::BEEPER);
    const char *text = std::isnan(b)            ? nullptr
                       : b == 1                 ? "Disabled"
                       : b == 2                 ? "Enabled"
                       : b == 3                 ? "Muted"
                                                : "Unknown";
    if (text != nullptr && this->beeper_sensor_->get_state() != text)
      this->beeper_sensor_->publish_state(text);
  }
#endif
  this->publish_flags_();
  if (this->ready_) {
    ESP_LOGD(TAG, "Charge %.0f%%, runtime %.0f s, battery %.2f V, AC %d, %u interrupt / %u feature reports",
             s.get(Metric::BATTERY_CHARGE), s.get(Metric::BATTERY_RUNTIME), s.get(Metric::BATTERY_VOLTAGE),
             s.get(Flag::AC_PRESENT), (unsigned) this->interrupt_reports_, (unsigned) this->feature_reports_);
    // Which reports the UPS pushed by itself since the last summary, as ID:count.
    char ids[160];
    size_t pos = 0;
    ids[0] = '\0';
    for (int id = 0; id < 256; id++) {
      if (this->interrupt_ids_[id] == 0)
        continue;
      if (pos + 12 < sizeof(ids))
        pos += snprintf(ids + pos, sizeof(ids) - pos, " %02X:%u", id, (unsigned) this->interrupt_ids_[id]);
      this->interrupt_ids_[id] = 0;
    }
    ESP_LOGD(TAG, "Interrupt reports since last summary:%s", pos ? ids : " none");
  }
}

}  // namespace esphome::hid_ups

#endif
