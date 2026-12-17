#if defined(USE_ESP32_VARIANT_ESP32S2) || defined(USE_ESP32_VARIANT_ESP32S3) || defined(USE_ESP32_VARIANT_ESP32P4)

#include "hid_ups.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <string>

namespace esphome::hid_ups {

static const char *const TAG = "hid_ups";
static const char *const ML_TAG = "hid_ups.microlink";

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
// The UPS gets one thing at a time: a feature report read waits until no Microlink message is
// waiting for its answer (for at most TUNNEL_WAIT_MS), and Microlink waits while the read runs.
// Both have this gap after the other's last exchange. NUT, which never stalled a tunnel this way,
// never reads feature reports while Microlink runs at all.
static constexpr uint32_t TUNNEL_GAP_MS = 20;
static constexpr uint32_t TUNNEL_WAIT_MS = 500;
// The Microlink tunnel's vendor usages (page 0xFF86): 0xFC carries bytes to the UPS, 0xFD back.
static constexpr Usage ML_TO_UPS{0xFF86, 0xFC};
static constexpr Usage ML_FROM_UPS{0xFF86, 0xFD};
// An OUT report the UPS hasn't taken in this long means it has stopped listening. Seen on
// both SMC1500ICs after 10 to 13 minutes of reading; one recovered only when re-plugged.
static constexpr uint32_t OUT_TIMEOUT_MS = 2000;
// Still not listening after this long: re-plug the UPS in software.
static constexpr uint32_t STALL_REPLUG_MS = 30000;
// How long the USB port stays off during a re-plug, and the longest wait for the USB stack to
// let go of the UPS before switching it back on.
static constexpr uint32_t REPLUG_OFF_MS = 1000;
static constexpr uint32_t REPLUG_RELEASE_MS = 10000;
// Re-plug at most this often, and at most this many times while the UPS stays deaf. On one
// SMC1500IC (firmware 02.0) neither a re-plug nor a board restart helped: once stuck, its tunnel
// stayed deaf from the first message after the UPS came back.
static constexpr uint32_t REPLUG_MIN_INTERVAL_MS = 600000;
static constexpr uint8_t REPLUG_TRIES = 2;
// A re-plugged UPS that hasn't come back within this long is shown as disconnected.
static constexpr uint32_t QUIET_MS = 30000;
// Microlink values are kept in Home Assistant for this long after Microlink was last live,
// so a stall or a re-plug doesn't blank them.
static constexpr uint32_t ML_HOLD_MS = 90000;
// While the Microlink tunnel is busy, the SMC1500IC stops sending its status reports by
// interrupt (every 6 s otherwise), so the board reads them itself at that rate.
static constexpr uint32_t STATUS_POLL_MS = 6000;

// Standard readings Microlink fills in when the UPS doesn't send them over HID.
struct MetricFromMicrolink {
  Metric metric;
  MlValue value;
};
static constexpr MetricFromMicrolink ML_METRICS[] = {
    {Metric::INPUT_VOLTAGE, MlValue::INPUT_VOLTAGE},
    {Metric::INPUT_FREQUENCY, MlValue::INPUT_FREQUENCY},
    {Metric::OUTPUT_VOLTAGE, MlValue::OUTPUT_VOLTAGE},
    {Metric::LOAD, MlValue::LOAD},
};

// Where each Microlink-only sensor's value comes from. Power is worked out from the load.
static constexpr MlValue ML_SENSOR_SOURCE[ML_SENSOR_COUNT] = {
    /* REAL_POWER */ MlValue::COUNT,
    /* APPARENT_POWER */ MlValue::COUNT,
    /* OUTPUT_CURRENT */ MlValue::OUTPUT_CURRENT,
    /* OUTPUT_FREQUENCY */ MlValue::OUTPUT_FREQUENCY,
    /* TEMPERATURE */ MlValue::TEMPERATURE,
    /* EFFICIENCY */ MlValue::EFFICIENCY,
    /* BATTERY_TRANSFERS */ MlValue::BATTERY_TRANSFERS,
    /* REAL_POWER_NOMINAL */ MlValue::REAL_POWER_NOMINAL,
    /* APPARENT_POWER_NOMINAL */ MlValue::APPARENT_POWER_NOMINAL,
    /* TRANSFER_HIGH */ MlValue::TRANSFER_HIGH,
    /* TRANSFER_LOW */ MlValue::TRANSFER_LOW,
};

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
  ESP_LOGCONFIG(TAG, "  Microlink: %s", !this->microlink_enabled_ ? "off"
                                         : this->ml_ready_       ? "on"
                                                                 : "on, but this UPS has no Microlink tunnel");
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
    uint8_t in_ep = 0, out_ep = 0;
    uint16_t in_mps = 0, out_mps = 0;
    for (int e = 0; e < intf->bNumEndpoints; e++) {
      int ep_offset = offset;
      const usb_ep_desc_t *ep = usb_parse_endpoint_descriptor_by_index(intf, e, config->wTotalLength, &ep_offset);
      if (ep == nullptr || (ep->bmAttributes & 0x03) != USB_BM_ATTRIBUTES_XFER_INT)
        continue;
      if (ep->bEndpointAddress & 0x80) {
        if (in_ep == 0) {
          in_ep = ep->bEndpointAddress;
          in_mps = ep->wMaxPacketSize;
        }
      } else if (out_ep == 0) {
        // Only Microlink uses it.
        out_ep = ep->bEndpointAddress;
        out_mps = ep->wMaxPacketSize;
      }
    }
    if (in_ep != 0) {
      this->interface_ = intf->bInterfaceNumber;
      this->in_ep_ = in_ep;
      this->in_mps_ = in_mps;
      this->out_ep_ = out_ep;
      this->out_mps_ = out_mps;
      return true;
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
  ESP_LOGI(TAG, "UPS attached: HID interface %u, interrupt endpoints IN 0x%02X (%u bytes), OUT 0x%02X (%u bytes)",
           this->interface_, this->in_ep_, this->in_mps_, this->out_ep_, this->out_mps_);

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
  if (this->quiet_) {
    ESP_LOGI(TAG, "The UPS is back after the re-plug");
    this->quiet_ = false;
  }
  this->setup_microlink_();
  this->start_poll_(false, millis());  // read everything once straight away
  this->last_data_ms_ = millis();
  this->stale_ = false;
  this->start_interrupt_in_();
  this->report_connected_();
  this->publish_identity_();
  this->publish_connected_(true);
}

void HidUpsComponent::on_disconnected() {
  if (this->quiet_) {
    ESP_LOGI(TAG, "UPS disconnected for the re-plug");
  } else {
    ESP_LOGW(TAG, "UPS disconnected");
  }
  this->ready_ = false;
  this->polling_ = false;
  this->poll_status_only_ = false;
  if (this->in_ep_ != 0 && this->device_handle_ != nullptr) {
    usb_host_endpoint_halt(this->device_handle_, this->in_ep_);
    usb_host_endpoint_flush(this->device_handle_, this->in_ep_);
  }
  if (this->out_ep_ != 0 && this->device_handle_ != nullptr) {
    usb_host_endpoint_halt(this->device_handle_, this->out_ep_);
    usb_host_endpoint_flush(this->device_handle_, this->out_ep_);
  }
  this->ml_.reset();
  this->ml_ready_ = false;
  this->ml_status_known_ = false;
  this->ml_publish_due_ = false;
  this->out_ep_ = 0;
  this->out_in_flight_.store(false);
  this->out_failed_.store(false);
  this->out_stuck_ = false;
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
  // A re-plug keeps the last values in Home Assistant, unless the UPS doesn't come back.
  if (!this->quiet_) {
    this->ml_seen_live_ = false;
    this->publish_connected_(false);
    this->publish_all_();
    this->publish_microlink_status_();
  }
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

bool HidUpsComponent::tunnel_quiet_(uint32_t now) const {
  if (!this->ml_ready_ || this->out_stuck_ || now - this->poll_start_ms_ >= TUNNEL_WAIT_MS)
    return true;
  return !this->out_in_flight_.load() && !this->ml_.awaiting_reply(now) &&
         now - this->ml_activity_ms_ >= TUNNEL_GAP_MS;
}

void HidUpsComponent::start_poll_(bool status_only, uint32_t now) {
  this->polling_ = true;
  this->poll_start_ms_ = now;
  this->poll_status_only_ = status_only;
  this->poll_index_ = 0;
  if (status_only) {
    this->status_poll_ms_ = now;
  } else {
    this->last_poll_ms_ = now;
    this->status_poll_ms_ = now;  // a full poll reads the status reports too
  }
}

void HidUpsComponent::poll_next_feature_() {
  const auto &ids = this->poll_status_only_ ? this->decoder_.status_report_ids() : this->decoder_.poll_report_ids();
  if (this->poll_index_ >= ids.size()) {
    this->polling_ = false;
    this->poll_end_ms_ = millis();
    // A status read publishes changes as they come in (see drain_reports_), like an
    // interrupt report.
    if (!this->poll_status_only_)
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
  this->trace_('F', id);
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
      // Microlink pages go to the Microlink client; the HID decoder has no use for them.
      if (this->ml_ready_ && r.len > 1 && r.data[0] == this->ml_in_id_) {
        this->trace_('P', r.data[1]);
        this->ml_activity_ms_ = millis();
        this->ml_.feed(r.data + 1, r.len - 1, millis());
        continue;
      }
      this->trace_('H', r.len > 0 ? r.data[0] : 0);
      this->last_hid_input_ms_ = millis();
    } else {
      this->trace_('f', r.len > 0 ? r.data[0] : 0);
      this->feature_reports_++;
    }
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
  // Power events (mains lost, low battery) go out at once, not at the end of a full poll.
  if (flags_changed && this->ready_ && (!this->polling_ || this->poll_status_only_))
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

  const uint32_t now = millis();
  this->run_replug_(now);
  if (!this->ready_)
    return;

  this->check_health_(now);
  if (this->charging_hold_.due(now))
    this->publish_flags_();  // the charging flag has now stayed off long enough to show
  if (this->in_failed_.exchange(false)) {
    ESP_LOGD(TAG, "Interrupt transfer ended; restarting");
    this->start_interrupt_in_();
  }

  if (!this->polling_ && now - this->last_poll_ms_ >= this->update_interval_ms_) {
    this->start_poll_(false, now);
  } else if (!this->polling_ && this->ml_ready_ && this->ml_.state() == Microlink::State::RUNNING &&
             now - this->last_hid_input_ms_ > STATUS_POLL_MS + 1000 && now - this->status_poll_ms_ >= STATUS_POLL_MS) {
    // The UPS has stopped sending its status by interrupt while Microlink runs.
    this->start_poll_(true, now);
  }
  if (this->polling_) {
    if (this->feature_in_flight_.load()) {
      if (now - this->feature_sent_ms_ > FEATURE_TIMEOUT_MS) {
        // The UPS did not answer. The request still owns its slot until the host stack
        // completes it, so stop this round instead of piling more requests on top.
        ESP_LOGW(TAG, "Feature report request timed out; skipping the rest of this poll");
        this->polling_ = false;
        this->poll_end_ms_ = now;
        if (!this->poll_status_only_)
          this->publish_all_();
      }
    } else if (now - this->feature_sent_ms_ >= FEATURE_GAP_MS && this->tunnel_quiet_(now)) {
      this->poll_next_feature_();
    }
  }
  this->run_microlink_(now);
}

// ---- Microlink ----

void HidUpsComponent::setup_microlink_() {
  this->ml_ready_ = false;
  if (!this->microlink_enabled_)
    return;
  const HidField *in = this->descriptor_.find(ML_FROM_UPS, Usage{}, ReportType::INPUT);
  const HidField *out = this->descriptor_.find(ML_TO_UPS, Usage{}, ReportType::OUTPUT);
  if (in == nullptr || out == nullptr || this->out_ep_ == 0) {
    ESP_LOGW(ML_TAG, "This UPS has no Microlink tunnel (%s); only the standard readings are available",
             this->out_ep_ == 0 ? "no interrupt OUT endpoint" : "no vendor reports for it");
    this->publish_microlink_status_();
    return;
  }
  const size_t out_len = this->descriptor_.report_length(out->report_id, ReportType::OUTPUT);
  const size_t max_len = std::min<size_t>(this->out_mps_ ? this->out_mps_ : 64, usb_host::USB_MAX_PACKET_SIZE);
  if (out_len < 16 || out_len + 1 > max_len) {
    ESP_LOGW(ML_TAG, "Unexpected tunnel report size (%u bytes); Microlink stays off", (unsigned) out_len);
    this->publish_microlink_status_();
    return;
  }
  this->ml_in_id_ = in->report_id;
  this->ml_out_id_ = out->report_id;
  this->ml_out_len_ = static_cast<uint8_t>(out_len);
  this->ml_.reset();
  this->ml_.set_seed(random_uint32());
  this->ml_.set_log([](Microlink::Level level, const char *msg) {
    switch (level) {
      case Microlink::Level::ERROR:
        ESP_LOGE(ML_TAG, "%s", msg);
        break;
      case Microlink::Level::WARN:
        ESP_LOGW(ML_TAG, "%s", msg);
        break;
      case Microlink::Level::INFO:
        ESP_LOGI(ML_TAG, "%s", msg);
        break;
      default:
        ESP_LOGD(ML_TAG, "%s", msg);
        break;
    }
  });
  this->ml_status_known_ = false;
  this->ml_summary_ms_ = millis();
  this->ml_frames_at_summary_ = 0;
  this->ml_ready_ = true;
  ESP_LOGI(ML_TAG, "Tunnel: Input report %02X, Output report %02X (%u bytes) on endpoint 0x%02X", this->ml_in_id_,
           this->ml_out_id_, this->ml_out_len_, this->out_ep_);
}

void HidUpsComponent::run_microlink_(uint32_t now) {
  if (!this->ml_ready_)
    return;
  // Start after the first full read of the standard values. A no-op once running.
  if (!this->polling_)
    this->ml_.start(now);

  if (this->out_failed_.exchange(false))
    this->out_failures_++;
  const bool busy = this->out_in_flight_.load();
  if (this->out_open_ && !busy) {
    this->out_open_ = false;
    this->trace_('o', 0);
    this->ml_activity_ms_ = now;
  }
  if (busy && !this->out_stuck_ && now - this->out_sent_ms_ > OUT_TIMEOUT_MS) {
    // The UPS has stopped taking reports. The one waiting isn't cancelled: halting the
    // endpoint waits on the USB controller, and once froze the board until its watchdog
    // restarted it. It stays queued, and the UPS takes it if it starts listening again.
    this->out_stuck_ = true;
    this->ml_stalls_++;
    this->log_trace_(now);
    if (this->replug_tries_ >= REPLUG_TRIES)
      ESP_LOGW(ML_TAG, "Re-plugging hasn't helped, so the board will wait for the UPS. Unplugging the UPS's USB "
                       "cable for a few seconds, or restarting the UPS, may wake it. The standard readings carry on.");
    if (this->ml_.live()) {
      ESP_LOGW(ML_TAG, "The UPS stopped taking Microlink messages, %u s into a live session; waiting for it",
               (unsigned) ((now - this->ml_live_since_ms_) / 1000));
    } else {
      ESP_LOGW(ML_TAG, "The UPS stopped taking Microlink messages; waiting for it");
    }
  } else if (!busy && this->out_stuck_) {
    this->out_stuck_ = false;
    ESP_LOGI(ML_TAG, "The UPS took the waiting message after %u s", (unsigned) ((now - this->out_sent_ms_) / 1000));
    this->replug_tries_ = 0;
    this->ml_.retry_now(now);
  }
  if (this->out_stuck_ && now - this->out_sent_ms_ >= STALL_REPLUG_MS && this->replug_tries_ < REPLUG_TRIES &&
      this->replug_(now, "the UPS has not taken a Microlink message for 30 s")) {
    this->replug_tries_++;
    return;
  }

  // While the UPS holds a message up, Microlink still runs its timers, so it notices the
  // silence and retries; what it would send is dropped. While a feature report read runs,
  // Microlink waits.
  // (Signed: the read may have ended a moment after `now` was taken.)
  const bool reading = this->polling_ || static_cast<int32_t>(now - this->poll_end_ms_) < static_cast<int32_t>(TUNNEL_GAP_MS);
  if ((!busy && !reading) || this->out_stuck_) {
    // Only the messages Microlink::poll() makes are ever sent: see microlink.h.
    uint8_t msg[64];
    const size_t n = this->ml_.poll(now, msg, this->ml_out_len_);
    if (n > 0 && busy) {
      this->ml_dropped_++;
    } else if (n > 0) {
      uint8_t report[64] = {0};
      report[0] = this->ml_out_id_;
      memcpy(report + 1, msg, n);
      // CALLBACK CONTEXT: USB task
      auto callback = [this](const usb_host::TransferStatus &status) {
        if (!status.success)
          this->out_failed_.store(true);
        this->out_in_flight_.store(false);
        this->enable_loop_soon_any_context();
        App.wake_loop_threadsafe();
      };
      this->out_in_flight_.store(true);
      this->out_sent_ms_ = now;
      this->trace_('O', msg[0]);
      this->out_open_ = true;
      if (!this->transfer_out(this->out_ep_, callback, report, this->ml_out_len_ + 1)) {
        this->out_in_flight_.store(false);
        this->out_failures_++;
      }
    }
  }

  // The standard readings may stop coming by interrupt while Microlink runs, so a change in
  // Microlink's status word triggers a read of them straight away.
  uint32_t status;
  if (this->ml_.live() && this->ml_.get_raw(MlValue::STATUS, now, &status)) {
    if (this->ml_status_known_ && status != this->ml_status_) {
      ESP_LOGI(ML_TAG, "Status word changed: 0x%08" PRIX32 " -> 0x%08" PRIX32, this->ml_status_, status);
      // A status read already under way becomes a full one; a full one carries on.
      if (!this->polling_ || this->poll_status_only_)
        this->start_poll_(false, now);
    }
    if (!this->ml_status_known_) {
      // Just went live: publish once a full round of live pages has come, rather than wait
      // for the next update.
      this->ml_status_known_ = true;
      this->ml_publish_due_ = true;
      this->ml_publish_ms_ = now;
      this->ml_live_since_ms_ = now;
    }
    this->ml_status_ = status;
  } else if (!this->ml_.live()) {
    this->ml_status_known_ = false;
  }
  if (this->ml_.live() && !this->out_stuck_) {
    this->ml_seen_live_ = true;
    this->ml_live_ms_ = now;
  }
  if (this->ml_publish_due_ && now - this->ml_publish_ms_ >= 1500) {
    this->ml_publish_due_ = false;
    this->publish_all_();
  }
  this->publish_microlink_status_();
}

void HidUpsComponent::log_trace_(uint32_t now) {
  // Oldest first, as "ms ago, kind, value", in two lines to keep each under the log's limit.
  char line[2][TRACE_LEN / 2 * 12 + 1];
  size_t used[2] = {0, 0};
  line[0][0] = line[1][0] = '\0';
  for (size_t n = 0; n < TRACE_LEN; n++) {
    const TraceEntry &e = this->trace_buf_[(this->trace_pos_ + n) % TRACE_LEN];
    if (e.kind == 0)
      continue;
    const size_t half = n < TRACE_LEN / 2 ? 0 : 1;
    const int w = snprintf(line[half] + used[half], sizeof line[half] - used[half], " -%u%c%02X",
                           (unsigned) std::min<uint32_t>(now - e.ms, 99999), e.kind, e.value);
    if (w > 0)
      used[half] = std::min(used[half] + w, sizeof line[half] - 1);
  }
  ESP_LOGW(ML_TAG, "USB traffic before the stall (ms ago, O out o taken P page F/f feature H report):%s", line[0]);
  ESP_LOGW(ML_TAG, "  ...%s", line[1]);
}

bool HidUpsComponent::ml_holding_(uint32_t now) const {
  // A UPS that has really gone is shown as gone.
  if (!this->ready_ && !this->quiet_)
    return false;
  return this->ml_seen_live_ && now - this->ml_live_ms_ < ML_HOLD_MS;
}

// ---- Software re-plug ----
//
// Switching the root port's power off makes the USB stack drop the UPS, as when its cable is
// pulled; the UPS keeps its own power. Switching it back on brings the UPS back through the
// usual connect path, with a USB reset and a fresh start for the USB controller.

bool HidUpsComponent::replug_(uint32_t now, const char *why) {
  if (this->replug_off_ || !this->ready_)
    return false;
  if (this->replugged_ && now - this->last_replug_ms_ < REPLUG_MIN_INTERVAL_MS)
    return false;
  this->replugged_ = true;
  this->last_replug_ms_ = now;
  ESP_LOGW(TAG, "Re-plugging the UPS (%s): switching the USB port off and on, as if its cable were pulled out and back in",
           why);
  const esp_err_t err = usb_host_lib_set_root_port_power(false);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Couldn't switch the USB port off: %s", esp_err_to_name(err));
    return false;
  }
  this->replugs_++;
  this->replug_off_ = true;
  this->replug_ms_ = now;
  this->quiet_ = true;
  this->quiet_ms_ = now;
  return true;
}

void HidUpsComponent::run_replug_(uint32_t now) {
  if (this->replug_off_) {
    if (now - this->replug_ms_ < REPLUG_OFF_MS)
      return;
    // Switching the port back on before the USB stack has let go of the UPS would find the old
    // device still there.
    if (this->device_handle_ != nullptr) {
      if (now - this->replug_ms_ >= REPLUG_RELEASE_MS) {
        ESP_LOGE(TAG, "The USB stack didn't let go of the UPS after the port was switched off; restarting");
        App.safe_reboot();
      }
      return;
    }
    // Fails until the USB stack has finished tidying up the port; just try again.
    const esp_err_t err = usb_host_lib_set_root_port_power(true);
    if (err == ESP_OK) {
      ESP_LOGI(TAG, "USB port back on after %u ms", (unsigned) (now - this->replug_ms_));
      this->replug_off_ = false;
      this->quiet_ms_ = now;
    } else if (now - this->replug_ms_ >= REPLUG_RELEASE_MS) {
      ESP_LOGE(TAG, "Couldn't switch the USB port back on (%s); restarting", esp_err_to_name(err));
      App.safe_reboot();
    }
    return;
  }
  if (this->quiet_ && !this->ready_ && now - this->quiet_ms_ >= QUIET_MS) {
    ESP_LOGW(TAG, "The UPS hasn't come back after the re-plug");
    this->quiet_ = false;
    this->ml_seen_live_ = false;
    this->publish_connected_(false);
    this->publish_all_();
    this->publish_microlink_status_();
  }
}

void HidUpsComponent::publish_microlink_status_() {
#ifdef USE_TEXT_SENSOR
  if (this->microlink_status_sensor_ == nullptr)
    return;
  uint8_t code;
  const char *text;
  if (!this->ready_) {
    code = 6;
    text = "Disconnected";
  } else if (!this->ml_ready_) {
    code = 0;
    text = "Not supported";
  } else if (this->ml_.gave_up()) {
    code = 1;
    text = "Stopped";
  } else if (this->out_stuck_) {
    code = 7;
    text = "Not responding";
  } else if (this->ml_.live()) {
    code = 2;
    text = "Live";
  } else {
    switch (this->ml_.state()) {
      case Microlink::State::RUNNING:
        code = 3;
        text = "Logging in";
        break;
      case Microlink::State::BACKOFF:
        code = 4;
        text = "Waiting to retry";
        break;
      default:
        code = 5;
        text = "Starting";
        break;
    }
  }
  if (code == this->ml_shown_state_)
    return;
  this->ml_shown_state_ = code;
  this->microlink_status_sensor_->publish_state(text);
#endif
}

void HidUpsComponent::publish_microlink_(uint32_t now) {
  if (!this->microlink_enabled_)
    return;
#ifdef USE_SENSOR
  // Through a short gap in Microlink, keep the last values rather than blank them.
  const bool hold = this->ml_holding_(now);
  for (size_t i = 0; i < ML_SENSOR_COUNT; i++) {
    auto *sens = this->ml_sensors_[i];
    if (sens == nullptr)
      continue;
    float v = NAN;
    bool ok;
    switch (static_cast<MlSensor>(i)) {
      case MlSensor::REAL_POWER:
        ok = this->ml_.real_power(now, &v);
        break;
      case MlSensor::APPARENT_POWER:
        ok = this->ml_.apparent_power(now, &v);
        break;
      default:
        ok = this->ml_.get(ML_SENSOR_SOURCE[i], now, &v);
        break;
    }
    // Negative efficiencies are codes, such as -2 for "load too low to measure".
    if (!ok || (static_cast<MlSensor>(i) == MlSensor::EFFICIENCY && v < 0))
      v = NAN;
    if (std::isnan(v) && (!sens->has_state() || (!ok && hold)))
      continue;
    sens->publish_state(v);
  }
#endif
#ifdef USE_TEXT_SENSOR
  uint32_t raw;
  char text[16];
  auto publish = [](text_sensor::TextSensor *ts, const char *value) {
    if (ts != nullptr && value != nullptr && (!ts->has_state() || ts->get_state() != value))
      ts->publish_state(value);
  };
  if (this->transfer_reason_sensor_ != nullptr && this->ml_.get_raw(MlValue::TRANSFER_REASON, now, &raw)) {
    const char *reason = microlink::transfer_reason_text(raw);
    if (reason == nullptr) {
      snprintf(text, sizeof text, "Code %" PRIu32, raw);
      reason = text;
    }
    publish(this->transfer_reason_sensor_, reason);
  }
  if (this->battery_lifetime_sensor_ != nullptr && this->ml_.get_raw(MlValue::BATTERY_LIFETIME, now, &raw))
    publish(this->battery_lifetime_sensor_, microlink::battery_lifetime_text(raw));
  if (this->battery_date_sensor_ != nullptr && this->ml_.get_raw(MlValue::BATTERY_DATE, now, &raw) &&
      microlink::date_to_string(raw, text, sizeof text))
    publish(this->battery_date_sensor_, text);
  if (this->battery_replace_date_sensor_ != nullptr && this->ml_.get_raw(MlValue::BATTERY_REPLACE_DATE, now, &raw) &&
      microlink::date_to_string(raw, text, sizeof text))
    publish(this->battery_replace_date_sensor_, text);
#endif
}

void HidUpsComponent::log_microlink_summary_(uint32_t now) {
  if (!this->ml_ready_)
    return;
  const uint32_t frames = this->ml_.frames();
  const uint32_t secs = (now - this->ml_summary_ms_) / 1000;
  const uint32_t pages = frames - this->ml_frames_at_summary_;
  this->ml_frames_at_summary_ = frames;
  this->ml_summary_ms_ = now;
  float load = NAN, watts = NAN, vin = NAN, temp = NAN;
  uint32_t energy = 0;
  this->ml_.get(MlValue::LOAD, now, &load);
  this->ml_.real_power(now, &watts);
  this->ml_.get(MlValue::INPUT_VOLTAGE, now, &vin);
  this->ml_.get(MlValue::TEMPERATURE, now, &temp);
  this->ml_.get_raw(MlValue::OUTPUT_ENERGY, now, &energy);
  ESP_LOGD(ML_TAG,
           "%s, session %u: %u pages in %u s, %u timeouts, %u failed sends, %u stalls, %u re-plugs; load %.1f%% "
           "(%.0f W), input %.1f V, %.1f C, energy counter %" PRIu32,
           this->ml_.gave_up() ? "stopped" : this->ml_.live() ? "live" : "not live", (unsigned) this->ml_.sessions(),
           (unsigned) pages, (unsigned) secs, (unsigned) this->ml_.timeouts(), (unsigned) this->out_failures_,
           (unsigned) this->ml_stalls_, (unsigned) this->replugs_, load, watts, vin, temp, energy);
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
  const uint32_t now = millis();
#ifdef USE_SENSOR
  for (size_t i = 0; i < METRIC_COUNT; i++) {
    auto *sens = this->metric_sensors_[i];
    if (sens == nullptr)
      continue;
    float v = s.metrics[i];
    bool from_microlink = false;
    if (std::isnan(v) && this->microlink_enabled_) {
      for (const auto &m : ML_METRICS) {
        if (static_cast<size_t>(m.metric) != i)
          continue;
        from_microlink = true;
        if (!this->ml_ready_ || !this->ml_.get(m.value, now, &v))
          v = NAN;
      }
    }
    if (std::isnan(v) && (!sens->has_state() || (from_microlink && this->ml_holding_(now))))
      continue;
    sens->publish_state(v);
  }
#endif
  this->publish_microlink_(now);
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
    this->log_microlink_summary_(now);
  }
}

}  // namespace esphome::hid_ups

#endif
